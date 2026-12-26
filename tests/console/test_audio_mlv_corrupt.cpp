// AUDIO-SYNC-ANTI-DOUBLING-1 r3: corrupted WAVI metadata (bitsPerSample == 0, channels == 0 / 64,
// samplingRate == 0, non-PCM format, zero fps denom) must never divide by zero or crash in src/mlv/audio_mlv.c.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

extern "C" {
#include "../../src/mlv/audio_mlv.h"
}

#include "../../platform/qt/ExportClipHold.h"

#include <QFile>
#include <QTemporaryDir>
#include <QTemporaryFile>

#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <vector>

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

    // 6. Non-PCM WAVI.format (0, 3, 6 = a-law, 7 = mu-law) rejected directly by doesMlvHaveAudio too
    for (uint16_t badFmt : { uint16_t(0), uint16_t(3), uint16_t(6), uint16_t(7) })
    {
        mlvObject_t obj = makeCorruptBase();
        obj.WAVI.format = badFmt;
        ASSERT_FALSE(doesMlvHaveAudio(&obj));
        readMlvAudioData(&obj);
        writeMlvAudioToWaveCut(&obj, const_cast<char *>(""), 1, 1);
        writeMlvAudioToWave(&obj, const_cast<char *>(""));
        ASSERT_TRUE(obj.audio_data == nullptr);
        ASSERT_EQ(static_cast<uint64_t>(0), obj.audio_size);
    }

    // Out-of-range samplingRate rejected by doesMlvHaveAudio
    for (uint32_t badRate : { 100u, 7999u, 384001u })
    {
        mlvObject_t obj = makeCorruptBase();
        obj.WAVI.samplingRate = badRate;
        ASSERT_FALSE(doesMlvHaveAudio(&obj));
        readMlvAudioData(&obj);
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

// AUDIO-SYNC-ANTI-DOUBLING-1 r4: extreme corrupt timestamps (+2^63 and -2^63 byte offset) in readMlvAudioData
// must cleanly reject audio with zero UB (no signed int64_t overflow or INT64_MIN negation).
TEST(PlaybackAudioMlvLoader, R4_ExtremeCorruptTimestampsRejectCleanlyWithoutUb)
{
    QTemporaryFile qtmp;
    ASSERT_TRUE(qtmp.open());
    std::vector<uint8_t> pcm(256, 0x11);
    ASSERT_EQ(static_cast<qint64>(pcm.size()), qtmp.write(reinterpret_cast<const char *>(pcm.data()), static_cast<qint64>(pcm.size())));
    ASSERT_TRUE(qtmp.flush());
    const QByteArray pathUtf8 = qtmp.fileName().toLocal8Bit();
    FILE *tmp = std::fopen(pathUtf8.constData(), "rb");
    ASSERT_TRUE(tmp != nullptr);

    pthread_mutex_t mtx;
    ASSERT_EQ(0, pthread_mutex_init(&mtx, nullptr));

    frame_index_t vidx[1] = {};
    frame_index_t aidx[1] = {};
    aidx[0].chunk_num = 0;
    aidx[0].frame_offset = 0;
    aidx[0].frame_size = static_cast<uint32_t>(pcm.size());

    FILE *files[1] = { tmp };

    // Test both positive and negative extreme timestamp deltas (raw_sync > +2^63 and < -2^63!)
    const uint64_t pairs[2][2] = {
        { UINT64_MAX, 0ULL },   // raw_sync ~= +3.5e18 -> well past +2^53 / +2^61
        { 0ULL, UINT64_MAX },   // raw_sync ~= -3.5e18 -> would have hit INT64_MIN negation UB
    };
    for (int k = 0; k < 2; ++k)
    {
        vidx[0].frame_time = pairs[k][0];
        aidx[0].frame_time = pairs[k][1];

        mlvObject_t obj;
        std::memset(&obj, 0, sizeof(obj));
        obj.MLVI.audioClass = 1;
        obj.MLVI.sourceFpsNom = 24;
        obj.MLVI.sourceFpsDenom = 1;
        obj.frame_rate = 24.0;
        obj.frames = 1;
        obj.audios = 1;
        obj.WAVI.format = 1;
        obj.WAVI.channels = 2;
        obj.WAVI.samplingRate = 384000; // 384000 * 4 / 1e6 = 1.536 * UINT64_MAX ~= 2.8e19 > 2^63!
        obj.WAVI.bitsPerSample = 16;
        obj.video_index = vidx;
        obj.audio_index = aidx;
        obj.file = files;
        obj.main_file_mutex = &mtx;

        ASSERT_TRUE(doesMlvHaveAudio(&obj));
        readMlvAudioData(&obj);
        ASSERT_TRUE(obj.audio_data == nullptr);
        ASSERT_EQ(static_cast<uint64_t>(0), obj.audio_size);
        ASSERT_EQ(static_cast<uint64_t>(0), obj.audio_buffer_size);
    }

    pthread_mutex_destroy(&mtx);
    std::fclose(tmp);
}

// AUDIO-SYNC-ANTI-DOUBLING-1 r4: MLV trim AUDF slice calculation caps write length strictly against remaining bytes
// from start_offset (never reading past end of audio_data) and returns 0 when audio was rejected or trim starts past EOF.
TEST(PlaybackAudioMlvLoader, R4_MlvTrimAudioSliceBoundsRemainingBytesAndRejectsUnloaded)
{
    // 1.0 second of 48 kHz stereo 16-bit PCM = 192,000 bytes at 24 fps (8,000 bytes/frame)
    std::vector<uint8_t> pcm(192000, 0x22);
    mlvObject_t obj;
    std::memset(&obj, 0, sizeof(obj));
    obj.MLVI.audioClass = 1;
    obj.MLVI.sourceFpsNom = 24;
    obj.MLVI.sourceFpsDenom = 1;
    obj.frame_rate = 24.0;
    obj.frames = 48; // video is 2.0 s, audio is only 1.0 s!
    obj.audios = 1;
    obj.WAVI.format = 1;
    obj.WAVI.channels = 2;
    obj.WAVI.samplingRate = 48000;
    obj.WAVI.bitsPerSample = 16;
    obj.audio_data = pcm.data();
    obj.audio_size = pcm.size();

    // 1. Shifted trim near audio EOF (frames 20..30: start_offset = 19 * 8000 = 152,000; remaining = 40,000!)
    {
        uint64_t start = 0, len = 0;
        ASSERT_EQ(1, computeMlvTrimAudioSlice(&obj, 20, 30, &start, &len));
        ASSERT_EQ(static_cast<uint64_t>(152000), start);
        ASSERT_EQ(static_cast<uint64_t>(40000), len);
        ASSERT_TRUE(start + len <= obj.audio_size);
    }

    // 2. Trim starting past audio EOF (frames 30..40: start_offset = 29 * 8000 = 232,000 >= 192,000) -> 0 (no 0-byte AUDF!)
    {
        uint64_t start = 999, len = 999;
        ASSERT_EQ(0, computeMlvTrimAudioSlice(&obj, 30, 40, &start, &len));
    }

    // 3. Normal in-range trim (frames 1..12 -> start = 0, len > 0, start + len <= audio_size)
    {
        uint64_t start = 0, len = 0;
        ASSERT_EQ(1, computeMlvTrimAudioSlice(&obj, 1, 12, &start, &len));
        ASSERT_EQ(static_cast<uint64_t>(0), start);
        ASSERT_TRUE(len > 0 && start + len <= obj.audio_size);
    }

    // 4. Rejected / unloaded audio (null audio_data, zero audio_size, or non-PCM WAVI.format) -> 0
    {
        mlvObject_t noData = obj;
        noData.audio_data = nullptr;
        ASSERT_EQ(0, computeMlvTrimAudioSlice(&noData, 1, 10, nullptr, nullptr));

        mlvObject_t zeroSize = obj;
        zeroSize.audio_size = 0;
        ASSERT_EQ(0, computeMlvTrimAudioSlice(&zeroSize, 1, 10, nullptr, nullptr));

        mlvObject_t nonPcm = obj;
        nonPcm.WAVI.format = 6;
        ASSERT_EQ(0, computeMlvTrimAudioSlice(&nonPcm, 1, 10, nullptr, nullptr));
    }
}

// AUDIO-SYNC-ANTI-DOUBLING-1 r5: tiny fps (1 / UINT32_MAX) in writeMlvAudioToWaveCut never invokes float->uint64_t UB,
// and saveMlvHeaders normalizes WAVI.blockSize to sizeof(mlv_wavi_hdr_t) instead of trusting a corrupt header size.
TEST(PlaybackAudioMlvLoader, R5_TinyFpsWaveCutAndCorruptWaviBlockSizeAreSafe)
{
    std::vector<uint8_t> pcm(4096, 0x33);
    frame_index_t vidx[1] = {};
    vidx[0].frame_number = 100;

    mlvObject_t obj;
    std::memset(&obj, 0, sizeof(obj));
    obj.MLVI.audioClass = 1;
    obj.MLVI.sourceFpsNom = 1;
    obj.MLVI.sourceFpsDenom = UINT32_MAX; // ~2.3e-10 fps: start_raw & len_raw would overflow uint64_t without pre-cast clamp
    obj.frame_rate = 1.0 / static_cast<double>(UINT32_MAX);
    obj.frames = 10;
    obj.audios = 1;
    obj.WAVI.format = 1;
    obj.WAVI.channels = 2;
    obj.WAVI.samplingRate = 48000;
    obj.WAVI.bitsPerSample = 16;
    obj.video_index = vidx;
    obj.audio_data = pcm.data();
    obj.audio_size = pcm.size();

    // 1. cut_in = 1, cut_out = 2 -> len_raw >> remaining -> safely clamped to remaining (4096 bytes) and written
    {
        QTemporaryFile qwav;
        ASSERT_TRUE(qwav.open());
        const QByteArray wavPath = qwav.fileName().toLocal8Bit();
        qwav.close();
        writeMlvAudioToWaveCut(&obj, const_cast<char *>(wavPath.constData()), 1, 2);
        QFile written(qwav.fileName());
        ASSERT_TRUE(written.size() > static_cast<qint64>(pcm.size()));
    }

    // 2. cut_in = 2, cut_out = 3 -> start_raw >> audio_size -> safely returns without writing or UB
    {
        QTemporaryFile qwav;
        ASSERT_TRUE(qwav.open());
        const QByteArray wavPath = qwav.fileName().toLocal8Bit();
        qwav.close();
        writeMlvAudioToWaveCut(&obj, const_cast<char *>(wavPath.constData()), 2, 3);
        QFile written(qwav.fileName());
        ASSERT_EQ(static_cast<qint64>(0), written.size());
    }

    // 3. saveMlvHeaders uses sizeof(mlv_wavi_hdr_t) and normalizes local wavi.blockSize (never trusts video->WAVI.blockSize)
    QFile videoMlv(repo_file_path(QStringLiteral("src/mlv/video_mlv.c")));
    ASSERT_TRUE(videoMlv.open(QIODevice::ReadOnly));
    const QString src = QString::fromUtf8(videoMlv.readAll());
    ASSERT_TRUE(src.contains(QStringLiteral("if(has_exportable_audio) mlv_headers_size += sizeof(mlv_wavi_hdr_t);")));
    ASSERT_TRUE(src.contains(QStringLiteral("wavi.blockSize = (uint32_t)sizeof(mlv_wavi_hdr_t);")));
    ASSERT_FALSE(src.contains(QStringLiteral("ptr += video->WAVI.blockSize;")));
}

// ASYNC-SINGLEFRAME-1141-1 r20: the writer returns nothing, also when it leaves before it opens the file. A failed batch job asks
// export_clip_hold::createsFile whether the file is its own before it deletes it.
TEST(PlaybackAudioMlvLoader, R20_OnlyAWriterThatOpenedANewFileCreatedIt)
{
    std::vector<uint8_t> pcm(4096, 0x33);
    mlvObject_t obj;
    std::memset(&obj, 0, sizeof(obj));
    obj.MLVI.audioClass = 1;
    obj.MLVI.sourceFpsNom = 1;
    obj.MLVI.sourceFpsDenom = 1;
    obj.frame_rate = 1.0;
    obj.frames = 10;
    obj.audios = 1;
    obj.WAVI.format = 1;
    obj.WAVI.channels = 2;
    obj.WAVI.samplingRate = 48000;
    obj.WAVI.bitsPerSample = 16;
    obj.audio_data = pcm.data();
    obj.audio_size = pcm.size();
    ASSERT_TRUE(doesMlvHaveAudio(&obj));

    QTemporaryDir folder;
    ASSERT_TRUE(folder.isValid());
    const QString path = folder.filePath(QStringLiteral("clip.wav"));
    QByteArray name = path.toLocal8Bit();
    const auto cut = [&](uint32_t from, uint32_t to)
    {
        return export_clip_hold::createsFile(path, [&]() { writeMlvAudioToWaveCut(&obj, name.data(), from, to); });
    };
    ASSERT_FALSE(cut(2, 3));   // the cut starts after the end of the sound: it returned without opening the file
    ASSERT_FALSE(QFile::exists(path));
    ASSERT_TRUE(cut(1, 2));
    const qint64 size = QFile(path).size();
    ASSERT_TRUE(size > static_cast<qint64>(pcm.size()));
    ASSERT_FALSE(cut(2, 3));   // the file is there, but this call did not make it
    ASSERT_EQ(size, QFile(path).size());
}
