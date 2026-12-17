// LOOK-FULLSCREEN-PARITY-1: the "current look" label. Owner, 2026-10-15: "Full screen dont bypass the look. I just
// want text in the bottom right showing current look when in full screen and somewhere on GUI when windowed".
// The text, the corner placement and the hide setting are pure (LookLabelPolicy.h); the MainWindow / surface call
// sites are GUI/GL code not linked into console_tests, so they are pinned as source text.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../platform/qt/ClipOpenAbortPolicy.h"
#include "../../platform/qt/FullscreenControlBarPolicy.h"
#include "../../platform/qt/LookLabelPolicy.h"
#include "../../platform/qt/ReceiptSettings.h"
#include "../../src/batch/LookAssistAnalysis.h"

#include <QFile>
#include <QRegularExpression>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTextStream>
#include <QVariant>

#include <limits>
#include <memory>
#include <string>

namespace
{

QString readRepoFile(const QString & relativePath)
{
    const QString path = repo_file_path(relativePath);
    ASSERT_FALSE(path.isEmpty());
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Text));
    QTextStream stream(&file);
    return stream.readAll();
}

std::string labelText(bool on, const char *flavor)
{
    return look_label::text(on, QString::fromLatin1(flavor)).toStdString();
}

// The body of one function, from its definition to its closing brace in column 0.
QString functionBody(const QString &source, const QString &signature)
{
    const int start = source.indexOf(signature);
    ASSERT_TRUE(start >= 0);
    if ( start < 0 ) return QString();
    const int end = source.indexOf(QStringLiteral("\n}\n"), start);
    return source.mid(start, end > start ? end - start : -1);
}

} // namespace

TEST(LookLabelPolicy, SmokeOffDistinguishesFixedColorFromRawSetup)
{
    ReceiptSettings receipt;
    receipt.setLookAssistEnabled(false);
    receipt.setChromaSmooth(2);
    receipt.setRawBlack(20470);
    receipt.setRawWhite(5530);
    receipt.setCutIn(12);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setExposure(380);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
    receipt.setExposure(0);
    receipt.setTemperature(6330);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
    receipt.setTemperature(-1);
    receipt.setLutEnabled(true);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setLutName(QStringLiteral("missing.cube"));
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    ASSERT_TRUE(receipt.hasFixedColorGrade(false, true));
    receipt.setLutStrength(0);
    ASSERT_FALSE(receipt.hasFixedColorGrade(false, true));
    receipt.setGradientExposure(25);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setGradientEnabled(true);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, AsShotWhiteBalanceOverridesTintWithoutTemperature)
{
    ReceiptSettings receipt;
    receipt.setTint(25);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setTemperature(5400);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, NegativeLightStrengthClampsToZeroAndDisablesRange)
{
    ReceiptSettings receipt;
    receipt.setLs(-1);
    receipt.setLr(25);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setLs(1);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, NegativeFilterStrengthClampsToZero)
{
    ReceiptSettings receipt;
    receipt.setFilterEnabled(true);
    receipt.setFilterStrength(-1);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setFilterStrength(1);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, ExrModeChangesColorProcessing)
{
    ReceiptSettings receipt;
    receipt.setExrMode(true);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
    receipt.setExrMode(false);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, FixedContrastRangesAndCameraMatrixUseClipDefaults)
{
    ReceiptSettings receipt;
    receipt.setDr(25);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
    receipt.setDr(70);
    receipt.setLr(25);
    ASSERT_FALSE(receipt.hasFixedColorGrade()); // Light strength is zero.
    receipt.setLs(20);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
    receipt.setLs(0);
    ASSERT_FALSE(receipt.hasFixedColorGrade(true));
    receipt.setCamMatrixUsed(0);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
    ASSERT_FALSE(receipt.hasFixedColorGrade(true));
    receipt.setCamMatrixUsed(1);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    ASSERT_TRUE(receipt.hasFixedColorGrade(true));
}

TEST(LookLabelPolicy, IncompleteFinalChannelDoesNotApplyAnyGradation)
{
    ReceiptSettings receipt;
    const QString partial = QStringLiteral("0;1;1;0;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?");
    receipt.setGradationCurve(partial);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setGradationCurve(partial + QStringLiteral("1e-5;1e-5;1;1;"));
    ASSERT_TRUE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, SmallSliderMovementsRespectRenderThresholds)
{
    ReceiptSettings receipt;
    for (int direction : {-1, 1})
    {
        receipt.setContrast(direction);
        ASSERT_FALSE(receipt.hasFixedColorGrade());
        receipt.setContrast(2 * direction);
        ASSERT_TRUE(receipt.hasFixedColorGrade());
        receipt.setContrast(0);
        receipt.setGradientEnabled(true);
        receipt.setGradientExposure(direction);
        receipt.setGradientContrast(direction);
        ASSERT_FALSE(receipt.hasFixedColorGrade());
        receipt.setGradientContrast(2 * direction);
        ASSERT_TRUE(receipt.hasFixedColorGrade());
        receipt.setGradientContrast(0);
        receipt.setGradientExposure(2 * direction);
        ASSERT_TRUE(receipt.hasFixedColorGrade());
        receipt.setGradientExposure(0);
    }
    receipt.setClarity(-1);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setClarity(-2);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
    receipt.setClarity(1);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, ExplicitAsShotIsNeutralButAnEffectiveTintIsNot)
{
    ReceiptSettings receipt;
    receipt.setTemperature(5200);
    receipt.setTint(0);
    ASSERT_FALSE(receipt.hasFixedColorGrade(false, false, true, 5200, 0));
    ASSERT_TRUE(receipt.hasFixedColorGrade(false, false, true, 6000, 0));
    receipt.setTint(-3);
    ASSERT_TRUE(receipt.hasFixedColorGrade(false, false, true, 5200, 0));
    ASSERT_FALSE(receipt.hasFixedColorGrade(false, false, true, 5200, -3));
    receipt.setTemperature(-1);
    ASSERT_FALSE(receipt.hasFixedColorGrade(false, false, true, 5200, 0));
}

TEST(LookLabelPolicy, LegacyGammaAndDefaultTonemapDoNotOverrideTheTransfer)
{
    ReceiptSettings receipt;
    receipt.setTonemap(1); // the engine starts with Reinhard
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setTonemap(0);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setTonemap(2);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setTonemap(-1);
    receipt.setGamma(316);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setTransferFunction(QStringLiteral("x"));
    ASSERT_TRUE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, GradationEditorIgnoresEmptyInputAndStopsAfterBlue)
{
    ReceiptSettings receipt;
    const QString neutral = receipt.gradationCurve();
    receipt.setGradationCurve(QString());
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setGradationCurve(neutral + QStringLiteral("?"));
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setGradationCurve(neutral + QStringLiteral("?0;1;1;0;"));
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setGradationCurve(neutral.left(neutral.lastIndexOf('?')) + QStringLiteral("?0;1;1;0;?"));
    ASSERT_TRUE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, InteriorBlankInGradationIsAZeroCoordinate)
{
    ReceiptSettings receipt;
    QString curve = receipt.gradationCurve();
    curve.replace(0, QStringLiteral("1e-5;1e-5;").size(), QStringLiteral("1e-5;;1e-5;"));
    receipt.setGradationCurve(curve);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, CurveComparisonUsesWidgetPrecisionAndOptionalFinalSeparator)
{
    ReceiptSettings receipt;
    QString curve = receipt.gradationCurve();
    curve.replace(QStringLiteral("1;1;"), QStringLiteral("1.0000000001;1;"));
    curve.chop(1);
    receipt.setGradationCurve(curve);
    receipt.setHueVsHue(QStringLiteral("0;0;1.0000000001;0;"));
    ASSERT_FALSE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, ExtraZeroHeightHuePointsLeaveAllFourCurvesNeutral)
{
    ReceiptSettings receipt;
    const QString flat = QStringLiteral("0;0;0.5;0;1;0;");
    receipt.setHueVsHue(flat);
    receipt.setHueVsSaturation(flat);
    receipt.setHueVsLuminance(flat);
    receipt.setLumaVsSaturation(flat);
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setHueVsSaturation(QStringLiteral("0;0;0.5;0.00001;1;0;"));
    ASSERT_TRUE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, CompareNumericCurvesAndCreativeSwitch)
{
    ReceiptSettings receipt;
    receipt.setHueVsHue(QStringLiteral("0.0;0.0;1.0;0.0;"));
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setAllowCreativeAdjustments(false);
    ASSERT_TRUE(receipt.hasFixedColorGrade());
    receipt.setAllowCreativeAdjustments(true);
    receipt.setHueVsHue(QStringLiteral("0.0;0.1;1.0;0.0;"));
    ASSERT_TRUE(receipt.hasFixedColorGrade());
}

TEST(LookLabelPolicy, EquivalentIdentityGradationAndNegativeLighteningStayUngraded)
{
    ReceiptSettings receipt;
    receipt.setGradationCurve(QStringLiteral("0;0;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;"));
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setGradationCurve(QStringLiteral("1e-5;1e-5;1;1;?0;0;1;1;?0;0;1;1;?0;0;1;1;"));
    ASSERT_FALSE(receipt.hasFixedColorGrade());
    receipt.setGradationCurve(QStringLiteral("0;0;0.5;0.7;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;?1e-5;1e-5;1;1;"));
    ASSERT_TRUE(receipt.hasFixedColorGrade());

    ReceiptSettings negativeLighten;
    negativeLighten.setLightening(-1);
    ASSERT_FALSE(negativeLighten.hasFixedColorGrade());
    negativeLighten.setLightening(std::numeric_limits<int>::min());
    ASSERT_FALSE(negativeLighten.hasFixedColorGrade());
    negativeLighten.setLightening(1);
    ASSERT_TRUE(negativeLighten.hasFixedColorGrade());

    ReceiptSettings clampedVignette;
    clampedVignette.setVignetteStrength(50);
    clampedVignette.setVignetteRadius(80);
    clampedVignette.setVignetteShape(200);
    ASSERT_TRUE(clampedVignette.hasFixedColorGrade());
}

TEST(LookLabelPolicy, TextPerFlavor)
{
    ASSERT_EQ(std::string("Look: Classic"), labelText(true, "classic"));
    ASSERT_EQ(std::string("Look: Cinematic"), labelText(true, "cinematic"));
    ASSERT_EQ(std::string("Look: Film grade"), labelText(true, "film"));
    // The owner-ruled label for the Kodak Vision3 50D flavor (machine spelling vision50d).
    ASSERT_EQ(std::string("Look: Kodak Vision3 50D"), labelText(true, "vision50d"));
    // The owner-ruled label for the ARRI Alexa flavor (machine spelling alexa, 2026-11-29).
    ASSERT_EQ(std::string("Look: ARRI Alexa"), labelText(true, "alexa"));
    ASSERT_EQ(std::string("Look: ARRI Alexa"), labelText(true, " Alexa "));
    // The flavor name is matched trimmed and case-insensitively, like lookAssistSelectFlavor.
    ASSERT_EQ(std::string("Look: Cinematic"), labelText(true, " Cinematic "));
}

TEST(LookLabelPolicy, OffWhenLookAssistIsOffWhateverTheFlavor)
{
    ASSERT_EQ(std::string("Look: Off"), labelText(false, "classic"));
    ASSERT_EQ(std::string("Look: Off"), labelText(false, "cinematic"));
    ASSERT_EQ(std::string("Look: Off"), labelText(false, "vision50d"));
    ASSERT_EQ(std::string("Look: Off"), labelText(true, ""));
}

TEST(LookLabelPolicy, UnknownFlavorIsShownAsItIs)
{
    ASSERT_EQ(std::string("Look: mystery"), labelText(true, "mystery"));
}

// Catalogue L-04 (sol r4): Cinematic selected + Look Assist on + safety fallback -> the label names the baseline the
// screen shows, never "Cinematic". Built the way updateLookLabel builds it, from the applied outcome.
static std::string appliedLabel(bool on, const lookassist::LookAssistFlavorOutcome &outcome, const void *receipt,
                         const char *selected)
{
    const QString sel = QString::fromLatin1(selected);
    return look_label::appliedText(on, outcome.receiptValue(receipt, sel), outcome.fellBack(receipt)).toStdString();
}

TEST(LookLabelPolicy, L04SafetyFallbackNamesTheBaselineNotTheSelectedFlavor)
{
    int clip = 0, otherClip = 0;
    lookassist::LookAssistFlavorOutcome outcome;
    // Pending (no analysis landed yet): the selector's flavor, which is the clip's setting.
    outcome.begin();
    ASSERT_EQ(std::string("Look: Cinematic"), appliedLabel(true, outcome, &clip, "cinematic"));
    // The analysis fell back: the baseline sliders are on screen.
    outcome.landed(&clip, QStringLiteral("cinematic"), true);
    const std::string fellBack = appliedLabel(true, outcome, &clip, "cinematic");
    ASSERT_EQ(std::string("Look: Baseline (fallback)"), fellBack);
    ASSERT_TRUE(fellBack.find("Cinematic") == std::string::npos);
    // Look Assist off wins; another clip is not this clip's fallback.
    ASSERT_EQ(std::string("Look: Off"), appliedLabel(false, outcome, &clip, "cinematic"));
    ASSERT_EQ(std::string("Look: Cinematic"), appliedLabel(true, outcome, &otherClip, "cinematic"));
    ASSERT_EQ(std::string("Look: Cinematic"), appliedLabel(true, outcome, nullptr, "cinematic"));
    // Applied: the flavor the analysis applied.
    outcome.landed(&clip, QStringLiteral("cinematic"), false);
    ASSERT_EQ(std::string("Look: Cinematic"), appliedLabel(true, outcome, &clip, "cinematic"));
    // Cleared (Look Assist off / flavor changed): back to the selector.
    outcome.landed(&clip, QStringLiteral("cinematic"), true);
    outcome.clear();
    ASSERT_EQ(std::string("Look: Cinematic"), appliedLabel(true, outcome, &clip, "cinematic"));
}

TEST(LookLabelWiring, L04LabelReadsTheAppliedOutcomeAndRefreshesWhenAnalysisLands)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString update = functionBody(mw, QStringLiteral("void MainWindow::updateLookLabel( void )"));
    ASSERT_TRUE(update.contains(QStringLiteral("look_label::shownText(\n        lookOn, m_lookAssistFlavorOutcome, lookReceipt,")));
    ASSERT_FALSE(update.contains(QStringLiteral("look_label::appliedText(")));
    ASSERT_FALSE(update.contains(QStringLiteral("look_label::text(")));

    // Every place an analysis lands (applied or safety fallback) re-derives the label before it logs or leaves:
    // an updateLookLabel() call after each landed( ... ) and before the next logInteractionEvent( or return.
    const QString landedCall = QStringLiteral("m_lookAssistFlavorOutcome.landed(");
    const QRegularExpression leaves(QStringLiteral("logInteractionEvent\\(|\\breturn\\b"));
    int landedSites = 0;
    for ( int at = mw.indexOf(landedCall); at >= 0; at = mw.indexOf(landedCall, at + 1) )
    {
        ++landedSites;
        const int bound = leaves.match(mw, at).capturedStart();
        ASSERT_TRUE(bound > at);
        const int refresh = mw.indexOf(QStringLiteral("updateLookLabel();"), at);
        ASSERT_TRUE(refresh > at && refresh < bound);
    }
    ASSERT_EQ(6, landedSites);   // async fail-closed, async post-measure fallback, async applied, sync fallback, sync applied, cache hit
}

// CoS r5: begin() forgets the last outcome, so a label re-derived while the analysis is pending would name the
// selected flavor while the previous look (here the fallback baseline) is still on screen. The label is therefore
// deliberately left as it is until the analysis lands.
TEST(LookLabelPolicy, PendingAnalysisKeepsThePreviousLabelUntilItLands)
{
    int clip = 0;
    lookassist::LookAssistFlavorOutcome outcome;
    outcome.landed(&clip, QStringLiteral("cinematic"), true);
    ASSERT_EQ(std::string("Look: Baseline (fallback)"), appliedLabel(true, outcome, &clip, "cinematic"));
    outcome.begin();
    ASSERT_EQ(std::string("Look: Cinematic"), appliedLabel(true, outcome, &clip, "cinematic"));

    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString beginCall = QStringLiteral("m_lookAssistFlavorOutcome.begin();");
    const int begin = mw.indexOf(beginCall);
    ASSERT_TRUE(begin >= 0);
    ASSERT_EQ(-1, mw.indexOf(beginCall, begin + 1));   // one analysis entry point
    ASSERT_TRUE(mw.indexOf(QStringLiteral("// No updateLookLabel() here on purpose"), begin) > begin);
    const int firstLanded = mw.indexOf(QStringLiteral("m_lookAssistFlavorOutcome.landed("), begin);
    ASSERT_TRUE(firstLanded > begin);
    ASSERT_FALSE(mw.mid(begin, firstLanded - begin).contains(QStringLiteral("updateLookLabel();")));
}

// CoS r6 (PR #459): the pin above covers only the text from begin() to the first landed(). While the analysis is
// pending other callers re-derive the label -- a fullscreen toggle (on_actionFullscreen_triggered) and setSliders --
// and after a fallback they named the selected flavor while the baseline was still on screen. The pending state now
// lives in the ONE derivation, look_label::shownText, which every caller reaches through updateLookLabel.
TEST(LookLabelPolicy, PendingAnalysisPinHoldsForEveryRederivation)
{
    int clip = 0, otherClip = 0;
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    const auto shown = [&](bool on, const void *receipt) {
        return look_label::shownText(on, outcome, receipt, cinematic).toStdString();
    };
    const std::string baseline("Look: Baseline (fallback)");

    outcome.landed(&clip, cinematic, true);   // the analysis fell back: the baseline sliders are on screen
    ASSERT_EQ(baseline, shown(true, &clip));
    outcome.begin();                          // a new analysis is pending; the baseline is still on screen
    ASSERT_EQ(baseline, shown(true, &clip));  // fullscreen toggle mid-analysis: updateLookLabel re-derives
    ASSERT_EQ(baseline, shown(true, &clip));  // setSliders mid-analysis: updateLookLabel re-derives
    outcome.begin();                          // the sync pass re-running as master's is still the same pending run
    ASSERT_EQ(baseline, shown(true, &clip));
    // Only the label is pinned: the receipt and the telemetry still read the selector's value while pending.
    ASSERT_EQ(std::string("cinematic"), outcome.receiptValue(&clip, cinematic).toStdString());
    ASSERT_FALSE(outcome.fellBack(&clip));
    ASSERT_TRUE(outcome.appliedName().isEmpty());
    // Look Assist off still wins, and another clip's label is not this clip's fallback (nothing landed on it: r9 A1,
    // the baseline, never the selected flavor).
    ASSERT_EQ(std::string("Look: Off"), shown(false, &clip));
    ASSERT_EQ(std::string("Look: Baseline"), shown(true, &otherClip));
    // It lands applied: the flavor applied.
    outcome.landed(&clip, cinematic, false);
    ASSERT_EQ(std::string("Look: Cinematic"), shown(true, &clip));
    // Pending after an applied grade keeps naming it, and a fallback landing then names the baseline.
    outcome.begin();
    ASSERT_EQ(std::string("Look: Cinematic"), shown(true, &clip));
    outcome.landed(&clip, cinematic, true);
    ASSERT_EQ(baseline, shown(true, &clip));
    // clear() (Look Assist off, flavor changed) ends the pending run; the baseline is restored, so the label says so
    // (r9 A2: it used to name the selector's flavor before the new analysis landed).
    outcome.begin();
    outcome.clear();
    ASSERT_EQ(std::string("Look: Baseline"), shown(true, &clip));
}

// r9 adversary A1/A2 (e3704ee7): the label names a flavor only once an analysis LANDED on this receipt.
// A1: Look Assist on with the analysis never running (MLVAPP_NO_LOOK_ASSIST, or an apply.skip) -- nothing ever lands, the
//     baseline stays on screen, and the label must not read "Look: Cinematic" forever.
// A2: a landed fallback, then the flavor changes: the dropdown clears the outcome and restores the baseline, and the new
//     analysis begin()s from that empty outcome -- every re-derivation until it lands shows the baseline, not "Film grade".
TEST(LookLabelPolicy, R9AFlavorIsNamedOnlyOnceAnAnalysisLandedOnThisReceipt)
{
    int clip = 0;
    const QString cinematic = QStringLiteral("cinematic");
    const QString film = QStringLiteral("film");
    const auto shown = [&](const lookassist::LookAssistFlavorOutcome &o, const QString &selected) {
        return look_label::shownText(true, o, &clip, selected).toStdString();
    };

    lookassist::LookAssistFlavorOutcome never;                    // A1: no analysis ever ran
    ASSERT_EQ(std::string("Look: Baseline"), shown(never, cinematic));
    // The receipt and the telemetry keep the selector's value: only the label changed.
    ASSERT_EQ(std::string("cinematic"), never.receiptValue(&clip, cinematic).toStdString());

    lookassist::LookAssistFlavorOutcome outcome;                  // A2
    outcome.landed(&clip, cinematic, true);
    ASSERT_EQ(std::string("Look: Baseline (fallback)"), shown(outcome, cinematic));
    outcome.clear();                                              // on_comboBoxLookAssistFlavor_currentIndexChanged
    ASSERT_EQ(std::string("Look: Baseline"), shown(outcome, film));
    outcome.begin();                                              // the replacement analysis is pending
    ASSERT_EQ(std::string("Look: Baseline"), shown(outcome, film));
    ASSERT_TRUE(shown(outcome, film).find("Film") == std::string::npos);
    outcome.landed(&clip, film, false);                           // it lands applied
    ASSERT_EQ(std::string("Look: Film grade"), shown(outcome, film));
    // Off still wins.
    ASSERT_EQ(std::string("Look: Off"), look_label::shownText(false, outcome, &clip, film).toStdString());
}

// Adversary r11 A1. Clip A is loaded with a landed Cinematic grade and Look Assist on; an empty clip B is imported, so
// addFileToSession makes B the active row and pumps events before B's loader runs. B's receipt defaults Look Assist on and
// nothing landed on it. F11 in that pump re-derives the label, and A is still what is on screen. No clip is opened here.
TEST(LookLabelPolicy, A1LabelNamesTheReceiptThatOwnsTheLoadedClipNotTheActiveRow)
{
    int receiptA = 0, receiptB = 0;
    const void *receipts[] = { &receiptA, &receiptB };
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    outcome.landed(&receiptA, cinematic, false);

    const int rowA = 0, rowB = 1, rows = 2;
    int loadedRow = rowA;
    const auto isLoadedRow = [&loadedRow](int row) { return row == loadedRow; };
    // The label as updateLookLabel derives it, with the checkbox still describing A.
    const auto label = [&](int activeRow) {
        const int owner = look_label::loadedClipOwnerRow(activeRow, rows, isLoadedRow);
        const bool on = look_label::lookOnForOwner(owner >= 0, true, owner >= 0 && owner == activeRow, true);
        return look_label::shownText(on, outcome, on ? receipts[owner] : nullptr, cinematic).toStdString();
    };

    // The pairing A1 reported: A's outcome read through B's receipt would say "Look: Baseline" over Cinematic A.
    ASSERT_EQ(std::string("Look: Baseline"), look_label::shownText(true, outcome, &receiptB, cinematic).toStdString());
    // B is active and A is loaded: the owner is A, and the label keeps naming A's look.
    ASSERT_EQ(rowA, look_label::loadedClipOwnerRow(rowB, rows, isLoadedRow));
    ASSERT_EQ(std::string("Look: Cinematic"), label(rowB));
    // B's open succeeds: B owns the clip, and nothing has landed on it.
    loadedRow = rowB;
    ASSERT_EQ(rowB, look_label::loadedClipOwnerRow(rowB, rows, isLoadedRow));
    ASSERT_EQ(std::string("Look: Baseline"), label(rowB));
}

// Adversary r12 A1. Clip A is loaded with Cinematic landed; Open Session's Search gives a second row A's path (that branch has
// no duplicate check), so the row is active before its loader runs, and the name alone matches both rows. F11 in that pump.
TEST(LookLabelPolicy, A1r12SamePathTwiceTheRecordedRowOwnsTheClip)
{
    int receiptA = 0, receiptB = 0;
    const void *receipts[] = { &receiptA, &receiptB };
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    outcome.landed(&receiptA, cinematic, false);

    const int rowA = 0, rowB = 1, rows = 2;
    const void *recorded = &receiptA;
    // Both rows hold the loaded path.
    const auto isLoadedRow = [&](int row) {
        return loadedClipHeldByRow(true, recorded != nullptr, receipts[row] == recorded);
    };

    // The row's own open has not run: the recorded row owns the clip, and the label keeps naming A's look.
    ASSERT_FALSE(isLoadedRow(rowB));
    ASSERT_TRUE(isLoadedRow(rowA));
    const int before = look_label::loadedClipOwnerRow(rowB, rows, isLoadedRow);
    ASSERT_EQ(rowA, before);
    ASSERT_EQ(std::string("Look: Cinematic"), look_label::shownText(true, outcome, receipts[before], cinematic).toStdString());
    // Its open succeeds and records it: the new row owns the clip, and nothing has landed on it.
    recorded = &receiptB;
    const int after = look_label::loadedClipOwnerRow(rowB, rows, isLoadedRow);
    ASSERT_EQ(rowB, after);
    ASSERT_EQ(std::string("Look: Baseline"), look_label::shownText(true, outcome, receipts[after], cinematic).toStdString());
    // Nothing recorded (an open that found no row of its file): the name decides and the active row breaks the tie.
    recorded = nullptr;
    ASSERT_EQ(rowB, look_label::loadedClipOwnerRow(rowB, rows, isLoadedRow));
    // A row without the path never holds the clip, recorded or not.
    ASSERT_FALSE(loadedClipHeldByRow(false, true, true));
    ASSERT_FALSE(loadedClipHeldByRow(false, false, false));
}

// Adversary r12 (ae85cc59) A2. Rows A and B share a path. A is loaded with Cinematic landed and B has Look Assist off. A's row is
// removed and B's replacement open is refused: A's image and settings stay. No row owns that clip, so the label keeps its text.
TEST(LookLabelPolicy, A2r12bRemovingTheRecordedRowGivesTheClipToNoOtherRow)
{
    int receiptGone = 0, receiptB = 0;
    const void *recorded = &receiptGone;   // the row left the session; the record still names it
    const auto isLoadedRow = [&](int) { return loadedClipHeldByRow(true, recorded != nullptr, &receiptB == recorded); };
    const int owner = look_label::loadedClipOwnerRow(0, 1, isLoadedRow);
    ASSERT_EQ(-1, owner);
    ASSERT_TRUE(look_label::keepsTextWithoutOwner(true, owner));
    // A successful open of B records it, and B owns the clip.
    recorded = &receiptB;
    ASSERT_EQ(0, look_label::loadedClipOwnerRow(0, 1, isLoadedRow));
}

// Adversary r12 (ae85cc59) A1. An export job loaded clip B and graded clone Q of B's session receipt S; the final reopen of A
// failed, so B's clip and Q's grade stay loaded. S owns the clip by row, and the outcome is read under Q.
TEST(LookLabelPolicy, A1r12bAnExportJobsOutcomeIsReadUnderItsClone)
{
    int cloneQ = 0, sessionS = 0;
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    outcome.landed(&cloneQ, cinematic, false);
    const auto label = [&](const void *applied, const void *owner) {
        return look_label::shownText(true, outcome, look_label::outcomeKey(applied, owner), cinematic).toStdString();
    };
    // The pairing A1 reported, and the fix.
    ASSERT_EQ(std::string("Look: Baseline"), look_label::shownText(true, outcome, &sessionS, cinematic).toStdString());
    ASSERT_EQ(std::string("Look: Cinematic"), label(&cloneQ, &sessionS));
    // A synchronous safety fallback keeps its suffix.
    outcome.landed(&cloneQ, cinematic, true);
    ASSERT_EQ(std::string("Look: Baseline (fallback)"), label(&cloneQ, &sessionS));
    // Nothing applied on record: the owner.
    outcome.landed(&sessionS, cinematic, false);
    ASSERT_EQ(std::string("Look: Cinematic"), label(nullptr, &sessionS));
    // After an open the two are the same receipt.
    ASSERT_EQ(std::string("Look: Cinematic"), label(&sessionS, &sessionS));
}

