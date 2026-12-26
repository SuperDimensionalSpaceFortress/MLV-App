/* DARKFRAME-RENDER-REOPEN-LOSES-CORRECTION-1: a chosen dark frame is applied to every frame, or the failure is visible.
 *
 * Every clip is written by this file into a QTemporaryDir: 64x48, 14 bit, uncompressed, and, as in
 * test_upstream_sync_hardening.cpp, without a real clip extension. No footage is read. The dark frame has a pattern
 * that is easy to see and one hot pixel the clip has too. The expected samples are computed here (clip - dark + dark
 * black level, clamped), never taken from another render. "The open fails" is a renamed file, so no test seam is
 * needed. The internal dark frame that can never be read is a DARK block of exactly sizeof(mlv_dark_hdr_t): the clip
 * opens, and the load then reads 0 bytes.
 *
 * BatchRunner::run takes only files with the real clip extension, so the rendered batch export is not run here: its
 * step is pinned in the source (ARenderedBatchExportChecksTheDarkFrameBeforeItsPlan). */
#include "../common/minitest.h"
#include "../common/repo_paths.h"
#include "mlv_pipeline_fixture.h"

#include "../../src/batch/BatchContext.h"
#include "../../src/batch/BatchLogger.h"
#include "../../src/batch/BatchTypes.h"
#include "../../src/batch/CdngSequenceExport.h"
#include "../../src/dng/dng.h"
extern "C" {
#include "../../src/mlv/video_mlv.h"
#include "../../src/mlv/llrawproc/llrawproc.h"
}

#include <QByteArray>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

const int kWidth = 64;
const int kHeight = 48;
const int kBits = 14;
const int kBlack = 2048;
const int kWhite = 15000;
const uint32_t kFrames = 3;
const int kHotX = 20;
const int kHotY = 20;
const int kHot = 8000;
const std::size_t kPixels = static_cast<std::size_t>(kWidth) * static_cast<std::size_t>(kHeight);

const char * const kClip = "clip.testclip";
const char * const kDarkA = "dark-a.testclip";
const char * const kDarkB = "dark-b.testclip";

typedef std::vector<uint16_t> Samples;

/* About 950 above black, so the hot pixel is more than the 2 EV above its neighbours that the bad-pixel search asks for. */
Samples clipSamples(uint32_t frame)
{
    Samples out(kPixels);
    for (int y = 0; y < kHeight; ++y)
        for (int x = 0; x < kWidth; ++x)
        {
            int value = 3000 +(x * 7 + y * 13 + static_cast<int>(frame) * 5) % 200;
            if (x == kHotX && y == kHotY) value += kHot;
            out[static_cast<std::size_t>(y * kWidth + x)] = static_cast<uint16_t>(value);
        }
    return out;
}

/* `seed` tells two dark frames apart; both carry the hot pixel. */
Samples darkSamples(int seed)
{
    Samples out(kPixels);
    for (int y = 0; y < kHeight; ++y)
        for (int x = 0; x < kWidth; ++x)
        {
            int value = kBlack + ((x + seed) % 8) * 40 + (y % 6) * 10 + seed * 100;
            if (x == kHotX && y == kHotY) value += kHot;
            out[static_cast<std::size_t>(y * kWidth + x)] = static_cast<uint16_t>(value);
        }
    return out;
}

Samples corrected(const Samples & clip, const Samples & dark)
{
    Samples out(kPixels);
    const int ceiling = (1 << kBits) - 1;
    for (std::size_t i = 0; i < kPixels; ++i)
    {
        const int value = static_cast<int>(clip[i]) - static_cast<int>(dark[i]) + kBlack;
        out[i] = static_cast<uint16_t>(value < 0 ? 0 : (value > ceiling ? ceiling : value));
    }
    return out;
}

QByteArray packed(const Samples & samples)
{
    const std::size_t bytes = kPixels * static_cast<std::size_t>(kBits) / 8u;
    std::vector<uint16_t> in(samples);
    in.resize(kPixels + 16u, 0);
    std::vector<uint16_t> out(bytes / 2u + 16u, 0);
    dng_pack_image_bits(out.data(), in.data(), kWidth, kHeight, static_cast<uint32_t>(kBits), 0);
    return QByteArray(reinterpret_cast<const char *>(out.data()), static_cast<int>(bytes));
}

template <typename Header>
Header header(const char * type)
{
    Header h;
    std::memset(&h, 0, sizeof h);
    std::memcpy(&h, type, 4);
    h.blockSize = static_cast<uint32_t>(sizeof h);
    return h;
}

template <typename Header>
void append(QByteArray * out, const Header & h)
{
    out->append(reinterpret_cast<const char *>(&h), static_cast<int>(sizeof h));
}

