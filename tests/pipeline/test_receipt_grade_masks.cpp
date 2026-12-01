/* INAPP-BATCH-SPLIT-A-ENGINE-1 r1, adversary pass 8f704e5d A3 (src/batch/ReceiptGradeApplier.cpp:243, :365).
 *
 * setMlvProcessing (src/mlv/video_mlv.c) frees a vignette or gradient mask it cannot size for the clip, leaves the
 * pointer NULL and switches that stage off. The headless grade must keep that safe state: it never builds a mask
 * into a NULL pointer and never switches the stage back on. A receipt that needs the stage is refused
 * (vignette-mask-unavailable / gradient-mask-unavailable, the rendered export's exit 5); one that does not use the
 * stage is not refused.
 *
 * The tests put the processing object in exactly the state the failed realloc leaves (free, NULL, stage off),
 * after a normal open, because the realloc itself cannot be made to fail from a test. */

#include "../common/minitest.h"

#include "mlv_pipeline_fixture.h"

#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/ReceiptGradeApplier.h"

#include <cstdlib>

namespace {

bool openForMasks(MlvPipelineFixture *fixture)
{
    QString error;
    if( !fixture->openTinyDualIso(&error) ) return false;
    if( !fixture->loadReceipt(QStringLiteral("tests/fixtures/receipts/tiny_dual_iso_preview.marxml"), &error) ) return false;
    fixture->receipt().setLookAssistEnabled(false);
    return fixture->applyReceipt(&error);
}

/* What video_mlv.c does when the gradient realloc fails. */
void dropGradientMask(processingObject_t *p)
{
    free(p->gradient_mask);
    p->gradient_mask = nullptr;
    p->gradient_enable = 0;
}

/* What video_mlv.c does when the vignette realloc fails. */
void dropVignetteMask(processingObject_t *p)
{
    free(p->vignette_mask);
    p->vignette_mask = nullptr;
    p->vignette_strength = 0;
}

} // namespace

TEST(ReceiptGradeMasks, AMissingGradientMaskIsNeverWrittenOrSwitchedOn)
{
    MlvPipelineFixture f;
    ASSERT_TRUE(openForMasks(&f));
    dropGradientMask(f.processing());
    f.receipt().setGradientEnabled(true);
    f.receipt().setGradientExposure(-80);
    const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    ASSERT_TRUE(r.unsupported.contains(QStringLiteral("gradient-mask-unavailable")));
    ASSERT_TRUE(f.processing()->gradient_mask == nullptr);
    ASSERT_EQ(0, (int)f.processing()->gradient_enable);
}

TEST(ReceiptGradeMasks, AMissingVignetteMaskIsNeverWrittenOrSwitchedOn)
{
    MlvPipelineFixture f;
    ASSERT_TRUE(openForMasks(&f));
    dropVignetteMask(f.processing());
    f.receipt().setVignetteStrength(-40);
    f.receipt().setVignetteRadius(60);
    const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    ASSERT_TRUE(r.unsupported.contains(QStringLiteral("vignette-mask-unavailable")));
    ASSERT_TRUE(f.processing()->vignette_mask == nullptr);
    ASSERT_EQ(0, (int)f.processing()->vignette_strength);
}

/* The json's input: a default receipt (no gradient, no vignette) on a processing object whose masks are gone. */
TEST(ReceiptGradeMasks, AMissingMaskTheReceiptDoesNotUseIsNoRefusal)
{
    MlvPipelineFixture f;
    ASSERT_TRUE(openForMasks(&f));
    dropGradientMask(f.processing());
    dropVignetteMask(f.processing());
    f.receipt().setGradientEnabled(false);
    f.receipt().setVignetteStrength(0);
    const ReceiptGradeResult r = ReceiptGradeApplier::applyGrade(&f.receipt(), f.video(), f.processing());
    ASSERT_FALSE(r.unsupported.contains(QStringLiteral("gradient-mask-unavailable")));
    ASSERT_FALSE(r.unsupported.contains(QStringLiteral("vignette-mask-unavailable")));
    ASSERT_TRUE(f.processing()->gradient_mask == nullptr);
    ASSERT_TRUE(f.processing()->vignette_mask == nullptr);
    ASSERT_EQ(0, (int)f.processing()->gradient_enable);
    ASSERT_EQ(0, (int)f.processing()->vignette_strength);
}
