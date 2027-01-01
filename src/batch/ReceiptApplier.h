#ifndef RECEIPTAPPLIER_H
#define RECEIPTAPPLIER_H

/* C API types — mlvObject_t and processingObject_t are anonymous typedefs,
 * so we must include the full header (forward declaration won't work). */
#include "../../src/mlv_include.h"
#include "LookAssistAnalysis.h"
#include "../mlv/analysis_io.h"
#include <functional>
#include <thread>
#include <utility>
#include <vector>

class ReceiptSettings;
namespace rawlevels { struct Policy; }

/* Applies parsed ReceiptSettings to the runtime mlvObject_t / processingObject_t
 * using the same C API calls the GUI's setSliders() triggers through its
 * signal chain.  This is the standalone batch-mode equivalent.
 *
 * Also provides a FINGERPRINT printer that reads back the actual runtime
 * state from the objects — proving settings reached the pipeline. */
class ReceiptApplier
{
public:
    // Each sampler thread installs its own callback. Keep the earlier budget
    // active inside nested helpers, and restore it even on an early return.
    class AnalysisIoScope
    {
        std::function<bool()> stop;
        mlvAnalysisBudget_t previous;
        static int stopped(const void *ctx)
        {
            const auto &scope = *static_cast<const AnalysisIoScope *>(ctx);
            return (scope.previous.stop && scope.previous.stop(scope.previous.context))
                || (scope.stop && scope.stop());
        }
    public:
        explicit AnalysisIoScope(std::function<bool()> check)
            : stop(std::move(check)), previous{}
        {
            if (stop) previous = mlvSwapAnalysisBudget({stopped, this});
        }
        ~AnalysisIoScope() { if (stop) mlvSwapAnalysisBudget(previous); }
        AnalysisIoScope(const AnalysisIoScope &) = delete;
        AnalysisIoScope &operator=(const AnalysisIoScope &) = delete;
    };

    /* Apply all CDNG-relevant receipt settings to the MLV pipeline.
     * receipt is non-const because the GUI logic mutates certain fields
     * (e.g. dualIsoForced, dualIso) during application. */
    /* sol r3 A7: clamp every slider-backed receipt value to its GUI slider range (receipt_grade::kSliderRanges),
     * as setSliders does by putting the value on the slider. A temperature of -1 (as shot) is kept. Called by
     * applyToMlv and ReceiptGradeApplier::applyGrade; idempotent. */
    static void clampToGuiRanges(ReceiptSettings *receipt);

    // Shared only by the opt-in, single-export parity diagnostic.
    static QString sourceDigest(mlvObject_t *video);
    static QString rawFingerprint(mlvObject_t *clip);
    static bool floorRecoveryBlocked(ReceiptSettings &grade);
    static void applyReceiptExrMode(bool checked, processingObject_t *processing);

    // Preliminary measurements for manual-lens floor recovery use the
    // receipt's EXR mode. Ordinary receipt application and unrelated looks
    // retain their original pipeline state, including on failed probes.
    class RecoveryMeterExr
    {
    public:
        RecoveryMeterExr( processingObject_t *p, bool candidate, bool checked )
            : stage( candidate ? p : nullptr ), previous( stage ? stage->exr_mode : 0 )
        {
            if( stage ) applyReceiptExrMode( checked, stage );
        }
        void restore()
        {
            if( stage ) stage->exr_mode = previous;
            stage = nullptr;
        }
        ~RecoveryMeterExr() { restore(); }
        RecoveryMeterExr( const RecoveryMeterExr & ) = delete;
        RecoveryMeterExr &operator=( const RecoveryMeterExr & ) = delete;
    private:
        processingObject_t *stage;
        int previous;
    };
    static QString lookAssistMetadataDigest(const mlvObject_t *clip);
    static QString lookAssistVideoIndexDigest(const frame_index_t *index, size_t count);
    static QString frameDigest(const uint16_t *rgb, size_t samples);
    static QString gradationDigest(const processingObject_t *processing);

