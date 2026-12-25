// DEBAYER-ADVISOR-1: the mlv adapter (src/batch/DebayerAdvisorClip.h) on the tracked fixture clip
// tests/fixtures/clips/tiny_dual_iso.mlv with tests/fixtures/receipts/tiny_dual_iso_hq.marxml, through
// ReceiptApplier::applyToMlv in the order BatchRunner::exportRenderedVideoFile runs it: applyToMlv, the advice, then the
// shared debayer switch (ReceiptGradeApplier::applyDebayer).
//   (1) the clip is dual-ISO VALID, the advice says so at low confidence, and nothing is applied;
//   (2) the decoded-sample domain is the clip's NATIVE bits_per_pixel, the domain RAWI's black and white are in;
//   (3) every processed frame is byte-identical with and without the advice run first, on two separately opened objects,
//       through the very call the rendered frame loop makes per frame (BatchRunner.cpp:
//       getMlvProcessedFrame16( mlvObject, frameIndex, frameBuffer, workerThreads ); MlvPipelineFixture::renderFrame16);
//   (4) with apply false the receipt's debayer is unchanged.
#include "../common/minitest.h"
#include "mlv_pipeline_fixture.h"

#include "../../src/batch/DebayerAdvisorClip.h"
#include "../../src/batch/ReceiptApplier.h"
#include "../../src/batch/ReceiptGradeApplier.h"

#include <QString>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace
{

const QString kReceipt = QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_hq.marxml");

bool openWithReceipt(MlvPipelineFixture *f)
{
    QString error;
    if (!f->openTinyDualIso(&error)) return false;
    if (!f->loadReceipt(kReceipt, &error)) return false;
    ReceiptApplier::applyToMlv(&f->receipt(), f->video(), f->processing());
    return true;
}

} // namespace

TEST(DebayerAdvisorFixture, TheTinyDualIsoClipIsAdvisedAsValidDualIsoAndNothingIsApplied)
{
    MlvPipelineFixture f;
    ASSERT_TRUE(openWithReceipt(&f));
    const int before = static_cast<int>(f.receipt().debayer());
    const uint32_t frames = static_cast<uint32_t>(getMlvFrames(f.video()));
    ASSERT_TRUE(frames > 0);

    const debayeradvisor::Verdict v = adviseClipDebayer(f.video(), before, 1, frames, false);
    ASSERT_EQ(std::string("ok"), debayeradvisor::statusName(v.status).toStdString());
    ASSERT_EQ(2, v.dualIso);   // DISO_VALID (llrawproc.h:803)
    ASSERT_TRUE(debayeradvisor::debayerAdvisorLogFields(v).contains(QStringLiteral(" dual_iso=valid ")));
    ASSERT_EQ(std::string("low"), debayeradvisor::confidenceName(v.confidence).toStdString());
    ASSERT_EQ(std::string("dual-iso-uncalibrated"), v.reason.toStdString());
    ASSERT_EQ(std::string("paper-v1"), v.rulesId.toStdString());
    ASSERT_TRUE(v.frames >= 1 && v.frames <= 3);
    ASSERT_FALSE(v.applyRequested);
    ASSERT_FALSE(v.applied);
    ASSERT_FALSE(debayeradvisor::debayerAdvisorShouldApply(v, false));
    ASSERT_EQ(before, v.used);
    ASSERT_TRUE(v.usedSource == debayeradvisor::UsedSource::Receipt);
    // (4) the advice never writes the receipt; only the runner's guarded setter could, and apply is false.
    ASSERT_EQ(before, static_cast<int>(f.receipt().debayer()));
    // Asked to apply, a dual-ISO clip is still never applied (low confidence).
    const debayeradvisor::Verdict asked = adviseClipDebayer(f.video(), before, 1, frames, true);
    ASSERT_TRUE(asked.applyRequested);
    ASSERT_FALSE(asked.applied);
}