/* DARK block for a clip: with its samples, or (samples == nullptr) with no data at all, which opens and cannot be read. */
QByteArray darkBlock(const Samples * samples)
{
    mlv_dark_hdr_t dark = header<mlv_dark_hdr_t>("DARK");
    const QByteArray data = samples ? packed(*samples) : QByteArray();
    dark.blockSize += static_cast<uint32_t>(data.size());
    dark.timestamp = 0xFFFFFFFFFFFFFFFFull;
    dark.samplesAveraged = 1;
    dark.cameraModel = 0x80000285u;
    dark.xRes = static_cast<uint16_t>(kWidth);
    dark.yRes = static_cast<uint16_t>(kHeight);
    dark.rawWidth = static_cast<uint32_t>(kWidth);
    dark.rawHeight = static_cast<uint32_t>(kHeight);
    dark.bits_per_pixel = static_cast<uint32_t>(kBits);
    dark.black_level = static_cast<uint32_t>(kBlack);
    dark.white_level = static_cast<uint32_t>(kWhite);
    dark.sourceFpsNom = 25000;
    dark.sourceFpsDenom = 1000;
    QByteArray out;
    append(&out, dark);
    out.append(data);
    return out;
}

QByteArray clipBytes(const std::vector<Samples> & frames, const QByteArray & extraBlock = QByteArray())
{
    QByteArray out;
    mlv_file_hdr_t mlvi = header<mlv_file_hdr_t>("MLVI");
    std::memcpy(mlvi.versionString, "v2.0", 4);
    mlvi.fileCount = 1;
    mlvi.videoClass = MLV_VIDEO_CLASS_RAW;
    mlvi.videoFrameCount = static_cast<uint32_t>(frames.size());
    mlvi.sourceFpsNom = 25000;
    mlvi.sourceFpsDenom = 1000;
    append(&out, mlvi);

    mlv_rawi_hdr_t rawi = header<mlv_rawi_hdr_t>("RAWI");
    rawi.timestamp = 1000;
    rawi.xRes = static_cast<uint16_t>(kWidth);
    rawi.yRes = static_cast<uint16_t>(kHeight);
    rawi.raw_info.api_version = 1;
    rawi.raw_info.width = kWidth;
    rawi.raw_info.height = kHeight;
    rawi.raw_info.pitch = kWidth * kBits / 8;
    rawi.raw_info.frame_size = kWidth * kHeight * kBits / 8;
    rawi.raw_info.bits_per_pixel = kBits;
    rawi.raw_info.black_level = kBlack;
    rawi.raw_info.white_level = kWhite;
    rawi.raw_info.active_area.x2 = kWidth;
    rawi.raw_info.active_area.y2 = kHeight;
    rawi.raw_info.cfa_pattern = 0x02010100;
    rawi.raw_info.calibration_illuminant1 = 21;
    append(&out, rawi);

    mlv_idnt_hdr_t idnt = header<mlv_idnt_hdr_t>("IDNT");
    idnt.timestamp = 1001;
    std::memcpy(idnt.cameraName, "Canon EOS 5D Mark III", 21);
    idnt.cameraModel = 0x80000285u;
    append(&out, idnt);

    mlv_expo_hdr_t expo = header<mlv_expo_hdr_t>("EXPO");
    expo.timestamp = 1002;
    expo.isoValue = 100;
    expo.isoAnalog = 100;
    expo.shutterValue = 20000;
    append(&out, expo);

    mlv_lens_hdr_t lens = header<mlv_lens_hdr_t>("LENS");
    lens.timestamp = 1003;
    lens.focalLength = 50;
    lens.aperture = 280;
    append(&out, lens);

    mlv_wbal_hdr_t wbal = header<mlv_wbal_hdr_t>("WBAL");
    wbal.timestamp = 1004;
    append(&out, wbal);

    mlv_rtci_hdr_t rtci = header<mlv_rtci_hdr_t>("RTCI");
    rtci.timestamp = 1005;
    rtci.tm_mday = 1;
    rtci.tm_year = 120;
    append(&out, rtci);

    out.append(extraBlock);

    for (std::size_t f = 0; f < frames.size(); ++f)
    {
        const QByteArray data = packed(frames[f]);
        mlv_vidf_hdr_t vidf = header<mlv_vidf_hdr_t>("VIDF");
        vidf.blockSize += static_cast<uint32_t>(data.size());
        vidf.timestamp = 2000 + static_cast<uint64_t>(f) * 40000u;
        vidf.frameNumber = static_cast<uint32_t>(f);
        append(&out, vidf);
        out.append(data);
    }
    return out;
}

bool writeFile(const QString & path, const QByteArray & bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return file.write(bytes) == static_cast<qint64>(bytes.size());
}

std::vector<Samples> clipFrames()
{
    std::vector<Samples> frames;
    for (uint32_t f = 0; f < kFrames; ++f) frames.push_back(clipSamples(f));
    return frames;
}

uint64_t fnv(const void * data, std::size_t bytes, uint64_t hash = 1469598103934665603ull)
{
    const unsigned char * p = static_cast<const unsigned char *>(data);
    for (std::size_t i = 0; i < bytes; ++i) hash = (hash ^ p[i]) * 1099511628211ull;
    return hash;
}

/* A clip, its dark frames and an open fixture with every raw fix but the dark frame off. */
struct Rig
{
    QTemporaryDir dir;
    MlvPipelineFixture fixture;

    QString path(const char * name) const { return QDir(dir.path()).filePath(QString::fromLatin1(name)); }

    static QByteArray native(const QString & path) { return QDir::toNativeSeparators(path).toLocal8Bit(); }

