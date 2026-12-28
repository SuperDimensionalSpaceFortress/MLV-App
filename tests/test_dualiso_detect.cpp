#include <cassert>
#include <cstdio>
#include <vector>
#include "../src/mlv/llrawproc/dualiso_detect.h"

static std::vector<uint16_t> makeFrame(int w, int h, int r0, int r1, int r2, int r3)
{
    std::vector<uint16_t> buf((size_t)w * (size_t)h);
    int vals[4] = { r0, r1, r2, r3 };
    for (int y = 0; y < h; ++y)
    {
        uint16_t v = (uint16_t)vals[y % 4];
        for (int x = 0; x < w; ++x)
            buf[(size_t)y * (size_t)w + (size_t)x] = v;
    }
    return buf;
}

int main()
{
    const int W = 256, H = 256;
    const int BLK = 2047, WHT = 16200;
    double ratio = 0.0, cons = 0.0;

    // 1. Exact M24-2101 [DARK, BRIGHT, BRIGHT, DARK] Dual-ISO pattern (~2.86x swing).
    auto m24 = makeFrame(W, H, BLK + 400, BLK + 1600, BLK + 1650, BLK + 420);
    assert(llrpDetectPeriod4DualIsoInterlacing(m24.data(), W, H, BLK, WHT, &ratio, &cons) == 1);
    assert(ratio >= 3.0 && cons >= 0.99);

    // 2. Alternate [BRIGHT, BRIGHT, DARK, DARK] Dual-ISO pattern.
    auto alt = makeFrame(W, H, BLK + 1800, BLK + 1750, BLK + 450, BLK + 460);
    assert(llrpDetectPeriod4DualIsoInterlacing(alt.data(), W, H, BLK, WHT, &ratio, &cons) == 1);
    assert(ratio >= 3.0 && cons >= 0.99);

    // 3. Normal smooth gradient -> MUST reject.
    std::vector<uint16_t> grad((size_t)W * (size_t)H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            grad[(size_t)y * (size_t)W + (size_t)x] = (uint16_t)(BLK + 500 + y * 10);
    assert(llrpDetectPeriod4DualIsoInterlacing(grad.data(), W, H, BLK, WHT, &ratio, &cons) == 0);

    // 4. Dark lens-cap noise near raw_black -> MUST reject.
    auto dark = makeFrame(W, H, BLK + 2, BLK + 8, BLK + 8, BLK + 2);
    assert(llrpDetectPeriod4DualIsoInterlacing(dark.data(), W, H, BLK, WHT, &ratio, &cons) == 0);

    // 5. Scene with horizontal stripes that flip polarity halfway -> MUST reject.
    std::vector<uint16_t> flip = makeFrame(W, H, BLK + 400, BLK + 1600, BLK + 1600, BLK + 400);
    for (int y = H / 2; y < H; ++y)
    {
        int vals[4] = { BLK + 1600, BLK + 400, BLK + 400, BLK + 1600 };
        for (int x = 0; x < W; ++x)
            flip[(size_t)y * (size_t)W + (size_t)x] = (uint16_t)vals[y % 4];
    }
    assert(llrpDetectPeriod4DualIsoInterlacing(flip.data(), W, H, BLK, WHT, &ratio, &cons) == 0);

    // 6. NULL / tiny buffers -> safe 0.
    assert(llrpDetectPeriod4DualIsoInterlacing(nullptr, W, H, BLK, WHT, &ratio, &cons) == 0);
    assert(llrpDetectPeriod4DualIsoInterlacing(m24.data(), 16, 16, BLK, WHT, &ratio, &cons) == 0);

    std::printf("dualiso_detect: 6/6 PASSED\n");
    return 0;
}
