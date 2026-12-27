// RAW-LEVELS-BIT-DEPTH-SCALE-1: the black and white level of a clip, scaled to the 16-bit domain, in the two product places:
//   - the setter: processingSetBlackAndWhiteLevel (src/processing/raw_processing.c), called directly;
//   - the clip: mlv_compute_desired_processing_bw_levels (src/mlv/video_mlv.c), reached as a render reaches it, through
//     mlvProcessingDualIsoBlackWhiteLevelsOutOfSync and mlvSyncProcessingDualIsoBlackWhiteLevels.
// No case computes its expectation with product code: it is a literal, the formula of the code before this card, or an exact
// integer oracle. The cases stand here because pipeline_tests is the only suite that links both product files (console_tests
// has a stub of the setter), and because the hosted shard plan reads test names from tests/pipeline/*.cpp only.
#include "../common/minitest.h"

#include "../../src/mlv_include.h"
#include "../../src/mlv/llrawproc/llrawproc_object.h"

#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <string>

namespace {

constexpr int kLevelMax = 2147483520;  // the largest float below 2^31
const int kHealthyBitDepths[] = {10, 12, 14, 16};

// A clip with no file: the level code reads only the RAWI block and the Dual ISO state. A processing object takes half a
// second or more to make, so the cases share one clip (sharedClip); each case sets the levels it depends on.
struct Clip
{
    processingObject_t * p = initProcessingObject();
    mlvObject_t * video = initMlvObject();
    Clip() { video->processing = p; }

