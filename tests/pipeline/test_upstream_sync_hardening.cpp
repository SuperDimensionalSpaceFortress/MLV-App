/*!
 * \file test_upstream_sync_hardening.cpp
 * \brief The upstream-sync (PR #132) hardening exercised through the PRODUCTION
 *        entry points - openMlvClip() and the playback frame reader - rather
 *        than through the exported bounds helpers alone. Each test is written
 *        so that reverting the production wiring it guards turns it red.
 *
 * Every clip below is bytes this file constructs and writes into a
 * QTemporaryDir. No footage is read and nothing is checked in. The synthetic
 * files deliberately do not carry a real clip extension: load_all_chunks()
 * then skips its M00/M01 sequence probe, which is what a single-chunk fixture
 * wants.
 *
 * The pipeline suite defines ENABLE_JPEG2K (see pipeline_tests.pro) so that
 * video_mlv.c compiles its real JPEG2000 frame-read branch. Only the
 * third-party codec entry points are replaced, by ojph_decoder_test_stub.cpp;
 * nothing under src/ is stubbed.
 */

#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "ojph_decoder_test_stub.h"

extern "C" {
#include "../../src/dng/dng.h"
#include "../../src/mlv/llrawproc/llrawproc.h"
#include "../../src/mlv/video_mlv.h"
#include "../../src/mlv/audio_mlv.h"
}

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QString>
#include <QTemporaryDir>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

const int kSyntheticWidth = 8;
const int kSyntheticHeight = 8;
const int kSyntheticBitdepth = 14;
/* mlvRawFrameInputCapacity() admits an encoded frame of at most
 * pixels * 3 + 200 bytes; the packed RAW frame is pixels * bitdepth / 8. */
const uint32_t kSyntheticPackedSize = 112u;     /* 64 * 14 / 8 */
const uint32_t kSyntheticEncodedCeiling = 392u; /* 64 * 3 + 200 */

QByteArray syntheticMlviBlock(uint16_t videoClass, uint32_t videoFrameCount)
{
    mlv_file_hdr_t header;
    std::memset(&header, 0, sizeof header);
    std::memcpy(header.fileMagic, "MLVI", 4);
    header.blockSize = static_cast<uint32_t>(sizeof(mlv_file_hdr_t));
    std::memcpy(header.versionString, "v2.0", 4);
    header.fileNum = 0;
    header.fileCount = 1;
    header.videoClass = videoClass;
    header.audioClass = 0;
    header.videoFrameCount = videoFrameCount;
    header.audioFrameCount = 0;
    header.sourceFpsNom = 25000;
    header.sourceFpsDenom = 1000;
    return QByteArray(reinterpret_cast<const char *>(&header), sizeof header);
}

QByteArray syntheticRawiBlock(uint16_t xRes, uint16_t yRes, int32_t bitsPerPixel)
{
    mlv_rawi_hdr_t rawi;
    std::memset(&rawi, 0, sizeof rawi);
    std::memcpy(rawi.blockType, "RAWI", 4);
    rawi.blockSize = static_cast<uint32_t>(sizeof(mlv_rawi_hdr_t));
    rawi.timestamp = 1000;
    rawi.xRes = xRes;
    rawi.yRes = yRes;
    rawi.raw_info.api_version = 1;
    rawi.raw_info.width = xRes;
    rawi.raw_info.height = yRes;
    rawi.raw_info.pitch = (xRes * bitsPerPixel) / 8;
    rawi.raw_info.frame_size = (xRes * yRes * bitsPerPixel) / 8;
    rawi.raw_info.bits_per_pixel = bitsPerPixel;
    rawi.raw_info.black_level = 512;
    rawi.raw_info.white_level = 15000;
    rawi.raw_info.active_area.y1 = 0;
    rawi.raw_info.active_area.x1 = 0;
    rawi.raw_info.active_area.y2 = yRes;
    rawi.raw_info.active_area.x2 = xRes;
    rawi.raw_info.cfa_pattern = 0x02010100;
    rawi.raw_info.calibration_illuminant1 = 21;
    return QByteArray(reinterpret_cast<const char *>(&rawi), sizeof rawi);
}

QByteArray syntheticVidfBlock(const QByteArray & payload, uint32_t frameNumber, uint64_t timestamp = 2000u)
{
    mlv_vidf_hdr_t vidf;
    std::memset(&vidf, 0, sizeof vidf);
    std::memcpy(vidf.blockType, "VIDF", 4);
    vidf.blockSize = static_cast<uint32_t>(sizeof(mlv_vidf_hdr_t))
        + static_cast<uint32_t>(payload.size());
    vidf.timestamp = timestamp;
    vidf.frameNumber = frameNumber;
    vidf.frameSpace = 0;
    QByteArray block(reinterpret_cast<const char *>(&vidf), sizeof vidf);
    block.append(payload);
    return block;
}

/* A CURV block whose declared blockSize is exactly the bytes written, so the
 * only thing the parser can object to is the size arithmetic itself. */
QByteArray syntheticCurvBlock(uint32_t blockSize)
{
    mlv_curv_hdr_t curv;
    std::memset(&curv, 0, sizeof curv);
    std::memcpy(curv.blockType, "CURV", 4);
    curv.blockSize = blockSize;
    curv.timestamp = 1500;
    QByteArray block(reinterpret_cast<const char *>(&curv), sizeof curv);
    if (blockSize > sizeof(mlv_curv_hdr_t))
    {
        const int payload = static_cast<int>(blockSize - sizeof(mlv_curv_hdr_t));
        block.append(QByteArray(payload, '\x01'));
    }
    return block;
}

/* version(u32) plus an offset/size u32 pair per quarter-resolution channel. */
QByteArray syntheticJpeg2kPayload(uint32_t frameSize,
                                  const uint32_t offsets[4],
                                  const uint32_t sizes[4],
                                  uint32_t layoutVersion = 1u)
{
    QByteArray payload(static_cast<int>(frameSize), '\x5a');
    uint32_t table[9];
    table[0] = layoutVersion;
    for (int c = 0; c < 4; ++c)
    {
        table[1 + 2 * c] = offsets[c];
        table[2 + 2 * c] = sizes[c];
    }
    std::memcpy(payload.data(), table, sizeof table);
    return payload;
}

bool writeSyntheticClip(const QString & path, const QByteArray & bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
    const qint64 written = file.write(bytes);
    file.close();
    return written == static_cast<qint64>(bytes.size());
}

/* For the rows that open hundreds of clips. Nearly all the time of such a row is initProcessingObject(), which every new clip
 * object calls to fill the tables of its render worker; no open reads them. While one of these lives, a new clip object gets the
 * product's own copy of one such object instead. Everything else of initMlvObject() and openMlvClip() runs as always. The
 * seam is the linker's (pipeline_tests.pro, Windows only); on the other systems the rows only take longer. */
thread_local const processingObject_t * t_processingToCopy = nullptr;

class CopiedProcessingObjects
{
public:
    CopiedProcessingObjects() : m_first(initProcessingObject()) { t_processingToCopy = m_first; }
    ~CopiedProcessingObjects()
    {
        t_processingToCopy = nullptr;
        freeProcessingObject(m_first);
    }
    CopiedProcessingObjects(const CopiedProcessingObjects &) = delete;
    CopiedProcessingObjects & operator=(const CopiedProcessingObjects &) = delete;

private:
    processingObject_t * m_first;
};

/* Owns an mlvObject_t opened from a synthetic clip through the real
 * openMlvClip(), and keeps the error code and message that open produced. */
class SyntheticClip
{
public:
    SyntheticClip(const QString & path, int open_mode)
        : m_video(initMlvObject())
        , m_err(MLV_ERR_NONE)
    {
        std::memset(m_message, 0, sizeof m_message);
        QByteArray native = QDir::toNativeSeparators(path).toLocal8Bit();
        m_err = openMlvClip(m_video, native.data(), open_mode, m_message);
    }

    ~SyntheticClip()
    {
        if (m_video) freeMlvObject(m_video);
    }

    SyntheticClip(const SyntheticClip &) = delete;
    SyntheticClip & operator=(const SyntheticClip &) = delete;

    int err() const { return m_err; }
    const char * message() const { return m_message; }
    mlvObject_t * video() const { return m_video; }

    /* The MLV headers are #pragma pack(1), and a reference may not be bound to
     * a packed field, so every assertion reads a plain copy. */
    uint32_t indexedFrameSize(std::size_t index) const
    {
        return m_video->video_index[index].frame_size;
    }
    uint32_t vidfFrameNumber() const { return m_video->VIDF.frameNumber; }
    void setVidfFrameNumber(uint32_t value) { m_video->VIDF.frameNumber = value; }

private:
    mlvObject_t * m_video;
    int m_err;
    char m_message[256];
};

/* MLVI + RAWI + VIDF, in that order, so a preview open reaches RAWI before it
 * stops at the first video frame. */
QByteArray syntheticJpeg2kClip(const QByteArray & framePayload)
{
    QByteArray clip = syntheticMlviBlock(
        static_cast<uint16_t>(MLV_VIDEO_CLASS_RAW | MLV_VIDEO_CLASS_FLAG_JPEG2K), 1u);
    clip.append(syntheticRawiBlock(static_cast<uint16_t>(kSyntheticWidth),
                                   static_cast<uint16_t>(kSyntheticHeight),
                                   kSyntheticBitdepth));
    clip.append(syntheticVidfBlock(framePayload, 0u));
    return clip;
}

std::string readSourceFile(const QString & relative_path)
{
    QFile file(repo_file_path(relative_path));
    if (!file.open(QIODevice::ReadOnly)) return std::string();
    const QByteArray bytes = file.readAll();
    return std::string(bytes.constData(), static_cast<std::size_t>(bytes.size()));
}

} // namespace

#ifdef _WIN32
extern "C" processingObject_t * __real_initProcessingObject();
extern "C" processingObject_t * __wrap_initProcessingObject()
{
    processingObject_t * copy = t_processingToCopy ? processingCloneForAnalysis(t_processingToCopy) : nullptr;
    return copy ? copy : __real_initProcessingObject();
}
#endif

/* Item 2(a): a CURV block the reader cannot honour must fail openMlvClip(),
 * not be truncated into a curve that silently mis-linearises every frame. */
TEST(UpstreamSyncHardening, MalformedCurvBlockFailsTheRealClipOpen)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());

    const uint32_t curvHeader = static_cast<uint32_t>(sizeof(mlv_curv_hdr_t));

    auto buildClip = [&](uint32_t curvBlockSize) {
        QByteArray clip = syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, 1u);
        clip.append(syntheticRawiBlock(static_cast<uint16_t>(kSyntheticWidth),
                                       static_cast<uint16_t>(kSyntheticHeight),
                                       kSyntheticBitdepth));
        clip.append(syntheticCurvBlock(curvBlockSize));
        clip.append(syntheticVidfBlock(
            QByteArray(static_cast<int>(kSyntheticPackedSize), '\x00'), 0u));
        return clip;
    };

    /* Control: a curve the table can hold opens cleanly, so the failures below
     * are attributable to the CURV size and not to the synthetic container. */
    const QString wellFormedPath = temporary.filePath("curv-well-formed.testclip");
    ASSERT_TRUE(writeSyntheticClip(wellFormedPath, buildClip(curvHeader + 512u)));
    {
        SyntheticClip clip(wellFormedPath, MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        ASSERT_TRUE(clip.video()->linearise_lut != nullptr);
    }

    /* More entries than the linearisation table is allocated for. */
    const QString oversizedPath = temporary.filePath("curv-oversized.testclip");
    ASSERT_TRUE(writeSyntheticClip(
        oversizedPath, buildClip(curvHeader + (MLV_LINEARISE_LUT_ENTRIES + 1u) * 2u)));
    {
        SyntheticClip clip(oversizedPath, MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_CORRUPTED), clip.err());
        ASSERT_TRUE(std::string(clip.message()).find("CURV") != std::string::npos);
    }

    /* A payload that is not a whole number of uint16 samples. */
    const QString oddPath = temporary.filePath("curv-odd-payload.testclip");
    ASSERT_TRUE(writeSyntheticClip(oddPath, buildClip(curvHeader + 3u)));
    {
        SyntheticClip clip(oddPath, MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_CORRUPTED), clip.err());
        ASSERT_TRUE(std::string(clip.message()).find("CURV") != std::string::npos);
    }

    /* An odd payload one byte past the allocation is rejected for both reasons
     * at once, and still never truncated. */
    const QString oddOversizedPath = temporary.filePath("curv-odd-oversized.testclip");
    ASSERT_TRUE(writeSyntheticClip(
        oddOversizedPath, buildClip(curvHeader + MLV_LINEARISE_LUT_ENTRIES * 2u + 1u)));
    {
        SyntheticClip clip(oddOversizedPath, MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_CORRUPTED), clip.err());
    }
}

/* Item 2(b): the JPEG2000 class must be sized by the same encoded-frame
 * capacity gate LJ92 gets, before any frame byte is read. */
TEST(UpstreamSyncHardening, Jpeg2000FrameSizeIsGatedByTheAdmittedCapacity)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());

    const OjphStubPlan plan = ojphStubQuarterFramePlan(
        static_cast<uint32_t>(kSyntheticWidth / 2),
        static_cast<uint32_t>(kSyntheticHeight / 2));

    const uint32_t oversized = kSyntheticEncodedCeiling + 1u;
    const uint32_t bigOffsets[4] = {36u, 126u, 216u, 306u};
    const uint32_t bigSizes[4] = {90u, 90u, 90u, 87u};
    const QString path = temporary.filePath("jpeg2k-oversized-frame.testclip");
    ASSERT_TRUE(writeSyntheticClip(
        path,
        syntheticJpeg2kClip(syntheticJpeg2kPayload(oversized, bigOffsets, bigSizes))));

    SyntheticClip clip(path, MLV_OPEN_PREVIEW);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(static_cast<uint64_t>(1), static_cast<uint64_t>(clip.video()->frames));
    ASSERT_EQ(oversized, clip.indexedFrameSize(0));
    ojphStubReset(plan);

    /* The capacity gate runs before the VIDF header is re-read for this frame,
     * so an untouched sentinel proves the rejection happened AT the gate and
     * not downstream of a wrongly-sized allocation. */
    const uint32_t kSentinel = 0xa5a5a5a5u;
    clip.setVidfFrameNumber(kSentinel);

    std::vector<uint16_t> frame(
        static_cast<std::size_t>(kSyntheticWidth) * kSyntheticHeight,
        static_cast<uint16_t>(0));
    ASSERT_NE(0, getMlvRawFrameUint16(clip.video(), 0, frame.data()));
    ASSERT_EQ(kSentinel, clip.vidfFrameNumber());
    ASSERT_EQ(0, ojphStubDecoderNewCount());

    /* Positive control: an encoded frame larger than the packed RAW frame but
     * inside the ceiling must still be admitted. This is the half that fails if
     * the JPEG2000 class stops contributing to compressed_input - the
     * allocation falls back to the packed size and real frames are refused. */
    const uint32_t admitted = 200u;
    ASSERT_TRUE(admitted > kSyntheticPackedSize);
    ASSERT_TRUE(admitted <= kSyntheticEncodedCeiling);
    const uint32_t okOffsets[4] = {36u, 77u, 118u, 159u};
    const uint32_t okSizes[4] = {41u, 41u, 41u, 41u};
    const QString admittedPath = temporary.filePath("jpeg2k-admitted-frame.testclip");
    ASSERT_TRUE(writeSyntheticClip(
        admittedPath,
        syntheticJpeg2kClip(syntheticJpeg2kPayload(admitted, okOffsets, okSizes))));

    SyntheticClip admittedClip(admittedPath, MLV_OPEN_PREVIEW);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), admittedClip.err());
    ASSERT_EQ(admitted, admittedClip.indexedFrameSize(0));
    ojphStubReset(plan);
    std::fill(frame.begin(), frame.end(), static_cast<uint16_t>(0));