TEST(LookLabelWiring, A1r12bTheExportJobsCloneIsTheKeyUntilTheNextOpenRecordsARow)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(functionBody(mw, QStringLiteral("void MainWindow::updateLookLabel( void )"))
                    .contains(QStringLiteral("const void *lookReceipt = lookOn ? look_label::outcomeKey( m_lookLabelAppliedReceipt, owner ) : nullptr;")));
    // The clone becomes the key before setSliders, whose analysis can land on it.
    const int key = mw.indexOf(QStringLiteral("m_lookLabelAppliedReceipt = m_exportQueue.first();"));
    const int apply = mw.indexOf(QStringLiteral("setSliders( m_exportQueue.first(), false );"));
    ASSERT_TRUE(key >= 0 && apply > key);
    // Every open puts it back on the recorded row.
    ASSERT_TRUE(functionBody(mw, QStringLiteral("void MainWindow::recordLoadedClipReceipt( const QString &fileName, int openerRow )"))
                    .contains(QStringLiteral("m_lookLabelAppliedReceipt = m_loadedClipReceipt;")));
    // Pin count update (r14, adversary r14 0d87c82e A1; was 2): the third writer is the async landing's labelFollowsLanding
    // (LookLabelWiring.A1r14EveryAsyncLandingMovesTheLabelKeyToItsReceipt pins it).
    // Pin count update (r16, adversary r16 39d1a995 A1; was 3): the fourth writer is setSliders applying the active row's
    // receipt while another receipt is the key (LookLabelWiring.A1r16SetSlidersOfTheActiveRowMovesTheKeyBeforeAnySlider).
    // Pin count update (r17, adversary r16 efd170f4 A1; was 4, and 1 for "= receipt;"): the fifth writer is setSliders re-asserting
    // the key it wrote once its modal work returned (LookLabelWiring.A1r17SetSlidersReassertsItsKeyAfterTheLastModal pins it).
    // Pin count update (r17 iteration 1, adversary r17 4fcae002 A1; was 5, and 2 for "= receipt;"): the sixth writer is
    // labelFollowsActiveSliders (LookLabelWiring.A1r17bEveryGradeOfTheActiveSlidersMovesTheKeyFirst pins it).
    ASSERT_EQ(6, mw.count(QStringLiteral("m_lookLabelAppliedReceipt = ")));
    ASSERT_EQ(1, mw.count(QStringLiteral("m_lookLabelAppliedReceipt = activeReceipt;")));
    ASSERT_EQ(3, mw.count(QStringLiteral("m_lookLabelAppliedReceipt = receipt;")));
}

// Adversary r16 (39d1a995) A1. A owns the loaded clip with Look Assist on and Cinematic landed; B is active with attached sliders
// during addFileToSession's event pump. A paste onto B of a receipt with Look Assist off (baseline valid, exposure -100; Exposure and
// Raw Correction Enable selected) runs setSliders(B): B's disabled baseline grades A's clip. RED on 39d1a995: the key stayed A, so
// the label read A's switch and outcome, "Look: Cinematic" over B's baseline.
TEST(LookLabelPolicy, A1r16APasteOntoTheActiveRowInAnotherOwnersPumpIsLabelledUnderThatRow)
{
    int receiptA = 0, receiptB = 0, scratch = 0, cloneQ = 0;
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    outcome.landed(&receiptA, cinematic, false);
    const bool switchA = true;
    bool switchB = false;   // B's switch after the paste
    // setSliders(B): the key follows the active row's receipt, with B's switch recorded (MainWindow::setSliders).
    const void *applied = &receiptA;
    bool recorded = false;
    const auto setSlidersB = [&]() {
        if( look_label::slidersSetAppliedKey(&receiptB, &receiptB, applied) ) { applied = &receiptB; recorded = switchB; }
    };
    setSlidersB();
    ASSERT_EQ(static_cast<const void *>(&receiptB), applied);
    // B's baseline goes back with Look Assist off: the else-if restore, no mark (restoreMarksBaseline is the enabled branch's).
    // updateLookLabel for the owner A (B is active, so the selector does not describe A).
    const auto derive = [&]() {
        const bool lookSwitch = look_label::appliedLookSwitch(applied, &receiptA, switchA, recorded);
        const bool on = look_label::lookOnForOwner(true, lookSwitch, look_label::selectorDescribesOwner(false, true), false);
        return look_label::shownText(on, outcome, on ? look_label::outcomeKey(applied, &receiptA) : nullptr, cinematic).toStdString();
    };
    printf("[A1r16p] label=\"%s\"\n", derive().c_str());
    ASSERT_EQ(std::string("Look: Off"), derive());
    // The freeze never keeps A's text over it: the key is not the owner's.
    ASSERT_FALSE(look_label::keepsTextForInactiveOwner(true, applied, &receiptA, false, true, true, true));
    // Adversary r16 (2200ebe1) A1: a second paste onto B, now with Look Assist ON (baseline valid, exposure 0). B is the key
    // already; setSliders(B) records its switch again and marks B's baseline: "Look: Baseline". RED on 2200ebe1: the switch
    // recorded by the first paste (off) stayed, so the label read "Look: Off" over B's enabled baseline.
    switchB = true;
    setSlidersB();
    outcome.baselineRestored(&receiptB);
    printf("[A1r16p2] label=\"%s\"\n", derive().c_str());
    ASSERT_EQ(std::string("Look: Baseline"), derive());
    // The reverse order: on, then off.
    switchB = false;
    setSlidersB();
    ASSERT_EQ(std::string("Look: Off"), derive());
    // The literal rule: the active row's receipt, whether or not it is the key already.
    ASSERT_TRUE(look_label::slidersSetAppliedKey(&receiptB, &receiptB, &receiptA));
    ASSERT_TRUE(look_label::slidersSetAppliedKey(&receiptB, &receiptB, &receiptB));    // the key already: its switch again
    ASSERT_TRUE(look_label::slidersSetAppliedKey(&receiptA, &receiptA, &receiptA));    // the opener recorded it (owner: live switch)
    ASSERT_FALSE(look_label::slidersSetAppliedKey(&receiptA, &receiptB, &receiptA));   // A applied while B is active (A1r16 open)
    ASSERT_FALSE(look_label::slidersSetAppliedKey(&scratch, &receiptB, &receiptA));    // Reset Sliders' defaults
    ASSERT_FALSE(look_label::slidersSetAppliedKey(&cloneQ, &receiptB, &cloneQ));       // the export's clone
    ASSERT_FALSE(look_label::slidersSetAppliedKey(nullptr, nullptr, &receiptA));
    // The owner's own apply records a switch nobody reads: an owner key reads its live switch.
    ASSERT_TRUE(look_label::appliedLookSwitch(&receiptA, &receiptA, true, false));
}

TEST(LookLabelWiring, A1r16SetSlidersOfTheActiveRowMovesTheKeyBeforeAnySlider)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString sliders = functionBody(mw, QStringLiteral("void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)"));
    const int detached = sliders.indexOf(QStringLiteral("if( m_slidersDetachedFromReceipt )"));
    const int rule = sliders.indexOf(QStringLiteral(
        "if( m_fileLoaded && SESSION_CLIP_COUNT > 0 && SESSION_ACTIVE_CLIP_ROW >= 0\n"
        "     && look_label::slidersSetAppliedKey( receipt, ACTIVE_RECEIPT, m_lookLabelAppliedReceipt ) )"));
    const int key = sliders.indexOf(QStringLiteral("m_lookLabelAppliedReceipt = receipt;"), rule);
    const int sw = sliders.indexOf(QStringLiteral("m_lookLabelAppliedCloneLookAssist = receipt->lookAssistEnabled();"), key);
    const int first = sliders.indexOf(QStringLiteral("ui->horizontalSliderExposure->setValue( receipt->exposure() );"));
    ASSERT_TRUE(detached >= 0 && rule > detached && key > rule && sw > key && first > sw);
    // ... and before the relabel and the baseline mark, which read the key.
    ASSERT_TRUE(sliders.indexOf(QStringLiteral("updateLookLabel();   // both signals were blocked above")) > sw);
    ASSERT_TRUE(sliders.indexOf(QStringLiteral("look_label::restoreMarksBaseline( receipt, m_lookLabelAppliedReceipt, activeReceiptAtLoad )")) > sw);
}

// Adversary r14 (0d87c82e) A1. MLVAPP_LOOK_ASSIST_ASYNC=1. A is active, owns the clip and has Look Assist on; an export applies
// clone Q, which becomes the label key, and Q's analysis is dispatched. The queued result lands on the ACTIVE receipt (A) and grades
// its sliders (MainWindow.cpp async apply), then the final reopen fails, so nothing records a row. RED on 0d87c82e: the key stayed Q,
// whose outcome holds nothing, so the label read "Look: Baseline" over the Cinematic grade (and a fallback lost its suffix).
TEST(LookLabelPolicy, A1r14AnAsyncLandingIsReadUnderTheReceiptItLandedOn)
{
    int cloneQ = 0, sessionA = 0;
    const QString cinematic = QStringLiteral("cinematic");
    for( const bool fallback : { false, true } )
    {
        lookassist::LookAssistFlavorOutcome outcome;
        const void *applied = &cloneQ;            // the export site's key
        bool recordedCloneSwitch = true;          // ... with the clone's own switch
        outcome.landed(&sessionA, cinematic, fallback);   // the async result lands on the active receipt
        // labelFollowsLanding: the key moves to the receipt the result landed on, and that receipt's live switch decides.
        applied = &sessionA;
        recordedCloneSwitch = false;
        const bool lookSwitch = look_label::appliedLookSwitch(applied, &sessionA, true, recordedCloneSwitch);
        const bool on = look_label::lookOnForOwner(true, lookSwitch, look_label::selectorDescribesOwner(true, false), false);
        ASSERT_EQ(std::string(fallback ? "Look: Baseline (fallback)" : "Look: Cinematic"),
                  look_label::shownText(on, outcome, on ? look_label::outcomeKey(applied, &sessionA) : nullptr, cinematic).toStdString());
        // The pairing A1 reported: read under the clone, nothing landed there.
        ASSERT_EQ(std::string("Look: Baseline"),
                  look_label::shownText(true, outcome, look_label::outcomeKey(&cloneQ, &sessionA), cinematic).toStdString());
    }
}

TEST(LookLabelWiring, A1r14EveryAsyncLandingMovesTheLabelKeyToItsReceipt)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString apply = functionBody(mw, QStringLiteral("void MainWindow::applyLookAssistToReceipt( ReceiptSettings *receipt,"));
    ASSERT_FALSE(apply.isEmpty());
    // Defined once, after the ownership guard, and setting the key with the switch rule of a recorded row.
    const int guard = apply.indexOf(QStringLiteral("if( !receiptOwnedByLoadedClip( \"look-assist-async-apply\" ) )"));
    const int helper = apply.indexOf(QStringLiteral("const auto labelFollowsLanding = [this, activeReceipt]()"));
    ASSERT_TRUE(guard >= 0 && helper > guard);
    // Adversary r14 (2c5a92ed) A1: an export clone Q's result (A active, A's switch off) graded A and the re-keyed label read
    // "Look: Off" over it. The result now grades only the receipt it analysed, so the landing, the grade and the label key are one
    // receipt; a mismatch is dropped (marker cleared) before anything is applied.
    const int analysed = apply.indexOf(QStringLiteral("if( receipt != activeReceipt )"), guard);
    const int dropped = apply.indexOf(QStringLiteral("reason=analysed_receipt_not_active"), analysed);
    ASSERT_TRUE(analysed > guard && helper > analysed && dropped > analysed && helper > dropped);
    ASSERT_TRUE(apply.mid(analysed, dropped - analysed).contains(QStringLiteral("m_lookAssistApplied.clearIf( receipt );")));
    ASSERT_TRUE(apply.indexOf(QStringLiteral("m_lookAssistFlavorOutcome.landed( activeReceipt, "), guard) > helper);
    ASSERT_EQ(1, apply.count(QStringLiteral("const auto labelFollowsLanding = ")));
    const int keyAt = apply.indexOf(QStringLiteral("m_lookLabelAppliedReceipt = activeReceipt;"), helper);
    const int swAt = apply.indexOf(QStringLiteral("m_lookLabelAppliedCloneLookAssist = false;"), helper);
    ASSERT_TRUE(keyAt > helper && swAt > keyAt);
    // Every async landing (on activeReceipt) is followed at once by it, before the label is re-derived.
    const QString landing = QStringLiteral("m_lookAssistFlavorOutcome.landed( activeReceipt, ");
    int count = 0;
    for( int at = apply.indexOf(landing); at >= 0; at = apply.indexOf(landing, at + 1) )
    {
        ++count;
        const int eol = apply.indexOf(QLatin1Char('\n'), at);
        const int next = apply.indexOf(QStringLiteral("labelFollowsLanding();"), eol);
        const int relabel = apply.indexOf(QStringLiteral("updateLookLabel();"), eol);
        printf("[A1r14] landing at=%d follows=%d relabel=%d\n", at, next, relabel);
        ASSERT_TRUE(next > eol && relabel > next);
        ASSERT_TRUE(apply.mid(eol, next - eol).trimmed().isEmpty());   // the very next statement
    }
    ASSERT_EQ(3, count);
    ASSERT_EQ(3, apply.count(QStringLiteral("labelFollowsLanding();")));
}

namespace
{
// r15 (sol r14 B1, catalogue L-08): the async Look Assist sequence of MainWindow.cpp, reduced to its state. dispatch is
// applyLookAssistToReceipt's async branch (generation bump, target recorded, outcome pending); disable is one of the three
// disable paths (the switch, a disabled paste through replaceReceipt, a reset to a disabled default), each followed by
// invalidateLookAssistAsyncOnDisable when `invalidating`; deliver is the queued lambda (generation check, r14 identity guard,
// the delivery check, then the preset write and the landing). The wiring test below pins MainWindow to this order.
struct L08Receipt { bool on = true; int exposure = 0; };
enum class L08Disable { Toggle, DisabledPaste, DisabledDefaultReset };

struct L08Async
{
    int generation = 0;
    const void *target = nullptr;
    int presetWrites = 0;
    lookassist::LookAssistFlavorOutcome outcome;
    lookassist::LookAssistAppliedMarker marker;   // the de-dupe: set once the dispatch returns (setSliders / frame-ready)

    int dispatch(const L08Receipt *receipt)
    {
        outcome.begin();
        target = receipt;
        const int dispatched = ++generation;
        marker.markApplied(receipt);
        return dispatched;
    }
    // A toggle-on's frame-ready step analyses again only when the marker does not name the receipt (dedup_skip otherwise).
    bool toggleOnAnalyses(const L08Receipt *receipt) const { return !marker.isApplied(receipt); }
    void disable(L08Receipt *receipt, L08Disable how, bool invalidating)
    {
        receipt->on = false;
        receipt->exposure = 0;                       // every disable path puts the baseline back
        if( how == L08Disable::Toggle ) outcome.clear();   // the switch also forgets the outcome; paste and reset do not
        if( invalidating && look_label::disableInvalidatesAsync(receipt, receipt->on, target) )
        {
            ++generation;
            target = nullptr;
            marker.clearIf(receipt);   // adversary r15 A1: the worker's early-out queues nothing, so the marker is released here
        }
    }
    // The worker's pre-render early-out (MainWindow.cpp: generation changed before the render): it returns, queuing nothing.
    bool workerRuns(int dispatchGeneration) const { return generation == dispatchGeneration; }
    void deliver(int dispatchGeneration, L08Receipt *analysed, L08Receipt *active, int presetExposure, const QString &flavor)
    {
        if( generation != dispatchGeneration ) { marker.clearIf(analysed); return; }   // stale generation
        if( analysed != active ) { marker.clearIf(analysed); return; }                  // r14: grades only what it analysed
        if( !look_label::asyncResultLands(analysed, active, active->on) )              // r15: Look Assist off at delivery
        {
            marker.clearIf(analysed);
            return;
        }
        active->exposure = presetExposure;
        ++presetWrites;
        outcome.landed(active, flavor, false);
    }
    std::string label(const L08Receipt *owner) const
    {
        return look_label::shownText(owner->on, outcome, owner, QString()).toStdString();
    }
};
} // namespace

// Sol r14 B1, catalogue L-08: async analysis on A -> Look Assist turned off on A before the callback -> the callback arrives.
// MLVAPP_LOOK_ASSIST_ASYNC=1. RED on abf182a4 (no delivery check, no invalidation): the result passed the generation, ownership
// and identity guards, wrote its preset and landed, and the label re-derived "Look: Off" over the grade.
TEST(LookLabelPolicy, L08AnAsyncResultDeliveredAfterLookAssistWasTurnedOffNeverGrades)
{
    const int kPreset = 37;   // any non-baseline exposure
    const L08Disable paths[] = { L08Disable::Toggle, L08Disable::DisabledPaste, L08Disable::DisabledDefaultReset };
    for( const char *flavor : { "cinematic", "film", "vision50d" } )
    {
        for( const L08Disable how : paths )
        {
            // invalidating=false is a path that turns it off without the invalidation (an automation receipt, setReceipt from
            // the checkbox): the delivery check alone must hold. invalidating=true is the three named disable paths.
            for( const bool invalidating : { false, true } )
            {
                L08Async async;
                L08Receipt a;
                const int generation = async.dispatch(&a);
                async.disable(&a, how, invalidating);
                if( invalidating ) ASSERT_TRUE(async.generation != generation);   // the in-flight analysis is invalidated
                async.deliver(generation, &a, &a, kPreset, QString::fromLatin1(flavor));
                printf("[L08] flavor=%s path=%d invalidating=%d writes=%d exposure=%d label=\"%s\"\n", flavor,
                       static_cast<int>(how), invalidating ? 1 : 0, async.presetWrites, a.exposure, async.label(&a).c_str());
                ASSERT_EQ(0, async.presetWrites);
                ASSERT_EQ(0, a.exposure);                                  // the baseline stays on screen
                ASSERT_EQ(std::string("Look: Off"), async.label(&a));
                // Turned back on later, nothing stale has landed: the label reads the baseline until a new analysis lands, and
                // the de-dupe marker no longer names A, so the toggle's frame-ready step analyses it again.
                a.on = true;
                ASSERT_EQ(std::string("Look: Baseline"), async.label(&a));
                ASSERT_TRUE(async.toggleOnAnalyses(&a));
            }
        }
    }
}

// Adversary r15 (2b8e79d8) A1. MLVAPP_LOOK_ASSIST_ASYNC=1; A enabled with a valid baseline; dispatch marks A applied. Before the
// worker reaches its pre-render check, a paste with Look Assist off (Raw Correction Enable selected) invalidates it; the worker
// takes the early-out and queues nothing. Tick Look Assist on. RED on 2b8e79d8: the marker still named A, so the frame-ready step
// dedup_skipped and A was never analysed again (no worker left to land or to clear it).
TEST(LookLabelPolicy, A1r15AnInvalidatedAnalysisReleasesTheMarkerSoTurningItBackOnAnalysesAgain)
{
    for( const L08Disable how : { L08Disable::Toggle, L08Disable::DisabledPaste, L08Disable::DisabledDefaultReset } )
    {
        L08Async async;
        L08Receipt a;
        const int generation = async.dispatch(&a);
        ASSERT_FALSE(async.toggleOnAnalyses(&a));          // dispatched: a second trigger is a dedup_skip
        async.disable(&a, how, true);
        ASSERT_FALSE(async.workerRuns(generation));         // the early-out: no callback is queued
        a.on = true;
        printf("[A1r15] path=%d analyses_again=%d\n", static_cast<int>(how), async.toggleOnAnalyses(&a) ? 1 : 0);
        ASSERT_TRUE(async.toggleOnAnalyses(&a));
        // ... and that analysis lands as normal.
        const int again = async.dispatch(&a);
        async.deliver(again, &a, &a, 37, QStringLiteral("film"));
        ASSERT_EQ(1, async.presetWrites);
        ASSERT_EQ(std::string("Look: Film grade"), async.label(&a));
    }
}

namespace
{
// updateLookLabel's derivation (MainWindow.cpp), for the owner row's receipt `owner` and the applied key `applied`.
// r16: the grade is the one `previous` was derived for (no setSliders, landing or new key since), as in the paste case.
// r18 (adversary r17 dc21c1c9 A1): `regraded` is a regrade since then (the switch handler's or setSliders' count): sameGrade fails.
std::string derivedLabel(const QString &previous, const lookassist::LookAssistFlavorOutcome &outcome, const void *applied,
                         const void *owner, bool ownerSwitch, bool ownerIsActive, bool slidersAttached, bool checkbox,
                         bool recordedCloneSwitch = false, bool regraded = false)
{
    const bool lookSwitch = look_label::appliedLookSwitch(applied, owner, ownerSwitch, recordedCloneSwitch);
    const bool lookOn = look_label::lookOnForOwner(owner != nullptr, lookSwitch,
                                                   look_label::selectorDescribesOwner(ownerIsActive, slidersAttached), checkbox);
    const void *key = lookOn ? look_label::outcomeKey(applied, owner) : nullptr;
    const bool keepText = look_label::keepsTextWithoutOwner(true, owner ? 0 : -1)
                       || look_label::keepsTextForInactiveOwner(true, applied, owner, ownerIsActive, slidersAttached, !previous.isEmpty(),
                                                                !regraded);
    return (keepText ? previous : look_label::shownText(lookOn, outcome, key, QString())).toStdString();
}

// r16 (adversary r15 1834b72e A1): updateLookLabel with its state -- the text, the grade it was derived for and setSliders'
// count (MainWindow::setSliders bumps it before it touches a slider). Same calls, same order as MainWindow.cpp.
struct LabelModel
{
    QString text;
    look_label::LabelGrade derived;
    quint64 slidersApplied = 0;

    // r17: `recordedSwitch` is m_lookLabelAppliedCloneLookAssist (read only while the key is not the owner's).
    std::string update(const lookassist::LookAssistFlavorOutcome &outcome, const void *applied, const void *owner, bool ownerSwitch,
                       bool ownerIsActive, bool slidersAttached, bool checkbox, bool recordedSwitch = false)
    {
        const bool lookSwitch = look_label::appliedLookSwitch(applied, owner, ownerSwitch, recordedSwitch);
        const bool lookOn = look_label::lookOnForOwner(owner != nullptr, lookSwitch,
                                                       look_label::selectorDescribesOwner(ownerIsActive, slidersAttached), checkbox);
        const void *key = lookOn ? look_label::outcomeKey(applied, owner) : nullptr;
        const look_label::LabelGrade grade = look_label::labelGrade(look_label::outcomeKey(applied, owner), slidersApplied, outcome);
        const bool keepText = look_label::keepsTextWithoutOwner(true, owner ? 0 : -1)
                           || look_label::keepsTextForInactiveOwner(true, applied, owner, ownerIsActive, slidersAttached, !text.isEmpty(),
                                                                    look_label::sameGrade(grade, derived));
        if (!keepText) derived = grade;
        if (!keepText) text = look_label::shownText(lookOn, outcome, key, QString());
        return text.toStdString();
    }
};
} // namespace

// Adversary r15 (1834b72e) A1, introduced by r15's keepsTextForInactiveOwner. Rows A=0 and B=1 share C:\clips\P.mlv. A has Look
// Assist on, a valid baseline (exposure 0), a prior landed flavor and the applied marker; B is off. showFileInEditor(0) receives a
// same-path FileOpen during its open event pump that opens the last row, B (B derives "Look: Off"); the duplicate-file dialog is
// dismissed; the outer opener records A and setSliders(A) restores and marks A's baseline, and the marker skips the analysis.
// RED on 1834b72e: A is not the active row, so the freeze kept "Look: Off" over A's enabled baseline (sol r13 B1 / B1r14 broke).
TEST(LookLabelPolicy, A1r16AnOpenRegradingAnInactiveOwnerReDerivesItsLabel)
{
    int receiptA = 0, receiptB = 0;
    const void *receipts[] = { &receiptA, &receiptB };
    const int rowA = 0, rowB = 1, rows = 2, activeAfterPump = rowB;
    const auto bothHoldPath = [](int) { return true; };
    const char *flavors[] = { "cinematic", "film", "vision50d" };
    for( const char *flavorName : flavors )
    {
        const QString flavor = QString::fromLatin1(flavorName);
        lookassist::LookAssistFlavorOutcome outcome;
        lookassist::LookAssistAppliedMarker marker;
        outcome.landed(&receiptA, flavor, false);   // A was graded before
        marker.markApplied(&receiptA);              // ... and the de-dupe marker names it
        LabelModel label;
        // The nested open of B: B is recorded (active, attached), setSliders(B) takes the disabled branch, the label derives Off.
        ++label.slidersApplied;
        ASSERT_EQ(std::string("Look: Off"), label.update(outcome, &receiptB, &receiptB, false, true, true, false));
        // The dialog is dismissed; the outer opener records the row it applies (r13), then setSliders(A).
        const int recorded = look_label::loadedClipOwnerRow(look_label::openRecordRow(rowA, activeAfterPump), rows, bothHoldPath);
        ASSERT_EQ(rowA, recorded);
        const void *applied = receipts[recorded];
        ++label.slidersApplied;
        label.update(outcome, applied, &receiptA, true, false, true, true);   // setSliders' "both signals were blocked" relabel
        if( look_label::restoreMarksBaseline(&receiptA, applied, receipts[activeAfterPump]) ) outcome.baselineRestored(&receiptA);
        ASSERT_TRUE(marker.isApplied(&receiptA));   // the analysis is skipped: nothing lands to correct the label
        const std::string shown = label.update(outcome, applied, &receiptA, true, false, true, true);   // "the baseline is back"
        printf("[A1r16] flavor=%s label=\"%s\"\n", flavorName, shown.c_str());
        ASSERT_EQ(std::string("Look: Baseline"), shown);
        // A later re-derivation with nothing regraded (F11) keeps it.
        ASSERT_EQ(std::string("Look: Baseline"), label.update(outcome, applied, &receiptA, true, false, true, true));
    }
}

// The siblings of A1r16: every regrade of an inactive owner re-derives, and the r15 paste case still keeps its text.
TEST(LookLabelPolicy, A1r16EveryRegradeOfAnInactiveOwnerReDerivesAndAPasteStillKeeps)
{
    int receiptA = 0, receiptB = 0;
    const QString cinematic = QStringLiteral("cinematic");
    {
        // The mirror: A is OFF and B (on, Cinematic landed) is opened in A's pump. The outer setSliders(A) restores A's
        // baseline with Look Assist off: "Look: Off", not B's Cinematic.
        lookassist::LookAssistFlavorOutcome outcome;
        outcome.landed(&receiptB, cinematic, false);
        LabelModel label;
        ++label.slidersApplied;
        ASSERT_EQ(std::string("Look: Cinematic"), label.update(outcome, &receiptB, &receiptB, true, true, true, true));
        ++label.slidersApplied;
        ASSERT_EQ(std::string("Look: Off"), label.update(outcome, &receiptA, &receiptA, false, false, true, false));
    }
    {
        // The same key: A (Cinematic) was labelled while active; B became active with no setSliders; then a reopen of A applies
        // A again with B active (B's open never relabelled). The baseline mark re-derives; so does a later landing on A.
        lookassist::LookAssistFlavorOutcome outcome;
        outcome.landed(&receiptA, cinematic, false);
        LabelModel label;
        ++label.slidersApplied;
        ASSERT_EQ(std::string("Look: Cinematic"), label.update(outcome, &receiptA, &receiptA, true, true, true, true));
        ++label.slidersApplied;
        outcome.baselineRestored(&receiptA);
        ASSERT_EQ(std::string("Look: Baseline"), label.update(outcome, &receiptA, &receiptA, true, false, true, true));
        outcome.landed(&receiptA, QStringLiteral("film"), false);
        ASSERT_EQ(std::string("Look: Film grade"), label.update(outcome, &receiptA, &receiptA, true, false, true, true));
        // A setSliders of A after a disabled paste onto it (A off now) is a regrade too: "Look: Off".
        ++label.slidersApplied;
        ASSERT_EQ(std::string("Look: Off"), label.update(outcome, &receiptA, &receiptA, false, false, true, false));
    }
    {
        // The r15 paste case (adversary r15 f2588355 A1) stays kept: no setSliders, no landing, the same key.
        lookassist::LookAssistFlavorOutcome outcome;
        outcome.landed(&receiptA, cinematic, false);
        LabelModel label;
        ++label.slidersApplied;
        ASSERT_EQ(std::string("Look: Cinematic"), label.update(outcome, &receiptA, &receiptA, true, true, true, true));
        for( const bool attached : { true, false } )
            ASSERT_EQ(std::string("Look: Cinematic"), label.update(outcome, &receiptA, &receiptA, false, false, attached, true));
    }
    // The literal grade rule.
    lookassist::LookAssistFlavorOutcome outcome;
    outcome.landed(&receiptA, cinematic, false);
    const look_label::LabelGrade g = look_label::labelGrade(&receiptA, 3, outcome);
    ASSERT_TRUE(look_label::sameGrade(g, look_label::labelGrade(&receiptA, 3, outcome)));
    ASSERT_FALSE(look_label::sameGrade(g, look_label::LabelGrade()));                          // never derived
    ASSERT_FALSE(look_label::sameGrade(look_label::LabelGrade(), look_label::LabelGrade()));
    ASSERT_FALSE(look_label::sameGrade(look_label::labelGrade(&receiptB, 3, outcome), g));     // a new key
    ASSERT_FALSE(look_label::sameGrade(look_label::labelGrade(&receiptA, 4, outcome), g));     // a setSliders
    outcome.baselineRestored(&receiptA);
    ASSERT_FALSE(look_label::sameGrade(look_label::labelGrade(&receiptA, 3, outcome), g));     // a baseline mark
    outcome.landed(&receiptA, cinematic, true);
    ASSERT_FALSE(look_label::sameGrade(look_label::labelGrade(&receiptA, 3, outcome), g));     // a fallback landing
    ASSERT_FALSE(look_label::keepsTextForInactiveOwner(true, &receiptA, &receiptA, false, true, true, false));
}

