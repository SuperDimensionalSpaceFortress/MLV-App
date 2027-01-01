#ifndef LOOKASSISTANALYSIS_H
#define LOOKASSISTANALYSIS_H

#include <QString>
#include <QStringList>
#include <QVector>

#include <climits>
#include <functional>
#include <vector>

/* Look Assist scene analysis, classification and preset math -- the ONE implementation.
 *
 * Consumers: the GUI's MainWindow (whose output drives both the CPU and the CUDA/GL display
 * paths, because Look Assist only ever writes the eight receipt sliders) and the headless
 * ReceiptApplier. Nothing here depends on the render backend, so CPU and CUDA cannot diverge
 * on the scene class or the white-balance decision. Pure functions of their arguments; no I/O,
 * no globals, safe on a worker thread. */
namespace lookassist
{

enum class LookAssistScene
{
    Night,
    ArtificialLights,
    Shade,
    BrightSun
};

struct LookAssistStats
{
    double median = 0.0;
    double p05 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double clipLow = 0.0;
    double clipHigh = 0.0;
    // Fraction of pixels where any single RGB channel is clipped (>= 254): catches single-channel highlight
    // clipping (e.g. R=255, G=220, B=220) whose luma sits below clipHigh (>= 252).
    double channelClipHigh = 0.0;
    // Share of samples with any channel above video white (235): a saturated single-channel clip has a low luma.
    double aboveVideoWhite = 0.0;
    double dynamicRange = 0.0;
    double medianR = 0.0;
    double medianG = 0.0;
    double medianB = 0.0;
    double balanceR = 0.0;
    double balanceG = 0.0;
    double balanceB = 0.0;
    int balanceSamples = 0;
    double visibleMeanR = 0.0;
    double visibleMeanG = 0.0;
    double visibleMeanB = 0.0;
    int visibleSamples = 0;
    double greenArtifactRatio = 0.0;
    double greenArtifactMeanAxis = 0.0;
    int greenArtifactSamples = 0;
    double magentaArtifactRatio = 0.0;
    double magentaArtifactMeanAxis = 0.0;
    int magentaArtifactSamples = 0;
    // Measured chroma artifact ratios copied from the processed colour analysis thumbnail (even when
    // balanceSamples < minColorBalanceSamples, so saturated night-neon frames with few neutral pixels
    // cannot bypass night-neon exposure caps).
    double processedGreenArtifactRatio = 0.0;
    double processedMagentaArtifactRatio = 0.0;
    // Scene-referred brightness from the camera's recorded exposure (ISO 100 equivalent EV).
    // Display statistics alone cannot tell an under-exposed daylight clip from a night scene.
    bool hasSceneEv100 = false;
    double sceneEv100 = 0.0;
    // No aperture recorded (a manual lens: LENS.aperture = 0) but ISO and shutter are: EV100 at f/1.0, a LOWER BOUND of
    // the scene's EV100 (a real aperture only raises it). Never set together with hasSceneEv100, which keeps its meaning.
    bool hasSceneEv100Bound = false;
    double sceneEv100Bound = 0.0;
    // Dual ISO: stops from the recorded ISO up to the more sensitive recovery ISO (decoded DISO), 0 when there is none.
    double sceneRecoveryStops = 0.0;
    // Fraction of pixels in the mid-tone band (luma 40..215): "a lit picture", not "a dark field
    // with a small bright region".
    double midtoneFraction = 0.0;
    // The RENDERED picture, at the exposure the daylight verdict would apply, is a lit daylight picture (set only by
    // resolveLookAssistScene). The recorded exposure alone is NOT proof of daylight: a night moon
    // shot at ISO 200, 1/500 s, f/7.1 records EV100 13.6 over a black sky.
    bool daylightPictureEvidence = false;
    // A window-lit interior: a flat-floor "night" verdict with no recorded exposure whose own neutral-patch solve
    // is daylight and verifies on the picture (set only by resolveLookAssistWindowLitInterior). Daylight evidence
    // in its own right; see lookAssistSceneIsDaylight.
    bool windowLitInteriorEvidence = false;
    // A manual-lens (aperture = 0, cinema shutter / base ISO: ev100_bound >= 5.0) flat-floor clip whose lifted
    // processed picture is a lit daylight scene with non-warm (daylight-locus) colour (set only by
    // resolveLookAssistManualLensDaylight). Daylight evidence in its own right; see lookAssistSceneIsDaylight.
    bool manualLensDaylightEvidence = false;
    // The clip's recorded (as-shot) white balance, mapped to the app's temperature / tint controls
    // (tint in receipt units). Only a PRIOR: used when no neutral patch can be trusted.
    bool hasAsShotWb = false;
    int asShotTemperature = 6000;
    int asShotTint = 0;
    // The thumbnail used whole-image medians because the neutral histogram
    // had too little support. Keep those medians for scene analysis only.
    bool balanceFromWholeImage = false;
    int neutralMidtoneSamples = 0;
    // An independently filtered subset cannot be compared to another frame.
    bool independentNeutralSubset = false;
};

struct LookAssistPreset
{
    int exposure = 0;
    int contrast = 0;
    int pivot = 75;
    int shadows = 0;
    int highlights = 0;
    // The ETTR sky recovery laid over the two sliders above (false for every other frame): its targets, and what the sliders
    // held without it. lookAssistApplyFlavorDeltas reads them, so a flavor laid over later does not undo the recovery.
    bool ettrSkyRecovery = false;
    int ettrSkyTargetShadows = 0;
    int ettrSkyTargetHighlights = 0;
    int shadowsWithoutEttrSky = 0;
    int highlightsWithoutEttrSky = 0;
    int vibrance = 0;
    int temperatureDelta = 0;
    int tintDelta = 0;
    // Keep the metering decision when the GUI overlays a flavor after its WB pass.
    bool protectNightShadows = false;
    // Dynamic is on for this grade. The night protection above, the wider tungsten retry and the baseline balance attempt run only
    // then; without it a grade has the values and the renders it had before Dynamic.
    bool dynamicLook = false;
    // One of those steps applied, or would have applied with Dynamic on: the other mode grades this picture differently.
    bool dependsOnDynamic = false;
    bool dynamicStep() { dependsOnDynamic = true; return dynamicLook; }
};

struct LookAssistAutoWhiteBalancePatch
{
    bool valid = false;
    int thumbnailX = -1;
    int thumbnailY = -1;
    int rawX = -1;
    int rawY = -1;
    int downscaleFactor = 1;
    double luma = 0.0;
    double chroma = 0.0;
    double greenAxis = 0.0;
    double blueAmberAxis = 0.0;
    double score = -1.0e9;
};

QString lookAssistSceneName( LookAssistScene scene );

/* rgb = interleaved 8-bit RGB thumbnail of width*height pixels. */
LookAssistStats analyzeLookAssistThumbnail( const unsigned char *rgb, int width, int height );
// Dynamic sampling uses the same midtone support for its cast gate and residual.
LookAssistStats analyzeDynamicLookAssistThumbnail( const unsigned char *rgb, int width, int height );

/* EV at ISO 100 = log2( N^2 / t ) - log2( ISO / 100 ), from the MLV EXPO/LENS blocks
 * (iso, shutter in microseconds, f-number * 100). False when any value is missing/zero. */
bool lookAssistSceneEv100( double isoValue, double shutterMicroseconds, double apertureTimes100, double *ev100 );
/* recoveryIsoValue = the decoded dual-ISO recovery ISO (ReceiptApplier::lookAssistRecoveryIso; 0 = none). With no aperture but ISO and shutter recorded, the stats
 * get the f/1.0 lower bound instead (hasSceneEv100Bound); the recorded EV100 is computed exactly as before. */
void lookAssistSetSceneEv100( LookAssistStats *stats,
                              double isoValue,
                              double shutterMicroseconds,
                              double apertureTimes100,
                              double recoveryIsoValue = 0.0 );

/* ---- The aperture lower bound (LOOK-ASSIST-M16-NOT-NIGHT-1) ----
 * Night scenes are EV100 ~0-5, lit night interiors ~5-7. A clip whose f/1.0 bound is at least 7 is therefore not
 * night whatever lens was on it. The bound uses the RECORDED ISO, the same ISO the recorded EV100 uses for every other
 * clip (dual ISO included). Dual ISO: the recovery rows are the same light with more gain, so a scene exposed for them
 * could be up to the recovery stops darker; the bound minus those stops must still be above the dark-night band (>= 5).
 * M16-1243: ISO 100, 1/1357 s -> bound 10.4; a 4-stop recovery would leave 6.4, still >= 5. */
static const double kLookAssistNotNightEv100 = 7.0;
static const double kLookAssistDarkNightEv100 = 5.0;
bool lookAssistExposureBoundExcludesNight( const LookAssistStats &stats );

/* The recorded exposure is bright enough for daylight (open shade ~12, overcast ~13, sun ~15; lit
 * interiors <= ~10). NECESSARY, never sufficient: see lookAssistSceneIsDaylight. */
bool lookAssistExposureIsDaylightBright( const LookAssistStats &stats );

/* Daylight = bright recorded exposure AND the rendered picture agrees, or a verified window-lit interior. */
bool lookAssistSceneIsDaylight( const LookAssistStats &stats );

/* Daylight and not a scene class that excludes it. Every daylight-only rule below keys on this. */
bool lookAssistIsDaylightScene( const LookAssistStats &stats, LookAssistScene scene );

/* The legacy verdict is Night / ArtificialLights, the RAW thumbnail is a flat floor (so it cannot
 * speak), and the exposure is daylight-bright: the picture has to be consulted. */
bool lookAssistDaylightNeedsPictureEvidence( const LookAssistStats &stats, LookAssistScene legacyScene );

/* The first of the three NON-picture conjuncts of lookAssistDaylightNeedsPictureEvidence that fails, in the
 * order they are tried (recorded exposure daylight-bright, RAW thumbnail a flat floor, legacy verdict
 * Night / ArtificialLights); Open when all three hold and only the rendered picture is left to decide.
 * lookAssistDaylightNeedsPictureEvidence is built on this, so the log and the decision cannot disagree. */
enum class LookAssistDaylightGate
{
    Exposure,
    FlatFloor,
    Legacy,
    Open
};
LookAssistDaylightGate lookAssistDaylightGate( const LookAssistStats &stats, LookAssistScene legacyScene );

/* Observation only (LOOK-ASSIST-DIAG-LOGGING-1): which branch of the GUI's night post-balance walk produced the
 * final balance. None = the walk made no change (or did not run). A branch is recorded only when it CHANGED the
 * balance: the recovery table is Recovery only when it adopted a candidate, never merely because it was entered. */
enum class LookAssistPostWalkBranch
{
    None,
    Steps,
    Cleanup,
    Recovery
};

/* What a consumer knows about HOW the verdict and balance were reached, handed to
 * lookAssistDecisionLogFields. Defaults are the headless applier's: no picture asked, no walk, no playback scale; the
 * display meter runs at every scale in both consumers, so each sets displayMeterRan when it produced samples. */
struct LookAssistDecisionTrace
{
    bool pictureEvidenceAsked = false;                       // a render callback was given to resolveLookAssistScene
    bool postWalkRan = false;                                // the night post-balance walk was entered
    LookAssistPostWalkBranch postWalkBranch = LookAssistPostWalkBranch::None;
    int recoveryTemperatureDelta = 0;                        // the pair the recovery table ADOPTED (Recovery only)
    int recoveryTintDelta = 0;
    bool displayMeterRan = false;                            // the display-space exposure meter produced samples
    int playbackScaleFactor = 0;                             // effective playback scale (0 = not applicable)
    QString surfaceSearch = QStringLiteral("not-run");       // the verified-surface balance search (LookAssistWindowLitCheck)
    int surfaceSearchTemperature = 0;                        // the balance it found (converged only)
    int surfaceSearchTint = 0;
};

/* The walk's branch bookkeeping, kept pure so the GUI walk and the unit tests run the very same code. Call in walk
 * order. Each records its branch only when that branch changed the balance; a branch that ran and changed nothing
 * leaves the earlier branch (and its pair) standing. */
void lookAssistTraceWalkSteps( LookAssistDecisionTrace *trace, bool stepsAdjustedBalance );
void lookAssistTraceWalkCleanup( LookAssistDecisionTrace *trace );   // call where the cleanup raised the tint
void lookAssistTraceWalkRecovery( LookAssistDecisionTrace *trace, bool candidateAdopted,
                                  int temperatureDelta, int tintDelta );

/* daylight_gate value: window | exposure | flatfloor | legacy | picture | pass | n/a, for the stats AFTER
 * resolveLookAssistScene (and resolveLookAssistWindowLitInterior). window = a verified window-lit interior (see there);
 * pass = the rendered picture corroborated daylight; picture = every other conjunct held
 * and the picture did not (or could not) say so; n/a = every other conjunct held and no picture was asked for
 * (the master pass). An earlier failing conjunct is reported whether or not a picture was asked for. */
QString lookAssistDaylightGateName( const LookAssistStats &resolved, bool pictureEvidenceAsked );

/* The fields appended to the end of the Look Assist result log lines, space separated, no leading space:
 *   has_ev100=0|1 ev100=(3 decimals, truncated not rounded so it never reads 11 below the gate's 11.0, or NA) daylight_gate=(see above) post_walk_ran=0|1
 *   post_walk_branch=(none, steps, cleanup or recovery) post_walk_recovery=(temp delta, slash, tint delta; NA unless
 *   recovery) display_meter_ran=0|1 playback_scale=(n or NA)
 *   ev100_bound=(the f/1.0 lower bound, 3 decimals truncated, or NA) ev100_source=(recorded, aperture_bound or none)
 *   surface_search=(not-run, converged, not-converged or unverifiable) surface_search_balance=(temp/tint, or NA)
 * Pure; reads nothing it was not given. */
QString lookAssistDecisionLogFields( const LookAssistStats &resolved, const LookAssistDecisionTrace &trace );

/* The display meter's answer from EVERY frame it rendered, up to three (ReceiptApplier::lookAssistDisplayMeter; the GUI
 * and batch call that one meter). The meter READS a frame whose median is above 0; a black frame is rendered but not read.
 * median, p95 and p99 are each sorted on their own over the read frames, and the element at index n / 2 is taken: the
 * middle of three, the upper of two. The clip share (aboveVideoWhite) is the LARGER of two such medians, one over the read
 * frames and one over every rendered frame. So a frame skipped as black still counts its clipped pixels (r4 adversary A1:
 * two clipped black-median frames of three withhold the lift), and a clean black frame never dilutes the clip of a frame
 * the meter reads. When every rendered frame is read, one clipped frame of three does not withhold the median-one lift,
 * two do, and one of two does. The fields are independent, so the p99 and the clip share can come from different frames.
 * p05 is the median. No read frame (or count <= 0) returns default stats, median 0. Pure. */
LookAssistStats lookAssistDisplayMeterAggregate( const LookAssistStats *rendered, int count );

/* The display_meter log fields, shared by the GUI (look_assist.display_meter) and batch ([BATCH] LOOK_ASSIST
 * display_meter) lines, space separated:
 *   samples=n robust_median=(1 decimal) robust_p95=(1 decimal) robust_p99=(1 decimal)
 *   above_video_white=(the aboveVideoWhite fraction, 10 decimals) frame=n
 * above_video_white is what the median-one lift's 0.002 gate reads. It is one frame's k / N (N = thumbnail pixels), which
 * is either exactly 0.002 or at least 1 / (500 N) away from it, so 10 decimals print it on the correct side of
 * 0.0020000000 for any N below 4e7 (r4 adversary A2: 101 / 50499 printed 0.002000 at 6 decimals). Pure. */
QString lookAssistDisplayMeterLogFields( int samples, const LookAssistStats &meter, int frame );

/* The picture rendered at the exposure the daylight verdict would apply (the Shade preset's lift) is a
 * lit daylight picture: mostly mid-tones around a mid median, not a dark field with a small bright
 * region. The tracked fixture renders median 77-147 with 95-99 % mid-tones at its lift; a moon over a
 * black sky stays almost entirely below luma 40 whatever the lift. */
bool lookAssistPictureCorroboratesDaylight( const LookAssistStats &processedAtPlannedExposure );

/* Without picture evidence the classification is exactly the legacy one. */
LookAssistScene classifyLookAssistScene( const LookAssistStats &stats );

/* True for a clean bright high-key scene (snow, white studio, bright neutral highlights with very low
 * highlight clipping) that should preserve bright luminance instead of being crushed as overexposed BrightSun. */
bool lookAssistIsHighKeyScene( const LookAssistStats &stats,
                               const LookAssistStats *colorStats = nullptr,
                               const LookAssistStats *displayStats = nullptr );

/* True for a frame underexposed on purpose to protect a bright sky (ETTR): dark mid-tones under bright, unclipped
 * highlights. Never for Night, ArtificialLights, a window-lit interior, a high-key frame, a floor-lifted or flat-noise
 * thumbnail, or a recorded EV100 below 11. The luma is the display meter's when its median is not 0, else the RAW
 * thumbnail's: 16 < median <= 72, 190 <= p99 <= 245, p95 - median >= 80, no clipping (clipHigh and aboveVideoWhite <= 0.002,
 * channelClipHigh <= 0.005, on both). Then either
 *   B: p95 >= 140 (a broad sky), or
 *   A: median <= 40, the recorded EV100 or its f/1.0 bound is at least 11, AND daylightPictureEvidence.
 * The bound is used only here; it does not open lookAssistExposureIsDaylightBright. resolveLookAssistScene asks for picture
 * evidence only behind that gate, so today a clip with a bound and no recorded aperture does not reach A. */
bool lookAssistIsEttrSkyProtectedScene( LookAssistScene scene,
                                        const LookAssistStats &stats,
                                        const LookAssistStats *displayStats = nullptr,
                                        bool floorLiftedNight = false,
                                        bool flatNoiseFloor = false,
                                        bool highKeyScene = false );

struct LookAssistEttrSkyRecovery
{
    bool applied = false;
    int targetHighlights = 0;   // -35 .. -50
    int targetShadows = 0;      // +16 .. +30
};

/* The recovery of such a frame, stronger the darker its mid-tones are; applied = false for every other frame.
 * presetForLookAssistScene lays it after the flavor and uses each target only where the preset does not already pull harder:
 * it never lowers shadows and never raises highlights. In BrightSun it uses min( targetShadows, 6 ), that scene's own cap. */
LookAssistEttrSkyRecovery lookAssistComputeEttrSkyRecovery( LookAssistScene scene,
                                                            const LookAssistStats &stats,
                                                            const LookAssistStats *displayStats = nullptr,
                                                            bool floorLiftedNight = false,
                                                            bool flatNoiseFloor = false,
                                                            bool highKeyScene = false );

/* Render the processed thumbnail at an absolute exposure (stops) and return its statistics. */
typedef std::function<bool( double exposureStops, LookAssistStats *processedStats )> LookAssistRenderFn;

/* classifyLookAssistScene plus the one picture check: when the exposure says daylight but the flat
 * RAW thumbnail cannot confirm it, the processed picture is rendered at the exposure the daylight
 * verdict would apply and must corroborate; otherwise the legacy verdict (night rescue included) stands. Sets
 * stats->daylightPictureEvidence. The same call for GUI and headless, CPU and CUDA. */
LookAssistScene resolveLookAssistScene( LookAssistStats *stats, const LookAssistRenderFn &renderProcessed );

void lookAssistSetAsShotWhiteBalance( LookAssistStats *stats, bool valid, int temperature, int tint );

/* Colour-temperature / tint window a solved white balance is clamped into (clamped, never rejected).
 * Daylight scenes (recorded exposure AND the rendered picture agree) cannot be tungsten: below 4800 K or past +10 tint a
 * "neutral patch" is not neutral. The warm end is the slider's own 10000 K: open shade under a blue
 * sky is legitimately 7500-10000 K, and the tracked daylight fixture's neutral deck solves at
 * 9990 K / tint -35 (a 7500 K ceiling left the deck at Lab chroma 17 against 4.8 at the solution).
 * Other scenes keep the full range, exactly as before. Tint is in receipt units (tenths). */
struct LookAssistWhiteBalanceBounds
{
    int minTemperature = 2000;
    int maxTemperature = 10000;
    int minTint = -100;
    int maxTint = 100;
};
LookAssistWhiteBalanceBounds lookAssistWhiteBalanceBounds( const LookAssistStats &stats, LookAssistScene scene );
void lookAssistClampWhiteBalance( const LookAssistWhiteBalanceBounds &bounds, int *temperature, int *tint );

/* A daylight clip whose white balance was solved from a neutral patch of the RENDERED picture applies
 * that solution undamped (clamped into the daylight bounds). The generic damping hedges a patch that
 * is not quite neutral by pulling only part of the way, which left the daylight deck lavender
 * (8594 K / -23 against the solved 9990 K / -35). Non-daylight scenes and raw-thumbnail patches keep
 * the damping exactly as before. */
bool lookAssistDaylightSolveIsUndamped( const LookAssistStats &stats, LookAssistScene scene, bool solvedOnProcessedPicture );

/* The as-shot white balance of a corroborated daylight clip, clamped into the daylight bounds. It is only the
 * START of the render-based refinement (the unstepped BASE picture is rendered there; see
 * LookAssistWhiteBalanceRequest::renderBalance), never an answer: with no verified surface the balance is
 * master's (LookAssistWhiteBalanceResolution::legacyBalance). */
bool lookAssistAsShotPrior( const LookAssistStats &stats, LookAssistScene scene, int *temperature, int *tint );

/* The RAW thumbnail is a flat floor (dual-ISO/raw preview lift): unusable for colour, any scene. */
bool lookAssistIsFlatFloorRawThumbnail( const LookAssistStats &stats );
/* Flat floor AND night: the night-only exposure/shadow rescue. Stays night-only. */
bool lookAssistIsFloorLiftedNightThumbnail( LookAssistScene scene, const LookAssistStats &stats );
/* Colour must come from the rendered (processed) picture: the RAW thumbnail is a flat floor AND the scene
 * is night (the rescue) or a corroborated daylight picture; every other scene keeps the raw-thumbnail balance. */
bool lookAssistShouldAnalyzeProcessedColor( LookAssistScene scene, const LookAssistStats &stats );
/* When a flat-floor Dual-ISO Night clip's unlifted processed thumbnail is too dark for reliable colour balance or
 * neutral-patch search (fewer than minBalanceSamples above luma 20, or p95 < 70), returns an analysis-only
 * exposure lift in stops (0.5..maxLiftStops) to bring the processed thumbnail into readable midtones without
 * clipping highlights. Requires a flat RAW floor + Dual-ISO recovery stops (>= 2.0) and real non-noise image
 * signal (p95 > 8, not near-black lens-cap noise). Returns 0.0 otherwise. */
double lookAssistFlatFloorColorAnalysisLiftStops( const LookAssistStats &rawStats,
                                                  const LookAssistStats &unliftedProcessed,
                                                  int minBalanceSamples,
                                                  double maxLiftStops = 3.0 );
/* True when the lifted colour-analysis thumbnail actually gained usable neutral-balance coverage (never adopts
 * a lifted near-black noise frame on p95 movement alone). Shared by GUI and headless. */
bool lookAssistShouldAdoptLiftedColorAnalysis( const LookAssistStats &unliftedProcessed,
                                               const LookAssistStats &liftedProcessed,
                                               int minBalanceSamples );
/* Copies measured green/magenta chroma artifact ratios from a rendered processed colour thumbnail onto rawStats
 * whenever the render has sufficient visible pixels (luma >= 12), even if neutral balanceSamples are sparse. */
void lookAssistSetProcessedChromaStats( LookAssistStats *rawStats,
                                        bool processedRendered,
                                        const LookAssistStats &processedStats,
                                        int minVisibleSamples );
bool lookAssistIsFlatNoiseFloorThumbnail( LookAssistScene scene, const LookAssistStats &stats );
int lookAssistExposureForTarget( double sourceValue, double targetValue, int fallback );
bool lookAssistHasNeutralBalanceSamples( const LookAssistStats &stats );
int lookAssistAutoTintCap( LookAssistScene scene, bool processedFloorLiftedBalance );

/* 8-bit raw-thumbnail ceiling corresponding to 85% linear headroom between rawBlack and rawWhite
 * (for bitDepth in 8..16). Any raw-thumbnail pixel whose max RGB channel meets or exceeds this ceiling
 * is clipped or near-clipped at the sensor/Dual-ISO saturation level (where R==G==B fakes chroma==0
 * and slams the raw WB solver to 2300 K) and must not be picked as a neutral WB patch.
 * Returns 255.0 when raw levels or bit depth are invalid/unavailable. */
double lookAssistRawThumbnailWhiteCeiling8Bit( int rawBlack, int rawWhite, int bitDepth );

LookAssistAutoWhiteBalancePatch findLookAssistAutoWhiteBalancePatch( const unsigned char *rgb,
                                                                     int width,
                                                                     int height,
                                                                     int downscaleFactor,
                                                                     int rawWidth,
                                                                     int rawHeight,
                                                                     double maxChannelCeiling = 255.0 );

/* Relaxed indoor-fluorescent patch search: admits neutral-under-fluorescent surfaces whose G channel is
 * elevated (greenAxis up to +42) while R and B stay close. Used only by verified rendered-picture
 * fluorescent refinement, never for unverified outdoor daylight patches. */
LookAssistAutoWhiteBalancePatch findLookAssistFluorescentWhiteBalancePatch( const unsigned char *rgb,
                                                                            int width,
                                                                            int height,
                                                                            int downscaleFactor,
                                                                            int rawWidth,
                                                                            int rawHeight );

/* Map a thumbnail-derived patch coordinate into unrotated sensor coordinates for processingFindWhiteBalance.
 * Processed thumbnails crop to ((rawWidth / downscaleFactor) * downscaleFactor) before rotating 180 degrees
 * when processing->transformation == TR_ROT180, whereas RAW thumbnails and processingFindWhiteBalance operate
 * in unrotated sensor coordinates. */
void lookAssistMapPatchToRawSolveCoords( int rawX,
                                         int rawY,
                                         int rawWidth,
                                         int rawHeight,
                                         bool rotated180,
                                         int *outRawX,
                                         int *outRawY,
                                         int downscaleFactor = 1 );

bool lookAssistAutoWhiteBalanceSolutionIsStable( const LookAssistAutoWhiteBalancePatch &patch,
                                                 int baseTemperature,
                                                 int baseTint,
                                                 int candidateTemperature,
                                                 int candidateTint,
                                                 bool daylightSolve = false );

double lookAssistAutoWhiteBalanceDampingFactor( const LookAssistAutoWhiteBalancePatch &patch,
                                                int baseTemperature,
                                                int baseTint,
                                                int candidateTemperature,
                                                int candidateTint,
                                                LookAssistScene scene );

/* A daylight solve skips the generic two-axis-swing rejection, so the PATCH itself must be a surface
 * that can be neutral under daylight: near-neutral (chroma <= 9 % of luma, at least 10) and not on the
 * blue sky / water locus (|B-R| <= 20). A pale-blue patch solved to neutral drags the picture to the
 * warm / green rail (10000 K / tint -35). The tracked deck patch is chroma 12-13 at luma 200-209,
 * B-R +12..13. */
bool lookAssistDaylightPatchIsNeutralEnough( const LookAssistAutoWhiteBalancePatch &patch );

/* The slider ranges the receipt controls live in (MainWindow.ui; a test pins the equality). */
static const int kLookAssistTemperatureMin = 2000;
static const int kLookAssistTemperatureMax = 10000;
static const int kLookAssistTintMin = -100;
static const int kLookAssistTintMax = 100;

/* How far the rendered picture is from neutral: the post-balance score the sync path has always used
 * to keep or revert a refinement step (green axis, half the blue-amber axis, the visible-green axis,
 * green-artifact area). Lower is better. ONE definition for every consumer. */
double lookAssistBalanceScore( const LookAssistStats &rendered );

/* A rendered picture: the 8-bit RGB thumbnail of the planned look at a white balance, and its statistics.
 * downscaleFactor is the thumbnail's factor against the RAW frame (the neutral-patch search needs it). */
struct LookAssistRenderedPicture
{
    LookAssistStats stats;
    std::vector<unsigned char> rgb;
    int width = 0;
    int height = 0;
    int downscaleFactor = 1;
};

/* Render the planned look at a white balance (exposure and white balance only, at the preset's stops
 * without the display offset) on a private clone. temperature in K, tint in receipt units (tenths).
 * Supplied by the consumer that owns the live picture (GUI sync on the UI thread, headless); the daylight
 * refinement only ever asks it questions about the picture, always at the exposure the look is about to
 * apply. The thumbnail geometry is the same for every call, so a pixel is the same surface in every render. */
typedef std::function<bool( double exposureStops, int temperature, int tint, LookAssistRenderedPicture *picture )> LookAssistRenderBalanceFn;

/* The narrowing switch (hub ruling): false = a corroborated daylight scene with no trusted patch gets MASTER's
 * balance (its colour-balance default plus, in the GUI, its legacy post-balance walk) and renders nothing
 * extra; an initial patch is then not verifiable either, so that clip is master's too (master's damped solve).
 * Flip it to land only the states proven no worse than master. */
static const bool kLookAssistRefineDaylightWithoutPatch = true;

/* The switch as every consumer reads it: the constant, which the environment variable
 * MLVAPP_LOOK_ASSIST_REFINE_DAYLIGHT=0 may also turn OFF (never on). The narrowing exit is then measurable in
 * the real app and in the headless applier without a rebuild. LookAssistWhiteBalanceRequest takes its default
 * from here, so a test can drive both settings per request. */
bool lookAssistRefineDaylightWithoutPatchEnabled();

/* ---- The ONE white-balance decision: solve -> stability -> damping -> refine -> master fallback -> clamp. ----
 * GUI sync, GUI async and the headless applier all call this and nothing else; none of them
 * contains the sequence. The caller supplies only what differs between them: the solver (the live
 * one on the UI thread, the isolated one on the worker) and the control ranges. */
struct LookAssistWhiteBalanceRequest
{
    const LookAssistStats *stats = nullptr;
    // Optional processed colour-thumbnail stats when colour analysis ran on the processed picture
    // (used by indoor fluorescent candidacy on flat-floor RAW clips).
    const LookAssistStats *colorStats = nullptr;
    LookAssistScene scene = LookAssistScene::Shade;
    LookAssistAutoWhiteBalancePatch patch;
    bool solvedOnProcessedPicture = false;
    int baseTemperature = 6000;
    int baseTint = 0;
    int minTemperature = kLookAssistTemperatureMin;
    int maxTemperature = kLookAssistTemperatureMax;
    int minTint = kLookAssistTintMin;
    int maxTint = kLookAssistTintMax;
    // RAW frame size (the neutral-patch search maps thumbnail pixels back to RAW coordinates).
    int rawWidth = 0;
    int rawHeight = 0;
    // When set, a corroborated daylight scene WITHOUT a trusted neutral patch is balanced from the
    // RENDERED picture: the picture is stepped until it has neutral samples, the same patch search and
    // solver run on it, every candidate surface is also judged on the unstepped base picture, and the result
    // is verified on that same surface at the solution. Unset (or nothing acquired) = master's balance.
    LookAssistRenderBalanceFn renderBalance;
    // The same measure-only render at the DISPLAY's levels (LOOK-ASSIST-M16-CAST-1): the levels the display shows and
    // the neutral-patch solve reads (#259), where a window-bright surface is not clamped at the clip white. Only the
    // window-lit check asks it, after its verdict, about the balance it applies. Unset = the clip-level answer stands.
    LookAssistRenderBalanceFn renderDisplayBalance;
    // Measure-only display-level render dedicated to indoor-tungsten refinement (Night / ArtificialLights with cool
    // base WB and no neutral patch): renders at the planned display exposure (preset->exposure / 100.0 + 1.2) so
    // tungsten-lit white surfaces stay inside [70, 220] on Dual-ISO without touching window-lit's renderDisplayBalance.
    LookAssistRenderBalanceFn renderTungstenBalance;
    // The exposure (in receipt units) the colour analysis pictures are rendered at when it is not the exposure that
    // gets applied: the daylight neutral-patch gates were calibrated on the picture at the scene's own lift, and the
    // display-space meter then sets the exposure that is applied (a different, usually lower, one). Unset
    // (kLookAssistNoAnalysisExposure) = the preset's own exposure.
    static constexpr int kLookAssistNoAnalysisExposure = -100000;
    int analysisExposure = kLookAssistNoAnalysisExposure;
    // Analysis-only exposure lift (stops above processing->exposure_stops) applied when rendering the processed
    // colour thumbnail for a dark flat-floor Night clip (0.0 when unlifted). Added to patchPictureExposureStops
    // in resolveLookAssistWindowLitInterior so surface verification renders the same picture that found the patch.
    double colorAnalysisExposureLiftStops = 0.0;
    // The narrowing switch, per request (default: lookAssistRefineDaylightWithoutPatchEnabled()).
    bool refineWithoutPatch = lookAssistRefineDaylightWithoutPatchEnabled();
    // True when the rendered thumbnail is rotated 180 degrees (processing->transformation == TR_ROT180):
    // rendered-patch solves flip (rawX, rawY) back into unrotated sensor coordinates before calling raw solve().
    bool rotated180 = false;
    // True during master-scene fallback passes: suppresses extra rendered WB rescues so master fallback stays pure.
    bool masterScenePass = false;
};

struct LookAssistWhiteBalanceResolution
{
    bool autoValid = false;
    QString source = QStringLiteral("none");
    QString decision = QStringLiteral("none");
    double damping = 1.0;
    int solvedTemperature = 0;      // after damping (what was accepted); 0 when there was no patch
    int solvedTint = 0;
    int candidateTemperature = 0;   // the raw solver answer after the control clamp; 0 when no patch
    int candidateTint = 0;
    int temperature = 6000;         // final, clamped into the scene's window
    int tint = 0;
    // Corroborated daylight with no trusted patch and no verified surface: the balance is MASTER's (the
    // colour-balance default the preset arrived with). The GUI then runs master's legacy post-balance walk.
    bool legacyBalance = false;
    // The render-based refinement (corroborated daylight, no trusted patch). attempted = it ran;
    // refined = it moved the white balance, always to a verified neutral-patch solution found on a rendered
    // picture (patchAcquired); with none, the balance is master's (legacyBalance) and refined is false.
    bool refineAttempted = false;
    bool refineRefusedAtBase = false;       // the best surface of a stepped picture failed the guard at BASE
    double refineBaseSurfaceChroma = 0.0;   // that surface's chroma / blue-amber in the unstepped base picture
    double refineBaseSurfaceBlueAmber = 0.0;
    bool refined = false;
    bool refinePatchAcquired = false;
    int refineRenders = 0;
    int refineStartTemperature = 0;
    int refineStartTint = 0;
    double refineStartScore = 0.0;
    double refineScore = 0.0;       // balance score of the picture at the final white balance
    double refineBlueAmber = 0.0;   // final measured B-R of the neutral samples
    double refineGreen = 0.0;       // final measured G-(R+B)/2
    double refineStartPatchChroma = 0.0;   // chroma of the acquired surface where it was found
    double refineFinalPatchChroma = 0.0;   // chroma of that SAME surface in the picture rendered at the result
    // The INITIAL patch of a corroborated daylight clip (the one the consumer found on the picture rendered at the
    // existing processing white balance), judged on the surface itself: near-neutral and off the blue locus in the
    // picture rendered at the AS-SHOT prior, and still near-neutral -- no more cast than where it was found -- when
    // rendered at the solution. checked = the judgement ran; refused = the patch is NOT believed (it failed either
    // test, or could not be verified at all) and the clip takes MASTER's path (legacyBalance), never the refinement.
    bool initialPatchChecked = false;
    bool initialPatchRefused = false;
    bool initialPatchRefusedAtBase = false;      // refused by the as-shot base picture (not by the verification)
    double initialPatchBaseChroma = 0.0;         // that surface's chroma / blue-amber in the as-shot base picture
    double initialPatchBaseBlueAmber = 0.0;
    double initialPatchFinalChroma = 0.0;        // that SAME surface's chroma in the picture rendered at the solution
    // Render-based indoor-tungsten refinement (Night / ArtificialLights with a cool/daylight base WB such as
    // 6000 K and no trusted neutral patch). Runs on request.renderDisplayBalance at the planned display exposure
    // (preset->exposure / 100.0 + 1.2) so neutral surfaces under 2600-4000 K tungsten are unlocked, solved via
    // the raw WB solver, and verified on both the acquired surface and whole-room balance.
    bool tungstenRefineAttempted = false;
    bool tungstenRefined = false;
    int tungstenRefineRenders = 0;
    QString tungstenRefineReason = QStringLiteral("not-run");
    double tungstenRefineWarmFraction = 0.0;
    double tungstenVerifyWarmFraction = 0.0;
    double tungstenVerifyBalG = 0.0;
    double tungstenVerifyBalBA = 0.0;
    double tungstenVerifyVisG = 0.0;
    double tungstenVerifyGreenArt = 0.0;
    double tungstenVerifyMagentaArt = 0.0;
    int tungstenRefineBaseSamples = 0;
    int tungstenRefineFinalSamples = 0;
    LookAssistAutoWhiteBalancePatch tungstenPatch;
    // Render-based cool-to-daylight WB rescue (daylight clip shot with camera WB left on Tungsten <= 4000 K).
    bool coolDaylightRescueAttempted = false;
    bool coolDaylightRescued = false;
    int coolDaylightRescueRenders = 0;
    QString coolDaylightRescueReason = QStringLiteral("not-run");
    double coolDaylightBaseCoolFraction = 0.0;
    double coolDaylightVerifyCoolFraction = 0.0;
    LookAssistAutoWhiteBalancePatch coolDaylightPatch;
    // Render-based indoor fluorescent WB refinement (greenish indoor lighting with verified magenta headroom).
    bool fluorescentRefineAttempted = false;
    bool fluorescentRefined = false;
    bool fluorescentNeedsRenderRefinement = false;
    int fluorescentRefineRenders = 0;
    QString fluorescentRefineReason = QStringLiteral("not-run");
    LookAssistAutoWhiteBalancePatch fluorescentPatch;
};

/* Sentinel written to *temperature by a LookAssistWhiteBalanceSolveFn when the native auto-patch
 * solver explicitly rejects a patch (e.g. near-clipped or all-black), so resolveLookAssistWhiteBalance
 * never mistakes an untouched (baseTemperature, baseTint) pair for a successful solve. */
static constexpr int kLookAssistWhiteBalanceRejectedTemp = -1;

typedef std::function<void( int rawX, int rawY, int *temperature, int *tint )> LookAssistWhiteBalanceSolveFn;

/* preset->temperatureDelta / tintDelta are read (the colour-balance default) and rewritten to
 * final - base, so the preset always describes what was applied. When request.renderBalance is set the
 * render-based daylight refinement runs inside this call (GUI sync and headless); when
 * request.renderTungstenBalance is set, the render-based indoor-tungsten refinement runs for eligible
 * non-daylight scenes with no trusted neutral patch. */
LookAssistWhiteBalanceResolution resolveLookAssistWhiteBalance( const LookAssistWhiteBalanceRequest &request,
                                                                const LookAssistWhiteBalanceSolveFn &solve,
                                                                LookAssistPreset *preset );

/* The render-based daylight refinement (called by resolveLookAssistWhiteBalance; public so a test can drive
 * it directly). Does nothing unless request.renderBalance is set, the scene is corroborated daylight and
 * `resolution` holds no trusted patch. `resolution` and `preset` are updated in place, including the final
 * clamp; when it acquires nothing they hold the walk's start and resolveLookAssistWhiteBalance applies
 * master's balance instead. It renders the LIVE picture, so a detached worker must not run it (the GUI
 * sends daylight scenes down its synchronous path for that reason). */
void refineLookAssistDaylightWhiteBalance( const LookAssistWhiteBalanceRequest &request,
                                           const LookAssistWhiteBalanceSolveFn &solve,
                                           LookAssistPreset *preset,
                                           LookAssistWhiteBalanceResolution *resolution );

/* True when refineLookAssistDaylightWhiteBalance has work to do for this resolution (corroborated
 * daylight, no trusted patch, and the narrowing switch `refineEnabled` is on). */
bool lookAssistDaylightNeedsRenderedRefinement( const LookAssistStats &stats,
                                                LookAssistScene scene,
                                                const LookAssistWhiteBalanceResolution &resolution,
                                                bool refineEnabled );

/* True when a non-daylight clip (Night / ArtificialLights) with a cool/daylight base white balance
 * (>= 4600 K) is eligible for the rendered-picture indoor-tungsten refinement when no trusted neutral
 * patch was found. Shared by resolveLookAssistWhiteBalance and GUI async/sync routing. */
bool lookAssistIsTungstenRefineCandidate( const LookAssistStats &stats,
                                          LookAssistScene scene,
                                          int baseTemperature );

/* True when a non-night lit clip with camera WB left on Tungsten (<= 4000 K) is eligible for the
 * bounded rendered-picture cool-to-daylight WB rescue. Shared by resolveLookAssistWhiteBalance and GUI routing. */
bool lookAssistIsCoolDaylightRescueCandidate( const LookAssistStats &stats,
                                              LookAssistScene scene,
                                              int baseTemperature );

/* True when a non-daylight indoor clip exhibits a greenish fluorescent bias eligible for verified
 * rendered-picture fluorescent WB refinement with extended magenta tint headroom. */
bool lookAssistIsFluorescentRefineCandidate( const LookAssistStats &stats,
                                             const LookAssistStats *colorStats,
                                             LookAssistScene scene );

/* ---- Window-lit interior (LOOK-ASSIST-WINDOW-LIT-INTERIOR-1) ----
 * A dual-ISO clip of a dark room with daylight windows: its RAW thumbnail is a flat floor (so the legacy classifier
 * calls it night), it carries no recorded exposure (so the daylight gate cannot open), and the night post-balance walk
 * then overrode its ACCEPTED daylight-locus neutral solve with a blue-magenta recovery pair. The night verdict is kept
 * unless the clip's own solve, on the processed picture, says daylight and verifies:
 *   - candidate: legacy Night, flat-floor RAW thumbnail, no recorded exposure (a clip WITH EV100 keeps today's gate);
 *   - the balance was solved on the processed picture and accepted undamped;
 *   - the patch is window-bright (luma >= 150) and neutral enough under daylight (lookAssistDaylightPatchIsNeutralEnough);
 *   - the solve is bluer than the 6000 K base and on the daylight locus: >= 7000 K and inside the daylight window. Every
 *     night light source (tungsten, sodium, warm or neutral LED, moonlight) solves warmer than the base;
 *   - verified: the same surface, rendered at the patch picture's exposure, is near-neutral at the base balance and at
 *     the solution and no more cast there (the daylight initial-patch guard, with the base balance as the start).
 * Then stats->windowLitInteriorEvidence is set, the scene becomes the daylight class (Shade), the preset is that
 * scene's (same inputs) and the accepted balance stands, clamped into the daylight window (a no-op by the gate).
 * By colour alone (no exposure bound) the check stays MEASURE-ONLY: consumers run it on copies and log it, because on the
 * owner clip the accepted solve did not verify and a colour rule cannot tell that clip from a cool-white LED night.
 *
 * LIVE with the aperture bound (LOOK-ASSIST-M16-NOT-NIGHT-1, `applies`): when lookAssistExposureBoundExcludesNight holds,
 * the exposure, not the colour, rules night out, so the >= 7000 K locus conjunct is not asked. Instead:
 *   - the patch picture is a lit picture: at least 5 % of it at luma >= 100 (p95), which a bright subject on a black
 *     field (a moon, a lamp) is not;
 *   - the balance APPLIED is the solve if its surface verifies AND is strictly neutral there (|B-R| and |G| < 2, the
 *     search's own convergence bar), otherwise the balance the verified-surface search finds for that same surface
 *     (searchLookAssistNeutralSurfaceBalance); no verified balance = no evidence (today's night). The loose daylight
 *     guard alone would adopt a solve a little bluer than a 5600 K source (B-R -4 at 6000 K);
 *   - that balance is daylight: inside the daylight window and no warmer than 6000 K. Every night light source (sodium,
 *     tungsten, warm / neutral LED to ~5600 K, moonlight ~4100 K) neutralises warmer than that;
 *   - robust at that boundary: rendered at 6000 K (the applied tint), the surface is measurably blue (B-R >= 2), i.e. its
 *     own neutral is bluer than 6000 K by more than the strict-neutral band, which alone pins it to only ~5 mired
 *     (a 5900-5999 K source verifies strictly at 6000-6100 K). Not blue there = "not-blue-at-gate", no evidence.
 * The class is the daylight Shade class: "not night, under the daylight exposure of 11" is an interior lit by daylight
 * through windows (its own verified surface says the light is daylight), the Shade preset is the one built for a lit
 * picture without sun, and its window keeps the balance on the daylight locus. A new class would need its own preset,
 * bounds and receipt handling for no gain; and the night post-balance walk does not run for it (daylight rule). */
static const double kLookAssistWindowLitMinPatchLuma = 150.0;
static const int    kLookAssistWindowLitMinTemperature = 7000;
static const int    kLookAssistNotNightMinTemperature = 6000;
static const double kLookAssistLitPictureMinP95 = 100.0;

/* The night verdict could be a window-lit interior: legacy Night from a flat-floor RAW thumbnail, no recorded exposure. */
bool lookAssistWindowLitInteriorCandidate( const LookAssistStats &stats, LookAssistScene scene );

/* A candidate whose aperture bound rules night out: the check may change the verdict (consumers route it to the
 * synchronous path, as daylight, because only that path runs the check; it renders the isolated read-only picture). */
bool lookAssistNotNightByExposureBoundCandidate( const LookAssistStats &stats, LookAssistScene scene );

/* ---- The verified-surface balance search ----
 * The processed-patch solver can overshoot (M16-1243: 9930 K / -33 leaves its own patch amber, chroma 6 -> 20). Given the
 * surface (pixel x, y of every render, all of one geometry) measured at two balances, find the balance at which THAT
 * surface renders neutral (|B-R| and |G-(R+B)/2| both under 2) inside `window`, by secant steps in mired and tint whose
 * slopes are refitted from every render. Bounded: at most kLookAssistSurfaceSearchMaxRenders renders. Never guesses: a
 * failed render or another geometry is "unverifiable", no neutral balance within the budget or the window is
 * "not-converged"; only "converged" carries a balance. */
static const int kLookAssistSurfaceSearchMaxRenders = 6;
struct LookAssistSurfaceProbe
{
    int temperature = 0;
    int tint = 0;
    LookAssistAutoWhiteBalancePatch surface;   // the surface measured in the picture rendered at (temperature, tint)
};
struct LookAssistSurfaceSearch
{
    QString result = QStringLiteral("not-run");   // not-run | converged | not-converged | unverifiable
    bool converged = false;
    int temperature = 0;
    int tint = 0;
    int renders = 0;
    LookAssistAutoWhiteBalancePatch surface;      // the surface at the best balance seen
};
LookAssistSurfaceSearch searchLookAssistNeutralSurfaceBalance( const LookAssistRenderBalanceFn &renderBalance,
                                                               double exposureStops,
                                                               const LookAssistRenderedPicture &geometry,
                                                               int x,
                                                               int y,
                                                               const LookAssistWhiteBalanceBounds &window,
                                                               const LookAssistSurfaceProbe &first,
                                                               const LookAssistSurfaceProbe &second );

struct LookAssistWindowLitCheck
{
    bool candidate = false;
    bool evidence = false;
    bool exposureBound = false;   // the aperture bound rules night out: the live rule
    bool applies = false;         // evidence on the live rule: consumers adopt stats, scene and preset
    QString reason = QStringLiteral("not-candidate");   // the first conjunct that failed, or "pass"
    double baseSurfaceChroma = 0.0;
    double baseSurfaceBlueAmber = 0.0;
    double solutionSurfaceChroma = 0.0;
    double solutionSurfaceBlueAmber = 0.0;
    LookAssistSurfaceSearch search;   // run only on the live rule, when the solve is not strictly neutral
    double gateSurfaceBlueAmber = 0.0;   // live rule: the surface's B-R rendered at the 6000 K gate (0 = not rendered)
    // Live rule, after the verdict: the same surface at the display's levels at the clip-level balance (B-R, G axis),
    // and the search that neutralises it there when it is not strictly neutral (LOOK-ASSIST-M16-CAST-1).
    bool displayRendered = false;
    double displaySurfaceBlueAmber = 0.0;
    double displaySurfaceGreen = 0.0;
    LookAssistSurfaceSearch displaySearch;
    // Round 2s (LOOK-ASSIST-M16-CAST-1) is MEASURE-ONLY: the display search's balance is NEVER applied; the applied
    // balance is always the clip-level one. displayDecision logs whether the guards WOULD have applied it (the applying
    // path is LOOK-ASSIST-M16-CAST-2). The surface is first
    // qualified at the display's levels at the receipt's base (displayBase*: its cast must be a daylight light's), and a
    // converged balance must not worsen the room: the median cast of the near-neutral area darker than the surface, at
    // the display's levels, at the clip-level balance (displayRoomCastBefore) and at the found one (displayRoomCastAfter).
    // displayDecision: not-run | neutral | unqualified-at-base | not-converged | no-room-evidence | room-worsened | would-apply
    QString displayDecision = QStringLiteral("not-run");
    double displayBaseBlueAmber = 0.0;
    double displayBaseGreen = 0.0;
    int displayRoomSamples = 0;
    double displayRoomCastBefore = 0.0;
    double displayRoomCastAfter = 0.0;
    int appliedTemperature = 0;       // the balance the evidence applies (0 without evidence)
    int appliedTint = 0;
};

/* The trace fields for the search, from the check (consumers call this; the formatter prints them). */
void lookAssistTraceSurfaceSearch( LookAssistDecisionTrace *trace, const LookAssistWindowLitCheck &check );

/* Runs after resolveLookAssistWhiteBalance on the same request. patchPictureExposureStops = the exposure (stops) of
 * the processed picture the patch was found in, so the verification renders the same picture. On evidence it updates
 * stats (request.stats must point at it), scene and preset as described above; otherwise it changes nothing.
 * colorStats = the patch picture's statistics (the live rule's lit-picture conjunct reads its p95). */
LookAssistWindowLitCheck resolveLookAssistWindowLitInterior( const LookAssistWhiteBalanceRequest &request,
                                                             const LookAssistWhiteBalanceResolution &wb,
                                                             double patchPictureExposureStops,
                                                             LookAssistStats *stats,
                                                             LookAssistScene *scene,
                                                             LookAssistPreset *preset,
                                                             const LookAssistStats *colorStats = nullptr,
                                                             const LookAssistStats *displayStats = nullptr );

/* ---- Manual-lens cinema-shutter daylight corroboration ----
 * Manual / adapted lenses record LENS.aperture = 0, so a 24-30 fps cinema-shutter daylight clip (ISO 100,
 * 1/48-1/64 s, ND filter / stopped-down lens) records ev100_bound ~5.5-6.5 (below the f/1.0 7.0 not-night
 * bound), and a Dual-ISO flat-floor raw thumbnail cannot speak for itself. When the lifted processed picture
 * IS a lit daylight picture (midtoneFraction >= 0.60, median 55..190, clipLow <= 0.15) with non-warm neutral
 * balance and a daylight-locus white balance (>= 5000 K), promote Night -> Shade without disturbing genuine
 * warm night scenes, high-ISO night exposures (ev100_bound < 5.0), or dark interiors. */
static const double kLookAssistManualLensDaylightMinBound = 5.0;
struct LookAssistManualLensDaylightCheck
{
    bool candidate = false;
    bool applies = false;
    QString reason = QStringLiteral("not-candidate");
    int appliedTemperature = 0;
    int appliedTint = 0;
};
LookAssistManualLensDaylightCheck resolveLookAssistManualLensDaylight(
    const LookAssistWhiteBalanceRequest &request,
    const LookAssistWhiteBalanceResolution &wb,
    LookAssistStats *stats,
    LookAssistScene *scene,
    LookAssistPreset *preset,
    const LookAssistStats *colorStats,
    const LookAssistStats *displayStats = nullptr );

int lookAssistDisplayTargetMedianForScene( LookAssistScene scene );

/* ---- Flavors: Classic | Cinematic | Film grade | Kodak Vision3 50D | ARRI Alexa. ----
 * LOOK-ASSIST-FLAVOR-DISTINCT-1: every graded flavor now has its OWN tone row (lookAssistFlavorDeltasForScene); the text
 * below that says Film's or Vision50d's tone "is Cinematic's" describes the tables before that card. The pairwise
 * distance floor (mean CIEDE2000 >= 4 in every test scene) is pinned by tests/pipeline/test_look_assist_flavor_distinctness.cpp.
 * Alexa (the GUI's "ARRI Alexa") is gentle contrast, a long soft highlight roll-off and lower saturation, plus its own
 * gradation curve (lookAssistAlexaGradationCurve, alexa-v1), laid exactly where and how Film's is.
 * Classic is master's Look Assist, untouched: presetForLookAssistScene returns before any flavor code, so
 * every sliders / receipt / picture it produced stays byte-identical. Cinematic is the same analysis, the
 * same scene verdict and the same white-balance decision, with ONE table of additive deltas
 * (kCinematicFlavorDeltas, LookAssistAnalysis.cpp) laid over the same preset sliders -- contrast, pivot,
 * shadows, highlights, vibrance. It never touches exposure (Classic's, exactly) or temperatureDelta / tintDelta. Saturation and the
 * tone curve are not Look Assist sliders (no preset field, no baseline), so they are not used.
 * Film is Cinematic's tone (the same table) plus a colour grade in the receipt's gradation curves
 * (lookAssistFilmGradationCurve, film-v3): a teal-shadow / warm-highlight split in R, G and B whose blue-amber lean on a
 * neutral ramp is within 1.5 / 255 of zero, a gentle black lift and a soft highlight shoulder in Y. Every route already
 * applies those tables. The preset is Cinematic's; the curve is laid by the consumers (GUI, headless) and only over a
 * default curve.
 * Vision50d (the GUI's "Kodak Vision3 50D", docs/look-assist-vision50d.md) is Cinematic's tone plus a vibrance delta
 * (lookAssistVision50dVibranceDelta) and its own gradation curve (lookAssistVision50dGradationCurve, vision50d-v1): a
 * crisper Y line and a near-neutral R / B mirror. It is laid exactly where and how Film's is. */
enum class LookAssistFlavor
{
    Classic,
    Cinematic,
    Film,
    Vision50d,
    Alexa
};

/* "classic" / "cinematic" / "film" / "vision50d" / "alexa": the one spelling used in the environment, the receipt element, the app
 * setting and every log line. */
QString lookAssistFlavorName( LookAssistFlavor flavor );

/* Every flavor, in the GUI selector's order (Classic first). The distinctness test walks this list, so a flavor added
 * to the enum and here is measured against every other one. */
QList<LookAssistFlavor> lookAssistFlavors();

/* Where the flavor in force came from, for the log: "env", "receipt", "app" or "default". */
struct LookAssistFlavorSelection
{
    LookAssistFlavor flavor = LookAssistFlavor::Classic;
    QString source = QStringLiteral("default");
    // The first layer that said something said something this module does not know: Classic was taken and
    // the consumer logs a warning carrying rejectedValue.
    bool unknownValue = false;
    QString rejectedValue;
};

/* Pure. Layers in priority order: the environment value (MLVAPP_LOOK_ASSIST_FLAVOR, for runs) wins over the
 * receipt's lookAssistFlavor element, which wins over the GUI's app setting; an empty layer is skipped. The
 * first non-empty layer decides, case-insensitively and trimmed; if it is not "classic", "cinematic", "film",
 * "vision50d" or "alexa" the answer is Classic with unknownValue set -- never a silent fall through to a lower layer. */
LookAssistFlavorSelection lookAssistSelectFlavor( const QString &environmentValue,
                                                  const QString &receiptValue,
                                                  const QString &appSettingValue );

/* The environment variable's value as the consumers read it (empty when unset). */
QString lookAssistFlavorEnvironmentValue();

/* The Cinematic deltas for a scene, exactly as the table holds them (a test pins the table through this). */
struct LookAssistFlavorDeltas
{
    int exposure = 0;
    int contrast = 0;
    int pivot = 0;
    int shadows = 0;
    int highlights = 0;
    int vibrance = 0;
};
LookAssistFlavorDeltas lookAssistCinematicDeltasForScene( LookAssistScene scene );

/* The deltas a flavor lays for a scene: zero for Classic, Cinematic's table for Cinematic, and the flavor's own table for
 * Film, Vision50d (vibrance includes lookAssistVision50dVibranceDelta) and Alexa. */
LookAssistFlavorDeltas lookAssistFlavorDeltasForScene( LookAssistScene scene, LookAssistFlavor flavor );

/* Lays the flavor over a preset that is already Classic's: the five tone sliders (contrast, pivot, shadows,
 * highlights, vibrance) move by the table and are clamped to their ranges. Exposure and the white-balance deltas
 * are NEVER touched, and Classic is a no-op. presetForLookAssistScene ends in this very function, so a caller that
 * must measure pictures on the Classic preset first (the GUI's white-balance walk renders the picture, so the walk
 * must not see the grade) and lay the flavor over afterwards gets exactly the preset the one call would have made.
 * That holds with an ETTR sky recovery too: the row is added to the sliders without it, then the recovery is laid again.
 * Each flavor lays its own row, lookAssistFlavorDeltasForScene (Vision50d's includes lookAssistVision50dVibranceDelta()),
 * before the clamp; the colour grades of Film, Vision50d and Alexa are the gradation curves below. */
void lookAssistApplyFlavorDeltas( LookAssistPreset *preset, LookAssistScene scene, LookAssistFlavor flavor );

/* Vision50d's vibrance on top of Cinematic's, every scene (kVision50dVibranceDelta, the shipped rung of the pre-registered
 * ladder +18 / +12 / +8; docs/look-assist-vision50d.md). */
int lookAssistVision50dVibranceDelta();

/* ---- The Film grade, film-v3: a teal / warm split in the R, G, B gradation curves plus a Y tone line
 * (docs/look-assist-flavors.md). ----
 * Per scene strength s (kFilmGradeStrength, the ONE table): t = tealOffset = 0.038 s, w = warmOffset = 0.024 s,
 * k = greenShare = 0.15 (not scaled), L = blackLift = 0.020 s, h = shoulderOffset = 0.010 s, c = whiteRoll = 0.030 s:
 *   Y: (1e-5, L) (0.50, 0.50) (0.80, 0.80 - h) (1, 1 - c)                     gentle black lift, soft shoulder
 *   R: (1e-5,1e-5) (0.10, 0.10 - t) (0.20,0.20) (0.28,0.28) (0.48, 0.48 + w) (0.75,0.75) (1,1)
 *   G: the same x, (0.10, 0.10 + k t) .. (0.48, 0.48 + k w)
 *   B: R's mirror, (0.10, 0.10 + t) .. (0.48, 0.48 - w)
 * R and B move by equal and opposite amounts at every knot and the engine's spline is linear in y, so r[v] + b[v] ==
 * 2 def[v] on every table entry the Y line can reach; G takes the share k, so a neutral pixel's green-magenta axis leans
 * by +k * offset: toward green, never toward magenta. The blue-amber axis is the point of v3: v2's warm half covered
 * three quarters of the tonal range and leaned an evenly exposed picture +5.9 / 255 amber; v3's warm peak sits at 0.48
 * and ends at 0.75, so on a neutral ramp the two halves cancel to within 1.5 / 255 (the app's own neutrality bar) at
 * every scene. The skin-hue guard is the shape: the teal lift ends at 0.20, below a dark skin patch's B channel, and G's
 * share partly matches skin's R push. t and w are the first of four pre-registered candidates that passed every table
 * gate (LOOK-ASSIST-FILM-FLAVOR-3). */
struct LookAssistFilmGrade
{
    double strength = 0.0;         // s
    double tealOffset = 0.0;       // t: R down / B up at 0.10 (G up by k t)
    double warmOffset = 0.0;       // w: R up / B down at the warm knot (G up by k w)
    double greenShare = 0.0;       // k
    double blackLift = 0.0;        // L: Y at 0
    double shoulderOffset = 0.0;   // h: Y down at 0.80
    double whiteRoll = 0.0;        // c: Y at 1 is 1 - c
};
LookAssistFilmGrade lookAssistFilmGradeForScene( LookAssistScene scene );

/* The grade's id, reported as grade=... and as the venue's presetGrade. */
QString lookAssistFilmGradeId();

/* The receipt's gradationCurve string for the scene, in Curves::configuration's format (four lines Y?R?G?B, each
 * "x;y;x;y;...", every number as QString("%1").arg(double) writes it), so a widget round trip is byte-stable. */
QString lookAssistFilmGradationCurve( LookAssistScene scene );

/* The film-v3 curve string for an explicit grade: the scene overload is this one on lookAssistFilmGradeForScene. Tests
 * build the pre-registered (t, w) candidates through it, so the candidates and the shipped grade share one builder. */
QString lookAssistFilmGradationCurve( const LookAssistFilmGrade &grade );

/* film-v2 (LOOK-ASSIST-FILM-FLAVOR-2, #328), LEGACY: not selectable anywhere. Kept, byte for byte, so a receipt saved
 * under it is still recognised as Film's own curve (lookAssistFilmOwnsGradationCurve) and for the frame-locked v2 / v3
 * comparison. Per s, t = 0.035 s, w = 0.045 s; k and the Y line as v3:
 *   R: (1e-5,1e-5) (0.10, 0.10 - t) (0.20,0.20) (0.26,0.26) (0.52, 0.52 + w) (0.85, 0.85 + 0.3 w) (1,1)
 *   G: the same x, (0.10, 0.10 + k t) .. (0.52, 0.52 + k w) (0.85, 0.85 + 0.3 k w); B: R's mirror. */
LookAssistFilmGrade lookAssistFilmGradeV2ForScene( LookAssistScene scene );
QString lookAssistFilmGradationCurveV2( LookAssistScene scene );

/* film-v1 (LOOK-ASSIST-FILM-FLAVOR-1, #319), LEGACY: not selectable anywhere. Kept, byte for byte, so a receipt saved
 * under it is still recognised as Film's own curve (lookAssistFilmOwnsGradationCurve) and for the frame-locked v1 / v2
 * comparison. Per s, a = 0.022 s, b = 0.030 s:
 *   R: (1e-5,1e-5) (0.18, 0.18 - a) (0.45, 0.45) (0.72, 0.72 + b) (1,1); B its mirror; Y, G the default two points. */
struct LookAssistFilmGradeV1
{
    double strength = 0.0;          // s
    double shadowOffset = 0.0;      // a: R down / B up at 0.18
    double highlightOffset = 0.0;   // b: R up / B down at 0.72
};
LookAssistFilmGradeV1 lookAssistFilmGradeV1ForScene( LookAssistScene scene );
QString lookAssistFilmGradationCurveV1( LookAssistScene scene );

/* One gradation-curve string parsed the way Curves::setConfiguration parses it: up to four lines (Y, R, G, B) split on
 * '?', each a list of x;y pairs split on ';', every number read by QString::toFloat. Returns the number of lines read. */
struct LookAssistGradationPoint
{
    float x = 0.0f;
    float y = 0.0f;
};
/* wellFormed (optional): false when any of the lines read holds a token that is not a finite number or an odd count of
 * tokens (an x with no y, which the parse drops and the widget spins on), or text follows the fourth line; a caller
 * that pushes the curve refuses it then (EXPORT-PRORES-LOOK-ASSIST-1 r3, r2 adversary A4; r4, sol r3 B2). The lines
 * and the return value are the same either way. */
int lookAssistParseGradationCurve( const QString &curve, std::vector<LookAssistGradationPoint> lines[4],
                                   bool *wellFormed = nullptr );

/* True for the default curve (ReceiptSettings' default, or the widget's rewrite of it): four lines, each exactly the
 * two identity points (1e-5,1e-5) (1,1) within 1e-6. An empty string counts as default; a curve the parse finds not
 * well formed (a non-finite knot included) never does (r4, sol r3 B2), nor is it a grade's own curve. The Film grade is
 * laid only over a default curve; a user's curve is never overwritten. Every curve comparison here and in the ownership
 * tests below requires both values finite: a nan or inf point (toFloat reads both) is never within 1e-6 of anything. */
bool lookAssistIsDefaultGradationCurve( const QString &curve );

/* The Film grade decision for one apply, as reported in grade=...: "film-v3" (the curve is laid), "skipped_user_curve"
 * (Film, but the receipt holds a user curve) or "none" (not Film). */
QString lookAssistFilmGradeDecision( LookAssistFlavor flavor, const QString &currentCurve );

/* True while the Film grade still owns the curve: it is, point for point (within 1e-6, as parsed by
 * lookAssistParseGradationCurve), the curve Film lays for one of the scenes, v3 or the legacy v2 / v1 (12 curves). A user's
 * edit of a laid curve is not. */
bool lookAssistFilmOwnsGradationCurve( const QString &curve );

/* ---- The Kodak Vision3 50D grade, vision50d-v1 (docs/look-assist-vision50d.md, between the vision50d-table markers). ----
 * The owner's knots, each control point y = x + s * (y_owner - x) at the scene's strength s (kVision50dGradeStrength, the
 * ONE table; 0.70 at every scene):
 *   Y: (1e-5, 0.005) (0.18, 0.15) (0.50, 0.51) (0.82, 0.86) (1, 0.985)    crisper mid-tones, a slight toe and shoulder
 *   R: (1e-5, 1e-5) (0.50, 0.505) (1, 1)
 *   G: (1e-5, 1e-5) (0.50, 0.50) (1, 1)
 *   B: (1e-5, 1e-5) (0.50, 0.495) (1, 1)                                   R's mirror: r[v] + b[v] == 2 def[v]
 * Kodak and Vision3 are trademarks of Eastman Kodak Company; the control points are original (no Kodak LUT or data). */
struct LookAssistVision50dGrade
{
    double strength = 0.0;   // s
};
LookAssistVision50dGrade lookAssistVision50dGradeForScene( LookAssistScene scene );

/* The grade's id, reported as grade=... and as the venue's presetGrade. */
QString lookAssistVision50dGradeId();

/* The vision50d-v1 curve string for an explicit grade, in Curves::configuration's format (the Film builder's line writer).
 * The scene overload is this one on lookAssistVision50dGradeForScene. */
QString lookAssistVision50dGradationCurve( const LookAssistVision50dGrade &grade );
QString lookAssistVision50dGradationCurve( LookAssistScene scene );

/* True while the Vision50d grade still owns the curve: point for point (within 1e-6) the curve it lays for one of the
 * scenes. A user's edit of a laid curve is not. */
bool lookAssistVision50dOwnsGradationCurve( const QString &curve );

/* ---- The ARRI Alexa grade, alexa-v1 (LOOK-ASSIST-FLAVOR-DISTINCT-1, polished in LOOK-ASSIST-FLAVOR-POLISH-1). ----
 * The Alexa LogC-to-Rec.709 character as a curve, each control point y = x + s * (y_full - x) at the scene's strength s
 * (kAlexaGradeStrength: Night 0.70, every other scene 1.0):
 *   Y: (1e-5, 1e-5) (0.18, 0.162) (0.45, 0.418) (0.70, 0.630) (0.88, 0.766) (1, 0.844)  clean neutral toe, concave shoulder
 *   R: (1e-5, 1e-5) (0.35, 0.354) (0.65, 0.657) (1, 1)
 *   G: (1e-5, 1e-5) (0.35, 0.351) (0.65, 0.651) (1, 1)
 *   B: (1e-5, 1e-5) (0.35, 0.347) (0.65, 0.646) (1, 1)
 * Clean neutral blacks (zero lifted matte fade, unlike Film), organic midtone density and a strictly concave progressive
 * highlight shoulder (consecutive chord slopes 0.948 -> 0.848 -> 0.756 -> 0.650); R up and B down through the mid-tones
 * warm skin slightly and turn greens a little toward yellow. A neutral leans warm by at most 3 / 255 (B - R), inside the
 * colour-cast safety's 4 / 255. ARRI and ALEXA are trademarks of ARRI AG; the control points are original (no ARRI LUT or data). */
struct LookAssistAlexaGrade
{
    double strength = 0.0;   // s
};
LookAssistAlexaGrade lookAssistAlexaGradeForScene( LookAssistScene scene );
QString lookAssistAlexaGradeId();
QString lookAssistAlexaGradationCurve( const LookAssistAlexaGrade &grade );
QString lookAssistAlexaGradationCurve( LookAssistScene scene );
/* Legacy pre-polish alexa-v1 curve (with the 0.010 black toe): kept so receipts saved before the polish are still
 * recognised as Alexa's own curve by lookAssistAlexaOwnsGradationCurve and cleanly restored on Look Assist off. */
QString lookAssistAlexaGradationCurveLegacyV1( LookAssistScene scene );

/* True while the Alexa grade still owns the curve: point for point (within 1e-6) the curve it lays for one of the scenes. */
bool lookAssistAlexaOwnsGradationCurve( const QString &curve );

/* True while a Look Assist grade (Film, Kodak Vision3 50D or ARRI Alexa) owns the curve: lookAssistFilmOwnsGradationCurve,
 * lookAssistVision50dOwnsGradationCurve or lookAssistAlexaOwnsGradationCurve. */
bool lookAssistGradeOwnsGradationCurve( const QString &curve );

/* The curve to keep when a Look Assist grade's (Film's, Kodak Vision3 50D's or ARRI Alexa's) recorded baseline is put back
 * (ownership is by shape on purpose, across flavors; see lookAssistGradationCurveAfterFilmRestore): the baseline
 * while a grade still owns the current curve (lookAssistGradeOwnsGradationCurve), otherwise the current curve (the user
 * edited it after the grade was laid; the edit is kept, and the caller clears the baseline either way, so the grade's
 * ownership is retired). The name is Film's, kept for its call sites. */
QString lookAssistGradationCurveAfterFilmRestore( const QString &currentCurve, const QString &baselineCurve );

/* True for the flavors that lay a gradation curve (Film, Vision50d, Alexa); grade= is reported only for them. */
bool lookAssistFlavorLaysGradationCurve( LookAssistFlavor flavor );

/* The grade id a flavor lays: "film-v3", "vision50d-v1", "alexa-v1", or "" for Classic and Cinematic. */
QString lookAssistGradeIdForFlavor( LookAssistFlavor flavor );

/* The grade decision for one apply, as reported in grade=...: Film's is lookAssistFilmGradeDecision, unchanged; Vision50d's
 * is "vision50d-v1" (Alexa's "alexa-v1") over a default curve, else "skipped_user_curve"; any other flavor is "none". */
QString lookAssistGradeDecision( LookAssistFlavor flavor, const QString &currentCurve );

/* The curve the flavor lays for the scene (Film's, Vision50d's or Alexa's), or "" for a flavor that lays none. */
QString lookAssistGradationCurveForFlavor( LookAssistFlavor flavor, LookAssistScene scene );

/* A receipt's lookAssistFlavor element as the value the GUI's selector takes: "classic", "cinematic", "film",
 * "vision50d" or "alexa" (trimmed,
 * case-insensitive), or "" when the receipt declares nothing (the selector is then left alone). An unknown value is
 * "classic" -- never Cinematic, never a silent skip -- and *selection (optional) says so (unknownValue /
 * rejectedValue / source "receipt") so the caller can warn. Same rule as lookAssistSelectFlavor, one place. */
QString lookAssistSelectorValueForReceipt( const QString &receiptValue, LookAssistFlavorSelection *selection = nullptr );

/* The GUI's "Look Assist already applied to this clip" marker (the de-dupe that keeps a second setSliders / frame-ready
 * trigger from re-running the ~3 s analysis). It names a clip by address. A flavor change is a different grade over the
 * same clip, so it must FORGET the clip: otherwise the toggle's frame-ready step skips the analysis as already applied
 * after the baseline was restored, and the clip is left ungraded under a receipt that names the new flavor. */
class LookAssistAppliedMarker
{
public:
    bool isApplied( const void *receipt ) const { return receipt != nullptr && m_receipt == receipt; }
    bool empty() const { return m_receipt == nullptr; }
    void markApplied( const void *receipt ) { m_receipt = receipt; }
    void clear() { m_receipt = nullptr; }
    void clearIf( const void *receipt ) { if( m_receipt == receipt ) m_receipt = nullptr; }
    /* The flavor selector changed on `activeReceipt`. Forgets the clip and returns true when the analysis must run
     * again (Look Assist is on); returns false, marker untouched, when it is off. */
    bool flavorChanged( const void *activeReceipt, bool lookAssistEnabled )
    {
        if( !lookAssistEnabled ) return false;
        clearIf( activeReceipt );
        return true;
    }
private:
    const void *m_receipt = nullptr;
};

/* How the last Look Assist analysis ENDED, the one source of truth for what the GUI reports as applied: the
 * `gui_smoke.visual_state` telemetry and the flavor setReceipt writes into the receipt both read it. A receipt must
 * name the flavor that was APPLIED, never the merely selected one: after a safety fallback restored the baseline
 * sliders, a receipt that still said "cinematic" would export a grade it does not hold.
 *   begin()   an analysis starts: nothing is applied until it lands.
 *   landed()  it ended on `receipt` with `flavorName` -- applied, or (safetyFallback) restored to baseline.
 *   clear()   Look Assist went off / the clip closed.
 * receiptValue(): the fallback names "classic" (Classic semantics: the writer leaves the element out, so the file is
 * byte-identical to a Classic receipt); an applied grade names the flavor applied; a clip with no recorded outcome
 * (Look Assist off, or the analysis is pending) keeps the selector's value, which is the clip's setting.
 * shown(): the outcome ON SCREEN, which the look label reads -- while an analysis is pending, the one that last landed
 * (the previous look stays on screen until this one lands); otherwise this outcome.
 * baselineRestored() / showsBaseline(): LABEL ONLY (LOOK-FULLSCREEN-PARITY-1 r10, sol + fable + key3 r9 on 2b748fa3).
 *   The GUI put `receipt`'s ungraded baseline sliders back on screen, so until an analysis LANDS on it the label reads
 *   "Look: Baseline". The mark is kept here, keyed by the same receipt identity as the outcome, so it changes in the
 *   same step as the outcome: landed() and clear() forget it; begin() keeps it (the baseline is still what is on screen
 *   while the re-grade runs). receiptValue() and fellBack() never read it: setReceipt saves those (r12). */
class LookAssistFlavorOutcome
{
public:
    void begin()
    {
        // A nested begin() (the sync pass re-running as master's) is the same pending run: keep what last landed.
        if( !m_pending ) { m_shownReceipt = m_receipt; m_shownApplied = m_applied; m_shownFellBack = m_fellBack; }
        m_receipt = nullptr; m_applied.clear(); m_fellBack = false;
        m_pending = true;
    }
    void clear() { m_receipt = nullptr; m_applied.clear(); m_fellBack = false; m_pending = false; m_baselineShownReceipt = nullptr; }
    void landed( const void *receipt, const QString &flavorName, bool safetyFallback )
    {
        m_receipt = receipt;
        m_fellBack = safetyFallback;
        m_applied = safetyFallback ? QString() : flavorName;
        m_pending = false;
        m_baselineShownReceipt = nullptr;   // r10: the landing is what is on screen now, not the restored baseline
    }
    void baselineRestored( const void *receipt ) { m_baselineShownReceipt = receipt; }
    bool showsBaseline( const void *receipt ) const { return receipt != nullptr && receipt == m_baselineShownReceipt; }
    LookAssistFlavorOutcome shown() const
    {
        if( !m_pending ) return *this;
        LookAssistFlavorOutcome last;
        last.m_receipt = m_shownReceipt;
        last.m_applied = m_shownApplied;
        last.m_fellBack = m_shownFellBack;
        return last;
    }
    /* The flavor on screen: empty until an analysis lands, and empty again after a safety fallback. */
    QString appliedName() const { return m_applied; }
    /* The last analysis on `receipt` ended in a safety fallback: the baseline sliders are on screen, not the flavor. */
    bool fellBack( const void *receipt ) const { return receipt != nullptr && receipt == m_receipt && m_fellBack; }
    QString receiptValue( const void *receipt, const QString &selectedFlavorName ) const
    {
        if( receipt == nullptr || receipt != m_receipt ) return selectedFlavorName;
        if( m_fellBack ) return QStringLiteral("classic");
        return m_applied.isEmpty() ? selectedFlavorName : m_applied;
    }
private:
    const void *m_receipt = nullptr;
    QString m_applied;
    bool m_fellBack = false;
    bool m_pending = false;   // begin() ran and nothing has landed or cleared since
    const void *m_shownReceipt = nullptr;   // what last landed, kept for shown() while pending
    QString m_shownApplied;
    bool m_shownFellBack = false;
    const void *m_baselineShownReceipt = nullptr;   // r10: baseline put back on this receipt, nothing landed since (label only)
};

/* flavor defaults to Classic and dynamic to off, so every caller that does not pass one is master's. The scene verdict is
 * the caller's (always the Classic classifier); the flavor only shapes the sliders. dynamic: LookAssistPreset::dynamicLook. */
LookAssistPreset presetForLookAssistScene( LookAssistScene scene,
                                           const LookAssistStats &stats,
                                           const LookAssistStats *colorStats = nullptr,
                                           const LookAssistStats *displayStats = nullptr,
                                           LookAssistFlavor flavor = LookAssistFlavor::Classic,
                                           bool dynamic = false );

/* Shared green-cast escalation predicate used identically by GUI sync, GUI async, and headless ReceiptApplier:
 * escalates green casts/artifacts when WB pushed tint strongly negative (finalTint <= -20 or tintDelta <= -20)
 * OR when processed-color analysis is active on an analysis-lifted or unstable-AWB clip —
 * avoiding false reverts on unlifted sunlit turquoise/foliage outdoor scenes across all 3 paths. */
bool lookAssistAllowGreenCastEscalation( bool canAnalyzeProcessedColor,
                                         bool analysisLiftedOrUnstable,
                                         int baseTint,
                                         int finalTint );

/* True when Look Assist applied a large WB shift (|finalTemperature - baseTemperature| >= 800 K)
 * or an accepted raw-neutral-patch cooling shift below 4500 K, requiring a rendered post-balance
 * verification even when pre-apply processed colour analysis was skipped (canAnalyzeProcessedColor == false). */
bool lookAssistNeedsPostBalanceVerification( int baseTemperature,
                                             int finalTemperature,
                                             const QString &autoWhiteBalanceSource,
                                             bool autoWhiteBalanceValid );

/* True when a large cooling WB shift (temperatureDelta <= -800 K, finalTemperature <= 4800 K)
 * produces a strong global blue cast on the rendered picture. Requires visible pixel coverage
 * (visibleSamples >= 32) and either corroborating neutral + visible blue shift or neutral-starved
 * catastrophic blue shift. Real indoor tungsten scenes (neutral balanceB - balanceR in -5..0 at
 * 2700-3000 K) never trigger this. */
bool lookAssistHasGlobalBlueCast( bool postStatsAvailable,
                                  const LookAssistStats &postStats,
                                  int temperatureDelta,
                                  int finalTemperature,
                                  bool neutralBalanceValid = true );

/* Promotes any non-fail-closed warning (e.g. "none", "cool-blue-cast", or advisory
 * "localized-green-artifact") to fail-closed "global-blue-cast" whenever
 * lookAssistHasGlobalBlueCast(...) fires. Already fail-closed warnings are preserved. */
QString lookAssistPromoteGlobalBlueCastWarning( const QString &currentWarning,
                                                bool postStatsAvailable,
                                                const LookAssistStats &postStats,
                                                double postVisibleGreenAxis,
                                                int temperatureDelta,
                                                int finalTemperature,
                                                bool neutralBalanceValid = true );

/* ---- The GUI's post-applied colour-cast safety (moved verbatim from platform/qt/MainWindow.cpp,
 * LOOK-ASSIST-GREEN-ARTIFACT-FALLBACK-AT-LIFTED-EXPOSURE-1). ----
 * The warning the post-applied picture carries ("none" when the stats are invalid). Every threshold is an absolute 8-bit
 * code-value distance. High-vibrance flavors (Vision50d: +34..+48 vibrance) amplify non-neutral subject content without
 * shifting true neutrals, so global green/magenta cast checks corroborate against neutral balance drift
 * (|neutralGreenAxis| >= 6.5, or >= 4.0 paired with >= 6% same-sign artifact ratio, or missing neutral samples) unless
 * the visible cast is extreme (|postVisibleGreenAxis| >= 16.0). */
QString lookAssistColorCastWarning( bool postColorStatsValid,
                                    const LookAssistStats &postColorStats,
                                    double postVisibleGreenAxis,
                                    int finalTemperature,
                                    double postBlueAmberAxis,
                                    bool includeGreenWarnings = true,
                                    LookAssistFlavor flavor = LookAssistFlavor::Classic,
                                    int temperatureDelta = 0 );

/* True when the warning must not be shown over the applied look. */
bool lookAssistColorCastShouldFailClosed( const QString &warning,
                                          double greenArtifactRatio,
                                          double greenArtifactMeanAxis,
                                          double visibleGreenAxis,
                                          bool postAppliedStats );

/* True when the measured post-applied picture is valid, out of the dark toe (median >= 32), unclipped, free of
 * green/magenta neon or solarization artifacts, and its neutral and visible axes sit within neutral tolerances:
 * a real measured clean look must not be reverted to baseline by the pre-apply proxy guess
 * "processed-floor-lifted-awb-risk". */
bool lookAssistPostAppliedBalanceIsVerifiedNeutral( bool postStatsValid,
                                                    const LookAssistStats &postStats,
                                                    double postVisibleGreenAxis );

/* Shared floor-lifted AWB risk decision used by BOTH GUI sync and GUI async: returns true when a risky AWB
 * swing (tempDelta <= -900 or tintDelta <= -24 or finalTint <= -24) on a flat-floor Night thumbnail is NOT
 * backed by a verified-neutral, unclipped, artifact-free post-applied picture. */
bool lookAssistProcessedFloorLiftedAwbRisk( bool floorLiftedNight,
                                            bool useProcessedColorStats,
                                            bool autoWhiteBalanceValid,
                                            int baseTemperature,
                                            int baseTint,
                                            int finalTemperature,
                                            int finalTint,
                                            bool postStatsValid,
                                            const LookAssistStats &postStats,
                                            double postVisibleGreenAxis,
                                            const QString &autoWhiteBalanceSource = QString() );

/* True when a retreat measurement has enough visible pixels (luma >= 12) to actually observe green/magenta
 * casts and green artifacts (rejects dark/green frames like RGB (0,15,0) where visibleSamples == 0). */
bool lookAssistRetreatMeasurementHasVisibleCoverage( bool rendered,
                                                     const LookAssistStats &stats,
                                                     int minVisibleSamples );

/* What the GUI's sync path does with a post-applied warning: keep the look, retreat only the exposure the analysis
 * raised, or revert to the baseline sliders. postNeutralGreenAxis = balanceG - (balanceR + balanceB) / 2 of the same
 * (failing) post-applied stats. */
enum class LookAssistSafetyAction
{
    Keep,
    RetreatExposure,
    RevertBaseline
};
LookAssistSafetyAction lookAssistSafetyAction( const QString &warning,
                                               double greenArtifactRatio,
                                               double greenArtifactMeanAxis,
                                               double visibleGreenAxis,
                                               bool postAppliedStats,
                                               int appliedExposure,
                                               int baselineExposure,
                                               double postNeutralGreenAxis );

/* The exposures a RetreatExposure tries between the applied and the baseline exposure, highest first. */
QVector<int> lookAssistSafetyRetreatRungs( int appliedExposure, int baselineExposure );

/* ---- The RetreatExposure orchestration (793-I1): the GUI's sync path calls exactly this, with its live look behind the
 * two callbacks, so the order of renders and the state left on screen are testable headless. ----
 * One post-applied measurement of the look on screen (the GUI: analyzePostAppliedLook plus its warning). */
struct LookAssistRetreatMeasurement
{
    bool valid = false;
    LookAssistStats stats;
    QString warning = QStringLiteral("none");
    double visibleGreenAxis = 0.0;
};
struct LookAssistRetreatOutcome
{
    /* Keep: a rung or the measured bottom is on screen. RevertBaseline: the bottom is invalid or warned (the green is
     * not the lift's), so the caller reverts the whole look. */
    LookAssistSafetyAction action = LookAssistSafetyAction::RevertBaseline;
    LookAssistRetreatMeasurement bottom;
    bool rungKept = false;
    int shownExposure = 0;                  // the exposure applyExposure last REPORTED applied: the one on screen
    LookAssistRetreatMeasurement shown;     // the measurement of that state (the bottom's own when it was restored)
    QStringList triedRungs;                 // "exposure:visible_green_axis:green_artifact_ratio", in order
    int measurements = 0;                   // renders measured; never more than 3
};
/* applyExposure changes the exposure of the live look and nothing else, and returns the exposure it actually applied (the
 * GUI clamps to the exposure slider's range: r2 adversary pass 4 A1, a rung of -401 shown as -400 must be reported as
 * -400); measure measures the look on screen. Applies the
 * baseline exposure and measures it (the bottom); when the bottom is valid and warning-free, tries each
 * lookAssistSafetyRetreatRungs rung (apply + measure) and keeps the first that does not fail closed; when none does,
 * re-applies the baseline exposure WITHOUT measuring it again and reports the bottom's measurement. */
LookAssistRetreatOutcome lookAssistRunSafetyRetreat( int appliedExposure,
                                                     int baselineExposure,
                                                     const std::function<int( int exposure )> &applyExposure,
                                                     const std::function<LookAssistRetreatMeasurement()> &measure,
                                                     int minKeptExposure = INT_MIN );
/* The fields of the look_assist.apply.safety_retreat line, from the outcome (kept_exposure is "none" on a revert). */
QString lookAssistSafetyRetreatLogFields( const QString &firstWarning,
                                          int appliedExposure,
                                          int baselineExposure,
                                          const LookAssistRetreatOutcome &outcome,
                                          int frame );

/* ---- Unified post-apply safety & exposure retreat (shared by GUI sync, GUI async, and headless) ---- */
struct LookAssistPostSafetyInput
{
    LookAssistScene scene = LookAssistScene::Shade;
    bool floorLiftedNight = false;
    bool canAnalyzeProcessedColor = false;
    bool useProcessedColorStats = false;
    bool autoWhiteBalanceValid = false;
    QString autoWhiteBalanceSource = QStringLiteral("none");
    QString autoWhiteBalanceDecision = QStringLiteral("none");
    bool chromaSmoothAutoApplied = false;
    int baseTemperature = 6000;
    int baseTint = 0;
    int finalTemperature = 6000;
    int finalTint = 0;
    int rawWhite = -1;
    int originalRawWhite = -1;
    bool postStatsValid = false;
    // True when the post-applied thumbnail rendered with sufficient visible coverage (visibleSamples >= 32),
    // even if neutral balanceSamples were starved by a catastrophic colour cast such as global-blue-cast.
    bool postStatsRendered = false;
    // True when lookAssistNeedsPostBalanceVerification holds: a failed or low-coverage (< 32 visible
    // samples) post-apply verification render must fail closed rather than silently returning Keep.
    bool postBalanceVerificationRequired = false;
    LookAssistStats postStats;
    // When false (headless non-lifted accepted clips), suppress green-cast/localized-green-artifact escalation so
    // sunlit turquoise/foliage scenes are not falsely reverted while magenta, unstable-AWB, and floor-lifted guards
    // remain strictly active.
    bool allowGreenCastEscalation = true;
    // Flavor whose rendered pixels are being evaluated (Vision50d uses neutral-corroborated global cast thresholds).
    LookAssistFlavor flavor = LookAssistFlavor::Classic;
};

// A clock is only corroborating evidence. Require a short exposure, a Dual ISO floor
// and a lit picture before overriding a night classification with a missing aperture.
bool hasRecoverableFloorSignal( const LookAssistStats &raw, const LookAssistStats &meter );
bool lookAssistManualDaytimeCandidate( const LookAssistStats &raw, int captureHour );
bool lookAssistDaytimeMixedLight( const LookAssistStats &raw, const LookAssistStats &meter,
                                  const LookAssistRenderedPicture &picture );
LookAssistScene lookAssistResolveNightWithDaylightPatch(
    LookAssistStats &raw, const LookAssistStats &meter,
    const LookAssistWhiteBalanceResolution &wb, const LookAssistStats &post );

// Called only after reverting the entire rejected grade. Probe the restored grade
// at bounded exposure settings, leaving raw levels, WB and the dynamic curve alone.
bool lookAssistFloorBalanceImproves( const LookAssistStats &before, const LookAssistStats &after,
                                     int minSamples, int temperature );
bool lookAssistFloorToneImproves( const LookAssistStats &before, const LookAssistStats &after,
                                   int minSamples, int temperature );
int lookAssistRecoverFloorExposure( const LookAssistStats &raw, const LookAssistStats &meter,
                                    const LookAssistPostSafetyInput &input, const QString &warning,
                                    int baseline, int minSamples,
                                    const std::function<bool( int, LookAssistStats * )> &render );

struct LookAssistPostSafetyDecision
{
    QString warning = QStringLiteral("none");
    double visibleGreenAxis = 0.0;
    double neutralGreenAxis = 0.0;
    LookAssistSafetyAction action = LookAssistSafetyAction::Keep;
};

/* Evaluates the full post-applied colour-cast warning ladder (ordinary cast, floor-lifted AWB risk,
 * floor-lifted post-invalid) and returns the safety action (Keep / RetreatExposure / RevertBaseline). */
LookAssistPostSafetyDecision evaluateLookAssistPostSafety( const LookAssistPostSafetyInput &input,
                                                           int appliedExposure,
                                                           int baselineExposure );

// With Dynamic on, try the original temperature and tint on a fresh clone at the SAME exposure and grade.
// Replace the measured input only when that image clears the full safety check.
bool lookAssistTryBaselineWhiteBalance(
    LookAssistPreset &preset, LookAssistPostSafetyInput &input, int appliedExposure, int baselineExposure, int minSamples,
    const std::function<bool( int temperature, int tint, LookAssistStats *stats )> &render );

struct LookAssistPostSafetyOutcome
{
    LookAssistPostSafetyDecision initial;
    LookAssistSafetyAction finalAction = LookAssistSafetyAction::Keep;
    bool retreated = false;
    LookAssistRetreatOutcome retreat;
    int finalExposure = 0;
    QString finalWarning = QStringLiteral("none");
};

/* Runs evaluateLookAssistPostSafety and, when action == RetreatExposure and canAnalyzeProcessedColor,
 * runs lookAssistRunSafetyRetreat through the caller's live/clone callbacks. Used identically by GUI async
 * and headless (and matches GUI sync's exact decision and retreat orchestration). */
LookAssistPostSafetyOutcome lookAssistResolvePostSafety(
    const LookAssistPostSafetyInput &input,
    int appliedExposure,
    int baselineExposure,
    const std::function<int( int exposure )> &applyExposure,
    const std::function<LookAssistRetreatMeasurement()> &measure );

struct LookAssistFrameCandidate
{
    int frame = 0;
    double median = 0.0;
    double p95 = 0.0;
    double clipHigh = 0.0;
    double dynamicRange = 0.0;
    bool flatFloor = false;
};

bool lookAssistShouldScanRepresentativeFrame( const LookAssistStats &currentStats );
int lookAssistSelectRepresentativeFrame( int currentFrame,
                                         const LookAssistStats &currentStats,
                                         const QVector<LookAssistFrameCandidate> &candidates );

struct LookAssistProcessedFrameCandidate
{
    int frame = 0;
    double median = 0.0;
    double p95 = 0.0;
    double clipHigh = 0.0;
    double greenArtifactRatio = 0.0;
    double magentaArtifactRatio = 0.0;
};

QVector<int> lookAssistRankFallbackRetryFrames( int failedFrame,
                                                const QVector<LookAssistProcessedFrameCandidate> &candidates,
                                                int maxResults = 3 );
int lookAssistSelectFallbackRetryFrame( int failedFrame,
                                        const QVector<LookAssistProcessedFrameCandidate> &candidates );

/* ---- The env-gated picture dump (793-F1, MLVAPP_LOOK_ASSIST_PICTURE_DUMP). The look before the safety handling and the
 * look finally shown are two files; look-assist-final-frameN.png is always written AFTER the safety handling. ---- */
QString lookAssistPictureDumpFileName( bool finalLook, int frame );
/* The fields of the look_assist.apply.picture_dump line binding each file to the exposure it shows, BY CONTENT: *Sha256 is
 * the SHA-256 (hex) of the exact PNG bytes this process wrote, empty when the write failed. A file is named only with its
 * digest, and an unwritten one is "none" (r2 adversary A1/A2: a failed write, or a file another writer left or replaced
 * under the same name, never verifies). safety is "keep", "retreat" or "revert". */
QString lookAssistPictureDumpFields( int frame,
                                     int preSafetyExposure,
                                     const QString &preSafetySha256,
                                     int finalExposure,
                                     const QString &finalSha256,
                                     const QString &safety );
/* An MLVAPP_LOOK_ASSIST_PICTURE_DUMP_STATES label names state-<label>.png in the dump directory: 1-64 of [A-Za-z0-9_-],
 * so it can never leave the directory or name another dump file (r2 adversary A1, pass 3). */
bool lookAssistPictureDumpStateLabelValid( const QString &label );

/* ---- LOOK-ASSIST-DYNAMIC-1: Dynamic / Time-Keyframed Look Assist ----
 * Smooth, anti-pump, highlight-protected per-frame exposure and white-balance
 * tracking. Pure functions of their arguments; shared by GUI, headless export,
 * and unit tests. */
enum class LookAssistMode
{
    Static = 0,
    DynamicKeyframed = 1
};

struct LookAssistKeyframe
{
    int frameIndex = 0;
    int exposure = 0;
    int temperature = 6000;
    int tint = 0;