#ifdef ENABLE_JPEG2K
    ASSERT_EQ(0, getMlvRawFrameUint16(admittedClip.video(), 0, frame.data()));
    ASSERT_EQ(4, ojphStubDecoderNewCount());
    for (std::size_t i = 0; i < frame.size(); ++i)
        ASSERT_EQ(static_cast<uint16_t>(1234), frame[i]);
#else
    /* Without the codec the frame still cannot be produced, but the capacity
     * gate must not be what refused it: the VIDF header is reached either way. */
    admittedClip.setVidfFrameNumber(kSentinel);
    ASSERT_NE(0, getMlvRawFrameUint16(admittedClip.video(), 0, frame.data()));
    ASSERT_NE(kSentinel, admittedClip.vidfFrameNumber());
#endif
}

/* Item 2(c): the file-controlled channel table must be validated against the
 * bytes actually read before any of it is handed to a decoder. */
TEST(UpstreamSyncHardening, Jpeg2000ChannelTableIsRejectedBeforeAnyDecode)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());

    const uint32_t frameSize = 200u;
    const OjphStubPlan plan = ojphStubQuarterFramePlan(
        static_cast<uint32_t>(kSyntheticWidth / 2),
        static_cast<uint32_t>(kSyntheticHeight / 2));

    auto rejects = [&](const char * name,
                       const uint32_t offsets[4],
                       const uint32_t sizes[4]) {
        const QString path = temporary.filePath(QString::fromLatin1(name));
        ASSERT_TRUE(writeSyntheticClip(
            path,
            syntheticJpeg2kClip(syntheticJpeg2kPayload(frameSize, offsets, sizes))));
        SyntheticClip clip(path, MLV_OPEN_PREVIEW);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        ojphStubReset(plan);
        std::vector<uint16_t> frame(
            static_cast<std::size_t>(kSyntheticWidth) * kSyntheticHeight,
            static_cast<uint16_t>(7));
        ASSERT_NE(0, getMlvRawFrameUint16(clip.video(), 0, frame.data()));
        /* Nothing was decoded, so no pointer derived from the hostile table was
         * ever dereferenced. */
        ASSERT_EQ(0, ojphStubDecoderNewCount());
        ASSERT_EQ(0, ojphStubProbeCount());
        ASSERT_EQ(0, ojphStubDecodeCount());
    };

    /* A channel that starts inside the frame but runs past the bytes read. */
    {
        const uint32_t offsets[4] = {36u, 77u, 118u, 180u};
        const uint32_t sizes[4] = {41u, 41u, 41u, 41u};
        rejects("jpeg2k-channel-past-frame.testclip", offsets, sizes);
    }
    /* A channel that starts past the end of the frame entirely. */
    {
        const uint32_t offsets[4] = {36u, 77u, 118u, frameSize + 1u};
        const uint32_t sizes[4] = {41u, 41u, 41u, 1u};
        rejects("jpeg2k-channel-offset-past-frame.testclip", offsets, sizes);
    }
    /* Offset/size arithmetic must not wrap into an in-range answer. */
    {
        const uint32_t offsets[4] = {36u, 77u, 118u, 0xffffffffu};
        const uint32_t sizes[4] = {41u, 41u, 41u, 41u};
        rejects("jpeg2k-channel-offset-wrap.testclip", offsets, sizes);
    }
    {
        const uint32_t offsets[4] = {36u, 77u, 118u, 159u};
        const uint32_t sizes[4] = {41u, 41u, 41u, 0xffffffffu};
        rejects("jpeg2k-channel-size-wrap.testclip", offsets, sizes);
    }
    /* A channel that starts inside the fixed header that describes it. */
    {
        const uint32_t offsets[4] = {12u, 77u, 118u, 159u};
        const uint32_t sizes[4] = {41u, 41u, 41u, 41u};
        rejects("jpeg2k-channel-inside-header.testclip", offsets, sizes);
    }
    /* An empty channel cannot fill its quarter of the frame. */
    {
        const uint32_t offsets[4] = {36u, 77u, 118u, 159u};
        const uint32_t sizes[4] = {41u, 0u, 41u, 41u};
        rejects("jpeg2k-channel-empty.testclip", offsets, sizes);
    }

#ifdef ENABLE_JPEG2K
    /* Control: the same clip shape with an in-bounds table does reach the
     * decoder, so the counters above measure rejection rather than a path that
     * never decodes anything. */
    {
        const uint32_t offsets[4] = {36u, 77u, 118u, 159u};
        const uint32_t sizes[4] = {41u, 41u, 41u, 41u};
        const QString path = temporary.filePath("jpeg2k-channel-valid.testclip");
        ASSERT_TRUE(writeSyntheticClip(
            path,
            syntheticJpeg2kClip(syntheticJpeg2kPayload(frameSize, offsets, sizes))));
        SyntheticClip clip(path, MLV_OPEN_PREVIEW);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        ojphStubReset(plan);
        std::vector<uint16_t> frame(
            static_cast<std::size_t>(kSyntheticWidth) * kSyntheticHeight,
            static_cast<uint16_t>(7));
        ASSERT_EQ(0, getMlvRawFrameUint16(clip.video(), 0, frame.data()));
        ASSERT_EQ(4, ojphStubDecoderNewCount());
        ASSERT_EQ(4, ojphStubDecodeCount());
    }

    /* An unsupported layout version is refused before the table is trusted. */
    {
        const uint32_t offsets[4] = {36u, 77u, 118u, 159u};
        const uint32_t sizes[4] = {41u, 41u, 41u, 41u};
        const QString path = temporary.filePath("jpeg2k-bad-version.testclip");
        ASSERT_TRUE(writeSyntheticClip(
            path,
            syntheticJpeg2kClip(
                syntheticJpeg2kPayload(frameSize, offsets, sizes, 2u))));
        SyntheticClip clip(path, MLV_OPEN_PREVIEW);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        ojphStubReset(plan);
        std::vector<uint16_t> frame(
            static_cast<std::size_t>(kSyntheticWidth) * kSyntheticHeight,
            static_cast<uint16_t>(7));
        ASSERT_NE(0, getMlvRawFrameUint16(clip.video(), 0, frame.data()));
        ASSERT_EQ(0, ojphStubDecoderNewCount());
    }
#endif
}

/* Item 2(d): both compressed MLV export branches must decode through the
 * codec-neutral reader. isMlvCompressed() admits JPEG2000 as well as LJ92, so
 * calling the LJ92-only dng_decompress_image() there fails (or corrupts) every
 * JPEG2000 clip. This is a SOURCE CONTRACT rather than a behavioural test; the
 * round report records why. */
TEST(UpstreamSyncHardening, CompressedExportBranchesUseTheCodecNeutralReader)
{
    const std::string source = readSourceFile(QStringLiteral("src/mlv/video_mlv.c"));
    ASSERT_TRUE(source.size() > 100000u);

    /* The LJ92-only decompressor must not be reachable from this file at all. */
    ASSERT_TRUE(source.find("dng_decompress_image") == std::string::npos);

    const std::string decompressAnchor =
        "(export_mode == MLV_DECOMPRESS) && isMlvCompressed(video)";
    const std::size_t decompressAt = source.find(decompressAnchor);
    ASSERT_TRUE(decompressAt != std::string::npos);
    ASSERT_TRUE(source.find(decompressAnchor, decompressAt + 1) == std::string::npos);
    const std::string decompressBranch = source.substr(decompressAt, 2400);
    ASSERT_TRUE(decompressBranch.find(
        "getMlvRawFrameUint16(video, frame_index, frame_buf_unpacked)")
        != std::string::npos);

    const std::string averagedAnchor = "else if(export_mode == MLV_AVERAGED_FRAME)";
    const std::size_t averagedAt = source.find(averagedAnchor);
    ASSERT_TRUE(averagedAt != std::string::npos);
    ASSERT_TRUE(source.find(averagedAnchor, averagedAt + 1) == std::string::npos);
    /* The averaged branch decompresses inside its isMlvCompressed() arm. */
    const std::string averagedBranch = source.substr(averagedAt, 1600);
    ASSERT_TRUE(averagedBranch.find("isMlvCompressed(video)") != std::string::npos);
    ASSERT_TRUE(averagedBranch.find(
        "getMlvRawFrameUint16(video, frame_index, frame_buf_unpacked)")
        != std::string::npos);

    /* Both arms belong to the same export loop, ahead of its pass-through
     * fallback, so neither match can have come from another export mode. */
    ASSERT_TRUE(averagedAt < decompressAt);
}

/* CLIP-RECOVERY-ZERO-BYTE-AND-DUALISO-1: a recording that spans several files, one or more of them empty (a copy that
 * stopped). The reader looks for companion files only beside a main file with the real type, so sequenceFilePath()
 * builds those types from single characters; no other line of this file may name one. */
namespace {

const int kMainFile = -1;
const uint32_t kFramesPerFile = 2u;
const uint64_t kFramePeriodUs = 40000u;   /* 25 frames per second, as syntheticMlviBlock() says */

/* `file` is kMainFile, or the number of a companion file: 0, 1, ... */
QString sequenceFilePath(const QTemporaryDir & dir, int file)
{
    const QChar first('M');
    const QChar second = file == kMainFile ? QChar('L') : QChar('0' + file / 10);
    const QChar third = file == kMainFile ? QChar('V') : QChar('0' + file % 10);
    return dir.filePath(QStringLiteral("take") + QChar('.') + first + second + third);
}

uint64_t sequenceFrameTime(uint32_t frame)
{
    return 2000u + kFramePeriodUs * frame;
}

/* The bytes of one file of the recording: two frames each, numbered on through the files. */
QByteArray sequenceFileBytes(int file)
{
    QByteArray bytes = syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, kFramesPerFile);
    if (file == kMainFile)
    {
        bytes.append(syntheticRawiBlock(static_cast<uint16_t>(kSyntheticWidth),
                                        static_cast<uint16_t>(kSyntheticHeight),
                                        kSyntheticBitdepth));
    }
    const uint32_t firstFrame = static_cast<uint32_t>(file + 1) * kFramesPerFile;
    for (uint32_t frame = firstFrame; frame < firstFrame + kFramesPerFile; ++frame)
    {
        bytes.append(syntheticVidfBlock(
            QByteArray(static_cast<int>(kSyntheticPackedSize), '\x00'), frame, sequenceFrameTime(frame)));
    }
    return bytes;
}

/* Writes the main file and `companions` companion files; the files named in `empty` get no bytes. */
bool writeSequence(const QTemporaryDir & dir, int companions, const std::vector<int> & empty)
{
    for (int file = kMainFile; file < companions; ++file)
    {
        const bool isEmpty = std::find(empty.begin(), empty.end(), file) != empty.end();
        if (!writeSyntheticClip(sequenceFilePath(dir, file), isEmpty ? QByteArray() : sequenceFileBytes(file)))
            return false;
    }
    return true;
}

int filesIn(const QTemporaryDir & dir)
{
    return static_cast<int>(QDir(dir.path()).entryList(QDir::Files).size());
}

/* Index entry `index` is frame `frame` of the recording, with its data, in file `file`. */
void assertIndexedFrame(const SyntheticClip & clip, std::size_t index, uint32_t frame, int file)
{
    const uint32_t number = clip.video()->video_index[index].frame_number;
    const uint64_t time = clip.video()->video_index[index].frame_time;
    const int chunk = static_cast<int>(clip.video()->video_index[index].chunk_num);
    ASSERT_EQ(frame, number);
    ASSERT_EQ(sequenceFrameTime(frame), time);
    ASSERT_EQ(file + 1, chunk);   /* the main file is number 0 in the list */
    ASSERT_EQ(kSyntheticPackedSize, clip.indexedFrameSize(index));
}

} // namespace

TEST(UpstreamSyncHardening, EmptyLastCompanionFileKeepsEveryFrameOfTheOthers)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSequence(dir, 2, { 1 }));

    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(4, static_cast<int>(getMlvFrames(clip.video())));
    for (uint32_t frame = 0; frame < 4u; ++frame)
        assertIndexedFrame(clip, frame, frame, static_cast<int>(frame / kFramesPerFile) - 1);
    ASSERT_EQ(3, static_cast<int>(clip.video()->filenum));   /* the empty file keeps its place in the list */
}

TEST(UpstreamSyncHardening, EmptyMiddleCompanionFileKeepsLaterFramesInTheirPlace)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSequence(dir, 2, { 0 }));

    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(6, static_cast<int>(getMlvFrames(clip.video())));
    assertIndexedFrame(clip, 0, 0, kMainFile);
    assertIndexedFrame(clip, 1, 1, kMainFile);
    for (std::size_t lost = 2; lost < 4; ++lost)
    {
        const uint32_t number = clip.video()->video_index[lost].frame_number;
        ASSERT_EQ(static_cast<uint32_t>(lost), number);
        ASSERT_EQ(0u, clip.indexedFrameSize(lost));
        ASSERT_TRUE(mlvFrameIsKnownBad(clip.video(), lost) != 0);
    }
    assertIndexedFrame(clip, 4, 4, 1);
    assertIndexedFrame(clip, 5, 5, 1);
    ASSERT_EQ(2, static_cast<int>(clip.video()->index_placeholder_frames));
}

TEST(UpstreamSyncHardening, AllCompanionFilesEmptyOpensTheMainFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSequence(dir, 3, { 0, 1, 2 }));

    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(2, static_cast<int>(getMlvFrames(clip.video())));
    assertIndexedFrame(clip, 0, 0, kMainFile);
    assertIndexedFrame(clip, 1, 1, kMainFile);
}

/* Adversary pass 1, A1 and A2. A file of the recording is given by its frames, as number and time in microseconds, in disk
 * order; no frames = an empty file. */
