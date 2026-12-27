// No project builds this file: its cases run in tests/console/test_look_assist_neutral_surface_wb.cpp (console_tests).
#include "../src/processing/LookAssistNeutralSurfaceWb.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

using namespace mlvapp::lookassist;

static std::vector<float> makeFrame(int w, int h, float r, float g, float b) {
    std::vector<float> buf(static_cast<size_t>(w) * h * 3u);
    for (int i = 0; i < w * h; ++i) {
        buf[i * 3 + 0] = r;
        buf[i * 3 + 1] = g;
        buf[i * 3 + 2] = b;
    }
    return buf;
}

static void fillRect(std::vector<float>& buf, int w, int x0, int y0, int x1, int y1, float r, float g, float b) {
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            const int idx = (y * w + x) * 3;
            buf[idx + 0] = r;
            buf[idx + 1] = g;
            buf[idx + 2] = b;
        }
    }
}

static void testGymConcreteWithOrangeCourt() {
    const int w = 120, h = 80;
    // Upper half: slightly warm concrete wall (like Australia Dec 2026 shoot)
    auto buf = makeFrame(w, h, 0.56f, 0.50f, 0.43f);
    // Bottom 45%: saturated orange basketball court
    fillRect(buf, w, 0, 44, w, h, 0.85f, 0.32f, 0.14f);

    const auto res = solveNeutralSurfaceWbFloat(buf.data(), w, h);
    assert(res.applied);
    assert(res.decision == NeutralWbDecision::AppliedNeutralSurfaceLock);
    assert(res.gainR < 1.0f);  // cools red down
    assert(res.gainB > 1.0f);  // lifts blue up
    const float postR = 0.56f * res.gainR;
    const float postB = 0.43f * res.gainB;
    assert(std::fabs(postR - postB) < 0.04f); // near-neutral wall after damped gain
    std::printf("[PASS] testGymConcreteWithOrangeCourt gain=(%.3f,%.3f,%.3f) cov=%.2f K=%.0f\n",
                res.gainR, res.gainG, res.gainB, res.coverage, res.estimatedKelvin);
}

static void testCandlelightPreserved() {
    const int w = 120, h = 80;
    // Deep candlelight / sunset (< 2400K)
    auto buf = makeFrame(w, h, 0.65f, 0.42f, 0.22f);
    const auto res = solveNeutralSurfaceWbFloat(buf.data(), w, h);
    // Either rejected as saturated or creative illuminant — never neutralized!
    assert(!res.applied);
    std::printf("[PASS] testCandlelightPreserved reason=%s\n", res.reason());
}

static void testMixedLightingPreserved() {
    const int w = 120, h = 80;
    // Left half warm tungsten indoor wall, right half cool blue window light
    auto buf = makeFrame(w, h, 0.58f, 0.50f, 0.43f);
    fillRect(buf, w, w / 2, 0, w, h, 0.43f, 0.50f, 0.58f);
    const auto res = solveNeutralSurfaceWbFloat(buf.data(), w, h);
    assert(!res.applied);
    assert(res.decision == NeutralWbDecision::PreservedMixedLighting);
    std::printf("[PASS] testMixedLightingPreserved spread=%.4f reason=%s\n", res.illuminantSpread, res.reason());
}

static void testSkinCloseUpPreserved() {
    const int w = 120, h = 80;
    // Tight portrait filled with skin-like tone
    auto buf = makeFrame(w, h, 0.72f, 0.54f, 0.43f);
    const auto res = solveNeutralSurfaceWbFloat(buf.data(), w, h);
    assert(!res.applied);
    assert(res.decision == NeutralWbDecision::PreservedLowNeutralCoverage);
    std::printf("[PASS] testSkinCloseUpPreserved cov=%.2f reason=%s\n", res.coverage, res.reason());
}

static void testManualOverridePreserved() {
    const int w = 120, h = 80;
    auto buf = makeFrame(w, h, 0.56f, 0.50f, 0.43f);
    NeutralWbConfig cfg;
    cfg.manualOverride = true;
    const auto res = solveNeutralSurfaceWbFloat(buf.data(), w, h, cfg);
    assert(!res.applied);
    assert(res.decision == NeutralWbDecision::PreservedManualOverride);
    std::printf("[PASS] testManualOverridePreserved reason=%s\n", res.reason());
}

static void testSessionAnchorRescuesCourtHeavyClip() {
    const int w = 120, h = 80;
    // Clip 1: clean gym wall + court
    auto clip1 = makeFrame(w, h, 0.56f, 0.50f, 0.43f);
    fillRect(clip1, w, 0, 44, w, h, 0.85f, 0.32f, 0.14f);
    const auto r1 = solveNeutralSurfaceWbFloat(clip1.data(), w, h);
    assert(r1.applied);

    // Clip 2: orange court fills 95% of frame (no neutral wall coverage!)
    auto clip2 = makeFrame(w, h, 0.85f, 0.32f, 0.14f);
    const auto r2raw = solveNeutralSurfaceWbFloat(clip2.data(), w, h);
    assert(!r2raw.applied);
    assert(r2raw.decision == NeutralWbDecision::PreservedLowNeutralCoverage);

    // Pool session anchor from clip 1 and apply to clip 2!
    const auto anchor = solveSessionNeutralAnchor({r1, r2raw});
    assert(anchor.valid);
    assert(anchor.contributingClips == 1);

    const auto r2anchored = applySessionAnchorFallback(r2raw, anchor);
    assert(r2anchored.applied);
    assert(r2anchored.decision == NeutralWbDecision::AppliedSessionAnchor);
    assert(std::fabs(r2anchored.gainR - r1.gainR) < 1e-4f);
    assert(std::fabs(r2anchored.gainB - r1.gainB) < 1e-4f);
    std::printf("[PASS] testSessionAnchorRescuesCourtHeavyClip gain=(%.3f,%.3f,%.3f) reason=%s\n",
                r2anchored.gainR, r2anchored.gainG, r2anchored.gainB, r2anchored.reason());
}

int main() {
    testGymConcreteWithOrangeCourt();
    testCandlelightPreserved();
    testMixedLightingPreserved();
    testSkinCloseUpPreserved();
    testManualOverridePreserved();
    testSessionAnchorRescuesCourtHeavyClip();
    std::printf("ALL 6 NEUTRAL-SURFACE WB TESTS PASSED!\n");
    return 0;
}
