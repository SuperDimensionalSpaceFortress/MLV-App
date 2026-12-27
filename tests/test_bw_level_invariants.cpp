// No project builds this file: it checks its own copy of the formula. The product is tested in tests/pipeline/test_bw_level_invariants_rows.cpp.
#include <cassert>
#include <cstdint>
#include <cstdio>

namespace {

struct ExpectedLevels {
    int black;
    int white;
};

// Mirror of the clamped 16-bit scaling contract shared by
// mlv_compute_desired_processing_bw_levels (src/mlv/video_mlv.c) and
// processingSetBlackAndWhiteLevel (src/processing/raw_processing.c).
ExpectedLevels computeScaledLevels(float mlvBlackLevel, int mlvWhiteLevel, int mlvBitDepth)
{
    int bitsShift = 16 - mlvBitDepth;
    if (bitsShift < 0) bitsShift = 0;
    if (bitsShift > 16) bitsShift = 16;
    const double scale = static_cast<double>(1u << static_cast<unsigned>(bitsShift));

    const int black = (mlvBlackLevel > 0.0f)
        ? static_cast<int>(static_cast<double>(mlvBlackLevel) * scale)
        : 0;
    const double rawWhiteScaled = static_cast<double>(static_cast<int64_t>(mlvWhiteLevel) << bitsShift);
    const int white = (mlvWhiteLevel > 0)
        ? static_cast<int>(rawWhiteScaled * 0.993)
        : 0;
    return {black, white};
}

} // namespace

int main()
{
    // 1. Standard 14-bit clip (e.g. M24-1935: 2047 / 16200)
    {
        const auto got = computeScaledLevels(2047.0f, 16200, 14);
        assert(got.black == 8188);
        assert(got.white == 64346);
    }

    // 2. Restricted-range 14-bit clip (e.g. M24-2101: 2047 / 6000)
    {
        const auto got = computeScaledLevels(2047.0f, 6000, 14);
        assert(got.black == 8188);
        assert(got.white == 23832);
    }

    // 3. Restricted-range 14-bit Dual-ISO post-scale (e.g. M22-2251: 2047 / 13896)
    {
        const auto got = computeScaledLevels(2047.0f, 13896, 14);
        assert(got.black == 8188);
        assert(got.white == 55194);
    }

    // 4. Standard 12-bit clip (e.g. 512 / 4095)
    {
        const auto got = computeScaledLevels(512.0f, 4095, 12);
        assert(got.black == 8192);
        assert(got.white == 65061);
    }

    // 5. Out-of-range bit depth (0, 17, -1) never invokes UB or negative shift
    {
        const auto zeroBd = computeScaledLevels(2047.0f, 16200, 0);
        assert(zeroBd.black >= 0);
        assert(zeroBd.white >= 0);

        const auto highBd = computeScaledLevels(2047.0f, 16200, 17);
        assert(highBd.black == 2047);
        assert(highBd.white == static_cast<int>(16200.0 * 0.993));

        const auto negWhite = computeScaledLevels(2047.0f, -1, 14);
        assert(negWhite.black == 8188);
        assert(negWhite.white == 0);
    }

    std::puts("OK: all 5 black/white level scaling invariant tests passed");
    return 0;
}