    void open(const QByteArray & darkBlockBytes = QByteArray())
    {
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(writeFile(path(kClip), clipBytes(clipFrames(), darkBlockBytes)));
        writeDark(kDarkA, 0);
        writeDark(kDarkB, 3);
        QString error;
        if (!fixture.openClipFile(path(kClip), &error))
            minitest::fail(__FILE__, __LINE__, "openClipFile", error.toStdString());
        quiet(fixture.video());
    }

    void writeDark(const char * name, int seed)
    {
        ASSERT_TRUE(writeFile(path(name), clipBytes(std::vector<Samples>(1, darkSamples(seed)))));
    }

    static void quiet(mlvObject_t * video)
    {
        llrpSetFixRawMode(video, 1);
        llrpSetVerticalStripeMode(video, 0);
        llrpSetFocusPixelMode(video, 0);
        llrpSetBadPixelMode(video, 0);
        llrpSetPatternNoiseMode(video, 0);
        llrpSetChromaSmoothMode(video, 0);
        llrpSetDualIsoMode(video, 0);
    }

    mlvObject_t * video() const { return fixture.video(); }

    int validate(const char * name)
    {
        char message[256] = { 0 };
        QByteArray bytes = native(path(name));
        return llrpValidateExtDarkFrame(video(), bytes.data(), message);
    }

    void setName(const char * name)
    {
        QByteArray bytes = native(path(name));
        llrpInitDarkFrameExtFileName(video(), bytes.data());
    }

    /* What the GUI and the receipt do for a chosen file. */
    void choose(const char * name)
    {
        ASSERT_EQ(0, validate(name));
        setName(name);
    }

    void hide(const char * name)
    {
        ASSERT_TRUE(QFile::rename(path(name), path(name) + QStringLiteral(".away")));
    }

    void putBack(const char * name)
    {
        ASSERT_TRUE(QFile::rename(path(name) + QStringLiteral(".away"), path(name)));
    }

    static Samples render(mlvObject_t * video, uint32_t frame)
    {
        resetMlvCache(video);
        resetMlvCachedFrame(video);
        Samples out(kPixels);
        int shift = 0;
        ASSERT_EQ(0, getMlvRawFrameProcessedUint16(video, frame, out.data(), &shift));
        return out;
    }

    Samples render(uint32_t frame) { return render(video(), frame); }
};

/* The first sample that differs, so a failure says what was rendered instead of two vectors. */
std::string difference(const Samples & expected, const Samples & actual)
{
    if (expected.size() != actual.size()) return "size";
    std::size_t count = 0;
    std::size_t first = 0;
    for (std::size_t i = 0; i < expected.size(); ++i)
        if (expected[i] != actual[i] && count++ == 0) first = i;
    if (count == 0) return std::string();
    char text[160];
    std::snprintf(text, sizeof text, "%u samples differ, first x=%u y=%u expected=%u actual=%u",
                  static_cast<unsigned>(count), static_cast<unsigned>(first % static_cast<std::size_t>(kWidth)),
                  static_cast<unsigned>(first / static_cast<std::size_t>(kWidth)),
                  static_cast<unsigned>(expected[first]), static_cast<unsigned>(actual[first]));
    return text;
}

#define ASSERT_SAMPLES(EXPECTED, ACTUAL) ASSERT_EQ(std::string(), difference((EXPECTED), (ACTUAL)))

struct BatchScope
{
    const bool batchMode = BatchContext::isBatchMode();
    const bool skipErrors = BatchContext::skipErrors();
    const bool hadAsync = qEnvironmentVariableIsSet("MLVAPP_CDNG_EXPORT_ASYNC_WRITER");
    const QByteArray async = qgetenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER");

    BatchScope(const QString & logPath, bool skip, bool asyncWriter)
    {
        BatchContext::setBatchMode(true);
        BatchContext::setSkipErrors(skip);
        BatchLogger::init(logPath);
        qputenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER", asyncWriter ? "1" : "0");
    }
    ~BatchScope()
    {
        BatchLogger::shutdown();
        BatchContext::setBatchMode(batchMode);
        BatchContext::setSkipErrors(skipErrors);
        if (hadAsync) qputenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER", async);
        else qunsetenv("MLVAPP_CDNG_EXPORT_ASYNC_WRITER");
    }
};

ProcessResult exportCdng(Rig & rig, const QString & out, int codec = CODEC_CDNG, bool audio = false)
{
    return CdngSequenceExport::exportCdngSequence(
        rig.video(), out, QStringLiteral("D"), codec, CODEC_CNDG_DEFAULT, 1, kFrames,
        STRETCH_H_100, STRETCH_V_100, audio, true);
}

/* One second of silence, as the opener leaves it; the clip owns and frees the buffer. */
void addSound(mlvObject_t * video)
{
    video->MLVI.audioClass = 1;
    video->WAVI = header<mlv_wavi_hdr_t>("WAVI");
    video->WAVI.format = 1;
    video->WAVI.channels = 2;
    video->WAVI.samplingRate = 48000;
    video->WAVI.bytesPerSecond = 192000;
    video->WAVI.blockAlign = 4;
    video->WAVI.bitsPerSample = 16;
    video->audios = 1;
    video->audio_size = 192000;
    video->audio_data = static_cast<uint8_t *>(std::calloc(1, 192000 + 64));
}

