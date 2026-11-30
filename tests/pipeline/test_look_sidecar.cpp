/* CDNG-LOOK-ASSIST-SIDECAR-1: the Look Assist look as a .cube sidecar beside a CinemaDNG export, against the
 * real engine and the tiny dual-ISO fixture clip.
 *
 *  - LutRoundTripMatchesTheAppsGrade: for camera colours across the neutral decode's range, the written LUT
 *    applied to the neutral (display-referred Rec.709) decode reproduces MLV App's own graded render of the
 *    same colour, within kRoundTripMax (any one channel) and kRoundTripMean (all channels), 0..1 units.
 *  - DngBytesIdenticalWithSidecarOnAndOff: the same clip exported twice through exportCdngSequence, once with
 *    the sidecar step the runner and the GUI run after it and once without, gives byte-identical DNG and WAV
 *    files; only the "on" export has the two sidecar files, beside the DNG folder.
 *  - NothingWrittenWithoutLookAssist: the sidecar step for a clip without the Look Assist DNG defaults writes
 *    nothing and says why. */

#include "../common/minitest.h"

#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/CdngSequenceExport.h"
#include "../../src/batch/LookSidecar.h"
#include "../../src/batch/ReceiptApplier.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QTemporaryDir>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {

constexpr const char *kReceipt = "tests/fixtures/receipts/tiny_dual_iso_preview.marxml";
/* Trilinear 33^3 against the exact render: the stated tolerance of the sidecar (also in the user guide). */
constexpr double kRoundTripMax = 0.02;
constexpr double kRoundTripMean = 0.004;

/* The clip with its receipt, Look Assist on, as the runner prepares a CDNG export. A grade on top of the look
 * (contrast, saturation, a curve) so the LUT has real work beyond exposure and white balance. */
bool openWithLook(MlvPipelineFixture *fixture, bool *lookAssistApplied, QString *error)
{
    if( !fixture->openTinyDualIso(error) ) return false;
    if( !fixture->loadReceipt(QString::fromLatin1(kReceipt), error) ) return false;
    ReceiptSettings &r = fixture->receipt();
    r.setLookAssistEnabled(true);
    r.setContrast(25);
    r.setSaturation(20);
    r.setGradationCurve(QStringLiteral("0;0;0.3;0.25;0.7;0.78;1;1;?"));
    if( !fixture->applyReceipt(error) ) return false;
    *lookAssistApplied = ReceiptApplier::applyHeadlessLookAssist(&r, fixture->video(), fixture->processing(), 0);
    return true;
}

QMap<QString, QByteArray> hashTree(const QString &root)
{
    QMap<QString, QByteArray> out;
    QDirIterator it(root, QDir::Files, QDirIterator::Subdirectories);
    while( it.hasNext() )
    {
        const QString path = it.next();
        QFile f(path);
        if( !f.open(QIODevice::ReadOnly) ) continue;
        out.insert(QDir(root).relativeFilePath(path),
                   QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha256).toHex());
    }
    return out;
}

ProcessResult exportClip(MlvPipelineFixture *fixture, const QString &outDir, bool lookAssistApplied)
{
    const uint32_t frames = std::min<uint32_t>(3u, getMlvFrames(fixture->video()));
    return CdngSequenceExport::exportCdngSequence(fixture->video(), outDir, QStringLiteral("tiny"), CODEC_CDNG,
                                                  CODEC_CNDG_DEFAULT, 1, frames, STRETCH_H_100, STRETCH_V_100,
                                                  true, fixture->receipt().rawFixesEnabled(), nullptr,
                                                  lookAssistApplied, fixture->receipt().exposure());
}

} // namespace

