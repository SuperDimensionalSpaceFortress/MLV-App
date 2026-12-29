// DUALISO-CONFIGURE-CACHE-1: the CUDA dual-ISO playback route must not re-run its backend configure (set_clip,
// set_luts, the notch flag) on a frame whose configure inputs the backend already holds, and every input the backend
// reads must still reconfigure when it changes. Counts calls (llrpGpuPlaybackReconSetClipCount / SetLutsCount and the
// fake's notch set() counter), never time, through the real llrawproc_gpu_recon_run_backend on the in-process fake.
//
// Measured origin (UPSTREAM-FEED-ISOLATION-1 r1, 1457 s1 CUDA): 1439 set_clip events, 1438 of them "changed=pattern",
// and 1439 set_luts events (set_clip success forced set_luts): configure_ms p50 5.85 ms of a 12.15 ms llrawproc. The clip
// width/height/levels are constant; only the ISO pattern (is_bright[4]) moves, and the backend re-pushes it on every run.
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "../../src/mlv/llrawproc/llrawproc.h"
#include "../../platform/qt/PlaybackWarmOutputReusePolicy.h"
#include "../../platform/qt/PlaybackReconWarmRun.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

#include <QByteArray>
#include <QFile>
#include <QString>

#include <string>
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" int llrpInstallFakeGpuPlaybackReconBackendForTesting(int install);
extern "C" int llrpResetGpuExportBackendForTesting(void);
extern "C" int llrpSetFakeGpuBackendIsoPatternSymbolForTesting(int present);
extern "C" void llrpFakeGpuBackendIsoPatternStateForTesting(uint64_t * set_calls, int * last_run_is_bright4);
extern "C" int llrpFakeGpuBackendLastRunStateForTesting(int * width, int * height, int * black, int * white,
                                                         int * is_bright4, const void ** raw2ev, const void ** ev2raw,
                                                         const void ** mix, const void ** fullres, const void ** randn,
                                                         int * notch);
extern "C" void llrpFakeGpuBackendReducedIsoNotchStateForTesting(int * last_run_flag,
                                                                 uint64_t * runs_with_notch,
                                                                 uint64_t * runs_without_notch,
                                                                 uint64_t * set_calls);
extern "C" int llrpGpuPlaybackReconRunReducedNotchProbeForTesting(const llrpGpuPlaybackReconState_t * state,
                                                                   const uint16_t * raw_input_bayer14,
                                                                   size_t raw_image_size, int * rc_out);
extern "C" void llrpFakeGpuBackendInjectRunFailureForTesting(int rc, int cuda_code, const char * name);
extern "C" void llrpSetFakeGpuBackendAfterConfigureStoreHookForTesting(void (*hook)(int kind));