int filesUnder(const QString & root)
{
    int count = 0;
    QDirIterator it(root, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) { it.next(); ++count; }
    return count;
}

QString readText(const QString & path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return QString();
    return QString::fromUtf8(file.readAll());
}

/* One llrawproc run on this thread; returns whether it lacked its dark frame. */
int runFixes(mlvObject_t * video)
{
    Samples frame = clipSamples(0);
    applyLLRawProcObject(video, frame.data(), frame.size() * sizeof(uint16_t));
    return llrpDarkFrameLoadFailedForCurrentThread();
}

/* Sends this process's stderr to a file while it lives. */
struct StderrCapture
{
#ifdef _WIN32
    static int dupFd(int fd) { return _dup(fd); }
    static int dup2Fd(int from, int to) { return _dup2(from, to); }
    static int closeFd(int fd) { return _close(fd); }
    static int fdOf(FILE * file) { return _fileno(file); }
#else
    static int dupFd(int fd) { return dup(fd); }
    static int dup2Fd(int from, int to) { return dup2(from, to); }
    static int closeFd(int fd) { return close(fd); }
    static int fdOf(FILE * file) { return fileno(file); }
#endif
    int saved = -1;

    explicit StderrCapture(const QByteArray & path)
    {
        FILE * const file = std::fopen(path.constData(), "wb");
        if (!file) return;
        std::fflush(stderr);
        saved = dupFd(fdOf(stderr));
        dup2Fd(fdOf(file), fdOf(stderr));
        std::fclose(file);
    }
    ~StderrCapture()
    {
        if (saved < 0) return;
        std::fflush(stderr);
        dup2Fd(saved, fdOf(stderr));
        closeFd(saved);
    }
};

} // namespace

/* Row 1: the file was validated, so its loaded copy is what the first render uses. */
TEST(DarkFrameLoadFailure, AValidatedDarkFrameIsAppliedWhenItsFileIsGoneAtTheFirstRender)
{
    Rig rig;
    rig.open();
    rig.choose(kDarkA);
    llrpSetDarkFrameMode(rig.video(), 1);
    rig.hide(kDarkA);
    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(0)), rig.render(0));
    ASSERT_SAMPLES(corrected(clipSamples(1), darkSamples(0)), rig.render(1));
}

/* Row 2: off takes effect at once, and on again needs no open. */
TEST(DarkFrameLoadFailure, SwitchingOffAndOnAgainNeedsNoOpen)
{
    Rig rig;
    rig.open();
    rig.choose(kDarkA);
    llrpSetDarkFrameMode(rig.video(), 1);
    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(0)), rig.render(0));
    llrpSetDarkFrameMode(rig.video(), 0);
    rig.hide(kDarkA);
    ASSERT_SAMPLES(clipSamples(0), rig.render(0));
    llrpSetDarkFrameMode(rig.video(), 1);
    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(0)), rig.render(0));
}

/* Row 3: validating another file does not touch the correction in use. */
TEST(DarkFrameLoadFailure, ValidatingAnotherFileLeavesTheActiveDarkFrameAlone)
{
    Rig rig;
    rig.open();
    rig.choose(kDarkA);
    llrpSetDarkFrameMode(rig.video(), 1);
    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(0)), rig.render(0));
    const uint16_t * const data = rig.video()->llrawproc->dark_frame_data;
    const uint32_t version = rig.video()->llrawproc->dark_frame_version;
    ASSERT_TRUE(data != nullptr);

    ASSERT_EQ(0, rig.validate(kDarkB));
    ASSERT_TRUE(rig.video()->llrawproc->dark_frame_data == data);
    ASSERT_EQ(version, rig.video()->llrawproc->dark_frame_version);
    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(0)), rig.render(0));
    ASSERT_TRUE(rig.video()->llrawproc->dark_frame_data == data);
    ASSERT_EQ(version, rig.video()->llrawproc->dark_frame_version);

    rig.setName(kDarkB);
    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(3)), rig.render(0));
}

/* Row 4: the bad-pixel map searched on an uncorrected frame is not kept for the corrected ones. */
TEST(DarkFrameLoadFailure, AFailedFirstFrameLeavesNoBadPixelMapBehind)
{
    Rig rig;
    rig.open();
    rig.hide(kDarkA);
    rig.setName(kDarkA);
    llrpSetDarkFrameMode(rig.video(), 1);
    llrpSetBadPixelMode(rig.video(), 1);
    (void)rig.render(0);
    rig.putBack(kDarkA);
    const Samples second = rig.render(0);

    MlvPipelineFixture fresh;
    QString error;
    ASSERT_TRUE(fresh.openClipFile(rig.path(kClip), &error));
    Rig::quiet(fresh.video());
    QByteArray dark = Rig::native(rig.path(kDarkA));
    llrpInitDarkFrameExtFileName(fresh.video(), dark.data());
    llrpSetDarkFrameMode(fresh.video(), 1);
    llrpSetBadPixelMode(fresh.video(), 1);
    ASSERT_SAMPLES(Rig::render(fresh.video(), 0), second);
}

