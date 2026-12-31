// BATCH-SCALE-POOL-HOIST-1: the rendered batch export scales every frame of a clip through ONE avir worker pool, ONE
// CImageResizerVars and ONE CImageResizer (src/batch/BatchRunner.cpp). Before, it made all three per frame. These tests
// compare all bytes of frames scaled both ways.
//
// What lives longer than one resizeImage call now, and why it cannot change a picture (platform/qt/avir/avir.h):
//  - CImageResizer: Params, SrcBitDepth, ResBitDepth and FixedFilterBank. The constructor fills the whole bank
//    (createAllFilters) and resizeImage is const. Every other filter bank, filter step, position buffer and scanline buffer
//    is a local of the call.
//  - CImageResizerVars: resizeImage does NOT copy the caller's object, it writes k, o, ResizeStep, IsResize2, BufLen, BufOffs,
//    ElCount, ElCountIO, fppack, fpalign, elalign and packmode into it (InGammaMult and OutGammaMult only with UseSRGBGamma,
//    which the export leaves off). Each is written again before it is read in the next call;
//    LeftoverVarsFieldsAreNeverRead fills them with garbage between frames. The input fields (ox, oy, ThreadPool,
//    UseSRGBGamma, AlphaIndex, BuildMode, RndSeed) are never written.
//  - avir_scale_thread_pool: its task and workload lists, emptied by removeAllWorkloads on every path that adds to them.
#include "../common/minitest.h"
#include "../../platform/qt/avir/avir.h"
#include "../../platform/qt/avir/avirthreadpool.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace
{

typedef std::vector<uint16_t> Picture;

struct Geometry { int srcW, srcH, outW, outH; };

// down, down by more than 2 (another filter path), up, equal width, equal height, odd sizes down and up
const Geometry kGeometries[] = {
    { 320, 180, 200, 112 },
    { 400, 224, 100, 56 },
    { 160, 90, 352, 198 },
    { 240, 160, 240, 100 },
    { 240, 160, 150, 160 },
    { 321, 181, 199, 113 },
    { 97, 61, 211, 133 },
};

// The export's objects, declared in the runner's order.
struct ClipScaler
{
    std::unique_ptr<avir_scale_thread_pool> pool;
    avir::CImageResizerVars vars;
    std::unique_ptr<avir::CImageResizer<>> resizer;

    ClipScaler()
    {
        pool = std::make_unique<avir_scale_thread_pool>();
        vars.ThreadPool = pool.get();
        avir::CImageResizerParamsUltra options;
        resizer = std::make_unique<avir::CImageResizer<>>( 16, 0, options );
    }

    void scale(const Picture & in, const Geometry & g, Picture & out)
    {
        resizer->resizeImage( in.data(), g.srcW, g.srcH, 0, out.data(), g.outW, g.outH, 3, 0, &vars );
    }
};

// What the export did on every frame before the hoist.
void scaleFresh(const Picture & in, const Geometry & g, Picture & out)
{
    avir_scale_thread_pool pool;
    avir::CImageResizerVars vars; vars.ThreadPool = &pool;
    avir::CImageResizerParamsUltra options;
    avir::CImageResizer<> resizer( 16, 0, options );
    resizer.resizeImage( in.data(), g.srcW, g.srcH, 0, out.data(), g.outW, g.outH, 3, 0, &vars );
}

// Five different pictures by kind: noise, a diagonal ramp, hard full-range edges, near black, clipped white with a black grid.
Picture syntheticFrame(const Geometry & g, int kind)
{
    Picture frame(static_cast<size_t>(g.srcW) * g.srcH * 3);
    uint32_t state = 0x9E3779B9u * static_cast<uint32_t>(kind + 1);
    size_t at = 0;
    for (int y = 0; y < g.srcH; ++y) {
        for (int x = 0; x < g.srcW; ++x) {
            for (int c = 0; c < 3; ++c) {
                state ^= state << 13; state ^= state >> 17; state ^= state << 5;
                uint32_t v = 0;
                switch (kind % 5) {
                    case 0: v = state & 0xFFFFu; break;
                    case 1: v = static_cast<uint32_t>((x * 131 + y * 257 + c * 4099) & 0xFFFF); break;
                    case 2: v = ((x / 5 + y / 7 + c) & 1) ? 65535u : 0u; break;
                    case 3: v = state % 40u; break;
                    default: v = (x % 11 == 0 || y % 13 == 0) ? 0u : 65535u; break;
                }
                frame[at++] = static_cast<uint16_t>(v);
            }
        }
    }
    return frame;
}

// frame order of one export: five different pictures, then the first one again
const int kClip[] = { 0, 1, 2, 3, 4, 0 };

Picture outputBuffer(const Geometry & g, uint16_t fill)
{
    return Picture(static_cast<size_t>(g.outW) * g.outH * 3, fill);
}

bool sameBytes(const Picture & a, const Picture & b)
{
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(uint16_t)) == 0;
}

