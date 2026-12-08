// DEBAYER-ADVISOR-1: the pure debayer advisor core (src/batch/DebayerAdvisor.h) on synthetic Bayer frames and on the
// shipped rule table. No clip is opened here; tests/pipeline/test_debayer_advisor_fixture.cpp drives the mlv adapter.
#include "../common/minitest.h"
#include "../common/repo_paths.h"

#include "../../src/batch/DebayerAdvisor.h"
#include "../../platform/qt/ReceiptSettings.h"

#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>

#include <cmath>
#include <cstdint>
#include <limits>
#include <new>
#include <random>
#include <vector>

using namespace debayeradvisor;

namespace
{

const int kBlack = 2048;
const int kWhite = 15000;

// A fixed-seed Gaussian (our own Box-Muller over std::mt19937; std::normal_distribution is not the same on every
// standard library, so it is never used).
struct Gauss
{
    explicit Gauss(uint32_t seed) : gen(seed) {}
    double next()
    {
        const double u1 = (static_cast<double>(gen()) + 0.5) / 4294967296.0;
        const double u2 = (static_cast<double>(gen()) + 0.5) / 4294967296.0;
        return std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2);
    }
    std::mt19937 gen;
};

uint16_t clampSample(double v)
{
    if (v < 0.0) return 0;
    if (v > 65535.0) return 65535;
    return static_cast<uint16_t>(std::lround(v));
}

// level + sigma noise; with stepEveryPx > 0, a stepDn step every stepEveryPx columns (alternating stripes).
std::vector<uint16_t> syntheticFrame(int w, int h, double level, double sigma, uint32_t seed,
                                     int stepEveryPx = 0, double stepDn = 0.0)
{
    Gauss g(seed);
    std::vector<uint16_t> f(static_cast<size_t>(w) * static_cast<size_t>(h));
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            double v = level + sigma * g.next();
            if (stepEveryPx > 0 && ((x / stepEveryPx) % 2) == 1) v += stepDn;
            f[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = clampSample(v);
        }
    return f;
}

DebayerAdvisorRules paperRules()
{
    DebayerAdvisorRules r;
    r.id = QStringLiteral("paper-v1");
    r.noiseCleanMax = 0.0015;
    r.noiseNoisyMin = 0.004;
    r.isoNoisyMin = 3200;
    r.edgeDetailMin = 0.10;
    r.edgeActivitySigmas = 4.0;
    r.highConfidenceMargin = 1.5;
    r.recommendClean = kAmaze;
    r.recommendNoisy = kLmmse;
    r.recommendDualIso = kAmaze;
    return r;
}

ClipFacts facts(int w, int h, int iso, int dualIso, int current)
{
    ClipFacts f;
    f.width = w;
    f.height = h;
    f.black = kBlack;
    f.white = kWhite;
    f.iso = iso;
    f.dualIsoValidity = dualIso;
    f.cutIn1 = 1;
    f.cutOut1 = 10;
    f.totalFrames = 10;
    f.currentDebayer = current;
    return f;
}

FrameProvider syntheticProvider(int w, int h, double sigma, int stepEveryPx = 0, double stepDn = 0.0)
{
    return [=](uint32_t index, std::vector<uint16_t> *frame) {
        *frame = syntheticFrame(w, h, 4000.0, sigma, 1234u + index, stepEveryPx, stepDn);
        return true;
    };
}

// r4 G1: the synthetic frame mapped through a linear CURV-like table s -> black + gain * (s - black), as
// getMlvRawFrameUint16 maps every sample through video->linearise_lut after the unpack. gain > 1 is an expanding table:
// it scales sigma by gain while black and white stay RAWI's, so the measured noise is gain times the real one.
FrameProvider curvProvider(int w, int h, double sigma, double gain, int stepEveryPx = 0, double stepDn = 0.0)
{
    return [=](uint32_t index, std::vector<uint16_t> *frame) {
        *frame = syntheticFrame(w, h, 4000.0, sigma, 1234u + index, stepEveryPx, stepDn);
        for (uint16_t &s : *frame)
            s = clampSample(static_cast<double>(kBlack) + gain * (static_cast<double>(s) - static_cast<double>(kBlack)));
        return true;
    };
}

ClipFacts curvFacts(int w, int h, int current)
{
    ClipFacts f = facts(w, h, 100, 0, current);
    f.curvDomain = true;
    return f;
}

QString maskMs(QString fields)
{
    fields.replace(QRegularExpression(QStringLiteral("analysis_ms=\\d+")), QStringLiteral("analysis_ms=X"));
    return fields;
}

const QByteArray kShippedJson = QByteArrayLiteral(
    "{\"schema\":\"mlvapp.debayer-advisor-rules.v1\",\"id\":\"paper-v1\",\"calibrated\":false,"
    "\"calibrationSource\":\"none\",\"noiseCleanMax\":0.0015,\"noiseNoisyMin\":0.004,\"isoNoisyMin\":3200,"
    "\"edgeDetailMin\":0.10,\"edgeActivitySigmas\":4.0,\"highConfidenceMargin\":1.5,"
    "\"recommend\":{\"clean\":\"AMaZE\",\"noisy\":\"LMMSE\",\"dualIso\":\"AMaZE\"}}");