namespace {

struct TimedFrame { uint32_t number; uint64_t time; bool hasData = true; };

bool writeFrameFiles(const QTemporaryDir & dir, const std::vector<std::vector<TimedFrame>> & files)
{
    for (std::size_t f = 0; f < files.size(); ++f)
    {
        const int file = static_cast<int>(f) - 1;   /* the main file is kMainFile */
        QByteArray bytes;
        if (file == kMainFile || !files[f].empty())
        {
            bytes = syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, static_cast<uint32_t>(files[f].size()));
            if (file == kMainFile)
            {
                bytes.append(syntheticRawiBlock(static_cast<uint16_t>(kSyntheticWidth),
                                                static_cast<uint16_t>(kSyntheticHeight), kSyntheticBitdepth));
            }
        }
        for (const TimedFrame & frame : files[f])
            bytes.append(syntheticVidfBlock(QByteArray(frame.hasData ? static_cast<int>(kSyntheticPackedSize) : 0, '\x00'),
                                            frame.number, frame.time));
        if (!writeSyntheticClip(sequenceFilePath(dir, file), bytes)) return false;
    }
    return true;
}

std::vector<TimedFrame> onTime(const std::vector<uint32_t> & numbers)
{
    std::vector<TimedFrame> frames;
    for (const uint32_t number : numbers) frames.push_back({ number, sequenceFrameTime(number), true });
    return frames;
}

/* Every index entry holds the frame of its own number: `frames` entries, of which `lost` have no data. */
void assertEveryFrameInItsPlace(const std::vector<std::vector<TimedFrame>> & files, int frames, int lost)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeFrameFiles(dir, files));
    for (const int mode : { MLV_OPEN_FULL, MLV_OPEN_MAPP })
    {
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), mode);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        ASSERT_EQ(frames, static_cast<int>(getMlvFrames(clip.video())));
        int withoutData = 0;
        for (int index = 0; index < frames; ++index)
        {
            const uint32_t number = clip.video()->video_index[index].frame_number;
            ASSERT_EQ(static_cast<uint32_t>(index), number);
            withoutData += clip.indexedFrameSize(static_cast<std::size_t>(index)) == 0 ? 1 : 0;
        }
        ASSERT_EQ(lost, withoutData);
        ASSERT_EQ(lost, static_cast<int>(clip.video()->index_placeholder_frames));
    }
}

} // namespace

/* The time between the frames around the empty file is 160000 where the frame rate says 120000. */
TEST(UpstreamSyncHardening, EmptyCompanionFileWithUnevenFrameTimesKeepsFramesInPlace)
{
    assertEveryFrameInItsPlace({ onTime({ 0, 1 }), {}, { { 4, 202000 }, { 5, 242000 } } }, 6, 2);
}

/* Frame 2 comes after frame 3 on disk, on the other side of the empty file: it does not close the gap before frame 6. */
TEST(UpstreamSyncHardening, EmptyCompanionFileBeforeAFrameOutOfOrderKeepsFramesInPlace)
{
    assertEveryFrameInItsPlace({ onTime({ 0, 1, 3 }), {}, onTime({ 2, 6, 7 }) }, 8, 2);
}

/* Both gaps span the lost frames 3 and 4; each gets one placeholder. */
TEST(UpstreamSyncHardening, TwoEmptyCompanionFilesFillEachLostFrameOnce)
{
    assertEveryFrameInItsPlace({ onTime({ 0, 1 }), {}, onTime({ 5, 2 }), {}, onTime({ 6, 7 }) }, 8, 2);
}

/* Adversary pass 2, A1: the lost frame 2 lies below the highest frame of the main file. */
TEST(UpstreamSyncHardening, EmptyCompanionFileKeepsThePlaceOfALostFrameBelowTheHighest)
{
    assertEveryFrameInItsPlace({ onTime({ 0, 1, 3 }), {}, onTime({ 4, 5 }) }, 6, 1);
}

/* Pass 2, A2: frame 2 comes late, after the even times of the lost frames 3 and 4; they must still come after it. */
TEST(UpstreamSyncHardening, PlaceholdersAfterAnEmptyCompanionFileComeAfterALateFrame)
{
    assertEveryFrameInItsPlace({ onTime({ 0, 1 }), {}, { { 5, 202000 }, { 2, 180000 }, { 6, 242000 } } }, 7, 2);
}

/* Pass 2, A3: damage in the file after the empty one does not bring the check of the times back. */
TEST(UpstreamSyncHardening, DamageAfterAnEmptyCompanionFileKeepsFramesInPlace)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeFrameFiles(dir, { onTime({ 0, 1 }), {}, onTime({ 2 }), { { 4, 202000 }, { 5, 242000 } } }));
    ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, 1), syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, 0) + QByteArray(1, '\x00')));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(6, static_cast<int>(getMlvFrames(clip.video())));
    ASSERT_EQ(1, static_cast<int>(clip.video()->index_damage_regions));
    for (uint32_t index = 0; index < 6u; ++index)
    {
        const uint32_t number = clip.video()->video_index[index].frame_number;
        ASSERT_EQ(index, number);
    }
}

/* Pass 2, A6: frame 2 is there but holds no data. It keeps its own entry, and no placeholder is counted for it. */
TEST(UpstreamSyncHardening, FrameWithoutDataAfterAnEmptyCompanionFileIsNotCountedAsAPlaceholder)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeFrameFiles(dir, { onTime({ 0, 1 }), {}, onTime({ 3 }) }));
    const QByteArray payload(static_cast<int>(kSyntheticPackedSize), '\x00');
    ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, 1),
                                   syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, 3)
                                       + syntheticVidfBlock(payload, 3, sequenceFrameTime(3))
                                       + syntheticVidfBlock(QByteArray(), 2, sequenceFrameTime(2))
                                       + syntheticVidfBlock(payload, 4, sequenceFrameTime(4))));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(5, static_cast<int>(getMlvFrames(clip.video())));
    int withoutData = 0;
    for (std::size_t index = 0; index < 5u; ++index)
    {
        const uint32_t number = clip.video()->video_index[index].frame_number;
        ASSERT_EQ(static_cast<uint32_t>(index), number);
        withoutData += clip.indexedFrameSize(index) == 0 ? 1 : 0;
    }
    ASSERT_EQ(1, withoutData);
    ASSERT_EQ(2, static_cast<int>(clip.video()->video_index[2].chunk_num));   /* the frame's own entry, from its own file */
    ASSERT_EQ(0, static_cast<int>(clip.video()->index_placeholder_frames));
}

/* Pass 2, A4: 48000 Hz mono, 40 ms of sound in each block. The sound of frame 1 is lost with its file: silence takes its
 * place, so the sound of frame 2 starts at sample 3840 and not at 1920. */
TEST(UpstreamSyncHardening, SoundAfterAnEmptyCompanionFileStaysWithItsFrame)
{
    const auto wavi = [] {
        mlv_wavi_hdr_t header;
        std::memset(&header, 0, sizeof header);
        std::memcpy(header.blockType, "WAVI", 4);
        header.blockSize = static_cast<uint32_t>(sizeof header);
        header.timestamp = 1100;
        header.format = 1;
        header.channels = 1;
        header.samplingRate = 48000;
        header.bytesPerSecond = 96000;
        header.blockAlign = 2;
        header.bitsPerSample = 16;
        return QByteArray(reinterpret_cast<const char *>(&header), sizeof header);
    };
    const auto audf = [](uint32_t number, uint64_t time, int16_t value) {
        const std::vector<int16_t> samples(1920, value);
        mlv_audf_hdr_t header;
        std::memset(&header, 0, sizeof header);
        std::memcpy(header.blockType, "AUDF", 4);
        header.blockSize = static_cast<uint32_t>(sizeof header + samples.size() * sizeof(samples[0]));
        header.timestamp = time;
        header.frameNumber = number;
        return QByteArray(reinterpret_cast<const char *>(&header), sizeof header)
            + QByteArray(reinterpret_cast<const char *>(samples.data()), static_cast<int>(samples.size() * sizeof(samples[0])));
    };
    const auto withSound = [](QByteArray block) {
        const uint16_t wav = 1;   /* audioClass of the file header */
        std::memcpy(block.data() + offsetof(mlv_file_hdr_t, audioClass), &wav, sizeof wav);
        return block;
    };
    const QByteArray payload(static_cast<int>(kSyntheticPackedSize), '\x00');
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, kMainFile),
                                   withSound(syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, 1))
                                       + syntheticRawiBlock(static_cast<uint16_t>(kSyntheticWidth),
                                                            static_cast<uint16_t>(kSyntheticHeight), kSyntheticBitdepth)
                                       + wavi() + syntheticVidfBlock(payload, 0, 2000) + audf(0, 2000, 1000)));
    ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, 0), QByteArray()));
    ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, 1),
                                   withSound(syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, 1))
                                       + syntheticVidfBlock(payload, 2, 82000) + audf(2, 82000, 2000)));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(3, static_cast<int>(getMlvFrames(clip.video())));
    ASSERT_TRUE(clip.video()->audio_data != nullptr);
    ASSERT_TRUE(clip.video()->audio_size >= 5760u * sizeof(int16_t));
    const auto sampleAt = [&clip](std::size_t position) {
        int16_t value = 0;
        std::memcpy(&value, reinterpret_cast<const char *>(clip.video()->audio_data) + position * sizeof value, sizeof value);
        return static_cast<int>(value);
    };
    ASSERT_EQ(1000, sampleAt(0));
    ASSERT_EQ(1000, sampleAt(1919));
    ASSERT_EQ(0, sampleAt(1920));
    ASSERT_EQ(0, sampleAt(3839));
    ASSERT_EQ(2000, sampleAt(3840));
    ASSERT_EQ(2000, sampleAt(5759));
}

/* Adversary pass 1, A3: a preview open has one frame, and that one must be a picture. */
TEST(UpstreamSyncHardening, PreviewOpenPastAnEmptyCompanionFileShowsAFrameWithData)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeFrameFiles(dir, { {}, {}, onTime({ 1 }) }));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_PREVIEW);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(kSyntheticPackedSize, clip.indexedFrameSize(0));
    ASSERT_EQ(1, static_cast<int>(getMlvFrames(clip.video())));
}

/* A saved index of the short clip would be used again after the user has finished the copy. */
TEST(UpstreamSyncHardening, EmptyCompanionFileSavesNoShortIndex)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSequence(dir, 2, { 1 }));
    {
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_MAPP);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        ASSERT_EQ(4, static_cast<int>(getMlvFrames(clip.video())));
    }
    const int filesAfterTheShortOpen = filesIn(dir);

    ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, 1), sequenceFileBytes(1)));
    SyntheticClip finished(sequenceFilePath(dir, kMainFile), MLV_OPEN_MAPP);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), finished.err());
    ASSERT_EQ(6, static_cast<int>(getMlvFrames(finished.video())));
    ASSERT_EQ(3, filesAfterTheShortOpen);   /* the recording's own files and nothing else */
}

TEST(UpstreamSyncHardening, EmptyMainFileIsStillRefused)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSequence(dir, 1, { kMainFile }));
    for (const int mode : { MLV_OPEN_FULL, MLV_OPEN_MAPP, MLV_OPEN_PREVIEW })
    {
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), mode);
        ASSERT_EQ(static_cast<int>(MLV_ERR_INVALID), clip.err());
        ASSERT_TRUE(std::string(clip.message()).find("Zero byte size file") != std::string::npos);
    }
    ASSERT_EQ(2, filesIn(dir));
}

TEST(UpstreamSyncHardening, PreviewOpenWorksWithAnEmptyCompanionFile)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSequence(dir, 2, { 0 }));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_PREVIEW);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(1, static_cast<int>(getMlvFrames(clip.video())));
    assertIndexedFrame(clip, 0, 0, kMainFile);
}

TEST(UpstreamSyncHardening, HealthyCompanionFilesStillSaveTheIndexAndOpenFromIt)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSequence(dir, 2, {}));
    {
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_MAPP);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        ASSERT_EQ(6, static_cast<int>(getMlvFrames(clip.video())));
    }
    ASSERT_EQ(4, filesIn(dir));   /* three files of the recording and the saved index */

    /* The last file now holds only zeros, at its old size: reading its blocks again would refuse the clip, so a clip
     * that opens with all frames was opened from the saved index. */
    ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, 1), QByteArray(sequenceFileBytes(1).size(), '\x00')));
    SyntheticClip again(sequenceFilePath(dir, kMainFile), MLV_OPEN_MAPP);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), again.err());
    ASSERT_EQ(6, static_cast<int>(getMlvFrames(again.video())));
    for (uint32_t frame = 0; frame < 6u; ++frame)
        assertIndexedFrame(again, frame, frame, static_cast<int>(frame / kFramesPerFile) - 1);
}

/* The open counts the empty companion files, for the messages to the user. */
TEST(UpstreamSyncHardening, EmptyCompanionFilesAreCounted)
{
    struct Row { int companions; std::vector<int> empty; uint32_t count; };
    const std::vector<Row> rows = { { 2, { 1 }, 1u }, { 2, { 0 }, 1u }, { 3, { 0, 1, 2 }, 3u }, { 2, {}, 0u } };
    for (const Row & row : rows)
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeSequence(dir, row.companions, row.empty));
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        const uint32_t counted = clip.video()->index_empty_chunks;
        ASSERT_EQ(row.count, counted);
    }
}

/* Round r2, B: one decision after the walk. Every number missing below the highest frame after the first empty file gets a
 * placeholder, in whatever order the frames lie on disk. */
TEST(UpstreamSyncHardening, EmptyCompanionFileBeforeFramesOutOfOrderKeepsEveryPlace)
{
    assertEveryFrameInItsPlace({ onTime({ 0, 1 }), {}, onTime({ 2, 4, 5 }) }, 6, 1);
}

TEST(UpstreamSyncHardening, LostFrameKeepsItsPlaceWhenOnlyALowerFrameFollowsTheEmptyFile)
{
    assertEveryFrameInItsPlace({ onTime({ 0, 1, 4 }), {}, onTime({ 3 }) }, 5, 1);
}

TEST(UpstreamSyncHardening, SecondLostFrameAfterTheEmptyFileKeepsItsPlace)
{
    assertEveryFrameInItsPlace({ onTime({ 0, 1 }), {}, onTime({ 4, 5, 7 }) }, 8, 3);
}

namespace {

/* The frame numbers of the clip in index order; `placeholders` receives the count that the open reports. */
std::vector<uint32_t> indexedNumbers(const SyntheticClip & clip, int * placeholders = nullptr)
{
    std::vector<uint32_t> numbers;
    for (uint64_t index = 0; index < clip.video()->frames; ++index)
    {
        const uint32_t number = clip.video()->video_index[index].frame_number;
        numbers.push_back(number);
    }
    if (placeholders) *placeholders = static_cast<int>(clip.video()->index_placeholder_frames);
    return numbers;
}

std::string listed(const std::vector<uint32_t> & numbers)
{
    std::string text;
    for (const uint32_t number : numbers) text += std::to_string(number) + " ";
    return text;
}

} // namespace