    /* rawLevels (RAW-LEVELS-AUTO-DETECT-1): when given, the RAW levels are validated and fixed into the receipt by
     * rawlevels::resolveReceiptRawLevels right after the dual-ISO sanitizer (as setSliders does) and logged as
     * "[BATCH] RAW_LEVELS ..."; nullptr = no validation. */
    enum class DualIsoSelection { ImportedReceipt, LiveControls };
    static bool hasLiveDualIsoCalibration(ReceiptSettings &receipt);
    static void applyToMlv(ReceiptSettings *receipt,
                            mlvObject_t *mlvObject,
                            processingObject_t *processingObject,
                            const rawlevels::Policy *rawLevels = nullptr,
                            DualIsoSelection selection = DualIsoSelection::ImportedReceipt,
                            const std::function<bool()> &expired = {});

    /* Canonical raw black/white level application from receipt to mlvObject + llrawproc + processingObject
     * (native-range clamp, black/white pair clamp, 16-bit processing bit-depth scaling, DNG level reset).
     * When resetUnsetToOriginal is true (e.g. Look Assist RevertBaseline), -1 receipt levels restore the
     * clip's original header defaults instead of leaving a prior runtime override intact. */
    static void applyRawLevelsToRuntime(ReceiptSettings *receipt,
                                        mlvObject_t *mlvObject,
                                        processingObject_t *processingObject,
                                        bool resetUnsetToOriginal = false);

    /* Read back actual runtime state from mlvObject/processingObject and
     * print a structured [BATCH] FINGERPRINT line via BatchLogger.
     * Can be called even when no receipt was loaded (prints defaults). */
    static void printFingerprint(mlvObject_t *mlvObject,
                                 processingObject_t *processingObject);

    /* Batch/headless equivalent of Auto Look Assist.
     * Generates fresh clip-local DNG defaults from the currently opened MLV
     * instead of reusing a GUI receipt baseline captured from another clip.
     * masterScenePass is internal: a corroborated daylight clip that neither an accepted patch nor a
     * verified surface backs re-runs itself with the recorded-exposure daylight hypothesis off, i.e. exactly
     * as master analysed it. Callers leave it false. */
    static bool applyHeadlessLookAssist(ReceiptSettings *receipt,
                                        mlvObject_t *mlvObject,
                                        processingObject_t *processingObject,
                                        uint32_t analysisFrame,
                                        bool masterScenePass = false);

    // Frees the lock of the RAW state that its owner has just taken, also when a read under it throws.
    struct RawUnlock
    {
        pthread_mutex_t *mutex;
        ~RawUnlock() { pthread_mutex_unlock( mutex ); }
    };

    // A pixel map as it is on a clip, with its status (pixelproc.c): a frame that finds none makes its own, or reads a file.
    struct PixelMap
    {
        int status = 0;
        std::vector<std::pair<int, int>> pixels;   // x, y
        bool operator==( const PixelMap &other ) const { return status == other.status && pixels == other.pixels; }
    };
    // The levels, the chroma smoothing and the pixel maps that a clip is decoded with. The solver can leave them different from
    // what its receipt gives on a fresh clip: it restores a baseline in the receipt only, it takes a white over the range of the
    // bit depth, and its maps come from the frames it has read and from the map files as they were then.
    struct RawState
    {
        int chromaSmooth = 0, black = 0, white = 0, dngBlack = 0, dngWhite = 0, processingWhite = 0;
        float processingBlack = 0.0f;
        PixelMap badPixels, focusPixels;
        bool operator==( const RawState &other ) const
        {
            return chromaSmooth == other.chromaSmooth && black == other.black && white == other.white
                && dngBlack == other.dngBlack && dngWhite == other.dngWhite
                && processingWhite == other.processingWhite && processingBlack == other.processingBlack
                && badPixels == other.badPixels && focusPixels == other.focusPixels;
        }
    };
    // Both take the lock of the RAW state. applyRawState() is false when there is no memory for a map.
    static RawState rawState( mlvObject_t *mlvObject, processingObject_t *processingObject );
    static bool applyRawState( const RawState &state, mlvObject_t *mlvObject, processingObject_t *processingObject );

