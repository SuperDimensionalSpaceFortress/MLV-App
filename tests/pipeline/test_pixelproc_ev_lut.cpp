// DUALISO-EV2RAW-POW-TABLE-COST-1: get_ev2raw (src/mlv/llrawproc/pixelproc.c) calls pow() once per fraction of an octave and
// scales it by 2^k for the 24 octaves. libc does not promise that pow(2, k + f) is 2^k * pow(2, f) in the last bit, so these
// tests compare every int entry with the old formula, one pow() per entry.
#include "../common/minitest.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <omp.h>

extern "C" int * get_ev2raw(int black);
extern "C" void free_luts(int * raw2ev, int * ev2raw);

namespace
{

constexpr int kResolution = 65536; // EV_RESOLUTION
constexpr int kFirst = -10 * kResolution;
constexpr int kEnd = 14 * kResolution;
constexpr std::size_t kCount = std::size_t(24) * kResolution;

const int kBlacks[] = { -2048, -1, 0, 1, 2047, 2048, 8188, 15000, 32752, 65535 };

int octaveOf(int i) { return (i - kFirst) / kResolution - 10; }
int fractionOf(int i) { return (i - kFirst) % kResolution; }

// The old formula without the black level: pow(2, i / 65536) for every i, once per process.
const std::vector<double> & referencePowers()
{
    static const std::vector<double> powers = []
    {
        std::vector<double> p(kCount);
        for (int i = kFirst; i < kEnd; ++i)
        {
            p[static_cast<std::size_t>(i - kFirst)] = pow(2.0, static_cast<double>(static_cast<float>(i) / 65536));
        }
        return p;
    }();
    return powers;
}

std::vector<int> referenceTable(int black)
{
    const std::vector<double> & powers = referencePowers();
    std::vector<int> table(kCount);
    for (std::size_t n = 0; n < kCount; ++n) table[n] = static_cast<int>(black + powers[n]);
    return table;
}

std::vector<int> productTable(int black)
{
    int * ev2raw = get_ev2raw(black);
    ASSERT_TRUE(ev2raw != nullptr);
    std::vector<int> table(ev2raw + kFirst, ev2raw + kEnd);
    free_luts(nullptr, ev2raw);
    return table;
}

struct Difference
{
    std::size_t count = 0;
    int first = 0; // the signed EV index i
    std::string text; // "" when equal
};

Difference compareTables(int black, const std::vector<int> & expected, const std::vector<int> & actual)
{
    Difference d;
    ASSERT_EQ(kCount, expected.size());
    ASSERT_EQ(kCount, actual.size());
    for (std::size_t n = 0; n < kCount; ++n)
    {
        if (expected[n] == actual[n]) continue;
        if (d.count++ == 0) d.first = static_cast<int>(n) + kFirst;
    }
    if (d.count)
    {
        const std::size_t n = static_cast<std::size_t>(d.first - kFirst);
        d.text = "black=" + std::to_string(black) + " i=" + std::to_string(d.first) + " k=" + std::to_string(octaveOf(d.first))
               + " m=" + std::to_string(fractionOf(d.first)) + " expected=" + std::to_string(expected[n])
               + " actual=" + std::to_string(actual[n]) + " differing_entries=" + std::to_string(d.count);
    }
    return d;
}

// Sets the OpenMP team of this thread and restores it.
struct TeamScope
{
    explicit TeamScope(int threads) : saved(omp_get_max_threads()) { omp_set_num_threads(threads); }
    ~TeamScope() { omp_set_num_threads(saved); }
    int saved;
};

void requireEveryEntryEqual()
{
    std::string failures;
    for (const int black : kBlacks)
    {
        const Difference d = compareTables(black, referenceTable(black), productTable(black));
        if (d.count) failures += "\n  " + d.text;
    }
    ASSERT_EQ(std::string(), failures);
}

} // namespace

