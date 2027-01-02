/*!
 * \file test_mlv_open_info_text.cpp
 * \brief openMlvClip() keeps the text of an INFO block inside mlvObject_t::INFO_STRING:
 *        cut to one byte less than the field, always ended by a zero, and never mixed
 *        with the text of an earlier INFO block.
 *
 * Every clip is bytes this file builds and writes into a QTemporaryDir. No footage is
 * read. The cache is stopped before each open, so no worker thread starts, and no frame
 * is decoded.
 */

#include "../common/minitest.h"

extern "C" {
#include "../../src/mlv/video_mlv.h"
}

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QString>
#include <QTemporaryDir>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace {

const std::size_t kFieldSize = sizeof(mlvObject_t::INFO_STRING);
const std::size_t kFieldEnd = offsetof(mlvObject_t, INFO_STRING) + kFieldSize;
/* The guard range: every byte from the end of INFO_STRING up to dark_frame_offset (padding and camid). */
const std::size_t kGuardSize = offsetof(mlvObject_t, dark_frame_offset) - kFieldEnd;

/* No row builds a longer text. An uncut read of this many bytes ends inside camid, which nothing reads during these
 * opens or the close, so the unrepaired code fails a comparison instead of crashing. */
const int kLongestText = 320;
static_assert(offsetof(mlvObject_t, INFO_STRING) + kLongestText <= offsetof(mlvObject_t, dark_frame_offset),
              "the longest INFO text of this file must end before dark_frame_offset");

const int kFrames = 3;
const uint32_t kIsoValue = 1600u;

template <typename Header>
QByteArray headerBytes(const Header & header)
{
    return QByteArray(reinterpret_cast<const char *>(&header), static_cast<int>(sizeof header));
}

QByteArray mlviBlock()
{
    mlv_file_hdr_t header;
    std::memset(&header, 0, sizeof header);
    std::memcpy(header.fileMagic, "MLVI", 4);
    header.blockSize = static_cast<uint32_t>(sizeof header);
    std::memcpy(header.versionString, "v2.0", 4);
    header.fileCount = 1;
    header.videoClass = MLV_VIDEO_CLASS_RAW;
    header.videoFrameCount = kFrames;
    header.sourceFpsNom = 25000;
    header.sourceFpsDenom = 1000;
    return headerBytes(header);
}

QByteArray rawiBlock()
{
    mlv_rawi_hdr_t rawi;
    std::memset(&rawi, 0, sizeof rawi);
    std::memcpy(rawi.blockType, "RAWI", 4);
    rawi.blockSize = static_cast<uint32_t>(sizeof rawi);
    rawi.timestamp = 1000;
    rawi.xRes = 8;
    rawi.yRes = 8;
    rawi.raw_info.api_version = 1;
    rawi.raw_info.width = 8;
    rawi.raw_info.height = 8;
    rawi.raw_info.pitch = 14;
    rawi.raw_info.frame_size = 112;
    rawi.raw_info.bits_per_pixel = 14;
    rawi.raw_info.black_level = 512;
    rawi.raw_info.white_level = 15000;
    rawi.raw_info.active_area.y2 = 8;
    rawi.raw_info.active_area.x2 = 8;
    rawi.raw_info.cfa_pattern = 0x02010100;
    rawi.raw_info.calibration_illuminant1 = 21;
    return headerBytes(rawi);
}

QByteArray infoBlock(const QByteArray & text)
{
    mlv_info_hdr_t info;
    std::memset(&info, 0, sizeof info);
    std::memcpy(info.blockType, "INFO", 4);
    info.blockSize = static_cast<uint32_t>(sizeof info) + static_cast<uint32_t>(text.size());
    info.timestamp = 1100;
    return headerBytes(info) + text;
}

QByteArray disoBlock()
{
    mlv_diso_hdr_t diso;
    std::memset(&diso, 0, sizeof diso);
    std::memcpy(diso.blockType, "DISO", 4);
    diso.blockSize = static_cast<uint32_t>(sizeof diso);
    diso.timestamp = 1200;
    diso.isoValue = kIsoValue;
    return headerBytes(diso);
}

/* One frame of 112 bytes: 8x8 pixels of 14 bit. */
const uint32_t kFrameSize = 112u;

