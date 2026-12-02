// DUALISO-EV2RAW-LUT-STALE-WHITE-1: the process-wide raw2ev/ev2raw tables of the CPU AMaZE edge pass and of the Mean23
// fallback are kept across calls. build_ev2raw_lut reads black AND white (ev2raw[i] = MAX(ev2raw[i], white) for
// i >= raw2ev[white]), so a cache keyed on black alone serves a table built for the previous clip's white to the next clip
// with the same black. In one process (in-app batch export, or the GUI after opening another clip) that makes a clip's
// output depend on the clip processed before it.
//
// Each case primes a site's cache for (B, W1), asks it for (B, W2), and requires the served pair to equal a fresh
// build_ev2raw_lut(B, W2). It first proves the case discriminates: the fresh (B, W1) and (B, W2) tables differ.
#include "../common/minitest.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

extern "C" int dualisoDebugStaticEvLutForTesting(int site, int black, int white, int * raw2ev_out, int * ev2raw_0_out);
extern "C" int dualisoDebugBuildEvLutForTesting(int black, int white, int * raw2ev_out, int * ev2raw_0_out);

namespace
{

constexpr std::size_t kRaw2EvCount = std::size_t(1) << 20;   // DUALISO_RAW2EV_LUT_COUNT
constexpr std::size_t kEv2RawCount = std::size_t(24) * 65536; // DUALISO_EV2RAW_LUT_COUNT
constexpr int kSiteAmaze = 0;
constexpr int kSiteMean23 = 1;

struct EvLut
{
    std::vector<int> raw2ev = std::vector<int>(kRaw2EvCount, 0);
    std::vector<int> ev2raw0 = std::vector<int>(kEv2RawCount, 0);
};

EvLut freshLut(int black, int white)
{
    EvLut lut;
    ASSERT_EQ(1, dualisoDebugBuildEvLutForTesting(black, white, lut.raw2ev.data(), lut.ev2raw0.data()));
    return lut;
}

EvLut servedLut(int site, int black, int white)
{
    EvLut lut;
    ASSERT_EQ(1, dualisoDebugStaticEvLutForTesting(site, black, white, lut.raw2ev.data(), lut.ev2raw0.data()));
    return lut;
}

// "" when equal, else the first differing index of each table (ev2raw as the signed EV index).
std::string firstDifference(const EvLut & expected, const EvLut & actual)
{
    for (std::size_t i = 0; i < kRaw2EvCount; ++i)
    {
        if (expected.raw2ev[i] != actual.raw2ev[i])
        {
            return "raw2ev[" + std::to_string(i) + "] expected=" + std::to_string(expected.raw2ev[i])
                 + " actual=" + std::to_string(actual.raw2ev[i]);
        }
    }
    for (std::size_t i = 0; i < kEv2RawCount; ++i)
    {
        if (expected.ev2raw0[i] != actual.ev2raw0[i])
        {
            return "ev2raw[" + std::to_string(static_cast<long long>(i) - 10 * 65536) + "] expected="
                 + std::to_string(expected.ev2raw0[i]) + " actual=" + std::to_string(actual.ev2raw0[i]);
        }
    }
    return std::string();
}

// 20-bit levels (14-bit level * 64), as diso_get_full20bit passes them.
struct LevelCase
{
    int black;
    int whiteFirst;
    int whiteSecond;
};

const LevelCase kCases[] = {
    { 2048 * 64, 16383 * 64, 15000 * 64 }, // the next clip clips lower
    { 2048 * 64, 15000 * 64, 16383 * 64 }, // the next clip clips higher
    { 2047 * 64, 16200 * 64, 16383 * 64 },
};

void requireServedTableFollowsWhite(int site)
{
    for (const LevelCase & c : kCases)
    {
        const EvLut expectedFirst = freshLut(c.black, c.whiteFirst);
        const EvLut expectedSecond = freshLut(c.black, c.whiteSecond);
        // The case discriminates: the two whites give different tables at this black.
        ASSERT_FALSE(firstDifference(expectedFirst, expectedSecond).empty());

        const EvLut first = servedLut(site, c.black, c.whiteFirst);
        ASSERT_EQ(std::string(), firstDifference(expectedFirst, first));

        const EvLut second = servedLut(site, c.black, c.whiteSecond);
        ASSERT_EQ(std::string(), firstDifference(expectedSecond, second));
    }
}

} // namespace

TEST(DualIsoStaticEvLut, AmazeTableIsRebuiltWhenOnlyTheWhiteLevelChanges)
{
    requireServedTableFollowsWhite(kSiteAmaze);
}

TEST(DualIsoStaticEvLut, Mean23FallbackTableIsRebuiltWhenOnlyTheWhiteLevelChanges)
{
    requireServedTableFollowsWhite(kSiteMean23);
}

TEST(DualIsoStaticEvLut, ABlackChangeStillRebuildsAndAnUnchangedPairIsServedAsBuilt)
{
    for (const int site : { kSiteAmaze, kSiteMean23 })
    {
        const int white = 16383 * 64;
        const EvLut expectedA = freshLut(2048 * 64, white);
        const EvLut expectedB = freshLut(1024 * 64, white);
        ASSERT_EQ(std::string(), firstDifference(expectedA, servedLut(site, 2048 * 64, white)));
        ASSERT_EQ(std::string(), firstDifference(expectedA, servedLut(site, 2048 * 64, white)));
        ASSERT_EQ(std::string(), firstDifference(expectedB, servedLut(site, 1024 * 64, white)));
    }
}

TEST(DualIsoStaticEvLut, TheHooksRefuseLevelsTheBuilderCannotIndex)
{
    EvLut lut;
    ASSERT_EQ(0, dualisoDebugStaticEvLutForTesting(2, 2048 * 64, 16383 * 64, lut.raw2ev.data(), lut.ev2raw0.data()));
    ASSERT_EQ(0, dualisoDebugStaticEvLutForTesting(kSiteAmaze, 2048 * 64, 2048 * 64, lut.raw2ev.data(), lut.ev2raw0.data()));
    ASSERT_EQ(0, dualisoDebugStaticEvLutForTesting(kSiteAmaze, 2048 * 64, 1 << 20, lut.raw2ev.data(), lut.ev2raw0.data()));
    ASSERT_EQ(0, dualisoDebugBuildEvLutForTesting(-1, 16383 * 64, lut.raw2ev.data(), lut.ev2raw0.data()));
    ASSERT_EQ(0, dualisoDebugBuildEvLutForTesting(2048 * 64, 16383 * 64, nullptr, lut.ev2raw0.data()));
}