QByteArray withRecommend(const char *key, const char *value)
{
    QJsonObject o = QJsonDocument::fromJson(kShippedJson).object();
    QJsonObject rec = o.value(QStringLiteral("recommend")).toObject();
    rec.insert(QString::fromLatin1(key), QString::fromLatin1(value));
    o.insert(QStringLiteral("recommend"), rec);
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

QByteArray withTop(const char *key, const QJsonValue &value)
{
    QJsonObject o = QJsonDocument::fromJson(kShippedJson).object();
    o.insert(QString::fromLatin1(key), value);
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

QByteArray withoutTop(const char *key)
{
    QJsonObject o = QJsonDocument::fromJson(kShippedJson).object();
    o.remove(QString::fromLatin1(key));
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

bool parses(const QByteArray &json)
{
    DebayerAdvisorRules r;
    QString error;
    return parseDebayerAdvisorRules(json, &r, &error);
}

} // namespace

// ---- names -------------------------------------------------------------------------------------------------------

TEST(DebayerAdvisor, NamesAreTheReceiptEnumeratorSpellingsAndValues)
{
    ASSERT_EQ(static_cast<int>(ReceiptSettings::None), static_cast<int>(kNone));
    ASSERT_EQ(static_cast<int>(ReceiptSettings::Simple), static_cast<int>(kSimple));
    ASSERT_EQ(static_cast<int>(ReceiptSettings::Bilinear), static_cast<int>(kBilinear));
    ASSERT_EQ(static_cast<int>(ReceiptSettings::LMMSE), static_cast<int>(kLmmse));
    ASSERT_EQ(static_cast<int>(ReceiptSettings::IGV), static_cast<int>(kIgv));
    ASSERT_EQ(static_cast<int>(ReceiptSettings::AMaZE), static_cast<int>(kAmaze));
    ASSERT_EQ(static_cast<int>(ReceiptSettings::AHD), static_cast<int>(kAhd));
    ASSERT_EQ(static_cast<int>(ReceiptSettings::RCD), static_cast<int>(kRcd));
    ASSERT_EQ(static_cast<int>(ReceiptSettings::DCB), static_cast<int>(kDcb));
    const char *names[] = { "None", "Simple", "Bilinear", "LMMSE", "IGV", "AMaZE", "AHD", "RCD", "DCB" };
    for (int id = 0; id < 9; ++id) {
        ASSERT_EQ(std::string(names[id]), debayerName(id).toStdString());
        ASSERT_EQ(id, debayerIdFromName(QString::fromLatin1(names[id])));
        ASSERT_EQ(id > kBilinear, debayerIsExportGrade(id));
    }
    ASSERT_EQ(std::string("unknown"), debayerName(9).toStdString());
    ASSERT_EQ(std::string("unknown"), debayerName(-1).toStdString());
    ASSERT_EQ(-1, debayerIdFromName(QStringLiteral("amaze")));
    ASSERT_EQ(-1, debayerIdFromName(QString()));
    ASSERT_FALSE(debayerIsExportGrade(9));
    ASSERT_FALSE(debayerIsExportGrade(-1));
}

// ---- the analysis and decision on synthetic frames ---------------------------------------------------------------

TEST(DebayerAdvisor, ANoisyFlatFrameRecommendsLmmse)
{
    const int w = 256, h = 256;
    const std::vector<uint16_t> frame = syntheticFrame(w, h, 4000.0, 80.0, 7u);
    const FrameStats s = analyzeBayerFrame(frame.data(), w, h, kBlack, kWhite);
    ASSERT_TRUE(s.valid);
    // sigma 80 over a 12952 DN range: 0.00618; the flat quarter biases the estimate a little low.
    ASSERT_NEAR(80.0 / (kWhite - kBlack), s.noise, 0.0006);
    ASSERT_TRUE(s.edgeDensity < 0.05);

    const Verdict v = adviseDebayer(facts(w, h, 800, 0, kAmaze), syntheticProvider(w, h, 80.0), paperRules(), false);
    ASSERT_EQ(std::string("ok"), statusName(v.status).toStdString());
    ASSERT_EQ(3, v.frames);
    ASSERT_EQ(static_cast<int>(kLmmse), v.recommended);
    ASSERT_EQ(std::string("noisy-flat-region"), v.reason.toStdString());
    ASSERT_TRUE(v.mismatch);
    ASSERT_FALSE(v.applied);
    ASSERT_EQ(static_cast<int>(kAmaze), v.used);
    ASSERT_TRUE(v.usedSource == UsedSource::Receipt);
}

TEST(DebayerAdvisor, ACleanHighDetailFrameRecommendsAmaze)
{
    const int w = 256, h = 256;
    const std::vector<uint16_t> frame = syntheticFrame(w, h, 4000.0, 4.0, 9u, 16, 3000.0);
    const FrameStats s = analyzeBayerFrame(frame.data(), w, h, kBlack, kWhite);
    ASSERT_TRUE(s.valid);
    // Integer samples and the step differences inside the flat quarter lift the estimate a little; still far below 0.001.
    ASSERT_NEAR(4.0 / (kWhite - kBlack), s.noise, 0.0002);
    ASSERT_TRUE(s.edgeDensity >= 0.10);

    const Verdict same = adviseDebayer(facts(w, h, 100, 0, kAmaze), syntheticProvider(w, h, 4.0, 16, 3000.0),
                                       paperRules(), true);
    ASSERT_EQ(std::string("ok"), statusName(same.status).toStdString());
    ASSERT_EQ(static_cast<int>(kAmaze), same.recommended);
    ASSERT_EQ(std::string("clean-high-detail"), same.reason.toStdString());
    ASSERT_FALSE(same.mismatch);
    ASSERT_FALSE(same.applied);

    // A clean clip graded LMMSE: high confidence (three frames, noise well under the clean line), so --apply takes it.
    const Verdict other = adviseDebayer(facts(w, h, 100, 0, kLmmse), syntheticProvider(w, h, 4.0, 16, 3000.0),
                                        paperRules(), true);
    ASSERT_TRUE(other.mismatch);
    ASSERT_EQ(std::string("high"), confidenceName(other.confidence).toStdString());
    ASSERT_TRUE(debayerAdvisorShouldApply(other, true));
    ASSERT_TRUE(other.applied);
    ASSERT_EQ(static_cast<int>(kAmaze), other.used);
    ASSERT_TRUE(other.usedSource == UsedSource::Advisor);
    // The flat clean frame (no steps) is plain "clean".
    const Verdict flat = adviseDebayer(facts(w, h, 100, 0, kAmaze), syntheticProvider(w, h, 4.0), paperRules(), false);
    ASSERT_EQ(std::string("clean"), flat.reason.toStdString());
}

TEST(DebayerAdvisor, TheDecisionArmsFollowTheTable)
{
    const DebayerAdvisorRules r = paperRules();
    // ISO arm alone: above the clean line, below the noisy line, ISO at the noisy ISO.
    Recommendation rec = recommendDebayer(r, kAmaze, 0, 3200, 0.002, 0.0, 3);
    ASSERT_EQ(static_cast<int>(kLmmse), rec.recommended);
    ASSERT_EQ(std::string("high-iso"), rec.reason.toStdString());
    ASSERT_EQ(std::string("medium"), confidenceName(rec.confidence).toStdString());
    // Noisy, past the margin, one frame: medium; three frames: high.
    rec = recommendDebayer(r, kAmaze, 0, 100, 0.007, 0.0, 1);
    ASSERT_EQ(std::string("medium"), confidenceName(rec.confidence).toStdString());
    rec = recommendDebayer(r, kAmaze, 0, 100, 0.007, 0.0, 3);
    ASSERT_EQ(std::string("high"), confidenceName(rec.confidence).toStdString());
    // Clean at a high ISO is not clean: the ISO arm fires only above the clean line, so this is the mid band.
    rec = recommendDebayer(r, kRcd, 0, 6400, 0.001, 0.5, 3);
    ASSERT_EQ(static_cast<int>(kRcd), rec.recommended);
    ASSERT_EQ(std::string("mid-band-keep-current"), rec.reason.toStdString());
    ASSERT_EQ(std::string("low"), confidenceName(rec.confidence).toStdString());
    // Mid band with a preview-grade current: AMaZE, medium.
    rec = recommendDebayer(r, kBilinear, 0, 100, 0.002, 0.0, 3);
    ASSERT_EQ(static_cast<int>(kAmaze), rec.recommended);
    ASSERT_EQ(std::string("current-not-export-grade"), rec.reason.toStdString());
    ASSERT_EQ(std::string("medium"), confidenceName(rec.confidence).toStdString());
    // Clean, not past the margin: medium.
    rec = recommendDebayer(r, kAmaze, 0, 0, 0.0012, 0.0, 3);
    ASSERT_EQ(std::string("clean"), rec.reason.toStdString());
    ASSERT_EQ(std::string("medium"), confidenceName(rec.confidence).toStdString());
}

TEST(DebayerAdvisor, NoInputEverRecommendsAPreviewGradeDebayer)
{
    const DebayerAdvisorRules r = paperRules();
    const double noises[] = { 0.0, 0.0005, 0.001, 0.0015, 0.002, 0.003, 0.004, 0.006, 0.01, 0.1 };
    const double edges[] = { 0.0, 0.05, 0.1, 0.5, 1.0 };
    const int isos[] = { -1, 0, 100, 3199, 3200, 12800 };
    const int frames[] = { 0, 1, 2, 3 };
    int checked = 0;
    for (double n : noises)
        for (double e : edges)
            for (int iso : isos)
                for (int dual = 0; dual <= 2; ++dual)
                    for (int current = -1; current <= 9; ++current)
                        for (int f : frames) {
                            const Recommendation rec = recommendDebayer(r, current, dual, iso, n, e, f);
                            ASSERT_TRUE(debayerIsExportGrade(rec.recommended));
                            ++checked;
                        }
    ASSERT_TRUE(checked > 10000);
    // The invariant is code, not data: a hand-built table naming a preview-grade debayer still never gets one.
    DebayerAdvisorRules bad = r;
    bad.recommendClean = kSimple;
    bad.recommendNoisy = kNone;
    bad.recommendDualIso = kBilinear;
    ASSERT_EQ(static_cast<int>(kAmaze), recommendDebayer(bad, kAmaze, 0, 100, 0.0001, 0.0, 3).recommended);
    ASSERT_EQ(static_cast<int>(kAmaze), recommendDebayer(bad, kAmaze, 0, 100, 0.01, 0.0, 3).recommended);
    ASSERT_EQ(static_cast<int>(kAmaze), recommendDebayer(bad, kAmaze, 2, 100, 0.01, 0.0, 3).recommended);
}

TEST(DebayerAdvisor, TheParserRefusesABadTable)
{
    ASSERT_TRUE(parses(kShippedJson));
    ASSERT_FALSE(parses(withRecommend("clean", "Simple")));
    ASSERT_FALSE(parses(withRecommend("noisy", "None")));
    ASSERT_FALSE(parses(withRecommend("dualIso", "Bilinear")));
    ASSERT_FALSE(parses(withRecommend("clean", "Foo")));
    ASSERT_FALSE(parses(withRecommend("clean", "amaze")));
    ASSERT_FALSE(parses(withRecommend("sharp", "AMaZE")));           // unknown key in recommend
    ASSERT_FALSE(parses(withTop("extra", 1)));                       // unknown top-level key
    ASSERT_FALSE(parses(withTop("noiseCleanMax", 0.004)));           // clean == noisy
    ASSERT_FALSE(parses(withTop("noiseCleanMax", 0.005)));           // clean > noisy
    ASSERT_FALSE(parses(withTop("schema", QStringLiteral("mlvapp.debayer-advisor-rules.v2"))));
    ASSERT_FALSE(parses(withTop("noiseNoisyMin", QStringLiteral("0.004"))));   // not a number
    ASSERT_FALSE(parses(withTop("highConfidenceMargin", 0.5)));
    ASSERT_FALSE(parses(withTop("edgeActivitySigmas", 0)));
    ASSERT_FALSE(parses(withTop("id", QString())));
    ASSERT_FALSE(parses(withoutTop("isoNoisyMin")));                 // missing number
    ASSERT_FALSE(parses(withoutTop("recommend")));
    ASSERT_FALSE(parses(QByteArrayLiteral("[]")));
    ASSERT_FALSE(parses(QByteArrayLiteral("not json")));
    // A refusal leaves the output untouched and names why.
    DebayerAdvisorRules r;
    r.id = QStringLiteral("untouched");
    QString error;
    ASSERT_FALSE(parseDebayerAdvisorRules(withRecommend("clean", "Simple"), &r, &error));
    ASSERT_EQ(std::string("untouched"), r.id.toStdString());
    ASSERT_FALSE(error.isEmpty());
}

TEST(DebayerAdvisor, DualIsoIsLowConfidenceAndNeverApplied)
{
    const int w = 128, h = 128;
    for (int dual = 1; dual <= 2; ++dual) {
        const Verdict v = adviseDebayer(facts(w, h, 100, dual, kLmmse), syntheticProvider(w, h, 4.0), paperRules(), true);
        ASSERT_EQ(std::string("ok"), statusName(v.status).toStdString());
        ASSERT_EQ(std::string("low"), confidenceName(v.confidence).toStdString());
        ASSERT_EQ(std::string("dual-iso-uncalibrated"), v.reason.toStdString());
        ASSERT_TRUE(v.mismatch);
        ASSERT_FALSE(debayerAdvisorShouldApply(v, true));
        ASSERT_FALSE(v.applied);
        const QString fields = debayerAdvisorLogFields(v);
        ASSERT_TRUE(fields.contains(dual == 1 ? QStringLiteral(" dual_iso=forced ") : QStringLiteral(" dual_iso=valid ")));
    }
}

TEST(DebayerAdvisor, NothingToAnalyseRecommendsNothing)
{
    const int w = 64, h = 64;
    int calls = 0;
    const FrameProvider failing = [&](uint32_t, std::vector<uint16_t> *) { ++calls; return false; };
    Verdict v = adviseDebayer(facts(w, h, 100, 0, kAmaze), failing, paperRules(), true);
    ASSERT_EQ(std::string("no-frames"), statusName(v.status).toStdString());
    ASSERT_EQ(-1, v.recommended);
    ASSERT_FALSE(v.applied);
    ASSERT_EQ(3, calls);
    ASSERT_EQ(std::string("status=no-frames current=AMaZE recommended=none confidence=none reason=none mismatch=0 iso=100 "
                          "dual_iso=off noise=NA edge_density=NA frames=0 analysis_ms=X rules=paper-v1 "
                          "apply_requested=1 applied=0 used=AMaZE used_source=receipt"),
              maskMs(debayerAdvisorLogFields(v)).toStdString());

    ClipFacts none = facts(w, h, 100, 0, kAmaze);
    none.totalFrames = 0;
    v = adviseDebayer(none, syntheticProvider(w, h, 4.0), paperRules(), true);
    ASSERT_EQ(std::string("no-frames"), statusName(v.status).toStdString());
    ASSERT_FALSE(v.applied);

    const FrameProvider shortFrame = [&](uint32_t, std::vector<uint16_t> *frame) {
        frame->assign(static_cast<size_t>(w) * static_cast<size_t>(h) - 1u, 4000);
        return true;
    };
    v = adviseDebayer(facts(w, h, 100, 0, kAmaze), shortFrame, paperRules(), true);
    ASSERT_EQ(std::string("no-frames"), statusName(v.status).toStdString());
    ASSERT_EQ(-1, v.recommended);

    calls = 0;
    v = adviseDebayer(facts(0, h, 100, 0, kAmaze), failing, paperRules(), true);
    ASSERT_EQ(std::string("geometry"), statusName(v.status).toStdString());
    ASSERT_EQ(0, calls);
    ASSERT_EQ(-1, v.recommended);
    ASSERT_FALSE(v.applied);
    ClipFacts levels = facts(w, h, 100, 0, kAmaze);
    levels.white = levels.black;
    v = adviseDebayer(levels, failing, paperRules(), true);
    ASSERT_EQ(std::string("geometry"), statusName(v.status).toStdString());

    // An all-clipped frame has no unclipped block, so it is not a good frame.
    const FrameProvider clipped = [&](uint32_t, std::vector<uint16_t> *frame) {
        frame->assign(static_cast<size_t>(w) * static_cast<size_t>(h), static_cast<uint16_t>(kWhite));
        return true;
    };
    v = adviseDebayer(facts(w, h, 100, 0, kAmaze), clipped, paperRules(), true);
    ASSERT_EQ(std::string("no-frames"), statusName(v.status).toStdString());

    ASSERT_FALSE(analyzeBayerFrame(nullptr, w, h, kBlack, kWhite).valid);
    std::vector<uint16_t> tiny(16, 4000);
    ASSERT_FALSE(analyzeBayerFrame(tiny.data(), 4, 4, kBlack, kWhite).valid);
}

TEST(DebayerAdvisor, ApplyIsNeverTakenWithoutTheRequest)
{
    const Status statuses[] = { Status::Ok, Status::Disabled, Status::NoFrames, Status::Geometry,
                                Status::RulesInvalid, Status::Error, Status::NotReached };
    const Confidence confidences[] = { Confidence::None, Confidence::Low, Confidence::Medium, Confidence::High };
    int requestedApplies = 0;
    for (Status s : statuses)
        for (Confidence c : confidences)
            for (int mismatch = 0; mismatch <= 1; ++mismatch) {
                Verdict v;
                v.status = s;
                v.confidence = c;
                v.mismatch = mismatch != 0;
                v.recommended = kLmmse;
                v.current = kAmaze;
                ASSERT_FALSE(debayerAdvisorShouldApply(v, false));
                if (debayerAdvisorShouldApply(v, true)) ++requestedApplies;
            }
    ASSERT_EQ(2, requestedApplies);   // ok + mismatch + medium, ok + mismatch + high
}

// r2 A1 (adversary 11484d77): an out-of-range receipt debayer is never repaired by the advisor. The runner applies the
// advice BEFORE ReceiptGradeApplier::applyGrade, which refuses such a receipt (debayer-out-of-range); replacing the value
// first would turn that refusal into an export. Every current id from -3 to 12 on a clean, flat clip (sample 4000, the
// adversary's input) with --debayer-advisor-apply: only a known receipt id (None..DCB) may be replaced.
TEST(DebayerAdvisor, AnOutOfRangeReceiptDebayerIsNeverReplaced)
{
    const int w = 256, h = 256;
    const FrameProvider flat = [=](uint32_t, std::vector<uint16_t> *frame) {
        frame->assign(static_cast<size_t>(w) * static_cast<size_t>(h), 4000);
        return true;
    };
    for (int current = -3; current <= 12; ++current) {
        const Verdict v = adviseDebayer(facts(w, h, 100, 0, current), flat, paperRules(), true);
        ASSERT_EQ(std::string("ok"), statusName(v.status).toStdString());
        // r4 G4: a detail-grade current (IGV, AMaZE, AHD, RCD, DCB) is a match in the clean band.
        const bool detailGrade = debayerIsExportGrade(current) && current != kLmmse;
        ASSERT_EQ(detailGrade ? current : static_cast<int>(kAmaze), v.recommended);
        const bool known = current >= kNone && current <= kDcb;
        const bool expectApplied = known && !detailGrade;
        ASSERT_EQ(expectApplied, v.applied);
        ASSERT_EQ(expectApplied, debayerAdvisorShouldApply(v, true));
        ASSERT_EQ(expectApplied ? static_cast<int>(kAmaze) : current, v.used);
        ASSERT_TRUE((expectApplied ? UsedSource::Advisor : UsedSource::Receipt) == v.usedSource);
    }
}

// r4 G4 (Grok CoS 7441146378): in the clean band a detail-grade current pick (IGV, AMaZE, AHD, RCD, DCB) is a match, as
// any export-grade current already is in the mid band, so --debayer-advisor-apply never overrides a deliberate grading
// choice with the uncalibrated table. LMMSE (the noise-oriented pick) and the preview grades are still replaced on a
// clean clip. Every current id from -1 to 9, at high and at medium confidence, through the decision and the whole advice.
TEST(DebayerAdvisor, TheCleanBandKeepsAnyDetailGradeCurrentPick)
{
    const DebayerAdvisorRules r = paperRules();
    const double cleanNoises[] = { 0.0005, 0.0012 };   // high (past the margin) and medium confidence
    int kept = 0;
    for (double n : cleanNoises)
        for (int current = -1; current <= 9; ++current) {
            const Recommendation rec = recommendDebayer(r, current, 0, 100, n, 0.5, 3);
            const bool detailGrade = current == kIgv || current == kAmaze || current == kAhd || current == kRcd
                                  || current == kDcb;
            ASSERT_EQ(detailGrade ? current : static_cast<int>(kAmaze), rec.recommended);
            ASSERT_EQ(std::string("clean-high-detail"), rec.reason.toStdString());
            ASSERT_EQ(std::string(n < 0.001 ? "high" : "medium"), confidenceName(rec.confidence).toStdString());
            if (detailGrade) ++kept;
        }
    ASSERT_EQ(10, kept);

    const int w = 256, h = 256;
    for (int current = kNone; current <= kDcb; ++current) {
        const Verdict v = adviseDebayer(facts(w, h, 100, 0, current), syntheticProvider(w, h, 4.0, 16, 3000.0),
                                        paperRules(), true);
        ASSERT_EQ(std::string("ok"), statusName(v.status).toStdString());
        ASSERT_EQ(std::string("high"), confidenceName(v.confidence).toStdString());
        const bool detailGrade = current == kIgv || current == kAmaze || current == kAhd || current == kRcd
                              || current == kDcb;
        ASSERT_EQ(!detailGrade, v.mismatch);
        ASSERT_EQ(!detailGrade, v.applied);
        ASSERT_EQ(detailGrade ? current : static_cast<int>(kAmaze), v.used);
    }
}

// r4 G1 (Grok CoS 7441146378): a CURV clip's samples are in its linearise table's output domain while black and white
// stay RAWI's, so the noise and clip estimates rest on a false invariant. The verdict is capped at Low with
// reason=curv-domain and is never applied. Row 1: a clean clip graded LMMSE, which a plain clip replaces with AMaZE.
TEST(DebayerAdvisor, ACurvDomainCleanClipIsNeverApplied)
{
    const int w = 256, h = 256;
    const FrameProvider clean = curvProvider(w, h, 4.0, 1.0, 16, 3000.0);
    // Control: the same frames on a plain clip are applied.
    const Verdict plain = adviseDebayer(facts(w, h, 100, 0, kLmmse), clean, paperRules(), true);
    ASSERT_TRUE(plain.applied);
    ASSERT_EQ(static_cast<int>(kAmaze), plain.used);

    const Verdict v = adviseDebayer(curvFacts(w, h, kLmmse), clean, paperRules(), true);
    ASSERT_EQ(std::string("ok"), statusName(v.status).toStdString());
    ASSERT_EQ(std::string("low"), confidenceName(v.confidence).toStdString());
    ASSERT_EQ(std::string("curv-domain"), v.reason.toStdString());
    ASSERT_FALSE(debayerAdvisorShouldApply(v, true));
    ASSERT_FALSE(v.applied);
    ASSERT_EQ(static_cast<int>(kLmmse), v.used);
    ASSERT_TRUE(v.usedSource == UsedSource::Receipt);
    const QString fields = debayerAdvisorLogFields(v);
    ASSERT_TRUE(fields.contains(QStringLiteral(" confidence=low reason=curv-domain ")));
    ASSERT_TRUE(fields.contains(QStringLiteral(" applied=0 used=LMMSE used_source=receipt")));
}

// r4 G1 row 2: an expanding table (gain > 1) inflates sigma / (white - black) by its gain. A native mid-band clip
// (sigma 30, noise about 0.0023: keep the AMaZE grade) reads as noisy past the high-confidence margin at gain 3, and a plain
// clip would flip the pick to LMMSE. On a CURV clip no gain and no current pick (None..DCB) ever flips it.
TEST(DebayerAdvisor, AnExpandingCurvTableDoesNotFlipThePick)
{
    const int w = 256, h = 256;
    // Controls: native, the mid band keeps AMaZE; through the gain-3 table the same scene would flip to LMMSE at high.
    const Verdict native = adviseDebayer(facts(w, h, 100, 0, kAmaze), curvProvider(w, h, 30.0, 1.0), paperRules(), true);
    ASSERT_EQ(std::string("mid-band-keep-current"), native.reason.toStdString());
    ASSERT_FALSE(native.applied);
    const Verdict flipped = adviseDebayer(facts(w, h, 100, 0, kAmaze), curvProvider(w, h, 30.0, 3.0), paperRules(), true);
    ASSERT_TRUE(flipped.noise >= paperRules().noiseNoisyMin);
    ASSERT_EQ(static_cast<int>(kLmmse), flipped.recommended);
    ASSERT_TRUE(flipped.applied);

    const double gains[] = { 1.0, 2.0, 3.0, 4.0, 6.0 };
    int checked = 0;
    for (double gain : gains)
        for (int current = kNone; current <= kDcb; ++current) {
            const Verdict v = adviseDebayer(curvFacts(w, h, current), curvProvider(w, h, 30.0, gain), paperRules(), true);
            ASSERT_EQ(std::string("ok"), statusName(v.status).toStdString());
            ASSERT_EQ(std::string("low"), confidenceName(v.confidence).toStdString());
            ASSERT_EQ(std::string("curv-domain"), v.reason.toStdString());
            ASSERT_FALSE(v.applied);
            ASSERT_EQ(current, v.used);
            ASSERT_TRUE(v.usedSource == UsedSource::Receipt);
            ++checked;
        }
    ASSERT_EQ(45, checked);
    // Dual-ISO on a CURV clip is still never applied, under the CURV reason.
    ClipFacts dual = curvFacts(w, h, kLmmse);
    dual.dualIsoValidity = 2;
    const Verdict d = adviseDebayer(dual, curvProvider(w, h, 4.0, 1.0), paperRules(), true);
    ASSERT_EQ(std::string("curv-domain"), d.reason.toStdString());
    ASSERT_FALSE(d.applied);
}

// r12 (sol r7 B2): the usage text promises Low with reason=curv-domain for a CURV clip, but only the ok path set it. A fully
// clipped CURV clip (identity table, white 15000, every sample 15000: no unclipped block), a CURV clip whose decode fails,
// a CURV geometry refusal and a CURV advice that runs out of memory returned confidence=none reason=none. Every verdict the
// core builds from a CURV clip's facts now carries the documented pair; none recommends or applies. Control: the same rows
// on a plain clip keep confidence=none reason=none.
TEST(DebayerAdvisor, EveryCurvVerdictCarriesTheCurvDomainReason)
{
    const int w = 64, h = 64;
    const FrameProvider clipped = [=](uint32_t, std::vector<uint16_t> *frame) {
        frame->assign(static_cast<size_t>(w) * static_cast<size_t>(h), static_cast<uint16_t>(kWhite));
        return true;
    };
    const FrameProvider failing = [](uint32_t, std::vector<uint16_t> *) { return false; };
    const FrameProvider oom = [](uint32_t, std::vector<uint16_t> *) -> bool { throw std::bad_alloc(); };
    ClipFacts geometry = curvFacts(w, h, kLmmse);
    geometry.width = 0;
    struct Row { ClipFacts f; FrameProvider p; const char *status; };
    const Row rows[] = { { curvFacts(w, h, kLmmse), clipped, "no-frames" },
                         { curvFacts(w, h, kLmmse), failing, "no-frames" },
                         { geometry, failing, "geometry" },
                         { curvFacts(w, h, kLmmse), oom, "error" } };
    int checked = 0;
    for (const Row &r : rows) {
        const Verdict v = adviseDebayer(r.f, r.p, paperRules(), true);
        ASSERT_EQ(std::string(r.status), statusName(v.status).toStdString());
        ASSERT_EQ(std::string("low"), confidenceName(v.confidence).toStdString());
        ASSERT_EQ(std::string("curv-domain"), v.reason.toStdString());
        ASSERT_EQ(-1, v.recommended);
        ASSERT_FALSE(v.applied);
        ASSERT_FALSE(debayerAdvisorShouldApply(v, true));
        ASSERT_EQ(static_cast<int>(kLmmse), v.used);
        ASSERT_TRUE(v.usedSource == UsedSource::Receipt);
        ASSERT_TRUE(debayerAdvisorLogFields(v).contains(QStringLiteral(" recommended=none confidence=low reason=curv-domain ")));
        ClipFacts plain = r.f;
        plain.curvDomain = false;
        const Verdict c = adviseDebayer(plain, r.p, paperRules(), true);
        ASSERT_EQ(std::string(r.status), statusName(c.status).toStdString());
        ASSERT_EQ(std::string("none"), confidenceName(c.confidence).toStdString());
        ASSERT_TRUE(c.reason.isEmpty());
        ++checked;
    }
    ASSERT_EQ(4, checked);
    // The status verdicts the adapter builds from the same facts (disabled, rules-invalid) carry it too.
    const Verdict disabled = debayerAdvisorStatusVerdict(Status::Disabled, curvFacts(w, h, kLmmse), QStringLiteral("none"), true);
    ASSERT_EQ(std::string("curv-domain"), disabled.reason.toStdString());
    ASSERT_EQ(std::string("low"), confidenceName(disabled.confidence).toStdString());
    ASSERT_FALSE(debayerAdvisorShouldApply(disabled, true));
}

// r12 (sol r7 B1): the runner hands back debayerAdvisorUnrendered( verdict ) until the first frame is written, so a render
// refused before the debayer switch (grade exit 5, a cancel, a plan or encoder failure) reports applied=0, used=<receipt
// pick>, used_source=receipt. The advice itself (status, recommendation, confidence, reason, mismatch) is unchanged.
TEST(DebayerAdvisor, AnUnrenderedVerdictKeepsTheAdviceButClaimsNoApply)
{
    const int w = 256, h = 256;
    const Verdict v = adviseDebayer(facts(w, h, 100, 0, kBilinear), syntheticProvider(w, h, 4.0, 16, 3000.0),
                                    paperRules(), true);
    ASSERT_TRUE(v.applied);
    ASSERT_EQ(static_cast<int>(kAmaze), v.used);
    const Verdict u = debayerAdvisorUnrendered(v);
    ASSERT_FALSE(u.applied);
    ASSERT_EQ(static_cast<int>(kBilinear), u.used);
    ASSERT_TRUE(u.usedSource == UsedSource::Receipt);
    ASSERT_TRUE(u.status == v.status);
    ASSERT_EQ(v.recommended, u.recommended);
    ASSERT_TRUE(u.confidence == v.confidence);
    ASSERT_EQ(v.reason.toStdString(), u.reason.toStdString());
    ASSERT_EQ(v.mismatch, u.mismatch);
    ASSERT_EQ(v.frames, u.frames);
    QString rendered = debayerAdvisorLogFields(v);
    QString unrendered = debayerAdvisorLogFields(u);
    ASSERT_TRUE(rendered.endsWith(QStringLiteral(" applied=1 used=AMaZE used_source=advisor")));
    ASSERT_TRUE(unrendered.endsWith(QStringLiteral(" applied=0 used=Bilinear used_source=receipt")));
    // Everything before the apply fields is the same advice.
    ASSERT_EQ(rendered.left(rendered.indexOf(QStringLiteral(" applied="))).toStdString(),
              unrendered.left(unrendered.indexOf(QStringLiteral(" applied="))).toStdString());
    // A verdict that applied nothing is unchanged.
    const Verdict plain = debayerAdvisorUnrendered(u);
    ASSERT_EQ(debayerAdvisorLogFields(u).toStdString(), debayerAdvisorLogFields(plain).toStdString());
}

// r12 (sol r7 B3): a clip that never reached the advice gets its record too, status=not-reached, nothing recommended.
TEST(DebayerAdvisor, ANotReachedVerdictNamesNoAnalysis)
{
    ClipFacts f;
    f.currentDebayer = kLmmse;
    const Verdict v = debayerAdvisorStatusVerdict(Status::NotReached, f, QStringLiteral("none"), true);
    ASSERT_EQ(std::string("status=not-reached current=LMMSE recommended=none confidence=none reason=none mismatch=0 iso=NA "
                          "dual_iso=off noise=NA edge_density=NA frames=0 analysis_ms=X rules=none "
                          "apply_requested=1 applied=0 used=LMMSE used_source=receipt"),
              maskMs(debayerAdvisorLogFields(v)).toStdString());
    ASSERT_FALSE(debayerAdvisorShouldApply(v, true));
}

TEST(DebayerAdvisor, TheStrideCapsTheQuadsVisited)
{
    ASSERT_EQ(1, debayerAdvisorStride(0, 0));
    ASSERT_EQ(1, debayerAdvisorStride(512, 512));
    const int w = 6144, h = 3456;
    const int quadsW = (w - 2) / 2, quadsH = h / 2;
    const int s = debayerAdvisorStride(quadsW, quadsH);
    ASSERT_TRUE(s > 1);
    const int64_t gw = (quadsW + s - 1) / s, gh = (quadsH + s - 1) / s;
    ASSERT_TRUE(gw * gh <= kDebayerAdvisorMaxQuads);
    const int64_t gwTighter = (quadsW + s - 2) / (s - 1), ghTighter = (quadsH + s - 2) / (s - 1);
    ASSERT_TRUE(gwTighter * ghTighter > kDebayerAdvisorMaxQuads);   // the smallest such stride
    std::vector<uint16_t> frame(static_cast<size_t>(w) * static_cast<size_t>(h), 4000);
    const FrameStats st = analyzeBayerFrame(frame.data(), w, h, kBlack, kWhite);
    ASSERT_TRUE(st.valid);
    ASSERT_TRUE(st.samplesVisited <= kDebayerAdvisorMaxQuads);
    ASSERT_TRUE(st.samplesVisited > kDebayerAdvisorMaxQuads / 2);
    ASSERT_EQ(0.0, st.noise);
    ASSERT_EQ(0.0, st.edgeDensity);
}

TEST(DebayerAdvisor, WideIntWhiteBlackLevelsDoNotOverflowNoiseSpan)
{
    const int w = 64, h = 64;
    const int maxWhite = std::numeric_limits<int>::max();
    const std::vector<uint16_t> frame = syntheticFrame(w, h, 4000.0, 200.0, 31u);
    const FrameStats st = analyzeBayerFrame(frame.data(), w, h, -2, maxWhite);
    ASSERT_TRUE(st.valid);
    ASSERT_TRUE(std::isfinite(st.noise));
    ASSERT_TRUE(st.noise > 0.0);
    const double expectedSpan = static_cast<double>(maxWhite) - (-2.0);
    ASSERT_NEAR(200.0 / expectedSpan, st.noise, 1e-6);

    const FrameStats extreme = analyzeBayerFrame(frame.data(), w, h, std::numeric_limits<int>::min(), maxWhite);
    ASSERT_TRUE(extreme.valid);
    ASSERT_TRUE(std::isfinite(extreme.noise));
    ASSERT_TRUE(extreme.noise > 0.0);
}

TEST(DebayerAdvisor, TheAnalysedFramesAreFirstMiddleLast)
{
    ASSERT_TRUE((std::vector<uint32_t>{ 0, 4, 9 }) == debayerAdvisorFrameIndices(1, 10, 10));
    ASSERT_TRUE((std::vector<uint32_t>{ 4, 6, 9 }) == debayerAdvisorFrameIndices(5, 10, 20));
    ASSERT_TRUE((std::vector<uint32_t>{ 0 }) == debayerAdvisorFrameIndices(1, 1, 10));
    ASSERT_TRUE((std::vector<uint32_t>{ 0, 1 }) == debayerAdvisorFrameIndices(1, 2, 10));
    ASSERT_TRUE((std::vector<uint32_t>{ 0, 2, 4 }) == debayerAdvisorFrameIndices(0, 0, 5));
    ASSERT_TRUE((std::vector<uint32_t>{ 0, 2, 4 }) == debayerAdvisorFrameIndices(1, 99, 5));
    ASSERT_TRUE(debayerAdvisorFrameIndices(1, 10, 0).empty());
    ASSERT_TRUE(debayerAdvisorFrameIndices(6, 5, 10).empty());
    ASSERT_TRUE(debayerAdvisorFrameIndices(11, 12, 10).empty());
}

TEST(DebayerAdvisor, TheShippedTableParsesFromTheRepoAndTheResource)
{
    QFile repo(repo_file_path(QStringLiteral("src/batch/DebayerAdvisorRules.json")));
    ASSERT_TRUE(repo.open(QIODevice::ReadOnly));
    QFile resource(QStringLiteral(":/debayer-advisor/DebayerAdvisorRules.json"));
    ASSERT_TRUE(resource.open(QIODevice::ReadOnly));
    const QByteArray repoBytes = repo.readAll();
    ASSERT_TRUE(repoBytes == resource.readAll());
    DebayerAdvisorRules r;
    QString error;
    ASSERT_TRUE(parseDebayerAdvisorRules(repoBytes, &r, &error));
    ASSERT_EQ(std::string("paper-v1"), r.id.toStdString());
    ASSERT_FALSE(r.calibrated);
    ASSERT_EQ(0.0015, r.noiseCleanMax);
    ASSERT_EQ(0.004, r.noiseNoisyMin);
    ASSERT_EQ(3200.0, r.isoNoisyMin);
    ASSERT_EQ(0.10, r.edgeDetailMin);
    ASSERT_EQ(4.0, r.edgeActivitySigmas);
    ASSERT_EQ(1.5, r.highConfidenceMargin);
    ASSERT_EQ(static_cast<int>(kAmaze), r.recommendClean);
    ASSERT_EQ(static_cast<int>(kLmmse), r.recommendNoisy);
    ASSERT_EQ(static_cast<int>(kAmaze), r.recommendDualIso);
}

TEST(DebayerAdvisor, TheLogFieldsAreExact)
{
    Verdict v;
    v.status = Status::Ok;
    v.current = kAmaze;
    v.recommended = kLmmse;
    v.confidence = Confidence::High;
    v.reason = QStringLiteral("noisy-flat-region");
    v.mismatch = true;
    v.iso = 6400;
    v.dualIso = 0;
    v.noise = 0.0061234567;
    v.edgeDensity = 0.012345;
    v.frames = 3;
    v.analysisMs = 17;
    v.rulesId = QStringLiteral("paper-v1");
    v.applyRequested = true;
    v.applied = true;
    v.used = kLmmse;
    v.usedSource = UsedSource::Advisor;
    ASSERT_EQ(std::string("status=ok current=AMaZE recommended=LMMSE confidence=high reason=noisy-flat-region mismatch=1 "
                          "iso=6400 dual_iso=off noise=0.006123 edge_density=0.0123 frames=3 analysis_ms=X rules=paper-v1 "
                          "apply_requested=1 applied=1 used=LMMSE used_source=advisor"),
              maskMs(debayerAdvisorLogFields(v)).toStdString());
    ASSERT_TRUE(debayerAdvisorLogFields(v).contains(QStringLiteral(" analysis_ms=17 ")));

    ClipFacts f = facts(64, 64, 0, 2, kRcd);
    const Verdict disabled = debayerAdvisorStatusVerdict(Status::Disabled, f, QStringLiteral("none"), false);
    ASSERT_EQ(std::string("status=disabled current=RCD recommended=none confidence=none reason=none mismatch=0 iso=NA "
                          "dual_iso=valid noise=NA edge_density=NA frames=0 analysis_ms=X rules=none "
                          "apply_requested=0 applied=0 used=RCD used_source=receipt"),
              maskMs(debayerAdvisorLogFields(disabled)).toStdString());
    f.currentDebayer = 42;
    const Verdict invalid = debayerAdvisorStatusVerdict(Status::RulesInvalid, f, QStringLiteral("invalid"), true);
    ASSERT_EQ(std::string("status=rules-invalid current=unknown recommended=none confidence=none reason=none mismatch=0 "
                          "iso=NA dual_iso=valid noise=NA edge_density=NA frames=0 analysis_ms=X rules=invalid "
                          "apply_requested=1 applied=0 used=unknown used_source=receipt"),
              maskMs(debayerAdvisorLogFields(invalid)).toStdString());
    ASSERT_EQ(std::string("error"), statusName(Status::Error).toStdString());
}