// Adversary r15 (f2588355) A1. Rows A=0 and B=1 share one path; A owns the loaded clip and is the applied key, with Cinematic
// landed; B is active. A paste with Look Assist off (Raw Correction Enable selected) onto A writes A's switch, but A is not the
// active row, so setSliders is skipped and the Cinematic grade stays on screen; then F11 re-derives the label. RED on f2588355:
// the label read A's edited switch, "Look: Off" over Cinematic.
TEST(LookLabelPolicy, A1r15APasteOntoAnInactiveOwnerNeverRelabelsItsUnchangedGrade)
{
    int receiptA = 0;
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    outcome.landed(&receiptA, cinematic, false);
    // While A was the active row: "Look: Cinematic".
    const QString before = QString::fromStdString(derivedLabel(QString(), outcome, &receiptA, &receiptA, true, true, true, true));
    ASSERT_EQ(std::string("Look: Cinematic"), before.toStdString());
    // B made active (the same path, no reopen): A still owns and is applied. The paste writes A's switch off; F11 re-derives.
    for( const bool attached : { true, false } )
    {
        const std::string after = derivedLabel(before, outcome, &receiptA, &receiptA, false, false, attached, true);
        printf("[A1r15b] attached=%d label=\"%s\"\n", attached ? 1 : 0, after.c_str());
        ASSERT_EQ(std::string("Look: Cinematic"), after);
    }
    // The cases that still re-derive. The owner active with attached sliders: the switch regrades, so it is read ("Look: Off").
    // r18 (adversary r17 dc21c1c9 A1): the click is read because the handler counts a regrade, not because the owner is active.
    ASSERT_EQ(std::string("Look: Off"), derivedLabel(before, outcome, &receiptA, &receiptA, false, true, true, false, false, true));
    // ... and with no regrade (the owner made active again without setSliders), the unchanged Cinematic grade keeps its text.
    ASSERT_EQ(std::string("Look: Cinematic"), derivedLabel(before, outcome, &receiptA, &receiptA, false, true, true, true));
    // An export clone Q as the key: its own outcome and its recorded switch decide.
    int cloneQ = 0;
    outcome.landed(&cloneQ, QStringLiteral("film"), false);
    ASSERT_EQ(std::string("Look: Film grade"), derivedLabel(before, outcome, &cloneQ, &receiptA, false, false, true, true, true));
    // Never derived yet (empty): derived.
    ASSERT_EQ(std::string("Look: Off"), derivedLabel(QString(), outcome, &receiptA, &receiptA, false, false, true, true));
    // The literal rule.
    // r16: the seventh argument is sameGrade (true here: nothing regraded since the text was derived).
    ASSERT_TRUE(look_label::keepsTextForInactiveOwner(true, &receiptA, &receiptA, false, true, true, true));
    ASSERT_TRUE(look_label::keepsTextForInactiveOwner(true, nullptr, &receiptA, false, true, true, true));
    ASSERT_TRUE(look_label::keepsTextForInactiveOwner(true, &receiptA, &receiptA, true, false, true, true));   // detached active owner
    // r18 (adversary r17 dc21c1c9 A1): the active owner with attached sliders keeps it too while nothing regraded.
    ASSERT_TRUE(look_label::keepsTextForInactiveOwner(true, &receiptA, &receiptA, true, true, true, true));
    ASSERT_FALSE(look_label::keepsTextForInactiveOwner(true, &receiptA, &receiptA, true, true, true, false));   // the click regraded
    ASSERT_FALSE(look_label::keepsTextForInactiveOwner(true, &cloneQ, &receiptA, false, true, true, true));
    ASSERT_FALSE(look_label::keepsTextForInactiveOwner(true, &receiptA, nullptr, false, true, true, true));
    ASSERT_FALSE(look_label::keepsTextForInactiveOwner(false, &receiptA, &receiptA, false, true, true, true));
    ASSERT_FALSE(look_label::keepsTextForInactiveOwner(true, &receiptA, &receiptA, false, true, false, true));
    ASSERT_FALSE(look_label::keepsTextForInactiveOwner(true, &receiptA, &receiptA, false, true, true, false));   // regraded
}

namespace
{
struct R17Receipt { bool on = false; };

// r17 (adversary r16 efd170f4 A1): MainWindow::setSliders' label steps in source order, with the window state they read. `pump`
// runs where the dark-frame and LUT error dialogs pump events (on_lineEditDarkFrameFile_textChanged, on_lineEditLutName_textChanged),
// as a FileOpen delivered there does. Then the re-assert, the "both signals were blocked" relabel, the restore's mark and the relabel.
struct R17Window
{
    const R17Receipt *active = nullptr;   // ACTIVE_RECEIPT
    const R17Receipt *owner = nullptr;    // the loaded clip's recorded row
    const void *key = nullptr;            // m_lookLabelAppliedReceipt
    bool recorded = false;                // m_lookLabelAppliedCloneLookAssist
    bool checkbox = false;                // checkBoxLookAssistEnable
    lookassist::LookAssistFlavorOutcome outcome;
    LabelModel label;
    bool countsSelectorWrite = true;      // r18: setSliders counts its selector write (false = the mutant without it)

    std::string relabel()
    {
        return label.update(outcome, key, owner, owner && owner->on, owner == active, true, checkbox, recorded);
    }

    // A same-path FileOpen of `row`: addFileToSession activates it, the open records it (owner and key), then setSliders(row).
    std::string open(const R17Receipt *row)
    {
        active = row;
        owner = row;
        key = row;
        return setSliders(row, [] {});
    }

    template <typename Pump>
    std::string setSliders(const R17Receipt *receipt, Pump pump)
    {
        ++label.slidersApplied;
        if( look_label::slidersSetAppliedKey(receipt, active, key) ) { key = receipt; recorded = receipt->on; }
        const void *const keyAfterEarlyWrite = key;
        pump();   // the modal work
        if( look_label::slidersReassertsKeyAfterModal(receipt, keyAfterEarlyWrite, active) ) { key = receipt; recorded = receipt->on; }
        checkbox = receipt->on;
        if( countsSelectorWrite ) ++label.slidersApplied;   // r18: the selector write is a regrade
        relabel();
        // The enabled branch restores (or captures) the baseline and marks it under the key; the de-dupe marker skips the analysis.
        const bool marked = receipt->on && look_label::restoreMarksBaseline(receipt, key, active);
        if( marked ) outcome.baselineRestored(receipt);
        return marked ? relabel() : label.text.toStdString();
    }

    // r17 iteration 1 (adversary r17 4fcae002 A1): the switch turned on for the active row (on_checkBoxLookAssistEnable_clicked; the
    // flavor change clears the outcome and goes through it): labelFollowsActiveSliders, the relabel, the baseline mark, the relabel.
    std::string switchOn(R17Receipt *row, bool attached = true)
    {
        row->on = true;
        ++label.slidersApplied;   // r18 (adversary r17 dc21c1c9 A1): the switch handler counts a regrade
        if( look_label::activeGradeMovesKey(row, active, attached) ) { key = row; recorded = row->on; }
        checkbox = true;
        relabel();
        outcome.baselineRestored(row);
        return relabel();
    }

    // r18 (adversary r18 82a5a3ad A1): the switch turned off for the active row with a valid baseline: the write, the regrade count,
    // labelFollowsActiveSliders, the relabel, the baseline restore and the outcome cleared, then the relabel after the clear.
    bool relabelsAfterSwitchOffClear = true;   // false = 82a5a3ad, which had no relabel after the clear
    std::string switchOff(R17Receipt *row, bool attached = true)
    {
        row->on = false;
        ++label.slidersApplied;
        if( look_label::activeGradeMovesKey(row, active, attached) ) { key = row; recorded = row->on; }
        checkbox = false;
        relabel();
        outcome.clear();
        return relabelsAfterSwitchOffClear ? relabel() : label.text.toStdString();
    }

    // A synchronous landing on `row` (applyLookAssistToReceipt): labelFollowsActiveSliders, landed(), the relabel.
    std::string syncLanding(const R17Receipt *row, const char *flavor, bool fallback, bool attached = true)
    {
        if( look_label::activeGradeMovesKey(row, active, attached) ) { key = row; recorded = row->on; }
        outcome.landed(row, QString::fromLatin1(flavor), fallback);
        return relabel();
    }
};
} // namespace

// Adversary r16 (efd170f4) A1, introduced by r16's early key write. Rows A=0 and B=1 share one clip path; B is last. A is active,
// loaded and enabled (valid baseline, exposure 0) with Cinematic landed and the applied marker A; B is disabled with no LUT. A paste
// onto A carries checkBoxLut=true and an invalid .cube lutName. setSliders(A) keys A, then the LUT error dialog's pump delivers a
// QFileOpenEvent for that same path: B opens, becomes the key and is labelled "Look: Off". The outer setSliders(A) restores A's
// enabled baseline. RED on efd170f4: its mark compared A against key B and failed, so "Look: Off" stayed over A's enabled baseline.
TEST(LookLabelPolicy, A1r17ASamePathOpenInTheLutDialogsPumpNeverLeavesThePastedRowUnlabelled)
{
    R17Receipt receiptA, receiptB;
    receiptA.on = true;
    receiptB.on = false;
    const char *flavors[] = { "cinematic", "film", "vision50d" };
    for( const char *flavorName : flavors )
    {
        R17Window w;
        w.active = &receiptA;
        w.owner = &receiptA;
        w.key = &receiptA;
        w.checkbox = true;
        w.outcome.landed(&receiptA, QString::fromLatin1(flavorName), false);
        ASSERT_EQ(std::string("Look: ") + look_label::flavorDisplayName(QString::fromLatin1(flavorName)).toStdString(), w.relabel());
        std::string nested;
        const std::string shown = w.setSliders(&receiptA, [&] { nested = w.open(&receiptB); });
        printf("[A1r17] flavor=%s nested=\"%s\" label=\"%s\"\n", flavorName, nested.c_str(), shown.c_str());
        ASSERT_EQ(std::string("Look: Off"), nested);              // B's own open labelled B
        ASSERT_EQ(static_cast<const void *>(&receiptA), w.key);   // A's sliders are applied last
        ASSERT_TRUE(w.recorded);                                  // ... with A's switch
        ASSERT_EQ(std::string("Look: Baseline"), shown);
        // A later re-derivation with nothing regraded (F11) keeps it.
        ASSERT_EQ(std::string("Look: Baseline"), w.relabel());
    }
    // No modal: the paste onto A labels A as before.
    R17Window plain;
    plain.active = plain.owner = &receiptA;
    plain.key = &receiptA;
    plain.outcome.landed(&receiptA, QStringLiteral("cinematic"), false);
    ASSERT_EQ(std::string("Look: Baseline"), plain.setSliders(&receiptA, [] {}));
}

// The siblings of A1r17: re-entrancy across the early key write through the other modal (the dark-frame dialogs, MainWindow.cpp
// on_lineEditDarkFrameFile_textChanged's critical and warning), and the keys the early write does not set itself. This is the case
// that would have caught r16: showFileInEditor(A) recorded A while B was the active row, so the early write did not fire
// (slidersSetAppliedKey: A is not active) -- a re-assert keyed on the active row or on that rule never puts A back.
TEST(LookLabelPolicy, A1r17EveryModalOfSetSlidersHandsTheKeyBackToTheReceiptItApplies)
{
    R17Receipt receiptA, receiptB, scratch, cloneQ;
    receiptA.on = true;
    scratch.on = true;    // Reset Sliders' defaults: Look Assist on
    cloneQ.on = true;     // the export clone's own switch
    const QString cinematic = QStringLiteral("cinematic");
    {
        // The opener recorded A with B active (the r14 B1 shape); the dark-frame warning's pump opens B.
        R17Window w;
        w.active = &receiptB;
        w.owner = &receiptA;
        w.key = &receiptA;
        w.outcome.landed(&receiptA, cinematic, false);
        const std::string shown = w.setSliders(&receiptA, [&] { w.open(&receiptB); });
        printf("[A1r17d] label=\"%s\" key=%s\n", shown.c_str(), w.key == &receiptA ? "A" : "other");
        ASSERT_EQ(static_cast<const void *>(&receiptA), w.key);
        ASSERT_EQ(std::string("Look: Baseline"), shown);
    }
    {
        // Two modals in one apply (the dark-frame critical, then the LUT error), each pump opening B: A still ends as the key.
        R17Window w;
        w.active = w.owner = &receiptA;
        w.key = &receiptA;
        w.outcome.landed(&receiptA, cinematic, false);
        const std::string shown = w.setSliders(&receiptA, [&] { w.open(&receiptB); w.open(&receiptB); });
        ASSERT_EQ(std::string("Look: Baseline"), shown);
    }
    {
        // Reset Sliders' scratch receipt is never the key: the nested open's key B stays.
        R17Window w;
        w.active = w.owner = &receiptA;
        w.key = &receiptA;
        w.outcome.landed(&receiptA, cinematic, false);
        const std::string shown = w.setSliders(&scratch, [&] { w.open(&receiptB); });
        ASSERT_EQ(static_cast<const void *>(&receiptB), w.key);
        ASSERT_EQ(std::string("Look: Off"), shown);
    }
    {
        // An export clone keyed by the export site (its own switch recorded) is the key again, with its switch.
        R17Window w;
        w.active = w.owner = &receiptA;
        w.key = &cloneQ;
        w.recorded = cloneQ.on;
        w.outcome.landed(&cloneQ, QStringLiteral("film"), false);
        w.setSliders(&cloneQ, [&] { w.open(&receiptB); });
        ASSERT_EQ(static_cast<const void *>(&cloneQ), w.key);
        ASSERT_TRUE(w.recorded);
        ASSERT_EQ(std::string("Look: Baseline"), w.relabel());
    }
    // The literal rule: the key the early write left, never the active row after the pump.
    ASSERT_TRUE(look_label::slidersReassertsKeyAfterModal(&receiptA, &receiptA, &receiptB));
    ASSERT_TRUE(look_label::slidersReassertsKeyAfterModal(&receiptA, &receiptA, &receiptA));
    ASSERT_TRUE(look_label::slidersReassertsKeyAfterModal(&cloneQ, &cloneQ, &receiptA));
    ASSERT_FALSE(look_label::slidersReassertsKeyAfterModal(&scratch, &receiptA, &scratch));
    ASSERT_FALSE(look_label::slidersReassertsKeyAfterModal(&receiptA, &receiptB, &receiptA));
    ASSERT_FALSE(look_label::slidersReassertsKeyAfterModal(nullptr, nullptr, nullptr));
}

TEST(LookLabelWiring, A1r17SetSlidersReassertsItsKeyAfterTheLastModal)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString sliders = functionBody(mw, QStringLiteral("void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)"));
    const int early = sliders.indexOf(QStringLiteral("m_lookLabelAppliedReceipt = receipt;"));
    const int kept = sliders.indexOf(QStringLiteral("const void *const lookLabelKeyAfterEarlyWrite = m_lookLabelAppliedReceipt;"));
    const int first = sliders.indexOf(QStringLiteral("ui->horizontalSliderExposure->setValue( receipt->exposure() );"));
    // Every modal-capable step: setText fires the handler through its signal, then the direct call.
    const char *modals[] = {
        "ui->lineEditDarkFrameFile->setText( receipt->darkFrameFileName() );",
        "on_lineEditDarkFrameFile_textChanged( receipt->darkFrameFileName() );",
        "ui->lineEditLutName->setText( receipt->lutName() );",
        "on_lineEditLutName_textChanged( receipt->lutName() );",
    };
    int lastModal = -1;
    for( const char *modal : modals )
    {
        const int at = sliders.indexOf(QString::fromLatin1(modal));
        ASSERT_TRUE(at > first);
        lastModal = qMax(lastModal, at);
    }
    const int rule = sliders.indexOf(QStringLiteral("if( look_label::slidersReassertsKeyAfterModal( receipt, lookLabelKeyAfterEarlyWrite,"));
    const int key = sliders.indexOf(QStringLiteral("m_lookLabelAppliedReceipt = receipt;"), rule);
    const int sw = sliders.indexOf(QStringLiteral("m_lookLabelAppliedCloneLookAssist = receipt->lookAssistEnabled();"), key);
    const int relabel = sliders.indexOf(QStringLiteral("updateLookLabel();   // both signals were blocked above"));
    const int mark = sliders.indexOf(QStringLiteral("look_label::restoreMarksBaseline( receipt, m_lookLabelAppliedReceipt, activeReceiptAtLoad )"));
    printf("[A1r17W] early=%d kept=%d lastModal=%d rule=%d key=%d sw=%d relabel=%d mark=%d\n", early, kept, lastModal, rule, key, sw,
           relabel, mark);
    ASSERT_TRUE(early >= 0 && kept > early && first > kept);
    ASSERT_TRUE(rule > lastModal && key > rule && sw > key && relabel > sw && mark > relabel);
    // Nothing after the re-assert reaches a modal handler or pumps events.
    const QString tail = sliders.mid(rule);
    ASSERT_FALSE(tail.contains(QStringLiteral("lineEditDarkFrameFile")));
    ASSERT_FALSE(tail.contains(QStringLiteral("lineEditLutName")));
    ASSERT_FALSE(sliders.contains(QStringLiteral("QMessageBox")));
    ASSERT_FALSE(sliders.contains(QStringLiteral("processEvents")));
    // The two handlers are the dialogs this pins (the class): each still shows one.
    ASSERT_TRUE(functionBody(mw, QStringLiteral("void MainWindow::on_lineEditLutName_textChanged(const QString &arg1)"))
                    .contains(QStringLiteral("QMessageBox::critical(")));
    ASSERT_TRUE(functionBody(mw, QStringLiteral("void MainWindow::on_lineEditDarkFrameFile_textChanged(const QString &arg1)"))
                    .contains(QStringLiteral("QMessageBox::warning(")));
}

// Adversary r17 (4fcae002) A1, introduced by r17's re-assert. The A1r17 flow left the key on A while B (the nested open's row) is
// active and owns the clip. Film grade is then selected: the flavor handler clears the outcome and turns B's Look Assist on, and B's
// frame-ready synchronous analysis lands Film grade on B. RED on 4fcae002: the synchronous landing never moved the key, so the label
// read A, "Look: Baseline" over B's Film grade, and a synchronous safety fallback lost its suffix.
TEST(LookLabelPolicy, A1r17bAGradeOfTheActiveRowAfterTheReassertIsLabelledUnderThatRow)
{
    for( const bool fallback : { false, true } )
    {
        R17Receipt receiptA, receiptB;
        receiptA.on = true;
        R17Window w;
        w.active = w.owner = &receiptA;
        w.key = &receiptA;
        w.checkbox = true;
        w.outcome.landed(&receiptA, QStringLiteral("cinematic"), false);
        ASSERT_EQ(std::string("Look: Baseline"), w.setSliders(&receiptA, [&] { w.open(&receiptB); }));
        ASSERT_EQ(static_cast<const void *>(&receiptA), w.key);
        // Film grade selected on B: the outcome is cleared, then the switch path.
        w.outcome.clear();
        ASSERT_EQ(std::string("Look: Baseline"), w.switchOn(&receiptB));
        ASSERT_EQ(static_cast<const void *>(&receiptB), w.key);
        const std::string shown = w.syncLanding(&receiptB, "film", fallback);
        printf("[A1r17b] fallback=%d label=\"%s\"\n", fallback ? 1 : 0, shown.c_str());
        ASSERT_EQ(std::string(fallback ? "Look: Baseline (fallback)" : "Look: Film grade"), shown);
    }
}

// The siblings of A1r17b (MainWindow.cpp applyLookAssistToReceipt's two landing branches, the switch, setSliders' and the switch's
// frame-ready steps and master's re-pass, which all land through those branches) and the grades that must NOT move the key.
TEST(LookLabelPolicy, A1r17bOnlyTheActiveRowsGradeOnAttachedSlidersMovesTheKey)
{
    R17Receipt receiptA, receiptB, cloneQ;
    receiptA.on = true;
    cloneQ.on = true;
    {
        // The switch alone (no landing yet: analysis disabled or pending) names B's baseline under B.
        R17Window w;
        w.active = w.owner = &receiptB;
        w.key = &receiptA;
        w.recorded = true;
        w.checkbox = false;
        ASSERT_EQ(std::string("Look: Baseline"), w.switchOn(&receiptB));
        ASSERT_EQ(static_cast<const void *>(&receiptB), w.key);
    }
    {
        // setSliders(A)'s own landing while B is active (the opener recorded A): A is the key and stays it.
        R17Window w;
        w.active = &receiptB;
        w.owner = &receiptA;
        w.key = &receiptA;
        ASSERT_EQ(std::string("Look: Cinematic"), w.syncLanding(&receiptA, "cinematic", false));
        ASSERT_EQ(static_cast<const void *>(&receiptA), w.key);
    }
    {
        // An export clone's landing (the clone is the key; the active row is A): the key stays the clone.
        R17Window w;
        w.active = w.owner = &receiptA;
        w.key = &cloneQ;
        w.recorded = true;
        w.checkbox = true;
        ASSERT_EQ(std::string("Look: Film grade"), w.syncLanding(&cloneQ, "film", false));
        ASSERT_EQ(static_cast<const void *>(&cloneQ), w.key);
    }
    {
        // Detached sliders grade no clip of the active row's: nothing moves.
        R17Window w;
        w.active = &receiptB;
        w.owner = &receiptA;
        w.key = &receiptA;
        w.syncLanding(&receiptB, "film", false, false);
        ASSERT_EQ(static_cast<const void *>(&receiptA), w.key);
    }
    ASSERT_TRUE(look_label::activeGradeMovesKey(&receiptB, &receiptB, true));
    ASSERT_FALSE(look_label::activeGradeMovesKey(&receiptB, &receiptB, false));
    ASSERT_FALSE(look_label::activeGradeMovesKey(&receiptA, &receiptB, true));
    ASSERT_FALSE(look_label::activeGradeMovesKey(&cloneQ, &receiptA, true));
    ASSERT_FALSE(look_label::activeGradeMovesKey(nullptr, nullptr, true));
}

TEST(LookLabelWiring, A1r17bEveryGradeOfTheActiveSlidersMovesTheKeyFirst)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString call = QStringLiteral("labelFollowsActiveSliders( receipt );");
    const QString helper = functionBody(mw, QStringLiteral("void MainWindow::labelFollowsActiveSliders( ReceiptSettings *receipt )"));
    ASSERT_TRUE(helper.contains(QStringLiteral(
        "if( m_fileLoaded && look_label::activeGradeMovesKey( receipt, activeReceipt, !m_slidersDetachedFromReceipt ) )")));
    ASSERT_TRUE(helper.contains(QStringLiteral("m_lookLabelAppliedReceipt = receipt;")));
    ASSERT_TRUE(helper.contains(QStringLiteral("m_lookLabelAppliedCloneLookAssist = receipt->lookAssistEnabled();")));
    // Both synchronous landing branches: the key moves right before landed(), before the relabel.
    const QString apply = functionBody(mw, QStringLiteral("void MainWindow::applyLookAssistToReceipt( ReceiptSettings *receipt,"));
    const char *landings[] = {
        "m_lookAssistFlavorOutcome.landed( receipt, lookAssistFlavorName( flavor ), true );",
        "m_lookAssistFlavorOutcome.landed( receipt, lookAssistFlavorName( flavor ), false );",
    };
    for( const char *landing : landings )
    {
        const int at = apply.indexOf(QString::fromLatin1(landing));
        const int moved = apply.lastIndexOf(call, at);
        printf("[A1r17bW] landing=%d moved=%d\n", at, moved);
        ASSERT_TRUE(at > 0 && moved > 0 && at - moved < 400);
        ASSERT_FALSE(apply.mid(moved, at - moved).contains(QStringLiteral("updateLookLabel")));
    }
    ASSERT_EQ(2, apply.count(call));
    // The switch: after its write, before its first relabel.
    const QString toggle = functionBody(mw, QStringLiteral("void MainWindow::on_checkBoxLookAssistEnable_clicked( bool checked )"));
    const int write = toggle.indexOf(QStringLiteral("ACTIVE_RECEIPT->setLookAssistEnabled( checked );"));
    const int moved = toggle.indexOf(QStringLiteral("labelFollowsActiveSliders( ACTIVE_RECEIPT );"));
    const int relabel = toggle.indexOf(QStringLiteral("updateLookLabel();"));
    ASSERT_TRUE(write > 0 && moved > write && relabel > moved);
    // The definition and four calls (sync fallback, sync applied, cache hit, toggle), nothing else.
    ASSERT_EQ(5, mw.count(QStringLiteral("labelFollowsActiveSliders(")));
}

// Adversary r17 (dc21c1c9) A1, introduced by r15's freeze exception for an active owner with attached sliders. Rows A=0 (active,
// loaded, attached, Look Assist on, the key, Cinematic landed) and a distinct clip B imported as row 1. addFileToSession activates
// B and pumps events before B's loader runs; there a paste with Look Assist off (Raw Correction Enable selected) lands on A, which
// is not the active row, so setSliders is skipped and Cinematic stays on screen. B's preparation drain refuses the open
// (clipOpenAbortedForPrep); the import removes B and restores A with SET_ACTIVE_CLIP_IDX( refusedImportActiveRow(...) ), no
// setSliders, and the retained clip keeps the sliders attached. The warning is dismissed and fullscreen toggled.
// RED on dc21c1c9: A was active and attached again, so the freeze stopped and the label read A's pasted switch: "Look: Off".
TEST(LookLabelPolicy, A1r18APasteThenARefusedImportRestoringTheOwnerNeverRelabelsItsUnchangedGrade)
{
    const char *flavors[] = { "cinematic", "film", "vision50d" };
    for( const char *flavorName : flavors )
    {
        const std::string named = std::string("Look: ") + look_label::flavorDisplayName(QString::fromLatin1(flavorName)).toStdString();
        R17Receipt receiptA, receiptB;
        receiptA.on = true;
        R17Window w;
        w.active = w.owner = &receiptA;
        w.key = &receiptA;
        w.recorded = true;
        w.checkbox = true;
        w.outcome.landed(&receiptA, QString::fromLatin1(flavorName), false);
        ASSERT_EQ(named, w.relabel());
        // addFileToSession: B is active, nothing of B is loaded or applied; a relabel in its pump (F11) keeps A's text.
        w.active = &receiptB;
        ASSERT_EQ(named, w.relabel());
        // The paste onto the inactive A writes A's switch only (the r15 shape).
        receiptA.on = false;
        ASSERT_EQ(named, w.relabel());
        // The refused import: B's row 1 is removed and the previous row 0 is active again, with no setSliders.
        const int restored = refusedImportActiveRow(0, 1, 1, 1);
        ASSERT_EQ(0, restored);
        w.active = &receiptA;
        const std::string shown = w.relabel();   // the warning dismissed, then F11
        printf("[A1r18] flavor=%s label=\"%s\"\n", flavorName, shown.c_str());
        ASSERT_EQ(named, shown);
        ASSERT_EQ(named, w.relabel());
        // The switch is still read: a click off (the handler writes A's switch, counts a regrade) reads "Look: Off".
        receiptA.on = false;
        w.checkbox = false;
        ++w.label.slidersApplied;   // on_checkBoxLookAssistEnable_clicked
        ASSERT_EQ(std::string("Look: Off"), w.relabel());
    }
    // A click on instead, from the restored state: the handler regrades and the baseline goes back, "Look: Baseline".
    R17Receipt receiptA, receiptB;
    receiptA.on = true;
    R17Window w;
    w.active = w.owner = &receiptA;
    w.key = &receiptA;
    w.checkbox = true;
    w.outcome.landed(&receiptA, QStringLiteral("cinematic"), false);
    ASSERT_EQ(std::string("Look: Cinematic"), w.relabel());
    w.active = &receiptB;
    receiptA.on = false;
    w.active = &receiptA;
    ASSERT_EQ(std::string("Look: Cinematic"), w.relabel());
    w.checkbox = false;   // the stale box unchecked first: a regrade, read as Off
    receiptA.on = false;
    ++w.label.slidersApplied;
    ASSERT_EQ(std::string("Look: Off"), w.relabel());
    ASSERT_EQ(std::string("Look: Baseline"), w.switchOn(&receiptA));
}