    // Returned only after the final safety pass, including a possible master-scene retry.
    struct AnalysisResult
    {
        lookassist::LookAssistStats raw, balance;
        lookassist::LookAssistWhiteBalanceBounds bounds;
        QString scene, wbSource, wbDecision, warning;
        int baseTemperature = 6000, baseTint = 0;
        bool processed = false, wbValid = false, autoChroma = false, fallback = false;
        bool dependsOnDynamic = false;   // LookAssistPreset::dependsOnDynamic of the grade
        // Valid only for a fresh, fully measured dynamic cut. Saved keys are not measurements.
        int measuredFirst = -1, measuredLast = -1, measuredAnchor = -1;
        // What the dynamic curve of this grade is sampled with, beside bounds. curveDownscale is 0 when the grade gets none.
        int curveDownscale = 0;
        lookassist::LookAssistKeyframe curveAnchor;
        RawState curveRaw;
        bool curveDeferred = false;      // the caller asked for no sampled curve, and one is still to be sampled
    };
    // Deferred: everything but the sampled dynamic curve, which the caller samples later (DynamicLookAssistSampler). A saved
    // curve is kept either way.
    enum class CurveSampling { Inline, Deferred };
    static bool applyHeadlessLookAssist(ReceiptSettings *receipt, mlvObject_t *video,
                                        processingObject_t *processing, uint32_t frame,
                                        bool masterScenePass, AnalysisResult *result,
                                        const QString &evidenceId = QString(),
                                        const std::function<bool()> &expired = {},
                                        CurveSampling curveSampling = CurveSampling::Inline);
    // The first and the last frame, from 0, that the solver samples a curve over. cutIn and cutOut are those of a receipt. A cut that
    // is empty or runs backwards is its first frame alone, and one frame gives no curve.
    static std::pair<int, int> dynamicCurveCut( uint32_t cutIn, uint32_t cutOut, int totalFrames );
    // How often sampleDynamicLookAssistCurve() was called in this process.
    static int dynamicCurveSamplingRuns();

    /* Pushes the grade applyHeadlessLookAssist wrote into the receipt (exposure, contrast, pivot, vibrance, shadows,
     * highlights and, when it is not the default, the gradation curve) into the processing object, mapped the way the
     * app's slider handlers map them (MainWindow.cpp on_horizontalSlider*_valueChanged; curve channels Y = 0, R = 1,
     * G = 2, B = 3, as the Curves widget pushes them; a curve string with fewer than four lines pushes nothing, as the
     * widget does). A rendered frame shows only processing-object state, so a rendered export calls this after
     * applyHeadlessLookAssist returned true. (A CDNG export carries only Look Assist's exposure, raw levels and white
     * balance, as DNG metadata; it has no carrier for these sliders or the curve.) White balance is not touched
     * (applyHeadlessLookAssist already set it). Null-safe. The curve is all four channels or none: false (with a
     * WARNING line) when a non-default curve was not pushed, because it is malformed, a channel's setter refused it (all
     * four tables are then restored) or memory ran out; the sliders are pushed either way. Never throws. */
    static bool applyLookAssistGradeToProcessing(ReceiptSettings *receipt,
                                                 processingObject_t *processingObject);

    /* The clip's recorded (as-shot) white balance as the app's temperature / tint controls
     * (tint in receipt units), decoded by WBAL.wb_mode: kelvin only in WB_KELVIN, the wbgain_* neutral
     * only in WB_CUSTOM (DNG sequences), presets mapped to their kelvin, default 6000 K. The ONE
     * decoder: MainWindow::setWhiteBalanceFromMlv calls it, and Look Assist (GUI and headless) uses it
     * as the fallback prior when no neutral patch can be trusted. */
    static void resolveLookAssistBaselineWhiteBalance(ReceiptSettings *receipt, mlvObject_t *clip);
    static bool asShotWhiteBalanceControls(mlvObject_t *mlvObject,
                                           int *temperature,
                                           int *tint);

