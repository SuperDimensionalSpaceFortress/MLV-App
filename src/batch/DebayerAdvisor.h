#ifndef DEBAYERADVISOR_H
#define DEBAYERADVISOR_H

#include <QByteArray>
#include <QString>

#include <cstdint>
#include <functional>
#include <vector>

/* DEBAYER-ADVISOR-1: recommend a debayer for a clip from its own RAW frames -- the pure core.
 *
 * QtCore only; no mlv calls, no globals, no I/O: pure functions of their arguments, safe on any thread. The mlv adapter
 * (DebayerAdvisorClip.h) supplies the clip's facts and a frame provider; the headless rendered batch export is the one
 * caller in this slice. The rule table is DATA (DebayerAdvisorRules.json, schema mlvapp.debayer-advisor-rules.v1); the set
 * of algorithms never recommended (None, Simple, Bilinear) is a CODE invariant that no table can change. */
namespace debayeradvisor
{

/* ReceiptSettings::DebayerAlgorithm, by value (platform/qt/ReceiptSettings.h:16; a console test pins the equality). This
 * header does not include ReceiptSettings.h, so the core stays QtCore only. */
enum DebayerId
{
    kNone = 0,
    kSimple = 1,
    kBilinear = 2,
    kLmmse = 3,
    kIgv = 4,
    kAmaze = 5,
    kAhd = 6,
    kRcd = 7,
    kDcb = 8
};

/* "None", "Simple", "Bilinear", "LMMSE", "IGV", "AMaZE", "AHD", "RCD", "DCB" (the enumerator spellings); "unknown" for any
 * other id. debayerIdFromName is the exact inverse (case-sensitive); -1 for any other text. */
QString debayerName( int id );
int debayerIdFromName( const QString &name );
/* False for None, Simple and Bilinear (preview grade) and for an unknown id. */
bool debayerIsExportGrade( int id );

static const char *const kDebayerAdvisorRulesSchema = "mlvapp.debayer-advisor-rules.v1";

struct DebayerAdvisorRules
{
    QString id;
    bool calibrated = false;
    QString calibrationSource;
    double noiseCleanMax = 0.0;        // noise (sigma / (white - black)) at or below which a clip is clean
    double noiseNoisyMin = 0.0;        // noise at or above which a clip is noisy
    double isoNoisyMin = 0.0;          // ISO at or above which a clip above noiseCleanMax is noisy
    double edgeDetailMin = 0.0;        // edge density at or above which a clean clip is high-detail
    double edgeActivitySigmas = 0.0;   // a block is an edge block when mean|d| >= this * 1.128 * sigma
    double highConfidenceMargin = 0.0; // how far past a threshold a verdict must be to be high confidence
    int recommendClean = kAmaze;
    int recommendNoisy = kLmmse;
    int recommendDualIso = kAmaze;
};

/* Strict parse of the rule table. Refused (false, *error set, *rules untouched): JSON that is not an object; a schema
 * other than kDebayerAdvisorRulesSchema; an unknown key or a missing one (top level and "recommend"); an id that is not a
 * non-empty string; a number that is missing, not a number or not finite; a threshold that is not > 0 (edgeDetailMin may
 * be 0; highConfidenceMargin must be >= 1); noiseCleanMax >= noiseNoisyMin; a recommend value that is not an algorithm
 * name, or names None, Simple or Bilinear. */
bool parseDebayerAdvisorRules( const QByteArray &json, DebayerAdvisorRules *rules, QString *error );

struct FrameStats
{
    bool valid = false;
    double noise = 0.0;        // sigma / (white - black)
    double edgeDensity = 0.0;  // share of unclipped blocks whose activity is an edge's
    int samplesVisited = 0;    // quads visited
};

/* The stride s (>= 1) of the quad grid analyzeBayerFrame visits: the smallest s with ceil(quadsW / s) * ceil(quadsH / s)
 * <= kDebayerAdvisorMaxQuads. 1 for an empty grid. */
static const int64_t kDebayerAdvisorMaxQuads = int64_t( 1 ) << 18;
int debayerAdvisorStride( int quadsW, int quadsH );

/* One Bayer frame (w * h samples, row-major, in the same value domain as black and white).
 *   - Quads are the 2x2 Bayer cells at even (x, y); a quad is visited when it has the x + 2 neighbours its differences
 *     need (quadsW = (w - 2) / 2, quadsH = h / 2) and lies on the strided grid (every s-th quad in x and in y).
 *   - Each visited quad gives four same-colour horizontal differences d = p(x + 2, y) - p(x, y), one per channel.
 *   - Blocks are 8 x 8 visited quads. A block whose mean sample is >= 0.98 * white is clipped and skipped.
 *   - Activity of a block = mean |d| over its differences. flat = the lowest-activity quarter of the unclipped blocks
 *     (at least one; ties by block order). sigma = 1.4826 * median |d| over the flat blocks / sqrt(2);
 *     noise = sigma / (white - black).
 *   - edgeDensity = the share of unclipped blocks with activity > 0 and >= edgeActivitySigmas * 1.128 * sigma
 *     (1.128 sigma is mean |d| of pure noise).
 *   - Medians use nth_element on copies; the result is a pure function of the inputs.
 * valid = false (and nothing else set) for a null pointer, w or h <= 4, white <= black, or no unclipped block. */
FrameStats analyzeBayerFrame( const uint16_t *bayer, int w, int h, int black, int white,
                              double edgeActivitySigmas = 4.0 );

/* Fills *frame with frame frameIndex0 (0-based), w * h samples; false when it cannot. */
typedef std::function<bool( uint32_t frameIndex0, std::vector<uint16_t> *frame )> FrameProvider;

struct ClipFacts
{
    int width = 0;
    int height = 0;
    int black = 0;
    int white = 0;
    int iso = 0;                 // 0 (or less) = not recorded
    int dualIsoValidity = 0;     // llrawproc.h:803: 0 DISO_INVALID, 1 DISO_FORCED, 2 DISO_VALID
    uint32_t cutIn1 = 0;         // the 1-based receipt cut range, as the rendered runner resolved it
    uint32_t cutOut1 = 0;
    uint32_t totalFrames = 0;
    int currentDebayer = kAmaze; // the receipt's debayer
    /* r4 G1: true when the clip maps its samples through a CURV linearise table (mlvObject->linearise_lut non-null). The
     * samples are then in the table's output domain while black and white stay RAWI's, so the noise and clip estimates
     * are not trusted: the verdict is capped at Low with reason=curv-domain and is never applied. */
    bool curvDomain = false;
};

enum class Status
{
    Ok,
    Disabled,
    NoFrames,
    Geometry,
    RulesInvalid,
    Error,
    NotReached   // r13 (sol r7 B3): the clip failed before the advice ran (open, cut, Look Assist, job setup, preflight)
};

enum class Confidence
{
    None,
    Low,
    Medium,
    High
};

enum class UsedSource
{
    Receipt,
    Advisor
};

QString statusName( Status status );         // ok | disabled | no-frames | geometry | rules-invalid | error | not-reached
QString confidenceName( Confidence c );      // none | low | medium | high

struct Verdict
{
    Status status = Status::Error;
    int current = kAmaze;
    int recommended = -1;            // -1 = none
    Confidence confidence = Confidence::None;
    QString reason;                  // empty = none
    bool mismatch = false;
    int iso = 0;
    int dualIso = 0;                 // the dualIsoValidity it was given
    double noise = 0.0;
    double edgeDensity = 0.0;
    int frames = 0;                  // frames analysed
    qint64 analysisMs = 0;
    QString rulesId = QStringLiteral("none");
    bool applyRequested = false;
    bool applied = false;
    int used = kAmaze;               // the debayer the export renders with
    UsedSource usedSource = UsedSource::Receipt;
};

struct Recommendation
{
    int recommended = -1;
    Confidence confidence = Confidence::None;
    QString reason;
};

/* The decision, from the analysis (see the card): dual-ISO (FORCED or VALID) first, then noisy, clean, and the mid band.
 * In the clean band a detail-grade current (IGV, AMaZE, AHD, RCD, DCB) is kept as the recommendation (r4 G4); LMMSE and
 * the preview grades get the table's clean pick. In the mid band any export-grade current is kept.
 * Never returns None, Simple or Bilinear: a rule value that names one (only a hand-built table can) is replaced by AMaZE. */
Recommendation recommendDebayer( const DebayerAdvisorRules &rules, int current, int dualIsoValidity, int iso,
                                 double noise, double edgeDensity, int frames );

/* The 0-based frames analysed for a 1-based cut range [cutIn1, cutOut1] (0 = clip start / end; a cut-out past the clip
 * is the clip end), as the rendered frame loop iterates it (BatchRunner.cpp: frameIndex = cutIn - 1 .. cutOut - 1):
 * the first, middle and last, deduplicated, ascending. Empty when totalFrames is 0 or the range is empty. */
std::vector<uint32_t> debayerAdvisorFrameIndices( uint32_t cutIn1, uint32_t cutOut1, uint32_t totalFrames );

/* A verdict that analysed nothing: status, no recommendation, the receipt's debayer used. r13 (sol r7 B2): a CURV clip's
 * facts (facts.curvDomain) give confidence=low reason=curv-domain here too, so every verdict built from a CURV clip's facts
 * (geometry, no-frames, error, disabled, rules-invalid, ok) carries the documented pair; none of them is ever applied. */
Verdict debayerAdvisorStatusVerdict( Status status, const ClipFacts &facts, const QString &rulesId, bool applyRequested );

/* r13 (sol r7 B1): the verdict as it stands before any frame was rendered with it: the same advice (status,
 * recommendation, confidence, reason, mismatch, measurements), but applied=false and used=current, used_source=receipt.
 * The rendered runner hands this back until the advisor's pick has rendered a frame the encoder took, so a render refused
 * before that (grade exit 5, a cancel, a plan, partial, encoder or buffer failure) never claims the advisor's debayer. */
Verdict debayerAdvisorUnrendered( const Verdict &verdict );

/* The whole advice for one clip. Geometry (w or h <= 4, white <= black) gives status=geometry without asking the
 * provider. A provider that returns false or a frame of another size than w * h is skipped, as is a frame with no
 * unclipped block; no good frame gives status=no-frames. std::bad_alloc gives status=error. noise and edgeDensity are
 * the medians over the good frames (two: their mean). facts.curvDomain caps an ok verdict at Low with reason=curv-domain
 * (r4 G1), so it is never applied. */
Verdict adviseDebayer( const ClipFacts &facts, const FrameProvider &provider, const DebayerAdvisorRules &rules,
                       bool applyRequested );

/* applyRequested && status ok && mismatch && current is a known debayer id (None..DCB; an out-of-range receipt value is
 * left for ReceiptGradeApplier::applyGrade to refuse) && recommended is export grade (never None, Simple or Bilinear) &&
 * confidence medium or high. BatchRunner calls it again on the verdict it got, so the receipt's debayer is replaced only on this rule. */
bool debayerAdvisorShouldApply( const Verdict &verdict, bool applyRequested );

/* The [BATCH] DEBAYER_ADVISOR fields, space separated, no leading space:
 * status=<ok|disabled|no-frames|geometry|rules-invalid|error|not-reached> current=<name> recommended=<name|none>
 * confidence=<high|medium|low|none> reason=<token|none> mismatch=<0|1> iso=<int|NA> dual_iso=<valid|forced|off>
 * noise=<6 decimals|NA> edge_density=<4 decimals|NA> frames=<n> analysis_ms=<n> rules=<id> apply_requested=<0|1>
 * applied=<0|1> used=<name> used_source=<receipt|advisor>
 * noise and edge_density are NA when no frame was analysed; iso is NA when not recorded. */
QString debayerAdvisorLogFields( const Verdict &verdict );

} // namespace debayeradvisor

#endif // DEBAYERADVISOR_H