/* A limit, not a wish: a hole with no higher frame behind an empty file stays unfilled. */
TEST(UpstreamSyncHardening, HoleWithNoHigherFrameAfterTheEmptyFileStaysUnfilled)
{
    struct Row { std::vector<std::vector<TimedFrame>> files; std::vector<uint32_t> index; };
    const std::vector<Row> rows = { { { onTime({ 0, 2, 4 }), {} }, { 0, 2, 4 } },
                                    { { onTime({ 0, 1, 3, 5 }), {}, onTime({ 2 }) }, { 0, 1, 2, 3, 5 } } };
    for (const Row & row : rows)
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeFrameFiles(dir, row.files));
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        ASSERT_EQ(listed(row.index), listed(indexedNumbers(clip)));
    }
}

/* B and C against an oracle in set arithmetic: made-up recordings with lost frames, frames without data, neighbours swapped on
 * disk (also over a file boundary) and up to two empty companion files. */
TEST(UpstreamSyncHardening, GeneratedRecordingsGetExactlyThePlaceholdersTheRuleNames)
{
    const CopiedProcessingObjects quick;
    std::mt19937 random(20261227u);
    int with_empty = 0;
    int with_placeholders = 0;
    for (int round = 0; round < 40; ++round)
    {
        std::vector<TimedFrame> frames;
        const uint32_t count = 3u + random() % 12u;
        for (uint32_t number = 0; number < count; ++number)
        {
            if (random() % 6u != 0u) frames.push_back({ number, sequenceFrameTime(number), random() % 8u != 0u });
        }
        for (std::size_t f = 0; f + 1u < frames.size(); ++f)
            if (random() % 4u == 0u) std::swap(frames[f], frames[f + 1u]);
        std::vector<std::vector<TimedFrame>> files(1);
        for (const TimedFrame & frame : frames)
        {
            if (random() % 3u == 0u) files.emplace_back();
            files.back().push_back(frame);
        }
        if (files.size() > 1u)
            for (int e = static_cast<int>(random() % 3u); e > 0; --e) files[1u + random() % (files.size() - 1u)].clear();

        std::size_t first_empty = files.size();
        std::set<uint32_t> held;
        std::set<uint32_t> after;
        bool before = false;
        for (std::size_t file = 0; file < files.size(); ++file)
        {
            if (file > 0 && files[file].empty() && first_empty == files.size()) first_empty = file;
            for (const TimedFrame & frame : files[file])
            {
                held.insert(frame.number);
                if (file > first_empty) after.insert(frame.number); else before = true;
            }
        }
        if (held.empty()) continue;
        std::set<uint32_t> expected = held;
        if (!after.empty())
            for (uint32_t number = before ? *held.begin() : 0u; number < *after.rbegin(); ++number) expected.insert(number);
        with_empty += first_empty < files.size() ? 1 : 0;
        with_placeholders += expected.size() > held.size() ? 1 : 0;

        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeFrameFiles(dir, files));
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        int placeholders = -1;
        const std::string actual = listed(indexedNumbers(clip, &placeholders));
        const std::string wanted = listed(std::vector<uint32_t>(expected.begin(), expected.end()));
        if (actual != wanted)
        {
            std::string disk;
            for (const auto & file : files)
            {
                std::vector<uint32_t> numbers;
                for (const TimedFrame & frame : file) numbers.push_back(frame.number);
                disk += "{ " + listed(numbers) + "} ";
            }
            std::fprintf(stderr, "round %d on disk %s\n", round, disk.c_str());
        }
        ASSERT_EQ(wanted, actual);
        ASSERT_EQ(static_cast<int>(expected.size() - held.size()), placeholders);
    }
    std::fprintf(stderr, "recordings with an empty file: %d, with placeholders: %d\n", with_empty, with_placeholders);
    ASSERT_TRUE(with_empty > 8);
    ASSERT_TRUE(with_placeholders > 3);
}

/* C. No file of these clips is empty, so the open gives the index that it gave before this PR. */
namespace {

const QByteArray kDamage(40, '\xff');   /* no block: the walk goes on at the next VIDF */

QByteArray numberedFrame(uint32_t number, bool hasData = true)
{
    return syntheticVidfBlock(hasData ? QByteArray(static_cast<int>(kSyntheticPackedSize), '\x00') : QByteArray(), number,
                              sequenceFrameTime(number));
}

bool writeDamagedClip(const QTemporaryDir & dir, const QByteArray & blocks)
{
    return writeSyntheticClip(sequenceFilePath(dir, kMainFile),
                              syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, 1)
                                  + syntheticRawiBlock(static_cast<uint16_t>(kSyntheticWidth),
                                                       static_cast<uint16_t>(kSyntheticHeight), kSyntheticBitdepth) + blocks);
}

} // namespace

TEST(UpstreamSyncHardening, DamagedClipWithoutAnEmptyFileKeepsBothFramesWithoutData)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeDamagedClip(dir, numberedFrame(0) + numberedFrame(1) + kDamage + numberedFrame(3)
                                          + numberedFrame(4, false) + numberedFrame(4, false)));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    int placeholders = -1;
    ASSERT_EQ(std::string("0 1 2 3 4 4 "), listed(indexedNumbers(clip, &placeholders)));
    ASSERT_EQ(1, placeholders);
}

TEST(UpstreamSyncHardening, DamagedClipWithoutAnEmptyFileKeepsItsPlaceholdersOfTwoGaps)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeDamagedClip(dir, numberedFrame(0) + numberedFrame(1) + kDamage + numberedFrame(5) + numberedFrame(2)
                                          + kDamage + numberedFrame(6)));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(std::string("0 1 2 3 3 4 4 5 6 "), listed(indexedNumbers(clip)));
}

TEST(UpstreamSyncHardening, DamagedClipWithoutAnEmptyFileKeepsItsPreview)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeDamagedClip(dir, kDamage + numberedFrame(2)));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_PREVIEW);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(std::string("0 1 2 "), listed(indexedNumbers(clip)));
}

/* D. Steps are comparisons of the sort by time. n log2 n is the work of a merge sort. */
namespace {

uint64_t sortStepLimit(uint64_t entries)
{
    uint64_t rounds = 1;
    while ((uint64_t(1) << rounds) < entries) ++rounds;
    return entries * (rounds + 1u);
}

} // namespace

TEST(UpstreamSyncHardening, OneDamagedFrameNumberDoesNotMakeTheIndexSortQuadratic)
{
    /* The largest gap that is filled: once with a frame that is late in time order and once with one far too early. */
    const std::vector<std::vector<std::vector<TimedFrame>>> clips = {
        { { { 0, 2000 }, { 1, 42000 } }, {}, { { 65538, 202000 }, { 2, 82000 } } },
        { { { 0, 2000 }, { 1, 42000 } }, {}, { { 65538, 202000 }, { 65539, 10000 } } } };
    for (const auto & files : clips)
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeFrameFiles(dir, files));
        mlvTakeFrameIndexSortStepsForTesting();
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        const uint64_t steps = mlvTakeFrameIndexSortStepsForTesting();
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        const uint64_t frames = clip.video()->frames;
        std::fprintf(stderr, "frames=%llu steps=%llu limit=%llu\n", static_cast<unsigned long long>(frames),
                     static_cast<unsigned long long>(steps), static_cast<unsigned long long>(sortStepLimit(frames)));
        ASSERT_TRUE(frames > 65536u);   /* the gap was filled */
        ASSERT_TRUE(steps <= sortStepLimit(frames));
        for (uint64_t f = 1; f < frames; ++f)
            if (clip.video()->video_index[f - 1u].frame_time > clip.video()->video_index[f].frame_time) ASSERT_TRUE(false);
    }
}

TEST(UpstreamSyncHardening, IndexSortKeepsTheOrderOfEqualTimesInBoundedSteps)
{
    std::mt19937 random(4u);
    for (const int shape : { 0, 1, 2, 3, 4, 5 })
    {
        uint64_t previous = 0;
        for (const uint32_t entries : { 0u, 1u, 2u, 3u, 5u, 17u, 1000u, 2000u, 4000u })
        {
            std::vector<frame_index_t> index(entries);
            for (uint32_t e = 0; e < entries; ++e)
            {
                std::memset(&index[e], 0, sizeof index[e]);
                index[e].frame_number = e;   /* the order before the sort */
                index[e].frame_time = shape == 0 ? e                                  /* in order */
                    : shape == 1 ? entries - e                                        /* backwards */
                    : shape == 2 ? random() % (entries / 4u + 1u)                     /* many equal times */
                    : shape == 3 ? (e + 1u == entries ? 0u : e + 1u)                  /* the last one belongs to the front */
                    : shape == 4 ? (e == 0 ? entries : e)                             /* the first one belongs to the end */
                    : 7u;                                                             /* all equal */
            }
            std::vector<frame_index_t> expected = index;
            std::stable_sort(expected.begin(), expected.end(), [](const frame_index_t & a, const frame_index_t & b) {
                return a.frame_time < b.frame_time;
            });
            mlvTakeFrameIndexSortStepsForTesting();
            mlvFrameIndexSortForTesting(index.data(), entries);
            const uint64_t steps = mlvTakeFrameIndexSortStepsForTesting();
            for (uint32_t e = 0; e < entries; ++e)
            {
                const uint32_t wanted = expected[e].frame_number;
                const uint32_t actual = index[e].frame_number;
                if (wanted != actual) ASSERT_EQ(wanted, actual);
            }
            if (steps > sortStepLimit(entries))
                std::fprintf(stderr, "shape=%d entries=%u steps=%llu\n", shape, entries, static_cast<unsigned long long>(steps));
            ASSERT_TRUE(steps <= sortStepLimit(entries));
            if (entries > 1000u) ASSERT_TRUE(steps <= previous * 5u / 2u);   /* twice the entries: far below 4 times the steps */
            previous = steps;
        }
    }
}

/* E, F and G. One file of a recording with sound: each part is a frame, with its sound block at the same time. */
namespace {

struct SoundFormat { uint16_t channels; uint16_t bits; uint32_t rate; };
struct SoundPart
{
    uint32_t number;
    uint64_t time;
    QByteArray sound;
    bool hasFrame = true;
    bool damageBefore = false;
    bool retagged = false;   /* the type of the frame's block is damaged */
    bool hasData = true;
};

QByteArray soundOf(int16_t value, int samples)
{
    const std::vector<int16_t> data(static_cast<std::size_t>(samples), value);
    return QByteArray(reinterpret_cast<const char *>(data.data()), samples * static_cast<int>(sizeof data[0]));
}

bool writeSoundFiles(const QTemporaryDir & dir, const SoundFormat & format, const std::vector<std::vector<SoundPart>> & files,
                     uint32_t fpsNom = 25000, uint32_t fpsDenom = 1000)
{
    for (std::size_t f = 0; f < files.size(); ++f)
    {
        const int file = static_cast<int>(f) - 1;
        QByteArray bytes;
        if (file == kMainFile || !files[f].empty())
        {
            bytes = syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, static_cast<uint32_t>(files[f].size()));
            const uint16_t wav = 1;   /* audioClass of the file header */
            std::memcpy(bytes.data() + offsetof(mlv_file_hdr_t, audioClass), &wav, sizeof wav);
            std::memcpy(bytes.data() + offsetof(mlv_file_hdr_t, sourceFpsNom), &fpsNom, sizeof fpsNom);
            std::memcpy(bytes.data() + offsetof(mlv_file_hdr_t, sourceFpsDenom), &fpsDenom, sizeof fpsDenom);
        }
        if (file == kMainFile)
        {
            mlv_wavi_hdr_t wavi;
            std::memset(&wavi, 0, sizeof wavi);
            std::memcpy(wavi.blockType, "WAVI", 4);
            wavi.blockSize = static_cast<uint32_t>(sizeof wavi);
            wavi.timestamp = 1100;
            wavi.format = 1;
            wavi.channels = format.channels;
            wavi.samplingRate = format.rate;
            wavi.blockAlign = static_cast<uint16_t>(format.channels * format.bits / 8);
            wavi.bytesPerSecond = format.rate * wavi.blockAlign;
            wavi.bitsPerSample = format.bits;
            bytes += syntheticRawiBlock(static_cast<uint16_t>(kSyntheticWidth), static_cast<uint16_t>(kSyntheticHeight),
                                        kSyntheticBitdepth);
            bytes += QByteArray(reinterpret_cast<const char *>(&wavi), sizeof wavi);
        }
        for (const SoundPart & part : files[f])
        {
            if (part.damageBefore) bytes += kDamage;
            if (part.hasFrame)
            {
                QByteArray block = syntheticVidfBlock(QByteArray(part.hasData ? static_cast<int>(kSyntheticPackedSize) : 0, '\x00'),
                                                      part.number, part.time);
                if (part.retagged) block.replace(0, 4, "VIDX");
                bytes += block;
            }
            if (part.sound.isEmpty()) continue;
            mlv_audf_hdr_t audf;
            std::memset(&audf, 0, sizeof audf);
            std::memcpy(audf.blockType, "AUDF", 4);
            audf.blockSize = static_cast<uint32_t>(sizeof audf) + static_cast<uint32_t>(part.sound.size());
            audf.timestamp = part.time;
            audf.frameNumber = part.number;
            bytes += QByteArray(reinterpret_cast<const char *>(&audf), sizeof audf) + part.sound;
        }
        if (!writeSyntheticClip(sequenceFilePath(dir, file), bytes)) return false;
    }
    return true;
}

/* The usable sound of the clip. */
QByteArray loadedSound(const SyntheticClip & clip)
{
    if (!clip.video()->audio_data) return QByteArray();
    return QByteArray(reinterpret_cast<const char *>(clip.video()->audio_data), static_cast<int>(clip.video()->audio_size));
}

/* The sound of the WAV file that the export writes from frame `cutIn` (1 = the first) to the last frame. */
QByteArray exportedSound(const SyntheticClip & clip, const QTemporaryDir & dir, uint32_t cutIn)
{
    const QString path = dir.filePath(QStringLiteral("cut.wav"));
    QFile::remove(path);
    QByteArray name = QFile::encodeName(path);
    writeMlvAudioToWaveCut(clip.video(), name.data(), cutIn, static_cast<uint32_t>(getMlvFrames(clip.video())));
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return QByteArray();
    const QByteArray wave = file.readAll();
    const auto data = wave.indexOf("data", wave.indexOf("fmt "));
    return data < 0 ? QByteArray() : wave.mid(data + 8);
}

const SoundFormat kMono16 = { 1, 16, 48000 };   /* 1920 samples a frame at 25 frames per second */

} // namespace

TEST(UpstreamSyncHardening, SilenceOfUnsigned8BitSoundIsItsMiddleValue)
{
    /* Frame 1 is lost with its file. */
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSoundFiles(dir, { 1, 8, 48000 }, { { { 0, 2000, QByteArray(1920, '\x90') } }, {},
                                                        { { 2, 82000, QByteArray(1920, '\xa0') } } }));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    const QByteArray sound = loadedSound(clip);
    ASSERT_TRUE(sound.size() >= 5760);
    ASSERT_TRUE(sound.mid(0, 1920) == QByteArray(1920, '\x90'));
    ASSERT_EQ(0x80, static_cast<int>(static_cast<unsigned char>(sound[1920])));
    ASSERT_TRUE(sound.mid(1920, 1920) == QByteArray(1920, '\x80'));
    ASSERT_TRUE(sound.mid(3840, 1920) == QByteArray(1920, '\xa0'));
    ASSERT_TRUE(sound.mid(5760) == QByteArray(sound.size() - 5760, '\x80'));   /* the rest of the last block */
}