TEST(PixelprocEvLut, EveryEntryEqualsOnePowPerEntryInTheDefaultTeam)
{
    std::printf("PIXELPROC_EV_LUT omp_max_threads=%d blacks=%d entries=%d\n", omp_get_max_threads(),
                static_cast<int>(sizeof(kBlacks) / sizeof(kBlacks[0])), static_cast<int>(kCount));
    std::fflush(stdout);
    requireEveryEntryEqual();
}

TEST(PixelprocEvLut, EveryEntryEqualsOnePowPerEntryForOneAndForFiveThreads)
{
    for (const int threads : { 1, 5 })
    {
        const TeamScope team(threads);
        int teamSize = 0;
#pragma omp parallel
        {
#pragma omp single
            teamSize = omp_get_num_threads();
        }
        std::printf("PIXELPROC_EV_LUT team asked=%d got=%d\n", threads, teamSize);
        std::fflush(stdout);
        ASSERT_EQ(threads > 1, teamSize > 1); // the case with several threads really has several
        requireEveryEntryEqual();
    }
}

// Why the listed black levels stand for the others: no value with m != 0 comes near an integer, compared with the largest
// change of a value and the rounding of black + value. So the truncation gives the same int for every integer black up to 2^20.
TEST(PixelprocEvLut, NoValueIsNearEnoughToAnIntegerForTheScalingToMatter)
{
    const std::vector<double> & powers = referencePowers();
    std::size_t bitDifferences = 0;
    std::size_t exactOctaveDifferences = 0;
    double largest = 0.0;
    double nearest = 1.0;
    int nearestIndex = 0;
    for (int i = kFirst; i < kEnd; ++i)
    {
        const double direct = powers[static_cast<std::size_t>(i - kFirst)];
        const int m = fractionOf(i);
        const double scaled = powers[static_cast<std::size_t>(m) + std::size_t(10) * kResolution] * std::ldexp(1.0, octaveOf(i));
        if (std::memcmp(&direct, &scaled, sizeof(direct)) != 0)
        {
            ++bitDifferences;
            if (m == 0) ++exactOctaveDifferences;
        }
        largest = std::max(largest, std::fabs(direct - scaled));
        const double distance = std::fabs(direct - std::nearbyint(direct));
        if (m != 0 && distance < nearest)
        {
            nearest = distance;
            nearestIndex = i;
        }
    }
    // |black| <= 2^20 and value < 2^14, so |sum| < 2^21 and one rounding of the sum is at most half of its unit, 2^-33.
    const double sumRounding = std::ldexp(1.0, -33);
    std::printf("PIXELPROC_EV_LUT raw_doubles_differing=%llu of %llu largest_abs_difference=%.6g nearest_distance_to_integer=%.6g "
                "at i=%d k=%d m=%d sum_rounding_bound=%.6g\n",
                static_cast<unsigned long long>(bitDifferences), static_cast<unsigned long long>(kCount), largest, nearest,
                nearestIndex, octaveOf(nearestIndex), fractionOf(nearestIndex), sumRounding);
    std::fflush(stdout);
    ASSERT_EQ(std::size_t(0), exactOctaveDifferences);
    ASSERT_TRUE(nearest > 10.0 * (largest + 2.0 * sumRounding));
}

TEST(PixelprocEvLut, TheComparisonReportsOneChangedEntry)
{
    const int black = 2048;
    const std::vector<int> expected = referenceTable(black);
    ASSERT_EQ(std::size_t(0), compareTables(black, expected, expected).count);
    for (const int changed : { kFirst, -1, 0, 5 * kResolution + 12345, kEnd - 1 })
    {
        std::vector<int> table = expected;
        table[static_cast<std::size_t>(changed - kFirst)] += 1;
        const Difference d = compareTables(black, expected, table);
        ASSERT_EQ(std::size_t(1), d.count);
        ASSERT_EQ(changed, d.first);
        ASSERT_TRUE(d.text.find(" i=" + std::to_string(changed) + " ") != std::string::npos);
    }
}