// The class of A1r18: every path that makes the owner's row active again without setSliders (the refused import above, Open
// Session's restoreLastOpened, showFileOpenFailurePlan's restoreOldActive) keeps the text of the unchanged grade, whatever was
// written to the owner's switch while it was inactive. This is the case that would have caught r17: its tests only looked while
// the owner was inactive. And the regrades that still re-derive for an active, attached owner: setSliders (its selector write
// counts, so a relabel in its modal pump never pins the old selector), the switch, a landing, the smoke run's forced Off.
TEST(LookLabelPolicy, A1r18EveryReactivationWithoutSetSlidersKeepsTheTextAndEveryRegradeIsRead)
{
    const QString cinematic = QStringLiteral("cinematic");
    {
        // Open Session: A (the last opened row) is loaded and labelled; a later row C is activated for its open, a paste turns A
        // off in that open's pump, C's open is refused and plan.restoreLastOpened makes A active again. Detached or attached.
        for( const bool attached : { true, false } )
        {
            R17Receipt receiptA, receiptC;
            receiptA.on = true;
            R17Window w;
            w.active = w.owner = &receiptA;
            w.key = &receiptA;
            w.checkbox = true;
            w.outcome.landed(&receiptA, cinematic, false);
            ASSERT_EQ(std::string("Look: Cinematic"), w.relabel());
            w.active = &receiptC;
            receiptA.on = false;
            w.active = &receiptA;   // m_pModel->setActiveRow( lastOpenedRow )
            const std::string shown = w.label.update(w.outcome, w.key, w.owner, receiptA.on, true, attached, w.checkbox, w.recorded);
            printf("[A1r18c] attached=%d label=\"%s\"\n", attached ? 1 : 0, shown.c_str());
            ASSERT_EQ(std::string("Look: Cinematic"), shown);
        }
    }
    {
        // The reverse paste: A is off ("Look: Off" over its baseline) and a paste turns it on while inactive; the box was left
        // checked by another row. Reactivated with no regrade, the baseline on screen keeps "Look: Off".
        R17Receipt receiptA, receiptC;
        R17Window w;
        w.active = w.owner = &receiptA;
        w.key = &receiptA;
        ASSERT_EQ(std::string("Look: Off"), w.relabel());
        w.active = &receiptC;
        w.checkbox = true;
        receiptA.on = true;
        w.active = &receiptA;
        ASSERT_EQ(std::string("Look: Off"), w.relabel());
    }
    {
        // setSliders of a receipt that is not the key (Reset Sliders' scratch defaults, Look Assist off) on the active owner B,
        // with a relabel inside its modal pump (it read the old, checked selector at setSliders' first count). Its selector write
        // counts, so the label reads the unchecked box: "Look: Off". Without that count the pump's "Look: Baseline" was pinned.
        for( const bool counts : { true, false } )
        {
            R17Receipt receiptB, scratch;
            receiptB.on = true;
            R17Window w;
            w.active = w.owner = &receiptB;
            w.key = &receiptB;
            w.recorded = true;
            w.checkbox = true;
            w.countsSelectorWrite = counts;
            ASSERT_EQ(std::string("Look: Baseline"), w.relabel());
            const std::string shown = w.setSliders(&scratch, [&] { w.relabel(); });
            printf("[A1r18s] counts=%d label=\"%s\"\n", counts ? 1 : 0, shown.c_str());
            ASSERT_EQ(std::string(counts ? "Look: Off" : "Look: Baseline"), shown);
        }
    }
    {
        // A landing on the active owner changes the grade it names: read.
        R17Receipt receiptA;
        receiptA.on = true;
        R17Window w;
        w.active = w.owner = &receiptA;
        w.key = &receiptA;
        w.checkbox = true;
        w.outcome.landed(&receiptA, cinematic, false);
        ASSERT_EQ(std::string("Look: Cinematic"), w.relabel());
        ASSERT_EQ(std::string("Look: Film grade"), w.syncLanding(&receiptA, "film", false));
    }
    {
        // The smoke run's forced Off (forceLookAssistOffForSmoke): switch and box off, outcome cleared, a regrade. With nothing
        // landed before, the outcome alone does not change, so only the count makes it read "Look: Off".
        R17Receipt receiptA;
        receiptA.on = true;
        R17Window w;
        w.active = w.owner = &receiptA;
        w.key = &receiptA;
        w.checkbox = true;
        ASSERT_EQ(std::string("Look: Baseline"), w.relabel());
        receiptA.on = false;
        w.checkbox = false;
        w.outcome.clear();
        ASSERT_EQ(std::string("Look: Baseline"), w.relabel());   // no regrade counted: kept (why the smoke path counts one)
        ++w.label.slidersApplied;
        ASSERT_EQ(std::string("Look: Off"), w.relabel());
    }
}

TEST(LookLabelWiring, A1r18TheSwitchAndTheSelectorWriteEachCountARegrade)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString bump = QStringLiteral("++m_lookLabelSlidersApplied;");
    // The switch handler: after the ownership guard and its write, before its first relabel.
    const QString toggle = functionBody(mw, QStringLiteral("void MainWindow::on_checkBoxLookAssistEnable_clicked( bool checked )"));
    const int guard = toggle.indexOf(QStringLiteral("receiptOwnedByLoadedClip( \"look-assist-toggle\" ) ) return;"));
    const int write = toggle.indexOf(QStringLiteral("ACTIVE_RECEIPT->setLookAssistEnabled( checked );"));
    const int counted = toggle.indexOf(bump);
    const int relabel = toggle.indexOf(QStringLiteral("updateLookLabel();"));
    printf("[A1r18W] guard=%d write=%d counted=%d relabel=%d\n", guard, write, counted, relabel);
    ASSERT_TRUE(guard > 0 && write > guard && counted > write && relabel > counted);
    ASSERT_EQ(1, toggle.count(bump));
    // setSliders: its first bump before any slider, and a second right after the selector write, before the blocked relabel.
    const QString sliders = functionBody(mw, QStringLiteral("void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)"));
    const int selector = sliders.indexOf(QStringLiteral("ui->checkBoxLookAssistEnable->setChecked( lookAssistEnabled );"));
    const int second = sliders.indexOf(bump, selector);
    const int blocked = sliders.indexOf(QStringLiteral("updateLookLabel();   // both signals were blocked above"));
    ASSERT_TRUE(selector > 0 && second > selector && blocked > second);
    ASSERT_EQ(2, sliders.count(bump));
    ASSERT_EQ(1, sliders.count(QStringLiteral("ui->checkBoxLookAssistEnable->setChecked(")));
    // The smoke run's forced Off counts one before its relabel.
    ASSERT_TRUE(mw.contains(QStringLiteral("m_lookAssistFlavorOutcome.clear();\n        ++m_lookLabelSlidersApplied;")));
    ASSERT_EQ(4, mw.count(bump));
    // The reactivations this keeps the text across still apply no sliders (the refused import's restore).
    const int restore = mw.indexOf(QStringLiteral("if( restoredActive >= 0 ) SET_ACTIVE_CLIP_IDX( restoredActive );"));
    const int warning = mw.indexOf(QStringLiteral("QMessageBox::warning( this, tr( \"Import MLV\" ),"), restore);
    ASSERT_TRUE(restore > 0 && warning > restore);
    ASSERT_FALSE(mw.mid(restore, warning - restore).contains(QStringLiteral("setSliders(")));
}

// Adversary r18 (82a5a3ad) A1, introduced by r16's grade rule. A owns the loaded clip (active, attached, valid baseline, Cinematic
// landed). Look Assist is clicked off: the handler relabels ("Look: Off", the grade recorded with Cinematic landed), restores the
// baseline and clears the outcome. B is imported; in addFileToSession's pump a paste with Look Assist ON (Raw Correction Enable
// selected) lands on the now-inactive A; fullscreen is toggled before B loads. RED on 82a5a3ad: the cleared outcome no longer
// matched the recorded grade, so the label re-derived from A's pasted switch, "Look: Baseline", with no slider applied since.
TEST(LookLabelPolicy, A1r18bAPasteAfterTheSwitchOffClearedTheOutcomeNeverRelabelsTheBaseline)
{
    for( const char *flavorName : { "cinematic", "film", "vision50d" } )
    {
        for( const bool attached : { true, false } )
        {
            R17Receipt receiptA, receiptB;
            receiptA.on = true;
            R17Window w;
            w.active = w.owner = &receiptA;
            w.key = &receiptA;
            w.recorded = true;
            w.checkbox = true;
            w.outcome.landed(&receiptA, QString::fromLatin1(flavorName), false);
            w.relabel();
            ASSERT_EQ(std::string("Look: Off"), w.switchOff(&receiptA));
            w.active = &receiptB;     // addFileToSession activates B
            receiptA.on = true;       // the enabled paste onto the inactive A: no setSliders
            const std::string shown = w.label.update(w.outcome, w.key, w.owner, receiptA.on, false, attached, w.checkbox, w.recorded);
            printf("[A1r18b] flavor=%s attached=%d label=\"%s\"\n", flavorName, attached ? 1 : 0, shown.c_str());
            ASSERT_EQ(std::string("Look: Off"), shown);
            // ... and with A active again after a refused import (the A1r18 shape), still the baseline's "Look: Off".
            w.active = &receiptA;
            ASSERT_EQ(std::string("Look: Off"), w.label.update(w.outcome, w.key, w.owner, receiptA.on, true, attached, w.checkbox,
                                                               w.recorded));
        }
    }
}

// The class of A1r18b: a relabel records the grade it read, so every change of the outcome (a landing, a baseline mark, a clear)
// is followed by a relabel in the same step, or by the switch handler, which relabels. begin() is not: shown() keeps what last
// landed while an analysis is pending, so the grade does not change.
TEST(LookLabelWiring, A1r18bEveryOutcomeChangeIsFollowedByARelabel)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    int sites = 0;
    for( const char *mutator : { "m_lookAssistFlavorOutcome.clear(", "m_lookAssistFlavorOutcome.landed(",
                                 "m_lookAssistFlavorOutcome.baselineRestored(" } )
    {
        const QString m = QString::fromLatin1(mutator);
        for( int at = mw.indexOf(m); at >= 0; at = mw.indexOf(m, at + 1) )
        {
            ++sites;
            const int end = mw.indexOf(QRegularExpression(QStringLiteral("\\n\\}")), at);   // the enclosing function's close
            const int relabel = mw.indexOf(QStringLiteral("updateLookLabel();"), at);
            const int handler = mw.indexOf(QStringLiteral("on_checkBoxLookAssistEnable_clicked( true );"), at);
            const int none = mw.size();
            const int next = qMin(relabel < 0 ? none : relabel, handler < 0 ? none : handler);
            const int line = mw.left(at).count(QLatin1Char('\n')) + 1;
            if( !(end > 0 && next < end) ) printf("[A1r18bW] unfollowed %s at line %d\n", mutator, line);
            ASSERT_TRUE(end > 0 && next < end);
            // Nothing else changes the outcome between it and that relabel.
            const QString between = mw.mid(at + m.size(), next - at - m.size());
            ASSERT_FALSE(between.contains(QStringLiteral("m_lookAssistFlavorOutcome.clear(")));
        }
    }
    printf("[A1r18bW] sites=%d\n", sites);
    ASSERT_EQ(12, sites);
    // The switch-off branch relabels after its clear.
    const QString toggle = functionBody(mw, QStringLiteral("void MainWindow::on_checkBoxLookAssistEnable_clicked( bool checked )"));
    const int cleared = toggle.indexOf(QStringLiteral("m_lookAssistFlavorOutcome.clear();   // the baseline is back"));
    ASSERT_TRUE(cleared > 0 && toggle.indexOf(QStringLiteral("updateLookLabel();"), cleared) > cleared);
}

// The controls: Look Assist still on at delivery lands as before, and a disabled paste onto ANOTHER row (multi-select paste,
// or Copy writing the clipboard receipt) neither invalidates nor drops the active row's own analysis.
TEST(LookLabelPolicy, L08AResultForAReceiptStillOnLandsAndADisableElsewhereLeavesItAlone)
{
    const QString cinematic = QStringLiteral("cinematic");
    {
        L08Async async;
        L08Receipt a;
        const int generation = async.dispatch(&a);
        async.deliver(generation, &a, &a, 37, cinematic);
        ASSERT_EQ(1, async.presetWrites);
        ASSERT_EQ(std::string("Look: Cinematic"), async.label(&a));
    }
    {
        L08Async async;
        L08Receipt a, b;
        const int generation = async.dispatch(&a);
        async.disable(&b, L08Disable::DisabledPaste, true);
        ASSERT_EQ(generation, async.generation);
        async.deliver(generation, &a, &a, 37, cinematic);
        ASSERT_EQ(1, async.presetWrites);
        ASSERT_EQ(37, a.exposure);
        ASSERT_EQ(std::string("Look: Cinematic"), async.label(&a));
    }
    // The pure rules, literally.
    int a = 0, q = 0;
    ASSERT_TRUE(look_label::asyncResultLands(&a, &a, true));
    ASSERT_FALSE(look_label::asyncResultLands(&a, &a, false));
    ASSERT_FALSE(look_label::asyncResultLands(&q, &a, true));
    ASSERT_FALSE(look_label::asyncResultLands(nullptr, nullptr, true));
    ASSERT_TRUE(look_label::disableInvalidatesAsync(&a, false, &a));
    ASSERT_FALSE(look_label::disableInvalidatesAsync(&a, true, &a));     // turned on: nothing to invalidate
    ASSERT_FALSE(look_label::disableInvalidatesAsync(&q, false, &a));    // another receipt
    ASSERT_FALSE(look_label::disableInvalidatesAsync(nullptr, false, nullptr));
}

TEST(LookLabelWiring, L08TheDeliveryCheckPrecedesEveryPresetWriteAndEveryDisablePathInvalidates)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString apply = functionBody(mw, QStringLiteral("void MainWindow::applyLookAssistToReceipt( ReceiptSettings *receipt,"));
    ASSERT_FALSE(apply.isEmpty());
    // Delivery: once, after the r14 identity guard, before the landing helper, every landing and every preset write.
    const QString check = QStringLiteral("if( !look_label::asyncResultLands( receipt, activeReceipt, activeReceipt->lookAssistEnabled() ) )");
    ASSERT_EQ(1, apply.count(check));
    const int analysed = apply.indexOf(QStringLiteral("if( receipt != activeReceipt )"));
    const int at = apply.indexOf(check);
    const int helper = apply.indexOf(QStringLiteral("const auto labelFollowsLanding = "));
    printf("[L08w] identity=%d delivery=%d helper=%d\n", analysed, at, helper);
    ASSERT_TRUE(analysed >= 0 && at > analysed && helper > at);
    const int dropEnd = apply.indexOf(QStringLiteral("return;"), at);
    const QString drop = apply.mid(at, dropEnd - at);
    ASSERT_TRUE(drop.contains(QStringLiteral("m_lookAssistApplied.clearIf( receipt );")));
    ASSERT_TRUE(drop.contains(QStringLiteral("reason=look_assist_off_at_delivery")));
    ASSERT_TRUE(drop.contains(QStringLiteral("m_lastLookAssistDiagnosticsValid = false;")));
    for( const QString &write : { QStringLiteral("m_lookAssistFlavorOutcome.landed( activeReceipt, "),
                                  QStringLiteral("activeReceipt->setExposure"),
                                  QStringLiteral("restoreLookAssistSafetyBaseline(\n                        activeReceipt") } )
    {
        const int first = apply.indexOf(write, analysed);
        printf("[L08w] first write at=%d\n", first);
        ASSERT_TRUE(first > at);
    }
    // Dispatch records the receipt the analysis is for, with its generation.
    const int dispatched = apply.indexOf(QStringLiteral("const int dispatchGeneration = ++m_lookAssistAsyncGeneration;"));
    const int target = apply.indexOf(QStringLiteral("m_lookAssistAsyncTarget = receipt;"), dispatched);
    ASSERT_TRUE(dispatched >= 0 && target > dispatched && apply.mid(dispatched, target - dispatched).count(QLatin1Char('\n')) == 1);
    // Invalidation: the one helper, keyed on the dispatched receipt, bumps the generation.
    const QString inval = functionBody(mw, QStringLiteral("void MainWindow::invalidateLookAssistAsyncOnDisable( ReceiptSettings *receipt, const char *reason )"));
    ASSERT_TRUE(inval.contains(QStringLiteral("look_label::disableInvalidatesAsync( receipt, receipt && receipt->lookAssistEnabled(), m_lookAssistAsyncTarget )")));
    const int bump = inval.indexOf(QStringLiteral("++m_lookAssistAsyncGeneration;"));
    // Adversary r15 A1: the invalidated worker's early-out queues nothing, so the helper itself releases the marker.
    const int release = inval.indexOf(QStringLiteral("m_lookAssistApplied.clearIf( receipt );"));
    printf("[L08w] bump=%d release=%d\n", bump, release);
    ASSERT_TRUE(bump >= 0 && release > bump);
    // ... called right after each of the three disable writes: the switch, a paste, a reset to the default.
    const char *sites[][2] = {
        { "    ACTIVE_RECEIPT->setLookAssistEnabled( checked );\n", "    invalidateLookAssistAsyncOnDisable( ACTIVE_RECEIPT, \"toggle_off\" );" },
        { "        receiptTarget->setLookAssistEnabled( receiptSource->lookAssistEnabled() );\n", "        invalidateLookAssistAsyncOnDisable( receiptTarget, \"disabled_paste\" );" },
        { "    ACTIVE_RECEIPT->setLookAssistEnabled( resetLookAssistEnabled );\n", "    invalidateLookAssistAsyncOnDisable( ACTIVE_RECEIPT, \"disabled_default_reset\" );" },
    };
    for( const auto &site : sites )
    {
        const QString pair = QString::fromLatin1(site[0]) + QString::fromLatin1(site[1]);
        printf("[L08w] site %s\n", site[1]);
        ASSERT_EQ(1, mw.count(pair));
    }
    ASSERT_EQ(4, mw.count(QStringLiteral("invalidateLookAssistAsyncOnDisable(")));   // the definition and the three calls
}

// Adversary r12 (31016339) A1. A is active; row B's Look Assist switch is off. addClipToExportQueue makes clone Q, which does not
// copy the switch, so Q's is on (the default) and the export grades Q Cinematic. The final reopen of A fails: B's clip and Q's
// grade stay loaded, S (B's receipt) owns the clip by row, and Q is the applied key. The label derived as updateLookLabel does.
TEST(LookLabelPolicy, A1r13AnExportClonesOwnSwitchDecidesNotTheRowsSwitch)
{
    int cloneQ = 0, sessionS = 0;
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    outcome.landed(&cloneQ, cinematic, false);
    const bool rowSwitch = false, cloneSwitch = true;
    const auto label = [&](const void *applied, bool recordedCloneSwitch) {
        const bool lookSwitch = look_label::appliedLookSwitch(applied, &sessionS, rowSwitch, recordedCloneSwitch);
        // A stays active (B is not the active row), so the selector does not count.
        const bool on = look_label::lookOnForOwner(true, lookSwitch, look_label::selectorDescribesOwner(false, false), false);
        return look_label::shownText(on, outcome, on ? look_label::outcomeKey(applied, &sessionS) : nullptr, cinematic).toStdString();
    };
    // The pairing A1 reported was "Look: Off" over Q's Cinematic grade.
    ASSERT_EQ(std::string("Look: Cinematic"), label(&cloneQ, cloneSwitch));
    // A clone whose own switch is off: Off, whatever the row says.
    ASSERT_EQ(std::string("Look: Off"), label(&cloneQ, false));
    // The next open records a row: the applied key is the owner again, and the owner's live switch decides.
    ASSERT_EQ(std::string("Look: Off"), label(&sessionS, cloneSwitch));
    ASSERT_FALSE(look_label::appliedLookSwitch(&sessionS, &sessionS, false, true));
    ASSERT_TRUE(look_label::appliedLookSwitch(&sessionS, &sessionS, true, false));
    // Nothing applied on record (an open that found no row of its file): the owner's switch.
    ASSERT_FALSE(look_label::appliedLookSwitch(nullptr, &sessionS, false, true));
    ASSERT_TRUE(look_label::appliedLookSwitch(nullptr, &sessionS, true, false));
}

// Adversary r12 (31016339) A2. Active A, Look Assist on, is exported; clone Q lands Cinematic. The final reopen of A fails, so the
// sliders detach and A (the active row) owns the clip by row. The user unticks Look Assist: toggled re-derives the label, and
// clicked returns at the ownership guard, so the grade is unchanged.
TEST(LookLabelPolicy, A2r13ADetachedSelectorNeverRelabelsTheGrade)
{
    int cloneQ = 0, sessionA = 0;
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    outcome.landed(&cloneQ, cinematic, false);
    const auto label = [&](bool slidersAttached, bool selectorChecked) {
        const bool lookSwitch = look_label::appliedLookSwitch(&cloneQ, &sessionA, true, true);
        const bool on = look_label::lookOnForOwner(true, lookSwitch, look_label::selectorDescribesOwner(true, slidersAttached),
                                                   selectorChecked);
        return look_label::shownText(on, outcome, on ? look_label::outcomeKey(&cloneQ, &sessionA) : nullptr, cinematic).toStdString();
    };
    // The pairing A2 reported was "Look: Off" over the unchanged Cinematic grade.
    ASSERT_EQ(std::string("Look: Cinematic"), label(false, false));
    ASSERT_EQ(std::string("Look: Cinematic"), label(false, true));
    // Attached, the owner's own click writes the switch, so the box counts as before.
    ASSERT_FALSE(look_label::selectorDescribesOwner(true, false));
    ASSERT_TRUE(look_label::selectorDescribesOwner(true, true));
    ASSERT_FALSE(look_label::selectorDescribesOwner(false, true));
    ASSERT_EQ(std::string("Look: Off"), label(true, false));
}

TEST(LookLabelWiring, A1r13TheExportSiteRecordsTheClonesSwitchWithTheKey)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const int key = mw.indexOf(QStringLiteral("m_lookLabelAppliedReceipt = m_exportQueue.first();"));
    const int sw = mw.indexOf(QStringLiteral("m_lookLabelAppliedCloneLookAssist = m_exportQueue.first()->lookAssistEnabled();"));
    const int apply = mw.indexOf(QStringLiteral("setSliders( m_exportQueue.first(), false );"));
    ASSERT_TRUE(key >= 0 && sw > key && apply > sw);
    ASSERT_TRUE(functionBody(mw, QStringLiteral("void MainWindow::recordLoadedClipReceipt( const QString &fileName, int openerRow )"))
                    .contains(QStringLiteral("m_lookLabelAppliedCloneLookAssist = false;")));
    // Pin count update (r14, adversary r14 0d87c82e A1; was 2): the async landing's labelFollowsLanding is the third writer.
    // Pin count update (r16, adversary r16 39d1a995 A1; was 3): setSliders moving the key to the active row is the fourth.
    // Pin count update (r17, adversary r16 efd170f4 A1; was 4): setSliders re-asserting its key after its modal work is the fifth
    // (LookLabelWiring.A1r17SetSlidersReassertsItsKeyAfterTheLastModal pins it).
    // Pin count update (r17 iteration 1, adversary r17 4fcae002 A1; was 5): labelFollowsActiveSliders is the sixth.
    ASSERT_EQ(6, mw.count(QStringLiteral("m_lookLabelAppliedCloneLookAssist = ")));
}

// Adversary r13 (63319bdb) A1. Rows A (Look Assist on, Cinematic) and B (Look Assist off, active) hold one path. showFileInEditor(A)
// activates A and opens; a FileOpen of that path delivered in openMlv's event pump opens B and makes it active again. The outer
// open's record guesses the active row (B), then the outer opener applies A and A's analysis lands. No clip is opened here.
TEST(LookLabelPolicy, A1r13TheOpenerNamesTheRowItAppliesNotTheActiveRowsGuess)
{
    int receiptA = 0, receiptB = 0;
    const void *receipts[] = { &receiptA, &receiptB };
    const bool switches[] = { true, false };
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    outcome.landed(&receiptA, cinematic, false);
    const int rowA = 0, rowB = 1, rows = 2, activeAfterPump = rowB;
    const auto bothHoldPath = [](int) { return true; };
    // The record as recordLoadedClipReceipt picks it, then the label as updateLookLabel derives it (attached sliders).
    const auto label = [&](int openerRow) {
        const int recorded = look_label::loadedClipOwnerRow(look_label::openRecordRow(openerRow, activeAfterPump), rows, bothHoldPath);
        const void *applied = receipts[recorded];
        const bool lookSwitch = look_label::appliedLookSwitch(applied, receipts[recorded], switches[recorded], false);
        const bool on = look_label::lookOnForOwner(true, lookSwitch,
                                                   look_label::selectorDescribesOwner(recorded == activeAfterPump, true), false);
        return look_label::shownText(on, outcome, on ? look_label::outcomeKey(applied, receipts[recorded]) : nullptr, cinematic).toStdString();
    };
    // The pairing A1 reported: openMlv's own record (no opener row) guessed B, and the label read "Look: Off" over A's grade.
    ASSERT_EQ(std::string("Look: Off"), label(-1));
    // showFileInEditor records again with the row it applies.
    ASSERT_EQ(std::string("Look: Cinematic"), label(rowA));
    ASSERT_EQ(rowA, look_label::openRecordRow(rowA, rowB));
    ASSERT_EQ(rowB, look_label::openRecordRow(-1, rowB));
}