TEST(UpstreamSyncHardening, SoundAfterAnEmptyFileStaysWithItsFrameWhenTheFrameTimesAreUneven)
{
    /* Frame 2 comes 120 ms after frame 0, not 80 ms: its place in the clip is still the third. */
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSoundFiles(dir, kMono16, { { { 0, 2000, soundOf(1000, 1920) } }, {}, { { 2, 122000, soundOf(2000, 1920) } },
                                                {}, { { 4, 302000, soundOf(3000, 1920) } } }));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(5, static_cast<int>(getMlvFrames(clip.video())));
    const QByteArray sound = loadedSound(clip);
    ASSERT_TRUE(sound.size() >= 5 * 3840);
    for (int frame = 0; frame < 5; ++frame)
    {
        const int16_t value = static_cast<int16_t>(frame % 2 ? 0 : 1000 + 500 * frame);
        if (sound.mid(frame * 3840, 3840) != soundOf(value, 1920)) std::fprintf(stderr, "the sound of frame %d is wrong\n", frame);
        ASSERT_TRUE(sound.mid(frame * 3840, 3840) == soundOf(value, 1920));
    }
}

TEST(UpstreamSyncHardening, FirstSoundAfterAnEmptyFileStaysWithItsFrameWhenTheFrameTimesAreUneven)
{
    /* No sound before the empty file. */
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSoundFiles(dir, kMono16, { { { 0, 2000, {} }, { 1, 42000, {} } }, {},
                                                { { 3, 202000, soundOf(2000, 1920) } } }));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(4, static_cast<int>(getMlvFrames(clip.video())));
    const QByteArray sound = loadedSound(clip);
    ASSERT_TRUE(sound.size() >= 4 * 3840);
    ASSERT_TRUE(sound.mid(0, 3 * 3840) == soundOf(0, 3 * 1920));
    ASSERT_TRUE(sound.mid(3 * 3840, 3840) == soundOf(2000, 1920));
}

TEST(UpstreamSyncHardening, SoundOfAClipWithoutAnEmptyFileStaysUnmoved)
{
    /* The same uneven times with no empty file: the blocks follow each other, as before this PR. */
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSoundFiles(dir, kMono16, { { { 0, 2000, soundOf(1000, 1920) } }, { { 1, 122000, soundOf(2000, 1920) } },
                                                { { 2, 162000, soundOf(3000, 1920) } } }));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_TRUE(loadedSound(clip).left(3 * 3840) == soundOf(1000, 1920) + soundOf(2000, 1920) + soundOf(3000, 1920));
}

TEST(UpstreamSyncHardening, DamagedTimeAfterAnEmptyFileDoesNotWrapTheSizeOfTheSilence)
{
    /* The time between the blocks times the rate times 32 bytes a sample is a little more than 2^64. */
    const uint64_t far = 2000u + 1501199875790300000u;
    const QByteArray first(64 * 32, '\x11');
    const QByteArray second(64 * 32, '\x22');
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSoundFiles(dir, { 8, 32, 384000 }, { { { 0, 2000, first } }, {}, { { 2, far, second } } }));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(3, static_cast<int>(getMlvFrames(clip.video())));
    const QByteArray sound = loadedSound(clip);
    const int place = 2 * 384000 / 25 * 32;
    ASSERT_TRUE(sound.size() >= place + second.size());
    ASSERT_TRUE(sound.left(first.size()) == first);
    ASSERT_EQ(place, static_cast<int>(sound.indexOf(second)));
}

TEST(UpstreamSyncHardening, SilenceThatNoSizeCanHoldIsRefused)
{
    /* One frame in 2^32 - 1 seconds: 400 of them hold more than 2^64 bytes of sound. */
    const QByteArray block(64 * 32, '\x11');
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeSoundFiles(dir, { 8, 32, 384000 }, { { { 0, 2000, block } }, {}, { { 400, 16002000, block } } }, 1u,
                                0xffffffffu));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(401, static_cast<int>(getMlvFrames(clip.video())));
    ASSERT_TRUE(clip.video()->audio_data == nullptr);
    ASSERT_EQ(0, static_cast<int>(clip.video()->audio_size));
}

/* Round r3, point 1: an empty file moves only the sound that lies behind it. The first sound comes 40 ms after the first frame,
 * so it starts at sample 1920, although the second frame is 80 ms away and half a frame would be sample 960. */
TEST(UpstreamSyncHardening, SoundBeforeTheFirstEmptyFileStartsAsInTheClipWithoutIt)
{
    for (const int bits : { 16, 8 })
    {
        const QByteArray block = bits == 16 ? soundOf(1000, 1920) : QByteArray(1920, '\x90');
        QByteArray without;
        for (const bool emptyLast : { false, true })
        {
            std::vector<std::vector<SoundPart>> files = {
                { { 0, 2000, {} }, { 0, 42000, block, false }, { 1, 82000, {} }, { 2, 122000, {} } } };
            if (emptyLast) files.push_back({});
            QTemporaryDir dir;
            ASSERT_TRUE(dir.isValid());
            ASSERT_TRUE(writeSoundFiles(dir, { 1, static_cast<uint16_t>(bits), 48000 }, files));
            SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
            ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
            const QByteArray sound = loadedSound(clip).left(2 * block.size());   /* the lead and the block */
            std::fprintf(stderr, "bits=%d empty last file=%d: the first sound starts at sample %d\n", bits, emptyLast ? 1 : 0,
                         static_cast<int>(sound.indexOf(block)) * 8 / bits);
            ASSERT_EQ(block.size(), sound.indexOf(block));
            if (!emptyLast) without = sound;
            ASSERT_TRUE(sound == without);
        }
    }
}

/* The second file has no sound, and it is not empty: the block of the third file follows the first one, as without the empty
 * file at the end. */
TEST(UpstreamSyncHardening, FileWithoutSoundIsNoGapWhenTheEmptyFileLiesElsewhere)
{
    for (const bool emptyLast : { false, true })
    {
        std::vector<std::vector<SoundPart>> files = { { { 0, 2000, soundOf(1000, 1920) } }, { { 1, 42000, {} } },
                                                      { { 2, 82000, soundOf(2000, 1920) } } };
        if (emptyLast) files.push_back({});
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeSoundFiles(dir, kMono16, files));
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        ASSERT_TRUE(loadedSound(clip).left(2 * 3840) == soundOf(1000, 1920) + soundOf(2000, 1920));
    }
}

/* Both rules in one clip: the first sound stays where its time puts it, also when it starts before the first frame, and the
 * sound behind the empty file starts with its own frame. */
TEST(UpstreamSyncHardening, SoundOnBothSidesOfAnEmptyFileFollowsTheRuleOfItsSide)
{
    struct Row { uint64_t firstTime; int firstSample; int cut; };   /* 1 ms before the first frame: 48 samples are cut off */
    for (const Row & row : { Row{ 42000, 1920, 0 }, Row{ 1000, 0, 48 } })
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeSoundFiles(dir, kMono16, { { { 0, 2000, {} }, { 0, row.firstTime, soundOf(1000, 1920), false },
                                                      { 1, 82000, {} }, { 2, 122000, {} } }, {},
                                                    { { 4, 252000, soundOf(2000, 1920) } } }));
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        ASSERT_EQ(5, static_cast<int>(getMlvFrames(clip.video())));
        const QByteArray sound = loadedSound(clip);
        const QByteArray expected = soundOf(0, row.firstSample) + soundOf(1000, 1920 - row.cut)
            + soundOf(0, 4 * 1920 - row.firstSample - 1920 + row.cut) + soundOf(2000, 1920);
        ASSERT_TRUE(sound.size() >= expected.size());
        ASSERT_TRUE(sound.left(expected.size()) == expected);
    }
}

/* Made-up recordings with uneven times: the sound of the files before the first empty one is the sound of a clip that ends
 * there. The clip that ends there has no empty file, so it is read as on the merge base. */
TEST(UpstreamSyncHardening, GeneratedRecordingsKeepTheSoundBeforeTheFirstEmptyFile)
{
    const CopiedProcessingObjects quick;
    std::mt19937 random(1206u);
    int compared = 0;
    for (int round = 0; round < 16; ++round)
    {
        std::vector<std::vector<SoundPart>> files;
        uint64_t time = 2000;
        uint32_t number = 0;
        const std::size_t firstEmpty = 1u + random() % 3u;
        const std::size_t count = firstEmpty + 1u + random() % 3u;
        for (std::size_t file = 0; file < count; ++file)
        {
            files.emplace_back();
            if (file == firstEmpty) { number += 2u; time += 80000u; continue; }
            const bool withSound = random() % 4u != 0u;
            for (int part = 0; part < 2; ++part)
            {
                files.back().push_back({ number, time, {} });
                if (withSound)
                    files.back().push_back({ number, time + random() % 30000u,
                                             soundOf(static_cast<int16_t>(1000u + 100u * number), 1500 + static_cast<int>(random() % 420u)),
                                             false });
                ++number;
                time += 40000u + random() % 50000u;
            }
        }
        QByteArray sounds[2];
        for (const bool whole : { false, true })
        {
            QTemporaryDir dir;
            ASSERT_TRUE(dir.isValid());
            ASSERT_TRUE(writeSoundFiles(dir, kMono16, whole ? files
                : std::vector<std::vector<SoundPart>>(files.begin(), files.begin() + static_cast<std::ptrdiff_t>(firstEmpty))));
            SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
            ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
            sounds[whole ? 1 : 0] = loadedSound(clip);
        }
        if (sounds[0].isEmpty()) continue;
        ++compared;
        const auto length = sounds[0].size() - 2;   /* the reader ends a clip with one empty sample */
        ASSERT_TRUE(sounds[1].size() >= length);
        if (sounds[1].left(length) != sounds[0].left(length)) std::fprintf(stderr, "round %d: the sound moved\n", round);
        ASSERT_TRUE(sounds[1].left(length) == sounds[0].left(length));
    }
    std::fprintf(stderr, "recordings compared: %d\n", compared);
    ASSERT_TRUE(compared > 8);
}

/* Round r6, point 2: old damage doubles the frames 3 and 4 of this clip. The empty last file takes the doubles away, and the
 * sound is cut to the length of the picture, so it is as long as in the healthy clip with the same frames and sound. */
TEST(UpstreamSyncHardening, SoundOfADamagedClipWithAnEmptyLastFileIsAsLongAsInTheHealthyClip)
{
    struct Row { const char * name; std::vector<uint32_t> numbers; bool damaged; bool emptyLast; int frames; int samples; };
    const std::vector<Row> rows = { { "healthy", { 0, 1, 2, 3, 4, 5, 6 }, false, false, 7, 14336 },
                                    { "damaged", { 0, 1, 5, 2, 6 }, true, false, 9, 17280 },
                                    { "healthy, empty last file", { 0, 1, 2, 3, 4, 5, 6 }, false, true, 7, 14336 },
                                    { "damaged, empty last file", { 0, 1, 5, 2, 6 }, true, true, 7, 14336 } };
    QByteArray whole;
    for (int block = 0; block < 9; ++block) whole += soundOf(static_cast<int16_t>(1000 + block), 1920);
    for (const Row & row : rows)
    {
        std::vector<std::vector<SoundPart>> files(1);
        for (const uint32_t number : row.numbers)
            files[0].push_back({ number, sequenceFrameTime(number), {}, true, row.damaged && number >= 5u });
        for (uint32_t block = 0; block < 9u; ++block)
            files[0].push_back({ block, sequenceFrameTime(block), whole.mid(static_cast<int>(block) * 3840, 3840), false });
        if (row.emptyLast) files.push_back({});
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeSoundFiles(dir, kMono16, files));
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        const QByteArray sound = loadedSound(clip);
        const int samples = static_cast<int>(std::min(sound.size(), whole.size())) / 2;   /* the rest is no sound of the clip */
        std::fprintf(stderr, "%s: %d frames, %d usable samples\n", row.name, static_cast<int>(getMlvFrames(clip.video())), samples);
        ASSERT_EQ(row.frames, static_cast<int>(getMlvFrames(clip.video())));
        ASSERT_EQ(row.samples, samples);
        ASSERT_TRUE(sound.left(2 * samples) == whole.left(2 * samples));
    }
}

/* Round r3, point 2: one limit of 65536 placeholders for a clip with an empty file, whoever puts them there. A gap is filled
 * whole or not at all. Round r6, point 1: the limit holds for the entries that are made, so each one that is made is kept. */
TEST(UpstreamSyncHardening, PlaceholdersOfTheWalkCountAgainstTheLimitOfTheClip)
{
    QByteArray retagged = numberedFrame(80002);
    retagged.replace(0, 4, "VIDX");   /* a last frame whose type is damaged: the end of the walk places it */
    QByteArray retagged65538 = numberedFrame(65538);
    retagged65538.replace(0, 4, "VIDX");
    QByteArray retagged65537 = numberedFrame(65537);
    retagged65537.replace(0, 4, "VIDX");
    const QByteArray header = syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, 2);
    struct Row { const char * name; QByteArray main; QByteArray last; int placeholders; };
    const std::vector<Row> rows = {
        { "the damage alone", numberedFrame(0), numberedFrame(1) + kDamage + numberedFrame(40002), 40000 },
        { "sol 0/40001/80002", numberedFrame(0), numberedFrame(40001) + kDamage + numberedFrame(80002), 40000 },
        { "damage at the end", numberedFrame(0), numberedFrame(40001) + retagged, 40000 },
        { "damage first, at the limit", kDamage + numberedFrame(200), numberedFrame(200 + 65336 + 1), 65536 },
        { "damage first, one over", kDamage + numberedFrame(200), numberedFrame(200 + 65337 + 1), 200 },
        { "two gaps, at the limit", numberedFrame(0), numberedFrame(40001) + kDamage + numberedFrame(65538), 65536 },
        { "two gaps, one over", numberedFrame(0), numberedFrame(40001) + kDamage + numberedFrame(65539), 40000 },
        { "sol 1/40002/80003", numberedFrame(0),
          numberedFrame(1) + kDamage + numberedFrame(40002) + kDamage + numberedFrame(80003), 40000 },
        { "sol 1/retagged 65538", numberedFrame(0), numberedFrame(1) + retagged65538, 0 },
        { "1/retagged 65537, at the limit", numberedFrame(0), numberedFrame(1) + retagged65537, 65536 },
        { "both gaps before the empty file",
          numberedFrame(0) + kDamage + numberedFrame(40001) + kDamage + numberedFrame(80002), QByteArray(), 40000 } };
    int wrong = 0;
    for (const Row & row : rows)
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeDamagedClip(dir, row.main));
        ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, 0), QByteArray()));
        ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, 1), header + row.last));
        mlvTakePlaceholdersMadeForTesting();
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        const int made = static_cast<int>(mlvTakePlaceholdersMadeForTesting());
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        const int placeholders = static_cast<int>(clip.video()->index_placeholder_frames);
        int without_data = 0;
        for (uint64_t f = 0; f < clip.video()->frames; ++f)
            without_data += clip.indexedFrameSize(static_cast<std::size_t>(f)) == 0 ? 1 : 0;
        if (placeholders != row.placeholders || without_data != row.placeholders || made != row.placeholders)
        {
            ++wrong;
            std::fprintf(stderr, "%s: %d placeholders made, %d kept (%d entries without data), expected %d\n", row.name, made,
                         placeholders, without_data, row.placeholders);
        }
    }
    ASSERT_EQ(0, wrong);
}

