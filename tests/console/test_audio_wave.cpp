// AUDIO-SYNC-ANTI-DOUBLING-1 r2: AudioWave::getMonoWave safety on silent, tiny/truncated, null, and extreme int16 PCM.
#include "../common/minitest.h"

#include "../../platform/qt/AudioWave.h"

#include <QImage>

#include <cstdint>
#include <vector>

TEST(AudioWave, SilentTinyTruncatedAndExtremeSamplesNeverCrashOrInvokeUb)
{
    AudioWave wave;

    // 1. All-silent audio (previously invoked log(0) -> -inf -> UB cast to int16_t)
    {
        std::vector<int16_t> silence(4096, 0);
        const QImage img = wave.getMonoWave(silence.data(), silence.size() * sizeof(int16_t), 200, 1);
        ASSERT_EQ(200, img.width());
        ASSERT_EQ(32, img.height());
    }

    // 2. 1-sample truncated audio (audioSize = 2 < width * 2 -> pointPackageSize == 0)
    {
        int16_t oneSample[1] = { 16384 };
        const QImage img = wave.getMonoWave(oneSample, sizeof(oneSample), 200, 1);
        ASSERT_EQ(200, img.width());
        ASSERT_EQ(32, img.height());
    }

    // 3. 1-byte truncated audio (shorter than 1 int16_t sample -> zero samples, no OOB read)
    {
        int16_t oneSample[1] = { 12345 };
        const QImage img = wave.getMonoWave(oneSample, 1, 100, 2);
        ASSERT_EQ(200, img.width());
        ASSERT_EQ(64, img.height());
    }

    // 4. Full-scale INT16_MIN (-32768) and INT16_MAX (+32767) never overflow or index LUT out of bounds
    {
        std::vector<int16_t> extreme(1024, -32768);
        for (size_t i = 0; i < extreme.size(); i += 2) extreme[i] = 32767;
        const QImage img = wave.getMonoWave(extreme.data(), extreme.size() * sizeof(int16_t), 120, 2);
        ASSERT_EQ(240, img.width());
        ASSERT_EQ(64, img.height());
    }

    // 5. Null pointer, zero length, zero width, zero/negative pixelRatio are all safe
    {
        const QImage nullImg = wave.getMonoWave(nullptr, 1024, 100, 1);
        ASSERT_EQ(100, nullImg.width());
        const QImage zeroLen = wave.getMonoWave(nullptr, 0, 100, 0);
        ASSERT_EQ(100, zeroLen.width());
        ASSERT_EQ(32, zeroLen.height());
        const QImage zeroWidth = wave.getMonoWave(nullptr, 0, 0, 1);
        ASSERT_TRUE(zeroWidth.width() > 0);
    }
}