    static bool useManualDualIsoAnchor(mlvObject_t *video);
    static bool manualDaytime(mlvObject_t *video, const lookassist::LookAssistStats &raw);
    static bool checkMixedLight(lookassist::LookAssistWhiteBalanceRequest &request,
                                const lookassist::LookAssistStats &meter);
    // Probe only private processing clones. The caller supplies a copy of the restored receipt.
    // Empty means no loaded, validated external calibration could be proven.
    static QByteArray loadedDarkFrameDigest(mlvObject_t *video, bool loadIfNeeded = false);
    // The same for a caller that holds the lock of the RAW state. It loads nothing.
    static QByteArray lockedDarkFrameDigest(const mlvObject_t *video);
    static bool snapshotLiveDarkFrame(ReceiptSettings &copy, mlvObject_t *video, const QString &path);
    static bool matchesDarkFrame(ReceiptSettings &receipt, mlvObject_t *video);
    static bool recoverLookAssistFloor(
        ReceiptSettings &grade, mlvObject_t *video, processingObject_t *processing, int frame,
        int scale, int width, int height, const lookassist::LookAssistStats &raw,
        const lookassist::LookAssistStats &meter, const lookassist::LookAssistPostSafetyInput &input,
        const QString &warning, bool mixedLight, const std::function<bool()> &expired = {});

    /* The dual-ISO recovery ISO Look Assist credits against the aperture-bounded EV100: the second ISO llrawproc
     * decoded from the DISO block at clip open (its isoValue is an encoding, not an ISO), and only for a clip whose
     * DISO block is VALID; 0 otherwise (a forced dual ISO has no recorded recovery ISO). */
    static int lookAssistRecoveryIso(mlvObject_t *mlvObject);

    /* The downscaled PROCESSED thumbnail (same source and path as
     * get_area_average_downscale_thumnail) rendered at an explicit exposure, through a private clone of
     * the live processing object -- nothing shared is mutated. Look Assist judges colour on a daylight
     * clip at the exposure it is about to apply, so the neutral-patch search sees the picture the user
     * will see whatever exposure the receipt currently holds. False when it could not be rendered. */
    static bool processedThumbnailAtExposure(mlvObject_t *mlvObject,
                                             int frameIndex,
                                             int downscaleFactor,
                                             int cpuCores,
                                             double exposureStops,
                                             unsigned char *outBuffer,
                                            const std::function<bool()> &expired = {});

    /* The display-space exposure meter: the robust (median of three) display-referred statistics of the clip,
     * rendered at 15 / 50 / 85 % of its frames through the cache-free processed-thumbnail primitive with the
     * live exposure / contrast / shadows / highlights / vibrance, at the analysis downscale the caller took
     * its RAW thumbnail at. presetForLookAssistScene aims its exposure at them. The ONE meter: the GUI
     * (every playback scale) and the headless applier call this and nothing else, and nothing here reads
     * the playback scale, so the same clip gets the same statistics wherever it is analysed. out->median > 0
     * only when at least one frame rendered; false (out untouched) otherwise. validSamples, when given,
     * receives how many of the three frames rendered. */
    static bool lookAssistDisplayMeter(mlvObject_t *mlvObject,
                                       int analysisFrame,
                                       int downscaleFactor,
                                       int cpuCores,
                                       lookassist::LookAssistStats *out,
                                       int *validSamples = nullptr,
                                       const std::function<void(int completed, int total)> &progressCallback = nullptr,
                                       const std::function<bool()> &cancelled = {});