/* The guard of the same point: with no empty file each gap has its own limit, as on the merge base. */
TEST(UpstreamSyncHardening, DamagedClipWithoutAnEmptyFileKeepsItsLimitForEachGap)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeDamagedClip(dir, numberedFrame(0) + kDamage + numberedFrame(40001) + kDamage + numberedFrame(80002)));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    int placeholders = -1;
    const std::vector<uint32_t> numbers = indexedNumbers(clip, &placeholders);
    ASSERT_EQ(80000, placeholders);
    ASSERT_EQ(80003, static_cast<int>(numbers.size()));
    for (uint32_t index = 0; index < 80003u; ++index)
        if (numbers[index] != index) ASSERT_EQ(index, numbers[index]);
}

/* Round r7: the time of a lost frame lies between the frames around its hole, when those are in rising order themselves. So the
 * index, which is sorted by time, is in frame order. The first run that the walk found gives the time inside that limit, and
 * alone when the frames around the hole are not in rising order. */
TEST(UpstreamSyncHardening, LostFrameNeverLandsBehindTheFrameThatFollowsIt)
{
    struct DiskFrame { uint32_t number; uint64_t time; bool damageBefore = false; bool retagged = false; };
    struct Row { const char * name; std::vector<DiskFrame> main; std::vector<DiskFrame> last; std::vector<TimedFrame> index; };
    const std::vector<Row> rows = {
        { "two runs, the second reaches behind the next frame",
          { { 0, 2000 }, { 4, 162000, true }, { 1, 72000 }, { 5, 268000, true } }, {},
          { { 0, 2000 }, { 1, 72000 }, { 2, 82000 }, { 3, 122000 }, { 4, 162000 }, { 5, 268000 } } },
        { "two runs, the first reaches before the frame before",
          { { 0, 2000 }, { 4, 162000, true }, { 1, 100000 }, { 5, 268000, true } }, {},
          { { 0, 2000 }, { 1, 100000 }, { 2, 100000 }, { 3, 122000 }, { 4, 162000 }, { 5, 268000 } } },
        { "a lost start and a run",
          { { 3, 122000, true }, { 1, 80000 }, { 5, 280000, true } }, {},
          { { 0, 2000 }, { 1, 80000 }, { 2, 82000 }, { 3, 122000 }, { 4, 230000 }, { 5, 280000 } } },
        { "a lost start behind the first frame",
          { { 3, 122000, true }, { 1, 1000 } }, {}, { { 0, 1000 }, { 1, 1000 }, { 2, 82000 }, { 3, 122000 } } },
        { "a lost start with no room for its times",
          { { 3, 1, true } }, {}, { { 0, 0 }, { 1, 1 }, { 2, 1 }, { 3, 1 } } },
        { "a run and a retagged last frame",
          { { 0, 2000 }, { 4, 162000, true }, { 1, 72000 }, { 5, 260000, false, true } }, {},
          { { 0, 2000 }, { 1, 72000 }, { 2, 82000 }, { 3, 122000 }, { 4, 162000 }, { 5, 260000 } } },
        { "a retagged last frame, its run begins before the highest frame",
          { { 0, 2000 }, { 1, 42000 }, { 2, 82000 }, { 4, 230000 }, { 3, 122000 }, { 6, 242000, false, true } }, {},
          { { 0, 2000 }, { 1, 42000 }, { 2, 82000 }, { 3, 122000 }, { 4, 230000 }, { 5, 230000 }, { 6, 242000 } } },
        { "no damage, the frames of the empty file",
          { { 0, 2000 }, { 1, 42000 } }, { { 4, 202000 } },
          { { 0, 2000 }, { 1, 42000 }, { 2, 95333 }, { 3, 148666 }, { 4, 202000 } } },
        { "a limit: frame 1 is later than frame 4, the first run gives the times",
          { { 0, 2000 }, { 4, 162000, true }, { 1, 170000 }, { 5, 330000, true } }, {},
          { { 0, 2000 }, { 2, 82000 }, { 3, 122000 }, { 4, 162000 }, { 1, 170000 }, { 5, 330000 } } },
        { "a limit: frame 1 has the time of frame 4, the first run gives the times",
          { { 0, 2000 }, { 4, 162000, true }, { 1, 162000 }, { 5, 322000, true } }, {},
          { { 0, 2000 }, { 2, 82000 }, { 3, 122000 }, { 1, 162000 }, { 4, 162000 }, { 5, 322000 } } } };
    const QByteArray payload(static_cast<int>(kSyntheticPackedSize), '\x00');
    const auto blocksOf = [&payload](const std::vector<DiskFrame> & frames) {
        QByteArray blocks;
        for (const DiskFrame & frame : frames)
        {
            QByteArray block = syntheticVidfBlock(payload, frame.number, frame.time);
            if (frame.retagged) block.replace(0, 4, "VIDX");
            blocks += (frame.damageBefore ? kDamage : QByteArray()) + block;
        }
        return blocks;
    };
    const auto listedTimes = [](const std::vector<TimedFrame> & index) {
        std::string text;
        for (const TimedFrame & entry : index) text += std::to_string(entry.number) + "@" + std::to_string(entry.time) + " ";
        return text;
    };
    int wrong = 0;
    for (const Row & row : rows)
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeDamagedClip(dir, blocksOf(row.main)));
        ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, 0), QByteArray()));
        if (!row.last.empty())
            ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, 1), syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, 1) + blocksOf(row.last)));
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        std::vector<TimedFrame> index;
        for (uint64_t f = 0; f < clip.video()->frames; ++f)
            index.push_back({ clip.video()->video_index[f].frame_number, clip.video()->video_index[f].frame_time });
        if (listedTimes(index) == listedTimes(row.index)) continue;
        ++wrong;
        std::fprintf(stderr, "%s:\n  expected %s\n  actual   %s\n", row.name, listedTimes(row.index).c_str(), listedTimes(index).c_str());
    }
    ASSERT_EQ(0, wrong);
}

/* Round r8: a lost frame can have the time of a frame that is still there. The sound at that time belongs to the frame that is
 * there, so it starts at that frame's place in the index, in the player and in the exported WAV file. */
TEST(UpstreamSyncHardening, SoundStartsWithItsFrameWhenALostFrameHasTheSameTime)
{
    struct Start { uint32_t frame; int16_t value; int sample; int early; };   /* early = samples before the place of the frame */
    struct Row { const char * name; std::vector<std::vector<SoundPart>> files; std::vector<Start> starts; };
    const auto lateHole = [](const QByteArray & firstSound) {
        return std::vector<SoundPart>{ { 0, 2000, firstSound }, { 4, 162000, {}, true, true }, { 1, 100000, {} },
                                       { 5, 268000, {}, true, true } };
    };
    const QByteArray a = soundOf(1000, 1920);
    const QByteArray b = soundOf(2000, 1920);
    const QByteArray c = soundOf(3000, 1920);
    const std::vector<Row> rows = {
        { "the first sound", { lateHole({}), {}, { { 1, 100000, b, false } } }, { { 1, 2000, 1920, 0 } } },
        { "a later sound", { lateHole(a), {}, { { 1, 100000, b, false } } }, { { 0, 1000, 0, 0 }, { 1, 2000, 1920, 0 } } },
        { "a short hole", { { { 0, 2000, a }, { 4, 162000, {}, true, true } }, {}, { { 1, 100000, b } } },
          { { 0, 1000, 0, 0 }, { 1, 2000, 1920, 0 } } },
        { "six lost frames at one time", { { { 0, 2000, a }, { 12, 482000, {}, true, true } }, {}, { { 1, 300000, b } } },
          { { 0, 1000, 0, 0 }, { 1, 2000, 1920, 0 } } },
        { "a lost start", { { { 3, 122000, {}, true, true } }, {}, { { 1, 1000, b } } }, { { 1, 2000, 1920, 0 } } },
        { "a lost start, the sound comes 1 ms before its frame",
          { { { 3, 122000, {}, true, true } }, {}, { { 1, 2000, {} }, { 1, 1000, b, false } } }, { { 1, 2000, 1872, 48 } } },
        /* Halfway between the lost frame 1 and the frames 2 (lost) and 3 at 60000: halfway between the places 1 and 3. */
        { "a sound between two times, frame 3 has the later one",
          { { { 0, 2000, a }, { 4, 162000, {}, true, true }, { 3, 60000, {} } }, {}, { { 3, 51000, b, false } } },
          { { 0, 1000, 0, 0 }, { 3, 2000, 3840, 1920 } } },
        { "a retagged last frame", { { { 0, 2000, a },{ 1, 42000, {} }, { 2, 82000, {} } }, {},
                                     { { 4, 230000, b }, { 3, 122000, {} }, { 6, 242000, {}, true, false, true } } },
          { { 0, 1000, 0, 0 }, { 4, 2000, 7680, 0 } } },
        { "a frame without data", { { { 0, 2000, a }, { 4, 162000, {}, true, true } }, {},
                                    { { 1, 100000, b, true, false, false, false } } },
          { { 0, 1000, 0, 0 }, { 1, 2000, 1920, 0 } } },
        { "the first sound, before the empty file",
          { { { 0, 2000, {} }, { 4, 162000, {}, true, true }, { 1, 100000, b } }, {} }, { { 1, 2000, 1920, 0 } } },
        { "a lost start, the sound before the empty file", { { { 3, 122000, {}, true, true }, { 1, 1000, b } }, {} },
          { { 1, 2000, 1920, 0 } } },
        { "the next sound lies in a file before the empty one",
          { { { 0, 2000, a }, { 4, 162000, c, true, true } }, {}, { { 1, 100000, b } } },
          { { 0, 1000, 0, 0 }, { 1, 2000, 1920, 0 }, { 4, 3000, 7680, 0 } } } };
    int wrong = 0;
    for (const Row & row : rows)
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeSoundFiles(dir, kMono16, row.files));
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        const std::vector<uint32_t> numbers = indexedNumbers(clip);
        for (std::size_t f = 0; f < numbers.size(); ++f) ASSERT_EQ(static_cast<uint32_t>(f), numbers[f]);   /* frame order */
        const QByteArray sound = loadedSound(clip);
        const QByteArray whole = exportedSound(clip, dir, 1);
        for (const Start & start : row.starts)
        {
            ASSERT_EQ(static_cast<int>(start.frame) * 1920 - start.early, start.sample);
            const auto at = sound.indexOf(soundOf(start.value, 1920));
            const auto inWave = whole.indexOf(soundOf(start.value, 1920));
            /* a WAV file that is cut in at the frame begins with the sound of the frame */
            const bool cut = exportedSound(clip, dir, start.frame + 1u).startsWith(soundOf(start.value, 1920 - start.early));
            if (at == 2 * start.sample && inWave == 2 * start.sample && cut) continue;
            ++wrong;
            std::fprintf(stderr, "%s: the sound of frame %u starts at sample %d, in the WAV file at %d, expected %d; WAV cut in at the frame: %s\n",
                         row.name, start.frame, static_cast<int>(at < 0 ? at : at / 2), static_cast<int>(inWave < 0 ? inWave : inWave / 2),
                         start.sample, cut ? "right" : "wrong");
        }
    }
    ASSERT_EQ(0, wrong);
}

/* Round r9: a first sound before the empty file with a time of its own starts where that time puts it, also when the frame next
 * to it shares its time with a lost frame. Only a sound with exactly the shared time goes by frames. One frame is 1920 samples. */
TEST(UpstreamSyncHardening, FirstSoundWithATimeOfItsOwnGoesByThatTimeNextToASharedOne)
{
    struct Start { int16_t value; int sample; int samples; };
    struct Row { const char * name; std::vector<std::vector<SoundPart>> files; std::string index; std::vector<Start> starts; };
    const auto lateHole = [](uint64_t soundTime) {
        return std::vector<SoundPart>{ { 0, 2000, {} }, { 4, 162000, {}, true, true }, { 1, 100000, {} },
                                       { 1, soundTime, soundOf(2000, 1920), false } };
    };
    const auto lostStart = [](uint64_t soundTime) {
        return std::vector<SoundPart>{ { 3, 122000, {}, true, true }, { 1, 1000, {} }, { 1, soundTime, soundOf(2000, 1920), false } };
    };
    const QByteArray c = soundOf(3000, 1920);
    const std::string lateIndex = "0@2000 1@100000 2@100000 3@122000 4@162000 ";
    const std::string startIndex = "0@1000 1@1000 2@82000 3@122000 ";
    const std::vector<Row> rows = {
        { "11 ms after a shared time", { lateHole(111000), {} }, lateIndex, { { 2000, 5232, 1920 } } },
        { "1 ms before a shared time at the start", { lostStart(0), {} }, startIndex, { { 2000, 0, 1872 } } },
        { "1 us before a shared time", { lateHole(99999), {} }, lateIndex, { { 2000, 4703, 1920 } } },
        { "at a shared time", { lateHole(100000), {} }, lateIndex, { { 2000, 1920, 1920 } } },
        { "1 us after a shared time", { lateHole(100001), {} }, lateIndex, { { 2000, 4704, 1920 } } },
        { "1 ms after a shared time at the start", { lostStart(2000), {} }, startIndex, { { 2000, 48, 1920 } } },
        /* the sound behind the empty file still starts with its frame */
        { "11 ms after a shared time, more sound behind the empty file", { lateHole(111000), {}, { { 4, 162000, c, false } } },
          lateIndex, { { 2000, 5232, 1920 }, { 3000, 7680, 1920 } } },
        { "1 ms before a shared time at the start, more sound behind the empty file",
          { lostStart(0), {}, { { 3, 122000, c, false } } }, startIndex, { { 2000, 0, 1872 }, { 3000, 5760, 1920 } } } };
    /* the first sample with the value, and how many follow it */
    const auto runOf = [](const QByteArray & sound, int16_t value) {
        std::vector<int16_t> samples(static_cast<std::size_t>(sound.size()) / sizeof(int16_t));
        std::memcpy(samples.data(), sound.constData(), samples.size() * sizeof(int16_t));
        const auto from = std::find(samples.begin(), samples.end(), value);
        const auto to = std::find_if(from, samples.end(), [value](int16_t sample) { return sample != value; });
        return std::make_pair(from == samples.end() ? -1 : static_cast<int>(from - samples.begin()), static_cast<int>(to - from));
    };
    int wrong = 0;
    for (const Row & row : rows)
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeSoundFiles(dir, kMono16, row.files));
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        std::string index;
        for (uint64_t f = 0; f < clip.video()->frames; ++f)
            index += std::to_string(clip.video()->video_index[f].frame_number) + "@"
                + std::to_string(clip.video()->video_index[f].frame_time) + " ";
        ASSERT_EQ(row.index, index);
        const QByteArray sound = loadedSound(clip);
        const QByteArray whole = exportedSound(clip, dir, 1);
        for (const Start & start : row.starts)
        {
            const auto played = runOf(sound, start.value);
            const auto exported = runOf(whole, start.value);
            /* a WAV file that is cut in at the frame under which the sound starts */
            const int frame = start.sample / 1920;
            const auto cut = runOf(exportedSound(clip, dir, static_cast<uint32_t>(frame) + 1u), start.value);
            const auto expected = std::make_pair(start.sample, start.samples);
            if (played == expected && exported == expected
                && cut == std::make_pair(start.sample - frame * 1920, start.samples)) continue;
            ++wrong;
            std::fprintf(stderr, "%s: %d samples from sample %d, in the WAV file %d from %d, in the cut WAV file %d from %d, expected %d from %d\n",
                         row.name, played.second, played.first, exported.second, exported.first, cut.second, cut.first, start.samples,
                         start.sample);
        }
    }
    ASSERT_EQ(0, wrong);
}