TEST(LookSidecar, LutRoundTripMatchesTheAppsGrade)
{
    MlvPipelineFixture fixture;
    QString error;
    bool lookAssistApplied = false;
    ASSERT_TRUE(openWithLook(&fixture, &lookAssistApplied, &error));
    ASSERT_TRUE(lookAssistApplied);

    processingObject_t *graded = nullptr, *neutral = nullptr;
    QStringList unsupported;
    ASSERT_TRUE(look_sidecar::makeProcessingPair(&fixture.receipt(), fixture.video(), fixture.processing(), false,
                                                 &graded, &neutral, &unsupported, &error));
    ASSERT_TRUE(unsupported.isEmpty());

    look_sidecar::LookLut lut;
    const bool built = look_sidecar::buildLookLut(graded, neutral, look_sidecar::kLatticeSize, &lut, &error);
    if( !built ) std::printf("[LookSidecar] buildLookLut: %s\n", qPrintable(error));
    ASSERT_TRUE(built);
    ASSERT_EQ(look_sidecar::kLatticeSize, lut.size);

    /* Through the file format, as an NLE would read it. */
    look_sidecar::LookLut readBack;
    ASSERT_TRUE(look_sidecar::parseCube(look_sidecar::cubeText(lut, QStringLiteral("t"), { QStringLiteral("c") }),
                                        &readBack, &error));
    ASSERT_EQ(lut.size, readBack.size);

    /* Camera colours: a 40^3 grid over the lower half of the clip's levelled input range (black level up; the
     * fixture's white balance clips the decode well before the white level). A colour counts where the neutral
     * decode shows it unclipped and every lattice point of its LUT cell is one the neutral decode reaches: the
     * contract of the sidecar (outside the camera's reach a lattice point holds the nearest colour found, which
     * no camera colour decodes to, so there is no grade there to match). */
    const uint16_t *levels = neutral->pre_calc_levels;
    int black = 0, white = 65535;
    while( black < 65535 && levels[black + 1] == 0 ) ++black;
    while( white > black + 1 && levels[white - 1] == 65535 ) --white;
    const int top = black + (white - black) / 2;
    ASSERT_EQ(static_cast<size_t>(lut.size * lut.size * lut.size), lut.reachable.size());
    std::vector<uint16_t> cam;
    for( int b = 0; b < 40; ++b )
        for( int g = 0; g < 40; ++g )
            for( int r = 0; r < 40; ++r )
            {
                cam.push_back(static_cast<uint16_t>(black + (top - black) * r / 39));
                cam.push_back(static_cast<uint16_t>(black + (top - black) * g / 39));
                cam.push_back(static_cast<uint16_t>(black + (top - black) * b / 39));
            }
    const auto cellReachable = [&lut](const double y[3]) {
        int lo[3];
        for( int c = 0; c < 3; ++c ) lo[c] = std::min(lut.size - 2, static_cast<int>(y[c] * (lut.size - 1)));
        for( int corner = 0; corner < 8; ++corner )
        {
            const int r = lo[0] + (corner & 1), g = lo[1] + ((corner >> 1) & 1), b = lo[2] + ((corner >> 2) & 1);
            if( !lut.reachable[(b * lut.size + g) * lut.size + r] ) return false;
        }
        return true;
    };
    const int count = static_cast<int>(cam.size() / 3);
    std::vector<uint16_t> shown(cam.size()), wanted(cam.size());
    ASSERT_EQ(0, processingApplyFlatField(neutral, cam.data(), shown.data(), count));
    ASSERT_EQ(0, processingApplyFlatField(graded, cam.data(), wanted.data(), count));

    double maxErr = 0.0, sumErr = 0.0, lookDistance = 0.0;
    int used = 0;
    for( int i = 0; i < count; ++i )
    {
        double y[3], expected[3], got[3];
        bool inRange = true;
        for( int c = 0; c < 3; ++c )
        {
            y[c] = shown[i * 3 + c] / 65535.0;
            expected[c] = wanted[i * 3 + c] / 65535.0;
            if( y[c] < 0.02 || y[c] > 0.98 ) inRange = false;
        }
        if( !inRange || !cellReachable(y) ) continue;
        look_sidecar::sampleLut(readBack, y, got);
        for( int c = 0; c < 3; ++c )
        {
            const double e = std::fabs(got[c] - expected[c]);
            maxErr = std::max(maxErr, e);
            sumErr += e;
            lookDistance += std::fabs(expected[c] - y[c]);
        }
        ++used;
    }
    std::printf("[LookSidecar] round trip: %d of %d camera colours, max %.5f, mean %.5f; look vs neutral mean %.4f;"
                " lattice neutral err max %.5f, unreachable %d of %d\n",
                used, count, maxErr, used ? sumErr / (3.0 * used) : 0.0, used ? lookDistance / (3.0 * used) : 0.0,
                lut.neutralErrorMax, lut.unreachableCount, lut.size * lut.size * lut.size);
    ASSERT_TRUE(used >= 100);
    /* Not vacuous: the look really differs from the neutral decode. */
    ASSERT_TRUE(lookDistance / (3.0 * used) > 0.01);
    ASSERT_TRUE(maxErr <= kRoundTripMax);
    ASSERT_TRUE(sumErr / (3.0 * used) <= kRoundTripMean);

    processingFreeClone(graded);
    processingFreeClone(neutral);
}

