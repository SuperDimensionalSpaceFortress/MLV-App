// AUDIO-SYNC-ANTI-DOUBLING-1 r3: corrupted WAVI metadata (bitsPerSample == 0, channels == 0 / 64,
// samplingRate == 0, non-PCM format, zero fps denom) must never divide by zero or crash in src/mlv/audio_mlv.c.
#include "../common/minitest.h"

extern "C" {
#include "../../src/mlv/audio_mlv.h"
}

#include <cstring>

TEST(PlaybackAudioMlvLoader, CorruptedWaviHeadersNeverDivideByZeroOrCrash)
{
    auto makeCorruptBase = []()
    {
        mlvObject_t obj;
        std::memset(&obj, 0, sizeof(obj));
        obj.MLVI.audioClass = 1;
        obj.MLVI.sourceFpsNom = 24000;
        obj.MLVI.sourceFpsDenom = 1001;
        obj.frame_rate = 24000.0 / 1001.0;
        obj.frames = 10;
        obj.audios = 1;
        obj.WAVI.format = 1;
        obj.WAVI.channels = 2;
        obj.WAVI.samplingRate = 48000;
        obj.WAVI.bitsPerSample = 16;
        return obj;
    };

    // 1. bitsPerSample == 0 (previously divided by zero on `% audio_sample_size` at audio_mlv.c:362!)
    {
        mlvObject_t obj = makeCorruptBase();
        obj.WAVI.bitsPerSample = 0;
        ASSERT_FALSE(doesMlvHaveAudio(&obj));
        readMlvAudioData(&obj);
        writeMlvAudioToWaveCut(&obj, const_cast<char *>(""), 1, 1);
        writeMlvAudioToWave(&obj, const_cast<char *>(""));
        ASSERT_TRUE(obj.audio_data == nullptr);
        ASSERT_EQ(static_cast<uint64_t>(0), obj.audio_size);
    }

    // 2. bitsPerSample == 7 (non-byte-aligned -> bits/8 == 0!)
    {
        mlvObject_t obj = makeCorruptBase();
        obj.WAVI.bitsPerSample = 7;
        ASSERT_FALSE(doesMlvHaveAudio(&obj));
        readMlvAudioData(&obj);
        ASSERT_TRUE(obj.audio_data == nullptr);
        ASSERT_EQ(static_cast<uint64_t>(0), obj.audio_size);
    }

    // 3. channels == 0
    {
        mlvObject_t obj = makeCorruptBase();
        obj.WAVI.channels = 0;
        ASSERT_FALSE(doesMlvHaveAudio(&obj));
        readMlvAudioData(&obj);
        ASSERT_TRUE(obj.audio_data == nullptr);
        ASSERT_EQ(static_cast<uint64_t>(0), obj.audio_size);
    }

    // 4. channels == 64 (previously overflowed uint16_t block_align = sample_size * 1024 to 0!)
    {
        mlvObject_t obj = makeCorruptBase();
        obj.WAVI.channels = 64;
        ASSERT_FALSE(doesMlvHaveAudio(&obj));
        readMlvAudioData(&obj);
        ASSERT_TRUE(obj.audio_data == nullptr);
        ASSERT_EQ(static_cast<uint64_t>(0), obj.audio_size);
    }

    // 5. samplingRate == 0
    {
        mlvObject_t obj = makeCorruptBase();
        obj.WAVI.samplingRate = 0;
        ASSERT_FALSE(doesMlvHaveAudio(&obj));
        readMlvAudioData(&obj);
        ASSERT_TRUE(obj.audio_data == nullptr);
        ASSERT_EQ(static_cast<uint64_t>(0), obj.audio_size);
    }

    // 6. Non-PCM WAVI.format (6 = a-law)
    {
        mlvObject_t obj = makeCorruptBase();
        obj.WAVI.format = 6;
        readMlvAudioData(&obj);
        writeMlvAudioToWaveCut(&obj, const_cast<char *>(""), 1, 1);
        writeMlvAudioToWave(&obj, const_cast<char *>(""));
        ASSERT_TRUE(obj.audio_data == nullptr);
        ASSERT_EQ(static_cast<uint64_t>(0), obj.audio_size);
    }

    // 7. Zero sourceFpsDenom (would divide by zero in getMlvFramerateOrig)
    {
        mlvObject_t obj = makeCorruptBase();
        obj.MLVI.sourceFpsDenom = 0;
        readMlvAudioData(&obj);
        ASSERT_TRUE(obj.audio_data == nullptr);
        ASSERT_EQ(static_cast<uint64_t>(0), obj.audio_size);
    }

    // 8. Null mlvObject_t pointer is safe
    ASSERT_FALSE(doesMlvHaveAudio(static_cast<mlvObject_t *>(nullptr)));
    readMlvAudioData(nullptr);
    writeMlvAudioToWave(nullptr, const_cast<char *>(""));
    writeMlvAudioToWaveCut(nullptr, const_cast<char *>(""), 1, 1);
}