QByteArray vidfBlock(uint32_t number)
{
    mlv_vidf_hdr_t vidf;
    std::memset(&vidf, 0, sizeof vidf);
    std::memcpy(vidf.blockType, "VIDF", 4);
    vidf.blockSize = static_cast<uint32_t>(sizeof vidf) + kFrameSize;
    vidf.timestamp = 2000u + 40000u * number;
    vidf.frameNumber = number;
    return headerBytes(vidf) + QByteArray(static_cast<int>(kFrameSize), '\x11');
}

/* A text without any zero. The period is 7, so byte n + 256 never equals byte n. */
QByteArray filledText(int size)
{
    QByteArray text(size, 'A');
    for (int i = 0; i < size; ++i) text[i] = static_cast<char>('A' + i % 7);
    return text;
}

class OpenedClip
{
public:
    explicit OpenedClip(const QString & path, int open_mode)
        : m_video(initMlvObject())
        , m_err(MLV_ERR_NONE)
    {
        std::memset(m_message, 0, sizeof m_message);
        std::memcpy(m_guard_before, guard(), sizeof m_guard_before);
        mlvCacheSetStop(m_video, 1); /* before the open: no cache worker starts */
        QByteArray native = QDir::toNativeSeparators(path).toLocal8Bit();
        m_err = openMlvClip(m_video, native.data(), open_mode, m_message);
    }

    ~OpenedClip() { freeMlvObject(m_video); }

    OpenedClip(const OpenedClip &) = delete;
    OpenedClip & operator=(const OpenedClip &) = delete;

    int err() const { return m_err; }
    const char * message() const { return m_message; }
    const mlvObject_t * video() const { return m_video; }
    const unsigned char * field() const { return bytes() + offsetof(mlvObject_t, INFO_STRING); }

    /* Distance from the end of INFO_STRING to the first byte the open changed behind it, or -1. */
    int firstChangedGuardByte() const
    {
        for (std::size_t n = 0; n < kGuardSize; ++n)
        {
            if (guard()[n] != m_guard_before[n]) return static_cast<int>(n);
        }
        return -1;
    }

private:
    const unsigned char * bytes() const { return reinterpret_cast<const unsigned char *>(m_video); }
    const unsigned char * guard() const { return bytes() + kFieldEnd; }

    mlvObject_t * m_video;
    int m_err;
    char m_message[256];
    unsigned char m_guard_before[kGuardSize];
};

/* Builds a clip with one INFO block per entry of `texts`, opens it, and reports every deviation at once.
 * `expected` is the text the field must hold; the rest of the field must be zero. */
void checkInfoTexts(int line, const std::vector<QByteArray> & texts, const QByteArray & expected, int open_mode)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());

    QByteArray clip = mlviBlock() + rawiBlock();
    for (const QByteArray & text : texts)
    {
        ASSERT_TRUE(text.size() <= kLongestText);
        clip += infoBlock(text);
    }
    clip += disoBlock();
    uint64_t blockOffsets[kFrames];
    for (int f = 0; f < kFrames; ++f)
    {
        blockOffsets[f] = static_cast<uint64_t>(clip.size());
        clip += vidfBlock(static_cast<uint32_t>(f));
    }

    const QString path = temporary.filePath("info-text.testclip");
    {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(static_cast<int64_t>(clip.size()), static_cast<int64_t>(file.write(clip)));
    }

    const OpenedClip opened(path, open_mode);
    const mlvObject_t * video = opened.video();
    std::ostringstream problems;
    auto expectNumber = [&](const std::string & what, uint64_t want, uint64_t got) {
        minitest::note_assertion();
        if (want != got) problems << "; " << what << ": expected " << want << ", got " << got;
    };

    /* The headers are packed, so every field is passed on as a plain copy. */
    expectNumber("open result", static_cast<uint64_t>(MLV_ERR_NONE), static_cast<uint64_t>(opened.err()));
    if (opened.err() != MLV_ERR_NONE) problems << " (" << opened.message() << ")";

    minitest::note_assertion();
    const int changed = opened.firstChangedGuardByte();
    if (changed >= 0) problems << "; the open wrote behind INFO_STRING, first changed guard byte " << changed;

    /* This byte first and on its own: without a zero here the field is not a string. */
    expectNumber("last byte of INFO_STRING", 0u, opened.field()[kFieldSize - 1]);

    QByteArray wanted(expected);
    wanted.append(QByteArray(static_cast<int>(kFieldSize) - expected.size(), '\0'));
    minitest::note_assertion();
    for (std::size_t n = 0; n < kFieldSize; ++n)
    {
        const unsigned want = static_cast<unsigned char>(wanted.at(static_cast<int>(n)));
        const unsigned got = opened.field()[n];
        if (want != got)
        {
            problems << "; INFO_STRING byte " << n << ": expected " << want << ", got " << got;
            break;
        }
    }

    expectNumber("INFO.blockSize", sizeof(mlv_info_hdr_t) + static_cast<uint64_t>(texts.back().size()),
                 video->INFO.blockSize);

    if (open_mode == MLV_OPEN_FULL && opened.err() == MLV_ERR_NONE)
    {
        expectNumber("DISO.isoValue", kIsoValue, video->DISO.isoValue);
        expectNumber("index_damage_regions", 0u, video->index_damage_regions);
        expectNumber("frames", static_cast<uint64_t>(kFrames), video->frames);
        for (uint32_t f = 0; f < static_cast<uint32_t>(kFrames) && f < video->frames; ++f)
        {
            const std::string frame = "frame " + std::to_string(f) + " ";
            const frame_index_t & entry = video->video_index[f];
            expectNumber(frame + "block_offset", blockOffsets[f], entry.block_offset);
            expectNumber(frame + "frame_offset", blockOffsets[f] + sizeof(mlv_vidf_hdr_t), entry.frame_offset);
            expectNumber(frame + "frame_size", kFrameSize, entry.frame_size);
            expectNumber(frame + "frame_number", f, entry.frame_number);
        }
    }

    const std::string found = problems.str();
    if (!found.empty()) minitest::fail(__FILE__, line, "INFO text of the opened clip", found.substr(2));
}