TEST(LookSidecar, DngBytesIdenticalWithSidecarOnAndOff)
{
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const QString offDir = temp.filePath(QStringLiteral("off"));
    const QString onDir = temp.filePath(QStringLiteral("on"));
    ASSERT_TRUE(QDir().mkpath(offDir));
    ASSERT_TRUE(QDir().mkpath(onDir));
    QString error;

    {
        MlvPipelineFixture fixture;
        bool lookAssistApplied = false;
        ASSERT_TRUE(openWithLook(&fixture, &lookAssistApplied, &error));
        ASSERT_TRUE(lookAssistApplied);
        const ProcessResult result = exportClip(&fixture, offDir, lookAssistApplied);
        ASSERT_TRUE(result.success);
    }
    QString cubePath, notesPath, dngFolder;
    {
        MlvPipelineFixture fixture;
        bool lookAssistApplied = false;
        ASSERT_TRUE(openWithLook(&fixture, &lookAssistApplied, &error));
        const ProcessResult result = exportClip(&fixture, onDir, lookAssistApplied);
        ASSERT_TRUE(result.success);
        dngFolder = result.outputFolder;
        ASSERT_EQ(QDir(onDir).filePath(QStringLiteral("tiny")).toStdString(), QDir::cleanPath(dngFolder).toStdString());
        /* The runner's step (BatchRunner::exportSingleFile), after the last frame. */
        const look_sidecar::SidecarResult sidecar = look_sidecar::writeForCdngExport(
            &fixture.receipt(), fixture.video(), fixture.processing(), false, lookAssistApplied, dngFolder);
        std::printf("%s", qPrintable(look_sidecar::logLine(QStringLiteral("tiny"), sidecar)));
        ASSERT_TRUE(sidecar.written);
        cubePath = sidecar.cubePath;
        notesPath = sidecar.notesPath;
    }

    const QMap<QString, QByteArray> off = hashTree(offDir);
    QMap<QString, QByteArray> on = hashTree(onDir);
    int dngCount = 0;
    for( auto it = off.constBegin(); it != off.constEnd(); ++it )
        if( it.key().endsWith(QStringLiteral(".dng"), Qt::CaseInsensitive) ) ++dngCount;
    std::printf("[LookSidecar] off export: %d files, %d DNG\n", static_cast<int>(off.size()), dngCount);
    ASSERT_TRUE(dngCount >= 1);
    for( auto it = off.constBegin(); it != off.constEnd(); ++it ) ASSERT_TRUE(!it.key().contains(QStringLiteral("look-assist")));
    ASSERT_TRUE(on.remove(QStringLiteral("tiny.look-assist.cube")) == 1);
    ASSERT_TRUE(on.remove(QStringLiteral("tiny.look-assist.txt")) == 1);
    ASSERT_TRUE(off == on); /* every DNG (and the WAV) byte for byte, nothing else on either side */

    QFile cube(cubePath);
    ASSERT_TRUE(cube.open(QIODevice::ReadOnly));
    look_sidecar::LookLut lut;
    ASSERT_TRUE(look_sidecar::parseCube(cube.readAll(), &lut, &error));
    ASSERT_EQ(look_sidecar::kLatticeSize, lut.size);
    QFile notes(notesPath);
    ASSERT_TRUE(notes.open(QIODevice::ReadOnly));
    const QByteArray text = notes.readAll();
    ASSERT_TRUE(text.contains("INPUT TRANSFORM THE LUT EXPECTS"));
    ASSERT_TRUE(text.contains("BaselineExposure NOT applied"));
}

TEST(LookSidecar, NothingWrittenWithoutLookAssist)
{
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    MlvPipelineFixture fixture;
    QString error;
    ASSERT_TRUE(fixture.openTinyDualIso(&error));
    ASSERT_TRUE(fixture.loadReceipt(QString::fromLatin1(kReceipt), &error));
    fixture.receipt().setLookAssistEnabled(false);
    ASSERT_TRUE(fixture.applyReceipt(&error));
    const bool lookAssistApplied = ReceiptApplier::applyHeadlessLookAssist(&fixture.receipt(), fixture.video(),
                                                                          fixture.processing(), 0);
    ASSERT_FALSE(lookAssistApplied);
    const QString folder = temp.filePath(QStringLiteral("tiny"));
    ASSERT_TRUE(QDir().mkpath(folder));
    const look_sidecar::SidecarResult sidecar = look_sidecar::writeForCdngExport(
        &fixture.receipt(), fixture.video(), fixture.processing(), false, lookAssistApplied, folder);
    ASSERT_FALSE(sidecar.written);
    ASSERT_EQ(std::string("look-assist-not-applied"), sidecar.skippedReason.toStdString());
    ASSERT_FALSE(QFileInfo::exists(look_sidecar::cubePathFor(folder)));
    ASSERT_FALSE(QFileInfo::exists(look_sidecar::notesPathFor(folder)));
}