    /* The same processed thumbnail at an explicit exposure AND white balance (temperature in K, tint in
     * receipt units), through a private clone: the exposure at the PLANNED stops (the preset's, without the
     * display offset the live viewport adds) and the white balance under test, nothing else varied. isolated =
     * the cache-free render whose raw read is ALSO read-only on llrawproc (pixel maps, their versions and
     * status, force search, stripe one-shot go to a per-thread shadow); only measure-only analysis passes it
     * (lookAssistMeasureOnlyRenderer). The cache-backed render is what the GUI sync path and the headless
     * applier use for every Look Assist thumbnail that decides something. The ONE renderer behind the
     * daylight refinement for GUI sync (async is routed to sync) and headless. */
    static bool processedThumbnailAtBalance(mlvObject_t *mlvObject,
                                            int frameIndex,
                                            int downscaleFactor,
                                            int cpuCores,
                                            double exposureStops,
                                            int temperature,
                                            int tint,
                                            bool isolated,
                                            unsigned char *outBuffer,
                                            bool displayLevels = false,
                                            const std::function<bool()> &expired = {});

    /* processedThumbnailAtBalance + analyzeLookAssistThumbnail as the callback the shared white-balance
     * resolution asks about the picture. */
    static lookassist::LookAssistRenderBalanceFn lookAssistBalanceRenderer(mlvObject_t *mlvObject,
                                                                     int frameIndex,
                                                                     int downscaleFactor,
                                                                     int thumbWidth,
                                                                     int thumbHeight,
                                                                     int cpuCores,
                                                                     bool isolated,
                                                                     bool displayLevels = false,
                                            const std::function<bool()> &expired = {});

    /* The renderer for a MEASURE-ONLY check (the window-lit verification in both consumers): the isolated,
     * read-only render above, so measuring cannot change any shared processing or low-level raw state. */
    static lookassist::LookAssistRenderBalanceFn lookAssistMeasureOnlyRenderer(mlvObject_t *mlvObject,
                                                                         int frameIndex,
                                                                         int downscaleFactor,
                                                                         int thumbWidth,
                                                                         int thumbHeight,
                                                                         int cpuCores,
                                            const std::function<bool()> &expired = {});

    /* The same measure-only render at the DISPLAY's levels (MLV_PROCESSED_THUMBNAIL_DISPLAY_LEVELS): the window-lit
     * check's last question, whether the balance it applies is neutral where the display shows the surface
     * (LOOK-ASSIST-M16-CAST-1). Identical to the render above outside HQ dual-ISO. */
    static lookassist::LookAssistRenderBalanceFn lookAssistMeasureOnlyDisplayRenderer(mlvObject_t *mlvObject,
                                                                                int frameIndex,
                                                                                int downscaleFactor,
                                                                                int thumbWidth,
                                                                                int thumbHeight,
                                                                                int cpuCores,
                                            const std::function<bool()> &expired = {});

    /* 8-bit raw-thumbnail white ceiling (85% linear headroom below the thumbnail's actual output white level:
     * HQ Dual-ISO dng output levels when llrpHQDualIso is active, otherwise unscaled RAWI levels). */
    static double lookAssistRawThumbnailWhiteCeiling(mlvObject_t *mlvObject);

    /* ---- LOOK-ASSIST-DYNAMIC-1: Dynamic / Time-Keyframed Look Assist ---- */
    struct DynamicLookAssistFrameState
    {
        bool initialized = false;
        int lastExposure = 0;
        int lastTemperature = 6000;
        int lastTint = 0;
    };

    // Shared anchor settings for the exposure and white-balance sampling pass.
    static mlv_processed_thumbnail_settings_t dynamicLookAssistMeterSettings(
        const lookassist::LookAssistKeyframe &anchorKeyframe );