/* Row 5: a CDNG export never writes a frame without the correction that is switched on. */
TEST(DarkFrameLoadFailure, ACdngExportRefusesEveryFrameWhoseDarkFrameDoesNotLoad)
{
    std::string wrong;
    for (int async = 0; async < 2; ++async)
        for (int skip = 0; skip < 2; ++skip)
        {
            Rig rig;
            rig.open(darkBlock(nullptr));
            ASSERT_EQ(1, llrpGetDarkFrameIntStatus(rig.video()));
            llrpSetDarkFrameMode(rig.video(), 2);
            const QString out = rig.path("out");
            ASSERT_TRUE(QDir().mkpath(out));
            const QString logPath = rig.path("run.log");
            ProcessResult result;
            {
                BatchScope scope(logPath, skip != 0, async != 0);
                result = exportCdng(rig, out);
            }
            std::fprintf(stderr, "ROW5 async=%d skip=%d success=%d exported=%d skipped=%d files=%d error=%s\n", async,
                         skip, result.success ? 1 : 0, result.framesExported, result.framesSkipped, filesUnder(out),
                         result.errorMessage.toLocal8Bit().constData());
            /* Nothing was exported, so the job failed with --skip-errors too. */
            const QString reason = QStringLiteral("dark frame could not be loaded");
            const bool refused = !result.success && result.errorMessage.contains(reason)
                              && (!skip || result.framesSkipped == static_cast<int>(kFrames));
            if (!refused ||result.framesExported != 0 || filesUnder(out) != 0 || !readText(logPath).contains(reason))
                wrong += "async=" + std::to_string(async) + " skip=" + std::to_string(skip) + "; ";
        }
    ASSERT_EQ(std::string(), wrong);
}

/* The sound file is written before the first frame: a refused export leaves an earlier one alone. A pass-through export
 * uses no dark frame and is not refused. */
TEST(DarkFrameLoadFailure, ARefusedCdngExportKeepsTheSoundFileOfAnEarlierOne)
{
    struct Case { int mode; int codec; bool exports; };
    const Case cases[] = { { 2, CODEC_CDNG, false }, { 2, CODEC_CDNG_FAST, true }, { 0, CODEC_CDNG, true } };
    for (const Case & c : cases)
    {
        Rig rig;
        rig.open(darkBlock(nullptr));
        llrpSetDarkFrameMode(rig.video(), c.mode);
        addSound(rig.video());
        ASSERT_TRUE(doesMlvHaveAudio(rig.video()));
        const QString out = rig.path("out");
        const QString wav = out + QStringLiteral("/D/D.wav");
        ASSERT_TRUE(QDir().mkpath(out + QStringLiteral("/D")));
        ASSERT_TRUE(writeFile(wav, QByteArray("earlier")));
        ProcessResult result;
        {
            BatchScope scope(rig.path("run.log"), false, false);
            result = exportCdng(rig, out, c.codec, true);
        }
        ASSERT_EQ(c.exports, result.success);
        ASSERT_EQ(c.exports ? static_cast<int>(kFrames) : 0, result.framesExported);
        ASSERT_EQ(!c.exports, readText(wav) == QStringLiteral("earlier"));
    }
}

/* Row 6, source only (see the file header): the rendered batch export asks for the dark frame before it completes its
 * plan, so before a partial file is reserved and before the encoder starts, and it leaves with exit 4. */
TEST(DarkFrameLoadFailure, ARenderedBatchExportChecksTheDarkFrameBeforeItsPlan)
{
    const QString source = readText(repo_file_path(QStringLiteral("src/batch/BatchRunner.cpp")));
    const int exporter = source.indexOf(QStringLiteral("int BatchRunner::exportRenderedVideoFile("));
    ASSERT_TRUE(exporter >= 0);
    const int graded = source.indexOf(QStringLiteral("ReceiptGradeApplier::applyDebayer( receipt, mlvObject );"), exporter);
    const int prepared = source.indexOf(QStringLiteral("const int darkFrame = llrpPrepareDarkFrameForExport( mlvObject );\n    if( darkFrame < 0 )\n    {"), exporter);
    const int exit4 = source.indexOf(QStringLiteral("renderedPreEncodeExit( 4,"), prepared);
    const int line = source.indexOf(QStringLiteral("[BATCH] ERROR: RENDER_DARK_FRAME_NOT_LOADED clip=%1 source=%2"), prepared);
    const int planned = source.indexOf(QStringLiteral("batchRenderedVideoJobPlanWithMetadata("), exporter);
    ASSERT_TRUE(graded > exporter);
    ASSERT_TRUE(prepared > graded);
    ASSERT_TRUE(exit4 > prepared);
    ASSERT_TRUE(line > exit4);
    ASSERT_TRUE(planned > line);
}