// r14 -- sol r13 B1 on cc76ab62. Catalogue row: previously graded A + disabled duplicate-path B + nested FileOpen during
// showFileInEditor(A) must label A's restored baseline as Baseline. Row A (Look Assist on, valid baseline) has a flavor that
// LANDED before and the applied marker names A. Row B holds the same path, Look Assist off, and is active after the pump. The
// outer opener records A (r13), then setSliders(A) restores A's baseline; the marker already names A, so the analysis is skipped
// and nothing lands. RED on cc76ab62's predicate (restored == active): B is active, A's restore is unmarked, and the label named
// A's old flavor ("Look: Cinematic" / "Look: Film grade" / "Look: Kodak Vision3 50D") over the baseline pixels.
TEST(LookLabelPolicy, B1r14ARestoredBaselineIsMarkedUnderTheAppliedReceiptNotTheActiveRow)
{
    int receiptA = 0, receiptB = 0, scratch = 0;
    const void *receipts[] = { &receiptA, &receiptB };
    const bool switches[] = { true, false };
    const int rowA = 0, rowB = 1, rows = 2, activeAfterPump = rowB;
    const auto bothHoldPath = [](int) { return true; };
    const char *flavors[] = { "cinematic", "film", "vision50d" };
    for( const char *flavorName : flavors )
    {
        const QString flavor = QString::fromLatin1( flavorName );
        lookassist::LookAssistFlavorOutcome outcome;
        lookassist::LookAssistAppliedMarker marker;
        outcome.landed(&receiptA, flavor, false);   // A was graded before
        marker.markApplied(&receiptA);              // ... and the de-dupe marker names it
        // The nested showFileInEditor(B): B is off, so setSliders(B) takes the disabled branch and marks nothing; A's outcome and
        // the marker are kept. The outer opener then records the row it applies (r13).
        const int recorded = look_label::loadedClipOwnerRow(look_label::openRecordRow(rowA, activeAfterPump), rows, bothHoldPath);
        ASSERT_EQ(rowA, recorded);
        const void *applied = receipts[recorded];
        // setSliders(A): baseline restored (or captured), then the mark, then the apply block, which the marker skips.
        if( look_label::restoreMarksBaseline(&receiptA, applied, receipts[activeAfterPump]) ) outcome.baselineRestored(&receiptA);
        ASSERT_TRUE(marker.isApplied(&receiptA));   // no analysis runs, so nothing lands to correct the label
        // updateLookLabel, as derived for the recorded owner (attached sliders; the selector describes B, not A).
        const bool lookSwitch = look_label::appliedLookSwitch(applied, receipts[recorded], switches[recorded], false);
        const bool on = look_label::lookOnForOwner(true, lookSwitch,
                                                   look_label::selectorDescribesOwner(recorded == activeAfterPump, true), false);
        ASSERT_TRUE(on);
        printf("[B1r14] flavor=%s label=\"%s\"\n", flavorName,
               qPrintable(look_label::shownText(on, outcome, look_label::outcomeKey(applied, receipts[recorded]), flavor)));
        ASSERT_EQ(std::string("Look: Baseline"),
                  look_label::shownText(on, outcome, look_label::outcomeKey(applied, receipts[recorded]), flavor).toStdString());
        // The receipt value setReceipt saves is untouched (LABEL ONLY, r12).
        ASSERT_EQ(flavor.toStdString(), outcome.receiptValue(&receiptA, QStringLiteral("classic")).toStdString());
    }
    // The ordinary open (A active and applied) is still marked; a scratch receipt (Reset Sliders' defaults) never is, nor nullptr.
    ASSERT_TRUE(look_label::restoreMarksBaseline(&receiptA, &receiptA, &receiptA));
    ASSERT_FALSE(look_label::restoreMarksBaseline(&scratch, &receiptA, &receiptA));
    ASSERT_FALSE(look_label::restoreMarksBaseline(&receiptB, &receiptA, &receiptB));
    ASSERT_FALSE(look_label::restoreMarksBaseline(nullptr, nullptr, nullptr));
}

TEST(LookLabelWiring, A1r13EveryOpenerThatAppliesARowRecordsThatRowFirst)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(functionBody(mw, QStringLiteral("void MainWindow::recordLoadedClipReceipt( const QString &fileName, int openerRow )"))
                    .contains(QStringLiteral("look_label::loadedClipOwnerRow( look_label::openRecordRow( openerRow, SESSION_ACTIVE_CLIP_ROW ), SESSION_CLIP_COUNT,")));
    const QString show = functionBody(mw, QStringLiteral("int MainWindow::showFileInEditor(int row)"));
    const int rec = show.indexOf(QStringLiteral("recordLoadedClipReceipt( m_loadedClipFileName, row );"));
    ASSERT_TRUE(rec >= 0 && show.indexOf(QStringLiteral("setSliders( GET_RECEIPT( row ), false );")) > rec);
    const QString exp = functionBody(mw, QStringLiteral("void MainWindow::exportHandler( void )"));
    const int recExp = exp.indexOf(QStringLiteral("recordLoadedClipReceipt( m_loadedClipFileName, m_lastClipBeforeExport );"));
    ASSERT_TRUE(recExp >= 0 && exp.indexOf(QStringLiteral("setSliders( GET_RECEIPT( m_lastClipBeforeExport ), false );")) > recExp);
    // Every setSliders of a row receipt after an open is one of these two, or the rename reopen, which applies the active row.
    ASSERT_EQ(1, mw.count(QStringLiteral("setSliders( GET_RECEIPT( row ), false );")));
    ASSERT_EQ(1, mw.count(QStringLiteral("setSliders( GET_RECEIPT( m_lastClipBeforeExport ), false );")));
}

TEST(LookLabelWiring, A1r12EveryOwnershipPredicateHonoursTheRecordedRow)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    // The whole calls, so an inverted argument fails here.
    ASSERT_TRUE(functionBody(mw, QStringLiteral("bool MainWindow::loadedClipIsRow( int row ) const"))
                    .contains(QStringLiteral("return loadedClipHeldByRow( rowHoldsPath, m_loadedClipReceipt != nullptr, GET_RECEIPT( row ) == m_loadedClipReceipt );")));
    ASSERT_TRUE(functionBody(mw, QStringLiteral("bool MainWindow::receiptOwnedByLoadedClip( const char *site )"))
                    .contains(QStringLiteral("&& loadedClipHeldByRow( m_loadedClipFileName == ACTIVE_CLIP->getPath() || m_loadedClipFileName == ACTIVE_RECEIPT->fileName(), m_loadedClipReceipt != nullptr, ACTIVE_RECEIPT == m_loadedClipReceipt );")));
    // Both opens record it in the step that names the file.
    const QString recordThenName = QStringLiteral("recordLoadedClipReceipt( fileName );\n    m_loadedClipFileName = fileName;");
    ASSERT_EQ(2, mw.count(recordThenName));
    ASSERT_EQ(2, mw.count(QStringLiteral("m_loadedClipFileName = fileName;")));
    ASSERT_EQ(1, mw.count(QStringLiteral("m_loadedClipReceipt = ")));
}

// Adversary r12 A2: a windowed clip with the GPU device-loss notice up. That notice is showMessage( text, 0 ), and QStatusBar
// hides a normal widget during a message, so the look would be off the GUI until the notice clears. Pinned as source
// because console_tests links no widgets; the pixels are owed to the venue leg.
TEST(LookLabelWiring, A2r12WindowedLabelIsAPermanentWidgetSoNoMessageHidesIt)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(mw.contains(QStringLiteral("statusBar()->addPermanentWidget( m_pLookLabelStatus );")));
    ASSERT_FALSE(mw.contains(QStringLiteral("statusBar()->addWidget( m_pLookLabelStatus );")));
}

TEST(LookLabelPolicy, A1OwnerRowEdgeCases)
{
    const auto never = [](int) { return false; };
    const auto always = [](int) { return true; };
    ASSERT_EQ(-1, look_label::loadedClipOwnerRow(0, 2, never));   // no row holds the clip
    ASSERT_EQ(-1, look_label::loadedClipOwnerRow(0, 0, always));  // an empty session
    ASSERT_EQ(1, look_label::loadedClipOwnerRow(1, 3, always));   // the same path twice: the active row wins
    ASSERT_EQ(0, look_label::loadedClipOwnerRow(-1, 3, always));  // no valid active row: the scan still finds it
    ASSERT_EQ(0, look_label::loadedClipOwnerRow(9, 3, always));   // a stale active row is never read
}

TEST(LookLabelPolicy, A1SelectorCountsOnlyWhenTheOwnerIsTheActiveRow)
{
    // The owner is the active row: the switch and the checkbox, as before.
    ASSERT_TRUE(look_label::lookOnForOwner(true, true, true, true));
    ASSERT_FALSE(look_label::lookOnForOwner(true, true, true, false));
    ASSERT_FALSE(look_label::lookOnForOwner(true, false, true, true));
    // B is active: unticking the box writes nothing into A (receiptOwnedByLoadedClip refuses it), so A's look stays named.
    ASSERT_TRUE(look_label::lookOnForOwner(true, true, false, false));
    ASSERT_FALSE(look_label::lookOnForOwner(true, false, false, true));
    // No owner: never on.
    ASSERT_FALSE(look_label::lookOnForOwner(false, true, false, true));
}

TEST(LookLabelPolicy, A1NoOwnerKeepsTheTextOnlyWhileAClipIsLoaded)
{
    ASSERT_TRUE(look_label::keepsTextWithoutOwner(true, -1));     // loaded, in no row: no receipt can say otherwise
    ASSERT_FALSE(look_label::keepsTextWithoutOwner(true, 0));     // an owner derives the text
    ASSERT_FALSE(look_label::keepsTextWithoutOwner(false, -1));   // nothing loaded: "Look: Off"
}

TEST(LookLabelWiring, A1UpdateLookLabelDerivesFromTheOwnerNeverTheActiveReceipt)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString update = functionBody(mw, QStringLiteral("void MainWindow::updateLookLabel( void )"));
    ASSERT_FALSE(update.contains(QStringLiteral("ACTIVE_RECEIPT")));
    ASSERT_TRUE(update.contains(QStringLiteral("look_label::loadedClipOwnerRow(")));
    ASSERT_TRUE(update.contains(QStringLiteral("loadedClipIsRow( row )")));
    // The whole call, so an inverted argument fails here (tools/.../policy_callsite_mutation_smoke.py).
    ASSERT_TRUE(update.contains(QStringLiteral(
        "look_label::appliedLookSwitch( m_lookLabelAppliedReceipt, owner, owner && owner->lookAssistEnabled(),\n"
        "                                                           m_lookLabelAppliedCloneLookAssist );")));
    ASSERT_TRUE(update.contains(QStringLiteral(
        "look_label::lookOnForOwner( owner != nullptr, lookSwitch,\n"
        "                                                    look_label::selectorDescribesOwner( owner && ownerRow == SESSION_ACTIVE_CLIP_ROW,\n"
        "                                                                                        !m_slidersDetachedFromReceipt ),\n"
        "                                                    ui->checkBoxLookAssistEnable->isChecked() );")));
    ASSERT_TRUE(update.contains(QStringLiteral("const void *lookReceipt = lookOn ? look_label::outcomeKey( m_lookLabelAppliedReceipt, owner ) : nullptr;")));
    ASSERT_TRUE(update.contains(QStringLiteral("const bool keepText = look_label::keepsTextWithoutOwner( m_fileLoaded, ownerRow )\n")));
    ASSERT_TRUE(update.contains(QStringLiteral("const QString text = keepText ? m_lookLabelText : look_label::shownText(")));
    // r15 (adversary r15 f2588355 A1): an inactive owner's text is kept too, with the same inputs the switch reads.
    ASSERT_TRUE(update.contains(QStringLiteral(
        "|| look_label::keepsTextForInactiveOwner( m_fileLoaded, m_lookLabelAppliedReceipt, owner,\n"
        "                                                                 owner && ownerRow == SESSION_ACTIVE_CLIP_ROW,\n"
        "                                                                 !m_slidersDetachedFromReceipt, !m_lookLabelText.isEmpty(),\n"
        "                                                                 look_label::sameGrade( grade, m_lookLabelDerivedGrade ) );")));
    // r16 (adversary r15 1834b72e A1): only while the grade is the one the text was derived for. The grade is keyed like the
    // outcome, a derivation records it before the no-change return, and every setSliders that touches a slider counts.
    ASSERT_TRUE(update.contains(QStringLiteral(
        "look_label::labelGrade( look_label::outcomeKey( m_lookLabelAppliedReceipt, owner ),\n"
        "                                                                 m_lookLabelSlidersApplied, m_lookAssistFlavorOutcome );")));
    const int recorded = update.indexOf(QStringLiteral("if( !keepText ) m_lookLabelDerivedGrade = grade;"));
    ASSERT_TRUE(recorded >= 0 && recorded < update.indexOf(QStringLiteral("if( text == m_lookLabelText && fullscreenShown == m_lookLabelFullscreenShown ) return;")));
    ASSERT_EQ(1, mw.count(QStringLiteral("m_lookLabelDerivedGrade = ")));
    const QString sliders = functionBody(mw, QStringLiteral("void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)"));
    const int bump = sliders.indexOf(QStringLiteral("++m_lookLabelSlidersApplied;"));
    ASSERT_TRUE(bump > sliders.indexOf(QStringLiteral("if( m_slidersDetachedFromReceipt )"))
                && bump < sliders.indexOf(QStringLiteral("ui->horizontalSliderExposure->setValue( receipt->exposure() );")));
    // The setSliders bump, the grade read in updateLookLabel, and r18's three regrade writers (A1r18TheSwitchAndTheSelectorWrite...).
    // The smoke receipt takes two additional reads to expire the suffix on regrade or switch.
    ASSERT_EQ(4, mw.count(QStringLiteral("++m_lookLabelSlidersApplied;")));
    ASSERT_EQ(1, mw.count(QStringLiteral("m_smokeReceiptGeneration = m_lookLabelSlidersApplied;")));
    const int forcedOff = mw.indexOf(QStringLiteral("auto forceLookAssistOffForSmoke ="));
    const int suffix = mw.indexOf(QStringLiteral("m_smokeReceiptGradeSuffix = receiptGradeSuffix;"), forcedOff);
    ASSERT_TRUE(forcedOff >= 0 && suffix > forcedOff);
    ASSERT_TRUE(suffix < mw.indexOf(QStringLiteral("updateLookLabel();"), forcedOff));
    ASSERT_TRUE(mw.contains(QStringLiteral("forceLookAssistOffForSmoke( suppliedGrade ?")));
    ASSERT_TRUE(update.contains(QStringLiteral("!lookOn && m_smokeReceiptGeneration == m_lookLabelSlidersApplied")));
    ASSERT_EQ(7, mw.count(QStringLiteral("m_lookLabelSlidersApplied")));
    // Called from settings loading before the session model exists: the model is read only once a clip is loaded.
    ASSERT_TRUE(update.contains(QStringLiteral("const int ownerRow = !m_fileLoaded ? -1 : look_label::loadedClipOwnerRow(")));
    // The pump A1 used still sits between the activation and the loader.
    const QString add = functionBody(mw, QStringLiteral("ClipInformation *MainWindow::addFileToSession(QString fileName)"));
    const int activated = add.indexOf(QStringLiteral("m_pModel->setActiveRow( SESSION_CLIP_COUNT - 1 );"));
    ASSERT_TRUE(activated >= 0 && add.indexOf(QStringLiteral("qApp->processEvents();"), activated) > activated);
}

TEST(LookLabelWiring, EveryLabelDerivationGoesThroughTheOnePendingAwareHelper)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    // One derivation in the whole window, in updateLookLabel; no caller builds its own label text.
    const QString helperCall = QStringLiteral("look_label::shownText(");
    const int at = mw.indexOf(helperCall);
    ASSERT_TRUE(at >= 0);
    ASSERT_EQ(-1, mw.indexOf(helperCall, at + 1));
    ASSERT_TRUE(functionBody(mw, QStringLiteral("void MainWindow::updateLookLabel( void )")).contains(helperCall));
    ASSERT_FALSE(mw.contains(QStringLiteral("look_label::appliedText(")));
    // The two re-deriving callers the CoS named reach the label only through updateLookLabel.
    const char *callers[] = {
        "void MainWindow::on_actionFullscreen_triggered( bool checked )",
        "void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)",
    };
    for ( const char *caller : callers )
    {
        QString body = functionBody(mw, QString::fromLatin1(caller));
        ASSERT_TRUE(body.contains(QStringLiteral("updateLookLabel();")));
        // Pin update (r14, sol r13 B1; was a bare ASSERT_FALSE(body.contains("look_label::"))): setSliders calls ONE policy helper,
        // the baseline-mark predicate (it derives no text). Exactly that call is removed; any other look_label:: use still fails.
        const QString markCall = QStringLiteral("look_label::restoreMarksBaseline( receipt, m_lookLabelAppliedReceipt, activeReceiptAtLoad )");
        body.remove(markCall);
        // r16 (adversary r16 39d1a995 A1): and the key-move predicate (it derives no text either).
        body.remove(QStringLiteral("look_label::slidersSetAppliedKey( receipt, ACTIVE_RECEIPT, m_lookLabelAppliedReceipt )"));
        // r17 (adversary r16 efd170f4 A1): and the key re-assert predicate (no text either).
        body.remove(QStringLiteral("look_label::slidersReassertsKeyAfterModal( receipt, lookLabelKeyAfterEarlyWrite,"));
        ASSERT_FALSE(body.contains(QStringLiteral("look_label::")));
    }
    // The helper reads the outcome ON SCREEN (the last landed one while pending), not the reported one.
    const QString policy = readRepoFile(QStringLiteral("platform/qt/LookLabelPolicy.h"));
    ASSERT_TRUE(functionBody(policy, QStringLiteral("inline QString shownText("))
                    .contains(QStringLiteral("outcome.shown()")));
}

// The formerly documented gap (PR #459 Known gap): MLVAPP_EXPERIMENTAL_GL_VIEWPORT installs GpuDisplayViewport, which owns the
// viewport's Paint while a GPU frame is pending, so GraphicsZoomView::drawForeground (the CPU corner label) is never
// reached. Pinned so a change to that route fails here, not silently on screen. LOOK-LABEL-PLAYBACK-INFO-1 r21 (adversary pass 20
// A1) closed the gap: the viewport's paintGL hands the label to GraphicsZoomView::paintLookLabel (by name, so gui_tests, which
// does not link GraphicsZoomView, still builds); the pin now holds that hand-off and that the viewport still draws no label itself.
TEST(LookLabelWiring, GlViewportRouteHandsTheCornerLabelToTheView)
{
    const QString vp = readRepoFile(QStringLiteral("platform/qt/GpuDisplayViewport.cpp"));
    // The route: only the environment variable installs it, and only when the GL window is not the preview.
    ASSERT_TRUE(functionBody(vp, QStringLiteral("const char *GpuDisplayViewport::environmentVariableName()"))
                    .contains(QStringLiteral("return \"MLVAPP_EXPERIMENTAL_GL_VIEWPORT\";")));
    ASSERT_TRUE(functionBody(vp, QStringLiteral("bool GpuDisplayViewport::installOn(QGraphicsView *view)"))
                    .contains(QStringLiteral("if ( !view || !isRequestedByEnvironment() ) return false;")));
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(mw.contains(QStringLiteral("    if ( !glWindowPreview )\n        GpuDisplayViewport::installOn( ui->graphicsView );")));
    // It swallows Paint while a frame is pending: QGraphicsView's paint, and so drawForeground, does not run.
    const QString filter = functionBody(vp, QStringLiteral("bool GpuDisplayViewport::eventFilter(QObject *watched, QEvent *event)"));
    ASSERT_TRUE(filter.contains(QStringLiteral("event->type() == QEvent::Paint && hasPendingFrame()")));
    ASSERT_TRUE(filter.contains(QStringLiteral("QOpenGLWidget::event(event);\n        return true;")));
    // r21 (pass 20 A1): the paint it owns now draws the label, through the view's own routine (no label state or raster of its own);
    // the corner label's rasterising still lives only in GraphicsZoomView and GpuDisplayWindow.
    const QString paintGl = functionBody(vp, QStringLiteral("void GpuDisplayViewport::paintGL()"));
    ASSERT_TRUE(paintGl.contains(QStringLiteral("QMetaObject::invokeMethod(m_view, \"paintLookLabel\", Qt::DirectConnection")));
    ASSERT_FALSE(vp.contains(QStringLiteral("renderLookLabelOverlayImage")));
    ASSERT_FALSE(vp.contains(QStringLiteral("m_lookLabel")));
    ASSERT_FALSE(readRepoFile(QStringLiteral("platform/qt/GpuDisplayViewport.h"))
                     .contains(QStringLiteral("looklabel"), Qt::CaseInsensitive));
    // updateLookLabel has no GL-viewport branch: the viewport gets the text and the status bar still shows it.
    const QString update = functionBody(mw, QStringLiteral("void MainWindow::updateLookLabel( void )"));
    ASSERT_FALSE(update.contains(QStringLiteral("GpuDisplayViewport")));
    ASSERT_TRUE(update.contains(QStringLiteral("m_pLookLabelStatus->setText( text )")));
}

TEST(LookLabelPolicy, CornerLabelOnlyInFullscreenAndOnlyWhenShown)
{
    ASSERT_TRUE(look_label::fullscreenOverlayShown(true, true));
    ASSERT_FALSE(look_label::fullscreenOverlayShown(true, false));
    ASSERT_FALSE(look_label::fullscreenOverlayShown(false, true));
    ASSERT_FALSE(look_label::fullscreenOverlayShown(false, false));
}

TEST(LookLabelPolicy, PlacedInTheBottomRightCornerAndSmall)
{
    const QSize uhd(3840, 2160);
    const int fontPx = look_label::fontPixels(uhd.height());
    ASSERT_EQ(40, fontPx);
    ASSERT_EQ(20, look_label::fontPixels(1080));
    ASSERT_EQ(14, look_label::fontPixels(200));    // never unreadably small
    ASSERT_EQ(64, look_label::fontPixels(8000));   // never large
    const int margin = look_label::marginPixels(fontPx);
    const QRect r = look_label::overlayRect(uhd, QSize(300, 60), margin);
    ASSERT_EQ(uhd.width() - margin, r.right() + 1);
    ASSERT_EQ(uhd.height() - margin, r.bottom() + 1);
    ASSERT_EQ(300, r.width());
    ASSERT_EQ(60, r.height());
    // Away from the centre: wholly in the bottom-right quadrant.
    ASSERT_TRUE(r.left() > uhd.width() / 2 && r.top() > uhd.height() / 2);
}

TEST(LookLabelPolicy, PlacementNeverLeavesTheSurface)
{
    const QRect r = look_label::overlayRect(QSize(100, 40), QSize(300, 60), 16);
    ASSERT_TRUE(QRect(0, 0, 100, 40).contains(r));
    ASSERT_TRUE(look_label::overlayRect(QSize(), QSize(10, 10), 4).isEmpty());
    ASSERT_TRUE(look_label::overlayRect(QSize(100, 100), QSize(), 4).isEmpty());
}

// PLAYER-FULLSCREEN-CONTROL-BAR-LABEL-LIFT-1: the shown fullscreen control bar (fullscreen_bar::layoutFor, the bottom
// barHeightPixels rows) covered the corner label (60 bar rows at H=1080, label bottom at 1060), and both surfaces paint the
// bar opaque over it. The label is lifted by the bar's height while the bar is shown, and placed exactly as before while it
// is hidden.
namespace
{

// look_label::overlayRect as it was on f1c82485 (before the lift), the reference the inset-0 placement must equal.
QRect overlayRectOnBase(const QSize &surface, const QSize &label, int margin)
{
    if ( surface.isEmpty() || label.isEmpty() ) return QRect();
    const int w = qMin(label.width(), surface.width());
    const int h = qMin(label.height(), surface.height());
    const int x = qMax(0, surface.width() - margin - w);
    const int y = qMax(0, surface.height() - margin - h);
    return QRect(x, y, w, h);
}

// A label height at 1080 (39, 66, 93: one to three lines), scaled to a surface H device pixels high.
int labelLinesHeight(int lineHeightAt1080, int surfaceHeightPx)
{
    return qMax(1, qRound(lineHeightAt1080 * surfaceHeightPx / 1080.0));
}

} // namespace

TEST(LookLabelPolicy, LiftZeroInsetIsTodaysPlacementBitForBit)
{
    const int widths[] = { 320, 1280, 1920, 3840 };
    const int heights[] = { 200, 480, 720, 1080, 1440, 2160, 4320 };
    const QSize labels[] = { QSize(1, 1), QSize(300, 60), QSize(600, 130), QSize(5000, 5000) };
    const int margins[] = { 0, 8, 20, 64 };
    for ( int w : widths )
        for ( int h : heights )
            for ( const QSize &label : labels )
                for ( int margin : margins )
                {
                    const QSize surface(w, h);
                    const QRect base = overlayRectOnBase(surface, label, margin);
                    ASSERT_TRUE(base == look_label::overlayRect(surface, label, margin));
                    ASSERT_TRUE(base == look_label::overlayRectAbove(surface, label, margin, 0));
                    ASSERT_TRUE(base == look_label::overlayRectAbove(surface, label, margin, -1));
                    ASSERT_TRUE(base == look_label::overlayRectAbove(surface, label, margin, -100000));
                }
}

TEST(LookLabelPolicy, LiftRaisesByExactlyTheInsetAndNeverLeavesTheSurface)
{
    const int widths[] = { 320, 1920, 3840 };
    const int heights[] = { 1, 40, 200, 1080, 2160 };
    const QSize labels[] = { QSize(1, 1), QSize(300, 60), QSize(600, 130), QSize(5000, 5000) };
    const int margins[] = { 0, 8, 20, 64 };
    const int insets[] = { 0, 1, 28, 60, 120, 199, 200, 1080, 5000 };
    for ( int w : widths )
        for ( int h : heights )
            for ( const QSize &label : labels )
                for ( int margin : margins )
                    for ( int inset : insets )
                    {
                        const QSize surface(w, h);
                        const QRect flat = look_label::overlayRectAbove(surface, label, margin, 0);
                        const QRect r = look_label::overlayRectAbove(surface, label, margin, inset);
                        ASSERT_TRUE(QRect(QPoint(), surface).contains(r));
                        ASSERT_EQ(flat.x(), r.x());
                        ASSERT_EQ(flat.width(), r.width());
                        ASSERT_EQ(flat.height(), r.height());
                        const int clampedY = qMax(0, h - qMin(inset, h) - margin - r.height());
                        if ( inset + margin + r.height() <= h ) ASSERT_TRUE(r == flat.translated(0, -inset));
                        else ASSERT_EQ(clampedY, r.y());
                        if ( inset >= h ) ASSERT_EQ(0, r.y());
                    }
    // Adversary r1 A1 (0b7e0674): a negative margin counts as 0, so the rect still never leaves the surface (production margins
    // are >= 8, where the placement is the base's bit for bit).
    for ( int margin : { -1, -8, -1000 } )
        for ( int inset : { 0, 28, 1000 } )
        {
            const QRect r = look_label::overlayRectAbove(QSize(100, 100), QSize(10, 10), margin, inset);
            ASSERT_TRUE(QRect(0, 0, 100, 100).contains(r));
            ASSERT_TRUE(r == look_label::overlayRectAbove(QSize(100, 100), QSize(10, 10), 0, inset));
        }
    ASSERT_TRUE(QRect(0, 0, 100, 100).contains(look_label::overlayRect(QSize(100, 100), QSize(10, 10), -1)));
    // Adversary r1 A2 (8de2567a): extreme margins and insets never overflow the subtraction; the rect stays on the surface.
    const int extremes[] = { std::numeric_limits<int>::min(), -1, 0, 1, std::numeric_limits<int>::max() };
    for ( int margin : extremes )
        for ( int inset : extremes )
            for ( const QSize &surface : { QSize(1, 1), QSize(2, 2), QSize(100, 40), QSize(3840, 2160) } )
            {
                const QRect r = look_label::overlayRectAbove(surface, QSize(2, 2), margin, inset);
                ASSERT_TRUE(QRect(QPoint(), surface).contains(r));
                const int gap = qBound(0, margin, qMax(surface.width(), surface.height()));
                ASSERT_TRUE(r == look_label::overlayRectAbove(surface, QSize(2, 2), gap, inset));
            }
    // The bound is identical for every margin up to the surface's larger side.
    ASSERT_TRUE(look_label::overlayRectAbove(QSize(100, 40), QSize(10, 10), 60, 0) == QRect(30, 0, 10, 10));
    ASSERT_TRUE(look_label::overlayRectAbove(QSize(), QSize(10, 10), 4, 30).isEmpty());
    ASSERT_TRUE(look_label::overlayRectAbove(QSize(0, 100), QSize(10, 10), 4, 30).isEmpty());
    ASSERT_TRUE(look_label::overlayRectAbove(QSize(100, 100), QSize(), 4, 30).isEmpty());
    ASSERT_TRUE(look_label::overlayRectAbove(QSize(100, 100), QSize(10, 0), 4, 30).isEmpty());
}

namespace
{

// r2 (sol r1 B1, opus key3 H1, fable r1 F1, adversary r1b A1 on 1e0bf8ad): the placement as exact 64-bit arithmetic, with no
// clamp but the ones the contract names (a negative margin or inset counts as 0, the inset never more than the surface, the
// label never larger than the surface, the rect never above or left of the origin). No int subtraction, so it cannot overflow
// for any QSize and any int margin and inset.
QRect overlayRectAboveOracle64(const QSize &surface, const QSize &label, int margin, int bottomInsetPx)
{
    if ( surface.isEmpty() || label.isEmpty() ) return QRect();
    const qint64 sw = surface.width();
    const qint64 sh = surface.height();
    const qint64 inset = qMin<qint64>(qMax<qint64>(0, bottomInsetPx), sh);
    const qint64 gap = qMax<qint64>(0, margin);
    const qint64 w = qMin<qint64>(label.width(), sw);
    const qint64 h = qMin<qint64>(label.height(), sh);
    const qint64 x = qMax<qint64>(0, sw - gap - w);
    const qint64 y = qMax<qint64>(0, sh - inset - gap - h);
    if ( x + w > sw || y + h > sh ) return QRect(-1, -1, 0, 0);   // never: the oracle's own bound
    return QRect(int(x), int(y), int(w), int(h));
}

// The rect lies wholly on the surface, compared in 64 bits so the check itself cannot overflow either.
bool insideSurface64(const QRect &r, const QSize &surface)
{
    return r.x() >= 0 && r.y() >= 0 && r.width() > 0 && r.height() > 0
        && qint64(r.x()) + r.width() <= surface.width() && qint64(r.y()) + r.height() <= surface.height();
}

} // namespace