    void setRaw(int black, int white, int bitDepth)
    {
        video->llrawproc->dual_iso = 0;
        video->RAWI.raw_info.black_level = black;
        video->RAWI.raw_info.white_level = white;
        video->RAWI.raw_info.bits_per_pixel = bitDepth;
    }
    void setMerged(int black, int white, int bitDepth)
    {
        video->llrawproc->fix_raw = 1;
        video->llrawproc->dual_iso = 1;
        video->llrawproc->diso_validity = 1;
        video->llrawproc->dng_black_level = black;
        video->llrawproc->dng_white_level = white;
        video->llrawproc->dng_bit_depth = bitDepth;
    }
    void store(float black, int white)
    {
        p->black_level = black;
        p->white_level = white;
    }
    int outOfSync() { return mlvProcessingDualIsoBlackWhiteLevelsOutOfSync(video); }
    void sync() { mlvSyncProcessingDualIsoBlackWhiteLevels(video); }
};

Clip & sharedClip()
{
    static Clip * const clip = new Clip;  // kept until the process ends
    return *clip;
}

// The clip place expects exactly these levels (both above 0): it accepts them, it refuses each neighbour, and a sync stores
// them.
void assertClipExpects(Clip & clip, int black, int white)
{
    clip.store(static_cast<float>(black), white);
    ASSERT_EQ(0, clip.outOfSync());
    clip.store(static_cast<float>(black), white - 1);
    ASSERT_EQ(1, clip.outOfSync());
    clip.store(std::nextafter(static_cast<float>(black), 0.0f) - 1.0f, white);
    ASSERT_EQ(1, clip.outOfSync());

    clip.store(1.0f, 1);
    clip.sync();
    ASSERT_EQ(static_cast<float>(black), clip.p->black_level);
    ASSERT_EQ(white, clip.p->white_level);
    ASSERT_EQ(0, clip.outOfSync());
}

// One input in both places.
void assertBothPlaces(int rawBlack, int rawWhite, int bitDepth, int black, int white)
{
    Clip & clip = sharedClip();
    clip.store(1.0f, 1);
    processingSetBlackAndWhiteLevel(clip.p, static_cast<float>(rawBlack), rawWhite, bitDepth);
    ASSERT_EQ(static_cast<float>(black), clip.p->black_level);
    ASSERT_EQ(white, clip.p->white_level);

    clip.setRaw(rawBlack, rawWhite, bitDepth);
    assertClipExpects(clip, black, white);
}

// The formulas as they stood before this card (a9d926b28). They are defined for the healthy bit depths and levels.
float oldBlack(float black, int bitDepth) { return static_cast<float>(black * std::pow(2, 16 - bitDepth)); }
int oldExpectedBlack(float black, int bitDepth) { return static_cast<int>(black * std::pow(2.0, 16 - bitDepth)); }
int oldWhite(int white, int bitDepth)
{
    return static_cast<int>(static_cast<double>(white << (16 - bitDepth)) * 0.993);
}
uint16_t oldTableEntry(int i, float black, int white)
{
    const double span = static_cast<double>(white - black);
    if (span <= 0.0) return (static_cast<double>(i - black) > 0.0) ? 65535 : 0;
    const double scaled = static_cast<double>(i - black) * (65535.0 / span);
    return scaled <= 0.0 ? 0 : scaled >= 65535.0 ? 65535 : static_cast<uint16_t>(scaled);
}

std::string describe(const char * place, int bitDepth, double input, double expected, double actual)
{
    char text[200];
    std::snprintf(text, sizeof(text), "%s bitDepth=%d input=%.17g expected=%.17g actual=%.17g",
                  place, bitDepth, input, expected, actual);
    return text;
}

// The first difference of a setter sweep over 0..65535, or an empty string. Each setter call rebuilds a table of 65536
// entries, so the suite takes every 17th input: 65535 is 17 * 3855, so both ends are in. MLVAPP_BW_LEVEL_FULL_SWEEP=1 takes
// every input.
template <typename Check>
std::string firstSetterDifference(Check check)
{
    const char * full = std::getenv("MLVAPP_BW_LEVEL_FULL_SWEEP");
    const int stride = (full && std::string(full) == "1") ? 1 : 17;
    std::string difference;
    for (int i = 0; i <= 65535 && difference.empty(); i += stride) difference = check(sharedClip().p, i);
    return difference;
}

// Exact oracles: integer arithmetic only, no product code and no floating point multiply.
int shiftFor(int bitDepth) { return bitDepth >= 16 ? 0 : bitDepth <= 0 ? 16 : 16 - bitDepth; }

// white * 2^shift * 0.993 as IEEE double gives it: the exact product, rounded once to 53 bits (half to even), cut to an int.
int exactWhite(int white, int bitDepth)
{
    typedef unsigned __int128 wide;
    const uint64_t factor = static_cast<uint64_t>(std::ldexp(0.993, 53));  // 0.993 is in [0.5, 1): a whole 53-bit number
    wide product = static_cast<wide>(static_cast<uint64_t>(white) << shiftFor(bitDepth)) * factor;
    int bits = 0;
    while (bits < 128 && (product >> bits) != 0) ++bits;
    if (bits > 53)
    {
        const int drop = bits - 53;
        const wide half = static_cast<wide>(1) << (drop - 1);
        const wide rest = product & ((static_cast<wide>(1) << drop) - 1);
        wide kept = product >> drop;
        if (rest > half || (rest == half && (kept & 1))) ++kept;
        product = kept << drop;
    }
    const wide level = product >> 53;
    return level > static_cast<wide>(kLevelMax) ? kLevelMax : static_cast<int>(level);
}

// A normal float times 2^shift: the shift is added to the exponent field. At exponent 2^31 and above the level saturates.
float exactBlack(float black, int bitDepth)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &black, sizeof(bits));
    if (bits == 0) return 0.0f;
    const uint32_t exponent = (bits >> 23) + static_cast<uint32_t>(shiftFor(bitDepth));
    if (exponent >= 127u + 31u) return static_cast<float>(kLevelMax);
    bits = (exponent << 23) | (bits & 0x7fffffu);
    float scaled = 0.0f;
    std::memcpy(&scaled, &bits, sizeof(scaled));
    return scaled;
}

} // namespace

TEST(BwLevelInvariants, StandardClips)
{
    assertBothPlaces(2047, 16200, 14, 8188, 64346);  // 14 bit
    assertBothPlaces(512, 4095, 12, 8192, 65061);    // 12 bit
}

TEST(BwLevelInvariants, RestrictedRange14BitClip)
{
    assertBothPlaces(2047, 6000, 14, 8188, 23832);
}

TEST(BwLevelInvariants, RestrictedRange14BitDualIsoPostScale)
{
    assertBothPlaces(2047, 13896, 14, 8188, 55194);
    // The clip place reads these levels from the Dual ISO state, not from RAWI, once the frame is merged.
    Clip & clip = sharedClip();
    clip.setRaw(2047, 6000, 14);
    clip.setMerged(2047, 13896, 14);
    assertClipExpects(clip, 8188, 55194);
}