const QByteArray kFirstText = filledText(39) + QByteArray(1, '\0'); /* 40 bytes with the zero */

} // namespace

/* I1: a text longer than the field. */
TEST(MlvOpenInfoText, I1_LongTextIsCutFullOpen)
{
    checkInfoTexts(__LINE__, {filledText(kLongestText)}, filledText(255), MLV_OPEN_FULL);
}

TEST(MlvOpenInfoText, I1_LongTextIsCutPreviewOpen)
{
    checkInfoTexts(__LINE__, {filledText(kLongestText)}, filledText(255), MLV_OPEN_PREVIEW);
}

/* I2: the edge of the field. 256 bytes fit, but leave no room for the zero. */
TEST(MlvOpenInfoText, I2_Text256WithoutZeroIsCut)
{
    checkInfoTexts(__LINE__, {filledText(256)}, filledText(255), MLV_OPEN_FULL);
}

TEST(MlvOpenInfoText, I2_Text257WithoutZeroIsCut)
{
    checkInfoTexts(__LINE__, {filledText(257)}, filledText(255), MLV_OPEN_FULL);
}

/* I3: a second INFO block replaces the text of the first one completely. */
TEST(MlvOpenInfoText, I3a_ShorterSecondTextKeepsNoTail)
{
    checkInfoTexts(__LINE__, {kFirstText, QByteArray("xy")}, QByteArray("xy"), MLV_OPEN_FULL);
}

TEST(MlvOpenInfoText, I3b_SecondBlockWithoutTextClearsTheField)
{
    checkInfoTexts(__LINE__, {kFirstText, QByteArray()}, QByteArray(), MLV_OPEN_FULL);
}

/* I4, control: single texts that always fitted. */
TEST(MlvOpenInfoText, I4_NoText)
{
    checkInfoTexts(__LINE__, {QByteArray()}, QByteArray(), MLV_OPEN_FULL);
}

TEST(MlvOpenInfoText, I4_FiveBytesAndZero)
{
    checkInfoTexts(__LINE__, {filledText(5) + QByteArray(1, '\0')}, filledText(5), MLV_OPEN_FULL);
}

TEST(MlvOpenInfoText, I4_TwoHundredBytesHalfZero)
{
    checkInfoTexts(__LINE__, {filledText(100) + QByteArray(100, '\0')}, filledText(100), MLV_OPEN_FULL);
}

TEST(MlvOpenInfoText, I4_Text254AndZero)
{
    checkInfoTexts(__LINE__, {filledText(254) + QByteArray(1, '\0')}, filledText(254), MLV_OPEN_FULL);
}

TEST(MlvOpenInfoText, I4_Text255WithoutZero)
{
    checkInfoTexts(__LINE__, {filledText(255)}, filledText(255), MLV_OPEN_FULL);
}