// r4 G1 (Grok CoS 7441146378): a clip with a CURV linearise table (video->linearise_lut, set from the CURV block in
// video_mlv.c; freed by freeMlvObject) is advised in the curv domain: Low, reason=curv-domain, never applied, even asked.
// The fixture has no CURV block, so an identity table is installed the way the loader allocates one (calloc of
// MLV_LINEARISE_LUT_ENTRIES); the decode maps every sample through it, so the samples are unchanged.
TEST(DebayerAdvisorFixture, ACurvClipIsAdvisedInTheCurvDomainAndNeverApplied)
{
    MlvPipelineFixture f;
    ASSERT_TRUE(openWithReceipt(&f));
    const int before = static_cast<int>(f.receipt().debayer());
    const uint32_t frames = static_cast<uint32_t>(getMlvFrames(f.video()));
    ASSERT_TRUE(frames > 0);
    ASSERT_TRUE(f.video()->linearise_lut == nullptr);
    uint16_t *lut = static_cast<uint16_t *>(calloc(MLV_LINEARISE_LUT_ENTRIES, sizeof(uint16_t)));
    ASSERT_TRUE(lut != nullptr);
    for (uint32_t i = 0; i < MLV_LINEARISE_LUT_ENTRIES; ++i) lut[i] = static_cast<uint16_t>(i);
    f.video()->linearise_lut = lut;

    const debayeradvisor::Verdict v = adviseClipDebayer(f.video(), before, 1, frames, true);
    ASSERT_EQ(std::string("ok"), debayeradvisor::statusName(v.status).toStdString());
    ASSERT_EQ(std::string("low"), debayeradvisor::confidenceName(v.confidence).toStdString());
    ASSERT_EQ(std::string("curv-domain"), v.reason.toStdString());
    ASSERT_TRUE(v.applyRequested);
    ASSERT_FALSE(v.applied);
    ASSERT_EQ(before, v.used);
    ASSERT_TRUE(v.usedSource == debayeradvisor::UsedSource::Receipt);
    ASSERT_EQ(before, static_cast<int>(f.receipt().debayer()));

    // r15 (sol r14 B2): not-reached and outer-catch error verdicts from an opened CURV clip also keep Low / curv-domain.
    for (const debayeradvisor::Verdict &early : {
             debayerAdvisorNotReachedVerdict(before, true, f.video()),
             debayerAdvisorErrorVerdict(before, true, f.video()) }) {
        ASSERT_EQ(std::string("low"), debayeradvisor::confidenceName(early.confidence).toStdString());
        ASSERT_EQ(std::string("curv-domain"), early.reason.toStdString());
        ASSERT_FALSE(early.applied);
        ASSERT_EQ(before, early.used);
    }
    const debayeradvisor::Verdict nullObj = debayerAdvisorNotReachedVerdict(before, true, nullptr);
    ASSERT_EQ(std::string("none"), debayeradvisor::confidenceName(nullObj.confidence).toStdString());
    ASSERT_TRUE(nullObj.reason.isEmpty());
}

TEST(DebayerAdvisorFixture, TheDecodedSamplesAreInTheNativeBitDepthDomainOfTheLevels)
{
    MlvPipelineFixture f;
    ASSERT_TRUE(openWithReceipt(&f));
    const int bpp = static_cast<int>(getMlvBitdepth(f.video()));
    const int black = static_cast<int>(getMlvBlackLevel(f.video()));
    const int white = static_cast<int>(getMlvWhiteLevel(f.video()));
    ASSERT_TRUE(bpp >= 10 && bpp < 16);   // a 16-bit clip could not tell the domains apart
    const int nativeMax = (1 << bpp) - 1;
    ASSERT_TRUE(black > 0 && black < white && white <= nativeMax);

    std::vector<uint16_t> frame(static_cast<size_t>(f.width()) * static_cast<size_t>(f.height()), 0);
    ASSERT_EQ(0, getMlvRawFrameUint16Uncached(f.video(), 0, frame.data()));
    const uint16_t maxSample = *std::max_element(frame.begin(), frame.end());
    const uint16_t minSample = *std::min_element(frame.begin(), frame.end());
    // Not shifted to 16 bit: every sample fits bpp bits, and the picture sits above the black level of that domain.
    ASSERT_TRUE(maxSample <= nativeMax);
    ASSERT_TRUE(maxSample > black);
    ASSERT_TRUE(minSample < white);
}

TEST(DebayerAdvisorFixture, TheAdviceLeavesEveryProcessedFrameByteIdentical)
{
    MlvPipelineFixture advised;
    MlvPipelineFixture plain;
    ASSERT_TRUE(openWithReceipt(&advised));
    ASSERT_TRUE(openWithReceipt(&plain));
    const uint32_t frames = static_cast<uint32_t>(getMlvFrames(advised.video()));
    ASSERT_EQ(frames, static_cast<uint32_t>(getMlvFrames(plain.video())));
    ASSERT_TRUE(frames > 0);

    const debayeradvisor::Verdict v =
        adviseClipDebayer(advised.video(), static_cast<int>(advised.receipt().debayer()), 1, frames, false);
    ASSERT_EQ(std::string("ok"), debayeradvisor::statusName(v.status).toStdString());
    ASSERT_TRUE(v.frames >= 1);
    ReceiptGradeApplier::applyDebayer(&advised.receipt(), advised.video());
    ReceiptGradeApplier::applyDebayer(&plain.receipt(), plain.video());

    for (uint32_t i = 0; i < frames; ++i) {
        const std::vector<uint16_t> a = advised.renderFrame16(i, 1);
        const std::vector<uint16_t> b = plain.renderFrame16(i, 1);
        ASSERT_EQ(b.size(), a.size());
        ASSERT_TRUE(a == b);
    }
}