TEST(LookLabelPolicy, LiftNeverOverflowsOnIntMaxSurfacesMarginsAndInsets)
{
    const int kMax = std::numeric_limits<int>::max();
    const int kMin = std::numeric_limits<int>::min();
    struct Literal { QSize surface; QSize label; int margin; int inset; };
    // The reviewers' literal inputs on 1e0bf8ad, each overflowing the int y subtraction there.
    const Literal literals[] = {
        { QSize(kMax, 100), QSize(10, 100), kMax, 100 },     // sol r1 B1
        { QSize(kMax, kMax), QSize(kMax, kMax), kMax, kMax }, // sol r1 B1, the all-INT_MAX case
        { QSize(kMax, 100), QSize(10, 10), kMax, 100 },      // opus key3 r1 INV-5
        { QSize(1, kMax), QSize(2, 2), kMax, kMax },         // opus key3 r1 INV-5
        { QSize(kMax, 100), QSize(2, 2), kMax, 100 },        // fable r1 F1 and adversary r1b A1
    };
    for ( const Literal &c : literals )
    {
        const QRect r = look_label::overlayRectAbove(c.surface, c.label, c.margin, c.inset);
        const QRect oracle = overlayRectAboveOracle64(c.surface, c.label, c.margin, c.inset);
        ASSERT_TRUE(insideSurface64(oracle, c.surface));
        ASSERT_TRUE(r == oracle);
        ASSERT_TRUE(insideSurface64(r, c.surface));
    }
    ASSERT_TRUE(look_label::overlayRectAbove(QSize(kMax, 100), QSize(10, 100), kMax, 100) == QRect(0, 0, 10, 100));
    ASSERT_TRUE(look_label::overlayRectAbove(QSize(kMax, kMax), QSize(kMax, kMax), kMax, kMax) == QRect(0, 0, kMax, kMax));
    ASSERT_TRUE(look_label::overlayRectAbove(QSize(1, kMax), QSize(2, 2), kMax, kMax) == QRect(0, 0, 1, 2));
    // A huge surface with a real margin and inset still places exactly: margin in from the right, above the inset.
    ASSERT_TRUE(look_label::overlayRectAbove(QSize(kMax, kMax), QSize(300, 39), 20, 60)
                == QRect(kMax - 20 - 300, kMax - 60 - 20 - 39, 300, 39));

    // Differential sweep against the 64-bit oracle: every side, label side, margin and inset from INT_MIN to INT_MAX, through
    // overlayRectAbove, overlayRect (inset 0) and the bar inset of the surface's height.
    const int sides[] = { 1, 2, 100, 1080, 3840, kMax / 2, kMax / 2 + 1, kMax - 1, kMax };
    const int labelSides[] = { 1, 2, 39, 300, kMax / 2, kMax };
    const int extremes[] = { kMin, kMin + 1, -1, 0, 1, 8, 64, 1080, kMax / 2, kMax - 1, kMax };
    int checked = 0;
    for ( int sw : sides )
        for ( int sh : sides )
            for ( int lw : labelSides )
                for ( int lh : labelSides )
                {
                    const QSize surface(sw, sh);
                    const QSize label(lw, lh);
                    for ( int margin : extremes )
                    {
                        const QRect flat = look_label::overlayRect(surface, label, margin);
                        ASSERT_TRUE(flat == overlayRectAboveOracle64(surface, label, margin, 0));
                        ASSERT_TRUE(insideSurface64(flat, surface));
                        for ( bool barShown : { false, true } )
                        {
                            const int barInset = look_label::barInsetPixels(barShown, sh);
                            ASSERT_TRUE(barInset >= 0 && barInset <= sh);
                            ASSERT_TRUE(look_label::overlayRectAbove(surface, label, margin, barInset)
                                        == overlayRectAboveOracle64(surface, label, margin, barInset));
                        }
                        for ( int inset : extremes )
                        {
                            const QRect r = look_label::overlayRectAbove(surface, label, margin, inset);
                            ASSERT_TRUE(r == overlayRectAboveOracle64(surface, label, margin, inset));
                            ASSERT_TRUE(insideSurface64(r, surface));
                            ++checked;
                        }
                    }
                }
    ASSERT_EQ(9 * 9 * 6 * 6 * 11 * 11, checked);
    // barInsetPixels has no subtraction: its extremes are the bar height clamp and the surface.
    ASSERT_EQ(0, look_label::barInsetPixels(true, kMin));
    ASSERT_EQ(120, look_label::barInsetPixels(true, kMax));
    ASSERT_EQ(0, look_label::barInsetPixels(false, kMax));
}

TEST(LookLabelPolicy, LiftedLabelClearsTheShownBar)
{
    const int linesAt1080[] = { 39, 66, 93 };   // one, two and three lines at 1080
    int checked = 0;
    for ( int H = 200; H <= 4320; ++H )
    {
        const QSize surface(1920, H);
        const fullscreen_bar::Layout l = fullscreen_bar::layoutFor(surface);
        ASSERT_EQ(l.bar.height(), look_label::barInsetPixels(true, H));
        ASSERT_EQ(0, look_label::barInsetPixels(false, H));
        const int margin = look_label::marginPixels(look_label::fontPixels(H));
        for ( int lines : linesAt1080 )
            for ( int labelH : { lines, labelLinesHeight(lines, H) } )
            {
                const QSize label(300, labelH);
                const int inset = look_label::barInsetPixels(true, H);
                const QRect r = look_label::overlayRectAbove(surface, label, margin, inset);
                if ( labelH + margin + inset > H ) continue;
                ASSERT_EQ(l.bar.top(), r.bottom() + 1 + margin);
                ASSERT_FALSE(r.intersects(l.bar));
                // Hidden: today's placement, which at 1080 lay inside the bar.
                ASSERT_TRUE(look_label::overlayRectAbove(surface, label, margin, look_label::barInsetPixels(false, H))
                            == look_label::overlayRect(surface, label, margin));
                ++checked;
            }
    }
    ASSERT_TRUE(checked > 6 * 4000);
    // The defect at 1080: the unlifted one-line label lies inside the bar.
    const fullscreen_bar::Layout l1080 = fullscreen_bar::layoutFor(QSize(1920, 1080));
    ASSERT_EQ(1020, l1080.bar.top());
    ASSERT_TRUE(look_label::overlayRect(QSize(1920, 1080), QSize(300, 39), 20).intersects(l1080.bar));
    ASSERT_EQ(0, look_label::barInsetPixels(true, 0));
    ASSERT_EQ(0, look_label::barInsetPixels(true, -5));
    ASSERT_EQ(10, look_label::barInsetPixels(true, 10));   // never more than the surface
}

// The CPU bar is a widget: FullscreenControlBarWidget::followView sizes it in logical pixels (qCeil of the device bar height
// over the dpr) at the bottom of the view, so at a fractional dpr its device top can sit up to one dpr above the device bar top.
// The label's margin (>= 8 device px) absorbs that, so the lifted label always clears the widget.
TEST(LookLabelPolicy, LiftClearsTheCpuBarWidgetAtFractionalDpr)
{
    const qreal dprs[] = { 1.0, 1.25, 1.5, 1.75, 2.0, 2.25, 2.5, 3.0 };
    const int linesAt1080[] = { 39, 66, 93 };
    const int logicalW = 1280;
    for ( qreal dpr : dprs )
        for ( int hL = 300; hL <= 2400; ++hL )
        {
            const QSize device(qRound(logicalW * dpr), qRound(hL * dpr));
            const fullscreen_bar::Layout l = fullscreen_bar::layoutFor(device);
            ASSERT_FALSE(l.bar.isEmpty());
            const int widgetLogicalH = qMin(hL, qCeil(l.bar.height() / dpr));
            const qreal widgetDeviceTop = (hL - widgetLogicalH) * dpr;
            const int margin = look_label::marginPixels(look_label::fontPixels(device.height()));
            for ( int lines : linesAt1080 )
            {
                const QSize label(300, labelLinesHeight(lines, device.height()));
                const QRect r = look_label::overlayRectAbove(device, label, margin,
                                                             look_label::barInsetPixels(true, device.height()));
                ASSERT_TRUE(label.height() + margin + look_label::barInsetPixels(true, device.height()) <= device.height());
                ASSERT_TRUE(qreal(r.bottom() + 1) <= widgetDeviceTop);
            }
        }
    // followView's arithmetic, pinned so a change there fails here.
    const QString bar = readRepoFile(QStringLiteral("platform/qt/FullscreenControlBar.cpp"));
    const QString follow = functionBody(bar, QStringLiteral("void FullscreenControlBarWidget::followView( void )"));
    ASSERT_TRUE(follow.contains(QStringLiteral("const int h = qMin( m_view->height(), qCeil( l.bar.height() / dpr ) );")));
    ASSERT_TRUE(follow.contains(QStringLiteral("setGeometry( 0, m_view->height() - h, m_view->width(), h );")));
    const QString layout = functionBody(bar, QStringLiteral("fullscreen_bar::Layout FullscreenControlBarWidget::viewLayout( void ) const"));
    ASSERT_TRUE(layout.contains(QStringLiteral(
        "return fullscreen_bar::layoutFor( QSize( qRound( m_view->width() * dpr ), qRound( m_view->height() * dpr ) ) );")));
}

namespace
{

// FullscreenControlBarWidget::followView's widget top, in the viewport's device rows: the widget is qMin(view height,
// qCeil(device bar height / dpr)) logical rows at the bottom of the view (viewLayout: layoutFor of the view's device size),
// and the viewport sits at viewportInView inside the view. Written from followView's text, pinned in the test above.
qreal barWidgetTopInViewportDevice(int viewHeightLogical, const QRect &viewportInView, qreal dpr)
{
    const fullscreen_bar::Layout l = fullscreen_bar::layoutFor(QSize(qRound(1280 * dpr), qRound(viewHeightLogical * dpr)));
    const int h = qMin(viewHeightLogical, qCeil(l.bar.height() / dpr));
    return (viewHeightLogical - h - viewportInView.y()) * dpr;
}

} // namespace

// r2 (adversary r2 A1 on 1d21359a, introduced/major): the CPU bar is a widget sized in whole logical pixels, so at a large dpr
// it covers more device rows than the device bar the lift reserved. QT_SCALE_FACTOR=100 on a 19x11 view: the 61-row device bar
// becomes a 1-logical-row widget covering 100 device rows, and the label's bottom 19 rows lay under it.
TEST(LookLabelPolicy, LiftClearsTheCpuBarWidgetAtAnyDprAndFrame)
{
    {
        const qreal dpr = 100.0;
        const QRect viewport(0, 0, 19, 11);
        const QSize device(qRound(19 * dpr), qRound(11 * dpr));
        ASSERT_EQ(1100, device.height());
        const int margin = look_label::marginPixels(look_label::fontPixels(device.height()));
        ASSERT_EQ(20, margin);
        ASSERT_EQ(61, look_label::barInsetPixels(true, device.height()));
        const qreal widgetTop = barWidgetTopInViewportDevice(11, viewport, dpr);
        ASSERT_TRUE(widgetTop == 1000.0);
        const QSize label(300, labelLinesHeight(93, device.height()));
        // The defect on 1d21359a: the device-bar inset put the label's exclusive bottom at 1019, under the widget from 1000.
        const QRect before = look_label::overlayRectAbove(device, label, margin, look_label::barInsetPixels(true, device.height()));
        ASSERT_EQ(1019, before.bottom() + 1);
        ASSERT_TRUE(qreal(before.bottom() + 1) > widgetTop);
        const int inset = look_label::barWidgetInsetPixels(true, 11, viewport, dpr, device.height());
        ASSERT_EQ(100, inset);
        const QRect r = look_label::overlayRectAbove(device, label, margin, inset);
        ASSERT_EQ(980, r.bottom() + 1);
        ASSERT_TRUE(qreal(r.bottom() + 1) + margin <= widgetTop);
    }
    const qreal dprs[] = { 1.0, 1.25, 1.5, 1.75, 2.0, 2.25, 2.5, 3.0, 3.5, 4.0, 5.0, 7.5, 10.0, 16.0, 33.0, 64.0, 100.0 };
    const int linesAt1080[] = { 39, 66, 93 };
    int checked = 0;
    for ( qreal dpr : dprs )
        for ( int viewH = 11; viewH <= 2400; viewH += 3 )
            for ( int frame : { 0, 1, 2 } )
            {
                const QRect viewport(frame, frame, 1280 - 2 * frame, viewH - 2 * frame);
                if ( viewport.isEmpty() ) continue;
                // GraphicsZoomView's deviceSize: the viewport's logical size times the dpr, rounded.
                const QSize device(qRound(viewport.width() * dpr), qRound(viewport.height() * dpr));
                const int inset = look_label::barWidgetInsetPixels(true, viewH, viewport, dpr, device.height());
                ASSERT_EQ(0, look_label::barWidgetInsetPixels(false, viewH, viewport, dpr, device.height()));
                ASSERT_TRUE(inset >= look_label::barInsetPixels(true, device.height()));   // never below the GPU window's lift
                ASSERT_TRUE(inset <= device.height());
                const qreal widgetTop = barWidgetTopInViewportDevice(viewH, viewport, dpr);
                ASSERT_TRUE(qreal(device.height() - inset) <= qMax<qreal>(0.0, widgetTop));   // the reserved rows start at or above it
                if ( frame == 0 && dpr == 1.0 ) ASSERT_EQ(look_label::barInsetPixels(true, device.height()), inset);   // r1 placement
                const int margin = look_label::marginPixels(look_label::fontPixels(device.height()));
                for ( int lines : linesAt1080 )
                {
                    const QSize label(300, labelLinesHeight(lines, device.height()));
                    if ( label.height() + margin + inset > device.height() ) continue;
                    const QRect r = look_label::overlayRectAbove(device, label, margin, inset);
                    ASSERT_TRUE(qreal(r.bottom() + 1) + margin <= widgetTop);   // clears the widget by a full margin
                    ++checked;
                }
            }
    ASSERT_TRUE(checked > 100000);
    // Degenerate inputs fall back to the device bar (or 0): never a crash, never more than the viewport.
    ASSERT_EQ(look_label::barInsetPixels(true, 1080), look_label::barWidgetInsetPixels(true, 0, QRect(0, 0, 10, 10), 1.0, 1080));
    ASSERT_EQ(look_label::barInsetPixels(true, 1080), look_label::barWidgetInsetPixels(true, 1080, QRect(), 1.0, 1080));
    ASSERT_EQ(look_label::barInsetPixels(true, 1080), look_label::barWidgetInsetPixels(true, 1080, QRect(0, 0, 10, 1080), 0.0, 1080));
    ASSERT_EQ(0, look_label::barWidgetInsetPixels(true, 1080, QRect(0, 0, 10, 1080), 1.0, 0));
    ASSERT_EQ(5, look_label::barWidgetInsetPixels(true, 1080, QRect(0, 0, 10, 1080), 100.0, 5));
}

TEST(LookLabelWiring, BothSurfacesPlaceTheLabelAboveTheShownBar)
{
    // GPU window: the inset keys on the bool drawControlBar tests, so the lift and the bar never disagree within a paint.
    const QString gpu = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString draw = functionBody(gpu, QStringLiteral("void GpuDisplayWindow::drawLookLabel(int fbw, int fbh)"));
    ASSERT_TRUE(draw.contains(QStringLiteral("look_label::overlayRectAbove(")));
    ASSERT_TRUE(draw.contains(QStringLiteral("look_label::barInsetPixels(m_controlBar.shown(), fbh)")));
    ASSERT_FALSE(draw.contains(QStringLiteral("look_label::overlayRect(")));
    const QString drawBar = functionBody(gpu, QStringLiteral("void GpuDisplayWindow::drawControlBar(int fbw, int fbh)"));
    ASSERT_TRUE(drawBar.contains(QStringLiteral("if ( !m_controlBar.shown() ) return;")));

    // CPU viewport (and the GL widget viewport, which paints through paintLookLabel): both placements go through the one
    // helper, which lifts by the shown bar.
    const QString zoom = readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.cpp"));
    const QString place = functionBody(zoom, QStringLiteral("QRect GraphicsZoomView::lookLabelDeviceRect( const QSize &deviceSize, int fontPx ) const"));
    ASSERT_TRUE(place.contains(QStringLiteral("look_label::overlayRectAbove(")));
    // r2 (adversary r2 A1): the CPU lift reserves the rows the bar widget covers, from the view's height and the viewport's frame.
    ASSERT_TRUE(place.contains(QStringLiteral(
        "look_label::barWidgetInsetPixels( m_lookLabelBarShown, height(), viewport()->geometry(),\n"
        "                                                        viewport()->devicePixelRatioF(), deviceSize.height() );")));
    ASSERT_TRUE(place.contains(QStringLiteral(
        "return look_label::overlayRectAbove( deviceSize, m_lookLabelPixmap.size(), look_label::marginPixels( fontPx ), inset );")));
    ASSERT_FALSE(place.contains(QStringLiteral("look_label::barInsetPixels(")));
    const char *placers[] = { "QRect GraphicsZoomView::refreshLookLabelPixmap()", "void GraphicsZoomView::paintLookLabel(QPainter *painter)" };
    for ( const char *signature : placers )
    {
        const QString body = functionBody(zoom, QString::fromLatin1(signature));
        ASSERT_TRUE(body.contains(QStringLiteral("lookLabelDeviceRect( deviceSize, fontPx )")));
        ASSERT_FALSE(body.contains(QStringLiteral("look_label::overlayRect")));
    }
    ASSERT_EQ(1, int(zoom.count(QStringLiteral("look_label::overlayRectAbove("))));
    ASSERT_FALSE(zoom.contains(QStringLiteral("look_label::overlayRect(")));

    // A show or hide repaints once even while playing, and widens to the whole viewport while a frame paint is pending.
    const QString lift = functionBody(zoom, QStringLiteral("void GraphicsZoomView::setLookLabelBarShown(bool shown)"));
    ASSERT_TRUE(lift.contains(QStringLiteral("if( m_lookLabelBarShown == shown ) return;")));
    // The full argument list (fast-suites POLICY_MUTANT_SURVIVED on 8de2567a: each argument flipped survived a prefix pin).
    // repaintNow is named so a flip of it is caught by this pin (policy_callsite_mutation_smoke needs the parameter's name).
    ASSERT_EQ(1, int(lift.count(QStringLiteral("const bool repaintNow = true;"))));
    ASSERT_EQ(1, int(lift.count(QStringLiteral(
        "switch( playback_info_label::cpuLabelPaint( repaintNow, m_pixmapPendingSerial != m_pixmapPaintedSerial, dirty.isEmpty() ) )"))));
    ASSERT_EQ(1, int(lift.count(QStringLiteral("cpuLabelPaint("))));
    ASSERT_TRUE(lift.contains(QStringLiteral("case playback_info_label::CpuLabelPaint::LabelRects: viewport()->update( dirty ); break;")));
    ASSERT_TRUE(lift.contains(QStringLiteral("case playback_info_label::CpuLabelPaint::WholeViewport: viewport()->update(); break;")));
    const int oldRectAt = lift.indexOf(QStringLiteral("QRect dirty = m_lookLabelOwedRect.united( refreshLookLabelPixmap() );"));
    const int flipAt = lift.indexOf(QStringLiteral("m_lookLabelBarShown = shown;"));
    const int newRectAt = lift.indexOf(QStringLiteral("dirty = dirty.united( refreshLookLabelPixmap() );"));
    ASSERT_TRUE(oldRectAt >= 0 && flipAt > oldRectAt && newRectAt > flipAt);
    // Adversary r1 A2 (dc06eaa1): a cleared label stored without a paint leaves its old rect owed; the transition pays it rather
    // than returning on the empty text. With no label and nothing owed it paints nothing.
    ASSERT_TRUE(lift.contains(QStringLiteral("if( m_lookLabelText.isEmpty() && !m_lookLabelPaintOwed ) return;")));
    ASSERT_FALSE(lift.contains(QStringLiteral("if( m_lookLabelText.isEmpty() ) return;")));
    const QString header = readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.h"));
    ASSERT_TRUE(header.contains(QStringLiteral("void setLookLabelBarShown(bool shown);")));
    ASSERT_TRUE(header.contains(QStringLiteral("bool m_lookLabelBarShown = false;")));

    // MainWindow: the one function that shows or hides the bar tells the view, each right after its setBarShown.
    const QString main = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString setShown = functionBody(main, QStringLiteral("void MainWindow::fullscreenBarSetShown( bool shown )"));
    const int showAt = setShown.indexOf(QStringLiteral("m_fullscreenBarWidget->setBarShown( true, now );\n"
                                                       "        ui->graphicsView->setLookLabelBarShown( true );"));
    const int hideAt = setShown.indexOf(QStringLiteral("m_fullscreenBarWidget->setBarShown( false, now );\n"
                                                       "        ui->graphicsView->setLookLabelBarShown( false );"));
    ASSERT_TRUE(showAt > 0);
    ASSERT_TRUE(hideAt > showAt);
    ASSERT_EQ(2, int(main.count(QStringLiteral("ui->graphicsView->setLookLabelBarShown("))));
    ASSERT_EQ(2, int(main.count(QStringLiteral("m_fullscreenBarWidget->setBarShown("))));
}

TEST(LookLabelPolicy, HideSettingDefaultsToShownAndPersists)
{
    ASSERT_EQ(std::string("Playback/ShowLookLabelInFullscreen"),
              std::string(look_label::Settings::kKeyShowInFullscreen()));
    ASSERT_TRUE(look_label::Settings::kDefaultShowInFullscreen());

    std::unique_ptr<QSettings> store = automation_settings::openAppSettings();
    const QVariant saved = store->value(look_label::Settings::kKeyShowInFullscreen());
    store->remove(look_label::Settings::kKeyShowInFullscreen());
    store->sync();

    ASSERT_TRUE(look_label::showInFullscreenFromSettings());
    look_label::showInFullscreenWriteToSettings(false);
    ASSERT_FALSE(automation_settings::openAppSettings()->value(
        look_label::Settings::kKeyShowInFullscreen(), true).toBool());
    ASSERT_FALSE(look_label::showInFullscreenFromSettings());
    look_label::showInFullscreenWriteToSettings(true);
    ASSERT_TRUE(look_label::showInFullscreenFromSettings());

    if ( saved.isValid() ) store->setValue(look_label::Settings::kKeyShowInFullscreen(), saved);
    else store->remove(look_label::Settings::kKeyShowInFullscreen());
    store->sync();
}

// LOOK-LABEL-FONT-SETTINGS-1 (owner ask 2026-10-16): Small 0.75x / Medium 1x / Large 1.5x of the 1/54 surface height,
// scaled first and then clamped to the same 14..64 px. Medium is today's formula bit for bit (h * 1.0 is exact).
// Edge values, by hand (qRound rounds a positive .5 up):
//   1080: Small 1080*0.75/54 = 810/54 = 15;  Medium 1080/54 = 20;  Large 1620/54 = 30.
//   2160: Small 1620/54 = 30;  Medium 2160/54 = 40;  Large 3240/54 = 60.
//   200:  Small 150/54 = 2.78 -> 3; Medium 3.70 -> 4; Large 300/54 = 5.56 -> 6; all clamp up to 14.
//   Small 1043: 782.25/54 = 14.486 -> 14.   Small 1044: 783/54 = 14.5 exactly (783 = 14.5*54) -> 15.
//   Large 2304: 3456/54 = 64 exactly -> 64 unclamped.   Large 2322: 3483/54 = 64.5 -> 65 -> clamped 64.
//   Large 4320: 6480/54 = 120 -> 64.   Medium 4320: 80 -> 64.   Small 8000: 6000/54 = 111.1 -> 64.
TEST(LookLabelPolicy, SizePresetScalesThenClamps)
{
    using look_label::SizePreset;
    int mediumMismatches = 0, orderMismatches = 0, firstBad = 0;
    for ( int h = -10; h <= 20000; ++h )
    {
        const int today = qBound(14, qRound(h / 54.0), 64);
        const int smallPx = look_label::fontPixels(h, SizePreset::Small);
        const int mediumPx = look_label::fontPixels(h, SizePreset::Medium);
        const int largePx = look_label::fontPixels(h, SizePreset::Large);
        if ( mediumPx != today || look_label::fontPixels(h) != today ) { if ( !mediumMismatches++ ) firstBad = h; }
        if ( !( smallPx <= mediumPx && mediumPx <= largePx ) ) { if ( !orderMismatches++ ) firstBad = h; }
    }
    ASSERT_EQ(0, firstBad);   // names the first bad height (0 is also "none"; the counts below catch h = 0)
    ASSERT_EQ(0, mediumMismatches);
    ASSERT_EQ(0, orderMismatches);

    ASSERT_NEAR(0.75, look_label::sizePresetScale(SizePreset::Small), 0.0);
    ASSERT_NEAR(1.0, look_label::sizePresetScale(SizePreset::Medium), 0.0);
    ASSERT_NEAR(1.5, look_label::sizePresetScale(SizePreset::Large), 0.0);

    ASSERT_EQ(15, look_label::fontPixels(1080, SizePreset::Small));
    ASSERT_EQ(20, look_label::fontPixels(1080, SizePreset::Medium));
    ASSERT_EQ(30, look_label::fontPixels(1080, SizePreset::Large));
    ASSERT_EQ(30, look_label::fontPixels(2160, SizePreset::Small));
    ASSERT_EQ(40, look_label::fontPixels(2160, SizePreset::Medium));
    ASSERT_EQ(60, look_label::fontPixels(2160, SizePreset::Large));

    ASSERT_EQ(14, look_label::fontPixels(200, SizePreset::Small));
    ASSERT_EQ(14, look_label::fontPixels(200, SizePreset::Medium));
    ASSERT_EQ(14, look_label::fontPixels(200, SizePreset::Large));
    ASSERT_EQ(14, look_label::fontPixels(1043, SizePreset::Small));
    ASSERT_EQ(15, look_label::fontPixels(1044, SizePreset::Small));

    ASSERT_EQ(64, look_label::fontPixels(2304, SizePreset::Large));
    ASSERT_EQ(64, look_label::fontPixels(2322, SizePreset::Large));
    ASSERT_EQ(64, look_label::fontPixels(4320, SizePreset::Large));
    ASSERT_EQ(64, look_label::fontPixels(4320, SizePreset::Medium));
    ASSERT_EQ(64, look_label::fontPixels(8000, SizePreset::Small));
    // Just under the top: Large 2268 is 3402/54 = 63 exactly.
    ASSERT_EQ(63, look_label::fontPixels(2268, SizePreset::Large));

    // The process-wide preset the surfaces read starts at Medium (the default for existing users).
    ASSERT_TRUE(look_label::activeSizePreset() == SizePreset::Medium);
    look_label::setActiveSizePreset(SizePreset::Large);
    ASSERT_TRUE(look_label::activeSizePreset() == SizePreset::Large);
    look_label::setActiveSizePreset(SizePreset::Medium);
    ASSERT_TRUE(look_label::activeSizePreset() == SizePreset::Medium);
}