void expectEqualToFresh(ClipScaler & scaler, const Geometry & g, int kind, Picture * kept = nullptr)
{
    const Picture in = syntheticFrame(g, kind);
    Picture reused = outputBuffer(g, 0xA5A5);   // different fills, so a pixel that is not written differs
    Picture fresh = outputBuffer(g, 0x5A5A);
    scaler.scale(in, g, reused);
    scaleFresh(in, g, fresh);
    if (!sameBytes(reused, fresh)) {
        std::cerr << "frame kind " << kind << " differs at " << g.srcW << "x" << g.srcH << " to " << g.outW << "x" << g.outH << "\n";
    }
    ASSERT_TRUE(sameBytes(reused, fresh));
    if (kept) *kept = reused;
}

void runClip(const Geometry & g)
{
    ClipScaler scaler;
    std::vector<Picture> outputs;
    for (const int kind : kClip) {
        Picture out;
        expectEqualToFresh(scaler, g, kind, &out);
        outputs.push_back(out);
    }
    ASSERT_TRUE(sameBytes(outputs.front(), outputs.back()));        // the last frame is the first one again
    for (size_t i = 1; i + 1 < outputs.size(); ++i) {
        ASSERT_FALSE(sameBytes(outputs[i - 1], outputs[i]));        // and the frames between really differ
    }
}

double nowMs()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Busy share of the whole host between two reads, in percent; negative where it is not measured.
struct HostLoad
{
    unsigned long long idle = 0, total = 0;

    static HostLoad read()
    {
        HostLoad r;
#ifdef _WIN32
        FILETIME i, k, u;
        if (GetSystemTimes(&i, &k, &u)) {
            const auto value = [](const FILETIME & f) { return (static_cast<unsigned long long>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
            r.idle = value(i);
            r.total = value(k) + value(u);   // kernel time includes idle time
        }
#endif
        return r;
    }

    double busyPercentSince(const HostLoad & before) const
    {
        if (total <= before.total) return -1.0;
        return 100.0 * (1.0 - static_cast<double>(idle - before.idle) / static_cast<double>(total - before.total));
    }
};

} // namespace

TEST(AvirScalePoolReuse, EveryFrameOfAClipIsByteEqualToAFreshPoolAndResizer)
{
    for (const Geometry & g : kGeometries) runClip(g);
}

TEST(AvirScalePoolReuse, ASecondExportInOneProcessIsByteEqualToo)
{
    // an export, then another one of another size, then the first again: each has its own objects, as each call of the runner has
    runClip(kGeometries[0]);
    runClip(kGeometries[2]);
    runClip(kGeometries[0]);
}

TEST(AvirScalePoolReuse, StateLeftByAnotherGeometryChangesNothing)
{
    // stronger than the export, which keeps one geometry per clip: one scaler goes through all of them, twice
    ClipScaler scaler;
    int kind = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (const Geometry & g : kGeometries) expectEqualToFresh(scaler, g, kind++ % 5);
    }
}