/* Row 7: the MLV export writes no DARK header for data it does not have. */
TEST(DarkFrameLoadFailure, SaveMlvHeadersRefusesADarkFrameThatDoesNotLoad)
{
    Rig rig;
    rig.open(darkBlock(nullptr));
    llrpSetDarkFrameMode(rig.video(), 2);
    QByteArray outPath = Rig::native(rig.path("headers.out"));
    FILE * out = std::fopen(outPath.constData(), "wb");
    ASSERT_TRUE(out != nullptr);
    char message[256] = { 0 };
    const int ret = saveMlvHeaders(rig.video(), out, 0, MLV_FAST_PASS, 1, kFrames, "test", message);
    std::fclose(out);
    std::fprintf(stderr, "ROW7 ret=%d message=%s\n", ret, message);
    ASSERT_EQ(1, ret);
    ASSERT_TRUE(std::string(message).find("dark frame") != std::string::npos);
    ASSERT_EQ(static_cast<qint64>(0), QFile(rig.path("headers.out")).size());
}

/* The flag of the calling thread: one run's result, cleared, saved and restored with the last-run records. */
TEST(DarkFrameLoadFailure, TheThreadFlagTellsWhetherTheLastRunLackedItsDarkFrame)
{
    Rig rig;
    rig.open();
    rig.hide(kDarkA);
    rig.setName(kDarkA);
    ASSERT_EQ(0, runFixes(rig.video())); /* off */
    llrpSetDarkFrameMode(rig.video(), 1);
    ASSERT_EQ(-1, llrpPrepareDarkFrameForExport(rig.video()));
    ASSERT_EQ(0, llrpDarkFrameLoadFailedForCurrentThread()); /* the export check is not a run */
    ASSERT_EQ(1, runFixes(rig.video()));
    llrpSaveLastRunTimingForCurrentThread();
    llrpResetLastRunTimingForCurrentThread();
    ASSERT_EQ(0, llrpDarkFrameLoadFailedForCurrentThread());
    llrpRestoreLastRunTimingForCurrentThread();
    ASSERT_EQ(1, llrpDarkFrameLoadFailedForCurrentThread());
    llrpSetFixRawMode(rig.video(), 0);
    ASSERT_EQ(0, runFixes(rig.video()));
    llrpSetFixRawMode(rig.video(), 1);
    ASSERT_EQ(1, runFixes(rig.video()));
    rig.putBack(kDarkA);
    ASSERT_EQ(0, runFixes(rig.video()));
}

/* One line for a failure however many frames meet it, and another one after the user changed the dark frame. */
TEST(DarkFrameLoadFailure, AFailureIsLoggedOnceUntilTheDarkFrameChanges)
{
    Rig rig;
    rig.open(darkBlock(nullptr));
    rig.hide(kDarkA);
    rig.hide(kDarkB);
    const QString log = rig.path("stderr.txt");
    {
        StderrCapture capture(Rig::native(log));
        rig.setName(kDarkA);
        llrpSetDarkFrameMode(rig.video(), 1);
        for (int i = 0; i < 3; ++i) (void)runFixes(rig.video());
        rig.setName(kDarkB);
        for (int i = 0; i < 3; ++i) (void)runFixes(rig.video());
        llrpSetDarkFrameMode(rig.video(), 2);
        for (int i = 0; i < 3; ++i) (void)runFixes(rig.video());
    }
    QStringList lines;
    for (const QString & line : readText(log).split(QLatin1Char('\n')))
        if (line.contains(QStringLiteral("dark frame could not be loaded"))) lines << line;
    ASSERT_EQ(3, static_cast<int>(lines.size()));
    ASSERT_TRUE(lines[0].contains(QString::fromLatin1(kDarkA)));
    ASSERT_TRUE(lines[1].contains(QString::fromLatin1(kDarkB)));
    ASSERT_TRUE(lines[2].contains(QStringLiteral("internal dark frame of the clip")));
}

/* The export check: failed, loads now after a failure (the measurements of the uncorrected frame go), nothing to say. */
TEST(DarkFrameLoadFailure, TheExportCheckReportsAFailureAndTheRecoveryFromIt)
{
    Rig rig;
    rig.open();
    mlvObject_t * const video = rig.video();
    ASSERT_EQ(0, llrpPrepareDarkFrameForExport(video)); /* off */
    llrpSetDarkFrameMode(video, 1);
    ASSERT_EQ(0, llrpPrepareDarkFrameForExport(video)); /* no file chosen */
    rig.hide(kDarkA);
    rig.setName(kDarkA);
    llrpSetFixRawMode(video, 0);
    ASSERT_EQ(0, llrpPrepareDarkFrameForExport(video)); /* raw fixes off: no dark frame is used */
    llrpSetFixRawMode(video, 1);
    ASSERT_EQ(-1, llrpPrepareDarkFrameForExport(video));
    ASSERT_EQ(-1, llrpPrepareDarkFrameForExport(video));
    rig.putBack(kDarkA);
    video->llrawproc->compute_stripes = 0;
    video->llrawproc->bpm_status = 3;
    ASSERT_EQ(1, llrpPrepareDarkFrameForExport(video));
    ASSERT_EQ(1, video->llrawproc->compute_stripes);
    ASSERT_EQ(0, video->llrawproc->bpm_status);
    /* without a failure nothing is measured again */
    video->llrawproc->compute_stripes = 0;
    video->llrawproc->bpm_status = 3;
    ASSERT_EQ(0, llrpPrepareDarkFrameForExport(video));
    rig.choose(kDarkB);
    ASSERT_EQ(0, llrpPrepareDarkFrameForExport(video));
    ASSERT_EQ(0, video->llrawproc->compute_stripes);
    ASSERT_EQ(3, video->llrawproc->bpm_status);
}