    /* Samples a clip across [cutIn0, cutOut0] using one cache-free processed thumbnail per sample
     * frame (read-only on llrawproc), estimating highlight-protected exposure deltas and neutral-patch /
     * balance WB updates, then builds a smooth anti-pump keyframe curve via buildLookAssistKeyframeCurve.
     * Safe to run on a background worker thread with a private mlvObject_t / processingObject_t.
     * workersStarted reports the actual sampling team size (one for the serial path,
     * zero before dispatch). workersSampled counts those returning at least one
     * valid metered sample, excluding the anchor copied without a render. */
    static bool sampleDynamicLookAssistCurve(mlvObject_t *mlvObject,
                                             const processingObject_t *baseProcessing,
                                             int cutIn0,
                                             int cutOut0,
                                             const lookassist::LookAssistKeyframe &anchorKeyframe,
                                             const lookassist::LookAssistWhiteBalanceBounds &wbBounds,
                                             int downscaleFactor,
                                             int cpuCores,
                                             const lookassist::LookAssistDynamicConfig &cfg,
                                             lookassist::LookAssistKeyframeCurve *outCurve,
                                             const std::function<bool()> &isCancelled = nullptr,
                                             const std::function<void(int completed, int total)> &progressCallback = nullptr,
                                             const std::vector<mlvObject_t *> &parallelMlvObjects = {},
                                             int *workersStarted = nullptr,
                                             int *workersSampled = nullptr,
                                             bool *allSamplesMeasured = nullptr,
                                             ReceiptSettings *requestedReceipt = nullptr,
                                             bool *threadThrew = nullptr);   // whether an exception ended a thread of the team

    // Makes the threads of the sampling team in place of std::thread, which throws std::system_error when the system has none. The
    // calling thread then does the work of that worker itself. Only while no sampler is at work; nullptr is std::thread again.
    using WorkerThreadMaker = std::function<std::thread( std::function<void()> )>;
    static void setWorkerThreadMakerForTests( WorkerThreadMaker maker );

    /* Evaluates curve at frameIndex and pushes exposure + white balance to processingObject only when
     * the quantized (exposure, temperature, tint) triple changed relative to *state. Returns true iff
     * processingObject was updated. */
    static bool applyDynamicLookAssistForFrame(const lookassist::LookAssistKeyframeCurve &curve,
                                               processingObject_t *processingObject,
                                               int frameIndex,
                                               DynamicLookAssistFrameState *state);

    /* Shared batch-export gate for Dynamic Look Assist (used by both rendered video and CinemaDNG
     * export): returns true and populates *outCurve only when headless Look Assist actually applied
     * (so MLVAPP_NO_LOOK_ASSIST=1 or safety fallback disables Dynamic keyframes consistently in both
     * export paths), Look Assist + Dynamic are enabled on receipt, and the receipt holds a valid
     * multi-keyframe dynamic curve. */
    static bool resolveBatchDynamicLookAssistCurve(bool lookAssistApplied,
                                                   ReceiptSettings *receipt,
                                                   lookassist::LookAssistKeyframeCurve *outCurve);

    /* RAII guard that binds an explicit Dynamic Look Assist processingObject_t as the
     * active thread-local processing override during rendered export frame decode, so
     * reopened Dynamic CinemaDNG sequences do not double-apply their embedded DNG
     * BaselineExposure/AsShotNeutral on top of the active Dynamic Look Assist curve
     * (1:1 parity with GUI preview). */
    struct ScopedDynamicExportOverride
    {
        processingObject_t *prev = nullptr;
        bool active = false;
        ScopedDynamicExportOverride(bool enable, processingObject_t *proc)
            : active(enable && proc != nullptr)
        {
            if( active ) prev = mlvSetThreadLocalProcessingOverride( proc );
        }
        ~ScopedDynamicExportOverride()
        {
            if( active ) mlvSetThreadLocalProcessingOverride( prev );
        }
        ScopedDynamicExportOverride(const ScopedDynamicExportOverride &) = delete;
        ScopedDynamicExportOverride &operator=(const ScopedDynamicExportOverride &) = delete;
    };

private:
    ReceiptApplier() = delete; /* Pure static — no instances */
};

#endif // RECEIPTAPPLIER_H