TEST(AvirScalePoolReuse, LeftoverVarsFieldsAreNeverRead)
{
    for (const Geometry & g : kGeometries) {
        ClipScaler scaler;
        for (const int kind : { 0, 2, 1 }) {
            avir::CImageResizerVars & v = scaler.vars;
            v.ElCount = v.ElCountIO = v.fppack = v.fpalign = v.elalign = v.packmode = -77;
            v.BufLen[0] = v.BufLen[1] = v.BufOffs[0] = v.BufOffs[1] = -12345;
            v.ResizeStep = 1 << 20;
            v.IsResize2 = kind != 0;
            v.k = v.o = v.InGammaMult = v.OutGammaMult = -1.0e30;
            expectEqualToFresh(scaler, g, kind);
            // and the input fields come back as the constructor set them
            ASSERT_TRUE(v.ox == 0.0 && v.oy == 0.0 && v.ThreadPool == scaler.pool.get());
            ASSERT_TRUE(!v.UseSRGBGamma && v.AlphaIndex == -1 && v.BuildMode == -1 && v.RndSeed == 0);
        }
    }
}

TEST(AvirScalePoolReuse, TheComparisonSeesStateThatIsCarriedOver)
{
    // control: a field that did carry over from frame to frame (here an offset that grows) is seen on the second frame
    const Geometry g = kGeometries[0];
    const Picture in = syntheticFrame(g, 0);
    Picture fresh = outputBuffer(g, 0);
    scaleFresh(in, g, fresh);
    ClipScaler scaler;
    Picture out = outputBuffer(g, 0);
    scaler.scale(in, g, out);
    ASSERT_TRUE(sameBytes(out, fresh));
    scaler.vars.ox += 0.01;
    scaler.scale(in, g, out);
    ASSERT_FALSE(sameBytes(out, fresh));
}

// Not a check: prints the time of the scale step per frame, before and after the hoist, in turn. Run by hand with
// MLVAPP_AVIR_POOL_TIMING=1. `scale` is what export_scale holds in each build (before: with the pool's start and join).
TEST(AvirScalePoolReuse, TimingOfTheScaleStep)
{
    if (!std::getenv("MLVAPP_AVIR_POOL_TIMING")) SKIP_TEST("set MLVAPP_AVIR_POOL_TIMING=1 to print the scale step's time");
    const Geometry g = { 1920, 1080, 1280, 720 };
    const int frames = 50;
    std::vector<Picture> inputs;
    for (int kind = 0; kind < 5; ++kind) inputs.push_back(syntheticFrame(g, kind));
    Picture out = outputBuffer(g, 0);
    scaleFresh(inputs[0], g, out);   // warm-up, not counted
    for (int round = 1; round <= 3; ++round) {
        for (const bool hoisted : { false, true }) {
            const HostLoad loadBefore = HostLoad::read();
            const double clipStart = nowMs();
            double scaleMs = 0.0;
            {
                std::unique_ptr<ClipScaler> scaler;
                if (hoisted) scaler = std::make_unique<ClipScaler>();
                for (int i = 0; i < frames; ++i) {
                    const double start = nowMs();
                    if (hoisted) scaler->scale(inputs[i % 5], g, out);
                    else scaleFresh(inputs[i % 5], g, out);
                    scaleMs += nowMs() - start;
                }
            }
            const double clipMs = nowMs() - clipStart;   // with the hoisted pool's one start and join
            std::printf("[SCALE_TIMING] round=%d route=%s frames=%d %dx%d-%dx%d scale_ms_per_frame=%.3f clip_ms_per_frame=%.3f host_busy_pct=%.1f\n",
                        round, hoisted ? "after" : "before", frames, g.srcW, g.srcH, g.outW, g.outH,
                        scaleMs / frames, clipMs / frames, HostLoad::read().busyPercentSince(loadBefore));
        }
    }
    std::fflush(stdout);
}