/* A refused file leaves no dark frame behind, as before; a chosen one is held once, in use or in standby. */
TEST(DarkFrameLoadFailure, TheLoadedCopyIsHeldOnceAndARefusedFileClearsIt)
{
    Rig rig;
    rig.open();
    const llrawprocObject_t * const state = rig.video()->llrawproc;
    rig.choose(kDarkA);
    ASSERT_TRUE(state->dark_frame_standby.data != nullptr);
    ASSERT_TRUE(state->dark_frame_data == nullptr);
    llrpSetDarkFrameMode(rig.video(), 1);
    ASSERT_EQ(0, runFixes(rig.video()));
    ASSERT_TRUE(state->dark_frame_standby.data == nullptr);
    ASSERT_TRUE(state->dark_frame_data != nullptr);
    llrpSetDarkFrameMode(rig.video(), 0);
    ASSERT_TRUE(state->dark_frame_standby.data != nullptr);
    ASSERT_TRUE(state->dark_frame_data == nullptr);
    llrpSetDarkFrameMode(rig.video(), 1);
    ASSERT_EQ(0, runFixes(rig.video()));
    rig.hide(kDarkB);
    ASSERT_TRUE(rig.validate(kDarkB) != 0);
    ASSERT_EQ(0, llrpGetDarkFrameExtStatus(rig.video()));
    ASSERT_TRUE(state->dark_frame_data == nullptr);
    ASSERT_TRUE(state->dark_frame_standby.data == nullptr);
    rig.choose(kDarkA);
    llrpFreeDarkFrameExtFileName(rig.video());
    ASSERT_TRUE(state->dark_frame_standby.data == nullptr);
}

/* Data the unpacker cannot decode, or less data than the frame needs, is a failed load and never a frame of zeros. */
TEST(DarkFrameLoadFailure, DataThatCannotBeDecodedIsNotADarkFrame)
{
    const Samples dark = darkSamples(0);
    const int missing = 1000;
    for (int kind = 0; kind < 2; ++kind) /* 0: no bit depth, 1: too little data */
    {
        QByteArray block = darkBlock(&dark);
        mlv_dark_hdr_t * const darkHeader = reinterpret_cast<mlv_dark_hdr_t *>(block.data());
        if (kind == 0) darkHeader->bits_per_pixel = 0;
        else darkHeader->blockSize -= static_cast<uint32_t>(missing);
        if (kind == 1) block.chop(missing);
        Rig rig;
        rig.open(block);
        llrpSetDarkFrameMode(rig.video(), 2);
        ASSERT_EQ(1, runFixes(rig.video()));

        QByteArray file = clipBytes(std::vector<Samples>(1, dark));
        const int vidf = file.size() - static_cast<int>(sizeof(mlv_vidf_hdr_t)) - packed(dark).size();
        if (kind == 0) reinterpret_cast<mlv_rawi_hdr_t *>(file.data() + sizeof(mlv_file_hdr_t))->raw_info.bits_per_pixel = 0;
        else reinterpret_cast<mlv_vidf_hdr_t *>(file.data() + vidf)->blockSize -= static_cast<uint32_t>(missing);
        if (kind == 1) file.chop(missing);
        ASSERT_TRUE(writeFile(rig.path(kDarkA), file));
        ASSERT_TRUE(rig.validate(kDarkA) != 0);
    }
}

/* A read-only analysis that is the first to read the file again corrects its own picture, and leaves the measurements of
 * the uncorrected frame to the next real run. */
TEST(DarkFrameLoadFailure, AReadOnlyAnalysisDoesNotTouchTheSharedMeasurements)
{
    Rig rig;
    rig.open();
    rig.hide(kDarkA);
    rig.setName(kDarkA);
    llrpSetDarkFrameMode(rig.video(), 1);
    llrpSetBadPixelMode(rig.video(), 1);
    ASSERT_EQ(1, runFixes(rig.video()));
    rig.putBack(kDarkA);
    llrawprocObject_t * const state = rig.video()->llrawproc;
    ASSERT_EQ(2, state->bpm_status); /* the hot pixel of the uncorrected frame */
    const uint32_t version = state->bad_pixel_map_version;
    state->compute_stripes = 0;

    Samples frame = clipSamples(0);
    llrawprocWorkerState_t worker;
    llrpInitWorkerState(&worker);
    const int previous = llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread(1);
    applyLLRawProcObjectWorkerIsolatedAnalysis(rig.video(), frame.data(), frame.size() * sizeof(uint16_t), &worker, 0);
    (void)llrpSetIsolatedAnalysisSharedStateReadOnlyForCurrentThread(previous);
    llrpFreeWorkerState(&worker);

    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(0)), frame);
    ASSERT_EQ(2, state->bpm_status);
    ASSERT_EQ(version, state->bad_pixel_map_version);
    ASSERT_EQ(0, state->compute_stripes);

    ASSERT_EQ(0, runFixes(rig.video()));
    ASSERT_EQ(3, state->bpm_status); /* searched again: no bad pixel in the corrected frame */
    ASSERT_EQ(1, state->compute_stripes);
}