TEST(LookLabelPolicy, LabelSizeSettingDefaultsToMediumAndPersists)
{
    using look_label::SizePreset;
    ASSERT_EQ(std::string("Playback/LookLabelSize"), std::string(look_label::Settings::kKeyLabelSize()));
    ASSERT_TRUE(look_label::Settings::kDefaultLabelSize() == SizePreset::Medium);

    ASSERT_EQ(std::string("small"), std::string(look_label::sizePresetToken(SizePreset::Small)));
    ASSERT_EQ(std::string("medium"), std::string(look_label::sizePresetToken(SizePreset::Medium)));
    ASSERT_EQ(std::string("large"), std::string(look_label::sizePresetToken(SizePreset::Large)));
    ASSERT_EQ(0, look_label::sizePresetFromToken(QStringLiteral(" SMALL ")));
    ASSERT_EQ(1, look_label::sizePresetFromToken(QStringLiteral("Medium")));
    ASSERT_EQ(2, look_label::sizePresetFromToken(QStringLiteral("large")));
    ASSERT_EQ(-1, look_label::sizePresetFromToken(QStringLiteral("huge")));
    ASSERT_EQ(-1, look_label::sizePresetFromToken(QString()));
    ASSERT_TRUE(look_label::sizePresetResolve(-1) == SizePreset::Medium);
    ASSERT_TRUE(look_label::sizePresetResolve(3) == SizePreset::Medium);
    ASSERT_TRUE(look_label::sizePresetResolve(0) == SizePreset::Small);
    ASSERT_TRUE(look_label::sizePresetResolve(2) == SizePreset::Large);

    const QString key = QString::fromLatin1(look_label::Settings::kKeyLabelSize());
    std::unique_ptr<QSettings> store = automation_settings::openAppSettings();
    const QVariant saved = store->value(key);
    store->remove(key);
    store->sync();

    ASSERT_TRUE(look_label::labelSizeFromSettings() == SizePreset::Medium);   // absent
    look_label::labelSizeWriteToSettings(SizePreset::Large);
    ASSERT_TRUE(look_label::labelSizeFromSettings() == SizePreset::Large);
    ASSERT_EQ(std::string("large"), automation_settings::openAppSettings()->value(key).toString().toStdString());

    auto readAfterWriting = [&key]( const QVariant &raw ) {
        std::unique_ptr<QSettings> s = automation_settings::openAppSettings();
        s->setValue(key, raw);
        s->sync();
        return look_label::labelSizeFromSettings();
    };
    ASSERT_TRUE(readAfterWriting(QStringLiteral(" SMALL ")) == SizePreset::Small);
    ASSERT_TRUE(readAfterWriting(QStringLiteral("huge")) == SizePreset::Medium);
    ASSERT_TRUE(readAfterWriting(QVariant(2)) == SizePreset::Medium);
    ASSERT_TRUE(readAfterWriting(QStringList{ QStringLiteral("large"), QStringLiteral("small") }) == SizePreset::Medium);

    if ( saved.isValid() ) store->setValue(key, saved);
    else store->remove(key);
    store->sync();
}

// LOOK-LABEL-FONT-SETTINGS-1 adversary r1 A1 (68b936d9): LookLabelPolicy.h is included by MainWindow, both surfaces and the
// tests, and the Intel macOS release builds with Qt 5 (.github/workflows/macOS-Intel.yml QTDIR qt@5). QVariant::typeId() is
// Qt 6 only, so the settings reader must use userType(), which both majors have (PlaybackConformPolicy.h does the same).
TEST(LookLabelPolicy, A1LabelSizeReaderCompilesOnQt5)
{
    const QString policy = readRepoFile(QStringLiteral("platform/qt/LookLabelPolicy.h"));
    ASSERT_FALSE(policy.contains(QStringLiteral(".typeId()")));
    const QString reader = functionBody(policy, QStringLiteral("inline SizePreset labelSizeFromSettings()"));
    ASSERT_TRUE(reader.contains(QStringLiteral("value.userType() != QMetaType::QString")));
}

TEST(LookLabelWiring, SizePresetReachesBothSurfacesAndTheMenu)
{
    const QString zoom = readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.cpp"));
    const QString gpu = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QRegularExpression oneArg(QStringLiteral("look_label::fontPixels\\(\\s*[^,()]*(\\([^()]*\\))?[^,()]*\\)"));
    for ( const QString *src : { &zoom, &gpu } )
    {
        ASSERT_TRUE(src->contains(QStringLiteral("look_label::activeSizePreset()")));
        ASSERT_FALSE(oneArg.match(*src).hasMatch());   // no one-argument fontPixels call is left on a surface
    }
    ASSERT_EQ(2, zoom.count(QStringLiteral("look_label::fontPixels( deviceSize.height(), look_label::activeSizePreset() )")));
    ASSERT_EQ(1, gpu.count(QStringLiteral("look_label::fontPixels(fbh, look_label::activeSizePreset())")));
    // The GPU surface's on-demand repaint: only from the menu action, only with a label to draw.
    const QString repaint = functionBody(gpu, QStringLiteral("void GpuDisplayWindow::requestLookLabelRepaintIfActive()"));
    ASSERT_TRUE(repaint.contains(QStringLiteral("QThread::currentThread() != win->thread()")));
    ASSERT_TRUE(repaint.contains(QStringLiteral("win->m_lookLabelText.isEmpty()")));

    const QString overlay = readRepoFile(QStringLiteral("platform/qt/LookLabelOverlay.cpp"));
    const QString font = functionBody(overlay, QStringLiteral("QFont lookLabelFont( int fontPx )"));
    const int ifWin = font.indexOf(QStringLiteral("#ifdef Q_OS_WIN"));
    const int segoe = font.indexOf(QStringLiteral("QStringLiteral( \"Segoe UI\" )"));
    const int orElse = font.indexOf(QStringLiteral("#else"));
    const int system = font.indexOf(QStringLiteral("QFontDatabase::systemFont( QFontDatabase::GeneralFont )"));
    const int endIf = font.indexOf(QStringLiteral("#endif"));
    ASSERT_TRUE(ifWin >= 0 && ifWin < segoe && segoe < orElse && orElse < system && system < endIf);
    ASSERT_TRUE(font.contains(QStringLiteral("font.setWeight( QFont::DemiBold );")));
    ASSERT_TRUE(functionBody(overlay, QStringLiteral("QImage renderLookLabelOverlayImage( const QString &text, int fontPx )"))
                    .contains(QStringLiteral("const QFont font = lookLabelFont( fontPx );")));

    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString settingsRead = mw.mid(mw.indexOf(QStringLiteral("m_lookLabelShowInFullscreen = look_label::showInFullscreenFromSettings();")), 3000);
    ASSERT_TRUE(settingsRead.contains(QStringLiteral("look_label::setActiveSizePreset( look_label::labelSizeFromSettings() );")));
    ASSERT_TRUE(settingsRead.contains(QStringLiteral("\"menuFullscreenLabelSize\"")));
    // The menu: built after Fullscreen Info, its actions connected via triggered, so a settings-load setChecked never writes.
    const int infoMenu = mw.indexOf(QStringLiteral("infoMenu->setObjectName( QStringLiteral( \"menuFullscreenInfo\" ) );"));
    const int sizeMenu = mw.indexOf(QStringLiteral("sizeMenu->setObjectName( QStringLiteral( \"menuFullscreenLabelSize\" ) );"));
    ASSERT_TRUE(infoMenu >= 0 && sizeMenu > infoMenu);
    const int sizeMenuEnd = mw.indexOf(QStringLiteral("ui->menuPlayback->addMenu( sizeMenu );"), sizeMenu);
    ASSERT_TRUE(sizeMenuEnd > sizeMenu);
    const QString menuBlock = mw.mid(sizeMenu, sizeMenuEnd - sizeMenu);
    ASSERT_TRUE(menuBlock.contains(QStringLiteral("connect( action, &QAction::triggered, this,")));
    ASSERT_FALSE(menuBlock.contains(QStringLiteral("&QAction::toggled")));
    ASSERT_TRUE(menuBlock.contains(QStringLiteral("setExclusive( true )")));
    const QString handler = functionBody(mw, QStringLiteral("void MainWindow::setLookLabelSizePreset( look_label::SizePreset preset )"));
    ASSERT_TRUE(handler.contains(QStringLiteral("look_label::setActiveSizePreset( preset );")));
    ASSERT_TRUE(handler.contains(QStringLiteral("look_label::labelSizeWriteToSettings( preset );")));
    ASSERT_TRUE(handler.contains(QStringLiteral("GpuDisplayWindow::requestLookLabelRepaintIfActive();")));
    ASSERT_TRUE(handler.contains(QStringLiteral("ui->graphicsView->viewport()->update();")));
    ASSERT_EQ(1, mw.count(QStringLiteral("GpuDisplayWindow::requestLookLabelRepaintIfActive()")));   // the menu action only

    ASSERT_FALSE(readRepoFile(QStringLiteral("platform/qt/MainWindow.ui")).contains(QStringLiteral("LookLabelSize")));
}

TEST(LookLabelWiring, LabelReadsTheGradesStateAndUpdatesOnEveryChange)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString update = functionBody(mw, QStringLiteral("void MainWindow::updateLookLabel( void )"));
    // One source of truth: the switch of the receipt that owns the loaded clip, the checkbox and the flavor the grade uses.
    ASSERT_TRUE(update.contains(QStringLiteral("owner->lookAssistEnabled()")));
    ASSERT_TRUE(update.contains(QStringLiteral("ui->checkBoxLookAssistEnable->isChecked()")));
    ASSERT_TRUE(update.contains(QStringLiteral("lookAssistFlavorName( currentLookAssistFlavor() )")));
    // Once per change: nothing is pushed when neither the text nor the fullscreen state changed.
    ASSERT_TRUE(update.contains(QStringLiteral(
        "if( text == m_lookLabelText && fullscreenShown == m_lookLabelFullscreenShown ) return;")));
    // LOOK-LABEL-PLAYBACK-INFO-1: the corner push is factored into pushLookLabelOverlay (look line + info lines), which the
    // change path calls once.
    ASSERT_TRUE(update.contains(QStringLiteral("pushLookLabelOverlay();")));
    const QString push = functionBody(mw, QStringLiteral("void MainWindow::pushLookLabelOverlay( void )"));
    ASSERT_TRUE(push.contains(QStringLiteral("GpuDisplayWindow::setLookLabelIfActive( m_lookLabelOverlayText, repaintNow )")));
    ASSERT_TRUE(push.contains(QStringLiteral("ui->graphicsView->setLookLabel(")));
    ASSERT_TRUE(update.contains(QStringLiteral("m_pLookLabelStatus->setText( text )")));

    // Every change path re-derives it: flavor, the switch (click and programmatic), fullscreen, the setting,
    // a receipt's values, and the smoke's forced-off look.
    const char *callers[] = {
        "void MainWindow::on_comboBoxLookAssistFlavor_currentIndexChanged( int )",
        "void MainWindow::on_checkBoxLookAssistEnable_clicked( bool checked )",
        "void MainWindow::on_actionFullscreen_triggered( bool checked )",
        "void MainWindow::on_actionShowLookLabelInFullscreen_triggered()",
    };
    for ( const char *caller : callers )
    {
        ASSERT_TRUE(functionBody(mw, QString::fromLatin1(caller)).contains(QStringLiteral("updateLookLabel();")));
    }
    ASSERT_TRUE(mw.contains(QStringLiteral(
        "connect( ui->checkBoxLookAssistEnable, &QCheckBox::toggled, this, [this]( bool ) { updateLookLabel(); } );")));
    ASSERT_TRUE(mw.contains(QStringLiteral("updateLookLabel();   // both signals were blocked above")));
    // The setting is the persisted one, read where the other playback settings are read.
    ASSERT_TRUE(mw.contains(QStringLiteral("m_lookLabelShowInFullscreen = look_label::showInFullscreenFromSettings();")));
    ASSERT_TRUE(mw.contains(QStringLiteral("look_label::showInFullscreenWriteToSettings( m_lookLabelShowInFullscreen );")));
}

TEST(LookLabelWiring, ReceiptLineReportsTheTextTheSurfaceDrew)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_TRUE(mw.contains(QStringLiteral("gui_smoke.look_label shown=\\\"%1\\\" expected=\\\"%2\\\" surface=%3")));
    ASSERT_TRUE(mw.contains(QStringLiteral("shown = GpuDisplayWindow::lookLabelDrawnTextIfActive();")));
    ASSERT_TRUE(mw.contains(QStringLiteral("shown = ui->graphicsView->lookLabelDrawnText();")));

    // The GPU window draws the label after the frame and before the capture readback (captures show it), and
    // records what it drew; the CPU viewport blits its cached pixmap in drawForeground.
    const QString win = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const int drawAt = win.indexOf(QStringLiteral("    drawLookLabel(fbw, fbh);"));
    const int readbackAt = win.indexOf(QStringLiteral("    if ( m_captureReadbackRequested )\n    {\n        if ( fbw <= 0"));
    ASSERT_TRUE(drawAt >= 0 && readbackAt > drawAt);
    ASSERT_TRUE(win.contains(QStringLiteral("m_lookLabelDrawnText = m_lookLabelText;")));
    const QString view = readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.cpp"));
    ASSERT_TRUE(view.contains(QStringLiteral("void GraphicsZoomView::drawForeground(QPainter *painter, const QRectF &rect)")));
    ASSERT_TRUE(view.contains(QStringLiteral("m_lookLabelDrawnText = m_lookLabelText;")));
}

TEST(LookLabelWiring, TheLabelNeverTouchesTheGrade)
{
    // The grade's inputs are untouched by the label: updateLookLabel never writes the receipt or the Look Assist UI.
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString update = functionBody(mw, QStringLiteral("void MainWindow::updateLookLabel( void )"));
    ASSERT_FALSE(update.contains(QStringLiteral("->setLookAssist")));
    ASSERT_FALSE(update.contains(QStringLiteral("->setChecked(")));
    ASSERT_FALSE(update.contains(QStringLiteral("setCurrentIndex(")));
    ASSERT_FALSE(update.contains(QStringLiteral("previewProcessing")));
}

// r11 (adversary r10 A1 on 0b840efd): a paste onto the active row (or any setSliders of the active receipt) puts the
// baseline back, so the label reads "Look: Baseline", not the flavor that landed before -- until an analysis lands.
// r10 (sol + fable + key3 r9 on 2b748fa3): the mark used to be a MainWindow member (m_lookLabelBaselineReceipt) set only
// when the de-dupe marker named the receipt and cleared only at begin(), so it outlived the event that made it true. It
// is now the outcome's own (LookAssistFlavorOutcome::baselineRestored), keyed by the outcome's receipt identity, and
// landed() forgets it in the same step it records the outcome -- one place for all five landing sites.
TEST(LookLabelWiring, ABaselineRestoredWithoutARegradeIsLabelledBaseline)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString body = functionBody(mw, QStringLiteral("void MainWindow::setSliders(ReceiptSettings *receipt, bool paste)"));
    ASSERT_FALSE(body.isEmpty());
    const int restore = body.indexOf(QStringLiteral("restoreLookAssistBaseline( receipt );"));
    // r13 (adversary r12 A1 on 6d722d33): the fresh-capture branch (Reset Receipt: baseline invalid) is marked the same way.
    const int capture = body.indexOf(QStringLiteral("captureLookAssistBaseline( receipt );"));
    // Pin update (r14, sol r13 B1 on cc76ab62; was "baselineRestoredUngraded = receipt == activeReceiptAtLoad;"): the mark keys
    // on the restored receipt being the applied one, never the active row (LookLabelPolicy.B1r14... pins the behaviour).
    const int markRead = body.indexOf(QStringLiteral(
        "baselineRestoredUngraded = look_label::restoreMarksBaseline( receipt, m_lookLabelAppliedReceipt, activeReceiptAtLoad );"));
    ASSERT_FALSE(body.contains(QStringLiteral("baselineRestoredUngraded = receipt == activeReceiptAtLoad;")));
    ASSERT_EQ(1, mw.count(QStringLiteral("look_label::restoreMarksBaseline(")));
    const int marked = body.indexOf(QStringLiteral("if( baselineRestoredUngraded ) m_lookAssistFlavorOutcome.baselineRestored( receipt );"));
    const int apply = body.indexOf(QStringLiteral("&& !m_lookAssistApplied.isApplied( receipt ) )"));
    const int relabelAt = body.indexOf(QStringLiteral("if( baselineRestoredUngraded )\n"));
    const int relabel = body.indexOf(QStringLiteral("updateLookLabel();"), relabelAt);
    printf("[LL10] setSliders: restore=%d capture=%d markRead=%d marked=%d apply=%d relabelAt=%d relabel=%d\n",
           restore, capture, markRead, marked, apply, relabelAt, relabel);
    ASSERT_TRUE(restore >= 0);
    ASSERT_TRUE(capture > restore);
    ASSERT_TRUE(markRead > capture);    // after both branches: restored OR captured
    ASSERT_TRUE(marked > markRead);
    ASSERT_TRUE(apply > marked);        // marked BEFORE the apply block, so a grade applied there lands and is named
    ASSERT_TRUE(relabelAt > apply);
    ASSERT_TRUE(relabel > relabelAt);
    ASSERT_EQ(1, body.count(QStringLiteral("m_lookAssistFlavorOutcome.baselineRestored(")));
    // key3 r9 B1: the mark never reads the de-dupe marker (it may name another clip whose analysis skipped before begin()).
    ASSERT_FALSE(body.contains(QStringLiteral("baselineRestoredUngraded = m_lookAssistApplied.isApplied(")));
    // r12 (adversary r11 A1 on 4337dad4): LABEL ONLY -- setSliders never alters the reported outcome, which setReceipt
    // saves as the receipt's flavor ("classic" after a fallback must stay "classic").
    ASSERT_FALSE(body.contains(QStringLiteral("m_lookAssistFlavorOutcome.clear();")));
    // Pin count update (r11, key3 r10 L-07; was 1): setSliders and the Look Assist toggle-ON restore/capture
    // (LookLabelWiring.L07ToggleOnRestoreIsLabelledBaseline pins the second).
    ASSERT_EQ(2, mw.count(QStringLiteral("m_lookAssistFlavorOutcome.baselineRestored(")));
    // Pin count update (was ASSERT_EQ(2, count("m_lookLabelBaselineReceipt = "))): the member and both of its writes (the
    // setSliders mark and the begin() reset) are gone; the mark lives in the outcome, so no landing site can forget it.
    ASSERT_EQ(0, mw.count(QStringLiteral("m_lookLabelBaselineReceipt")));
    ASSERT_EQ(0, readRepoFile(QStringLiteral("platform/qt/MainWindow.h")).count(QStringLiteral("m_lookLabelBaselineReceipt")));
    // updateLookLabel passes the receipt that owns the loaded clip through (r12, adversary r11 A1); shownText reads the mark.
    const QString update = functionBody(mw, QStringLiteral("void MainWindow::updateLookLabel( void )"));
    ASSERT_TRUE(update.contains(QStringLiteral("const void *lookReceipt = lookOn ? look_label::outcomeKey( m_lookLabelAppliedReceipt, owner ) : nullptr;")));
    const QString policy = readRepoFile(QStringLiteral("platform/qt/LookLabelPolicy.h"));
    ASSERT_TRUE(functionBody(policy, QStringLiteral("inline QString shownText("))
                    .contains(QStringLiteral("if( outcome.showsBaseline( receipt ) ) return QStringLiteral( \"Look: Baseline\" );")));
    // The policy: the mark reads Baseline for its receipt only, and the receipt value (what setReceipt saves) is unchanged.
    lookassist::LookAssistFlavorOutcome outcome;
    int receipt = 0, other = 0;
    const QString cinematic = QStringLiteral("cinematic");
    outcome.landed(&receipt, cinematic, true);
    outcome.baselineRestored(&receipt);
    ASSERT_EQ(std::string("Look: Baseline"), look_label::shownText(true, outcome, &receipt, cinematic).toStdString());
    ASSERT_EQ(std::string("classic"), outcome.receiptValue(&receipt, cinematic).toStdString());
    ASSERT_TRUE(outcome.fellBack(&receipt));
    outcome.landed(&receipt, cinematic, false);
    outcome.baselineRestored(&receipt);
    ASSERT_EQ(std::string("Look: Baseline"), look_label::shownText(true, outcome, &receipt, cinematic).toStdString());
    ASSERT_EQ(std::string("cinematic"), outcome.receiptValue(&receipt, cinematic).toStdString());
    ASSERT_FALSE(outcome.showsBaseline(&other));
    ASSERT_FALSE(outcome.showsBaseline(nullptr));
    ASSERT_EQ(std::string("Look: Off"), look_label::shownText(false, outcome, &receipt, cinematic).toStdString());
}

// r10 (a) -- catalogue L-05, sol + fable r9 on 2b748fa3. MLVAPP_LOOK_ASSIST_ASYNC=1: the analysis on R is dispatched
// (begin()), a paste or Reset Receipt onto R restores its baseline (setSliders marks R), then the queued result lands
// applied. RED on 2b748fa3: the mark was cleared only at begin(), which ran BEFORE the paste, so the landing kept
// "Look: Baseline" over the applied Cinematic grade.
TEST(LookLabelPolicy, R10AMarkThenAsyncLandingNamesTheLandedFlavor)
{
    int r = 0;
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    const auto shown = [&]() { return look_label::shownText(true, outcome, &r, cinematic).toStdString(); };
    outcome.begin();                 // async dispatch on R (applyLookAssistToReceipt -> begin(); worker detached)
    ASSERT_EQ(std::string("Look: Baseline"), shown());
    outcome.baselineRestored(&r);    // paste / Reset Receipt onto R while the worker is in flight
    ASSERT_EQ(std::string("Look: Baseline"), shown());
    outcome.landed(&r, cinematic, false);   // the queued result applies Cinematic and lands (MainWindow.cpp async applied)
    ASSERT_EQ(std::string("Look: Cinematic"), shown());
    ASSERT_FALSE(outcome.showsBaseline(&r));
    // The sync route the same: the mark, then a landing in the same call.
    lookassist::LookAssistFlavorOutcome sync;
    sync.landed(&r, cinematic, false);
    sync.baselineRestored(&r);
    ASSERT_EQ(std::string("Look: Baseline"), look_label::shownText(true, sync, &r, cinematic).toStdString());
    sync.begin();                    // a re-grade starts: the baseline is still on screen until it lands (key3 H1)
    ASSERT_EQ(std::string("Look: Baseline"), look_label::shownText(true, sync, &r, cinematic).toStdString());
    sync.landed(&r, cinematic, false);
    ASSERT_EQ(std::string("Look: Cinematic"), look_label::shownText(true, sync, &r, cinematic).toStdString());
}

// r10 (b) -- catalogue L-05 sibling: the async safety-fallback landings (fail-closed and post-measure) after the same
// paste keep their suffix. RED on 2b748fa3: the surviving mark read the fallback as "Look: Baseline".
TEST(LookLabelPolicy, R10BFallbackLandingAfterAMarkKeepsItsSuffix)
{
    int r = 0;
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    outcome.begin();
    outcome.baselineRestored(&r);
    outcome.landed(&r, cinematic, true);
    ASSERT_EQ(std::string("Look: Baseline (fallback)"), look_label::shownText(true, outcome, &r, cinematic).toStdString());
    ASSERT_EQ(std::string("classic"), outcome.receiptValue(&r, cinematic).toStdString());
    // clear() (Look Assist off / flavor change) forgets the mark too.
    outcome.baselineRestored(&r);
    outcome.clear();
    ASSERT_FALSE(outcome.showsBaseline(&r));
}

// r10 (c) -- catalogue L-06, key3 r9 B1 on 2b748fa3 (shipped default SYNC route). A lands Cinematic; Y's apply skips
// before begin() (empty_stats: black / lens-cap clip) but Y is marked applied, so the de-dupe marker moves to Y while
// the outcome stays on A. setSliders(A) restores A's baseline. RED on 2b748fa3: the mark was set only when
// isApplied(A) -- false here -- so the label read "Look: Cinematic" over A's ungraded baseline.
TEST(LookLabelPolicy, R10CSkippedAnalysisOnAnotherClipNeverLeavesAFlavorOverARestoredBaseline)
{
    int a = 0, y = 0;
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    lookassist::LookAssistAppliedMarker applied;
    const auto shownFor = [&](const void *receipt) { return look_label::shownText(true, outcome, receipt, cinematic).toStdString(); };

    outcome.landed(&a, cinematic, false);   // open A: its frame-ready analysis lands
    applied.markApplied(&a);
    ASSERT_EQ(std::string("Look: Cinematic"), shownFor(&a));
    outcome.baselineRestored(&y);           // select Y: setSliders(Y) restores Y's baseline
    applied.markApplied(&y);                // Y's apply skipped before begin() (no outcome change), Y still marked applied
    ASSERT_EQ(std::string("Look: Baseline"), shownFor(&y));
    // Back to A: the de-dupe marker no longer names A -- the old rule (mark iff isApplied) would not mark, and the label
    // would read the stale landing:
    ASSERT_FALSE(applied.isApplied(&a));
    ASSERT_EQ(std::string("Look: Cinematic"), shownFor(&a));   // what 2b748fa3 showed over the restored baseline
    outcome.baselineRestored(&a);           // the r10 rule: setSliders(A) restores A's baseline -> marked, whatever the marker says
    ASSERT_EQ(std::string("Look: Baseline"), shownFor(&a));
    ASSERT_TRUE(shownFor(&a).find("Cinematic") == std::string::npos);
    // A's deferred re-grade (not deduped: the marker names Y) lands: named again.
    outcome.begin();
    ASSERT_EQ(std::string("Look: Baseline"), shownFor(&a));
    outcome.landed(&a, cinematic, false);
    ASSERT_EQ(std::string("Look: Cinematic"), shownFor(&a));
}

// r10: every landing goes through LookAssistFlavorOutcome::landed, which forgets the mark in the same step -- pinned in
// the header so a landing cannot record an outcome and leave the mark (the r9 class).
TEST(LookLabelWiring, R10EveryLandingForgetsTheBaselineMarkInTheSameStep)
{
    const QString fullHeader = readRepoFile(QStringLiteral("src/batch/LookAssistAnalysis.h"));
    // Only the outcome class (LookAssistAppliedMarker above it has its own clear()).
    const int classAt = fullHeader.indexOf(QStringLiteral("class LookAssistFlavorOutcome\n"));
    ASSERT_TRUE(classAt >= 0);
    const QString header = fullHeader.mid(classAt, fullHeader.indexOf(QStringLiteral("\n};"), classAt) - classAt);
    const QString landed = functionBody(header, QStringLiteral("    void landed( const void *receipt, const QString &flavorName, bool safetyFallback )"));
    // functionBody stops at a column-0 brace; the method's own closing brace is indented, so bound it explicitly.
    const QString landedBody = landed.left(landed.indexOf(QStringLiteral("\n    }")));
    ASSERT_TRUE(landedBody.contains(QStringLiteral("m_receipt = receipt;")));
    ASSERT_TRUE(landedBody.contains(QStringLiteral("m_baselineShownReceipt = nullptr;")));
    const int clearAt = header.indexOf(QStringLiteral("    void clear() {"));
    ASSERT_TRUE(clearAt >= 0);
    ASSERT_TRUE(header.mid(clearAt, header.indexOf(QLatin1Char('\n'), clearAt) - clearAt)
                    .contains(QStringLiteral("m_baselineShownReceipt = nullptr;")));
    const int beginAt = header.indexOf(QStringLiteral("    void begin()"));
    ASSERT_TRUE(beginAt >= 0);
    const QString beginBody = header.mid(beginAt, header.indexOf(QStringLiteral("\n    }"), beginAt) - beginAt);
    ASSERT_FALSE(beginBody.contains(QStringLiteral("m_baselineShownReceipt")));   // begin() keeps it: baseline still on screen
    // Six landing sites in the window, each through landed() (L04 pin counts them); none writes the mark itself.
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    ASSERT_EQ(6, mw.count(QStringLiteral("m_lookAssistFlavorOutcome.landed(")));
    ASSERT_EQ(0, mw.count(QStringLiteral("m_baselineShownReceipt")));
}