// A bit depth outside 1..16 is a shift of 0 or 16, never a negative or a wider one.
TEST(BwLevelInvariants, BitDepthOutsideTheRangeIsClamped)
{
    assertBothPlaces(2047, 16200, 1, 67076096, 527125708);
    assertBothPlaces(2047, 16200, 0, 134152192, 1054251417);
    assertBothPlaces(2047, 16200, -1, 134152192, 1054251417);
    assertBothPlaces(2047, 16200, INT_MIN, 134152192, 1054251417);
    assertBothPlaces(2047, 16200, 16, 2047, 16086);
    assertBothPlaces(2047, 16200, 17, 2047, 16086);
    assertBothPlaces(2047, 16200, 32, 2047, 16086);
    assertBothPlaces(2047, 16200, INT_MAX, 2047, 16086);
}

// A level below 0 is "not given". The setter leaves the stored level as it is, and the clip place agrees that nothing is owed.
TEST(BwLevelInvariants, ALevelBelowZeroLeavesTheStoredLevel)
{
    Clip & clip = sharedClip();
    clip.store(1.0f, 0);
    processingSetBlackAndWhiteLevel(clip.p, 2047.0f, -1, 14);
    ASSERT_EQ(8188.0f, clip.p->black_level);
    ASSERT_EQ(0, clip.p->white_level);
    clip.store(1.0f, 59580);
    processingSetBlackAndWhiteLevel(clip.p, 2047.0f, -1, 14);
    ASSERT_EQ(8188.0f, clip.p->black_level);
    ASSERT_EQ(59580, clip.p->white_level);
    processingSetBlackAndWhiteLevel(clip.p, -5.0f, 16200, 14);
    ASSERT_EQ(8188.0f, clip.p->black_level);
    ASSERT_EQ(64346, clip.p->white_level);

    for (const int below : {-1, -16200, INT_MIN})
    {
        clip.store(8192.0f, 59580);  // what a new processing object holds
        clip.setRaw(2047, below, 14);
        ASSERT_EQ(1, clip.outOfSync());  // the black level is owed
        clip.sync();
        ASSERT_EQ(8188.0f, clip.p->black_level);
        ASSERT_EQ(59580, clip.p->white_level);
        ASSERT_EQ(0, clip.outOfSync());

        clip.setRaw(below, 16200, 14);
        ASSERT_EQ(1, clip.outOfSync());  // the white level is owed
        clip.sync();
        ASSERT_EQ(8188.0f, clip.p->black_level);
        ASSERT_EQ(64346, clip.p->white_level);
        ASSERT_EQ(0, clip.outOfSync());

        clip.setRaw(below, below, 14);
        ASSERT_EQ(0, clip.outOfSync());
    }

    // A level of 0 is given: both places store it.
    clip.store(8192.0f, 59580);
    clip.setRaw(0, 0, 14);
    ASSERT_EQ(1, clip.outOfSync());
    clip.sync();
    ASSERT_EQ(0.0f, clip.p->black_level);
    ASSERT_EQ(0, clip.p->white_level);
    ASSERT_EQ(0, clip.outOfSync());
}

// The scaled level is bounded, not only the shift: bit depth 0 with white level 65535 is a product of about 4.26e9.
TEST(BwLevelInvariants, AScaledLevelNeverLeavesTheRangeOfInt)
{
    assertBothPlaces(2047, 65535, 0, 134152192, kLevelMax);

    // white, on both sides of the limit
    assertBothPlaces(2047, 32998, 0, 134152192, 2147419029);
    assertBothPlaces(2047, 32999, 0, 134152192, kLevelMax);
    assertBothPlaces(2047, INT_MAX, 14, 8188, kLevelMax);
    assertBothPlaces(2047, INT_MAX, 0, 134152192, kLevelMax);
    assertBothPlaces(2047, INT_MAX, 16, 2047, 2132451261);

    // black, on both sides of the limit
    assertBothPlaces(32767, 16200, 0, 2147418112, 1054251417);
    assertBothPlaces(32768, 16200, 0, kLevelMax, 1054251417);
    assertBothPlaces(65535, 65535, 0, kLevelMax, kLevelMax);
    assertBothPlaces(INT_MAX, 16200, 16, kLevelMax, 16086);  // INT_MAX is 2^31 as a float
    assertBothPlaces(INT_MAX, INT_MAX, 0, kLevelMax, kLevelMax);

    // black levels that only the setter can take
    processingObject_t * p = sharedClip().p;
    const float lastBelow = std::nextafter(32768.0f, 0.0f);
    processingSetBlackAndWhiteLevel(p, std::nextafter(lastBelow, 0.0f), -1, 0);
    ASSERT_EQ(2147483392.0f, p->black_level);
    processingSetBlackAndWhiteLevel(p, lastBelow, -1, 0);
    ASSERT_EQ(static_cast<float>(kLevelMax), p->black_level);
    for (const float above : {32768.0f, std::numeric_limits<float>::max(), std::numeric_limits<float>::infinity()})
    {
        p->black_level = 1.0f;
        processingSetBlackAndWhiteLevel(p, above, -1, 0);
        ASSERT_EQ(static_cast<float>(kLevelMax), p->black_level);
        ASSERT_EQ(kLevelMax, static_cast<int>(p->black_level));
    }
}