    bool operator==( const LookAssistKeyframe &other ) const
    {
        return frameIndex == other.frameIndex
            && exposure == other.exposure
            && temperature == other.temperature
            && tint == other.tint;
    }

    bool operator!=( const LookAssistKeyframe &other ) const
    {
        return !( *this == other );
    }
};

struct LookAssistDynamicConfig
{
    double sampleIntervalSeconds = 1.25;
    int maxKeyframes = 48;
    int exposureDeadbandUnits = 8;
    double miredDeadband = 8.0;
    int tintDeadbandUnits = 2;
    double emaAlpha = 0.35;
    int maxExposureExcursion = 200;
    double maxMiredExcursion = 120.0;
    int maxTintExcursion = 25;
};

struct LookAssistDynamicSample
{
    int frameIndex = 0;
    bool valid = false;
    int exposure = 0;
    int temperature = 6000;
    int tint = 0;
    bool exposureFallback = false; // Keep the editable grade without certifying a measurement.
};

// Match lookAssistExposureForTarget. Its fallback is not a measured zero.
inline bool usableLookAssistExposure( double median ) { return median > 1.0; }

// A curve can contain just the anchor both for constant lighting and for
// failed metering. Decide from the scheduled readings before smoothing.
inline bool measuredLookAssistCut( double anchorMedian, int anchor,
                                   const std::vector<int> &frames,
                                   const std::vector<LookAssistDynamicSample> &readings )
{
    if( !( anchorMedian >= 8.0 ) || frames.size() < 2 || readings.size() != frames.size() )
        return false;
    bool measuredAwayFromAnchor = false;
    for( std::size_t i = 0; i < frames.size(); ++i )
    {
        if( !readings[i].valid || readings[i].exposureFallback
            || readings[i].frameIndex != frames[i] ) return false;
        if( frames[i] != anchor ) measuredAwayFromAnchor = true;
    }
    return measuredAwayFromAnchor;
}

static const int kLookAssistExposureMin = -400;
static const int kLookAssistExposureMax = 400;
static const int kLookAssistDynamicMaxSerializedKeyframes = 256;

struct LookAssistKeyframeCurve
{
    std::vector<LookAssistKeyframe> keyframes;