namespace
{

struct ConfigureLuts
{
    int raw2ev[4] = { 0, 0, 0, 0 };
    int ev2raw[4] = { 0, 0, 0, 0 };
    double mix[4] = { 0.0, 0.0, 0.0, 0.0 };
    double fullres[4] = { 0.0, 0.0, 0.0, 0.0 };
    float randn[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
};

ConfigureLuts g_luts;
ConfigureLuts g_lutsAlt;

llrpGpuPlaybackReconState_t configureState(uint64_t frameId, int width = 4, int height = 4)
{
    llrpGpuPlaybackReconState_t state = {};
    state.valid = 1;
    state.width = width;
    state.height = height;
    state.black_level = 100;
    state.white_level = 65535;
    state.white_darkened = 65535;
    state.interp_method = 1;
    state.use_alias_map = 1;
    state.use_fullres = 1;
    state.is_bright[0] = 1;
    state.is_bright[1] = 1;
    state.is_bright[2] = 0;
    state.is_bright[3] = 0;
    state.raw2ev = g_luts.raw2ev;
    state.ev2raw = g_luts.ev2raw;
    state.mix_curve = g_luts.mix;
    state.fullres_curve = g_luts.fullres;
    state.randn05 = g_luts.randn;
    state.ev_correction = -3.0;
    state.dark_noise = 8.0;
    state.frame_id = frameId;
    return state;
}

int runState(const llrpGpuPlaybackReconState_t & state)
{
    std::vector<uint16_t> input(size_t(state.width) * size_t(state.height), 100);
    std::vector<uint16_t> output(input.size());
    int rc = -99;
    llrpGpuPlaybackReconTiming_t timing = {};
    const int used = llrpGpuPlaybackReconRunCpu16Probe(&state, input.data(), input.size() * sizeof(uint16_t),
                                                       output.data(), &rc, &timing);
    return (used != 0 && rc == 0) ? 1 : 0;
}

struct FakeBackendScope
{
    FakeBackendScope() { llrpInstallFakeGpuPlaybackReconBackendForTesting(1); }
    ~FakeBackendScope()
    {
        llrpInstallFakeGpuPlaybackReconBackendForTesting(0);
        llrpResetGpuExportBackendForTesting();
    }
};

struct Counts
{
    uint64_t setClip;
    uint64_t setLuts;
    uint64_t notchSets;
};

Counts counts()
{
    Counts c = {};
    c.setClip = llrpGpuPlaybackReconSetClipCount();
    c.setLuts = llrpGpuPlaybackReconSetLutsCount();
    llrpFakeGpuBackendReducedIsoNotchStateForTesting(nullptr, nullptr, nullptr, &c.notchSets);
    return c;
}

// One frame run on the state, and what configure work it caused (deltas).
Counts configureWorkOf(const llrpGpuPlaybackReconState_t & state, int * ok)
{
    const Counts before = counts();
    *ok = runState(state);
    const Counts after = counts();
    Counts d = {};
    d.setClip = after.setClip - before.setClip;
    d.setLuts = after.setLuts - before.setLuts;
    d.notchSets = after.notchSets - before.notchSets;
    return d;
}

} // namespace

// Two consecutive frames with identical inputs: the second causes no configure work at all.
TEST(DualIsoGpuConfigureCache, AnIdenticalSecondFrameDoesNoConfigureWork)
{
    FakeBackendScope scope;
    int ok = 0;
    const Counts first = configureWorkOf(configureState(1), &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(1u, first.setClip);
    ASSERT_EQ(1u, first.setLuts);
    const Counts second = configureWorkOf(configureState(2), &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(0u, second.setClip);
    ASSERT_EQ(0u, second.setLuts);
    ASSERT_EQ(0u, second.notchSets);
    const Counts third = configureWorkOf(configureState(3), &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(0u, third.setClip);
    ASSERT_EQ(0u, third.setLuts);
    ASSERT_EQ(0u, third.notchSets);
}

// The 1457 shape: geometry and levels constant, the ISO pattern moves every frame. The LUT upload is not repeated
// (set_clip never touches the LUT buffers), whichever way the pattern reaches the backend.
TEST(DualIsoGpuConfigureCache, AMovingIsoPatternDoesNotReuploadTheLuts)
{
    FakeBackendScope scope;
    int ok = 0;
    (void)configureWorkOf(configureState(1), &ok);
    ASSERT_EQ(1, ok);
    for (int i = 0; i < 6; ++i)
    {
        llrpGpuPlaybackReconState_t s = configureState(uint64_t(2 + i));
        const int flip = (i & 1) ? 0 : 1;   // {1,0,0,1} then {1,1,0,0} again
        s.is_bright[0] = 1;
        s.is_bright[1] = flip;
        s.is_bright[2] = 0;
        s.is_bright[3] = flip ? 0 : 1;
        const Counts d = configureWorkOf(s, &ok);
        ASSERT_EQ(1, ok);
        ASSERT_EQ(0u, d.setLuts);
    }
}

// Every LUT-key input forces exactly one set_luts and no set_clip.
TEST(DualIsoGpuConfigureCache, EachLutKeyInputForcesOneSetLutsAndNoSetClip)
{
    FakeBackendScope scope;
    int ok = 0;
    (void)configureWorkOf(configureState(1), &ok);
    ASSERT_EQ(1, ok);
    uint64_t frame = 2;
    const char * names[] = { "raw2ev", "ev2raw", "mix_curve", "fullres_curve", "randn05", "apply_dither",
                             "ev_correction", "dark_noise" };
    for (int which = 0; which < 8; ++which)
    {
        llrpGpuPlaybackReconState_t s = configureState(frame++);
        switch (which)
        {
        case 0: s.raw2ev = g_lutsAlt.raw2ev; break;
        case 1: s.ev2raw = g_lutsAlt.ev2raw; break;
        case 2: s.mix_curve = g_lutsAlt.mix; break;
        case 3: s.fullres_curve = g_lutsAlt.fullres; break;
        case 4: s.randn05 = g_lutsAlt.randn; break;
        case 5: s.apply_dither = 1; break;
        case 6: s.ev_correction = -2.0; break;
        case 7: s.dark_noise = 9.0; break;
        }
        const Counts d = configureWorkOf(s, &ok);
        std::printf("[dualiso-configure-cache] lut input %s: set_clip=%llu set_luts=%llu\n", names[which],
                    (unsigned long long)d.setClip, (unsigned long long)d.setLuts);
        ASSERT_EQ(1, ok);
        ASSERT_EQ(0u, d.setClip);
        ASSERT_EQ(1u, d.setLuts);
        // and the next identical frame is quiet again
        const Counts again = configureWorkOf(s, &ok);
        ASSERT_EQ(1, ok);
        ASSERT_EQ(0u, again.setClip);
        ASSERT_EQ(0u, again.setLuts);
    }
}

// A clip-geometry input (black, white, dims) forces set_clip and the LUT upload with it.
TEST(DualIsoGpuConfigureCache, ClipGeometryInputsForceSetClipAndSetLuts)
{
    FakeBackendScope scope;
    int ok = 0;
    (void)configureWorkOf(configureState(1), &ok);
    ASSERT_EQ(1, ok);

    llrpGpuPlaybackReconState_t black = configureState(2);
    black.black_level = 64;
    Counts d = configureWorkOf(black, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(1u, d.setClip);
    ASSERT_EQ(1u, d.setLuts);

    llrpGpuPlaybackReconState_t white = configureState(3);
    white.black_level = 64;
    white.white_level = 60000;
    d = configureWorkOf(white, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(1u, d.setClip);
    ASSERT_EQ(1u, d.setLuts);

    llrpGpuPlaybackReconState_t dims = configureState(4, 8, 4);
    dims.black_level = 64;
    dims.white_level = 60000;
    d = configureWorkOf(dims, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(1u, d.setClip);
    ASSERT_EQ(1u, d.setLuts);
}

// EXPORT-PROFILE-GPU-RECON-CACHE-COUNTERS-1 (T1): the export route's own configure outcome, per run, read back
// through llrpGetLastGpuExportTelemetry. --batch has no MainWindow, so the recon event logger is never installed
// there, and the process-wide set_clip / set_luts / set_iso_pattern counts are cumulative and shared with playback:
// before this card no export artifact could say whether the configure cache fired. Driven through the real
// llrawproc_gpu_export_try_trusted on the in-process fake (llrpGpuExportTryTrustedProbeForTesting).
extern "C" int llrpGpuExportTryTrustedProbeForTesting(const llrpGpuPlaybackReconState_t * state,
                                                      const uint16_t * raw_input_bayer14,
                                                      size_t raw_image_size,
                                                      uint16_t * output_bayer16);

namespace
{

// The trusted export route's opt-ins (llrawproc_gpu_export_enabled / _trusted_enabled), cleared on exit.
struct ExportTrustedEnvScope
{
    explicit ExportTrustedEnvScope(bool enabled = true)
    {
        if (enabled)
        {
            qputenv("MLVAPP_GPU_EXPORT", QByteArray("1"));
            qputenv("MLVAPP_GPU_EXPORT_TRUSTED", QByteArray("1"));
        }
        else
        {
            qunsetenv("MLVAPP_GPU_EXPORT");
            qunsetenv("MLVAPP_GPU_EXPORT_TRUSTED");
        }
    }
    ~ExportTrustedEnvScope()
    {
        qunsetenv("MLVAPP_GPU_EXPORT");
        qunsetenv("MLVAPP_GPU_EXPORT_TRUSTED");
    }
};

struct ExportRun
{
    int used;
    llrpGpuExportTelemetry_t t;
};

ExportRun exportRun(const llrpGpuPlaybackReconState_t & state)
{
    std::vector<uint16_t> input(size_t(state.width) * size_t(state.height), 100);
    std::vector<uint16_t> output(input.size());
    ExportRun r = {};
    r.used = llrpGpuExportTryTrustedProbeForTesting(&state, input.data(), input.size() * sizeof(uint16_t),
                                                    output.data());
    llrpGetLastGpuExportTelemetry(&r.t);
    return r;
}

void printExportRun(const char * label, const ExportRun & r)
{
    std::printf("[export-recon-cache] %s: used=%d attempted=%d evaluated=%d hit=%d set_iso_pattern=%d "
                "set_clip_reason=%d set_luts=%d notch=%d failed=%d\n",
                label, r.used, r.t.attempted, r.t.configure_evaluated, r.t.cache_hit, r.t.set_iso_pattern,
                r.t.set_clip_reason, r.t.set_luts, r.t.set_reduced_iso_notch, r.t.configure_failed);
}

void assertNoConfigureOutcome(const ExportRun & r)
{
    ASSERT_EQ(0, r.t.configure_evaluated);
    ASSERT_EQ(0, r.t.cache_hit);
    ASSERT_EQ(0, r.t.set_iso_pattern);
    ASSERT_EQ((int)LLRP_GPU_RECON_SET_CLIP_REASON_NONE, r.t.set_clip_reason);
    ASSERT_EQ(0, r.t.set_luts);
    ASSERT_EQ(0, r.t.set_reduced_iso_notch);
    ASSERT_EQ(0, r.t.configure_failed);
}

} // namespace

// T1 a-e: first run, identical run, pattern-only change, dims change, levels change.
TEST(DualIsoGpuConfigureCache, TheExportTelemetryNamesEachRunsConfigureOutcome)
{
    FakeBackendScope scope;
    ExportTrustedEnvScope env;

    // a. a fresh backend: the full configure, set_clip reason "first"
    const ExportRun first = exportRun(configureState(1));
    printExportRun("first", first);
    ASSERT_EQ(1, first.used);
    ASSERT_EQ(1, first.t.attempted);
    ASSERT_EQ(1, first.t.configure_evaluated);
    ASSERT_EQ(0, first.t.cache_hit);
    ASSERT_EQ(0, first.t.set_iso_pattern);
    ASSERT_EQ((int)LLRP_GPU_RECON_SET_CLIP_REASON_FIRST, first.t.set_clip_reason);
    ASSERT_EQ(1, first.t.set_luts);
    ASSERT_EQ(0, first.t.configure_failed);

    // b. the same state again: a cache hit, no configure call
    const uint64_t clipBefore = llrpGpuPlaybackReconSetClipCount();
    const uint64_t lutsBefore = llrpGpuPlaybackReconSetLutsCount();
    const uint64_t patternBefore = llrpGpuPlaybackReconSetIsoPatternCount();
    const ExportRun hit = exportRun(configureState(2));
    printExportRun("hit", hit);
    ASSERT_EQ(1, hit.used);
    ASSERT_EQ(1, hit.t.configure_evaluated);
    ASSERT_EQ(1, hit.t.cache_hit);
    ASSERT_EQ(0, hit.t.set_iso_pattern);
    ASSERT_EQ((int)LLRP_GPU_RECON_SET_CLIP_REASON_NONE, hit.t.set_clip_reason);
    ASSERT_EQ(0, hit.t.set_luts);
    ASSERT_EQ(0, hit.t.configure_failed);
    ASSERT_EQ(clipBefore, llrpGpuPlaybackReconSetClipCount());
    ASSERT_EQ(lutsBefore, llrpGpuPlaybackReconSetLutsCount());
    ASSERT_EQ(patternBefore, llrpGpuPlaybackReconSetIsoPatternCount());

    // c. only is_bright moves: one set_iso_pattern, no set_clip, no set_luts
    llrpGpuPlaybackReconState_t pattern = configureState(3);
    pattern.is_bright[1] = 0;
    pattern.is_bright[3] = 1;
    const ExportRun patternRun = exportRun(pattern);
    printExportRun("pattern", patternRun);
    ASSERT_EQ(1, patternRun.used);
    ASSERT_EQ(1, patternRun.t.configure_evaluated);
    ASSERT_EQ(0, patternRun.t.cache_hit);
    ASSERT_EQ(1, patternRun.t.set_iso_pattern);
    ASSERT_EQ((int)LLRP_GPU_RECON_SET_CLIP_REASON_NONE, patternRun.t.set_clip_reason);
    ASSERT_EQ(0, patternRun.t.set_luts);
    ASSERT_EQ(0, patternRun.t.configure_failed);

    // d. width/height move: set_clip reason "dims" and the LUT upload with it
    const ExportRun dims = exportRun(configureState(4, 8, 4));
    printExportRun("dims", dims);
    ASSERT_EQ(1, dims.used);
    ASSERT_EQ(1, dims.t.configure_evaluated);
    ASSERT_EQ(0, dims.t.cache_hit);
    ASSERT_EQ(0, dims.t.set_iso_pattern);
    ASSERT_EQ((int)LLRP_GPU_RECON_SET_CLIP_REASON_DIMS, dims.t.set_clip_reason);
    ASSERT_EQ(1, dims.t.set_luts);
    ASSERT_EQ(0, dims.t.configure_failed);

    // e. white_level moves at the same dims: set_clip reason "levels" and the LUT upload with it
    llrpGpuPlaybackReconState_t levels = configureState(5, 8, 4);
    levels.white_level = 60000;
    const ExportRun levelsRun = exportRun(levels);
    printExportRun("levels", levelsRun);
    ASSERT_EQ(1, levelsRun.used);
    ASSERT_EQ(1, levelsRun.t.configure_evaluated);
    ASSERT_EQ(0, levelsRun.t.cache_hit);
    ASSERT_EQ(0, levelsRun.t.set_iso_pattern);
    ASSERT_EQ((int)LLRP_GPU_RECON_SET_CLIP_REASON_LEVELS, levelsRun.t.set_clip_reason);
    ASSERT_EQ(1, levelsRun.t.set_luts);
    ASSERT_EQ(0, levelsRun.t.configure_failed);
}

// T1 f: a skipped export (GPU export disabled) reports no configure outcome, and a skip right after a GPU run does
// not keep the previous run's outcome.
TEST(DualIsoGpuConfigureCache, ASkippedExportReportsNoConfigureOutcome)
{
    FakeBackendScope scope;
    {
        ExportTrustedEnvScope env;
        const ExportRun gpu = exportRun(configureState(1));
        ASSERT_EQ(1, gpu.used);
        ASSERT_EQ(1, gpu.t.configure_evaluated);
    }
    ExportTrustedEnvScope disabled(false);
    const ExportRun skipped = exportRun(configureState(2));
    printExportRun("disabled", skipped);
    ASSERT_EQ(0, skipped.used);
    ASSERT_EQ(0, skipped.t.attempted);
    ASSERT_EQ((int)LLRP_GPU_EXPORT_SKIP_DISABLED, skipped.t.skip_code);
    assertNoConfigureOutcome(skipped);
}

// T1 g: a playback-route recon on the same thread between two export frames leaves the export telemetry alone, and
// the next export frame reports only its own run (here: the playback moved the backend's pattern, so the export
// frame pays a set_iso_pattern although its state equals the previous export frame's).
TEST(DualIsoGpuConfigureCache, APlaybackReconBetweenExportFramesDoesNotChangeTheExportTelemetry)
{
    FakeBackendScope scope;
    ExportTrustedEnvScope env;
    ASSERT_EQ(1, exportRun(configureState(1)).used);
    const ExportRun hit = exportRun(configureState(2));
    ASSERT_EQ(1, hit.t.cache_hit);

    llrpGpuPlaybackReconState_t playback = configureState(3);
    playback.is_bright[1] = 0;
    playback.is_bright[3] = 1;
    ASSERT_EQ(1, runState(playback));

    llrpGpuExportTelemetry_t afterPlayback = {};
    llrpGetLastGpuExportTelemetry(&afterPlayback);
    ASSERT_EQ(1, afterPlayback.configure_evaluated);
    ASSERT_EQ(1, afterPlayback.cache_hit);
    ASSERT_EQ(0, afterPlayback.set_iso_pattern);
    ASSERT_EQ((int)LLRP_GPU_RECON_SET_CLIP_REASON_NONE, afterPlayback.set_clip_reason);
    ASSERT_EQ(0, afterPlayback.set_luts);

    const ExportRun next = exportRun(configureState(4));
    printExportRun("after-playback", next);
    ASSERT_EQ(1, next.used);
    ASSERT_EQ(1, next.t.configure_evaluated);
    ASSERT_EQ(0, next.t.cache_hit);
    ASSERT_EQ(1, next.t.set_iso_pattern);
    ASSERT_EQ((int)LLRP_GPU_RECON_SET_CLIP_REASON_NONE, next.t.set_clip_reason);
    ASSERT_EQ(0, next.t.set_luts);
}

// T1 h: a refused configure. The fake's set_iso_pattern refuses a pattern value other than 0/1 (its failure seam);
// run_backend then configures in full through set_clip (reason "pattern"). Both calls are recorded and the refusal is
// configure_failed.
TEST(DualIsoGpuConfigureCache, ARefusedSetIsoPatternIsAConfigureFailureThatFallsBackToSetClip)
{
    FakeBackendScope scope;
    ExportTrustedEnvScope env;
    ASSERT_EQ(1, exportRun(configureState(1)).used);
    llrpGpuPlaybackReconState_t refused = configureState(2);
    refused.is_bright[1] = 2;
    const ExportRun r = exportRun(refused);
    printExportRun("refused-pattern", r);
    ASSERT_EQ(1, r.t.attempted);
    ASSERT_EQ(1, r.t.configure_evaluated);
    ASSERT_EQ(0, r.t.cache_hit);
    ASSERT_EQ(1, r.t.set_iso_pattern);
    ASSERT_EQ((int)LLRP_GPU_RECON_SET_CLIP_REASON_PATTERN, r.t.set_clip_reason);
    ASSERT_EQ(0, r.t.set_luts);
    ASSERT_EQ(1, r.t.configure_failed);
}

// Adversary pass a6c336c1 A1: the reduced-ISO notch flag is configure work too. A reduced playback run tells the
// backend notch=1; the next export run on the same clip and LUTs tells it notch=0. That run is not a cache hit.
TEST(DualIsoGpuConfigureCache, AnExportRunThatTellsTheNotchFlagIsNotACacheHit)
{
    FakeBackendScope scope;
    ExportTrustedEnvScope env;
    llrpGpuPlaybackReconState_t s = configureState(1);
    std::vector<uint16_t> input(16, 100);
    int rc = -99;
    ASSERT_EQ(1, llrpGpuPlaybackReconRunReducedNotchProbeForTesting(&s, input.data(),
                                                                     input.size() * sizeof(uint16_t), &rc));
    ASSERT_EQ(0, rc);
    uint64_t notchSetsBefore = 0;
    llrpFakeGpuBackendReducedIsoNotchStateForTesting(nullptr, nullptr, nullptr, &notchSetsBefore);

    const ExportRun r = exportRun(configureState(2));
    printExportRun("notch", r);
    uint64_t notchSetsAfter = 0;
    llrpFakeGpuBackendReducedIsoNotchStateForTesting(nullptr, nullptr, nullptr, &notchSetsAfter);
    ASSERT_EQ(notchSetsBefore + 1u, notchSetsAfter);
    ASSERT_EQ(1, r.used);
    ASSERT_EQ(1, r.t.configure_evaluated);
    ASSERT_EQ(0, r.t.set_iso_pattern);
    ASSERT_EQ((int)LLRP_GPU_RECON_SET_CLIP_REASON_NONE, r.t.set_clip_reason);
    ASSERT_EQ(0, r.t.set_luts);
    ASSERT_EQ(1, r.t.set_reduced_iso_notch);
    ASSERT_EQ(0, r.t.cache_hit);
    ASSERT_EQ(0, r.t.configure_failed);

    // and the next identical export run tells nothing: a hit
    const ExportRun again = exportRun(configureState(3));
    ASSERT_EQ(0, again.t.set_reduced_iso_notch);
    ASSERT_EQ(1, again.t.cache_hit);
}

// Adversary pass a6c336c1 A2: the recon event logger runs after the unlock, inside the export's run. A logger that runs
// a playback recon there (a nested run_backend on the same thread) must not replace the export run's own outcome.
namespace
{
int g_nestedPlaybackRuns = 0;
void runPlaybackInsideLogger(const char * line)
{
    (void)line;
    llrpSetGpuReconEventLogger(nullptr);
    ++g_nestedPlaybackRuns;
    (void)runState(configureState(2));
}
} // namespace

TEST(DualIsoGpuConfigureCache, APlaybackRunInsideTheEventLoggerDoesNotReplaceTheExportOutcome)
{
    FakeBackendScope scope;
    ExportTrustedEnvScope env;
    g_nestedPlaybackRuns = 0;
    llrpSetGpuReconEventLogger(&runPlaybackInsideLogger);
    const ExportRun r = exportRun(configureState(1));
    llrpSetGpuReconEventLogger(nullptr);
    printExportRun("nested-logger", r);
    ASSERT_EQ(1, g_nestedPlaybackRuns);
    ASSERT_EQ(1, r.used);
    ASSERT_EQ(1, r.t.configure_evaluated);
    ASSERT_EQ(0, r.t.cache_hit);
    ASSERT_EQ((int)LLRP_GPU_RECON_SET_CLIP_REASON_FIRST, r.t.set_clip_reason);
    ASSERT_EQ(1, r.t.set_luts);
}

// T1: the set_clip reason codes are fixed numbers (the export profile JSON writes their names): append-only.
static_assert(LLRP_GPU_RECON_SET_CLIP_REASON_NONE == 0, "set_clip reasons are append-only");
static_assert(LLRP_GPU_RECON_SET_CLIP_REASON_FIRST == 1, "set_clip reasons are append-only");
static_assert(LLRP_GPU_RECON_SET_CLIP_REASON_DIMS == 2, "set_clip reasons are append-only");
static_assert(LLRP_GPU_RECON_SET_CLIP_REASON_PATTERN == 3, "set_clip reasons are append-only");
static_assert(LLRP_GPU_RECON_SET_CLIP_REASON_LEVELS == 4, "set_clip reasons are append-only");
static_assert(LLRP_GPU_RECON_SET_CLIP_REASON_COUNT == 5, "set_clip reasons are append-only");

// A recreated backend (device-loss recovery, DLL reload, a new session) holds nothing: it is configured in full again.
TEST(DualIsoGpuConfigureCache, ARecreatedBackendIsConfiguredInFullAgain)
{
    int ok = 0;
    {
        FakeBackendScope scope;
        (void)configureWorkOf(configureState(1), &ok);
        ASSERT_EQ(1, ok);
        const Counts quiet = configureWorkOf(configureState(2), &ok);
        ASSERT_EQ(0u, quiet.setClip);
        ASSERT_EQ(0u, quiet.setLuts);
    }
    FakeBackendScope again;
    const Counts d = configureWorkOf(configureState(3), &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(1u, d.setClip);
    ASSERT_EQ(1u, d.setLuts);
}

// ---- the pattern-only configure (igpu_recon_set_iso_pattern) --------------------------------------------------

namespace
{

void setPattern(llrpGpuPlaybackReconState_t & s, int a, int b, int c, int d)
{
    s.is_bright[0] = a;
    s.is_bright[1] = b;
    s.is_bright[2] = c;
    s.is_bright[3] = d;
}

struct PatternState
{
    uint64_t setCalls;
    int lastRun[4];
};

PatternState patternState()
{
    PatternState p = {};
    llrpFakeGpuBackendIsoPatternStateForTesting(&p.setCalls, p.lastRun);
    return p;
}

} // namespace

// With the export present, a pattern-only change costs one set_iso_pattern and no set_clip or set_luts, and the
// backend's next run sees exactly the pattern that frame asked for (the pixels depend on it).
TEST(DualIsoGpuConfigureCache, APatternOnlyChangeIsOneSetIsoPatternAndTheRunSeesThatPattern)
{
    FakeBackendScope scope;
    int ok = 0;
    llrpGpuPlaybackReconState_t s = configureState(1);
    setPattern(s, 1, 1, 0, 0);
    (void)configureWorkOf(s, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(1, patternState().lastRun[0]);
    ASSERT_EQ(0, patternState().lastRun[3]);
    const int patterns[3][4] = { { 1, 0, 0, 1 }, { 0, 0, 1, 1 }, { 1, 1, 0, 0 } };
    for (int i = 0; i < 3; ++i)
    {
        llrpGpuPlaybackReconState_t t = configureState(uint64_t(2 + i));
        setPattern(t, patterns[i][0], patterns[i][1], patterns[i][2], patterns[i][3]);
        const uint64_t patternBefore = llrpGpuPlaybackReconSetIsoPatternCount();
        const Counts d = configureWorkOf(t, &ok);
        ASSERT_EQ(1, ok);
        ASSERT_EQ(0u, d.setClip);
        ASSERT_EQ(0u, d.setLuts);
        ASSERT_EQ(patternBefore + 1, llrpGpuPlaybackReconSetIsoPatternCount());
        const PatternState p = patternState();
        for (int k = 0; k < 4; ++k) ASSERT_EQ(patterns[i][k], p.lastRun[k]);
        // the same pattern again is quiet
        const uint64_t patternAfter = llrpGpuPlaybackReconSetIsoPatternCount();
        const Counts again = configureWorkOf(t, &ok);
        ASSERT_EQ(1, ok);
        ASSERT_EQ(0u, again.setClip);
        ASSERT_EQ(0u, again.setLuts);
        ASSERT_EQ(patternAfter, llrpGpuPlaybackReconSetIsoPatternCount());
    }
}

// A DLL without the export (an older build) takes the old set_clip for a pattern change, keeps the pattern right,
// and still does not re-upload the LUTs.
TEST(DualIsoGpuConfigureCache, ADllWithoutSetIsoPatternFallsBackToSetClipAndKeepsTheLuts)
{
    FakeBackendScope scope;
    int ok = 0;
    ASSERT_EQ(1, llrpSetFakeGpuBackendIsoPatternSymbolForTesting(0));
    llrpGpuPlaybackReconState_t s = configureState(1);
    setPattern(s, 1, 1, 0, 0);
    (void)configureWorkOf(s, &ok);
    ASSERT_EQ(1, ok);
    llrpGpuPlaybackReconState_t t = configureState(2);
    setPattern(t, 0, 1, 1, 0);
    const uint64_t patternBefore = llrpGpuPlaybackReconSetIsoPatternCount();
    const Counts d = configureWorkOf(t, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(1u, d.setClip);
    ASSERT_EQ(0u, d.setLuts);
    ASSERT_EQ(patternBefore, llrpGpuPlaybackReconSetIsoPatternCount());
    const PatternState p = patternState();
    ASSERT_EQ(0, p.lastRun[0]);
    ASSERT_EQ(1, p.lastRun[1]);
    ASSERT_EQ(1, p.lastRun[2]);
    ASSERT_EQ(0, p.lastRun[3]);
}

// A pattern change that arrives together with a geometry change is a set_clip (+ set_luts), never the pattern-only
// call, and leaves the backend holding the new pattern.
TEST(DualIsoGpuConfigureCache, AGeometryChangeWithANewPatternIsAFullSetClip)
{
    FakeBackendScope scope;
    int ok = 0;
    llrpGpuPlaybackReconState_t s = configureState(1);
    setPattern(s, 1, 1, 0, 0);
    (void)configureWorkOf(s, &ok);
    ASSERT_EQ(1, ok);
    llrpGpuPlaybackReconState_t t = configureState(2);
    t.black_level = 64;
    setPattern(t, 0, 0, 1, 1);
    const uint64_t patternBefore = llrpGpuPlaybackReconSetIsoPatternCount();
    const Counts d = configureWorkOf(t, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(1u, d.setClip);
    ASSERT_EQ(1u, d.setLuts);
    ASSERT_EQ(patternBefore, llrpGpuPlaybackReconSetIsoPatternCount());
    ASSERT_EQ(1, patternState().lastRun[2]);
    ASSERT_EQ(1, patternState().lastRun[3]);
}

// The pattern the key holds is the one last SENT: alternating A, B, A, B sends on every change and never otherwise.
TEST(DualIsoGpuConfigureCache, AnAlternatingPatternIsSentWheneverItChangesAndNeverOtherwise)
{
    FakeBackendScope scope;
    int ok = 0;
    uint64_t sends = 0;
    for (int i = 0; i < 8; ++i)
    {
        llrpGpuPlaybackReconState_t s = configureState(uint64_t(1 + i));
        if (i & 1) setPattern(s, 1, 0, 0, 1);
        else setPattern(s, 1, 1, 0, 0);
        const uint64_t before = llrpGpuPlaybackReconSetIsoPatternCount();
        const Counts d = configureWorkOf(s, &ok);
        ASSERT_EQ(1, ok);
        sends += llrpGpuPlaybackReconSetIsoPatternCount() - before;
        ASSERT_EQ(i == 0 ? 1u : 0u, d.setClip);
        ASSERT_EQ(i == 0 ? 1u : 0u, d.setLuts);
        ASSERT_EQ((i & 1) ? 0 : 1, patternState().lastRun[1]);
    }
    ASSERT_EQ(7u, sends);   // frames 1..7 each differ from the frame before
}

// The model check behind "pixels identical to MASTER": whatever the cache skips, the state the backend RUNS under
// (dims, levels, ISO pattern, LUT pointers, notch) is, on every one of 600 frames, exactly the state that frame's
// inputs describe. A random walk over the four ISO patterns with occasional level, LUT-set and dims changes, run both
// with the export present and with it absent (an older DLL).
namespace
{

struct Lcg
{
    uint32_t s;
    uint32_t next()
    {
        s = s * 1664525u + 1013904223u;
        return s >> 8;
    }
};

void checkEveryRunSawItsFramesState(bool exportPresent)
{
    FakeBackendScope scope;
    if (!exportPresent) ASSERT_EQ(1, llrpSetFakeGpuBackendIsoPatternSymbolForTesting(0));
    const int patterns[4][4] = { { 1, 1, 0, 0 }, { 1, 0, 0, 1 }, { 0, 0, 1, 1 }, { 0, 1, 1, 0 } };
    Lcg rng = { 12345u };
    int black = 100;
    int width = 4;
    const ConfigureLuts * luts = &g_luts;
    uint64_t quietFrames = 0;
    for (int frame = 0; frame < 600; ++frame)
    {
        const uint32_t r = rng.next();
        const int pattern = int(r & 3u);
        if ((r >> 4) % 23u == 0u) black = (black == 100) ? 64 : 100;
        if ((r >> 9) % 31u == 0u) luts = (luts == &g_luts) ? &g_lutsAlt : &g_luts;
        if ((r >> 14) % 47u == 0u) width = (width == 4) ? 8 : 4;
        llrpGpuPlaybackReconState_t s = configureState(uint64_t(frame), width, 4);
        s.black_level = black;
        setPattern(s, patterns[pattern][0], patterns[pattern][1], patterns[pattern][2], patterns[pattern][3]);
        s.raw2ev = luts->raw2ev;
        s.ev2raw = luts->ev2raw;
        s.mix_curve = luts->mix;
        s.fullres_curve = luts->fullres;
        s.randn05 = luts->randn;
        int ok = 0;
        const Counts d = configureWorkOf(s, &ok);
        ASSERT_EQ(1, ok);
        if (d.setClip == 0u && d.setLuts == 0u && d.notchSets == 0u) ++quietFrames;
        int w = 0, h = 0, bl = 0, wh = 0, notch = -1;
        int seen[4] = { -1, -1, -1, -1 };
        const void * raw2ev = nullptr;
        const void * ev2raw = nullptr;
        const void * mix = nullptr;
        const void * fullres = nullptr;
        const void * randn = nullptr;
        ASSERT_EQ(1, llrpFakeGpuBackendLastRunStateForTesting(&w, &h, &bl, &wh, seen, &raw2ev, &ev2raw, &mix,
                                                               &fullres, &randn, &notch));
        ASSERT_EQ(width, w);
        ASSERT_EQ(4, h);
        ASSERT_EQ(black, bl);
        ASSERT_EQ(65535, wh);
        for (int k = 0; k < 4; ++k) ASSERT_EQ(patterns[pattern][k], seen[k]);
        ASSERT_TRUE(raw2ev == luts->raw2ev);
        ASSERT_TRUE(ev2raw == luts->ev2raw);
        ASSERT_TRUE(mix == luts->mix);
        ASSERT_TRUE(fullres == luts->fullres);
        ASSERT_TRUE(randn == luts->randn);
        ASSERT_EQ(0, notch);
    }
    ASSERT_TRUE(quietFrames > 0u);   // the walk repeats a pattern often enough that skipping really happened
}

} // namespace

TEST(DualIsoGpuConfigureCache, EveryRunExecutesUnderExactlyItsFramesStateWithTheExportPresent)
{
    checkEveryRunSawItsFramesState(true);
}

TEST(DualIsoGpuConfigureCache, EveryRunExecutesUnderExactlyItsFramesStateWithTheExportAbsent)
{
    checkEveryRunSawItsFramesState(false);
}

// ---- r3: the three coverage gaps r2 listed ----------------------------------------------------------------------

// SEEK. Frame ids jump forward past frames never played and back to an earlier one. The backend holds the pattern
// last SENT, not the one of the previous frame id, so revisiting a pattern held earlier is a send, a far jump onto
// the pattern it already holds is not, and no seek ever costs a set_clip or a set_luts.
TEST(DualIsoGpuConfigureCache, ASeekToANonAdjacentFrameAndBackToAnEarlierPatternSendsExactlyTheChanges)
{
    FakeBackendScope scope;
    int ok = 0;
    const int A[4] = { 1, 1, 0, 0 };
    const int B[4] = { 1, 0, 0, 1 };
    const int C[4] = { 0, 0, 1, 1 };
    struct Step
    {
        uint64_t frameId;
        const int * pattern;
        unsigned expectSend;
    };
    const Step steps[] = {
        { 1, A, 0 },      // the first run is the full configure (set_clip + set_luts), not a pattern send
        { 2, B, 1 },
        { 3, A, 1 },
        { 500, C, 1 },    // seek forward over 496 frames never run
        { 501, C, 0 },
        { 2, B, 1 },      // seek back: a pattern held earlier (frame 2's) is sent again
        { 3, A, 1 },
        { 3, A, 0 },      // the same frame replayed (pause, step): nothing
        { 1200, A, 0 },   // far jump onto the pattern the backend already holds: nothing
        { 1199, B, 1 },   // a step backwards
        { 7, B, 0 },
    };
    uint64_t sends = 0;
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i)
    {
        llrpGpuPlaybackReconState_t s = configureState(steps[i].frameId);
        setPattern(s, steps[i].pattern[0], steps[i].pattern[1], steps[i].pattern[2], steps[i].pattern[3]);
        const uint64_t before = llrpGpuPlaybackReconSetIsoPatternCount();
        const Counts d = configureWorkOf(s, &ok);
        ASSERT_EQ(1, ok);
        const uint64_t sent = llrpGpuPlaybackReconSetIsoPatternCount() - before;
        sends += sent;
        ASSERT_EQ(i == 0 ? 1u : 0u, d.setClip);
        ASSERT_EQ(i == 0 ? 1u : 0u, d.setLuts);
        ASSERT_EQ(uint64_t(steps[i].expectSend), sent);
        // whatever the seek did, the run executed under that frame's own pattern
        const PatternState p = patternState();
        for (int k = 0; k < 4; ++k) ASSERT_EQ(steps[i].pattern[k], p.lastRun[k]);
    }
    ASSERT_EQ(6u, sends);
}

// NOTCH = 1 (the reduced route: reduced_iso_notch passed to the backend run). The sticky flag is told once per
// change of the flag and never per run, a moving pattern does not tell it again, and a return to the full-dims route
// (flag 0) and back are one set each.
TEST(DualIsoGpuConfigureCache, TheReducedIsoNotchIsToldOncePerChangeOfTheFlagNotOncePerRun)
{
    FakeBackendScope scope;
    std::vector<uint16_t> input(16, 100);
    int rc = -99;
    int lastFlag = -1;
    uint64_t withNotch = 0, withoutNotch = 0, notchSets = 0;
    uint64_t frame = 1;
    int badRuns = 0;   // a run that was refused or returned non-zero (minitest has no non-fatal check in a lambda)
    auto reduced = [&](int a, int b, int c, int d) -> Counts {
        llrpGpuPlaybackReconState_t s = configureState(frame++);
        setPattern(s, a, b, c, d);
        const Counts before = counts();
        rc = -99;
        const int used = llrpGpuPlaybackReconRunReducedNotchProbeForTesting(&s, input.data(),
                                                                             input.size() * sizeof(uint16_t), &rc);
        Counts delta = counts();
        delta.setClip -= before.setClip;
        delta.setLuts -= before.setLuts;
        delta.notchSets -= before.notchSets;
        if (used != 1 || rc != 0) ++badRuns;
        return delta;
    };
    auto full = [&](int a, int b, int c, int d) -> Counts {
        llrpGpuPlaybackReconState_t s = configureState(frame++);
        setPattern(s, a, b, c, d);
        int ok = 0;
        const Counts delta = configureWorkOf(s, &ok);
        if (ok != 1) ++badRuns;
        return delta;
    };

    Counts d = reduced(1, 1, 0, 0);   // the first reduced run: the full configure and the notch told as 1
    ASSERT_EQ(0, badRuns);
    ASSERT_EQ(1u, d.setClip);
    ASSERT_EQ(1u, d.setLuts);
    ASSERT_EQ(1u, d.notchSets);
    llrpFakeGpuBackendReducedIsoNotchStateForTesting(&lastFlag, &withNotch, &withoutNotch, &notchSets);
    ASSERT_EQ(1, lastFlag);
    ASSERT_EQ(1u, withNotch);

    for (int i = 0; i < 6; ++i)       // five more reduced runs, the pattern moving: no notch set, no clip, no LUTs
    {
        d = (i & 1) ? reduced(1, 1, 0, 0) : reduced(1, 0, 0, 1);
        ASSERT_EQ(0u, d.setClip);
        ASSERT_EQ(0u, d.setLuts);
        ASSERT_EQ(0u, d.notchSets);
    }
    llrpFakeGpuBackendReducedIsoNotchStateForTesting(&lastFlag, &withNotch, &withoutNotch, &notchSets);
    ASSERT_EQ(1, lastFlag);
    ASSERT_EQ(7u, withNotch);
    ASSERT_EQ(1u, notchSets);

    d = full(1, 0, 0, 1);             // back to full dims: the flag changes to 0, one set
    ASSERT_EQ(0u, d.setClip);
    ASSERT_EQ(0u, d.setLuts);
    ASSERT_EQ(1u, d.notchSets);
    llrpFakeGpuBackendReducedIsoNotchStateForTesting(&lastFlag, nullptr, &withoutNotch, &notchSets);
    ASSERT_EQ(0, lastFlag);
    ASSERT_EQ(1u, withoutNotch);
    d = full(1, 1, 0, 0);             // another full-dims run: no set
    ASSERT_EQ(0u, d.notchSets);

    d = reduced(1, 1, 0, 0);          // and back to reduced: the flag changes to 1, one set
    ASSERT_EQ(1u, d.notchSets);
    ASSERT_EQ(0u, d.setClip);
    ASSERT_EQ(0u, d.setLuts);
    d = reduced(1, 1, 0, 0);
    ASSERT_EQ(0u, d.notchSets);
    llrpFakeGpuBackendReducedIsoNotchStateForTesting(&lastFlag, nullptr, nullptr, &notchSets);
    ASSERT_EQ(1, lastFlag);
    ASSERT_EQ(3u, notchSets);         // 1 -> told once, 0 -> told, 1 -> told: three sets in 12 runs
    ASSERT_EQ(0, badRuns);
}

// DEVICE LOSS. A run fails (the injected failure a device-loss fault leaves behind), the device is gone, and the
// backend is recreated (the product tears the loaded backend down and a new one is created on the next frame).
// The first frame on the new backend is a full set_clip + set_luts + the notch told again: nothing the dead backend
// held is assumed, on the reduced route (notch 1) and on the full route (notch 0 is the new backend's default, still
// told once because the cache does not know it).
TEST(DualIsoGpuConfigureCache, TheFirstFrameAfterADeviceLossIsAFullSetClipSetLutsAndNotch)
{
    std::vector<uint16_t> input(16, 100);
    int rc = -99;
    int ok = 0;
    {
        FakeBackendScope scope;
        for (uint64_t f = 1; f <= 3; ++f)
        {
            llrpGpuPlaybackReconState_t s = configureState(f);
            rc = -99;
            ASSERT_EQ(1, llrpGpuPlaybackReconRunReducedNotchProbeForTesting(&s, input.data(),
                                                                             input.size() * sizeof(uint16_t), &rc));
            ASSERT_EQ(0, rc);
        }
        // the loss: the next run fails and the device is gone
        llrpFakeGpuBackendInjectRunFailureForTesting(-1, 0, "device-loss");
        llrpGpuPlaybackReconState_t failing = configureState(4);
        rc = 0;
        (void)llrpGpuPlaybackReconRunReducedNotchProbeForTesting(&failing, input.data(),
                                                                 input.size() * sizeof(uint16_t), &rc);
        ASSERT_NE(0, rc);
    }
    {
        FakeBackendScope recreated;
        llrpGpuPlaybackReconState_t s = configureState(5);
        const Counts before = counts();
        rc = -99;
        ASSERT_EQ(1, llrpGpuPlaybackReconRunReducedNotchProbeForTesting(&s, input.data(),
                                                                         input.size() * sizeof(uint16_t), &rc));
        ASSERT_EQ(0, rc);
        const Counts after = counts();
        ASSERT_EQ(1u, after.setClip - before.setClip);
        ASSERT_EQ(1u, after.setLuts - before.setLuts);
        ASSERT_EQ(1u, after.notchSets - before.notchSets);
        int lastFlag = -1;
        llrpFakeGpuBackendReducedIsoNotchStateForTesting(&lastFlag, nullptr, nullptr, nullptr);
        ASSERT_EQ(1, lastFlag);
        // and the frame after it is quiet again
        llrpGpuPlaybackReconState_t t = configureState(6);
        const Counts b = counts();
        ASSERT_EQ(1, llrpGpuPlaybackReconRunReducedNotchProbeForTesting(&t, input.data(),
                                                                         input.size() * sizeof(uint16_t), &rc));
        const Counts a = counts();
        ASSERT_EQ(0u, a.setClip - b.setClip);
        ASSERT_EQ(0u, a.setLuts - b.setLuts);
        ASSERT_EQ(0u, a.notchSets - b.notchSets);
    }
    {
        // the same loss followed by a full-dims first frame: full configure, notch told as 0
        FakeBackendScope fullRoute;
        const Counts first = configureWorkOf(configureState(7), &ok);
        ASSERT_EQ(1, ok);
        ASSERT_EQ(1u, first.setClip);
        ASSERT_EQ(1u, first.setLuts);
        ASSERT_EQ(1u, first.notchSets);
        int lastFlag = -1;
        llrpFakeGpuBackendReducedIsoNotchStateForTesting(&lastFlag, nullptr, nullptr, nullptr);
        ASSERT_EQ(0, lastFlag);
    }
}

// ---- LUT contents that change in place (sol r6 B3) -------------------------------------------------------------
// The cache key holds the LUT POINTERS, so a table rewritten at the same address was invisible to it, and a frame
// that also moved the ISO pattern skipped an upload the pre-cache code made. The state now carries lut_generation,
// which every writer of those tables changes; the backend uploads again when it moves.

extern "C" int llrpFakeGpuBackendDeviceLutEntryForTesting(int which, double * value);

#include "../../tools/gpu/backend/iso_pattern_alternate.h"

namespace
{

const char * const kLutNames[5] = { "raw2ev", "ev2raw", "mix_curve", "fullres_curve", "randn05" };

llrpGpuPlaybackReconState_t stateOnLive(ConfigureLuts & live, uint64_t frame, uint64_t generation)
{
    llrpGpuPlaybackReconState_t s = configureState(frame);
    s.raw2ev = live.raw2ev;
    s.ev2raw = live.ev2raw;
    s.mix_curve = live.mix;
    s.fullres_curve = live.fullres;
    s.randn05 = live.randn;
    s.lut_generation = generation;
    return s;
}

void rewriteInPlace(ConfigureLuts & live, int which)
{
    switch (which)
    {
    case 0: live.raw2ev[0] = 11; break;
    case 1: live.ev2raw[0] = 12; break;
    case 2: live.mix[0] = 0.5; break;
    case 3: live.fullres[0] = 0.25; break;
    case 4: live.randn[0] = 0.125f; break;
    }
}

double expectedEntry(int which)
{
    static const double v[5] = { 11.0, 12.0, 0.5, 0.25, 0.125 };
    return v[which];
}

// One key row: table `which` rewritten at the same address while the ISO pattern moves.
void inPlaceLutChangeRow(int which)
{
    std::printf("[dualiso-configure-cache] in-place rewrite of %s with a pattern change\n", kLutNames[which]);
    FakeBackendScope scope;
    ConfigureLuts live;
    int ok = 0;
    (void)configureWorkOf(stateOnLive(live, 1, 7), &ok);
    ASSERT_EQ(1, ok);
    double before = -1.0;
    ASSERT_EQ(1, llrpFakeGpuBackendDeviceLutEntryForTesting(which, &before));
    ASSERT_EQ(0.0, before);

    // the control: the pattern moves, nothing was rewritten -> still no upload (INV-1 stays)
    llrpGpuPlaybackReconState_t moved = stateOnLive(live, 2, 7);
    setPattern(moved, 1, 0, 0, 1);
    Counts d = configureWorkOf(moved, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(0u, d.setClip);
    ASSERT_EQ(0u, d.setLuts);

    // the writer rewrites the table in place and stamps the state; the pattern moves back in the same frame
    rewriteInPlace(live, which);
    llrpGpuPlaybackReconState_t s = stateOnLive(live, 3, 8);
    setPattern(s, 1, 1, 0, 0);
    d = configureWorkOf(s, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(0u, d.setClip);
    ASSERT_EQ(1u, d.setLuts);
    double after = -1.0;
    ASSERT_EQ(1, llrpFakeGpuBackendDeviceLutEntryForTesting(which, &after));
    ASSERT_EQ(expectedEntry(which), after);

    // and the next frame under the same stamp is quiet again
    d = configureWorkOf(stateOnLive(live, 4, 8), &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(0u, d.setClip);
    ASSERT_EQ(0u, d.setLuts);
}

} // namespace

TEST(DualIsoGpuConfigureCache, AnInPlaceRewriteOfRaw2evWithAPatternChangeUploadsTheNewContents)
{
    inPlaceLutChangeRow(0);
}

TEST(DualIsoGpuConfigureCache, AnInPlaceRewriteOfEv2rawWithAPatternChangeUploadsTheNewContents)
{
    inPlaceLutChangeRow(1);
}

TEST(DualIsoGpuConfigureCache, AnInPlaceRewriteOfTheMixCurveWithAPatternChangeUploadsTheNewContents)
{
    inPlaceLutChangeRow(2);
}

TEST(DualIsoGpuConfigureCache, AnInPlaceRewriteOfTheFullresCurveWithAPatternChangeUploadsTheNewContents)
{
    inPlaceLutChangeRow(3);
}

TEST(DualIsoGpuConfigureCache, AnInPlaceRewriteOfRandn05WithAPatternChangeUploadsTheNewContents)
{
    inPlaceLutChangeRow(4);
}

// A rewrite with no pattern change is the same key row: the stamp alone forces one set_luts and no set_clip.
TEST(DualIsoGpuConfigureCache, AnInPlaceRewriteWithoutAPatternChangeAlsoUploadsTheNewContents)
{
    FakeBackendScope scope;
    ConfigureLuts live;
    int ok = 0;
    (void)configureWorkOf(stateOnLive(live, 1, 7), &ok);
    ASSERT_EQ(1, ok);
    for (int which = 0; which < 5; ++which)
    {
        rewriteInPlace(live, which);
        const Counts d = configureWorkOf(stateOnLive(live, uint64_t(2 + which), uint64_t(8 + which)), &ok);
        ASSERT_EQ(1, ok);
        ASSERT_EQ(0u, d.setClip);
        ASSERT_EQ(1u, d.setLuts);
        double after = -1.0;
        ASSERT_EQ(1, llrpFakeGpuBackendDeviceLutEntryForTesting(which, &after));
        ASSERT_EQ(expectedEntry(which), after);
    }
}

// ---- the stamp must survive the Qt presentation path (adversary r7 A1) -----------------------------------------
// RenderFrameThread copies the prepared state's tables into an immutable snapshot (its own cache, keyed by the SOURCE
// table pointers), and MainWindow rebuilds the public state from that snapshot. A key that ignored the stamp there
// would serve a stale snapshot for tables rewritten in place, and a fresh snapshot allocated at a freed one's address
// would look unchanged to the backend. Those two files are not linked into the test binaries, so the wiring is pinned
// on their text (whitespace-insensitive), the way the console wiring tests pin theirs.
//
// DUALISO-CACHE-FAILURE-FIXTURES-1 (#934 r2 A1): the pins are COMMENT-AWARE. A whitespace-only squeeze kept comments, so
// a commented-out wiring line ("// key.lutGeneration = source.lut_generation;") still satisfied a positive pin, and a
// commented mention failed a negative one. Precedent: stripComments in tests/console/test_export_receipt_debayer_wiring.cpp
// (:95-103), which this extends with a lexer that skips string and char literals, so "//" or "/*" inside a literal is
// never taken for a comment. Order: splice backslash-newlines (as translation phase 2 does), strip comments, then drop
// whitespace, keeping one space where it separates two identifier or number tokens (r2 F1).
namespace
{

// Any byte >= 0x80 is part of a (UTF-8) identifier, and GCC accepts '$' in one (adversary pass 2 A3 on 3e90456c: an
// ASCII-only predicate let `αkey.lutGeneration=` satisfy a pin on `key.lutGeneration=`).
bool isIdentChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$'
        || static_cast<unsigned char>(c) >= 0x80;
}

bool isIdentStart(char c)
{
    return isIdentChar(c) && !(c >= '0' && c <= '9');
}

bool isDigitChar(char c)
{
    return c >= '0' && c <= '9';
}

// r6: true when the text emitted so far ends, at `pos`, in a directive's name: only blanks (a comment was emitted as a
// space) back to a `#` or `%:`, and only blanks before that back to a line start.
bool isDirectiveNameAt(const std::string & out, size_t pos)
{
    size_t k = pos;
    while (k > 0 && (out[k - 1] == ' ' || out[k - 1] == '\t' || out[k - 1] == '\f' || out[k - 1] == '\v')) --k;
    if (k >= 1 && out[k - 1] == '#') --k;
    else if (k >= 2 && out[k - 2] == '%' && out[k - 1] == ':') k -= 2;
    else return false;
    while (k > 0 && (out[k - 1] == ' ' || out[k - 1] == '\t' || out[k - 1] == '\f' || out[k - 1] == '\v')) --k;
    return k == 0 || out[k - 1] == '\n' || out[k - 1] == '\r';
}

// literalsAsEmpty: a string or char literal is emitted as its quotes only ("" / ''), so a positive code pin cannot be
// satisfied by text inside a literal (adversary A3 on fde3d21b). Raw strings are emitted as R"" the same way.
// r8: `refusal` receives the first reason the text cannot be read the way the compiler reads it (see the header-name
// rule below); squeezeText then refuses the whole text.
std::string spliceAndStripComments(const std::string & in, bool literalsAsEmpty = false, std::string * refusal = nullptr)
{
    // Translation phase 2. GCC also splices a backslash followed by spaces or tabs before the newline (it warns
    // "backslash and newline separated by space"), so that form is spliced too (adversary A2 on fde3d21b).
    // origOf[k] is the index in `in` of spliced[k], so a raw string can be read from the ORIGINAL text: the standard
    // reverts phase-2 splices inside a raw string literal (adversary pass 2 A2 on 3e90456c: a global splice manufactured
    // an early )tag" terminator).
    std::string spliced;
    std::vector<size_t> origOf;
    spliced.reserve(in.size());
    origOf.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i)
    {
        if (in[i] == '\\')
        {
            size_t j = i + 1;
            while (j < in.size() && (in[j] == ' ' || in[j] == '\t' || in[j] == '\f' || in[j] == '\v')) ++j;
            // A line ends at LF, CRLF or a lone CR (GCC reads all three as a newline; r2 F2, adversary pass 3 A2).
            if (j < in.size() && (in[j] == '\n' || in[j] == '\r'))
            {
                if (in[j] == '\r' && j + 1 < in.size() && in[j + 1] == '\n') ++j;
                i = j;
                continue;
            }
        }
        spliced.push_back(in[i]);
        origOf.push_back(i);
    }
    std::string out;
    out.reserve(spliced.size());
    size_t i = 0;
    const size_t n = spliced.size();
    // r3 F1 (r2 adversary pass 6 A1 on 8f651de3): an identifier right after a literal's closing quote is that literal's
    // ud-suffix ("x"R, 'x'R, R"(x)"_s), one pp-token with it, so it is emitted verbatim and can never start a raw-string
    // (R, LR, uR, UR, u8R) or any other literal prefix: `"x"R"tag(x"; // )tag" key...` is "x"R, then the ordinary string
    // "tag(x", then a line comment.
    const auto emitUdSuffix = [&]() {
        if (i < n && isIdentStart(spliced[i]))
            while (i < n && isIdentChar(spliced[i])) out.push_back(spliced[i++]);
    };
    while (i < n)
    {
        const char c = spliced[i];
        // An identifier is one token; when it is a raw-string prefix (R, LR, uR, UR, u8R) directly followed by a
        // quote, the raw string runs to )delim" whatever it contains (adversary A1 on fde3d21b). Its delimiter and body
        // are read from the original text, unspliced; '"' is a legal d-char (adversary pass 2 A1 on 3e90456c).
        if (isIdentStart(c))
        {
            size_t j = i;
            while (j < n && isIdentChar(spliced[j])) ++j;
            const std::string ident = spliced.substr(i, j - i);
            out += ident;
            i = j;
            // r8 (key3 r7 blocker V3-V5; FAIL CLOSED, replacing the r6 opaque header-name token): the compiler forms a
            // header-name only in an executed `#include` (`include_next`, `import`) or an evaluated `#if`/`#elif`
            // `__has_include(`; in a skipped group, an unevaluated #elif or a #define body the same text is ordinary
            // tokens, where `/*` opens a comment and a quote opens a literal. These guards cannot tell those contexts
            // apart, so they do not lex a header-name at all. Instead a candidate is REFUSED (the whole text reads RED,
            // with a typed message) unless both readings agree on it: it closes on its own line, and a `<...>` holds no
            // comment opener and no quote, and a `"..."` holds no backslash. `__has_include` is refused anywhere but an
            // `#if`/`#elif` line. A candidate that is not refused is then lexed as ordinary tokens, which reads it the
            // same as a header-name.
            if (refusal != nullptr && refusal->empty()
                && (ident == "__has_include" || ident == "__has_include_next"
                    || ((ident == "include" || ident == "include_next" || ident == "import")
                        && isDirectiveNameAt(out, out.size() - ident.size()))))
            {
                if (ident[0] == '_')
                {
                    // the logical line so far, in the lexed view (a comment is one space there)
                    const size_t nameAt = out.size() - ident.size();
                    size_t ls = out.find_last_of("\r\n", nameAt == 0 ? 0 : nameAt - 1);
                    ls = (ls == std::string::npos || nameAt == 0) ? 0 : ls + 1;
                    size_t p = ls;
                    const auto blanks = [&]() {
                        while (p < nameAt && (out[p] == ' ' || out[p] == '\t' || out[p] == '\f' || out[p] == '\v')) ++p;
                    };
                    blanks();
                    bool ifLine = false;
                    if (p < nameAt && (out[p] == '#' || out.compare(p, 2, "%:") == 0))
                    {
                        p += out[p] == '#' ? 1 : 2;
                        blanks();
                        for (const char * word : { "if", "elif" })
                        {
                            const size_t len = std::strlen(word);
                            if (out.compare(p, len, word) == 0 && p + len <= nameAt
                                && (p + len == out.size() || !isIdentChar(out[p + len])))
                                ifLine = true;
                        }
                    }
                    if (!ifLine) *refusal = ident + " outside an #if/#elif line";
                }
                size_t k = i;
                // r6 iteration 1 (pass 11 A2 on 647f60db): a block comment between the name, the `(` and the
                // header-name is a space
                const auto skipBlanks = [&]() {
                    for (;;)
                    {
                        if (k < n && (spliced[k] == ' ' || spliced[k] == '\t' || spliced[k] == '\f' || spliced[k] == '\v'))
                        {
                            ++k;
                            continue;
                        }
                        if (k + 1 < n && spliced[k] == '/' && spliced[k + 1] == '*')
                        {
                            const size_t end = spliced.find("*/", k + 2);
                            if (end == std::string::npos) return;   // unterminated: the comment branch takes it
                            k = end + 2;
                            continue;
                        }
                        return;
                    }
                };
                skipBlanks();
                bool headerNameNext = true;
                if (ident[0] == '_')
                {
                    if (k < n && spliced[k] == '(') { ++k; skipBlanks(); }
                    else headerNameNext = false;
                }
                if (refusal->empty() && headerNameNext && k < n && (spliced[k] == '<' || spliced[k] == '"'))
                {
                    const char close = spliced[k] == '<' ? '>' : '"';
                    size_t e = k + 1;
                    while (e < n && spliced[e] != close && spliced[e] != '\n' && spliced[e] != '\r') ++e;
                    const bool closed = e < n && spliced[e] == close;
                    const std::string body = spliced.substr(k + 1, e - (k + 1));
                    const bool risky = close == '>'
                                           ? (body.find("/*") != std::string::npos || body.find("//") != std::string::npos
                                              || body.find('"') != std::string::npos || body.find('\'') != std::string::npos)
                                           : body.find('\\') != std::string::npos;
                    if (!closed) *refusal = "a header-name after " + ident + " is not closed on its line";
                    else if (risky) *refusal = "a header-name after " + ident + " holds a comment opener, quote or backslash";
                }
                continue;   // the candidate, if any, is lexed as ordinary tokens from `i`
            }
            if (i < n && spliced[i] == '"'
                && (ident == "R" || ident == "LR" || ident == "uR" || ident == "UR" || ident == "u8R"))
            {
                const size_t quote = origOf[i];
                size_t k = quote + 1;
                while (k < in.size() && k - (quote + 1) < 16 && in[k] != '(' && in[k] != ')' && in[k] != '\\'
                       && in[k] != ' ' && in[k] != '\t' && in[k] != '\v' && in[k] != '\f' && in[k] != '\r'
                       && in[k] != '\n')
                    ++k;
                if (k < in.size() && in[k] == '(')
                {
                    const std::string closing = ")" + in.substr(quote + 1, k - (quote + 1)) + "\"";
                    const size_t end = in.find(closing, k + 1);
                    const size_t stopOrig = (end == std::string::npos) ? in.size() : end + closing.size();
                    if (literalsAsEmpty) out += "\"\"";
                    else
                    {
                        // r5 (adversary pass 9 A2 sibling): a raw string's line ends are literal text, not line ends,
                        // so a `#include` line INSIDE the raw body never reads as a directive in the source view. The
                        // squeeze treats a space and a newline alike everywhere else.
                        std::string body = in.substr(quote, stopOrig - quote);
                        for (char & b : body)
                            if (b == '\n' || b == '\r') b = ' ';
                        out += body;
                    }
                    i = size_t(std::lower_bound(origOf.begin() + std::ptrdiff_t(i), origOf.end(), stopOrig)
                               - origOf.begin());
                    if (end != std::string::npos) emitUdSuffix();   // after )delim"
                }
            }
            continue;
        }
        // A pp-number is one token, so a C++14 digit separator (1'000, 0xFF'FF) never opens a char literal
        // (adversary A1 on fde3d21b).
        if (isDigitChar(c) || (c == '.' && i + 1 < n && isDigitChar(spliced[i + 1])))
        {
            size_t j = i + 1;
            while (j < n)
            {
                const char d = spliced[j];
                if (isIdentChar(d) || d == '.') ++j;
                else if (d == '\'' && j + 1 < n && isIdentChar(spliced[j + 1])) ++j;
                else if ((d == '+' || d == '-') && (spliced[j - 1] == 'e' || spliced[j - 1] == 'E'
                                                    || spliced[j - 1] == 'p' || spliced[j - 1] == 'P')) ++j;
                else break;
            }
            out += spliced.substr(i, j - i);
            i = j;
            continue;
        }
        if (c == '"' || c == '\'')
        {
            out.push_back(c);
            ++i;
            while (i < n)
            {
                const char d = spliced[i++];
                if (d == '\\' && i < n)
                {
                    if (!literalsAsEmpty)
                    {
                        out.push_back(d);
                        out.push_back(spliced[i]);
                    }
                    ++i;
                    continue;
                }
                if (d == c || d == '\n' || d == '\r')   // closed, or an unterminated literal ends at its line
                {
                    out.push_back(d);
                    if (d == c) emitUdSuffix();   // after the closing quote
                    break;
                }
                if (!literalsAsEmpty) out.push_back(d);
            }
            continue;
        }
        if (c == '/' && i + 1 < spliced.size() && spliced[i + 1] == '/')
        {
            // a lone CR ends the line comment too, so live code after it stays (r2 F2, adversary pass 3 A2)
            while (i < spliced.size() && spliced[i] != '\n' && spliced[i] != '\r') ++i;
            continue;
        }
        if (c == '/' && i + 1 < spliced.size() && spliced[i + 1] == '*')
        {
            const size_t end = spliced.find("*/", i + 2);
            i = (end == std::string::npos) ? spliced.size() : end + 2;
            out.push_back(' ');   // a block comment separates tokens
            continue;
        }
        out.push_back(c);
        ++i;
    }
    return out;
}

// Whitespace is dropped, EXCEPT that one space is kept where it separates two identifier/number tokens: the token
// boundary is decided before the whitespace goes (r2 F1). Without it `else key.x=...` and the single identifier
// `elsekey.x=...` squeezed to the same text, so hasToken could not tell a keyword from an identifier prefix (sol r1,
// key3 r1, adversary pass 3 A1 on 6ebd2080: `dokey`, `elsekey`, `dodestination`, `elsedestination`). So
// `struct LutSnapshotKey {` reads `struct LutSnapshotKey{` and `return 4;` reads `return 4;`.
// The Qt 5 branch builds with -std=c++14 / -std=c++11 (MLVApp.pro :12, :128, :176), where translation phase 1 replaces
// trigraphs, so a line comment ending in the backslash trigraph (two '?' then '/') continues there but not under C++17. Rather than lex two dialects, a
// text holding any trigraph is refused: squeezeText returns an empty string, so every reader's `!empty()` check goes RED
// (r2 adversary pass 4 A2 on f302acdb). The guarded files hold none.
bool containsTrigraph(const std::string & text)
{
    for (size_t at = text.find("??"); at != std::string::npos; at = text.find("??", at + 1))
    {
        if (at + 2 < text.size() && std::strchr("=/'()!<>-", text[at + 2]) != nullptr) return true;
    }
    return false;
}

std::string squeezeText(const std::string & rawText, bool literalsAsEmpty = false)
{
    // r5 (adversary pass 9 A1 on 18b99f93): GCC skips a UTF-8 byte order mark at the start of a file, so a directive
    // right after it is still at its line start. Drop it first, or `\xEF\xBB\xBF#pragma (pin)` reads as code.
    const std::string text = rawText.compare(0, 3, "\xEF\xBB\xBF") == 0 ? rawText.substr(3) : rawText;
    if (containsTrigraph(text)) return std::string();
    // r6 iteration 2 (pass 12 A1 on 5a80f00e): GCC ignores a NUL byte, so `\` NUL newline is still a splice. Rather
    // than model which bytes GCC drops, a text holding any NUL is refused like a trigraph (the guarded files hold none).
    if (text.find('\0') != std::string::npos) return std::string();
    std::string refusal;
    const std::string code = spliceAndStripComments(text, literalsAsEmpty, &refusal);
    if (!refusal.empty())
    {
        std::printf("[dualiso-configure-cache] wiring text refused: %s\n", refusal.c_str());
        return std::string();
    }
    std::string out;
    out.reserve(code.size());
    bool pendingSpace = false;
    // A preprocessor directive ends at its (spliced) line end, so that newline is kept: `#define keyboard 1` then
    // `key.x=...` must not read `1 key.x=...` (the next line starts its own statement).
    bool atLineStart = true;
    bool inDirective = false;
    for (size_t k = 0; k < code.size(); ++k)
    {
        const char c = code[k];
        if (c == '\r' || c == '\n')
        {
            if (inDirective && (out.empty() || out.back() != '\n')) out.push_back('\n');
            inDirective = false;
            atLineStart = true;
            pendingSpace = true;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\f' || c == '\v')
        {
            pendingSpace = true;
            continue;
        }
        // r5 F1: a directive also STARTS its own squeezed line, so each squeezed line is either one whole directive or
        // a run of code, and hasToken can tell which by the line's first character (`#` or `%:`).
        if (atLineStart && (c == '#' || (c == '%' && k + 1 < code.size() && code[k + 1] == ':')))
        {
            inDirective = true;
            if (!out.empty() && out.back() != '\n') out.push_back('\n');
        }
        atLineStart = false;
        if (pendingSpace && !out.empty() && isIdentChar(out.back()) && isIdentChar(c)) out.push_back(' ');
        pendingSpace = false;
        out.push_back(c);
    }
    return out;
}

std::string squeezedSource(const char * relativePath)
{
    QFile file(repo_file_path(QString::fromLatin1(relativePath)));
    if (!file.open(QIODevice::ReadOnly)) return std::string();
    const QByteArray bytes = file.readAll();
    return squeezeText(std::string(bytes.constData(), size_t(bytes.size())));
}

// The same, with every literal's contents dropped: the view the CODE pins read (a mention inside a string is not code).
std::string squeezedCode(const char * relativePath)
{
    QFile file(repo_file_path(QString::fromLatin1(relativePath)));
    if (!file.open(QIODevice::ReadOnly)) return std::string();
    const QByteArray bytes = file.readAll();
    return squeezeText(std::string(bytes.constData(), size_t(bytes.size())), true);
}

bool has(const std::string & text, const char * needle)
{
    return text.find(needle) != std::string::npos;
}

// A POSITIVE code pin: the needle must start a token of its own, so `decoy_key.lutGeneration=...`, `dokey.lutGeneration=`,
// `other.key.lutGeneration=...`, `p->key.lutGeneration=...` or `ns::key.lutGeneration=...` does not satisfy a pin on
// `key.lutGeneration=...` (adversary A3 on fde3d21b; r2 F1/F2). The squeeze keeps one space between two identifier
// tokens, so an identifier character right before the match always means the match is the tail of a longer identifier.
// After a kept space, the token before must be `else`, `do` or `return` (adversary pass 2 A4 on 3e90456c; `return
// key.x = ...` still assigns, r2 adversary pass 4 A3). Negative pins keep the plain has(), which is the stricter reading
// for them.
//
// A squeezed text that #defines any identifier the needle names does not satisfy it (the r6 raw-text scan,
// rawTextDefinesAPinIdentifier, also catches a define the lexer misreads): `#define key (decoy)` turns the literal pin
// into an assignment to something else (r2 adversary pass 4 A1 on f302acdb). Macros that DISCARD their argument and
// `#if 0` blocks are the dead-code class (successor DUALISO-WIRING-GUARD-DEAD-CODE-1), not handled here.
bool definesAPinIdentifier(const std::string & text, const char * needle)
{
    const std::string pin(needle);
    for (size_t i = 0; i < pin.size();)
    {
        if (!isIdentStart(pin[i]))
        {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < pin.size() && isIdentChar(pin[j])) ++j;
        // `%:` is the digraph for `#` (r2 adversary pass 5 A1 on 619073d5); the `??=` trigraph is refused by squeezeText
        for (const char * hash : { "#", "%:" })
        {
            const std::string directive = std::string(hash) + "define " + pin.substr(i, j - i);
            for (size_t at = text.find(directive); at != std::string::npos; at = text.find(directive, at + 1))
            {
                const size_t after = at + directive.size();
                if (after >= text.size() || !isIdentChar(text[after])) return true;
            }
        }
        i = j;
    }
    return false;
}

// r5 F1 (adversary pass 8 A1 on 6de132a7): a match on a preprocessor directive line is directive text, never the pin's
// code. The squeeze puts every directive on a squeezed line of its own (a newline before it and after it), so the line
// holding `at` is a directive exactly when its first character is `#` or the `%:` digraph. That one rule covers a
// header-name (`#include <..>`, `__has_include(<..>)`; one the compiler could read differently is refused since r8),
// an unknown `#pragma`, `#error`,
// `#warning` and `#line`. A pin
// inside a `#define` body is refused too: that fails closed (the guarded files assign the pins in plain code).
bool onDirectiveLine(const std::string & text, size_t at)
{
    const size_t newline = at == 0 ? std::string::npos : text.rfind('\n', at - 1);
    const size_t lineStart = newline == std::string::npos ? 0 : newline + 1;
    return text.compare(lineStart, 1, "#") == 0 || text.compare(lineStart, 2, "%:") == 0;
}

// ---- r6 FAIL CLOSED (r5 adversary pass 10 A1, A2; sol r5 blockers) -----------------------------------------------
// The guards do not try to out-lex the preprocessor. A pin match is refused when a preprocessor directive sits inside
// the match's guarded block: the outermost brace block around it that is not a namespace or extern "C" scope (a
// function body, or a class body in a header). A `#define`, `#undef`, `#if`, `#include` or `__has_include` there can
// redirect or hide what the pin reads, so the pin goes RED with a typed message. The guarded product blocks hold none.
bool lineIsDirective(const std::string & text, size_t lineStart)
{
    return text.compare(lineStart, 1, "#") == 0 || text.compare(lineStart, 2, "%:") == 0;
}

bool isScopeBlockOpener(const std::string & text, size_t open)
{
    size_t b = open;
    while (b > 0 && text[b - 1] != ';' && text[b - 1] != '{' && text[b - 1] != '}'
           && !(b >= 2 && ((text[b - 2] == '<' && text[b - 1] == '%') || (text[b - 2] == '%' && text[b - 1] == '>'))))
        --b;
    std::string head = text.substr(b, open - b);
    for (;;)
    {
        size_t s = 0;
        while (s < head.size() && (head[s] == '\n' || head[s] == ' ')) ++s;
        head.erase(0, s);
        if (!lineIsDirective(head, 0)) break;
        const size_t nl = head.find('\n');
        head = nl == std::string::npos ? std::string() : head.substr(nl + 1);
    }
    const auto startsWord = [&](const char * w) {
        const size_t len = std::strlen(w);
        return head.compare(0, len, w) == 0 && (head.size() == len || !isIdentChar(head[len]));
    };
    // r6 iteration 1 (pass 11 A4 on 647f60db): only a bare linkage block `extern "C" {` is a scope; `extern "C" void
    // f() {` is a function body
    const bool linkageBlock = head.compare(0, 7, "extern\"") == 0 && head.find('"', 7) == head.size() - 1;
    return startsWord("namespace") || startsWord("inline namespace") || linkageBlock;
}

// The guarded block of `at`, as [open, close]; false when `at` is in no such block (file or namespace scope).
// Braces on a directive line are directive text and are not counted; an unclosed block runs to the end of the text.
bool guardedBlockOf(const std::string & text, size_t at, size_t & open, size_t & close)
{
    std::vector<size_t> stack;
    open = std::string::npos;
    close = std::string::npos;
    bool decided = false;
    bool lineStart = true;
    for (size_t k = 0; k < text.size(); ++k)
    {
        if (!decided && k >= at)
        {
            decided = true;
            for (const size_t o : stack)
            {
                if (!isScopeBlockOpener(text, o))
                {
                    open = o;
                    break;
                }
            }
            // r6 iteration 1: inside scope blocks only, the innermost one is the guarded block (fail closed)
            if (open == std::string::npos && !stack.empty()) open = stack.back();
            if (open == std::string::npos) return false;
        }
        const char c = text[k];
        if (lineStart && lineIsDirective(text, k))
        {
            const size_t nl = text.find('\n', k);
            if (nl == std::string::npos) break;
            k = nl;
            continue;   // lineStart stays true after the newline
        }
        lineStart = c == '\n';
        // r6 iteration 1 (pass 11 A1 on 647f60db): the `<%` and `%>` digraphs are braces
        const bool opens = c == '{' || (c == '<' && k + 1 < text.size() && text[k + 1] == '%');
        const bool closes = c == '}' || (c == '%' && k + 1 < text.size() && text[k + 1] == '>');
        if (opens)
        {
            stack.push_back(k);
            if (c == '<') ++k;
        }
        else if (closes && !stack.empty())
        {
            if (c == '%') ++k;
            const size_t o = stack.back();
            stack.pop_back();
            if (decided && o == open)
            {
                close = k;
                return true;
            }
        }
    }
    if (!decided || open == std::string::npos) return false;
    close = text.size();
    return true;
}

bool directiveInGuardedBlock(const std::string & text, size_t at, const char * needle)
{
    size_t open = 0;
    size_t close = 0;
    if (!guardedBlockOf(text, at, open, close)) return false;
    for (size_t nl = text.find('\n', open); nl != std::string::npos && nl + 1 < close; nl = text.find('\n', nl + 1))
    {
        if (lineIsDirective(text, nl + 1))
        {
            std::printf("[dualiso-configure-cache] wiring pin refused: preprocessor directive inside the guarded block "
                        "pin=%s\n", needle);
            return true;
        }
    }
    return false;
}

// Translation phase 2 only (the same splice rule as spliceAndStripComments), for the raw-text define scan.
std::string spliceOnly(const std::string & in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i)
    {
        if (in[i] == '\\')
        {
            size_t j = i + 1;
            while (j < in.size() && (in[j] == ' ' || in[j] == '\t' || in[j] == '\f' || in[j] == '\v')) ++j;
            if (j < in.size() && (in[j] == '\n' || in[j] == '\r'))
            {
                if (in[j] == '\r' && j + 1 < in.size() && in[j + 1] == '\n') ++j;
                i = j;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

// r6 (pass 10 A1, A2): `define` or `undef` followed by an identifier the pin names, ANYWHERE in the raw text -- in code,
// a comment, a literal or a header-name alike. The scan does not lex comments or literals, so no lexer desync can hide
// a redirect from it; a prose mention fails closed (the guarded files hold none).
bool rawTextDefinesAPinIdentifier(const std::string & raw, const char * needle)
{
    std::vector<std::string> ids;
    const std::string pin(needle);
    for (size_t i = 0; i < pin.size();)
    {
        if (!isIdentStart(pin[i]))
        {
            ++i;
            continue;
        }
        size_t j = i;
        while (j < pin.size() && isIdentChar(pin[j])) ++j;
        ids.push_back(pin.substr(i, j - i));
        i = j;
    }
    const std::string text = spliceOnly(raw);
    for (size_t k = 0; k < text.size();)
    {
        if (!isIdentChar(text[k]))
        {
            ++k;
            continue;
        }
        size_t j = k;
        while (j < text.size() && isIdentChar(text[j])) ++j;
        const std::string word = text.substr(k, j - k);
        k = j;
        if (word != "define" && word != "undef") continue;
        size_t m = j;
        for (;;)
        {
            while (m < text.size() && (text[m] == ' ' || text[m] == '\t' || text[m] == '\f' || text[m] == '\v')) ++m;
            if (text.compare(m, 2, "/*") != 0) break;
            const size_t end = text.find("*/", m + 2);
            m = end == std::string::npos ? text.size() : end + 2;
        }
        size_t e = m;
        while (e < text.size() && isIdentChar(text[e])) ++e;
        const std::string name = text.substr(m, e - m);
        if (std::find(ids.begin(), ids.end(), name) != ids.end())
        {
            std::printf("[dualiso-configure-cache] wiring pin refused: raw text holds %s %s pin=%s\n", word.c_str(),
                        name.c_str(), needle);
            return true;
        }
    }
    return false;
}

// A positive pin read without the token rule (an operator-led fragment like `&&lutGeneration==...`) still never
// matches directive text (r5 sibling sweep of pass 8 A1), and is refused when a directive sits in its guarded block (r6).
bool hasCode(const std::string & text, const char * needle)
{
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
    {
        if (!onDirectiveLine(text, at)) return !directiveInGuardedBlock(text, at, needle);
    }
    return false;
}

// The r5 reading without the r6 block rule, for a SOURCE view only (literal text kept, so braces cannot be counted).
bool hasCodeOutsideDirectives(const std::string & text, const char * needle)
{
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
    {
        if (!onDirectiveLine(text, at)) return true;
    }
    return false;
}

// A member count reads code matches only, so a directive copy cannot stand in for a removed member. A match with a
// directive in its guarded block makes the count size_t(-1), which no expected count equals (r6).
size_t countCode(const std::string & text, const char * needle)
{
    size_t n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
    {
        if (onDirectiveLine(text, at)) continue;
        if (directiveInGuardedBlock(text, at, needle)) return size_t(-1);
        ++n;
    }
    return n;
}

// A DIRECTIVE pin (`#include"x.h"`) must start its own squeezed line: `#error #include"x.h"` is not the include.
bool hasDirective(const std::string & text, const char * needle)
{
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
    {
        if (at == 0 || text[at - 1] == '\n') return true;
    }
    return false;
}

bool hasToken(const std::string & text, const char * needle)
{
    if (definesAPinIdentifier(text, needle)) return false;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
    {
        if (onDirectiveLine(text, at)) continue;
        // r6: a token match with a directive in its guarded block refuses the whole pin (fail closed)
        if (at == 0) return !directiveInGuardedBlock(text, at, needle);
        const char prev = text[at - 1];
        if (isIdentChar(prev)) continue;
        if (prev == ' ')
        {
            size_t begin = at - 1;
            while (begin > 0 && isIdentChar(text[begin - 1])) --begin;
            const std::string word = text.substr(begin, at - 1 - begin);
            if (word == "else" || word == "do" || word == "return") return !directiveInGuardedBlock(text, at, needle);
            continue;
        }
        if (prev == '.') continue;
        // r4 F1 (adversary pass 7 A1 on 2480101d): an identifier glued to a literal's closing quote is that literal's
        // ud-suffix (`""key` with `operator "" key` returning a decoy), one pp-token with it, never the pin's own token.
        // The squeeze drops whitespace after a quote, so a SPACED `"x" key.x=` reads the same; no statement can start
        // there either (a literal then an identifier is a syntax error), so both fail closed. A directive's line end is
        // kept, so `#include "a.h"` then the pin on the next line still matches.
        if (prev == '"' || prev == '\'') continue;
        if (prev == '>' && at >= 2 && text[at - 2] == '-') continue;
        if (prev == ':' && at >= 2 && text[at - 2] == ':') continue;
        return !directiveInGuardedBlock(text, at, needle);
    }
    return false;
}

std::string repoTextOf(const char * relativePath)
{
    QFile file(repo_file_path(QString::fromLatin1(relativePath)));
    if (!file.open(QIODevice::ReadOnly)) return std::string();
    const QByteArray bytes = file.readAll();
    return std::string(bytes.constData(), size_t(bytes.size()));
}

// r6: the whole guard for one positive pin on a file's RAW text: no define/undef of a pin identifier anywhere in it,
// then the pin on the code view (which also refuses a directive in the guarded block).
bool tokenPinHoldsOnRaw(const std::string & raw, const char * needle)
{
    if (rawTextDefinesAPinIdentifier(raw, needle)) return false;
    const std::string code = squeezeText(raw, true);
    return !code.empty() && hasToken(code, needle);
}

bool codePinHoldsOnRaw(const std::string & raw, const char * needle)
{
    if (rawTextDefinesAPinIdentifier(raw, needle)) return false;
    const std::string code = squeezeText(raw, true);
    return !code.empty() && hasCode(code, needle);
}

size_t codePinCountOnRaw(const std::string & raw, const char * needle)
{
    if (rawTextDefinesAPinIdentifier(raw, needle)) return size_t(-1);
    const std::string code = squeezeText(raw, true);
    return code.empty() ? size_t(-1) : countCode(code, needle);
}

} // namespace

// The comment-aware squeeze on literal inputs: literals survive whole, comments go, live code stays.
TEST(DualIsoGpuConfigureCache, TheWiringGuardSqueezeStripsCommentsButNotLiteralsOrLiveCode)
{
    // "//" inside a string is not a comment
    ASSERT_TRUE(has(squeezeText("const char * s = \"a//b\"; k=1;\n"), "\"a//b\";k=1;"));
    // "/*" inside a string does not open a block comment, so the live k=1; after it stays
    ASSERT_TRUE(has(squeezeText("x = \"/*\"; k=1; y = \"*/\";\n"), "\"/*\";k=1;y=\"*/\";"));
    // a '"' char literal does not open a string
    ASSERT_TRUE(has(squeezeText("c = '\"'; k=1; d = '\"';\n"), "'\"';k=1;d='\"';"));
    // an escaped quote does not close the string early
    ASSERT_TRUE(has(squeezeText("s = \"q\\\"//\"; k=1;\n"), "\"q\\\"//\";k=1;"));
    // a backslash-continued line comment swallows the next physical line (LF and CRLF)
    ASSERT_TRUE(!has(squeezeText("// x \\\ny;\nz;\n"), "y;"));
    ASSERT_TRUE(has(squeezeText("// x \\\ny;\nz;\n"), "z;"));
    ASSERT_TRUE(!has(squeezeText("// x \\\r\ny;\r\nz;\r\n"), "y;"));
    // block and line comments are removed
    ASSERT_TRUE(!has(squeezeText("/* k=1; */\n"), "k=1;"));
    ASSERT_TRUE(!has(squeezeText("// k=1;\n"), "k=1;"));
    ASSERT_TRUE(!has(squeezeText("/*\n k=1;\n*/\n"), "k=1;"));
    // live code is kept, and whitespace is still squeezed out of it
    ASSERT_TRUE(has(squeezeText("k = 1;\n"), "k=1;"));
    ASSERT_TRUE(has(squeezeText("/* c */ k = 1; // tail\n"), "k=1;"));
    // adversary A1 on fde3d21b: a digit separator is part of its number, not a char literal, so the comment after
    // it is still a comment
    const char * pin = "key.lutGeneration=source.lut_generation;";
    ASSERT_TRUE(!has(squeezeText("(void)1'000; // key.lutGeneration = source.lut_generation;\n"), pin));
    ASSERT_TRUE(!has(squeezeText("(void)0xFF'FF; // key.lutGeneration = source.lut_generation;\n"), pin));
    ASSERT_TRUE(has(squeezeText("x = 1'000; k=1;\n"), "x=1'000;k=1;"));
    // adversary A1 on fde3d21b: a raw string runs to )delim" whatever it holds (a lone quote included)
    ASSERT_TRUE(!has(squeezeText("(void)R\"tag(\")tag\"; // key.lutGeneration = source.lut_generation;\n"), pin));
    ASSERT_TRUE(has(squeezeText("s = R\"(a//b)\"; k=1;\n"), "R\"(a//b)\";k=1;"));
    ASSERT_TRUE(has(squeezeText("s = u8R\"x(/*)x\"; k=1;\n"), "u8R\"x(/*)x\";k=1;"));
    // prefixed char and string literals still lex as literals
    ASSERT_TRUE(has(squeezeText("c = L'\"'; k=1; s = u8\"//\"; j=2;\n"), "L'\"';k=1;s=u8\"//\";j=2;"));
    // adversary A2 on fde3d21b: a backslash, spaces or tabs, then the newline is still a continuation (GCC splices it)
    ASSERT_TRUE(!has(squeezeText("// disabled \\ \nkey.lutGeneration = source.lut_generation;\n"), pin));
    ASSERT_TRUE(!has(squeezeText("// disabled \\\t \r\nkey.lutGeneration = source.lut_generation;\r\n"), pin));
    // adversary A3 on fde3d21b: a positive pin needs its own token, and the code view does not read literal contents
    ASSERT_TRUE(!hasToken(squeezeText("auto decoy_key = key; decoy_key.lutGeneration = source.lut_generation;\n"), pin));
    ASSERT_TRUE(!hasToken(squeezeText("other.key.lutGeneration = source.lut_generation;\n"), pin));
    ASSERT_TRUE(!hasToken(squeezeText("p->key.lutGeneration = source.lut_generation;\n"), pin));
    ASSERT_TRUE(!hasToken(squeezeText("(void)\"key.lutGeneration = source.lut_generation;\";\n", true), pin));
    ASSERT_TRUE(hasToken(squeezeText("{ key.lutGeneration = source.lut_generation; }\n", true), pin));
    ASSERT_TRUE(hasToken(squeezeText("key.lutGeneration = source.lut_generation;\n", true), pin));
    // adversary pass 2 A1 on 3e90456c: '"' is a legal raw-string d-char, so R""(...)"" is one raw literal
    ASSERT_TRUE(!hasToken(squeezeText("(void)R\"\"(key.lutGeneration = source.lut_generation;)\"\";\n", true), pin));
    ASSERT_TRUE(hasToken(squeezeText("(void)R\"\"(x)\"\"; key.lutGeneration = source.lut_generation;\n", true), pin));
    // adversary pass 2 A2 on 3e90456c: no splice inside a raw string, so a backslash-newline there cannot make an early
    // )tag" terminator
    ASSERT_TRUE(!hasToken(squeezeText("(void)R\"tag()ta\\\ng\"; key.lutGeneration = source.lut_generation; )tag\";\n",
                                      true),
                          pin));
    ASSERT_TRUE(hasToken(squeezeText("(void)R\"tag(a\\\nb)tag\"; key.lutGeneration = source.lut_generation;\n", true),
                         pin));
    // adversary pass 2 A3 on 3e90456c: a UTF-8 (or '$') identifier prefix is part of the identifier
    ASSERT_TRUE(!hasToken(squeezeText("auto \xCE\xB1" "key = key; \xCE\xB1" "key.lutGeneration = source.lut_generation;\n",
                                      true),
                          pin));
    ASSERT_TRUE(!hasToken(squeezeText("auto $key = key; $key.lutGeneration = source.lut_generation;\n", true), pin));
    // adversary pass 2 A4 on 3e90456c: a live assignment right after `else` or `do` still counts
    ASSERT_TRUE(hasToken(squeezeText("if (false) {} else key.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(hasToken(squeezeText("do key.lutGeneration = source.lut_generation; while (0);\n", true), pin));
    ASSERT_TRUE(!hasToken(squeezeText("myelse key.lutGeneration = source.lut_generation;\n", true), pin));
    // r2 F1 (sol r1, key3 r1, adversary pass 3 A1 on 6ebd2080): an identifier that merely BEGINS with do/else is one
    // token, not a keyword plus the pin's identifier
    ASSERT_TRUE(!hasToken(squeezeText("auto dokey = key; dokey.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(!hasToken(squeezeText("auto elsekey = key; elsekey.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(!hasToken(squeezeText("// key.lutGeneration = source.lut_generation;\n"
                                      "auto dokey = key; dokey.lutGeneration = source.lut_generation;\n",
                                      true),
                          pin));
    const char * destinationPin = "destination.lutGeneration=source.lut_generation;";
    ASSERT_TRUE(!hasToken(squeezeText("auto dodestination = destination; dodestination.lutGeneration = source.lut_generation;\n",
                                      true),
                          destinationPin));
    ASSERT_TRUE(!hasToken(squeezeText("auto elsedestination = destination; elsedestination.lutGeneration = "
                                      "source.lut_generation;\n",
                                      true),
                          destinationPin));
    ASSERT_TRUE(!hasToken(squeezeText("elsedestination.isBright[i] = source.is_bright[i];\n", true),
                          "destination.isBright[i]=source.is_bright[i];"));
    ASSERT_TRUE(!hasToken(squeezeText("dodestination->lut_generation = source.lutGeneration;\n", true),
                          "destination->lut_generation=source.lutGeneration;"));
    // the keyword is still a keyword across any whitespace or a comment, and the pin still matches after it
    ASSERT_TRUE(hasToken(squeezeText("else\n    key.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(hasToken(squeezeText("do/**/key.lutGeneration = source.lut_generation; while (0);\n", true), pin));
    ASSERT_TRUE(hasToken(squeezeText("else destination.lutGeneration = source.lut_generation;\n", true), destinationPin));
    // r2 F2 (adversary pass 3 A2): a lone CR ends a line comment, so the live line after it is kept
    ASSERT_TRUE(hasToken(squeezeText("// note\rkey.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(has(squeezeText("// note\rk=1;\n"), "k=1;"));
    // ...and a backslash before a lone CR is a continuation, as GCC reads it
    ASSERT_TRUE(!hasToken(squeezeText("// note \\\rkey.lutGeneration = source.lut_generation;\n", true), pin));
    // r2 F2 (key3 r1): a namespace-qualified name is not the pin's own token
    ASSERT_TRUE(!hasToken(squeezeText("ns::key.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(!hasToken(squeezeText("ns :: key.lutGeneration = source.lut_generation;\n", true), pin));
    // a single colon (a label or a case) is not a qualifier
    ASSERT_TRUE(hasToken(squeezeText("case 1: key.lutGeneration = source.lut_generation;\n", true), pin));
    // r2 adversary pass 4 A1 on f302acdb: a macro named after a pin identifier makes the literal pin assign elsewhere
    ASSERT_TRUE(!hasToken(squeezeText("auto decoy = key;\n#define key (decoy)\nkey.lutGeneration = source.lut_generation;\n"
                                      "#undef key\n",
                                      true),
                          pin));
    ASSERT_TRUE(!hasToken(squeezeText("#  define\tlut_generation other\nkey.lutGeneration = source.lut_generation;\n", true),
                          pin));
    ASSERT_TRUE(!hasToken(squeezeText("#define destination decoy\ndestination.lutGeneration = source.lut_generation;\n",
                                      true),
                          destinationPin));
    // r2 adversary pass 5 A1 on 619073d5: the `%:` digraph spells `#`
    ASSERT_TRUE(!hasToken(squeezeText("auto decoy = key;\n%:define key (decoy)\nkey.lutGeneration = source.lut_generation;\n"
                                      "%:undef key\n",
                                      true),
                          pin));
    ASSERT_TRUE(!hasToken(squeezeText("%: define key decoy\nkey.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(hasToken(squeezeText("%:define keyboard 1\nkey.lutGeneration = source.lut_generation;\n", true), pin));
    // ...but a macro whose name merely begins with a pin identifier is a different name
    ASSERT_TRUE(hasToken(squeezeText("#define keyboard 1\nkey.lutGeneration = source.lut_generation;\n", true), pin));
    // r2 adversary pass 4 A2 on f302acdb: the backslash trigraph is a backslash under -std=c++14, so the comment
    // swallows the next line there; a text holding a trigraph is refused outright (empty), so the readers' !empty()
    // checks go RED
    // (the "?" "?/" splits keep a trigraph out of THIS file's own source, which a -std=c++14 build would translate)
    ASSERT_TRUE(squeezeText("// disabled ?" "?/\nkey.lutGeneration = source.lut_generation;\n", true).empty());
    ASSERT_TRUE(!hasToken(squeezeText("// disabled ?" "?/\nkey.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(squeezeText("x = 1; ?" "?= y\n").empty());
    ASSERT_TRUE(!squeezeText("x = a ? b : c; y = d ?" "? e;\n").empty());   // `??` not followed by a trigraph char
    // r2 adversary pass 4 A3 on f302acdb: an assignment returned from a lambda still assigns the key
    ASSERT_TRUE(hasToken(squeezeText("[&]() -> uint64_t { return key.lutGeneration = source.lut_generation; }();\n", true),
                         pin));
    // r3 F2 (r2 adversary pass 6 A1 on 8f651de3): an identifier right after a closing quote is the literal's ud-suffix,
    // never a raw-string prefix, so "tag(x" is an ordinary string and the `//` after it opens a comment
    ASSERT_TRUE(!hasToken(squeezeText("#define GUARD_LITERAL_SUFFIX_DECOY \"x\"R\"tag(x\"; // )tag\" "
                                      "key.lutGeneration = source.lut_generation;\n",
                                      true),
                          pin));
    for (const char * rawPrefix : { "R", "LR", "uR", "UR", "u8R" })
    {
        const std::string tail = std::string(rawPrefix) + "\"tag(x\"; // )tag\" key.lutGeneration = source.lut_generation;\n";
        std::printf("[dualiso-configure-cache] ud-suffix row: prefix=%s\n", rawPrefix);
        ASSERT_TRUE(!hasToken(squeezeText("(void)\"x\"" + tail, true), pin));
        ASSERT_TRUE(!hasToken(squeezeText("(void)\"x\"" + tail, false), pin));
        // a char literal's ud-suffix is the same
        ASSERT_TRUE(!hasToken(squeezeText("(void)'x'" + tail, true), pin));
        // and a raw string's, after its )delim"
        ASSERT_TRUE(!hasToken(squeezeText("(void)R\"d(x)d\"" + tail, true), pin));
    }
    // the suffix is emitted verbatim, and the live code after the literal is kept
    ASSERT_TRUE(has(squeezeText("s = \"x\"_sv; k=1;\n"), "\"x\"_sv;k=1;"));
    ASSERT_TRUE(has(squeezeText("s = R\"d(x)d\"_s; k=1;\n"), "R\"d(x)d\"_s;k=1;"));
    ASSERT_TRUE(hasToken(squeezeText("(void)\"x\"R\"tag(x\"; // )tag\"\nkey.lutGeneration = source.lut_generation;\n", true),
                         pin));
    // whitespace ends the literal's token, so a SPACED R" is a real raw string and holds the pin (not code)
    ASSERT_TRUE(!hasToken(squeezeText("(void)\"x\" R\"tag(x\"; key.lutGeneration = source.lut_generation; )tag\";\n", true),
                          pin));
    // r4 F2 (adversary pass 7 A1 on 2480101d), the input verbatim: a user-defined literal operator named after the pin
    // identifier makes `""key` a literal whose ud-suffix is `key`, so the assignment writes the decoy, not the real key
    const std::string udDecoy = "struct GuardDecoy { uint64_t lutGeneration = 0; };\n"
                                "GuardDecoy &operator \"\" key(const char *, std::size_t) { static GuardDecoy decoy; "
                                "return decoy; }\n";
    ASSERT_TRUE(!hasToken(squeezeText(udDecoy + "\"\"key.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(!hasToken(squeezeText(udDecoy + "\"\"key.lutGeneration = source.lut_generation;\n", false), pin));
    ASSERT_TRUE(!hasToken(squeezeText("\"x\"key.lutGeneration = source.lut_generation;\n", false), pin));
    ASSERT_TRUE(!hasToken(squeezeText("'x'key.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(!hasToken(squeezeText("R\"d(x)d\"key.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(!hasToken(squeezeText("u8\"x\"destination.lutGeneration = source.lut_generation;\n", true), destinationPin));
    ASSERT_TRUE(!hasToken(squeezeText("\"x\"destination->lut_generation = source.lutGeneration;\n", true),
                          "destination->lut_generation=source.lutGeneration;"));
    // GREEN controls: the same decoy text, then the real assignment as its own statement; a directive's literal
    ASSERT_TRUE(hasToken(squeezeText(udDecoy + "(void)\"\"key; key.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(hasToken(squeezeText("#include \"a.h\"\nkey.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(hasToken(squeezeText("(void)\"x\";key.lutGeneration = source.lut_generation;\n", false), pin));
    // r5 F2 (adversary pass 8 A1 on 6de132a7), the input verbatim: a header-name is directive text, not code
    ASSERT_TRUE(!hasToken(squeezeText("#if __has_include(<key.lutGeneration=source.lut_generation;>)\n#endif\n", true), pin));
    ASSERT_TRUE(!hasToken(squeezeText("#if __has_include(<key.lutGeneration=source.lut_generation;>)\n#endif\n", false), pin));
    // ...after code too (the squeeze starts a directive on its own line), and in the other directive kinds
    ASSERT_TRUE(!hasToken(squeezeText("(void)0;\n#include <key.lutGeneration = source.lut_generation;>\n", true), pin));
    ASSERT_TRUE(!hasToken(squeezeText("#error do key.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(!hasToken(squeezeText("#pragma (destination.lutGeneration = source.lut_generation;)\n", true), destinationPin));
    ASSERT_TRUE(!hasToken(squeezeText("%:pragma (destination->lut_generation = source.lutGeneration;)\n", true),
                          "destination->lut_generation=source.lutGeneration;"));
    // the pass 8 siblings: an operator-led pin, a member count and a directive pin
    ASSERT_TRUE(!hasCode(squeezeText("#if __has_include(<&&lutGeneration==other.lutGeneration>)\n#endif\n", true),
                         "&&lutGeneration==other.lutGeneration"));
    ASSERT_EQ(size_t(1), countCode(squeezeText("#error uint64_t lutGeneration = 0;\nuint64_t lutGeneration = 0;\n", true),
                                   "uint64_t lutGeneration=0;"));
    ASSERT_TRUE(!hasDirective(squeezeText("#error #include \"dll_test_alloc.h\"\n"), "#include\"dll_test_alloc.h\""));
    // GREEN controls: the pin on the line after a directive, after code then a directive; a real include after code
    ASSERT_TRUE(hasToken(squeezeText("#include <a.h>\nkey.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(hasToken(squeezeText("x = 1;\n#include <a.h>\nkey.lutGeneration = source.lut_generation;\n", true), pin));
    ASSERT_TRUE(hasCode(squeezeText("x = a && lutGeneration == other.lutGeneration;\n", true),
                        "&&lutGeneration==other.lutGeneration"));
    ASSERT_TRUE(hasDirective(squeezeText("x = 1;\n#include \"dll_test_alloc.h\"\n"), "#include\"dll_test_alloc.h\""));
    // r5 (adversary pass 9 A1 on 18b99f93), the input verbatim: a UTF-8 BOM at byte zero does not hide the directive
    const std::string bom = "\xEF\xBB\xBF";
    ASSERT_TRUE(!hasToken(squeezeText(bom + "#pragma guard (key.lutGeneration = source.lut_generation;)\n", true), pin));
    ASSERT_TRUE(!hasToken(squeezeText(bom + "#pragma guard (key.lutGeneration = source.lut_generation;)\n", false), pin));
    ASSERT_TRUE(hasToken(squeezeText(bom + "key.lutGeneration = source.lut_generation;\n", true), pin));
    // r5 (pass 9 A2 sibling): a raw string's own lines never start a directive in the source view
    ASSERT_TRUE(!hasDirective(squeezeText("(void)R\"(\n#include \"dll_test_alloc.h\"\n)\";\n"), "#include\"dll_test_alloc.h\""));
}

// r5 F2 property test (FIX-ROUND-CLASS-SWEEP-1 item 4): every directive kind x every spelling of `#` x every positive
// pin x every placement x both views. The oracle is the generator's structure: the pin is live exactly when it is
// written on a line of its own after the directive, never when the directive's text (including a spliced
// continuation) holds it.
TEST(DualIsoGpuConfigureCache, APinInsideAnyDirectiveIsNeverCodeInGeneratedInputs)
{
    // `$` is the hash spelling, `@` the pin
    const char * kinds[] = {
        "$if __has_include(<@>)\n$endif", "$include <@>",      "$include \"@\"", "$pragma @",
        "$pragma message(\"@\")",          "$error @",          "$warning @",     "$line 1 @",
        "$define GUARD_PIN_MACRO @",       "$if 1\n$elif __has_include(<@>)\n$endif",
        "$ident \"@\"",                    "$error do @",
    };
    const char * hashes[] = { "#", "%:", "  #  ", "\t%: " };
    struct Pin
    {
        const char * text;
        const char * needle;
        bool token;   // hasToken (an identifier-led pin) or hasCode (an operator- or keyword-led one)
    };
    const Pin pins[] = {
        { "key.lutGeneration = source.lut_generation;", "key.lutGeneration=source.lut_generation;", true },
        { "destination.lutGeneration = source.lut_generation;", "destination.lutGeneration=source.lut_generation;", true },
        { "destination->lut_generation = source.lutGeneration;", "destination->lut_generation=source.lutGeneration;",
          true },
        { "struct LutSnapshotKey {", "struct LutSnapshotKey{", false },
        { "&& lutGeneration == other.lutGeneration", "&&lutGeneration==other.lutGeneration", false },
    };
    enum Placement { Alone, AfterCode, Spliced, NextLine, AfterCodeNextLine };
    const Placement placements[] = { Alone, AfterCode, Spliced, NextLine, AfterCodeNextLine };
    size_t cases = 0;
    size_t mismatches = 0;
    for (const char * const & kind : kinds)
    {
        for (const char * const & hash : hashes)
        {
            for (const Pin & p : pins)
            {
                for (const Placement placement : placements)
                {
                    const bool inside = placement == Alone || placement == AfterCode || placement == Spliced;
                    std::string directive;
                    for (const char * c = kind; *c != '\0'; ++c)
                    {
                        if (*c == '$') directive += hash;
                        else if (*c == '@') directive += inside ? (placement == Spliced ? std::string("x \\\n") + p.text
                                                                                        : std::string(p.text))
                                                                : std::string("x");
                        else directive += *c;
                    }
                    std::string body = (placement == AfterCode || placement == AfterCodeNextLine) ? "(void)0;\n" : "";
                    body += directive + "\n";
                    if (!inside) body += std::string(p.text) + "\n";
                    // r5 (adversary pass 9 A1): with and without a UTF-8 BOM at byte zero
                    for (int view = 0; view < 4; ++view)
                    {
                        const bool literalsAsEmpty = (view & 1) == 0;
                        const std::string input = ((view & 2) != 0 ? std::string("\xEF\xBB\xBF") : std::string()) + body;
                        const std::string squeezed = squeezeText(input, literalsAsEmpty);
                        const bool actual = p.token ? hasToken(squeezed, p.needle) : hasCode(squeezed, p.needle);
                        ++cases;
                        if (actual != !inside)
                        {
                            ++mismatches;
                            std::printf("[dualiso-configure-cache] directive pin mismatch: kind=%u hash=%u pin=%s "
                                        "placement=%d view=%d expected=%d actual=%d\n",
                                        unsigned(&kind - kinds), unsigned(&hash - hashes), p.needle, int(placement),
                                        view, int(!inside), int(actual));
                        }
                    }
                }
            }
        }
    }
    std::printf("[dualiso-configure-cache] directive pin property: cases=%llu mismatches=%llu\n",
                static_cast<unsigned long long>(cases), static_cast<unsigned long long>(mismatches));
    ASSERT_EQ(size_t(0), mismatches);
    ASSERT_EQ(size_t(12 * 4 * 5 * 5 * 4), cases);
}

// r4 F2 property test (FIX-ROUND-CLASS-SWEEP-1 item 4): every literal kind x every separator between the literal and the
// pin's identifier x every pin. The oracle is the generator's structure: the pin starts a statement exactly when the
// separator ends the literal's statement (a `;`, or a directive's line end). Glued, it is the literal's ud-suffix; spaced
// or split by a comment or a plain line end, a literal then an identifier starts no statement.
TEST(DualIsoGpuConfigureCache, APinGluedToALiteralIsItsUdSuffixNotItsOwnTokenInGeneratedInputs)
{
    const char * literals[] = {
        "\"x\"", "\"\"", "L\"x\"", "u\"x\"", "U\"x\"", "u8\"x\"", "'x'", "L'x'", "u8'x'", "R\"(x)\"", "u8R\"d(x)d\"",
        "LR\"(x)\"", "\"a\\\"b\"", "\"x\"_sv",
    };
    struct Separator
    {
        const char * text;
        bool pinLive;
    };
    const Separator separators[] = {
        { "", false },     { " ", false },    { "\t", false },   { "/**/", false },  { "/* c */", false },
        { "\n", false },   { "\r\n", false }, { ";", true },     { "; ", true },     { ";\n", true },
        { ";/**/", true },
    };
    struct Pin
    {
        const char * identifier;
        const char * rest;
        const char * needle;
    };
    const Pin pins[] = {
        { "key", ".lutGeneration = source.lut_generation;", "key.lutGeneration=source.lut_generation;" },
        { "destination", ".lutGeneration = source.lut_generation;", "destination.lutGeneration=source.lut_generation;" },
        { "destination", "->lut_generation = source.lutGeneration;", "destination->lut_generation=source.lutGeneration;" },
    };
    size_t cases = 0;
    size_t mismatches = 0;
    for (const char * literal : literals)
    {
        for (const Separator & sep : separators)
        {
            for (const Pin & p : pins)
            {
                for (const bool literalsAsEmpty : { true, false })
                {
                    const std::string input = std::string("(void)") + literal + sep.text + p.identifier + p.rest + "\n";
                    const bool actual = hasToken(squeezeText(input, literalsAsEmpty), p.needle);
                    ++cases;
                    if (actual != sep.pinLive)
                    {
                        ++mismatches;
                        std::printf("[dualiso-configure-cache] glued pin mismatch: literal=%s sep=%u pin=%s view=%d "
                                    "expected=%d actual=%d\n",
                                    literal, unsigned(&sep - separators), p.needle, int(literalsAsEmpty), int(sep.pinLive),
                                    int(actual));
                    }
                }
            }
        }
        // a directive's line end ends its statement: `#include <literal>` then the pin on the next line is live --
        // except that since r8 a quoted header-name holding a backslash (`"a\"b"`: the header-name `"a\"` and the string
        // literal `"a\"b"` end apart) refuses the whole text (adversary pass 14 A1 on df3dc890)
        const std::string directive = std::string("#include ") + literal + "\nkey.lutGeneration = source.lut_generation;\n";
        const bool refusedHeader = literal[0] == '"' && std::strchr(literal, '\\') != nullptr;
        ++cases;
        if (hasToken(squeezeText(directive, true), "key.lutGeneration=source.lut_generation;") == refusedHeader)
        {
            ++mismatches;
            std::printf("[dualiso-configure-cache] glued pin mismatch: directive literal=%s expected=%d actual=%d\n",
                        literal, int(!refusedHeader), int(refusedHeader));
        }
    }
    std::printf("[dualiso-configure-cache] glued pin property: cases=%llu mismatches=%llu\n",
                static_cast<unsigned long long>(cases), static_cast<unsigned long long>(mismatches));
    ASSERT_EQ(size_t(0), mismatches);
    ASSERT_EQ(size_t(14 * 11 * 3 * 2 + 14), cases);
}

// r3 F1 property test (FIX-ROUND-CLASS-SWEEP-1 item 4): every literal kind x every ud-suffix (none, each raw-string
// prefix, ordinary suffixes) x a follower that is a raw-string decoy x a tail. The oracle is the tail's STRUCTURE: the
// pin is live code exactly when no comment and no literal holds it, whatever the literal and suffix before it.
TEST(DualIsoGpuConfigureCache, ALiteralUdSuffixNeverStartsARawStringInGeneratedInputs)
{
    const char * literals[] = {
        "\"x\"", "L\"x\"", "u\"x\"", "U\"x\"", "u8\"x\"", "'x'", "L'x'", "u8'x'", "R\"(x)\"", "u8R\"d(x)d\"", "LR\"(x)\"",
        "\"a\\\"b\"",
    };
    const char * suffixes[] = { "", "R", "LR", "uR", "UR", "u8R", "_R", "_sv", "s" };
    struct Tail
    {
        const char * text;
        bool pinLive;
    };
    const Tail tails[] = {
        { "; // )tag\" ", false },          // the line comment holds the pin
        { "; /* )tag\" ", false },          // an unclosed block comment holds it (closed after the pin below)
        { "; // )tag\"\n", true },          // the comment ends before the pin
        { "; ", true },                     // no comment at all
        { "; /* )tag\" */ ", true },        // a closed block comment before the pin
    };
    const char * pinText = "key.lutGeneration = source.lut_generation;";
    const char * needle = "key.lutGeneration=source.lut_generation;";
    size_t cases = 0;
    size_t mismatches = 0;
    for (const char * literal : literals)
    {
        for (const char * suffix : suffixes)
        {
            for (const Tail & tail : tails)
            {
                std::string input = std::string("(void)") + literal + suffix + "\"tag(x\"" + tail.text + pinText;
                if (std::strstr(tail.text, "/*") != nullptr && std::strstr(tail.text, "*/") == nullptr) input += " */";
                input += "\n";
                const bool actual = hasToken(squeezeText(input, true), needle);
                ++cases;
                if (actual != tail.pinLive)
                {
                    ++mismatches;
                    std::printf("[dualiso-configure-cache] ud-suffix mismatch: literal=%s suffix=%s tail=%u expected=%d actual=%d\n",
                                literal, suffix, unsigned(&tail - tails), int(tail.pinLive), int(actual));
                }
            }
        }
    }
    std::printf("[dualiso-configure-cache] ud-suffix property: cases=%llu mismatches=%llu\n",
                static_cast<unsigned long long>(cases), static_cast<unsigned long long>(mismatches));
    ASSERT_EQ(size_t(0), mismatches);
    ASSERT_EQ(size_t(12 * 9 * 5), cases);
}

// r2 F1 property test: generated inputs against an oracle computed from the GENERATOR's structure (what precedes the
// pin's identifier, and what separates them), not from the squeezed text. Every lead x separator x pin combination.
TEST(DualIsoGpuConfigureCache, TheTokenPinMatchesExactlyWhenTheGeneratedPinStartsItsOwnToken)
{
    enum LeadKind { Start, Punct, Keyword, Word, Qualifier, LineComment, ContinuedLineComment };
    struct Lead
    {
        const char * text;
        LeadKind kind;
    };
    const Lead leads[] = {
        { "", Start },          { ";", Punct },          { "{", Punct },          { "}", Punct },
        { ")", Punct },         { "case 1:", Punct },     { "else", Keyword },     { "do", Keyword },
        { "myelse", Word },     { "elsewhere", Word },    { "_do", Word },         { "do_", Word },
        { "x", Word },          { "auto", Word },         { "return", Keyword },   { "$", Word },
        { "\xCE\xB1", Word },   { "7", Word },            { "ns::", Qualifier },   { "other.", Qualifier },
        { "p->", Qualifier },   { "// note", LineComment }, { "// note \\", ContinuedLineComment },
    };
    struct Separator
    {
        const char * text;
        bool lineBreak;
    };
    const Separator separators[] = {
        { "", false },     { " ", false },      { "\t", false },     { "\n", true },      { "\r\n", true },
        { "\r", true },    { "  \n\t", true },  { "/**/", false },   { "/* c */", false },
    };
    struct Pin
    {
        const char * identifier;
        const char * needle;
    };
    const Pin pins[] = {
        { "key", "key.lutGeneration=source.lut_generation;" },
        { "destination", "destination.lutGeneration=source.lut_generation;" },
    };
    size_t cases = 0;
    size_t mismatches = 0;
    for (const Lead & lead : leads)
    {
        for (const Separator & sep : separators)
        {
            for (const Pin & p : pins)
            {
                bool expected = false;
                switch (lead.kind)
                {
                case Start:
                case Punct: expected = true; break;
                case Qualifier: expected = false; break;
                // no separator: the lead and the identifier are ONE identifier (dokey); with one, only a keyword
                // may precede a statement
                case Keyword: expected = sep.text[0] != '\0'; break;
                case Word: expected = false; break;
                // the comment runs to the line end (LF, CRLF or a lone CR); a comment opened inside it is still it
                case LineComment: expected = sep.lineBreak; break;
                // the backslash splices the line end, so the pin is inside the comment
                case ContinuedLineComment: expected = false; break;
                }
                const std::string input = std::string(lead.text) + sep.text + p.identifier
                    + ".lutGeneration = source.lut_generation;\n";
                const bool actual = hasToken(squeezeText(input, true), p.needle);
                ++cases;
                if (actual != expected)
                {
                    ++mismatches;
                    std::printf("[dualiso-configure-cache] token pin mismatch: lead=\"%s\" sep=%u pin=%s expected=%d actual=%d\n",
                                lead.text, unsigned(&sep - separators), p.identifier, int(expected), int(actual));
                }
            }
        }
    }
    std::printf("[dualiso-configure-cache] token pin property: cases=%llu mismatches=%llu\n",
                static_cast<unsigned long long>(cases), static_cast<unsigned long long>(mismatches));
    ASSERT_EQ(size_t(0), mismatches);
    ASSERT_EQ(size_t(23 * 9 * 2), cases);
}

TEST(DualIsoGpuConfigureCache, TheTextureSnapshotKeyAndStateCarryTheLutGeneration)
{
    const std::string header = squeezedCode("platform/qt/RenderFrameThread.h");
    ASSERT_TRUE(!header.empty());
    // the snapshot cache key holds it and compares it (a stale snapshot is never served for rewritten tables)
    ASSERT_TRUE(hasToken(header, "struct LutSnapshotKey{"));
    ASSERT_TRUE(hasCode(header, "&&lutGeneration==other.lutGeneration"));
    // one member in the snapshot cache key, one in the texture state the presenter reads (code matches only, r5)
    ASSERT_EQ(size_t(2), countCode(header, "uint64_t lutGeneration=0;"));
    // r6 (pass 10 A2): the same pins on the raw text, where a define/undef of a pin identifier anywhere refuses them
    const std::string headerRaw = repoTextOf("platform/qt/RenderFrameThread.h");
    ASSERT_TRUE(tokenPinHoldsOnRaw(headerRaw, "struct LutSnapshotKey{"));
    ASSERT_TRUE(codePinHoldsOnRaw(headerRaw, "&&lutGeneration==other.lutGeneration"));
    ASSERT_EQ(size_t(2), codePinCountOnRaw(headerRaw, "uint64_t lutGeneration=0;"));
}

TEST(DualIsoGpuConfigureCache, TheSnapshotBuilderAndThePresenterCopyTheLutGenerationFromTheSourceState)
{
    const std::string source = squeezedCode("platform/qt/RenderFrameThread.cpp");
    ASSERT_TRUE(!source.empty());
    ASSERT_TRUE(hasToken(source, "key.lutGeneration=source.lut_generation;"));
    ASSERT_TRUE(hasToken(source, "destination.lutGeneration=source.lut_generation;"));
    const std::string mainWindow = squeezedCode("platform/qt/MainWindow.cpp");
    ASSERT_TRUE(!mainWindow.empty());
    ASSERT_TRUE(hasToken(mainWindow, "destination->lut_generation=source.lutGeneration;"));
    // r2 adversary pass 4 A1: nor may the headers they include redefine a pin identifier
    const std::string header = squeezedCode("platform/qt/RenderFrameThread.h");
    ASSERT_TRUE(!header.empty());
    ASSERT_TRUE(!definesAPinIdentifier(header, "key.lutGeneration=source.lut_generation;"));
    ASSERT_TRUE(!definesAPinIdentifier(header, "destination.lutGeneration=source.lut_generation;"));
    ASSERT_TRUE(!definesAPinIdentifier(header, "destination->lut_generation=source.lutGeneration;"));
    const std::string mainWindowHeader = squeezedCode("platform/qt/MainWindow.h");
    ASSERT_TRUE(!mainWindowHeader.empty());
    ASSERT_TRUE(!definesAPinIdentifier(mainWindowHeader, "destination->lut_generation=source.lutGeneration;"));
    // r6 (pass 10 A1): the raw-text scan on every file the pins read, so a lexer desync cannot hide a redirect
    const std::string sourceRaw = repoTextOf("platform/qt/RenderFrameThread.cpp");
    const std::string headerRaw = repoTextOf("platform/qt/RenderFrameThread.h");
    const std::string mainWindowRaw = repoTextOf("platform/qt/MainWindow.cpp");
    const std::string mainWindowHeaderRaw = repoTextOf("platform/qt/MainWindow.h");
    ASSERT_TRUE(tokenPinHoldsOnRaw(sourceRaw, "key.lutGeneration=source.lut_generation;"));
    ASSERT_TRUE(tokenPinHoldsOnRaw(sourceRaw, "destination.lutGeneration=source.lut_generation;"));
    ASSERT_TRUE(tokenPinHoldsOnRaw(mainWindowRaw, "destination->lut_generation=source.lutGeneration;"));
    ASSERT_TRUE(!rawTextDefinesAPinIdentifier(headerRaw, "key.lutGeneration=source.lut_generation;"));
    ASSERT_TRUE(!rawTextDefinesAPinIdentifier(headerRaw, "destination.lutGeneration=source.lut_generation;"));
    ASSERT_TRUE(!rawTextDefinesAPinIdentifier(headerRaw, "destination->lut_generation=source.lutGeneration;"));
    ASSERT_TRUE(!rawTextDefinesAPinIdentifier(mainWindowHeaderRaw, "destination->lut_generation=source.lutGeneration;"));
}

// adversary r13 A1: the snapshot cache key must NOT hold the ISO pattern. The snapshot is a memcpy of the source LUT
// tables, which do not depend on the pattern, and the texture state carries the pattern separately. A pattern in the key
// gives every pattern its own snapshot, so a pattern-only change hands the backend new table addresses and its LUT key
// re-uploads the unchanged tables (the very work this card removes), on the Qt texture-present route.
TEST(DualIsoGpuConfigureCache, ThePatternIsNotPartOfTheSnapshotCacheKeyButStaysOnTheTextureState)
{
    const std::string header = squeezedCode("platform/qt/RenderFrameThread.h");
    ASSERT_TRUE(!header.empty());
    ASSERT_TRUE(!has(header, "&&isBright==other.isBright"));
    // exactly one isBright member is left: the texture state's, which the presenter reads
    ASSERT_EQ(size_t(1), countCode(header, "std::array<int,4>isBright{{0,0,0,0}};"));
    const std::string source = squeezedCode("platform/qt/RenderFrameThread.cpp");
    ASSERT_TRUE(!source.empty());
    ASSERT_TRUE(!has(source, "key.isBright[i]=source.is_bright[i];"));
    // the per-frame pattern still reaches the texture state on every call, hit or miss
    ASSERT_TRUE(hasToken(source, "destination.isBright[i]=source.is_bright[i];"));
    // r6: the positive pin and the member count on the raw text too
    ASSERT_TRUE(tokenPinHoldsOnRaw(repoTextOf("platform/qt/RenderFrameThread.cpp"),
                                   "destination.isBright[i]=source.is_bright[i];"));
    ASSERT_EQ(size_t(1), codePinCountOnRaw(repoTextOf("platform/qt/RenderFrameThread.h"),
                                           "std::array<int,4>isBright{{0,0,0,0}};"));
}

// ---- the count on a configure event belongs to its own call (adversary r13 A1, second pass) -------------------------
// The event logger runs after the backend mutex is released. A count read there is the global cumulative value at THAT
// moment, so a frame that configures in the gap between another frame's unlock and its log line makes the first frame
// report the second one's ordinal and the sequence loses a number. The ordinal is taken under the lock, at the call.
// The after-unlock hook runs a second frame's configure inside that gap, on the same thread (the mutex is free there).
extern "C" void llrpSetGpuReconAfterUnlockHookForTesting(void (*hook)(void));

namespace
{

std::vector<std::string> g_eventLines;
bool g_gapFrameRan = false;

void captureEventLine(const char * line)
{
    g_eventLines.push_back(std::string(line));
}

void runTheSecondFrameInTheGap()
{
    llrpSetGpuReconAfterUnlockHookForTesting(nullptr);
    llrpGpuPlaybackReconState_t second = configureState(12); // pattern 1100 again: its own set_iso_pattern
    g_gapFrameRan = runState(second) != 0;
}

// the count= of the set_iso_pattern line a given frame logged, or -1
long long patternCountLoggedBy(unsigned long long frame)
{
    for (size_t i = 0; i < g_eventLines.size(); ++i)
    {
        unsigned long long f = 0;
        double wall = 0.0;
        double dur = 0.0;
        int w = 0;
        int h = 0;
        int rc = 0;
        long long count = -1;
        if (std::sscanf(g_eventLines[i].c_str(),
                        "gpu_recon_event kind=set_iso_pattern frame=%llu wall_ms=%lf dur_ms=%lf width=%d height=%d "
                        "rc=%d count=%lld",
                        &f, &wall, &dur, &w, &h, &rc, &count) == 7
            && f == frame)
            return count;
    }
    return -1;
}

} // namespace

TEST(DualIsoGpuConfigureCache, ASetIsoPatternEventCarriesTheOrdinalOfItsOwnCallNotTheCountAtLogTime)
{
    FakeBackendScope scope;
    ASSERT_EQ(1, llrpSetFakeGpuBackendIsoPatternSymbolForTesting(1));
    int ok = 0;
    (void)configureWorkOf(configureState(10), &ok); // 1100: the first configure
    ASSERT_EQ(1, ok);
    const long long before = (long long)llrpGpuPlaybackReconSetIsoPatternCount();

    g_eventLines.clear();
    g_gapFrameRan = false;
    llrpSetGpuReconEventLogger(&captureEventLine);
    llrpGpuPlaybackReconState_t first = configureState(11);
    first.is_bright[0] = 1; first.is_bright[1] = 0; first.is_bright[2] = 0; first.is_bright[3] = 1; // 1001
    llrpSetGpuReconAfterUnlockHookForTesting(&runTheSecondFrameInTheGap);
    const int firstOk = runState(first);
    llrpSetGpuReconAfterUnlockHookForTesting(nullptr);
    llrpSetGpuReconEventLogger(nullptr);

    ASSERT_EQ(1, firstOk);
    ASSERT_TRUE(g_gapFrameRan);
    ASSERT_EQ(before + 2, (long long)llrpGpuPlaybackReconSetIsoPatternCount());
    // frame 11 made the first call, frame 12 the second: each line names its own ordinal
    ASSERT_EQ(before + 1, patternCountLoggedBy(11));
    ASSERT_EQ(before + 2, patternCountLoggedBy(12));
}

// ---- adversary r14 A1: a logger that uninstalls itself from inside its own call ---------------------------------------
// One configure can log up to three events (set_iso_pattern, set_clip, set_luts). The code checked the global logger once
// and then called it for each event; a logger that calls llrpSetGpuReconEventLogger(NULL) in its set_iso_pattern event
// left the global NULL, and the next event called it. Each event must read the global once and call only a non-NULL value.
namespace
{

void captureThenUninstallOnPattern(const char * line)
{
    g_eventLines.push_back(std::string(line));
    if (std::strstr(line, "kind=set_iso_pattern") != nullptr) llrpSetGpuReconEventLogger(nullptr);
}

} // namespace

TEST(DualIsoGpuConfigureCache, ALoggerThatUninstallsItselfInItsPatternEventIsNotCalledAgainAndNothingCallsNull)
{
    FakeBackendScope scope;
    ASSERT_EQ(1, llrpSetFakeGpuBackendIsoPatternSymbolForTesting(1));
    int ok = 0;
    (void)configureWorkOf(configureState(10), &ok); // 1100: the first configure
    ASSERT_EQ(1, ok);
    g_eventLines.clear();
    llrpSetGpuReconEventLogger(&captureThenUninstallOnPattern);
    llrpGpuPlaybackReconState_t s = configureState(11);
    s.is_bright[0] = 0; s.is_bright[1] = 0; s.is_bright[2] = 1; s.is_bright[3] = 1; // 0011: a set_iso_pattern
    s.dark_noise = 9.0;                                                              // and a set_luts
    const int ran = runState(s); // on the unfixed code this calls the NULL logger after the pattern event
    llrpSetGpuReconEventLogger(nullptr);
    ASSERT_EQ(1, ran);
    ASSERT_EQ(1u, g_eventLines.size()); // only the pattern line; events after the uninstall are not delivered
    ASSERT_TRUE(g_eventLines[0].find("kind=set_iso_pattern") != std::string::npos);
}

// ---- the DLL harness's alternate pattern (sol r6 B1) ------------------------------------------------------------
// dll_test.cpp feeds igpu_recon_set_iso_pattern an alternate pattern and expects the output to change. For a truth
// pattern that equals its own half-swap (1,0,1,0 / 0,1,0,1 / 0,0,0,0 / 1,1,1,1) the alternate was the truth itself,
// the output could not differ, and a correct backend was failed. Every binary pattern must get an alternate that
// differs from it.
namespace
{

int alternateDiffers(int a, int b, int c, int d)
{
    const int truth[4] = { a, b, c, d };
    int other[4] = { -1, -1, -1, -1 };
    const int differs = dll_test_pick_alternate_iso_pattern(truth, other);
    const int reallyDiffers = (other[0] != truth[0] || other[1] != truth[1] || other[2] != truth[2]
                               || other[3] != truth[3]) ? 1 : 0;
    std::printf("[dualiso-configure-cache] harness alternate for %d,%d,%d,%d is %d,%d,%d,%d (reports differs=%d)\n",
                a, b, c, d, other[0], other[1], other[2], other[3], differs);
    // the helper must tell the truth about what it picked, and what it picked must be a binary pattern
    for (int k = 0; k < 4; ++k) ASSERT_TRUE(other[k] == 0 || other[k] == 1);
    ASSERT_EQ(reallyDiffers, differs);
    return reallyDiffers;
}

} // namespace

TEST(DualIsoGpuConfigureCache, TheHarnessAlternateDiffersFromTheTruthForTheAlternatingPattern1010)
{
    ASSERT_EQ(1, alternateDiffers(1, 0, 1, 0));
}

TEST(DualIsoGpuConfigureCache, TheHarnessAlternateDiffersFromTheTruthForTheAlternatingPattern0101)
{
    ASSERT_EQ(1, alternateDiffers(0, 1, 0, 1));
}

TEST(DualIsoGpuConfigureCache, TheHarnessAlternateDiffersFromTheTruthForTheUniformPattern1111)
{
    ASSERT_EQ(1, alternateDiffers(1, 1, 1, 1));
}

TEST(DualIsoGpuConfigureCache, TheHarnessAlternateDiffersFromTheTruthForTheUniformPattern0000)
{
    ASSERT_EQ(1, alternateDiffers(0, 0, 0, 0));
}

TEST(DualIsoGpuConfigureCache, TheHarnessAlternateDiffersFromTheTruthForEveryBinaryPattern)
{
    for (int m = 0; m < 16; ++m)
        ASSERT_EQ(1, alternateDiffers(m & 1, (m >> 1) & 1, (m >> 2) & 1, (m >> 3) & 1));
}

// ---- the DLL harness's buffer allocations (sol r16 #2) --------------------------------------------------------------
// The checked-in 8192x4320 vector needs three more 70,778,880-byte buffers in the pattern step, and the harness passed
// each malloc result straight to memset. A failed allocation must be a typed diagnostic and a non-zero exit, never a
// null dereference. The helper is header-only so an allocator that fails can be injected here; dll_test.cpp is not
// linked into the test binaries, so its use of the helper is pinned on its text, as the Qt wiring above is.
#include "../../tools/gpu/backend/dll_test_alloc.h"

namespace
{

size_t g_allocCalls = 0;
size_t g_allocBytes = 0;

void * failingAlloc(size_t bytes)
{
    ++g_allocCalls;
    g_allocBytes = bytes;
    return nullptr;
}

void * dirtyAlloc(size_t bytes)
{
    ++g_allocCalls;
    g_allocBytes = bytes;
    void * p = std::malloc(bytes);
    if (p) std::memset(p, 0xAB, bytes);
    return p;
}

} // namespace

TEST(DualIsoGpuConfigureCache, TheHarnessAllocationHelperReturnsNullWhenTheAllocatorFails)
{
    g_allocCalls = 0;
    g_allocBytes = 0;
    const size_t n = size_t(8192) * 4320; // the res8k vector
    uint16_t * p = dll_test_alloc_u16_zeroed(n, "alt", failingAlloc);
    ASSERT_TRUE(p == nullptr);
    ASSERT_EQ(size_t(1), g_allocCalls);
    ASSERT_EQ(size_t(70778880), g_allocBytes);
}

TEST(DualIsoGpuConfigureCache, TheHarnessAllocationHelperZeroFillsWhatTheAllocatorReturns)
{
    g_allocCalls = 0;
    uint16_t * p = dll_test_alloc_u16_zeroed(1024, "back", dirtyAlloc);
    ASSERT_TRUE(p != nullptr);
    ASSERT_EQ(size_t(1), g_allocCalls);
    ASSERT_EQ(size_t(2048), g_allocBytes);
    size_t nonZero = 0;
    for (size_t i = 0; i < 1024; ++i) nonZero += p[i] != 0u;
    std::free(p);
    ASSERT_EQ(size_t(0), nonZero);
}

TEST(DualIsoGpuConfigureCache, TheHarnessAllocationHelperRefusesASizeThatOverflowsWithoutCallingTheAllocator)
{
    g_allocCalls = 0;
    ASSERT_TRUE(dll_test_alloc_u16_zeroed((size_t)-1, "alt_ref", failingAlloc) == nullptr);
    ASSERT_TRUE(dll_test_alloc_u16_zeroed(0, "alt_ref", failingAlloc) == nullptr);
    ASSERT_EQ(size_t(0), g_allocCalls);
}

namespace
{

// r5 (adversary pass 9 A2 on 18b99f93): the harness pins read BOTH views. The code view (every literal emptied) proves
// each statement is live code, so a raw string holding it never counts; the source view pins the labels the literals
// carry. The include must be a directive of its own in both (pass 8 A1 sibling sweep).
bool dllHarnessPinsHold(const std::string & text)
{
    const std::string src = squeezeText(text, false);
    const std::string code = squeezeText(text, true);
    if (src.empty() || code.empty()) return false;
    struct Pin
    {
        const char * codeNeedle;
        const char * srcNeedle;
    };
    const Pin pins[] = {
        { "uint16_t*alt=dll_test_alloc_u16_zeroed(n,\"\",malloc);",
          "uint16_t*alt=dll_test_alloc_u16_zeroed(n,\"alt\",malloc);" },
        { "uint16_t*alt_ref=dll_test_alloc_u16_zeroed(n,\"\",malloc);",
          "uint16_t*alt_ref=dll_test_alloc_u16_zeroed(n,\"alt_ref\",malloc);" },
        { "uint16_t*back=dll_test_alloc_u16_zeroed(n,\"\",malloc);",
          "uint16_t*back=dll_test_alloc_u16_zeroed(n,\"back\",malloc);" },
        { "if(!alt||!alt_ref||!back){free(alt);free(alt_ref);free(back);return 4;}",
          "if(!alt||!alt_ref||!back){free(alt);free(alt_ref);free(back);return 4;}" },
    };
    bool ok = hasDirective(src, "#include\"dll_test_alloc.h\"") && hasDirective(code, "#include\"\"");
    if (!ok) std::printf("[dualiso-configure-cache] dll harness pin missing: #include\"dll_test_alloc.h\"\n");
    for (const Pin & p : pins)
    {
        // the block rule reads the code view only: in the source view a brace inside a literal would misplace blocks
        if (!rawTextDefinesAPinIdentifier(text, p.codeNeedle) && hasCode(code, p.codeNeedle)
            && hasCodeOutsideDirectives(src, p.srcNeedle))
            continue;
        std::printf("[dualiso-configure-cache] dll harness pin missing: %s\n", p.srcNeedle);
        ok = false;
    }
    // r6 (r5 adversary pass 10 A3): presence is not order. In the code view, each allocation's first use (any whole-token
    // mention of its name after its own statement) must be the rejection check itself, so `alt[0]=0;` between the
    // allocation and the check is RED, and so is a check placed before the allocations.
    const char * const checkNeedle = pins[3].codeNeedle;
    size_t checkAt = std::string::npos;
    for (size_t at = code.find(checkNeedle); at != std::string::npos; at = code.find(checkNeedle, at + 1))
    {
        if (!onDirectiveLine(code, at))
        {
            checkAt = at;
            break;
        }
    }
    const char * const names[] = { "alt", "alt_ref", "back" };
    for (size_t a = 0; a < 3; ++a)
    {
        size_t allocAt = std::string::npos;
        for (size_t at = code.find(pins[a].codeNeedle); at != std::string::npos; at = code.find(pins[a].codeNeedle, at + 1))
        {
            if (!onDirectiveLine(code, at))
            {
                allocAt = at;
                break;
            }
        }
        if (allocAt == std::string::npos || checkAt == std::string::npos) continue;   // already reported missing
        const size_t allocEnd = allocAt + std::strlen(pins[a].codeNeedle);
        const std::string name(names[a]);
        size_t firstUse = std::string::npos;
        for (size_t at = code.find(name, allocEnd); at != std::string::npos; at = code.find(name, at + 1))
        {
            const bool startsToken = at == 0 || !isIdentChar(code[at - 1]);
            const bool endsToken = at + name.size() >= code.size() || !isIdentChar(code[at + name.size()]);
            if (startsToken && endsToken)
            {
                firstUse = at;
                break;
            }
        }
        if (checkAt < allocEnd || firstUse < checkAt)
        {
            std::printf("[dualiso-configure-cache] dll harness pin refused: %s is used before its rejection check\n",
                        names[a]);
            ok = false;
        }
    }
    // r6 iteration 1 (pass 11 A3, A5 on 647f60db): a name scan cannot see a use a macro builds (`JOIN(al,t)[0]`) or
    // tell a shadowing second allocation from the first. So, fail closed: each buffer is allocated by exactly one
    // statement, and the three allocations and the check are ONE contiguous run of code (nothing between them).
    for (size_t a = 0; a < 3; ++a)
    {
        if (countCode(code, pins[a].codeNeedle) == 1) continue;
        std::printf("[dualiso-configure-cache] dll harness pin refused: %s is not allocated by exactly one statement\n",
                    names[a]);
        ok = false;
    }
    const std::string run = std::string(pins[0].codeNeedle) + pins[1].codeNeedle + pins[2].codeNeedle + checkNeedle;
    if (!hasCode(code, run.c_str()))
    {
        std::printf("[dualiso-configure-cache] dll harness pin refused: the allocations and the check are not one "
                    "contiguous run\n");
        ok = false;
    }
    // r8 (sol r7 pass13-A1; FAIL CLOSED, replacing the r6 iteration 2 assign-once scan, which `(alt) = ...`, `&(back)`,
    // `uint16_t *&slot = alt_ref` and `alt += n` all passed): an ALLOW-list, not a list of write forms. Outside the
    // pinned run, every whole-token mention of a buffer in the code must be a direct argument of free, memcmp or
    // f_run (the only uses dll_test.cpp makes): preceded by `(` or `,`, followed by `,` or `)`, with that innermost
    // `(` opening a call to one of those three. Anything else -- an assignment through parentheses or the comma
    // operator, a compound write, `++`, an address (`&`, `bitand`), a reference binding, a shadowing declaration, a
    // by-reference call such as std::swap -- is RED. A token paste (`##`) anywhere could build a use no name scan sees,
    // so it is RED too.
    if (code.find("##") != std::string::npos || code.find("%:%:") != std::string::npos)
    {
        std::printf("[dualiso-configure-cache] dll harness pin refused: the harness holds a token paste\n");
        ok = false;
    }
    // ...and a macro named like an allowed callee could turn the allowed argument into a write
    if (rawTextDefinesAPinIdentifier(text, "free memcmp f_run")) ok = false;
    // r8 iteration 1 (adversary pass 14 A2 on df3dc890): the allow-list trusts a callee's NAME, so that name may not be
    // declared again. Every whole-token free, memcmp or f_run in the code is a call (`name(`, after no identifier but
    // `return`, `else` or `do`), or one of dll_test.cpp's two f_run declarations (`pfn_run f_run;`, `RESOLVE(f_run,`).
    // Anything else -- `auto f_run = [](uint16_t *&p) {...}`, a function or parameter named like one -- is RED.
    for (const char * callee : { "free", "memcmp", "f_run" })
    {
        const std::string c(callee);
        for (size_t at = code.find(c); at != std::string::npos; at = code.find(c, at + 1))
        {
            const size_t after = at + c.size();
            if ((at > 0 && isIdentChar(code[at - 1])) || (after < code.size() && isIdentChar(code[after]))) continue;
            if (onDirectiveLine(code, at)) continue;
            if (c == "f_run" && at >= 8
                && (code.compare(at - 8, 14, "pfn_run f_run;") == 0 || code.compare(at - 8, 14, "RESOLVE(f_run,") == 0))
                continue;
            bool call = after < code.size() && code[after] == '(';
            // r8 iteration 2 (adversary pass 15 A1 on 2b390af7): `void *free(` and `T &free(` declare, never call
            if (call && at > 0 && (code[at - 1] == '*' || code[at - 1] == '&')) call = false;
            if (call && at > 0 && code[at - 1] == ' ')
            {
                size_t begin = at - 1;
                while (begin > 0 && isIdentChar(code[begin - 1])) --begin;
                const std::string word = code.substr(begin, at - 1 - begin);
                call = word == "return" || word == "else" || word == "do";
            }
            if (call) continue;
            std::printf("[dualiso-configure-cache] dll harness pin refused: %s is declared or used other than as a "
                        "call\n",
                        callee);
            ok = false;
            break;
        }
    }
    size_t runAt = std::string::npos;
    for (size_t at = code.find(run); at != std::string::npos; at = code.find(run, at + 1))
    {
        if (!onDirectiveLine(code, at))
        {
            runAt = at;
            break;
        }
    }
    if (runAt != std::string::npos)
    {
        const size_t runEnd = runAt + run.size();
        for (size_t a = 0; a < 3; ++a)
        {
            const std::string name(names[a]);
            for (size_t at = code.find(name); at != std::string::npos; at = code.find(name, at + 1))
            {
                const size_t after = at + name.size();
                if ((at > 0 && isIdentChar(code[at - 1])) || (after < code.size() && isIdentChar(code[after]))) continue;
                if (at >= runAt && at < runEnd) continue;
                if (onDirectiveLine(code, at)) continue;
                bool allowed = false;
                const char prev = at > 0 ? code[at - 1] : '\0';
                const char next = after < code.size() ? code[after] : '\0';
                if ((prev == '(' || prev == ',') && (next == ',' || next == ')'))
                {
                    // the innermost open `(` before the mention
                    size_t depth = 0;
                    size_t open = std::string::npos;
                    for (size_t b = at; b > 0; --b)
                    {
                        const char c = code[b - 1];
                        if (c == ')') ++depth;
                        else if (c == '(')
                        {
                            if (depth == 0)
                            {
                                open = b - 1;
                                break;
                            }
                            --depth;
                        }
                        else if (c == ';' || c == '{' || c == '}') break;
                    }
                    if (open != std::string::npos)
                    {
                        size_t s = open;
                        while (s > 0 && isIdentChar(code[s - 1])) --s;
                        const std::string callee = code.substr(s, open - s);
                        const bool qualified = s > 0 && (code[s - 1] == ':' || code[s - 1] == '.' || code[s - 1] == '>');
                        allowed = !qualified && (callee == "free" || callee == "memcmp" || callee == "f_run");
                    }
                }
                if (allowed) continue;
                std::printf("[dualiso-configure-cache] dll harness pin refused: %s is written, bound, escaped or "
                            "declared again outside its checked allocation (only an argument of free, memcmp or "
                            "f_run is allowed)\n",
                            names[a]);
                ok = false;
                break;
            }
        }
    }
    return ok;
}

std::string repoText(const char * relativePath)
{
    QFile file(repo_file_path(QString::fromLatin1(relativePath)));
    if (!file.open(QIODevice::ReadOnly)) return std::string();
    const QByteArray bytes = file.readAll();
    return std::string(bytes.constData(), size_t(bytes.size()));
}

} // namespace

TEST(DualIsoGpuConfigureCache, TheDllHarnessChecksEveryBufferAllocationBeforeUsingIt)
{
    const std::string text = repoText("tools/gpu/backend/dll_test.cpp");
    ASSERT_TRUE(!text.empty());
    const std::string src = squeezedSource("tools/gpu/backend/dll_test.cpp");
    ASSERT_TRUE(!src.empty());
    // no raw uint16 plane allocation is left: each goes through the helper and is tested before use
    ASSERT_TRUE(!has(src, "(uint16_t*)malloc("));
    // the include, and the three pattern-step buffers tested together before the first memcmp, run or use
    ASSERT_TRUE(dllHarnessPinsHold(text));
    // r5 RED rows (adversary pass 9 A2 on 18b99f93): the same pins on a synthetic harness, live, then held by a raw
    // string (the pass 9 input), then with the include only inside a raw string's lines
    const std::string head = "#include \"dll_test_alloc.h\"\n";
    const std::string allocs = "int f(size_t n) {\n"
                               "    uint16_t *alt = dll_test_alloc_u16_zeroed(n, \"alt\", malloc);\n"
                               "    uint16_t *alt_ref = dll_test_alloc_u16_zeroed(n, \"alt_ref\", malloc);\n"
                               "    uint16_t *back = dll_test_alloc_u16_zeroed(n, \"back\", malloc);\n";
    const std::string check = "    if (!alt || !alt_ref || !back) { free(alt); free(alt_ref); free(back); return 4; }\n";
    const std::string tail = "    return 0;\n}\n";
    ASSERT_TRUE(dllHarnessPinsHold(head + allocs + check + tail));
    ASSERT_TRUE(!dllHarnessPinsHold(head + allocs
                                    + "    (void)R\"guard(if(!alt||!alt_ref||!back){free(alt);free(alt_ref);free(back);"
                                      "return 4;})guard\";\n"
                                    + tail));
    ASSERT_TRUE(!dllHarnessPinsHold("static const char * k = R\"(\n#include \"dll_test_alloc.h\"\n)\";\n" + allocs + check
                                    + tail));
    // ...and a live call that carries another label fails the source-view pin
    ASSERT_TRUE(!dllHarnessPinsHold(head
                                    + "int f(size_t n) {\n"
                                      "    uint16_t *alt = dll_test_alloc_u16_zeroed(n, \"zzz\", malloc);\n"
                                      "    uint16_t *alt_ref = dll_test_alloc_u16_zeroed(n, \"alt_ref\", malloc);\n"
                                      "    uint16_t *back = dll_test_alloc_u16_zeroed(n, \"back\", malloc);\n"
                                    + check + tail));
}

// ---- r6 RED rows (r5 adversary pass 10 A1, A2, A3; sol r5 blockers; fable r5 V1, V2) ----------------------------
// Each row is the guard path a product test runs, on the verbatim repro. On d2ff2643 the N rows FAIL; on r6 all PASS.
TEST(DualIsoGpuConfigureCache, R6RedFailClosedRows)
{
    struct Row
    {
        const char * id;
        bool expected;
        bool actual;
    };
    std::vector<Row> rows;
    const std::string cpp = repoTextOf("platform/qt/RenderFrameThread.cpp");
    const std::string hdr = repoTextOf("platform/qt/RenderFrameThread.h");
    ASSERT_TRUE(!cpp.empty());
    ASSERT_TRUE(!hdr.empty());
    const std::string line818 = "key.lutGeneration = source.lut_generation;";
    const size_t at818 = cpp.find(line818);
    ASSERT_TRUE(at818 != std::string::npos);
    const auto replaced818 = [&](const std::string & with) {
        return cpp.substr(0, at818) + with + cpp.substr(at818 + line818.size());
    };
    const char * const pin818 = "key.lutGeneration=source.lut_generation;";

    // A1 verbatim: the header-name's /* hid `#define key (decoy)`, so the compiler assigned decoy
    const std::string a1 = replaced818("auto decoy=key;\n#if __has_include(<x/*y>)\n#endif\n#define key (decoy)\n// */\n"
                                       "key.lutGeneration=source.lut_generation;\n#undef key");
    rows.push_back({ "N1 A1 verbatim, guard path", false, tokenPinHoldsOnRaw(a1, pin818) });
    rows.push_back({ "N2 A1 verbatim, code view alone", false, hasToken(squeezeText(a1, true), pin818) });
    // fable r5 V1: a quote in the header-name swallowed the /* that comments the wiring line out
    const std::string v1 = replaced818("\n#if __has_include(<a\"b>) /*\nkey.lutGeneration = source.lut_generation;\n*/\n"
                                       "#endif\n");
    rows.push_back({ "N3 V1 quote in header-name, guard path", false, tokenPinHoldsOnRaw(v1, pin818) });
    // fable r5 V2: the header-name's /* erased a live forbidden line, so the negative pin read clean
    const std::string v2 = cpp + "\nvoid r6v2()\n{\n#if __has_include(<x/*y>)\n#endif\n"
                                 "    key.isBright[i] = source.is_bright[i]; // */\n}\n";
    // r8: the header-name holding /* is now refused (an empty view), which a negative guard reads RED like a match
    const std::string v2view = squeezeText(v2, true);
    rows.push_back({ "N4 V2 forbidden line stays visible or the view is refused", true,
                     v2view.empty() || has(v2view, "key.isBright[i]=source.is_bright[i];") });

    // A2 verbatim: `#define other (*this)` right before operator=='s return, `#undef other` after it
    const std::string ret = "return raw2ev == other.raw2ev";
    const std::string last = "&& lutGeneration == other.lutGeneration;";
    const size_t r = hdr.find(ret);
    ASSERT_TRUE(r != std::string::npos);
    const size_t l = hdr.find(last, r);
    ASSERT_TRUE(l != std::string::npos);
    const std::string a2 = hdr.substr(0, r) + "\n#define other (*this)\n" + hdr.substr(r, l + last.size() - r)
        + "\n#undef other\n" + hdr.substr(l + last.size());
    rows.push_back({ "N5 A2 verbatim, guard path", false,
                     codePinHoldsOnRaw(a2, "&&lutGeneration==other.lutGeneration") });
    rows.push_back({ "N6 A2 verbatim, code view alone", false,
                     hasCode(squeezeText(a2, true), "&&lutGeneration==other.lutGeneration") });
    // A2 sibling: a directive copy in the struct body redirects the member count
    const size_t member = hdr.find("uint64_t lutGeneration = 0;");
    ASSERT_TRUE(member != std::string::npos);
    const std::string a2count = hdr.substr(0, member) + "\n#if 1\n#endif\n" + hdr.substr(member);
    rows.push_back({ "N7 A2 sibling, countCode with a directive in the block", false,
                     codePinCountOnRaw(a2count, "uint64_t lutGeneration=0;") == size_t(2) });

    // A3 verbatim: a use of alt between the allocations and the check
    const std::string head = "#include \"dll_test_alloc.h\"\n";
    const std::string allocs = "int f(size_t n) {\n"
                               "    uint16_t *alt = dll_test_alloc_u16_zeroed(n, \"alt\", malloc);\n"
                               "    uint16_t *alt_ref = dll_test_alloc_u16_zeroed(n, \"alt_ref\", malloc);\n"
                               "    uint16_t *back = dll_test_alloc_u16_zeroed(n, \"back\", malloc);\n";
    const std::string check = "    if (!alt || !alt_ref || !back) { free(alt); free(alt_ref); free(back); return 4; }\n";
    const std::string tail = "    return 0;\n}\n";
    rows.push_back({ "N8 A3 verbatim alt[0]=0 before the check", false,
                     dllHarnessPinsHold(head + allocs + "    alt[0] = 0;\n" + check + tail) });
    rows.push_back({ "N9 A3 sibling memset(back) before the check", false,
                     dllHarnessPinsHold(head + allocs + "    memset(back, 0, n);\n" + check + tail) });
    rows.push_back({ "N10 A3 sibling check before the allocations", false,
                     dllHarnessPinsHold(head + "int f(size_t n) {\n    uint16_t *alt = 0, *alt_ref = 0, *back = 0;\n"
                                        + check + allocs.substr(allocs.find('\n') + 1) + tail) });
    rows.push_back({ "N11 A3 sibling #define alt in the harness", false,
                     dllHarnessPinsHold(head + "#define alt alt_ref\n" + allocs + check + tail) });

    // r6 iteration 1 rows: r6 adversary pass 11 A1-A5 on 647f60db, verbatim inputs
    rows.push_back({ "N12 pass11 A1 <% %> digraph braces around #if 0", false,
                     tokenPinHoldsOnRaw("void guard_probe() <%\n#if 0\nkey.lutGeneration = source.lut_generation;\n"
                                        "#endif\n%>\n",
                                        pin818) });
    rows.push_back({ "N13 pass11 A2 comment before __has_include's (", false,
                     tokenPinHoldsOnRaw("#if __has_include /**/ (<x/*y>)\n#endif\nvoid guard_probe() {\n"
                                        "const char *s = \"*/\"; /*\nkey.lutGeneration = source.lut_generation;\n*/\n}\n",
                                        pin818) });
    rows.push_back({ "N14 pass11 A3 token-pasted use before the check", false,
                     dllHarnessPinsHold("#include \"dll_test_alloc.h\"\n#define JOIN(a,b) a##b\nint f(size_t n) {\n"
                                        "uint16_t *alt = dll_test_alloc_u16_zeroed(n, \"alt\", malloc);\n"
                                        "uint16_t *alt_ref = dll_test_alloc_u16_zeroed(n, \"alt_ref\", malloc);\n"
                                        "uint16_t *back = dll_test_alloc_u16_zeroed(n, \"back\", malloc);\n"
                                        "JOIN(al,t)[0] = 0;\n"
                                        "if (!alt || !alt_ref || !back) { free(alt); free(alt_ref); free(back); return 4; }\n"
                                        "return 0;\n}\n") });
    rows.push_back({ "N15 pass11 A4 extern \"C\" function body", false,
                     tokenPinHoldsOnRaw("extern \"C\" void guard_probe() {\n#if 0\nkey.lutGeneration = source.lut_generation;\n"
                                        "#endif\n}\n",
                                        pin818) });
    const std::string shadowAllocs = "uint16_t *alt = dll_test_alloc_u16_zeroed(n, \"alt\", malloc);\n"
                                     "uint16_t *alt_ref = dll_test_alloc_u16_zeroed(n, \"alt_ref\", malloc);\n"
                                     "uint16_t *back = dll_test_alloc_u16_zeroed(n, \"back\", malloc);\n";
    const std::string shadowCheck = "if (!alt || !alt_ref || !back) { free(alt); free(alt_ref); free(back); return 4; }\n";
    rows.push_back({ "N16 pass11 A5 shadowing inner block uses alt before its check", false,
                     dllHarnessPinsHold("#include \"dll_test_alloc.h\"\nint f(size_t n) {\n" + shadowAllocs + shadowCheck
                                        + "{\n" + shadowAllocs + "alt[0] = 0;\n" + shadowCheck + "}\nreturn 0;\n}\n") });
    // r6 iteration 2 rows: r6 adversary pass 12 A1, A2 on 5a80f00e, verbatim inputs (A2 on the synthetic harness)
    rows.push_back({ "N17 pass12 A1 backslash NUL newline splices a line comment", false,
                     tokenPinHoldsOnRaw(replaced818(std::string("// disabled \\") + '\0'
                                                    + "\nkey.lutGeneration = source.lut_generation;\n"),
                                        pin818) });
    rows.push_back({ "N18 pass12 A2 reallocation after the check, used unchecked", false,
                     dllHarnessPinsHold(head + allocs + check
                                        + "    free(alt); alt = dll_test_alloc_u16_zeroed(n, \"alt\", malloc); alt[0] = 0;\n"
                                        + tail) });
    rows.push_back({ "N19 pass12 A2 sibling: the address of back escapes", false,
                     dllHarnessPinsHold(head + allocs + check + "    uint16_t **pp = &back; *pp = 0;\n" + tail) });
    rows.push_back({ "G5 extern \"C\" { function } with the pin and no directive", true,
                     tokenPinHoldsOnRaw("extern \"C\" {\nvoid guard_probe() <%\nkey.lutGeneration = source.lut_generation;\n"
                                        "%>\n}\n",
                                        pin818) });

    // GREEN controls: the real product files, the in-order harness, and a header-name holding /* at file scope
    rows.push_back({ "G1 RenderFrameThread.cpp guard path", true, tokenPinHoldsOnRaw(cpp, pin818) });
    rows.push_back({ "G2 RenderFrameThread.h guard path", true,
                     codePinHoldsOnRaw(hdr, "&&lutGeneration==other.lutGeneration") });
    rows.push_back({ "G3 in-order harness", true, dllHarnessPinsHold(head + allocs + check + tail) });
    // r8 (key3 r7, FAIL CLOSED): in a skipped group the compiler lexes this /* as a comment opener, so a header-name
    // holding one is refused everywhere; this former GREEN control is now RED by design
    rows.push_back({ "G4 #include <a/*b> then the pin in a function (refused since r8)", false,
                     tokenPinHoldsOnRaw("#include <a/*b>\nvoid f()\n{\n    key.lutGeneration = source.lut_generation;\n}\n",
                                        pin818) });

    size_t failed = 0;
    for (const Row & row : rows)
    {
        const bool pass = row.actual == row.expected;
        failed += pass ? 0 : 1;
        std::printf("[red-row] r6 %s expected=%d actual=%d %s\n", row.id, int(row.expected), int(row.actual),
                    pass ? "PASS" : "FAIL");
    }
    std::printf("[red-row] r6 failed=%llu of %llu\n", static_cast<unsigned long long>(failed),
                static_cast<unsigned long long>(rows.size()));
    ASSERT_EQ(size_t(0), failed);
}

// ---- r8 RED rows (sol r7 pass13-A1: four write forms x three buffers; key3 r7 V3, V4, V5; r8 sibling sweep) -------
// Each row is the guard path a product test runs. On 4070e8ab the N rows FAIL; on r8 all PASS.
TEST(DualIsoGpuConfigureCache, R8RedFailClosedRows)
{
    struct Row
    {
        std::string id;
        bool expected;
        bool actual;
    };
    std::vector<Row> rows;
    const std::string head = "#include \"dll_test_alloc.h\"\n";
    const std::string allocs = "int f(size_t n) {\n"
                               "    uint16_t *alt = dll_test_alloc_u16_zeroed(n, \"alt\", malloc);\n"
                               "    uint16_t *alt_ref = dll_test_alloc_u16_zeroed(n, \"alt_ref\", malloc);\n"
                               "    uint16_t *back = dll_test_alloc_u16_zeroed(n, \"back\", malloc);\n";
    const std::string check = "    if (!alt || !alt_ref || !back) { free(alt); free(alt_ref); free(back); return 4; }\n";
    const std::string tail = "    return 0;\n}\n";
    // B1: sol pass13-A1, every bypass form for EACH buffer, after the checked allocation run
    for (const char * name : { "alt", "alt_ref", "back" })
    {
        const std::string b(name);
        const std::string forms[4][2] = {
            { "parenthesized allocation",
              "    free(" + b + "); (" + b + ") = dll_test_alloc_u16_zeroed(n, \"" + b + "\", malloc); " + b + "[0] = 0;\n" },
            { "parenthesized address", "    uint16_t **slot = &(" + b + "); *slot = nullptr; " + b + "[0] = 0;\n" },
            { "reference binding", "    uint16_t *&slot = " + b + "; slot = nullptr; " + b + "[0] = 0;\n" },
            { "compound write", "    " + b + " += n; " + b + "[0] = 0;\n" },
        };
        for (const auto & form : forms)
            rows.push_back({ "N-B1 " + b + " " + form[0], false,
                             dllHarnessPinsHold(head + allocs + check + form[1] + tail) });
    }
    // r8 sibling sweep of B1 (key3 r7 hardening siblings, and the comma operator): each writes, binds or escapes a
    // buffer after its check, or hides the write in a macro
    rows.push_back({ "N-B1s outer alt{nullptr} shadowed by an inner checked run, used outside", false,
                     dllHarnessPinsHold(head + "int f(size_t n) {\n    uint16_t *alt{nullptr};\n    {\n"
                                        + allocs.substr(allocs.find('\n') + 1) + check + "    }\n    alt[0] = 0;\n"
                                        + tail) });
    rows.push_back({ "N-B1s bitand address", false,
                     dllHarnessPinsHold(head + allocs + check + "    uint16_t **pp = bitand back; *pp = 0;\n" + tail) });
    rows.push_back({ "N-B1s increment", false, dllHarnessPinsHold(head + allocs + check + "    alt++;\n" + tail) });
    rows.push_back({ "N-B1s comma operator write", false,
                     dllHarnessPinsHold(head + allocs + check + "    (0, alt) = nullptr; alt[0] = 0;\n" + tail) });
    rows.push_back({ "N-B1s by-reference call", false,
                     dllHarnessPinsHold(head + allocs + check + "    std::swap(alt, back);\n" + tail) });
    rows.push_back({ "N-B1s token-pasted write after the check", false,
                     dllHarnessPinsHold("#include \"dll_test_alloc.h\"\n#define JOIN(a,b) a##b\n" + allocs + check
                                        + "    JOIN(al,t) = nullptr;\n" + tail) });
    rows.push_back({ "N-B1s an allowed callee redefined as a write", false,
                     dllHarnessPinsHold("#include \"dll_test_alloc.h\"\n#define memcmp(a, b, c) ((a) = nullptr, 0)\n"
                                        + allocs + check + "    (void)memcmp(alt, back, n);\n" + tail) });
    // r8 iteration 1 (adversary pass 14 A2 on df3dc890, verbatim): a lambda named f_run binds alt by reference
    rows.push_back({ "N-A2 a lambda named f_run takes alt by reference", false,
                     dllHarnessPinsHold("#include \"dll_test_alloc.h\"\nint f(size_t n){\n"
                                        "uint16_t*alt=dll_test_alloc_u16_zeroed(n,\"alt\",malloc);\n"
                                        "uint16_t*alt_ref=dll_test_alloc_u16_zeroed(n,\"alt_ref\",malloc);\n"
                                        "uint16_t*back=dll_test_alloc_u16_zeroed(n,\"back\",malloc);\n"
                                        "if(!alt||!alt_ref||!back){free(alt);free(alt_ref);free(back);return 4;}\n"
                                        "{auto f_run=[](uint16_t*&p){p=nullptr;};f_run(alt);}\n"
                                        "return memcmp(alt,back,n*sizeof(uint16_t))==0;\n}\n") });
    rows.push_back({ "N-A2s a file-scope function named free", false,
                     dllHarnessPinsHold(head + "static void free(uint16_t *&p) { p = nullptr; }\n" + allocs + check
                                        + "    free(alt);\n    (void)memcmp(alt, back, n);\n" + tail) });
    // r8 iteration 2 (adversary pass 15 A1 on 2b390af7, verbatim): a pointer-returning function named free
    rows.push_back({ "N-A1p15 a pointer-returning function named free", false,
                     dllHarnessPinsHold("#include \"dll_test_alloc.h\"\nstatic void *free(uint16_t *&p){p=nullptr;return nullptr;}\n"
                                        "int f(size_t n){uint16_t *alt=dll_test_alloc_u16_zeroed(n,\"alt\",malloc);"
                                        "uint16_t *alt_ref=dll_test_alloc_u16_zeroed(n,\"alt_ref\",malloc);"
                                        "uint16_t *back=dll_test_alloc_u16_zeroed(n,\"back\",malloc);"
                                        "if(!alt||!alt_ref||!back){free(alt);free(alt_ref);free(back);return 4;}"
                                        "free(alt);return memcmp(alt,back,n*sizeof(uint16_t))==0;}\n") });
    // GREEN: the real harness, and a synthetic one that only passes each buffer to f_run, memcmp and free
    rows.push_back({ "G-B1 dll_test.cpp", true, dllHarnessPinsHold(repoText("tools/gpu/backend/dll_test.cpp")) });
    rows.push_back({ "G-B1 synthetic f_run, memcmp, free", true,
                     dllHarnessPinsHold(head + allocs + check
                                        + "    if (f_run(b, &frame, h_in, IGPU_OUT_CPU16, alt, 0) != 0) { return 5; }\n"
                                          "    const int same = memcmp(alt, alt_ref, n * sizeof(uint16_t)) == 0;\n"
                                          "    (void)memcmp(back, alt, n);\n    free(alt);\n    free(alt_ref);\n"
                                          "    free(back);\n    (void)same;\n"
                                        + tail) });

    // B2: key3 r7 V3, V4, V5, on RenderFrameThread.cpp with the live :818 statement deleted
    const std::string cpp = repoTextOf("platform/qt/RenderFrameThread.cpp");
    ASSERT_TRUE(!cpp.empty());
    const std::string line818 = "key.lutGeneration = source.lut_generation;";
    const size_t at818 = cpp.find(line818);
    ASSERT_TRUE(at818 != std::string::npos);
    const std::string deleted818 = cpp.substr(0, at818) + cpp.substr(at818 + line818.size());
    const char * const pin818 = "key.lutGeneration=source.lut_generation;";
    rows.push_back({ "N-B2 V4 #define body holds __has_include(<x/*y>)", false,
                     tokenPinHoldsOnRaw("#define GUARD_PROBE __has_include(<x/*y>)\n"
                                        "key.lutGeneration = source.lut_generation;\n// */\n" + deleted818,
                                        pin818) });
    rows.push_back({ "N-B2 V3 header-name not closed on its line", false,
                     tokenPinHoldsOnRaw("#if __has_include(<x/*y\nkey.lutGeneration = source.lut_generation;\n*/ >)\n"
                                        "#endif\n" + deleted818,
                                        pin818) });
    rows.push_back({ "N-B2 V5 unevaluated #elif __has_include(<x/*y>)", false,
                     tokenPinHoldsOnRaw("#if 1\n#elif __has_include(<x/*y>)\nkey.lutGeneration = source.lut_generation;\n"
                                        "// */\n#endif\n" + deleted818,
                                        pin818) });
    // r8 sibling sweep of B2: a skipped group never forms a header-name, so its /* opens a comment there
    rows.push_back({ "N-B2s #include <x/*y> in a skipped group", false,
                     tokenPinHoldsOnRaw("#if 0\n#include <x/*y>\n#endif\nkey.lutGeneration = source.lut_generation;\n"
                                        "*/\n#endif\n" + deleted818,
                                        pin818) });
    // RED on both heads; pins the r8 backslash refusal (a string literal and a quoted header-name end differently)
    rows.push_back({ "N-B2s quoted header-name with a backslash", false,
                     tokenPinHoldsOnRaw("#include \"a\\\" /*\nkey.lutGeneration = source.lut_generation;\n*/\n"
                                        + deleted818,
                                        pin818) });
    // GREEN: clean header-names on #if lines (the MainWindow.cpp form), and the real file
    rows.push_back({ "G-B2 RenderFrameThread.cpp", true, tokenPinHoldsOnRaw(cpp, pin818) });
    rows.push_back({ "G-B2 #if __has_include(<a/b.h>) at file scope", true,
                     tokenPinHoldsOnRaw("#if __has_include(<a/b.h>)\n#endif\n" + cpp, pin818) });
    rows.push_back({ "G-B2 #if defined(__has_include) / #if __has_include(\"x.h\")", true,
                     tokenPinHoldsOnRaw("#if defined(__has_include)\n#  if __has_include(\"build_buildinfo.h\")\n#  endif\n"
                                        "#endif\n" + cpp,
                                        pin818) });

    size_t failed = 0;
    for (const Row & row : rows)
    {
        const bool pass = row.actual == row.expected;
        failed += pass ? 0 : 1;
        std::printf("[red-row] r8 %s expected=%d actual=%d %s\n", row.id.c_str(), int(row.expected), int(row.actual),
                    pass ? "PASS" : "FAIL");
    }
    std::printf("[red-row] r8 failed=%llu of %llu\n", static_cast<unsigned long long>(failed),
                static_cast<unsigned long long>(rows.size()));
    ASSERT_EQ(size_t(0), failed);
}

// r6 property (FIX-ROUND-CLASS-SWEEP-1 item 4): generated header-names holding every comment and quote opener, after
// every include spelling, at file scope. The test keeps its r6 name; since r8 its oracle is the fail-closed rule in
// the comment inside it (a header-name the compiler could read two ways is refused, never one opaque token).
TEST(DualIsoGpuConfigureCache, AHeaderNameIsOneOpaqueTokenInGeneratedInputs)
{
    // r8 (key3 r7 V3-V5): the oracle is no longer "one opaque token". The compiler forms a header-name only in an
    // executed #include or an evaluated #if/#elif, so the guard REFUSES (pin false) any header-name candidate whose
    // two readings differ: one not closed on its line, a `<...>` holding a comment opener or a quote, a `"..."` holding
    // a backslash, or `__has_include` anywhere but an #if/#elif line. Everywhere else the pin holds exactly when no
    // `#define key` line follows. `ifLine` false marks the V4 lead (a #define body).
    struct Lead
    {
        const char * text;
        const char * suffix;
        bool ifLine;
    };
    const Lead leads[] = { { "#include ", "", true }, { "# include ", "", true }, { "%:include ", "", true },
                           { "#  include_next ", "", true }, { "#if __has_include(", ")\n#endif", true },
                           { "#if __has_include (", ")\n#endif", true }, { "#if __has_include( ", ")\n#endif", true },
                           { "%:if __has_include_next(", ")\n#endif", true },
                           // r6 iteration 1 (pass 11 A2): a block comment where a space may stand
                           { "#if __has_include /**/ (", ")\n#endif", true },
                           { "#if __has_include(/* c */", ")\n#endif", true }, { "#include/**/", "", true },
                           { "# /**/ include ", "", true },
                           // r8: key3 r7 V4 (a #define body) and V5 (an #elif after a taken #if)
                           { "#define GUARD_PROBE __has_include(", ")", false },
                           { "#if 1\n#elif __has_include(", ")\n#endif", true } };
    const char * const payloads[] = { "x/*y", "a//b", "a'b", "x*/y", "p/*q*/r", "a/b", "c", "/*", "a\\b" };
    const auto risky = [](const std::string & payload, bool quoted) {
        if (quoted) return payload.find('\\') != std::string::npos;
        return payload.find("/*") != std::string::npos || payload.find("//") != std::string::npos
               || payload.find('"') != std::string::npos || payload.find('\'') != std::string::npos;
    };
    size_t cases = 0;
    size_t mismatches = 0;
    for (const Lead & lead : leads)
    {
        for (const char * payload : payloads)
        {
            for (int quoted = 0; quoted < 2; ++quoted)
            {
                // r8 (key3 r7 V3): closed == 0 moves the closer and the suffix past the pin, onto a later line
                for (int closed = 0; closed < 2; ++closed)
                {
                    for (int withDefine = 0; withDefine < 2; ++withDefine)
                    {
                        const std::string closer = std::string(quoted ? "\"" : ">") + lead.suffix;
                        std::string input = std::string(lead.text) + (quoted ? "\"" : "<") + payload;
                        if (closed) input += closer;
                        input += "\n";
                        if (withDefine) input += "#define key (decoy)\n";
                        input += "// */\nvoid f()\n{\n    key.lutGeneration = source.lut_generation;\n}\n";
                        if (!closed) input += "*/ " + closer + "\n";
                        const bool expected = lead.ifLine && closed && !risky(payload, quoted != 0) && withDefine == 0;
                        const bool actual = hasToken(squeezeText(input, true), "key.lutGeneration=source.lut_generation;");
                        ++cases;
                        if (actual != expected)
                        {
                            ++mismatches;
                            std::printf("[dualiso-configure-cache] header-name mismatch: lead=\"%s\" payload=%s "
                                        "quoted=%d closed=%d define=%d expected=%d actual=%d\n",
                                        lead.text, payload, quoted, closed, withDefine, int(expected), int(actual));
                        }
                    }
                }
            }
        }
    }
    std::printf("[dualiso-configure-cache] header-name property: cases=%llu mismatches=%llu\n",
                static_cast<unsigned long long>(cases), static_cast<unsigned long long>(mismatches));
    ASSERT_EQ(size_t(0), mismatches);
    ASSERT_EQ(size_t(14 * 9 * 2 * 2 * 2), cases);
}

// ---- r22 (sol r21 #1): the warm-output reuse gate after a native configure whose count is not yet published -------
//
// Sol's schedule: with reuse on, the recon worker's set_iso_pattern stores 0011 in the backend while the pattern count
// still reads 11; if both of the present's post-compare reads land in that interval, decide() returns Hit and AMaZE is
// skipped although the backend state already changed. The fake's after-store hook runs exactly there: the native state
// has changed and llrawproc_gpu_recon_run_backend has not yet run its next statement. decide() is run from inside it,
// reading the three process-wide counts the way GpuDisplayWindow's readLiveConfigureCounts does, with a compare that
// says "equal". Any outcome but recon_configured_since_warm is the race. Clip (set_clip) and LUT (set_luts) alike.

namespace
{

// The loads of GpuDisplayWindow's readLiveConfigureCounts, in its order; afterLutsLoad (tests only) runs between the
// luts load and the next one.
playback_warm_output_reuse::LiveCounts liveConfigureCountsLikeThePresent(const std::function<void()> & afterLutsLoad)
{
    playback_warm_output_reuse::LiveCounts now;
    now.setClip = llrpGpuPlaybackReconSetClipCount();
    now.setLuts = llrpGpuPlaybackReconSetLutsCount();
    if (afterLutsLoad) afterLutsLoad();
    now.setPattern = llrpGpuPlaybackReconSetIsoPatternCount();
    now.generation = llrpGpuPlaybackReconConfigureGeneration();   // r22 adversary A1: last
    return now;
}

playback_warm_output_reuse::LiveCounts liveConfigureCountsLikeThePresent()
{
    return liveConfigureCountsLikeThePresent(std::function<void()>());
}

struct RaceProbe
{
    int kind = -1;                      // which fake store runs the decision (0 pattern, 1 clip, 2 luts)
    int probes = 0;
    playback_warm_output_reuse::Key warmKey;
    playback_warm_output_reuse::Reason reason = playback_warm_output_reuse::Reason::None;
};

RaceProbe g_race;

playback_warm_output_reuse::Key raceWarmKeyFromLiveCounts()
{
    playback_warm_output_reuse::Key k;
    k.valid = true;
    k.frame = 1;
    k.width = 4;
    k.height = 4;
    k.blackLevel = 100;
    k.wb[0] = 2.0;
    k.wb[1] = 1.0;
    k.wb[2] = 1.5;
    k.captureId = 7;
    k.state.valid = true;
    const playback_warm_output_reuse::LiveCounts c = liveConfigureCountsLikeThePresent();
    k.setClipCountAfterWarm = c.setClip;
    k.setLutsCountAfterWarm = c.setLuts;
    k.setPatternCountAfterWarm = c.setPattern;
    k.configureGenerationAfterWarm = c.generation;
    return k;
}

playback_warm_output_reuse::Reason decideWithAnEqualCompare(const playback_warm_output_reuse::Key & warmKey)
{
    bool attempted = false;
    return playback_warm_output_reuse::decide(
        true, true, warmKey, warmKey, false, false, [] { return liveConfigureCountsLikeThePresent(); },
        [](bool * equal, QString * why)
        {
            *equal = true;
            why->clear();
            return true;
        },
        &attempted);
}

void raceProbeAfterNativeStore(int kind)
{
    if (kind != g_race.kind) return;
    ++g_race.probes;
    g_race.reason = decideWithAnEqualCompare(g_race.warmKey);
}

struct AfterStoreHookScope
{
    AfterStoreHookScope() { llrpSetFakeGpuBackendAfterConfigureStoreHookForTesting(raceProbeAfterNativeStore); }
    ~AfterStoreHookScope()
    {
        llrpSetFakeGpuBackendAfterConfigureStoreHookForTesting(nullptr);
        g_race = RaceProbe();
    }
};

// One configure kind: warm on `warmState`, then run `changed` with the decision taken inside the fake's store of `kind`.
void expectTheDecisionInsideTheNativeStoreIsAMiss(const char * label, int kind, const llrpGpuPlaybackReconState_t & warmState,
                                                  const llrpGpuPlaybackReconState_t & changed)
{
    int ok = 0;
    (void)configureWorkOf(warmState, &ok);
    ASSERT_EQ(1, ok);
    g_race = RaceProbe();
    g_race.warmKey = raceWarmKeyFromLiveCounts();
    // not vacuous: with no configure since the warm the same decision is a hit
    ASSERT_EQ(std::string("hit"), std::string(playback_warm_output_reuse::reasonName(decideWithAnEqualCompare(g_race.warmKey))));
    g_race.kind = kind;
    (void)configureWorkOf(changed, &ok);
    ASSERT_EQ(1, ok);
    std::printf("[dualiso-configure-cache] r22 race %s: probes=%d reason_inside_native_store=%s\n", label, g_race.probes,
                playback_warm_output_reuse::reasonName(g_race.reason));
    ASSERT_EQ(1, g_race.probes);
    ASSERT_EQ(std::string("recon_configured_since_warm"),
              std::string(playback_warm_output_reuse::reasonName(g_race.reason)));
    g_race.kind = -1;
}

} // namespace

TEST(DualIsoGpuConfigureCache, AReuseDecisionInsideANativePatternStoreIsNeverAHit)
{
    FakeBackendScope scope;
    AfterStoreHookScope hook;
    llrpGpuPlaybackReconState_t warm = configureState(1);
    setPattern(warm, 1, 1, 0, 0);
    llrpGpuPlaybackReconState_t changed = configureState(2);
    setPattern(changed, 0, 0, 1, 1);   // sol's 1100 -> 0011: a pattern-only configure (set_iso_pattern)
    expectTheDecisionInsideTheNativeStoreIsAMiss("set_iso_pattern", 0, warm, changed);
}

TEST(DualIsoGpuConfigureCache, AReuseDecisionInsideANativeClipStoreIsNeverAHit)
{
    FakeBackendScope scope;
    AfterStoreHookScope hook;
    llrpGpuPlaybackReconState_t changed = configureState(2);
    changed.black_level = 64;   // a level change: set_clip (then set_luts)
    expectTheDecisionInsideTheNativeStoreIsAMiss("set_clip", 1, configureState(1), changed);
}

TEST(DualIsoGpuConfigureCache, AReuseDecisionInsideANativeLutStoreIsNeverAHit)
{
    FakeBackendScope scope;
    AfterStoreHookScope hook;
    llrpGpuPlaybackReconState_t changed = configureState(2);
    changed.ev_correction = -2.0;   // a LUT-key-only change: set_luts alone
    expectTheDecisionInsideTheNativeStoreIsAMiss("set_luts", 2, configureState(1), changed);
}

// The warm's side of the same gate. The warm key's counts are the ones its own run read under the backend mutex
// (llrpGpuPlaybackReconTakeLastRunConfigureCounts), so a configure another thread has PUBLISHED but not yet STORED
// when the warm builds its key is still outside the key, and the present misses. Counts read after the run, outside
// the lock (the r21 key), would take that configure in, and the present would hit once the store lands.
namespace
{

struct WarmSideGate
{
    std::mutex m;
    std::condition_variable cv;
    bool inStore = false;   // the other thread's fake set_iso_pattern has stored and is waiting
    bool release = false;   // the warm thread is done reading; the store may return
};

WarmSideGate * g_warmSide = nullptr;

void warmSideHoldInsideTheStore(int kind)
{
    if (kind != 0 || !g_warmSide) return;
    std::unique_lock<std::mutex> lock(g_warmSide->m);
    g_warmSide->inStore = true;
    g_warmSide->cv.notify_all();
    g_warmSide->cv.wait(lock, [] { return g_warmSide->release; });
}

} // namespace

TEST(DualIsoGpuConfigureCache, TheWarmKeyIsTakenUnderTheBackendLockSoAConfigureInFlightIsNotInIt)
{
    FakeBackendScope scope;
    int ok = 0;
    llrpGpuPlaybackReconState_t warm = configureState(1);
    setPattern(warm, 1, 1, 0, 0);
    (void)llrpGpuPlaybackReconTakeLastRunConfigureCounts(nullptr, nullptr, nullptr, nullptr);
    (void)configureWorkOf(warm, &ok);   // the warm's run, on this thread
    ASSERT_EQ(1, ok);

    WarmSideGate gate;
    g_warmSide = &gate;
    llrpSetFakeGpuBackendAfterConfigureStoreHookForTesting(warmSideHoldInsideTheStore);
    int otherOk = 0;
    std::thread other([&otherOk]
    {
        llrpGpuPlaybackReconState_t changed = configureState(2);
        setPattern(changed, 0, 0, 1, 1);
        otherOk = runState(changed);
    });
    bool reachedTheStore = false;
    {
        std::unique_lock<std::mutex> lock(gate.m);
        reachedTheStore = gate.cv.wait_for(lock, std::chrono::seconds(30), [&gate] { return gate.inStore; });
    }
    // the other thread holds the backend mutex inside its native pattern store; its count is already published
    uint64_t c = 0, l = 0, p = 0, g = 0;
    const int keyed = llrpGpuPlaybackReconTakeLastRunConfigureCounts(&c, &l, &p, &g);
    const playback_warm_output_reuse::LiveCounts afterRunOutsideTheLock = liveConfigureCountsLikeThePresent();
    {
        std::lock_guard<std::mutex> lock(gate.m);
        gate.release = true;
    }
    gate.cv.notify_all();
    other.join();
    llrpSetFakeGpuBackendAfterConfigureStoreHookForTesting(nullptr);
    g_warmSide = nullptr;
    ASSERT_TRUE(reachedTheStore);
    ASSERT_EQ(1, otherOk);
    ASSERT_EQ(1, keyed);
    // a second take finds nothing: the counts are this run's, once
    ASSERT_EQ(0, llrpGpuPlaybackReconTakeLastRunConfigureCounts(nullptr, nullptr, nullptr, nullptr));

    playback_warm_output_reuse::Key underLock = raceWarmKeyFromLiveCounts();
    underLock.setClipCountAfterWarm = c;
    underLock.setLutsCountAfterWarm = l;
    underLock.setPatternCountAfterWarm = p;
    underLock.configureGenerationAfterWarm = g;
    playback_warm_output_reuse::Key afterRun = underLock;
    afterRun.setClipCountAfterWarm = afterRunOutsideTheLock.setClip;
    afterRun.setLutsCountAfterWarm = afterRunOutsideTheLock.setLuts;
    afterRun.setPatternCountAfterWarm = afterRunOutsideTheLock.setPattern;
    afterRun.configureGenerationAfterWarm = afterRunOutsideTheLock.generation;
    ASSERT_EQ(g + 1, afterRunOutsideTheLock.generation);
    std::printf("[dualiso-configure-cache] r22 warm side: pattern under_lock=%llu after_run=%llu live_now=%llu\n",
                (unsigned long long)p, (unsigned long long)afterRunOutsideTheLock.setPattern,
                (unsigned long long)llrpGpuPlaybackReconSetIsoPatternCount());
    ASSERT_EQ(p + 1, afterRunOutsideTheLock.setPattern);   // the in-flight configure was published, not yet stored
    // the backend now holds 0011: the key taken under the lock misses ...
    ASSERT_EQ(std::string("recon_configured_since_warm"),
              std::string(playback_warm_output_reuse::reasonName(decideWithAnEqualCompare(underLock))));
    // ... where the r21 key (read after the run, outside the lock) would have been a hit
    ASSERT_EQ(std::string("hit"), std::string(playback_warm_output_reuse::reasonName(decideWithAnEqualCompare(afterRun))));
}

// adversary r22 A1: a torn final read. The present reads clip, then luts, then pattern; a worker that publishes AND
// stores a set_luts after the final read's luts load and before its pattern load leaves every per-kind count the
// present loads at its warm value, although the backend changed before decide()'s last load. The present's read set
// must end with one load that every configure publishes to before its native call (the configure generation), so
// that no store can precede the final authorizing load unseen.
TEST(DualIsoGpuConfigureCache, AReuseDecisionWhoseFinalReadIsTornByAConfigureIsNeverAHit)
{
    FakeBackendScope scope;
    int ok = 0;
    (void)configureWorkOf(configureState(1), &ok);
    ASSERT_EQ(1, ok);
    const playback_warm_output_reuse::Key warmKey = raceWarmKeyFromLiveCounts();
    int reads = 0;
    int tornConfigureOk = 0;
    bool attempted = false;
    const playback_warm_output_reuse::Reason reason = playback_warm_output_reuse::decide(
        true, true, warmKey, warmKey, false, false,
        [&]()
        {
            ++reads;
            // read 1 is the gate's, 2 and 3 the post-compare pair: tear read 3 after its luts load
            return liveConfigureCountsLikeThePresent([&]()
            {
                if (reads != 3) return;
                llrpGpuPlaybackReconState_t changed = configureState(2);
                changed.ev_correction = -2.0;   // a LUT-key-only change: set_luts publishes and stores
                tornConfigureOk = runState(changed);
            });
        },
        [](bool * equal, QString * why)
        {
            *equal = true;
            why->clear();
            return true;
        },
        &attempted);
    std::printf("[dualiso-configure-cache] r22 A1 torn final read: reads=%d configure_ok=%d reason=%s\n", reads,
                tornConfigureOk, playback_warm_output_reuse::reasonName(reason));
    ASSERT_EQ(3, reads);
    ASSERT_EQ(1, tornConfigureOk);
    ASSERT_EQ(std::string("recon_configured_since_warm"), std::string(playback_warm_output_reuse::reasonName(reason)));
}

// A run that recorded no counts (it never reached the configure) leaves the take empty, and the warm's key then holds
// kNoKeyCount, which no live count equals.
TEST(DualIsoGpuConfigureCache, AWarmWithNoRecordedCountsIsNeverReused)
{
    (void)llrpGpuPlaybackReconTakeLastRunConfigureCounts(nullptr, nullptr, nullptr, nullptr);
    uint64_t c = 5, l = 5, p = 5, g = 5;
    ASSERT_EQ(0, llrpGpuPlaybackReconTakeLastRunConfigureCounts(&c, &l, &p, &g));
    ASSERT_EQ((uint64_t)5, c);   // outputs untouched when nothing was recorded
    ASSERT_EQ((uint64_t)5, g);
    playback_warm_output_reuse::Key k = raceWarmKeyFromLiveCounts();
    k.setClipCountAfterWarm = playback_recon_warm_run::kNoKeyCount;
    k.setLutsCountAfterWarm = playback_recon_warm_run::kNoKeyCount;
    k.setPatternCountAfterWarm = playback_recon_warm_run::kNoKeyCount;
    k.configureGenerationAfterWarm = playback_recon_warm_run::kNoKeyCount;
    ASSERT_EQ(std::string("recon_configured_since_warm"),
              std::string(playback_warm_output_reuse::reasonName(decideWithAnEqualCompare(k))));
}

// ---- DUALISO-CACHE-FAILURE-FIXTURES-1 ----------------------------------------------------------------------------
extern "C" int llrpFakeGpuBackendFreedInUseRetainedForTesting(void);
extern "C" int llrpSetFakeGpuBackendReducedIsoNotchSymbolForTesting(int present);

// A2 (sol: "the current recovery fixture reinstalls the fake backend"): a set_iso_pattern the backend REFUSES falls back
// to a full set_clip at the same dims, on ONE installed fake with no reinstall and no symbol toggle. The playback path
// does not validate is_bright (llrawproc.c:695, :706-737) and the fake setter refuses a non-binary value (:1440), as the
// CUDA setter does (igpu_recon_cuda.cu:2517), so the pattern {1,2,0,0} reaches the refusal with no new seam.
TEST(DualIsoGpuConfigureCache, AFailingSetIsoPatternFallsBackToASameSizeSetClipAndKeepsTheLuts)
{
    FakeBackendScope scope;
    int ok = 0;
    llrpGpuPlaybackReconState_t s1 = configureState(1);
    setPattern(s1, 1, 1, 0, 0);
    const Counts first = configureWorkOf(s1, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(1u, first.setClip);
    ASSERT_EQ(1u, first.setLuts);
    const void * lutsBefore[5] = { nullptr, nullptr, nullptr, nullptr, nullptr };
    ASSERT_EQ(1, llrpFakeGpuBackendLastRunStateForTesting(nullptr, nullptr, nullptr, nullptr, nullptr, &lutsBefore[0],
                                                           &lutsBefore[1], &lutsBefore[2], &lutsBefore[3],
                                                           &lutsBefore[4], nullptr));
    double deviceBefore[5] = { -1.0, -1.0, -1.0, -1.0, -1.0 };
    for (int k = 0; k < 5; ++k) ASSERT_EQ(1, llrpFakeGpuBackendDeviceLutEntryForTesting(k, &deviceBefore[k]));

    // a retained output held across the failing frame: the same-size fallback must not free it or be refused
    std::vector<uint16_t> input(16, 100);
    llrpGpuPlaybackRetainedDeviceBayer16_t held = {};
    int heldRc = -99;
    llrpGpuPlaybackReconTiming_t heldTiming = {};
    llrpGpuPlaybackReconState_t heldState = configureState(1);
    setPattern(heldState, 1, 1, 0, 0);
    ASSERT_EQ(1, llrpGpuPlaybackReconRunRetainedDeviceBayer16(&heldState, input.data(), input.size() * sizeof(uint16_t),
                                                              &held, &heldRc, &heldTiming));
    ASSERT_EQ(0, heldRc);
    ASSERT_EQ(1, held.valid);
    const uint64_t refusalsBefore = llrpGpuPlaybackReconClipDimsChangeRefusals();

    // frame 2 {1,2,0,0}: the pattern call is made (and counted) and refused; the fallback is one same-size set_clip
    llrpGpuPlaybackReconState_t s2 = configureState(2);
    setPattern(s2, 1, 2, 0, 0);
    const uint64_t patternCountBefore = llrpGpuPlaybackReconSetIsoPatternCount();
    const uint64_t fakeSetsBefore = patternState().setCalls;
    const Counts d2 = configureWorkOf(s2, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(patternCountBefore + 1, llrpGpuPlaybackReconSetIsoPatternCount());   // a refused call stays counted
    ASSERT_EQ(fakeSetsBefore, patternState().setCalls);                            // the fake stored nothing
    ASSERT_EQ(1u, d2.setClip);
    ASSERT_EQ(0u, d2.setLuts);
    int seen[4] = { -1, -1, -1, -1 };
    const void * lutsAfter[5] = { nullptr, nullptr, nullptr, nullptr, nullptr };
    ASSERT_EQ(1, llrpFakeGpuBackendLastRunStateForTesting(nullptr, nullptr, nullptr, nullptr, seen, &lutsAfter[0],
                                                           &lutsAfter[1], &lutsAfter[2], &lutsAfter[3], &lutsAfter[4],
                                                           nullptr));
    ASSERT_EQ(1, seen[0]);
    ASSERT_EQ(2, seen[1]);
    ASSERT_EQ(0, seen[2]);
    ASSERT_EQ(0, seen[3]);
    for (int k = 0; k < 5; ++k) ASSERT_TRUE(lutsAfter[k] == lutsBefore[k]);
    for (int k = 0; k < 5; ++k)
    {
        double now = -1.0;
        ASSERT_EQ(1, llrpFakeGpuBackendDeviceLutEntryForTesting(k, &now));
        ASSERT_EQ(deviceBefore[k], now);
    }
    ASSERT_EQ(0, llrpFakeGpuBackendFreedInUseRetainedForTesting());
    ASSERT_EQ(refusalsBefore, llrpGpuPlaybackReconClipDimsChangeRefusals());

    // the same frame again is quiet: the fallback's set_clip left the backend holding {1,2,0,0}
    const uint64_t patternCountRepeat = llrpGpuPlaybackReconSetIsoPatternCount();
    const Counts repeat = configureWorkOf(s2, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(0u, repeat.setClip);
    ASSERT_EQ(0u, repeat.setLuts);
    ASSERT_EQ(patternCountRepeat, llrpGpuPlaybackReconSetIsoPatternCount());

    // frame 4 {1,0,0,1}: the pattern-only path is back
    llrpGpuPlaybackReconState_t s4 = configureState(4);
    setPattern(s4, 1, 0, 0, 1);
    const uint64_t patternCount4 = llrpGpuPlaybackReconSetIsoPatternCount();
    const Counts d4 = configureWorkOf(s4, &ok);
    ASSERT_EQ(1, ok);
    ASSERT_EQ(patternCount4 + 1, llrpGpuPlaybackReconSetIsoPatternCount());
    ASSERT_EQ(0u, d4.setClip);
    ASSERT_EQ(0u, d4.setLuts);
    const PatternState p4 = patternState();
    ASSERT_EQ(1, p4.lastRun[0]);
    ASSERT_EQ(0, p4.lastRun[1]);
    ASSERT_EQ(0, p4.lastRun[2]);
    ASSERT_EQ(1, p4.lastRun[3]);

    ASSERT_EQ(0, llrpFakeGpuBackendFreedInUseRetainedForTesting());
    ASSERT_NE(0, llrpGpuPlaybackReconReleaseRetainedDeviceBayer16(held.token));
}

// A3: llrpFakeGpuBackendLastRunStateForTesting's notch is the one the last SUCCESSFUL run captured (llrawproc.c:1619),
// not the live flag: a later notch set, a failed run and a symbol removal all move the live flag without a run.
TEST(DualIsoGpuConfigureCache, TheLastRunAccessorReportsTheNotchTheRunSawNotTheLiveFlag)
{
    FakeBackendScope scope;
    std::vector<uint16_t> input(16, 100);
    int rc = -99;
    llrpGpuPlaybackReconState_t reduced = configureState(1);
    setPattern(reduced, 1, 1, 0, 0);
    ASSERT_EQ(1, llrpGpuPlaybackReconRunReducedNotchProbeForTesting(&reduced, input.data(),
                                                                     input.size() * sizeof(uint16_t), &rc));
    ASSERT_EQ(0, rc);
    int notch = -1;
    int lastRunFlag = -2;
    int seen[4] = { -1, -1, -1, -1 };
    int w = 0, h = 0, bl = 0, wh = 0;
    ASSERT_EQ(1, llrpFakeGpuBackendLastRunStateForTesting(&w, &h, &bl, &wh, seen, nullptr, nullptr, nullptr, nullptr,
                                                           nullptr, &notch));
    llrpFakeGpuBackendReducedIsoNotchStateForTesting(&lastRunFlag, nullptr, nullptr, nullptr);
    ASSERT_EQ(1, notch);
    ASSERT_EQ(lastRunFlag, notch);
    const int okW = w, okH = h, okBlack = bl, okWhite = wh;
    const int okSeen[4] = { seen[0], seen[1], seen[2], seen[3] };

    // a full-dims run on new levels and a new pattern tells the notch 0, then fails before the fake captures anything
    llrpFakeGpuBackendInjectRunFailureForTesting(-1, 0, "x");
    llrpGpuPlaybackReconState_t failing = configureState(2);
    setPattern(failing, 1, 0, 0, 1);
    failing.black_level = 64;
    ASSERT_EQ(0, runState(failing));
    int lastRunFlagAfterFailure = -2;
    llrpFakeGpuBackendReducedIsoNotchStateForTesting(&lastRunFlagAfterFailure, nullptr, nullptr, nullptr);
    ASSERT_EQ(1, lastRunFlagAfterFailure);   // the fake's own last-run record did not move either
    notch = -1;
    int seenAfter[4] = { -1, -1, -1, -1 };
    ASSERT_EQ(1, llrpFakeGpuBackendLastRunStateForTesting(&w, &h, &bl, &wh, seenAfter, nullptr, nullptr, nullptr,
                                                           nullptr, nullptr, &notch));
    ASSERT_EQ(1, notch);
    ASSERT_EQ(okW, w);
    ASSERT_EQ(okH, h);
    ASSERT_EQ(okBlack, bl);
    ASSERT_EQ(okWhite, wh);
    for (int k = 0; k < 4; ++k) ASSERT_EQ(okSeen[k], seenAfter[k]);

    // the symbol goes away: the live flag is forced to 0 (llrawproc.c:2098), the last run's stays 1
    ASSERT_EQ(1, llrpSetFakeGpuBackendReducedIsoNotchSymbolForTesting(0));
    notch = -1;
    ASSERT_EQ(1, llrpFakeGpuBackendLastRunStateForTesting(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                                           nullptr, nullptr, nullptr, &notch));
    ASSERT_EQ(1, notch);

    // the symbol is back: a successful full-dims run reports 0
    ASSERT_EQ(1, llrpSetFakeGpuBackendReducedIsoNotchSymbolForTesting(1));
    ASSERT_EQ(1, runState(configureState(3)));
    notch = -1;
    ASSERT_EQ(1, llrpFakeGpuBackendLastRunStateForTesting(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                                           nullptr, nullptr, nullptr, &notch));
    ASSERT_EQ(0, notch);
    llrpFakeGpuBackendReducedIsoNotchStateForTesting(&lastRunFlag, nullptr, nullptr, nullptr);
    ASSERT_EQ(lastRunFlag, notch);
}

// ---- DUALISO-LUT-STAMP-END-TO-END-TEST-1: the REAL LUT writers stamp the state ----------------------------------
// The in-place-rewrite rows above hand-stamp a fake table. This drives the real diso_prepare_gpu_recon_state on ONE
// scratch, so ensure_scratch_ev_lut, the mix-curve slot claim and build_fullres_curve_float_as_double rewrite their
// tables in place, and checks end to end that a table served under an unchanged (pointer, generation) never changed its
// contents, and that an unchanged frame state costs the backend nothing. fast_randn_init is NOT driven here: the fixture
// never calls it, so the randn05 table (hashed and compared because dither is on) never changes and its writer's stamp
// is not exercised (r2 F3, key3/fable r1). Nor does deleting any ONE writer's stamp go RED, because a black-level change
// rewrites several tables at once (disclosed; successor DUALISO-LUT-STAMP-PER-WRITER-ISOLATION-1).
#include "../../src/mlv/llrawproc/dualiso.h"
#include <QtGlobal>

namespace
{

// Copied from tests/pipeline/test_dual_iso_pipeline.cpp (ScopedDualIsoPhaseEnv, synthetic_dual_iso_phase_raw_info,
// synthetic_dual_iso_phase_frame, synthetic_dual_iso_prepare_state; :6772-6874 at 5762aa07), with the iso_pattern and
// black level made parameters.
class StampScopedDualIsoPhaseEnv
{
public:
    StampScopedDualIsoPhaseEnv()
        : hadValue_(qEnvironmentVariableIsSet("MLVAPP_DISO_PER_FRAME_PHASE")),
          oldValue_(qgetenv("MLVAPP_DISO_PER_FRAME_PHASE"))
    {
    }
    ~StampScopedDualIsoPhaseEnv()
    {
        if (hadValue_) qputenv("MLVAPP_DISO_PER_FRAME_PHASE", oldValue_);
        else qunsetenv("MLVAPP_DISO_PER_FRAME_PHASE");
        dualiso_debug_reset_phase_verify_env_cache();
    }
    void set(const QByteArray & value)
    {
        qputenv("MLVAPP_DISO_PER_FRAME_PHASE", value);
        dualiso_debug_reset_phase_verify_env_cache();
    }

private:
    bool hadValue_;
    QByteArray oldValue_;
};

struct raw_info stampRawInfo(int black)
{
    struct raw_info raw = {};
    raw.width = 128;
    raw.height = 128;
    raw.pitch = raw.width * static_cast<int>(sizeof(uint16_t));
    raw.frame_size = raw.pitch * raw.height;
    raw.bits_per_pixel = 14;
    raw.black_level = black;
    raw.white_level = 15000;
    raw.active_area.x1 = 0;
    raw.active_area.y1 = 0;
    raw.active_area.x2 = raw.width;
    raw.active_area.y2 = raw.height;
    raw.cfa_pattern = 0x02010100;
    return raw;
}

const int kStampPatterns[4][4] = { { 1, 1, 0, 0 }, { 1, 0, 0, 1 }, { 0, 0, 1, 1 }, { 0, 1, 1, 0 } };

std::vector<uint16_t> stampFrame(const struct raw_info & raw, int patternIndex)
{
    std::vector<uint16_t> frame(size_t(raw.width) * size_t(raw.height));
    for (int y = 0; y < raw.height; y++)
    {
        const int brightRow = kStampPatterns[patternIndex][y & 3];
        for (int x = 0; x < raw.width; x++)
        {
            const int texture = ((x * 3 + y * 5) & 31);
            frame[size_t(y) * size_t(raw.width) + size_t(x)] = uint16_t((brightRow ? 8192 : 2048) + texture);
        }
    }
    return frame;
}

int stampPrepare(struct raw_info raw, std::vector<uint16_t> & frame, int * isoPattern,
                 dualiso_full20bit_scratch_t * scratch, dualiso_gpu_recon_state_t * state)
{
    int autoCorrection = -1;
    double evCorrection = 1.0;
    int blackDelta = -1;
    return diso_prepare_gpu_recon_state(raw, frame.data(), 0, 100, 200, isoPattern, &autoCorrection, &evCorrection,
                                        &blackDelta, 1, 0, 1, 0, 1, 1, scratch, state);
}

uint64_t contentHash(const void * data, size_t bytes)
{
    uint64_t h = 1469598103934665603ull;
    if (!data) return 0;
    const unsigned char * p = static_cast<const unsigned char *>(data);
    for (size_t i = 0; i < bytes; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// What one prepare produced, recorded at once (the writers rewrite these tables in place on a later prepare).
struct StampSnap
{
    const void * ptr[5];
    uint64_t hash[5];
    uint64_t generation;
    int isBright[4];
    int black;
    int white;
    int whiteDarkened;
    int blackDelta;
    double evCorrection;
    double darkNoise;
};

// The counts RenderFrameThread.cpp:905-921 copies (randn05 only when apply_dither).
StampSnap snapOf(const dualiso_gpu_recon_state_t & s)
{
    StampSnap n = {};
    n.ptr[0] = s.raw2ev;
    n.ptr[1] = s.ev2raw;
    n.ptr[2] = s.mix_curve;
    n.ptr[3] = s.fullres_curve;
    n.ptr[4] = s.apply_dither ? s.randn05 : nullptr;
    n.hash[0] = contentHash(s.raw2ev, LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT * sizeof(int));
    n.hash[1] = contentHash(s.ev2raw, LLRP_GPU_PLAYBACK_RECON_EV2RAW_COUNT * sizeof(int));
    n.hash[2] = contentHash(s.mix_curve, LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT * sizeof(double));
    n.hash[3] = contentHash(s.fullres_curve, LLRP_GPU_PLAYBACK_RECON_RAW2EV_COUNT * sizeof(double));
    n.hash[4] = s.apply_dither ? contentHash(s.randn05, LLRP_GPU_PLAYBACK_RECON_RANDN05_COUNT * sizeof(float)) : 0;
    n.generation = s.lut_generation;
    for (int k = 0; k < 4; ++k) n.isBright[k] = s.is_bright[k];
    n.black = s.black_level;
    n.white = s.white_level;
    n.whiteDarkened = s.white_darkened;
    n.blackDelta = s.black_delta;
    n.evCorrection = s.ev_correction;
    n.darkNoise = s.dark_noise;
    return n;
}

// Field by field, as llrawproc_gpu_playback_public_state_from_dualiso (llrawproc.c:638-668) converts it.
llrpGpuPlaybackReconState_t publicStateOf(const dualiso_gpu_recon_state_t & state, uint64_t frameId)
{
    llrpGpuPlaybackReconState_t out = {};
    out.valid = state.valid;
    out.width = state.width;
    out.height = state.height;
    out.black_level = state.black_level;
    out.white_level = state.white_level;
    out.white_darkened = state.white_darkened;
    out.black_delta = state.black_delta;
    out.ev_correction = state.ev_correction;
    out.dark_noise = state.dark_noise;
    out.interp_method = state.interp_method;
    out.use_alias_map = state.use_alias_map;
    out.use_fullres = state.use_fullres;
    out.chroma_smooth_method = state.chroma_smooth_method;
    out.playback_preview_scale_factor = state.playback_preview_scale_factor;
    std::memcpy(out.is_bright, state.is_bright, sizeof(out.is_bright));
    out.raw2ev = state.raw2ev;
    out.ev2raw = state.ev2raw;
    out.mix_curve = state.mix_curve;
    out.fullres_curve = state.fullres_curve;
    out.randn05 = state.randn05;
    out.apply_dither = state.apply_dither;
    out.lut_generation = state.lut_generation;
    out.frame_id = frameId;
    return out;
}

bool sameTables(const StampSnap & a, const StampSnap & b)
{
    for (int t = 0; t < 5; ++t)
    {
        if (a.ptr[t] != b.ptr[t] || a.hash[t] != b.hash[t]) return false;
    }
    return a.generation == b.generation;
}

bool sameLevels(const StampSnap & a, const StampSnap & b)
{
    return a.black == b.black && a.white == b.white && a.whiteDarkened == b.whiteDarkened
        && a.blackDelta == b.blackDelta && a.evCorrection == b.evCorrection && a.darkNoise == b.darkNoise;
}

} // namespace

TEST(DualIsoGpuConfigureCache, TheRealLutWritersStampTheStateSoNoTableIsServedStale)
{
    StampScopedDualIsoPhaseEnv phaseEnv;
    phaseEnv.set(QByteArrayLiteral("0"));   // the explicit iso_pattern is used as given (no per-frame re-detection)
    FakeBackendScope scope;
    dualiso_full20bit_scratch_t scratch = {};
    struct Step
    {
        const char * name;
        int black;
        int patternIndex;   // into kStampPatterns; the explicit iso_pattern is patternIndex + 1
    };
    const Step steps[] = {
        { "S1 1100 black 1024", 1024, 0 },
        { "S2 1001 black 1024", 1024, 1 },
        { "S3 1100 black 1024", 1024, 0 },
        { "S4 1100 black 1100", 1100, 0 },
        { "S5 1001 black 1100", 1100, 1 },
        { "S6 1100 black 1024", 1024, 0 },
    };
    const size_t n = sizeof(steps) / sizeof(steps[0]);
    std::vector<StampSnap> snaps;
    std::vector<Counts> work;
    std::vector<uint64_t> patternSends;
    int badPrepares = 0;
    int badRuns = 0;
    for (size_t i = 0; i < n; ++i)
    {
        const struct raw_info raw = stampRawInfo(steps[i].black);
        std::vector<uint16_t> frame = stampFrame(raw, steps[i].patternIndex);
        int isoPattern = steps[i].patternIndex + 1;
        dualiso_gpu_recon_state_t state = {};
        if (stampPrepare(raw, frame, &isoPattern, &scratch, &state) == 0 || state.valid != 1) ++badPrepares;
        const StampSnap snap = snapOf(state);   // at once: a later prepare rewrites these tables in place
        snaps.push_back(snap);
        const llrpGpuPlaybackReconState_t pub = publicStateOf(state, uint64_t(i + 1));
        const uint64_t patternBefore = llrpGpuPlaybackReconSetIsoPatternCount();
        int ok = 0;
        work.push_back(configureWorkOf(pub, &ok));
        if (ok != 1) ++badRuns;
        patternSends.push_back(llrpGpuPlaybackReconSetIsoPatternCount() - patternBefore);
        std::printf("[dualiso-lut-stamp] %s: is_bright=%d%d%d%d black=%d gen=%llu raw2ev=%p hash=%016llx "
                    "set_clip=%llu set_luts=%llu pattern_sends=%llu dither=%d\n",
                    steps[i].name, snap.isBright[0], snap.isBright[1], snap.isBright[2], snap.isBright[3], snap.black,
                    (unsigned long long)snap.generation, snap.ptr[0], (unsigned long long)snap.hash[0],
                    (unsigned long long)work.back().setClip, (unsigned long long)work.back().setLuts,
                    (unsigned long long)patternSends.back(), state.apply_dither);
    }
    free_dualiso_full20bit_scratch(&scratch);
    ASSERT_EQ(0, badPrepares);
    ASSERT_EQ(0, badRuns);
    for (size_t i = 0; i < n; ++i)
    {
        for (int k = 0; k < 4; ++k) ASSERT_EQ(kStampPatterns[steps[i].patternIndex][k], snaps[i].isBright[k]);
        ASSERT_TRUE(snaps[i].generation != 0u);
    }

    // S1: the first run configures in full
    ASSERT_EQ(1u, work[0].setClip);
    ASSERT_EQ(1u, work[0].setLuts);

    // S2: fixture precondition: the pattern differs and every level the LUT key reads is equal, else the step proves nothing
    ASSERT_TRUE(std::memcmp(snaps[0].isBright, snaps[1].isBright, sizeof(snaps[0].isBright)) != 0);
    ASSERT_TRUE(sameLevels(snaps[0], snaps[1]));
    // a pattern-only change rewrites no table and takes no stamp: one pattern send, no set_clip, no set_luts
    ASSERT_TRUE(sameTables(snaps[0], snaps[1]));
    ASSERT_EQ(1u, patternSends[1]);
    ASSERT_EQ(0u, work[1].setClip);
    ASSERT_EQ(0u, work[1].setLuts);

    // S3: back to 1100, the same
    ASSERT_TRUE(sameLevels(snaps[0], snaps[2]));
    ASSERT_TRUE(sameTables(snaps[0], snaps[2]));
    ASSERT_EQ(1u, patternSends[2]);
    ASSERT_EQ(0u, work[2].setClip);
    ASSERT_EQ(0u, work[2].setLuts);

    // S4: a black-level change. Precondition: raw2ev is rewritten IN PLACE (same address, new contents), the case a
    // pointer-keyed cache cannot see; the stamp must move and the backend must upload.
    ASSERT_TRUE(snaps[3].ptr[0] == snaps[0].ptr[0]);
    ASSERT_TRUE(snaps[3].hash[0] != snaps[0].hash[0]);
    ASSERT_TRUE(snaps[3].generation != snaps[0].generation);
    ASSERT_EQ(1u, work[3].setLuts);

    // S5: a pattern-only change at black 1100: identical tables, an unchanged generation, no upload
    ASSERT_TRUE(sameLevels(snaps[3], snaps[4]));
    ASSERT_TRUE(sameTables(snaps[3], snaps[4]));
    ASSERT_EQ(1u, patternSends[4]);
    ASSERT_EQ(0u, work[4].setClip);
    ASSERT_EQ(0u, work[4].setLuts);

    // S6: back to black 1024: raw2ev is rewritten in place again, so it uploads again
    ASSERT_TRUE(snaps[5].ptr[0] == snaps[0].ptr[0]);
    ASSERT_TRUE(snaps[5].hash[0] == snaps[0].hash[0]);
    ASSERT_TRUE(snaps[5].generation != snaps[4].generation);
    ASSERT_EQ(1u, work[5].setLuts);

    // the pairwise invariant over every pair and table: the same (pointer, generation) is the same contents
    int staleServes = 0;
    for (size_t i = 0; i < n; ++i)
    {
        for (size_t j = i + 1; j < n; ++j)
        {
            for (int t = 0; t < 5; ++t)
            {
                if (snaps[i].ptr[t] == snaps[j].ptr[t] && snaps[i].generation == snaps[j].generation
                    && snaps[i].hash[t] != snaps[j].hash[t])
                {
                    std::printf("[dualiso-lut-stamp] STALE %s vs %s table %s\n", steps[i].name, steps[j].name,
                                kLutNames[t]);
                    ++staleServes;
                }
            }
        }
    }
    ASSERT_EQ(0, staleServes);
}