// The white levels of a healthy clip, against the formula before this card.
TEST(BwLevelInvariants, HealthyWhiteLevelsKeepTheirValueInTheSetter)
{
    for (const int bitDepth : kHealthyBitDepths)
    {
        const std::string difference = firstSetterDifference([bitDepth](processingObject_t * p, int white) {
            processingSetBlackAndWhiteLevel(p, -1.0f, white, bitDepth);
            const int expected = oldWhite(white, bitDepth);
            return p->white_level == expected
                ? std::string()
                : describe("setter white", bitDepth, white, expected, p->white_level);
        });
        ASSERT_EQ(std::string(), difference);
    }
}

// Black levels in steps of 1/16 up to 12 bit, of 1/4 at 14 bit and of 1 at 16 bit, plus an offset no binary step holds.
TEST(BwLevelInvariants, HealthyBlackLevelsKeepTheirValueInTheSetter)
{
    for (const int bitDepth : kHealthyBitDepths)
    {
        const float step = bitDepth <= 12 ? 1.0f / 16.0f : std::ldexp(1.0f, bitDepth - 16);
        const std::string difference = firstSetterDifference([bitDepth, step](processingObject_t * p, int i) {
            const float black = static_cast<float>(i) * step + static_cast<float>(i % 3) * 0.1f;
            processingSetBlackAndWhiteLevel(p, black, -1, bitDepth);
            const float expected = oldBlack(black, bitDepth);
            return std::memcmp(&p->black_level, &expected, sizeof(expected)) == 0
                ? std::string()
                : describe("setter black", bitDepth, black, expected, p->black_level);
        });
        ASSERT_EQ(std::string(), difference);
    }
}

// The same for the clip place, over every level. It takes whole levels only (RAWI and the Dual ISO state hold integers).
TEST(BwLevelInvariants, HealthyLevelsKeepTheirValueInTheClip)
{
    Clip & clip = sharedClip();
    for (const bool merged : {false, true})
    {
        for (const int bitDepth : kHealthyBitDepths)
        {
            std::string difference;
            for (int level = 0; level <= 65535 && difference.empty(); ++level)
            {
                const int other = 65535 - level;  // the two levels run against each other, so neither can stand in for the other
                if (merged) clip.setMerged(level, other, bitDepth);
                else clip.setRaw(level, other, bitDepth);
                const int black = oldExpectedBlack(static_cast<float>(level), bitDepth);
                const int white = oldWhite(other, bitDepth);
                clip.store(static_cast<float>(black), white);
                if (clip.outOfSync()) difference = describe("clip: black level, stored white", bitDepth, level, black, white);
                clip.store(static_cast<float>(black), white + 1);
                if (!clip.outOfSync()) difference = describe("clip accepts a wrong white", bitDepth, other, white, white + 1);
                clip.store(static_cast<float>(black + 1), white);
                if (!clip.outOfSync()) difference = describe("clip accepts a wrong black", bitDepth, level, black, black + 1);
            }
            ASSERT_EQ(std::string(), difference);
        }
    }
}