// r11 -- catalogue L-07, key3 r10 on e5109212. A lands Cinematic; Look Assist is turned off through setSliders (a
// default-mask paste of a Look-Assist-off receipt, or Reset Receipt to an off default), which restores the baseline but
// never clears the outcome; ticking Look Assist on restores/captures the baseline again and the frame-ready step
// dedup_skips (the marker still names A), so nothing lands. The toggle-ON step is modelled from the handler's source:
// it marks only if the handler does. RED on e5109212 ("Look: Cinematic" over the ungraded baseline).
TEST(LookLabelPolicy, L07ToggleOnAfterASetSlidersOffNeverNamesTheStaleFlavor)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString handler = functionBody(mw, QStringLiteral("void MainWindow::on_checkBoxLookAssistEnable_clicked( bool checked )"));
    const int onBranch = handler.indexOf(QStringLiteral("if( checked )"));
    ASSERT_TRUE(onBranch >= 0);
    const QString onSync = handler.mid(onBranch, handler.indexOf(QStringLiteral("auto applyAfterBaselineFrame ="), onBranch) - onBranch);
    const bool toggleOnMarks = onSync.contains(QStringLiteral("m_lookAssistFlavorOutcome.baselineRestored( ACTIVE_RECEIPT );"));

    int a = 0;
    const QString cinematic = QStringLiteral("cinematic");
    lookassist::LookAssistFlavorOutcome outcome;
    lookassist::LookAssistAppliedMarker applied;
    outcome.landed(&a, cinematic, false);   // open A: Cinematic lands
    applied.markApplied(&a);
    ASSERT_EQ(std::string("Look: Cinematic"), look_label::shownText(true, outcome, &a, cinematic).toStdString());
    // Paste B (Look Assist off) onto A: setSliders' off branch restores the baseline, no mark, no clear.
    ASSERT_EQ(std::string("Look: Off"), look_label::shownText(false, outcome, &a, cinematic).toStdString());
    // Tick Look Assist on: the handler restores/captures the baseline (and marks, from r11).
    if ( toggleOnMarks ) outcome.baselineRestored(&a);
    // The frame-ready step: isApplied(A) -> dedup_skip, nothing lands.
    ASSERT_TRUE(applied.isApplied(&a));
    const std::string shown = look_label::shownText(true, outcome, &a, cinematic).toStdString();
    printf("[L07] toggleOnMarks=%d shown=%s\n", toggleOnMarks ? 1 : 0, shown.c_str());
    ASSERT_EQ(std::string("Look: Baseline"), shown);
    ASSERT_TRUE(shown.find("Cinematic") == std::string::npos);
    // The receipt value setReceipt saves is unchanged (label only).
    ASSERT_EQ(std::string("cinematic"), outcome.receiptValue(&a, cinematic).toStdString());
}

// r11 -- L-07 wiring pin: the toggle-ON branch marks the active receipt AFTER its restore/capture and relabels, BEFORE
// setReceipt and the frame-ready re-grade (whose landing forgets the mark).
TEST(LookLabelWiring, L07ToggleOnRestoreIsLabelledBaseline)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString handler = functionBody(mw, QStringLiteral("void MainWindow::on_checkBoxLookAssistEnable_clicked( bool checked )"));
    ASSERT_FALSE(handler.isEmpty());
    const int onBranch = handler.indexOf(QStringLiteral("if( checked )"));
    const int restore = handler.indexOf(QStringLiteral("restoreLookAssistBaseline( ACTIVE_RECEIPT );"), onBranch);
    const int capture = handler.indexOf(QStringLiteral("captureLookAssistBaseline( ACTIVE_RECEIPT );"), onBranch);
    const int marked = handler.indexOf(QStringLiteral("m_lookAssistFlavorOutcome.baselineRestored( ACTIVE_RECEIPT );"), onBranch);
    const int relabel = handler.indexOf(QStringLiteral("updateLookLabel();"), marked);
    const int save = handler.indexOf(QStringLiteral("setReceipt( ACTIVE_RECEIPT );"), onBranch);
    const int frameReady = handler.indexOf(QStringLiteral("auto applyAfterBaselineFrame ="), onBranch);
    printf("[L07W] onBranch=%d restore=%d capture=%d marked=%d relabel=%d save=%d frameReady=%d\n",
           onBranch, restore, capture, marked, relabel, save, frameReady);
    ASSERT_TRUE(onBranch >= 0);
    ASSERT_TRUE(restore > onBranch);
    ASSERT_TRUE(capture > restore);
    ASSERT_TRUE(marked > capture);      // after both branches: restored OR captured
    ASSERT_TRUE(relabel > marked);
    ASSERT_TRUE(save > relabel);
    ASSERT_TRUE(frameReady > save);
    ASSERT_EQ(1, handler.count(QStringLiteral("m_lookAssistFlavorOutcome.baselineRestored(")));
}

// POLICY-CALLSITE-BOOL-MUTATION-SMOKE-1 (master-merge round, 2026-11-02): the bool arguments the window passes to the
// policy are pinned at their one call site each, so flipping one (fullscreen vs. windowed, the show-in-fullscreen
// setting, or the status label's initial "look off" text) fails here rather than only on a venue leg.
TEST(LookLabelWiring, PolicyCallSitesPassTheWindowStateUnflipped)
{
    const QString mw = readRepoFile(QStringLiteral("platform/qt/MainWindow.cpp"));
    const QString update = functionBody(mw, QStringLiteral("void MainWindow::updateLookLabel( void )"));
    ASSERT_TRUE(update.contains(QStringLiteral(
        "look_label::fullscreenOverlayShown( ui->actionFullscreen->isChecked(), m_lookLabelShowInFullscreen );")));
    const QString overlayCall = QStringLiteral("look_label::fullscreenOverlayShown(");
    ASSERT_EQ(-1, mw.indexOf(overlayCall, mw.indexOf(overlayCall) + 1));
    const QString initialText =
        QStringLiteral("m_pLookLabelStatus->setText( look_label::text( /*lookAssistEnabled=*/false, QString() ) );");
    ASSERT_TRUE(mw.contains(initialText));
    const QString textCall = QStringLiteral("look_label::text(");
    ASSERT_EQ(-1, mw.indexOf(textCall, mw.indexOf(textCall) + 1));
}

// PLAYBACK-INFO-LABEL-CPU-WORDING-1 r1b (adversary A1 on 93e5e38c): the longer pipeline field made a label raster wider than a
// narrow fullscreen surface. The CPU blit clipped its tail while reporting the whole text as drawn, and the GPU window squeezed
// it into the clamped quad. A raster wider than the surface less its right margin is now redrawn at a smaller text height.
// A1's input: an 800x1280 device-pixel surface, DPR 1, Large label (36 px), info line A "CPU processing . CPU display . Quarter .
// LMMSE->Scaled". Segoe UI Semibold at 36 px measures 926.3 px of text for it (722.1 px for 37b8a8cc's "CPU display CPU .
// Quarter . LMMSE->Scaled"); rasterWidth adds renderLookLabelOverlayImage's padding.
TEST(LookLabelPolicy, FitFontShrinksARasterWiderThanTheSurface)
{
    const int fontPx = look_label::fontPixels(1280, look_label::SizePreset::Large);
    ASSERT_EQ(36, fontPx);
    const int fit = look_label::fitWidthPixels(800, look_label::marginPixels(fontPx));
    ASSERT_EQ(764, fit);
    const auto rasterWidth = [](double textAt36) {
        return [textAt36](int px) { return int(textAt36 * px / 36.0 + 0.5) + 2 * qMax(4, qRound(px * 0.55)); };
    };
    const auto newLine = rasterWidth(926.3);
    ASSERT_TRUE(newLine(fontPx) > 800);   // unfitted it is wider than the whole surface
    const int fitted = look_label::fittedFontPixels(fontPx, fit, newLine);
    ASSERT_EQ(28, fitted);
    ASSERT_TRUE(newLine(fitted) <= fit);
    ASSERT_TRUE(newLine(fitted + 1) > fit);
    // A raster that already fits keeps its size (the base line, 762 px).
    ASSERT_EQ(fontPx, look_label::fittedFontPixels(fontPx, fit, rasterWidth(722.1)));

    // fitFontPixels: fontPx when it fits, when it is empty, or at the floor; otherwise scaled down, at least one smaller.
    // r2 (adversary A1 on d651eccb): with no width left it goes to the floor (was: kept fontPx).
    ASSERT_EQ(36, look_label::fitFontPixels(36, 764, 764));
    ASSERT_EQ(look_label::minFitFontPixels(), look_label::fitFontPixels(36, 900, 0));
    ASSERT_EQ(look_label::minFitFontPixels(), look_label::fitFontPixels(36, 900, -5));
    ASSERT_EQ(35, look_label::fitFontPixels(36, 765, 764));
    ASSERT_EQ(27, look_label::fitFontPixels(36, 1000, 764));
    ASSERT_EQ(look_label::minFitFontPixels(), look_label::fitFontPixels(36, 100000, 10));
    ASSERT_EQ(look_label::minFitFontPixels(), look_label::fitFontPixels(look_label::minFitFontPixels(), 900, 100));
    ASSERT_EQ(5, look_label::fitFontPixels(5, 900, 100));   // already under the floor: left alone
    const int big = std::numeric_limits<int>::max();
    ASSERT_EQ(big - 1, look_label::fitFontPixels(big, big, big - 1));   // 64-bit product, no overflow
    // fitWidthPixels: the surface less the right margin, never below 0; a negative margin counts as 0.
    ASSERT_EQ(0, look_label::fitWidthPixels(10, 36));
    ASSERT_EQ(800, look_label::fitWidthPixels(800, -5));
    ASSERT_EQ(0, look_label::fitWidthPixels(-3, 0));
    ASSERT_EQ(big, look_label::fitWidthPixels(big, 0));
    // fittedFontPixels ends: a raster that never fits stops at the floor; an empty raster (no text) keeps the size.
    ASSERT_EQ(look_label::minFitFontPixels(), look_label::fittedFontPixels(36, 10, [](int) { return 1000; }));
    ASSERT_EQ(36, look_label::fittedFontPixels(36, 764, [](int) { return 0; }));
}

// r1b (adversary A1 siblings GraphicsZoomView.cpp:148/166, GpuDisplayViewport.cpp:1179, GpuDisplayWindow.cpp:2507): every
// surface rasterises through the fitted renderer and keys its cache on the fit width, so a narrower surface re-fits.
// GraphicsZoomView::refreshLookLabelPixmap serves drawForeground and paintLookLabel, which GpuDisplayViewport::paintGL calls.
TEST(LookLabelWiring, BothSurfacesFitTheRasterToTheSurfaceWidth)
{
    const QString zoom = readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.cpp"));
    const QString refresh = functionBody(zoom, QStringLiteral("QRect GraphicsZoomView::refreshLookLabelPixmap()"));
    ASSERT_EQ(1, int(refresh.count(QStringLiteral(
        "const int fitWidth = look_label::fitWidthPixels( deviceSize.width(), look_label::marginPixels( fontPx ) );"))));
    ASSERT_EQ(1, int(refresh.count(QStringLiteral("|| m_lookLabelPixmapFitWidth != fitWidth )"))));
    ASSERT_EQ(1, int(refresh.count(QStringLiteral(
        "QPixmap pixmap = QPixmap::fromImage( renderLookLabelOverlayImageFitted( m_lookLabelText, fontPx, fitWidth ) );"))));   // r2 A2
    ASSERT_EQ(1, int(refresh.count(QStringLiteral("m_lookLabelPixmapFitWidth = fitWidth;"))));
    ASSERT_FALSE(zoom.contains(QStringLiteral("renderLookLabelOverlayImage(")));
    ASSERT_TRUE(readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.h")).contains(QStringLiteral("int m_lookLabelPixmapFitWidth = -1;")));

    const QString gpu = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString draw = functionBody(gpu, QStringLiteral("void GpuDisplayWindow::drawLookLabel(int fbw, int fbh)"));
    ASSERT_EQ(1, int(draw.count(QStringLiteral("const int fitWidth = look_label::fitWidthPixels(fbw, look_label::marginPixels(fontPx));"))));
    ASSERT_EQ(1, int(draw.count(QStringLiteral("|| m_lookLabelImageFitWidth != fitWidth )"))));
    ASSERT_EQ(1, int(draw.count(QStringLiteral("QImage image = renderLookLabelOverlayImageFitted(m_lookLabelText, fontPx, fitWidth)"))));   // r2 A2
    ASSERT_EQ(1, int(draw.count(QStringLiteral("m_lookLabelImageFitWidth = fitWidth;"))));
    ASSERT_FALSE(gpu.contains(QStringLiteral("renderLookLabelOverlayImage(")));
    ASSERT_TRUE(readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.h")).contains(QStringLiteral("int m_lookLabelImageFitWidth = -1;")));

    const QString overlay = readRepoFile(QStringLiteral("platform/qt/LookLabelOverlay.cpp"));
    const QString fitted =
        functionBody(overlay, QStringLiteral("QImage renderLookLabelOverlayImageFitted( const QString &text, int fontPx, int maxWidthPx )"));
    ASSERT_TRUE(fitted.contains(QStringLiteral("look_label::fittedFontPixels( fontPx, maxWidthPx,")));
    ASSERT_TRUE(fitted.contains(QStringLiteral("return renderLookLabelOverlayImage( text, px );")));   // r2 A3: rendered once
    ASSERT_TRUE(readRepoFile(QStringLiteral("platform/qt/LookLabelOverlay.h")).contains(QStringLiteral(
        "QImage renderLookLabelOverlayImageFitted( const QString &text, int fontPx, int maxWidthPx );")));
}

// PLAYBACK-INFO-LABEL-CPU-WORDING-1 r2 (adversary A1 on d651eccb): A1's input, a 32 px wide surface with the Large (36 px) label,
// leaves a fit width of 0 once the margin is taken, and the fit kept the 36 px font. With no width left the fit now goes to the
// floor height (the narrowest raster); an empty raster (no text) still keeps its size.
TEST(LookLabelPolicy, FitShrinksToTheFloorWhenNoWidthIsLeft)
{
    const int fontPx = look_label::fontPixels(1280, look_label::SizePreset::Large);
    ASSERT_EQ(36, fontPx);
    ASSERT_EQ(0, look_label::fitWidthPixels(32, look_label::marginPixels(fontPx)));
    ASSERT_EQ(look_label::minFitFontPixels(), look_label::fitFontPixels(fontPx, 1000, 0));
    ASSERT_EQ(look_label::minFitFontPixels(), look_label::fitFontPixels(fontPx, 1000, -5));
    const auto rasterWidth = [](int px) { return int(926.3 * px / 36.0 + 0.5) + 2 * qMax(4, qRound(px * 0.55)); };
    ASSERT_EQ(look_label::minFitFontPixels(), look_label::fittedFontPixels(fontPx, 0, rasterWidth));
    ASSERT_EQ(fontPx, look_label::fitFontPixels(fontPx, 0, 0));
    ASSERT_EQ(fontPx, look_label::fitFontPixels(fontPx, 0, -5));

    // The floor raster at 200 px (A1's positive-budget control: 214 px wide against a 164 px fit width) still does not fit, so
    // it is not drawn; labelFitsWidth is the one drawing gate. A null or empty raster is never a fit (A2).
    const int fit200 = look_label::fitWidthPixels(200, look_label::marginPixels(fontPx));
    ASSERT_EQ(164, fit200);
    ASSERT_EQ(look_label::minFitFontPixels(), look_label::fittedFontPixels(fontPx, fit200, rasterWidth));
    ASSERT_FALSE(look_label::labelFitsWidth(rasterWidth(look_label::minFitFontPixels()), fit200));
    ASSERT_FALSE(look_label::labelFitsWidth(1, 0));
    ASSERT_FALSE(look_label::labelFitsWidth(0, 764));
    ASSERT_FALSE(look_label::labelFitsWidth(-1, 764));
    ASSERT_FALSE(look_label::labelFitsWidth(765, 764));
    ASSERT_TRUE(look_label::labelFitsWidth(764, 764));
    ASSERT_TRUE(look_label::labelFitsWidth(1, 764));
}

// r2 (adversary A2 on d651eccb): a null raster never replaces a cache that differs only in its fit width; any other fresh raster
// does, and a null one does for a new text, size or DPR (as before), so a stale text is never shown.
TEST(LookLabelPolicy, RefitFailureKeepsTheCachedLabel)
{
    ASSERT_FALSE(look_label::commitLabelRaster(/*rasterNull=*/true, /*onlyFitWidthChanged=*/true));
    ASSERT_TRUE(look_label::commitLabelRaster(/*rasterNull=*/true, /*onlyFitWidthChanged=*/false));
    ASSERT_TRUE(look_label::commitLabelRaster(/*rasterNull=*/false, /*onlyFitWidthChanged=*/true));
    ASSERT_TRUE(look_label::commitLabelRaster(/*rasterNull=*/false, /*onlyFitWidthChanged=*/false));
}

// r2 pass 3 A2 (on 25898b43): widths 4096 -> 32 -> 4096, Large (36 px), same text and DPR, the third raster allocation failing.
// The zero-budget refit used to commit the 8 px raster, so the failed refit at 4096 kept and drew it instead of the 36 px label.
// The surface step below is the callers' (GraphicsZoomView::refreshLookLabelPixmap, GpuDisplayWindow::drawLookLabel, pinned by
// LookLabelWiring.BothSurfacesDrawOnlyAWholeLabelAndKeepTheCacheOnARefitFailure) over the fitted renderer's contract (pinned by
// LookLabelWiring.FittedLabelIsRasterisedOnce): no raster when even the floor does not fit.
TEST(LookLabelPolicy, TooNarrowSurfaceKeepsTheLastDrawableLabel)
{
    const int fontPx = look_label::fontPixels(1280, look_label::SizePreset::Large);
    const auto rasterWidth = [](int px) { return int(926.3 * px / 36.0 + 0.5) + 2 * qMax(4, qRound(px * 0.55)); };
    const auto fitted = [&](int fitWidth, bool allocationFails) {
        const int width = rasterWidth(look_label::fittedFontPixels(fontPx, fitWidth, rasterWidth));
        if( !look_label::labelFitsWidth(width, fitWidth) ) return 0;   // nothing rasterised
        return allocationFails ? 0 : width;
    };
    int cachedFit = -1, cachedWidth = 0;
    const auto paint = [&](int surfaceWidth, bool allocationFails) {   // the drawn raster's width, 0 when nothing is drawn
        const int fit = look_label::fitWidthPixels(surfaceWidth, look_label::marginPixels(fontPx));
        if( cachedFit != fit )
        {
            const int width = fitted(fit, allocationFails);
            if( look_label::commitLabelRaster(width == 0, /*onlyFitWidthChanged=*/cachedFit != -1) )
            {
                cachedWidth = width;
                cachedFit = fit;
            }
        }
        return look_label::labelFitsWidth(cachedWidth, fit) ? cachedWidth : 0;
    };
    const int full = rasterWidth(fontPx);
    ASSERT_EQ(full, paint(4096, false));
    ASSERT_EQ(0, paint(32, false));        // not drawn and not rasterised: the 36 px label stays cached
    ASSERT_EQ(full, cachedWidth);
    ASSERT_EQ(full, paint(4096, true));    // back at 4096 the 36 px label is drawn; no allocation was needed
    ASSERT_EQ(full, paint(2000, true));    // a failed width-only refit keeps the 36 px label, which fits here
    ASSERT_EQ(full, paint(2000, false));   // the next paint retries and succeeds
    ASSERT_EQ(0, paint(800, true));        // 800 needs 28 px and the refit fails: the kept 36 px label does not fit, not drawn
    ASSERT_EQ(rasterWidth(28), paint(800, false));
}

// r2 (adversary A1 and A2 on d651eccb, siblings GraphicsZoomView.cpp:130-173, GpuDisplayWindow.cpp:2472-2546): A1, a raster
// still wider than the fit width at the floor height was clipped by the CPU blit and squeezed by the GPU quad while both reported
// the whole text as drawn; now neither surface draws it, so no text is reported drawn. A2, a null raster (allocation failure) on a
// width-only resize replaced the valid cached label and committed the new key, so later paints stayed blank; now it never replaces
// a cache that differs only in its fit width, and the key stays uncommitted so the next paint retries.
TEST(LookLabelWiring, BothSurfacesDrawOnlyAWholeLabelAndKeepTheCacheOnARefitFailure)
{
    const QString zoom = readRepoFile(QStringLiteral("platform/qt/GraphicsZoomView.cpp"));
    const QString refresh = functionBody(zoom, QStringLiteral("QRect GraphicsZoomView::refreshLookLabelPixmap()"));
    const QString zoomGate = QStringLiteral("if( look_label::commitLabelRaster( pixmap.isNull(), onlyFitWidthChanged ) )");
    ASSERT_EQ(1, int(refresh.count(zoomGate)));
    ASSERT_EQ(1, int(refresh.count(QStringLiteral(
        "QPixmap pixmap = QPixmap::fromImage( renderLookLabelOverlayImageFitted( m_lookLabelText, fontPx, fitWidth ) );"))));
    ASSERT_EQ(1, int(refresh.count(QStringLiteral(
        "const bool onlyFitWidthChanged = m_lookLabelPixmapText == m_lookLabelText && m_lookLabelPixmapFontPx == fontPx"))));
    ASSERT_EQ(1, int(refresh.count(QStringLiteral("&& m_lookLabelPixmapDpr == dpr;"))));
    // r2 pass 3 A5 (on 25898b43): the whole commit is the gate's own block, so a block split off the gate fails here.
    ASSERT_EQ(1, int(refresh.count(zoomGate + QStringLiteral("\n"
        "        {\n"
        "            m_lookLabelPixmap = pixmap;\n"
        "            m_lookLabelPixmap.setDevicePixelRatio( dpr );\n"
        "            m_lookLabelPixmapText = m_lookLabelText;\n"
        "            m_lookLabelPixmapFontPx = fontPx;\n"
        "            m_lookLabelPixmapDpr = dpr;\n"
        "            m_lookLabelPixmapFitWidth = fitWidth;\n"
        "        }\n"))));
    for( const char *commit : { "m_lookLabelPixmap = pixmap;", "m_lookLabelPixmapText = m_lookLabelText;", "m_lookLabelPixmapFontPx = fontPx;",
                                "m_lookLabelPixmapDpr = dpr;", "m_lookLabelPixmapFitWidth = fitWidth;" } )
        ASSERT_EQ(1, int(refresh.count(QString::fromLatin1(commit))));
    const QString zoomWhole = QStringLiteral("if( !look_label::labelFitsWidth( m_lookLabelPixmap.width(), fitWidth ) ) return QRect();");
    ASSERT_EQ(1, int(refresh.count(zoomWhole)));
    ASSERT_TRUE(refresh.indexOf(zoomWhole) > refresh.indexOf(QStringLiteral("if( m_lookLabelPixmap.isNull() ) return QRect();")));
    ASSERT_TRUE(refresh.indexOf(zoomWhole) < refresh.indexOf(QStringLiteral("const QRect deviceRect = lookLabelDeviceRect(")));
    // paintLookLabel sets the drawn text only after refreshLookLabelPixmap returned a rect.
    const QString paint = functionBody(zoom, QStringLiteral("void GraphicsZoomView::paintLookLabel(QPainter *painter)"));
    ASSERT_TRUE(paint.indexOf(QStringLiteral("if( refreshLookLabelPixmap().isEmpty() ) return;"))
                < paint.indexOf(QStringLiteral("m_lookLabelDrawnText = m_lookLabelText;")));

    const QString gpu = readRepoFile(QStringLiteral("platform/qt/GpuDisplayWindow.cpp"));
    const QString draw = functionBody(gpu, QStringLiteral("void GpuDisplayWindow::drawLookLabel(int fbw, int fbh)"));
    const QString gpuGate = QStringLiteral("if ( look_label::commitLabelRaster(image.isNull(), onlyFitWidthChanged) )");
    ASSERT_EQ(1, int(draw.count(gpuGate)));
    ASSERT_EQ(1, int(draw.count(QStringLiteral(
        "QImage image = renderLookLabelOverlayImageFitted(m_lookLabelText, fontPx, fitWidth)"))));
    ASSERT_EQ(1, int(draw.count(QStringLiteral(
        "const bool onlyFitWidthChanged = m_lookLabelImageText == m_lookLabelText && m_lookLabelImageFontPx == fontPx;"))));
    ASSERT_EQ(1, int(draw.count(gpuGate + QStringLiteral("\n"
        "        {\n"
        "            m_lookLabelImage = image;\n"
        "            m_lookLabelImageText = m_lookLabelText;\n"
        "            m_lookLabelImageFontPx = fontPx;\n"
        "            m_lookLabelImageFitWidth = fitWidth;\n"
        "            m_lookLabelTextureDirty = true;\n"
        "        }\n"))));
    for( const char *commit : { "m_lookLabelImage = image;", "m_lookLabelImageText = m_lookLabelText;", "m_lookLabelImageFontPx = fontPx;",
                                "m_lookLabelImageFitWidth = fitWidth;" } )
        ASSERT_EQ(1, int(draw.count(QString::fromLatin1(commit))));
    const QString gpuWhole = QStringLiteral("if ( !look_label::labelFitsWidth(m_lookLabelImage.width(), fitWidth) ) return;");
    ASSERT_EQ(1, int(draw.count(gpuWhole)));
    ASSERT_TRUE(draw.indexOf(gpuWhole) > draw.indexOf(QStringLiteral("if ( m_lookLabelImage.isNull() ) return;")));
    ASSERT_TRUE(draw.indexOf(gpuWhole) < draw.indexOf(QStringLiteral("ensureProgram();")));
    ASSERT_TRUE(draw.indexOf(gpuWhole) < draw.indexOf(QStringLiteral("m_lookLabelDrawnText = m_lookLabelText;")));
}

// r2 (adversary A3 on d651eccb, siblings LookLabelOverlay.cpp:47, LookLabelOverlay.h): an overflowing label was rasterised at
// every candidate height (36 px, then 28 px) for one cache change. The fit now asks a metrics-only size, which shares the
// renderer's padding and line math, and the label is rasterised once, at the height the fit chose.
TEST(LookLabelWiring, FittedLabelIsRasterisedOnce)
{
    const QString overlay = readRepoFile(QStringLiteral("platform/qt/LookLabelOverlay.cpp"));
    const QString fitted =
        functionBody(overlay, QStringLiteral("QImage renderLookLabelOverlayImageFitted( const QString &text, int fontPx, int maxWidthPx )"));
    ASSERT_EQ(1, int(fitted.count(QStringLiteral("renderLookLabelOverlayImage("))));
    ASSERT_EQ(1, int(fitted.count(QStringLiteral("return lookLabelOverlaySize( text, candidate ).width();"))));
    ASSERT_EQ(1, int(fitted.count(QStringLiteral("return renderLookLabelOverlayImage( text, px );"))));
    ASSERT_TRUE(fitted.indexOf(QStringLiteral("return renderLookLabelOverlayImage( text, px );"))
                > fitted.indexOf(QStringLiteral("look_label::fittedFontPixels( fontPx, maxWidthPx,")));
    // One padding and line math: the size query and the renderer both read it from LabelLayout.
    ASSERT_EQ(1, int(overlay.count(QStringLiteral("qRound( fontPx * 0.55 )"))));
    ASSERT_EQ(1, int(overlay.count(QStringLiteral("qRound( fontPx * 0.30 )"))));
    const QString size = functionBody(overlay, QStringLiteral("QSize lookLabelOverlaySize( const QString &text, int fontPx )"));
    ASSERT_TRUE(size.contains(QStringLiteral("return LabelLayout( text, lookLabelFont( fontPx ), fontPx ).size;")));
    const QString render = functionBody(overlay, QStringLiteral("QImage renderLookLabelOverlayImage( const QString &text, int fontPx )"));
    // r2 pass 3 A1 (on 25898b43): the renderer still builds its own font (the LOOK-LABEL-FONT-SETTINGS-1 pin above reads it).
    ASSERT_TRUE(render.contains(QStringLiteral("const QFont font = lookLabelFont( fontPx );")));
    ASSERT_TRUE(render.contains(QStringLiteral("const LabelLayout layout( text, font, fontPx );")));
    // r2 pass 3 A2 (on 25898b43): a label still wider at the floor is not rasterised: a null image, which never replaces a cache
    // that differs only in its fit width, so the last drawable label survives a too-narrow surface.
    const QString unfit = QStringLiteral(
        "if( !look_label::labelFitsWidth( lookLabelOverlaySize( text, px ).width(), maxWidthPx ) ) return QImage();");
    ASSERT_EQ(1, int(fitted.count(unfit)));
    ASSERT_TRUE(fitted.indexOf(unfit) < fitted.indexOf(QStringLiteral("return renderLookLabelOverlayImage( text, px );")));
    ASSERT_TRUE(render.contains(QStringLiteral("QImage image( layout.size, QImage::Format_ARGB32_Premultiplied );")));
    ASSERT_TRUE(readRepoFile(QStringLiteral("platform/qt/LookLabelOverlay.h")).contains(QStringLiteral(
        "QSize lookLabelOverlaySize( const QString &text, int fontPx );")));
}