/* Two frames that are both there have one time. With no empty file the blocks follow each other, as on the merge base, and an
 * empty last file changes nothing. Behind an empty file the sound starts with the second of the two, as in round r7. */
TEST(UpstreamSyncHardening, SoundOfTwoFramesWithOneTimeStaysAsItWas)
{
    const QByteArray a = soundOf(1000, 1920);
    const QByteArray b = soundOf(2000, 1920);
    const QByteArray c = soundOf(3000, 1920);
    const std::vector<SoundPart> twice = { { 0, 2000, a }, { 1, 42000, b }, { 1, 42000, {} }, { 2, 82000, c } };
    struct Row { std::vector<std::vector<SoundPart>> files; std::string index; int second; int third; };
    const std::vector<Row> rows = {
        { { twice }, "0 1 1 2 ", 1920, 3840 },
        { { twice, {} }, "0 1 1 2 ", 1920, 3840 },
        { { { { 0, 2000, a } }, {}, { { 2, 82000, {} }, { 2, 82000, b }, { 3, 122000, c } } }, "0 1 2 2 3 ", 5760, 7680 } };
    for (const Row & row : rows)
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeSoundFiles(dir, kMono16, row.files));
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        ASSERT_EQ(row.index, listed(indexedNumbers(clip)));
        const QByteArray sound = loadedSound(clip);
        ASSERT_EQ(0, static_cast<int>(sound.indexOf(a)));
        ASSERT_EQ(2 * row.second, static_cast<int>(sound.indexOf(b)));
        ASSERT_EQ(2 * row.third, static_cast<int>(sound.indexOf(c)));
    }
}

/* Made-up clips with an empty file, damage, lost frames (also many in one gap), neighbours swapped on disk and a retagged last
 * frame, against an oracle in set arithmetic: which numbers the index holds, and that no more entries are made than it holds.
 * Round r7: the frame times are uneven, within what the walk accepts, and the times of the lost frames are checked too. The
 * rounds from 48 on have short clips with much disorder and mostly an empty last file, so that runs overlap. */
TEST(UpstreamSyncHardening, GeneratedDamagedClipsMakeOnlyThePlaceholdersThatTheyKeep)
{
    const CopiedProcessingObjects quick;
    const uint64_t kLimit = 65536u;
    struct DiskFrame { uint32_t number; bool damaged; uint64_t time; };
    std::mt19937 random(65536u);
    std::mt19937 clock(1206u);   /* the times have their own numbers, so the clips stay as they were */
    std::mt19937 noise(8u);      /* so does the sound of round r8 */
    std::mt19937 stray(9u);      /* and the sound with a time of its own of round r9 */
    const int kFrameSamples = 320;   /* 8 bit, 8000 Hz: a clip can have more than 65536 frames */
    const QByteArray kSounds[2] = { QByteArray(kFrameSamples, '\x11'), QByteArray(kFrameSamples, '\x22') };
    int sounds_checked = 0;
    int sounds_shared = 0;     /* of these: at a time that a lost frame has too */
    int sounds_by_time = 0;
    int sounds_past_the_end = 0;   /* of these: they start behind the last frame, so none of them is usable */
    int wrong_by_time = 0;
    int strays = 0;                /* sounds with a time of their own */
    int strays_past_the_end = 0;
    int wrong_strays = 0;
    int sounds_pushed = 0;
    int wrong_sound = 0;
    int wrong_index = 0;
    int wrong_made = 0;
    int wrong_times = 0;
    int left_out = 0;
    int with_runs = 0;
    int in_frame_order = 0;    /* clips whose frames all have rising times */
    int rising_holes = 0;
    int overlapped_holes = 0;  /* rising holes with a lost frame that two runs hold */
    int other_holes = 0;
    for (int round = 0; round < 112; ++round)
    {
        const bool tangled = round >= 48;
        std::vector<DiskFrame> frames;
        uint32_t number = random() % 3u;
        const std::size_t count = 3u + random() % 7u;
        for (std::size_t f = 0; f < count; ++f)
        {
            frames.push_back({ number, false, 0 });
            if (tangled)
            {
                number += 1u + random() % 3u;
                continue;
            }
            number += 1u + (random() % 3u == 0u ? random() % 5u : 0u);
            if (random() % 3u == 0u) number += 20000u + random() % 30000u;
        }
        for (int pass = 0; pass < (tangled ? 3 : 1); ++pass)
            for (std::size_t f = 0; f + 1u < count; ++f)
                if (random() % (tangled ? 2u : 5u) == 0u) std::swap(frames[f], frames[f + 1u]);
        for (std::size_t f = 0; f < count; ++f)   /* a frame between two damages is read only when it continues the clip */
            frames[f].damaged = random() % 2u == 0u && (f == 0 || !frames[f - 1u].damaged);
        std::vector<std::vector<DiskFrame>> files(1);
        for (const DiskFrame & frame : frames)
        {
            if (random() % 4u == 0u) files.emplace_back();
            files.back().push_back(frame);
        }
        const std::size_t first_empty = tangled && random() % 4u != 0u ? files.size() : 1u + random() % files.size();
        files.insert(files.begin() + static_cast<std::ptrdiff_t>(first_empty), std::vector<DiskFrame>());
        const std::size_t last_file = files.size() - (files.back().empty() ? 2u : 1u);   /* the last one with frames */
        const DiskFrame last = frames.back();
        const uint32_t retag = !last.damaged && (tangled || !files.back().empty()) && random() % 2u == 0u
            ? last.number + 1u + random() % (random() % 2u ? 4u : 65537u) : 0u;   /* 0 = none */

        /* The times. A frame behind damage comes 76 to 124 percent of the even time after the one before it on disk (the walk
         * accepts 75 to 125). Any other frame lies up to one frame off its even place, or 2.5 frames in a tangled clip. */
        const auto after_damage = [&clock](uint64_t from, uint64_t numbers) {
            return from + numbers * kFramePeriodUs * (76u + clock() % 49u) / 100u;
        };
        frames[0].time = clock() % 4u ? sequenceFrameTime(frames[0].number) + clock() % 40000u : clock() % 60000u;
        for (std::size_t f = 1; f < count; ++f)
        {
            const DiskFrame & before = frames[f - 1u];
            const int64_t numbers = static_cast<int64_t>(frames[f].number) - before.number;
            const int64_t even = static_cast<int64_t>(before.time) + numbers * static_cast<int64_t>(kFramePeriodUs)
                + static_cast<int64_t>(clock() % (tangled ? 200001u : 80001u)) - (tangled ? 100000 : 40000);
            frames[f].time = frames[f].damaged && numbers > 0 ? after_damage(before.time, static_cast<uint64_t>(numbers))
                                                              : static_cast<uint64_t>(std::max<int64_t>(even, 0));
        }
        const uint64_t retag_time = retag ? after_damage(frames.back().time, retag - last.number) : 0;
        std::size_t place = 0;
        for (auto & file : files)
            for (DiskFrame & frame : file) frame.time = frames[place++].time;

        /* The runs that the walk finds, and the time that each gives a lost frame. The first run on disk decides. */
        std::map<uint32_t, uint64_t> found;
        std::set<uint32_t> found_twice;
        const auto find = [&](uint32_t lost, uint64_t time) {
            const auto next = found.lower_bound(lost);
            if (next != found.end() && next->first == lost) found_twice.insert(lost);
            else found.emplace_hint(next, lost, time);
        };
        for (std::size_t f = 0; f < count; ++f)
        {
            if (!frames[f].damaged) continue;
            if (f == 0)
            {
                for (uint32_t n = 0; frames[f].number <= 256u && n < frames[f].number; ++n)
                {
                    const uint64_t back = (frames[f].number - n) * kFramePeriodUs;
                    find(n, frames[f].time > back ? frames[f].time - back : n);
                }
                continue;
            }
            const DiskFrame & before = frames[f - 1u];
            if (frames[f].number <= before.number || frames[f].number - before.number - 1u > kLimit) continue;
            for (uint32_t n = before.number + 1u; n < frames[f].number; ++n)
                find(n, before.time + (frames[f].time - before.time) * (n - before.number) / (frames[f].number - before.number));
        }
        for (uint32_t n = last.number + 1u; n <= retag; ++n)
            find(n, frames.back().time + (retag_time - frames.back().time) * (n - last.number) / (retag - last.number));
        with_runs += found.empty() ? 0 : 1;

        /* the index: hole by hole from the lowest frame up, whole or not at all, one limit */
        std::map<uint32_t, uint64_t> held;   /* number and time */
        bool before = false;
        bool after = false;
        uint32_t top = 0;
        for (std::size_t file = 0; file < files.size(); ++file)
            for (const DiskFrame & frame : files[file])
            {
                held[frame.number] = frame.time;
                if (file < first_empty) before = true;
                else { after = true; top = std::max(top, frame.number); }
            }
        /* A hole: the lost frames that get a place, and the times between which they lie when `rising`. */
        struct Hole { std::vector<uint32_t> numbers; bool rising; uint64_t earliest; uint64_t latest; };
        std::vector<Hole> holes;
        std::set<uint32_t> expected;
        for (const auto & frame : held) expected.insert(frame.first);
        uint64_t budget = kLimit;
        const auto keep = [&](const std::vector<uint32_t> & numbers) {
            if (numbers.size() > budget) { ++left_out; return false; }
            budget -= numbers.size();
            expected.insert(numbers.begin(), numbers.end());
            holes.back().numbers = numbers;
            return !numbers.empty();
        };
        const auto found_in = [&found](uint32_t from, uint64_t to) {
            std::vector<uint32_t> numbers;
            for (auto n = found.lower_bound(from); n != found.end() && n->first < to; ++n) numbers.push_back(n->first);
            return numbers;
        };
        uint32_t low = 0;
        uint64_t low_time = 0;   /* the time of the frame before the hole */
        bool all_rising = true;
        for (const auto & frame : held)
        {
            const uint32_t high = frame.first;
            const bool first = high == held.begin()->first;
            const bool rising = first || frame.second > low_time;
            all_rising = all_rising && rising;
            holes.push_back({ {}, rising, low_time, frame.second });
            std::vector<uint32_t> all;
            if (after && high <= top && (first ? !before : rising)) for (uint32_t n = low; n < high; ++n) all.push_back(n);
            if (!keep(all) && keep(found_in(low, high)) && rising)
                overlapped_holes += std::any_of(holes.back().numbers.begin(), holes.back().numbers.end(),
                                                [&found_twice](uint32_t n) { return found_twice.count(n) != 0; }) ? 1 : 0;
            low = high + 1u;
            low_time = frame.second;
        }
        holes.push_back({ {}, true, low_time, UINT64_MAX });
        keep(found_in(low, UINT64_MAX));
        in_frame_order += all_rising ? 1 : 0;

        /* Round r8: one frame before the empty file and one behind it have sound. When the run that gives a lost frame its time
         * reaches past a frame next to the hole, that frame is taken: the two then share one time. */
        const auto past = [&](const DiskFrame & frame) {
            const auto self = held.find(frame.number);
            const uint32_t from = self == held.begin() ? 0u : std::prev(self)->first + 1u;
            const uint32_t to = std::next(self) == held.end() ? UINT32_MAX : std::next(self)->first;
            const auto next = found.upper_bound(frame.number);
            if (next != found.end() && next->first < to && next->second <= frame.time) return true;
            const auto after_lost = found.lower_bound(frame.number);
            return after_lost != found.begin() && std::prev(after_lost)->first >= from && std::prev(after_lost)->second >= frame.time;
        };
        const DiskFrame * sounding[2] = { nullptr, nullptr };
        std::vector<const DiskFrame *> early;   /* the frames before the empty file from which one is taken */
        for (const bool behind : { false, true })
        {
            std::vector<const DiskFrame *> all;
            std::vector<const DiskFrame *> chosen;
            for (std::size_t file = behind ? first_empty : 0u; file < (behind ? files.size() : first_empty); ++file)
                for (const DiskFrame & frame : files[file])
                {
                    all.push_back(&frame);
                    if (past(frame)) chosen.push_back(&frame);
                }
            const auto & from = chosen.empty() ? all : chosen;
            if (!from.empty() && noise() % 8u) sounding[behind ? 1 : 0] = from[noise() % from.size()];
            if (!behind) early = from;
        }

        /* Round r9: where a first sound before the empty file starts that goes by its time, in whole numbers. The clip starts with
         * its earliest frame; a lost start is not later than the first frame that is there. One sample is 125 us. */
        uint64_t clip_start = UINT64_MAX;
        for (const auto & frame : held) clip_start = std::min(clip_start, frame.second);
        for (const uint32_t n : holes.front().numbers)
            if (found.count(n)) clip_start = std::min(clip_start, found.at(n));
        struct Heard { bool ok; int start; int samples; };   /* samples = 0: the sound lies behind the last frame */
        const auto heard_by_time = [&](const QByteArray & sound, uint64_t time) {
            const uint64_t start = time > clip_start ? (time - clip_start) / 125u : 0u;
            const int cut = time < clip_start ? static_cast<int>((clip_start - time) / 125u) : 0;
            /* the sound is cut behind the last frame, at the next whole block of 1024 samples */
            const uint64_t end = (expected.size() * static_cast<uint64_t>(kFrameSamples) / 1024u + 1u) * 1024u;
            const int samples = start < end ? static_cast<int>(std::min<uint64_t>(static_cast<uint64_t>(kFrameSamples - cut), end - start)) : 0;
            const char value = kSounds[0][0];
            const bool ok = sound.count(value) == samples
                && (samples == 0 || (sound.indexOf(value) == static_cast<qsizetype>(start)
                                     && sound.mid(static_cast<qsizetype>(start), samples) == kSounds[0].left(samples)));
            return Heard{ ok, static_cast<int>(std::min<uint64_t>(start, end)), samples };
        };

        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        std::vector<std::vector<SoundPart>> parts(files.size());
        for (std::size_t file = 0; file < files.size(); ++file)
        {
            for (const DiskFrame & frame : files[file])
                parts[file].push_back({ frame.number, frame.time,
                                        &frame == sounding[0] ? kSounds[0] : &frame == sounding[1] ? kSounds[1] : QByteArray(),
                                        true, frame.damaged });
            if (retag && file == last_file) parts[file].push_back({ retag, retag_time, {}, true, false, true });
        }
        ASSERT_TRUE(writeSoundFiles(dir, { 1, 8, 8000 }, parts));
        mlvTakePlaceholdersMadeForTesting();
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        const int made = static_cast<int>(mlvTakePlaceholdersMadeForTesting());
        ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
        int placeholders = -1;
        std::vector<uint32_t> actual = indexedNumbers(clip, &placeholders);
        std::map<uint32_t, uint64_t> times;
        std::map<uint32_t, int> places;
        for (std::size_t f = 0; f < actual.size(); ++f) times[actual[f]] = clip.video()->video_index[f].frame_time;
        for (std::size_t f = 0; f < actual.size(); ++f) places[actual[f]] = static_cast<int>(f);
        /* The sound starts at the place of its frame. Two things are not decided by the place: a first sound before the empty
         * file that shares its time with no lost frame and does not open the clip goes by its time, as in a clip with no empty
         * file, and a sound that begins under the one before it follows that one. */
        const QByteArray sound = loadedSound(clip);
        const auto shares_time = [&](const DiskFrame & frame) {
            const std::size_t at = static_cast<std::size_t>(places[frame.number]);
            const auto lost_at = [&](std::size_t f) { return clip.indexedFrameSize(f) == 0 && times[actual[f]] == frame.time; };
            return (at > 0 && lost_at(at - 1u)) || (at + 1u < actual.size() && lost_at(at + 1u));
        };
        std::vector<int> in_time = { 0, 1 };
        if (sounding[0] && sounding[1] && sounding[1]->time < sounding[0]->time) in_time = { 1, 0 };
        double sound_end = 0.0;   /* in samples */
        for (const int s : in_time)
        {
            if (!sounding[s]) continue;
            const DiskFrame & frame = *sounding[s];
            const int start = places[frame.number] * kFrameSamples;
            const bool shared = shares_time(frame);
            const bool first = sound_end == 0.0;
            if (first && s == 0 && !shared && start > 0)
            {
                ++sounds_by_time;
                sound_end = static_cast<double>(frame.time - clip_start) / 125.0 + kFrameSamples;
                const Heard heard = heard_by_time(sound, frame.time);
                sounds_past_the_end += heard.samples == 0 ? 1 : 0;
                if (heard.ok) continue;
                ++wrong_by_time;
                std::fprintf(stderr, "round %d: the sound of frame %u starts at sample %d and not by its time at %d (%d samples); %d frames, %d samples in the clip\n",
                             round, frame.number, static_cast<int>(sound.indexOf(kSounds[0][0])), heard.start, heard.samples,
                             static_cast<int>(actual.size()), static_cast<int>(sound.size()));
                continue;
            }
            if (static_cast<double>(start) < sound_end - 1.0) { ++sounds_pushed; sound_end += kFrameSamples; continue; }
            sound_end = static_cast<double>(start) + kFrameSamples;
            ++sounds_checked;
            sounds_shared += shared ? 1 : 0;
            if (sound.mid(start, kFrameSamples) == kSounds[s] && (start == 0 || sound[start - 1] != kSounds[s][0])) continue;
            ++wrong_sound;
            std::fprintf(stderr, "round %d: the sound of frame %u at place %d starts at sample %d and not at %d%s\n", round, frame.number,
                         places[frame.number], static_cast<int>(sound.indexOf(kSounds[s])), start, shared ? ", shared time" : "");
        }

        /* Round r9: the same clip with one sound, up to 30 ms off a frame before the empty file and never at the time of a frame that
         * is there. It goes by its own time, whatever the frames next to it share. */
        if (!early.empty())
        {
            const DiskFrame * beside = early[stray() % early.size()];
            const uint64_t off = 1u + stray() % 30000u;
            uint64_t time = stray() % 2u ? beside->time + off : beside->time > off ? beside->time - off : 0u;
            while (std::any_of(held.begin(), held.end(), [time](const auto & frame) { return frame.second == time; })) ++time;
            std::vector<std::vector<SoundPart>> stray_parts(files.size());
            for (std::size_t file = 0; file < files.size(); ++file)
            {
                for (const DiskFrame & frame : files[file])
                {
                    stray_parts[file].push_back({ frame.number, frame.time, {}, true, frame.damaged });
                    if (&frame == beside) stray_parts[file].push_back({ frame.number, time, kSounds[0], false });
                }
                if (retag && file == last_file) stray_parts[file].push_back({ retag, retag_time, {}, true, false, true });
            }
            QTemporaryDir stray_dir;
            ASSERT_TRUE(stray_dir.isValid());
            ASSERT_TRUE(writeSoundFiles(stray_dir, { 1, 8, 8000 }, stray_parts));
            SyntheticClip stray_clip(sequenceFilePath(stray_dir, kMainFile), MLV_OPEN_FULL);
            ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), stray_clip.err());
            ASSERT_TRUE(indexedNumbers(stray_clip) == actual);   /* the sound changes no frame */
            const QByteArray stray_sound = loadedSound(stray_clip);
            const Heard heard = heard_by_time(stray_sound, time);
            ++strays;
            strays_past_the_end += heard.samples == 0 ? 1 : 0;
            if (!heard.ok)
            {
                ++wrong_strays;
                std::fprintf(stderr, "round %d: the sound at %s next to frame %u at %s starts at sample %d and not at %d (%d samples); %d frames, %d samples in the clip\n",
                             round, std::to_string(time).c_str(), beside->number, std::to_string(beside->time).c_str(),
                             static_cast<int>(stray_sound.indexOf(kSounds[0][0])), heard.start, heard.samples,
                             static_cast<int>(actual.size()), static_cast<int>(stray_sound.size()));
            }
        }
        const int wanted = static_cast<int>(expected.size() - held.size());
        const std::vector<uint32_t> in_order(expected.begin(), expected.end());
        /* With rising frames the index is in frame order. Else only which numbers it holds is compared here. */
        if (!all_rising) std::sort(actual.begin(), actual.end());
        const bool index_ok = placeholders == wanted && actual == in_order;
        std::string late;   /* the first lost frame of the clip that has a wrong time */
        for (const Hole & hole : holes)
        {
            if (hole.numbers.empty()) continue;
            ++(hole.rising ? rising_holes : other_holes);
            uint64_t earliest = hole.earliest;
            for (const uint32_t n : hole.numbers)
            {
                const auto entry = times.find(n);
                if (entry == times.end()) break;   /* a wrong index, counted above */
                const uint64_t time = entry->second;
                const bool ok = hole.rising ? time >= earliest && time <= hole.latest : time == found.at(n);
                if (!ok && late.empty())
                    late = ", WRONG TIME " + std::to_string(n) + "@" + std::to_string(time) + " in a hole from "
                        + std::to_string(hole.earliest) + " to " + std::to_string(hole.latest);
                earliest = time;
            }
        }
        wrong_index += index_ok ? 0 : 1;
        wrong_made += made == wanted ? 0 : 1;
        wrong_times += late.empty() ? 0 : 1;
        if (index_ok && made == wanted && late.empty()) continue;
        std::string disk;
        for (const auto & file : files)
        {
            disk += "{ ";
            for (const DiskFrame & frame : file)
                disk += (frame.damaged ? "! " : "") + std::to_string(frame.number) + "@" + std::to_string(frame.time) + " ";
            disk += "} ";
        }
        std::fprintf(stderr, "round %d on disk %sretagged %u: %d made, %d kept, expected %d%s%s\n", round, disk.c_str(), retag, made,
                     placeholders, wanted, index_ok ? "" : ", WRONG INDEX", late.c_str());
    }
    std::fprintf(stderr, "clips with runs: %d, runs left out: %d, clips in frame order: %d, holes: %d rising (%d with two runs), %d other\n",
                 with_runs, left_out, in_frame_order, rising_holes, overlapped_holes, other_holes);
    std::fprintf(stderr, "wrong index: %d, wrong count made: %d, clips with a wrong time: %d\n", wrong_index, wrong_made, wrong_times);
    std::fprintf(stderr, "sounds checked: %d, at a shared time: %d, by time: %d, pushed: %d, wrong: %d\n", sounds_checked, sounds_shared,
                 sounds_by_time, sounds_pushed, wrong_sound);
    std::fprintf(stderr, "by time: %d, behind the last frame: %d, wrong: %d; sounds with a time of their own: %d, behind the last frame: %d, wrong: %d\n",
                 sounds_by_time, sounds_past_the_end, wrong_by_time, strays, strays_past_the_end, wrong_strays);
    ASSERT_TRUE(with_runs > 16);
    ASSERT_TRUE(left_out > 4);
    ASSERT_TRUE(in_frame_order > 16);
    ASSERT_TRUE(overlapped_holes > 8);
    ASSERT_TRUE(other_holes > 4);
    ASSERT_EQ(0, wrong_index);
    ASSERT_EQ(0, wrong_made);
    ASSERT_EQ(0, wrong_times);
    ASSERT_TRUE(sounds_checked > 60);
    ASSERT_TRUE(sounds_shared > 16);
    ASSERT_EQ(0, wrong_sound);
    ASSERT_TRUE(sounds_by_time - sounds_past_the_end > 16);
    ASSERT_EQ(0, wrong_by_time);
    ASSERT_TRUE(strays - strays_past_the_end > 60);
    ASSERT_EQ(0, wrong_strays);
}