// The setter's levels act on the picture through this table, so an equal table is an equal picture.
TEST(BwLevelInvariants, HealthyLevelsKeepTheLevelTable)
{
    struct Row { float black; int white; int bitDepth; };
    const Row rows[] = {
        {2047.0f, 16200, 14}, {2047.0f, 6000, 14}, {2047.0f, 13896, 14}, {2047.9f, 15000, 14}, {2048.1f, 15000, 14},
        {512.0f, 4095, 12}, {511.7f, 3000, 12}, {128.0f, 1023, 10}, {127.3f, 1023, 10}, {0.0f, 65535, 16}, {0.9f, 65535, 16},
        {8188.0f, 63000, 16}, {4096.0f, 2048, 14}, {256.0f, 256, 14},
    };
    processingObject_t * p = sharedClip().p;
    for (const Row & row : rows)
    {
        processingSetBlackAndWhiteLevel(p, row.black, row.white, row.bitDepth);
        const float black = oldBlack(row.black, row.bitDepth);
        const int white = oldWhite(row.white, row.bitDepth);
        std::string difference;
        for (int i = 0; i < 65536 && difference.empty(); ++i)
        {
            const uint16_t expected = oldTableEntry(i, black, white);
            if (p->pre_calc_levels[i] != expected)
                difference = describe("table", row.bitDepth, i, expected, p->pre_calc_levels[i]);
        }
        ASSERT_EQ(std::string(), difference);
    }
}

// Generated inputs of any size and any bit depth, against the exact integer oracles, in both places.
TEST(BwLevelInvariants, GeneratedLevelsMatchTheExactOracle)
{
    ASSERT_EQ(65061, exactWhite(4095, 12));  // the oracles themselves, on a row above
    ASSERT_EQ(8188.0f, exactBlack(2047.0f, 14));

    std::mt19937 random(20261227u);
    Clip & clip = sharedClip();
    for (int i = 0; i < 4000; ++i)
    {
        const int bitDepth = static_cast<int>(random() % 41u) - 12;
        const uint32_t whiteBits = random() & 0x7fffffffu;
        const int white = static_cast<int>(whiteBits >> (random() % 31u));
        const uint32_t exponent = 100u + random() % 80u;  // 2^-27 .. 2^52, both sides of the limit
        const uint32_t bits = (exponent << 23) | (random() & 0x7fffffu);
        float black = 0.0f;
        std::memcpy(&black, &bits, sizeof(black));

        const int whiteLevel = exactWhite(white, bitDepth);
        const float blackLevel = exactBlack(black, bitDepth);
        processingSetBlackAndWhiteLevel(clip.p, black, white, bitDepth);
        if (clip.p->white_level != whiteLevel)
            ASSERT_EQ(std::string(), describe("setter white", bitDepth, white, whiteLevel, clip.p->white_level));
        if (clip.p->black_level != blackLevel)
            ASSERT_EQ(std::string(), describe("setter black", bitDepth, black, blackLevel, clip.p->black_level));

        const uint32_t rawBlackBits = random() & 0x7fffffffu;
        const int rawBlack = static_cast<int>(rawBlackBits >> (random() % 31u));
        const float rawBlackLevel = exactBlack(static_cast<float>(rawBlack), bitDepth);
        clip.setRaw(rawBlack, white, bitDepth);
        clip.store(rawBlackLevel, whiteLevel);
        if (clip.outOfSync())
            ASSERT_EQ(std::string(), describe("clip: black level, stored white", bitDepth, rawBlack, rawBlackLevel, whiteLevel));
        clip.store(rawBlackLevel, whiteLevel == 0 ? 1 : whiteLevel - 1);
        ASSERT_EQ(1, clip.outOfSync());
    }
}

// Merged Dual ISO levels that are already in 16 bit must give what the clip's own 10 or 12 bit levels give, so a frame with a
// merge and one without look alike.
TEST(BwLevelInvariants, TenAndTwelveBitDualIsoLevelsAgreeWithTheClipsOwn)
{
    Clip & clip = sharedClip();
    for (const int bitDepth : {10, 12})
    {
        const int top = (1 << bitDepth) - 1;
        for (int white = 1; white <= top; ++white)
        {
            const int black = white / 8;
            clip.setMerged(black << (16 - bitDepth), white << (16 - bitDepth), 16);
            clip.store(1.0f, -1);
            clip.sync();
            clip.setRaw(black, white, bitDepth);  // the same clip without a merge must have nothing to change
            if (clip.outOfSync())
                ASSERT_EQ(std::string(), describe("clip's own against merged", bitDepth, white, clip.p->black_level,
                                                  clip.p->white_level));
        }
        ASSERT_EQ(oldWhite(top, bitDepth), clip.p->white_level);
    }
}