/* Source only: a worker rendering without its dark frame can be overtaken by the recovery while it holds no lock. Both
 * places that measure the shared bad-pixel map drop such a measurement before they release the lock again. */
TEST(DarkFrameLoadFailure, EveryBadPixelSearchIsDroppedWhenTheRecoveryOvertookIt)
{
    const QString source = readText(repo_file_path(QStringLiteral("src/mlv/llrawproc/llrawproc.c")));
    int searches = 0;
    for (int at = source.indexOf(QStringLiteral("prepare_bad_pixel_map(&shared->bad_pixel_map,")); at >= 0;
         at = source.indexOf(QStringLiteral("prepare_bad_pixel_map(&shared->bad_pixel_map,"), at + 1))
    {
        ++searches;
        const int unlock = source.indexOf(QStringLiteral("pthread_mutex_unlock(&video->llrawproc_mutex);"), at);
        const int drop = source.indexOf(QStringLiteral("llrawproc_drop_uncorrected_measurements(shared);"), at);
        ASSERT_TRUE(drop > at && drop < unlock);
    }
    ASSERT_EQ(2, searches);
}

/* Guards: the behaviour that must not change. */
TEST(DarkFrameLoadFailure, GuardSwitchingOffTakesEffectInTheNextRender)
{
    Rig rig;
    rig.open();
    rig.choose(kDarkA);
    llrpSetDarkFrameMode(rig.video(), 1);
    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(0)), rig.render(0));
    llrpSetDarkFrameMode(rig.video(), 0);
    ASSERT_SAMPLES(clipSamples(0), rig.render(0));
}

TEST(DarkFrameLoadFailure, GuardChoosingAnotherFileTakesEffectInTheNextRender)
{
    Rig rig;
    rig.open();
    rig.choose(kDarkA);
    llrpSetDarkFrameMode(rig.video(), 1);
    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(0)), rig.render(0));
    rig.choose(kDarkB);
    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(3)), rig.render(0));
}

TEST(DarkFrameLoadFailure, GuardChoosingTheSameFileAgainReadsItAgain)
{
    Rig rig;
    rig.open();
    rig.choose(kDarkA);
    llrpSetDarkFrameMode(rig.video(), 1);
    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(0)), rig.render(0));
    rig.writeDark(kDarkA, 5);
    rig.choose(kDarkA);
    ASSERT_SAMPLES(corrected(clipSamples(0), darkSamples(5)), rig.render(0));
}

TEST(DarkFrameLoadFailure, GuardExternalModeWithoutAFileExports)
{
    Rig rig;
    rig.open();
    llrpSetDarkFrameMode(rig.video(), 1);
    const QString out = rig.path("out");
    ASSERT_TRUE(QDir().mkpath(out));
    ProcessResult result;
    {
        BatchScope scope(rig.path("run.log"), false, false);
        result = exportCdng(rig, out);
    }
    ASSERT_TRUE(result.success);
    ASSERT_EQ(static_cast<int>(kFrames), result.framesExported);
    ASSERT_EQ(static_cast<int>(kFrames), filesUnder(out));
}

/* The hashes are printed so the same test can be compared between two builds. */
TEST(DarkFrameLoadFailure, GuardWithoutAFailureEveryModeRendersTheSameBytes)
{
    for (int mode = 0; mode < 3; ++mode)
    {
        Rig rig;
        const Samples internal = darkSamples(2);
        rig.open(darkBlock(&internal));
        rig.choose(kDarkA);
        llrpSetDarkFrameMode(rig.video(), mode);
        uint64_t plain = fnv("", 0);
        for (uint32_t f = 0; f < kFrames; ++f)
        {
            const Samples clip = clipSamples(f);
            const Samples got = rig.render(f);
            ASSERT_SAMPLES(mode == 0 ? clip : corrected(clip, mode == 1 ? darkSamples(0) : internal), got);
            plain = fnv(got.data(), got.size() * sizeof(uint16_t), plain);
        }
        llrpSetBadPixelMode(rig.video(), 1);
        llrpSetVerticalStripeMode(rig.video(), 1);
        llrpComputeStripesOn(rig.video());
        uint64_t fixed = fnv("", 0);
        uint64_t processed = fnv("", 0);
        for (uint32_t f = 0; f < kFrames; ++f)
        {
            const Samples got = rig.render(f);
            fixed = fnv(got.data(), got.size() * sizeof(uint16_t), fixed);
            const std::vector<uint16_t> picture = rig.fixture.renderFrame16(f);
            processed = fnv(picture.data(), picture.size() * sizeof(uint16_t), processed);
        }
        std::fprintf(stderr, "NOFAIL mode=%d dark_only=%016llx with_fixes=%016llx processed16=%016llx\n", mode,
                     static_cast<unsigned long long>(plain), static_cast<unsigned long long>(fixed),
                     static_cast<unsigned long long>(processed));
    }
}