/* Round r3, point 5: no memory for the sort. The object still knows every file, so freeing it closes the last one too. */
TEST(UpstreamSyncHardening, FailedIndexSortLeavesNoFileOpen)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeFrameFiles(dir, { { { 0, 42000 }, { 1, 2000 } }, onTime({ 2 }) }));   /* out of order: needs the buffer */
    {
        mlvFailNextFrameIndexSortForTesting();
        SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
        ASSERT_EQ(static_cast<int>(MLV_ERR_IO), clip.err());
        ASSERT_TRUE(std::string(clip.message()).find("Out of memory") != std::string::npos);
        ASSERT_EQ(2, static_cast<int>(clip.video()->filenum));
    }
    ASSERT_TRUE(QFile::remove(sequenceFilePath(dir, 0)));   /* Windows removes no file that is still open */
}

/* Round r3, point 4, a limit: the first frame behind the empty file has bytes, but they are no picture. The preview takes
 * the first frame with bytes. Before this PR no clip with an empty companion file opened at all. */
TEST(UpstreamSyncHardening, PreviewOpenPastAnEmptyCompanionFileTakesTheFirstFrameWithBytes)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeFrameFiles(dir, { {}, {}, onTime({ 2 }) }));
    ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(dir, 1),
                                   syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, 2)
                                       + syntheticVidfBlock(QByteArray(3, '\x55'), 2, sequenceFrameTime(2)) + numberedFrame(3)));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_PREVIEW);
    std::fprintf(stderr, "preview open: error=%d frames=%d message=%s\n", clip.err(), static_cast<int>(clip.video()->frames),
                 clip.message());
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(std::string("2 "), listed(indexedNumbers(clip)));
}

/* H. */
TEST(UpstreamSyncHardening, PreviewOpenPastAnEmptyCompanionFileSkipsAFrameWithoutData)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeFrameFiles(dir, { {}, {}, { { 1, 42000, false }, { 2, 82000, false } }, onTime({ 4, 5 }) }));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_PREVIEW);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(kSyntheticPackedSize, clip.indexedFrameSize(0));
    ASSERT_EQ(std::string("4 "), listed(indexedNumbers(clip)));
    ASSERT_EQ(3, static_cast<int>(clip.video()->video_index[0].chunk_num));
}

TEST(UpstreamSyncHardening, PreviewOpenWithNoPictureAtAllStillOpens)
{
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(writeFrameFiles(dir, { {}, {}, { { 1, 42000, false }, { 2, 82000, false } } }));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_PREVIEW);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    ASSERT_EQ(1, static_cast<int>(getMlvFrames(clip.video())));
}

/* I. The dark recording's main file holds no frame; its first frame lies in the companion file. The clip has 14 bit, so nothing
 * is lifted: 3000 - 600 + 512 = 2912. Sample 1 is far below its dark sample and ends at 0. */
TEST(UpstreamSyncHardening, ExternalDarkFrameInACompanionFileIsSubtractedFrom14Bit)
{
    const std::size_t pixels = static_cast<std::size_t>(kSyntheticWidth) * kSyntheticHeight;
    std::vector<uint16_t> dark(pixels, 600);
    dark[1] = 5000;
    std::vector<uint16_t> packed(kSyntheticPackedSize / 2u);
    dng_pack_image_bits(packed.data(), dark.data(), kSyntheticWidth, kSyntheticHeight, kSyntheticBitdepth, 0);
    QTemporaryDir darkDir;
    QTemporaryDir dir;
    ASSERT_TRUE(darkDir.isValid() && dir.isValid());
    ASSERT_TRUE(writeFrameFiles(darkDir, { {}, onTime({ 0 }) }));
    ASSERT_TRUE(writeSyntheticClip(sequenceFilePath(darkDir, 0),
                                   syntheticMlviBlock(MLV_VIDEO_CLASS_RAW, 1)
                                       + syntheticVidfBlock(QByteArray(reinterpret_cast<const char *>(packed.data()),
                                                                       static_cast<int>(kSyntheticPackedSize)), 0)));
    ASSERT_TRUE(writeFrameFiles(dir, { onTime({ 0 }) }));
    SyntheticClip clip(sequenceFilePath(dir, kMainFile), MLV_OPEN_FULL);
    ASSERT_EQ(static_cast<int>(MLV_ERR_NONE), clip.err());
    QByteArray darkPath = QDir::toNativeSeparators(sequenceFilePath(darkDir, kMainFile)).toLocal8Bit();
    llrpSetFixRawMode(clip.video(), 1);
    llrpSetFocusPixelMode(clip.video(), 0);
    llrpSetBadPixelMode(clip.video(), 0);
    llrpInitDarkFrameExtFileName(clip.video(), darkPath.data());
    llrpSetDarkFrameMode(clip.video(), 1);   /* DF_EXT */
    std::vector<uint16_t> frame(pixels, 3000);
    applyLLRawProcObject(clip.video(), frame.data(), frame.size() * sizeof(frame[0]));
    ASSERT_EQ(2912, static_cast<int>(frame[0]));
    ASSERT_EQ(0, static_cast<int>(frame[1]));
    ASSERT_EQ(2912, static_cast<int>(frame[pixels - 1u]));
}