    bool isEmpty() const { return keyframes.empty(); }
    bool isDynamic() const { return keyframes.size() >= 2; }

    /* Evaluates the curve at frameIndex using Fritsch-Carlson Monotone Cubic Hermite
     * interpolation in (exposure, mired, tint) space. Temperature is quantized to 10 K
     * steps in [2000, 10000], exposure to [-400, 400], tint to [-100, 100]. */
    LookAssistKeyframe evaluate( int frameIndex ) const;

    /* Shifts every keyframe by a manual trim offset and clamps to slider bounds. */
    void applyManualOffset( int dExp, int dTemp, int dTint );

    /* Strict compact serialization: "frame:exp:temp:tint;..." (max 256 keyframes). */
    QString serialize() const;

    /* Strict parser: requires non-empty valid entries, max 256 keyframes, strictly
     * increasing frame indices >= 0, and values within slider ranges. */
    static bool parse( const QString &text, LookAssistKeyframeCurve *out );
};

/* No key of a built curve is further from the anchor's exposure than the bound it was built with
 * (LookAssistDynamicConfig::maxExposureExcursion). compare_look_assist_apply.py checks the same of a record. */
inline bool lookAssistCurveWithinExcursion( const LookAssistKeyframeCurve &curve, int anchorExposure, int maxExcursion )
{
    const int64_t anchor = qBound( kLookAssistExposureMin, anchorExposure, kLookAssistExposureMax );
    const int64_t bound = qMax( 0, maxExcursion );
    for( const LookAssistKeyframe &key : curve.keyframes )
        if( key.exposure < anchor - bound || key.exposure > anchor + bound ) return false;
    return true;
}

/* Computes the strictly increasing 0-based frame schedule in [cutIn0, cutOut0]
 * for dynamic Look Assist sampling, capped to cfg.maxKeyframes. */
std::vector<int> lookAssistDynamicSampleFrames(
    int cutIn0,
    int cutOut0,
    double fps,
    const LookAssistDynamicConfig &cfg = LookAssistDynamicConfig() );

/* Builds a smooth, anti-pump keyframe curve from raw per-sample estimates:
 * sort/dedup -> slider/wb/excursion clamp -> 3-tap median spike filter ->
 * bidirectional zero-phase EMA (s[0] = anchor) -> per-channel hysteresis deadband
 * + plateau-end knot emission -> constant-lighting collapse to 1 keyframe. */
LookAssistKeyframeCurve buildLookAssistKeyframeCurve(
    const std::vector<LookAssistDynamicSample> &rawSamples,
    const LookAssistKeyframe &anchorKeyframe,
    const LookAssistWhiteBalanceBounds &wbBounds,
    const LookAssistDynamicConfig &cfg = LookAssistDynamicConfig() );

// Only a measured exposure target and every requested sample qualify for replay.
// RGB alone cannot establish whether a requested dark frame was applied.
inline bool lookAssistDynamicMeasurementComplete( double anchorMedian, bool unverifiedDarkFrame,
                                                  bool allFramesMeasured )
{
    return anchorMedian >= 8.0 && !unverifiedDarkFrame && allFramesMeasured;
}

// Require both overall cut completion and per-reading exposure measurement
// (never certifying an exposureFallback reading such as median <= 1.0).
inline bool finalizeDynamicLookAssistMeasurement( double anchorMedian,
                                                  bool unverifiedDarkFrame,
                                                  int anchorFrame,
                                                  const std::vector<int> &sampleFrames,
                                                  const std::vector<LookAssistDynamicSample> &orderedSamples,
                                                  std::size_t validSampleCount,
                                                  bool *outAllSamplesMeasured )
{
    const bool strictMeasured = measuredLookAssistCut(
        anchorMedian, anchorFrame, sampleFrames, orderedSamples );
    if( outAllSamplesMeasured ) *outAllSamplesMeasured = false;
    if( !lookAssistDynamicMeasurementComplete( anchorMedian, unverifiedDarkFrame,
                                               validSampleCount == sampleFrames.size() ) )
        return false;
    if( outAllSamplesMeasured ) *outAllSamplesMeasured = strictMeasured;
    return true;
}

// Two neutral histograms measured over the same thumbnail coordinates.
// Match intensity within each pair. Count shared midtones separately so a
// dim fallback cannot by itself displace the full RAW patch solve.
// Only median and balance fields are populated. The caller owns both RGB buffers.
struct LookAssistDynamicNeutralPair
{
    LookAssistStats anchor;
    LookAssistStats sample;
};
LookAssistDynamicNeutralPair lookAssistDynamicNeutralPair(
    const unsigned char *anchorRgb, const unsigned char *sampleRgb, int pixels,
    double anchorMedian, double sampleMedian );

// A broad field of low-chroma midtones can guide WB without another full RAW decode.
bool lookAssistPreferDynamicNeutralBalance( const LookAssistStats &stats, int pixelCount );

/* Resolves one dynamic sample's white balance from an optional neutral-patch solve
 * (stability-checked against the anchor) with anchor-relative residual fallback,
 * clamped to wbBounds. Lives in LookAssistAnalysis so consumers share one stability gate. */
void lookAssistResolveDynamicSampleWhiteBalance(
    const LookAssistStats &sampleStats,
    const LookAssistAutoWhiteBalancePatch &patch,
    bool hasPatchSolve,
    int solvedTemperature,
    int solvedTint,
    const LookAssistKeyframe &anchorKeyframe,
    const LookAssistWhiteBalanceBounds &wbBounds,
    int *outTemperature,
    int *outTint,
    const LookAssistStats &neutralReference );

/* Strict XML boundary parser for <lookAssistDynamic>: accepts only "1"/"true" (true)
 * and "0"/"false" (false), case-insensitively after trimming; rejects garbage as false. */
bool parseLookAssistDynamicXmlFlag( const QString &text, bool *validOut = nullptr );

/* Strict XML boundary canonicalizer for <lookAssistKeyframes>: validates via
 * LookAssistKeyframeCurve::parse and returns canonical serialize(), or empty string. */
QString canonicalizeLookAssistKeyframes( const QString &raw );

/* Deterministic 16-hex SHA-256 digest of a dynamic curve's canonical serialization
 * (empty string when !curve.isDynamic()), used to key CinemaDNG resume records. */
QString lookAssistDynamicCurveDigest( const LookAssistKeyframeCurve &curve );

} // namespace lookassist

#endif // LOOKASSISTANALYSIS_H
