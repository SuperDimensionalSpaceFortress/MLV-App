/*!
 * \file RenderFrameThread.h
 * \author masc4ii
 * \copyright 2017
 * \brief The render thread
 */

#ifndef RENDERFRAMETHREAD_H
#define RENDERFRAMETHREAD_H

#include <QThread>
#include <QMutex>
#include <QWaitCondition>
#include <QString>
#include <QJsonObject>
#include "../../src/mlv_include.h"
#include "MainWindowGpuPreviewPolicy.h"
#include "Debayered16ReconReusePolicy.h"
#include "DynamicLookSet.h"
#include "Phase3Mode.h"
#include "PlaybackAmazeOffloadPolicy.h"
#include "PlaybackDecodeRenderOverlap.h"
#include "PlaybackReconWarmRun.h"
#include "PlaybackScaling.h"

#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

class DecodeWorker;
class ReconWorker;

class RenderFrameThread : public QThread
{
    Q_OBJECT

public:
    enum OutputMode
    {
        OutputProcessed8 = 0,
        OutputProcessed16,
        OutputDebayered16
    };

    /* CPU-DEBAYERED16-REUSE-PHASE3-RECON-1 r2: every debayered-16 render
     * attempt by outcome, presented or not (thread-safe reads). */
    const Debayered16ReconReuseCounters & debayered16ReconReuseCounters( void ) const
    {
        return m_debayered16ReconReuseCounters;
    }

    enum class SlotState : uint8_t
    {
        Idle = 0,
        Requested,
        Decoding,
        Decoded,
        ReconReady,
        Recon,
        ProcessReady,
        Processing,
        Ready,
        Presenting
    };

    struct GpuPlaybackReconTextureState
    {
        struct LutSnapshot
        {
            std::vector<int> raw2ev;
            std::vector<int> ev2raw;
            std::vector<double> mixCurve;
            std::vector<double> fullresCurve;
            std::vector<float> randn05;
        };

        struct LutSnapshotKey
        {
            const int *raw2ev = nullptr;
            const int *ev2raw = nullptr;
            const double *mixCurve = nullptr;
            const double *fullresCurve = nullptr;
            const float *randn05 = nullptr;
            int width = 0;
            int height = 0;
            int blackLevel = 0;
            int whiteLevel = 0;
            int whiteDarkened = 0;
            int blackDelta = 0;
            double evCorrection = 0.0;
            double darkNoise = 0.0;
            int interpMethod = 0;
            bool useAliasMap = false;
            bool useFullres = false;
            int chromaSmoothMethod = 0;
            /* adversary r13 A1: no ISO pattern in this key. The snapshot copies tables that do not depend on it (the
             * texture state below carries the pattern), and a per-pattern snapshot would give the backend new table
             * addresses on every pattern-only change, so its LUT key would re-upload unchanged tables. */
            bool applyDither = false;
            uint64_t processingGeneration = 0;
            /* adversary r7 A1: llrpGpuPlaybackReconState_t::lut_generation of the source tables. */
            uint64_t lutGeneration = 0;

            bool operator==( const LutSnapshotKey &other ) const
            {
                return raw2ev == other.raw2ev
                    && ev2raw == other.ev2raw
                    && mixCurve == other.mixCurve
                    && fullresCurve == other.fullresCurve
                    && randn05 == other.randn05
                    && width == other.width
                    && height == other.height
                    && blackLevel == other.blackLevel
                    && whiteLevel == other.whiteLevel
                    && whiteDarkened == other.whiteDarkened
                    && blackDelta == other.blackDelta
                    && evCorrection == other.evCorrection
                    && darkNoise == other.darkNoise
                    && interpMethod == other.interpMethod
                    && useAliasMap == other.useAliasMap
                    && useFullres == other.useFullres
                    && chromaSmoothMethod == other.chromaSmoothMethod
                    && applyDither == other.applyDither
                    && processingGeneration == other.processingGeneration
                    && lutGeneration == other.lutGeneration;
            }
        };

        struct LutCacheEntry
        {
            LutSnapshotKey key;
            std::shared_ptr<const LutSnapshot> luts;
            uint64_t lastUse = 0;
        };

        bool valid = false;
        int width = 0;
        int height = 0;
        int blackLevel = 0;
        int whiteLevel = 0;
        int whiteDarkened = 0;
        int blackDelta = 0;
        double evCorrection = 0.0;
        double darkNoise = 0.0;
        int interpMethod = 0;
        bool useAliasMap = false;
        bool useFullres = false;
        int chromaSmoothMethod = 0;
        std::array<int, 4> isBright{{0, 0, 0, 0}};
        bool applyDither = false;
        bool reducedIsoNotch = false;
        uint64_t processingGeneration = 0;
        /* Identity of the frame this recon state was prepared for, threaded
         * through explicitly (see llrpGpuPlaybackReconState_t::frame_id) so
         * the async-H2D preupload gate has a value it can trust regardless
         * of which thread ends up presenting this frame. */
        uint64_t frameId = 0;
        /* adversary r7 A1: the source tables' lut_generation, handed to the backend's LUT key (MainWindow.cpp). */
        uint64_t lutGeneration = 0;
        std::shared_ptr<const LutSnapshot> luts;
    };

    /* LOOK-ASSIST-DYNAMIC-1: per-frame exposure / white-balance override evaluated
     * from a dynamic Look Assist keyframe curve. processingClone is a GUI-snapshotted
     * immutable clone bound via thread-local override on the render thread before
     * getMlvProcessedFrame8* / getMlvProcessedFrame16* (never mutating m_pMlvObject->processing). */
    struct DynamicLookOverride
    {
        bool active = false;
        int exposure = 0;
        int temperature = 6000;
        int tint = 0;
        // What the clone was built for; exposure, temperature and tint above stay the wanted grade.
        dynamic_look::Source source = dynamic_look::Source::None;
        dynamic_look::Tuple served;
        std::shared_ptr<processingObject_t> processingClone;
    };

    struct ReadyFrame
    {
        struct PresentationContext
        {
            uint64_t requestSerial = 0;
            uint32_t frameNumber = 0;
            int sceneWidth = 0;
            int sceneHeight = 0;
            int imageWidth = 0;
            int imageHeight = 0;
            int devicePixelRatioMilli = 0;
            bool zoomFitEnabled = false;
            bool fastPlaybackScaleEligible = false;
            uint64_t presentationGeneration = 0;
            /* Requested playback scale factor (1, 2, 4, or 8). The renderer may
             * reject incompatible clip dimensions and report the active scale. */
            int playbackScaleFactor = 1;
            /* LOOK-LABEL-PLAYBACK-INFO-1 r3: the scale the setting or Auto ASKED for (playbackScaleFactorPolicyDecision),
             * before the GPU texture route's clamp; 0 = unknown. The labels match a presented frame on this one. */
            int playbackScaleFactorPolicy = 0;
            /* LOOK-LABEL-PLAYBACK-INFO-1 r21 (adversary pass 20 A2): the debayer menu text in force when this frame was REQUESTED.
             * The debayer field of the playback info reads the presented frame's own, never the live selection. */
            QString debayerName;
            /* INFO-2 r2 (adversary pass 1 A5): whether Dual-ISO reconstruction was applied (Raw Corrections on and a Dual-ISO mode
             * selected) when this frame was REQUESTED. The Dual-ISO field of the playback info describes the displayed image, so
             * it reads the presented frame's own, never the live settings. */
            bool dualIsoOn = false;
            MainWindowGpuPreviewPolicyState gpuPreviewPolicy;
            GpuDisplayViewport::PresentationOptions gpuPresentationOptions;
            GpuPreviewProcessingConfig gpuPreviewProcessingConfig;
            uint64_t gpuPreviewProcessingConfigGeneration = 0;
            QString playbackProcessingReason;
            /* HFR-NATIVE-60FPS-FULLRES-1-MERGE-MASTER r17 (adversary A1 on 6451a8d9): the engine's loop-wrap
             * count (PlaybackWrapRecorder::engineWraps) when this frame was REQUESTED. A frame requested before a
             * wrap is presented after it whenever the draw's own early/tail advance wraps the engine first, so
             * the source-advance tracker reads this beside the live count (presentationLoopWraps). A lookahead
             * request copies its base request's count, and r20: MainWindow::drawFrameReady raises it to the live count
             * when it accepts the frame as the engine's target (presentationAcceptedLookaheadStamp). */
            int engineWrapsAtRequest = 0;
            /* PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1: the engine's POSITION-CORRECTION count
             * (PlaybackWrapRecorder::engineCorrections) when this frame was requested, stamped and raised exactly as
             * engineWrapsAtRequest above, so the presentation that lands on a correction rebases the paint tracker
             * (playback_frame_range::paintCreditHandOff) and one requested before it does not. */
            int engineCorrectionsAtRequest = 0;
            bool playbackActive = false;
            bool dropFramePlaybackActive = false;
            bool renderThreadUsing16BitPreview = false;
            bool renderThreadUsingGpuPreviewProcessing = false;
            bool renderThreadUsingGpuBilinearDebayer = false;
            bool renderThreadUsingGpuAmazeDebayer = false;
            bool gpuAmazeTexturePresentRequested = false;
            bool gpuPlaybackReconTexturePresentRequested = false;
            bool gpuPlaybackReconAmazeTextureProbeRan = false;
            bool gpuPlaybackReconAmazeTexturePresentAdmitted = false;
            QString gpuPlaybackReconAmazeTexturePresentFallbackReason;
            QString gpuPlaybackReconAmazeTexturePresentRenderer;
            QString gpuPlaybackReconTexturePresentFallbackReason;
            bool renderThreadUsingCpuPreviewProcessing = false;
            /* CPU-DEBAYERED16-HONOUR-SCALE-1: MainWindow::drawFrame's admission
             * (debayered16HonourScaleRefusal) of this request's OutputDebayered16
             * frame to the reduced dual-ISO recon at playbackScaleFactor. */
            bool cpuDebayered16HonourScaleAdmitted = false;
            Debayered16HonourScaleRefusal cpuDebayered16HonourScaleRefusal =
                Debayered16HonourScaleRefusal::NotPlaying;
            QString cpuDebayered16HonourScaleReason;
            bool renderThreadUsingPlaybackPreviewProcessing = false;
            bool playbackLookaheadRequest = false;
            uint32_t playbackLookaheadOriginFrame = 0;
            int playbackLookaheadDepth = 0;
            double renderRequestIssueStageTime = 0.0;
            bool playbackTimelineAdvanceRequest = false;
            bool playbackTimelineAdvanceEarly = false;
            bool playbackTimelinePredictiveGpuTexNr = false;
            uint64_t playbackTimelineSourceRequestSerial = 0;
            uint32_t playbackTimelineSourceFrame = 0;
            double playbackTimelineAdvanceIssueStageTime = 0.0;
            double playbackTimelineSourceFrameReadyEmitStageTime = 0.0;
            double playbackTimelineSourceDrawBeginStageTime = 0.0;
            DynamicLookOverride dynamicLookOverride;
        };

        const uint8_t *rawImage8 = nullptr;
        size_t rawImage8Bytes = 0;
        const uint16_t *rawImage16 = nullptr;
        size_t rawImage16Words = 0;
        const uint8_t *playbackScaledImage8 = nullptr;
        uint32_t frameNumber = 0;
        uint64_t requestSerial = 0;
        OutputMode outputMode = OutputProcessed8;
        int renderedImageWidth = 0;
        int renderedImageHeight = 0;
        int playbackScaleFactorActive = 1;
        bool playbackFastScaleActive = false;
        int playbackScaledWidth = 0;
        int playbackScaledHeight = 0;
        int playbackScaledBytesPerLine = 0;
        bool usedGpuBilinearDebayer = false;
        QString gpuBilinearFallbackReason;
        QString gpuBilinearRendererDescription;
        bool usedGpuAmazeDebayer = false;
        QString gpuAmazeFallbackReason;
        QString gpuAmazeRendererDescription;
        bool gpuAmazeTexturePresentCandidate = false;
        const float *gpuAmazeTextureRawFrame = nullptr;
        size_t gpuAmazeTextureRawFrameSize = 0;
        int gpuAmazeTextureWidth = 0;
        int gpuAmazeTextureHeight = 0;
        int gpuAmazeTextureBlackLevel = 0;
        std::array<double, 3> gpuAmazeTextureWbMultipliers{{1.0, 1.0, 1.0}};
        bool gpuPlaybackReconTexturePresentCandidate = false;
        bool gpuPlaybackReconTextureNoReadbackCandidate = false;
        const uint16_t *gpuPlaybackReconTextureBayerFrame = nullptr;
        size_t gpuPlaybackReconTextureBayerFrameSize = 0;
        const uint16_t *gpuPlaybackReconTextureInputBayerFrame = nullptr;
        size_t gpuPlaybackReconTextureInputBayerFrameSize = 0;
        const uint16_t *gpuPlaybackReconTextureRetainedDeviceBayer16 = nullptr;
        int gpuPlaybackReconTextureRetainedDeviceWidth = 0;
        int gpuPlaybackReconTextureRetainedDeviceHeight = 0;
        uint64_t gpuPlaybackReconTextureRetainedDeviceToken = 0;
        int gpuPlaybackReconTextureWidth = 0;
        int gpuPlaybackReconTextureHeight = 0;
        int gpuPlaybackReconTextureBlackLevel = 0;
        std::array<double, 3> gpuPlaybackReconTextureWbMultipliers{{1.0, 1.0, 1.0}};
        GpuPlaybackReconTextureState gpuPlaybackReconTextureState;
        double dualIsoPreviewHistogramMs = 0.0;
        double dualIsoPreviewRegressionMs = 0.0;
        double dualIsoPreviewRowscaleMs = 0.0;
        double frameReadyEmitStageTime = 0.0;
        PresentationContext presentationContext;
        bool processedFrame8Active = false;
        uint64_t processedFrame8Signature = 0;
        bool processedFrame16Active = false;
        uint64_t processedFrame16Signature = 0;
        int dualIsoPattern = 0;
        int dualIsoAutoCorrection = 0;
        double dualIsoEvCorrection = 0.0;
        int dualIsoBlackDelta = 0;
        QJsonObject stageTimingTelemetry;
    };

    struct PresentationPreparationOptions
    {
        bool fastPlaybackScale = false;
        int targetWidth = 0;
        int targetHeight = 0;
    };

    struct RenderRequest
    {
        uint32_t frameNumber = 0;
        OutputMode outputMode = OutputProcessed8;
        bool useGpuBilinearDebayer = false;
        bool useGpuAmazeDebayer = false;
        uint64_t requestSerial = 0;
        double renderFrameEntryStageTime = 0.0;
        double requestStageTime = 0.0;
        double requestQueuePushStageTime = 0.0;
        double phase3LoopWakeStageTime = 0.0;
        double phase3RenderRequestTakeStageTime = 0.0;
        double phase3AfterTakeStampStageTime = 0.0;
        double phase3AfterRenderFrameFlagStageTime = 0.0;
        double phase3ModeBranchEntryStageTime = 0.0;
        double phase3BeforeLiveFallbackCheckStageTime = 0.0;
        double phase3AfterLiveFallbackCheckStageTime = 0.0;
        double phase3BeforeKillSwitchCheckStageTime = 0.0;
        double phase3AfterKillSwitchCheckStageTime = 0.0;
        double phase3BeforeFirstTransitionStageTime = 0.0;
        double phase3AfterFirstTransitionStageTime = 0.0;
        double phase3BeforeSecondTransitionStageTime = 0.0;
        double phase3AfterSecondTransitionStageTime = 0.0;
        double phase3ModeBranchExitStageTime = 0.0;
        double phase3PolicyDoneStageTime = 0.0;
        double phase3ActiveAssignDoneStageTime = 0.0;
        double phase3BeforeDecodeAheadStageTime = 0.0;
        double phase3AfterDecodeAheadStageTime = 0.0;
        double phase3BeforeUnlockStageTime = 0.0;
        double phase3AfterUnlockStageTime = 0.0;
        double phase3RenderDecodedSlotEntryStageTime = 0.0;
        double phase3BeforeDrawFrameStageTime = 0.0;
        double runSerialActiveAssignDoneStageTime = 0.0;
        double runSerialPhasePolicyDoneStageTime = 0.0;
        double runSerialBeforeUnlockStageTime = 0.0;
        double runSerialAfterUnlockStageTime = 0.0;
        double runSerialBeforeDrawFrameStageTime = 0.0;
        Phase3Mode phase3Mode = Phase3Mode::Disabled;
        ReadyFrame::PresentationContext presentationContext;
        PresentationPreparationOptions presentationPreparationOptions;
        DynamicLookOverride dynamicLookOverride;
        int queuedPlaybackDropCount = 0;
        bool renderThreadBusyAtRequest = false;
        bool renderThreadRenderingAtRequest = false;
        bool renderThreadQueuedAtRequest = false;
        bool phase3WorkInFlightAtRequest = false;
        int renderRequestQueueDepthAtRequest = 0;
        int freeSlotCountAtRequest = 0;
        int readySlotCountAtRequest = 0;
        int presentingSlotCountAtRequest = 0;
        int phase3ActiveSlotCountAtRequest = 0;
        int decodeRequestCountAtRequest = 0;
        int reconRequestCountAtRequest = 0;
        int decodeReadySlotCountAtRequest = 0;
        int processReadySlotCountAtRequest = 0;
    };

    struct DecodeQueueEntry
    {
        int slotIndex = -1;
        RenderRequest request;
    };

    struct ReconQueueEntry
    {
        int slotIndex = -1;
        RenderRequest request;
        /* PLAYBACK-STARTUP-WAIT-S1-RECON-WARM-RUN-1 Row W: a paused recon warm run (no slot; request.frameNumber only).
         * Never counted as pipeline work (phase3WorkInFlightLocked), dropped when real work is pending as it starts, and
         * dropped by a clip close while still queued (detachClipBeforeFree). */
        bool warm = false;
        int warmScale = 1;
        quint64 warmClipGeneration = 0;
        bool warmRealRequestPending = false;
    };

    /* Row W: what one warm did, handed to the GUI thread (playbackReconWarmDone), which owns releasing
     * outcome.retained.token on every path. */
    struct PlaybackReconWarmDone
    {
        quint64 clipGeneration = 0;
        uint32_t frameNumber = 0;
        playback_recon_warm_run::Outcome outcome;
        int blackLevel = 0;
        std::array<double, 3> wbMultipliers{{1.0, 1.0, 1.0}};
        double renderMs = 0.0;              // the whole warm on the recon worker
        bool realRequestArrivedDuringWarm = false;
    };

    RenderFrameThread();
    ~RenderFrameThread();
    void init( mlvObject_t *pMlvObject,
               int imageWidth,
               int imageHeight );
    void renderFrame( uint32_t frameNumber,
                      OutputMode outputMode,
                      bool useGpuBilinearDebayer,
                      bool useGpuAmazeDebayer,
                      uint64_t requestSerial,
                      const ReadyFrame::PresentationContext &presentationContext,
                      const PresentationPreparationOptions &presentationPreparation );
    void setGpuPlaybackReconTextureLutSnapshotGeneration( uint64_t generation );
    /* The dual-ISO highlight peaks as the last finished processed render left them in the object it rendered through: a look's clone,
     * or the clip's own. A render writes those two fields without a lock, so the grade set of a dynamic look takes them from here,
     * never from the object. Never waits. */
    struct DualIsoPeaks
    {
        uint16_t main;
        uint16_t gradient;
    };
    DualIsoPeaks lastDualIsoPeaks( void ) const { return m_lastDualIsoPeaks.load( std::memory_order_acquire ); }
    /* PLAYBACK-STARTUP-WAIT-S1-RECON-WARM-RUN-1 Row W (GUI thread): queue ONE paused recon warm run of frameNumber at
     * the Play-time scale on the recon worker (PlaybackReconWarmRun.h). Reason::None when queued; RealRequestPending
     * when any render, decode or recon work is pending now. Its result arrives as playbackReconWarmDone. */
    playback_recon_warm_run::Reason requestPlaybackReconWarm( uint32_t frameNumber, int scale, quint64 clipGeneration );
    /* PLAYBACK-STARTUP-WAIT-S1-WARM-RECON-DETERMINISM-1 r3 (U-02, GUI thread): a clip close calls this after its idle
     * barrier and before it frees the clip. Drops every queued warm (not pipeline work, so the barrier did not wait for
     * it), waits out a warm the worker took meanwhile, and clears the clip pointer until the next init(). */
    void detachClipBeforeFree( void );
    bool isFrameReady( void );
    bool isIdle( void );
    /* PLAYBACK-DECODE-RENDER-OVERLAP-1: isIdle() for the playback advance. Speculative
     * lookahead work for a frame other than activePlaybackTarget does not count as busy
     * (playback_overlap::blocksPlaybackAdvance), so the timer keeps native pace while
     * frames N+1..N+depth decode, recon and render ahead of it. */
    bool isIdleExceptPlaybackLookahead( int activePlaybackTarget,
                                        uint64_t activeGeneration );
    /* GUI-SMOKE-FOREGROUND-HANG-NOLA-1 (adversary r3 pass 3 A1): isIdle() and isIdleExceptPlaybackLookahead() for the
     * resize wait's sample. They never wait for m_mutex: a mutex someone holds reports busy at once
     * (resize_still_drawing_wait::probeIdleWithoutWaiting). Every other caller keeps the blocking reads above. */
    /* epochOut (optional) receives busyEpoch() inside the same critical section as the idle decision (adversary r4
     * pass 2 A1); it is untouched when the mutex is held (busy). */
    bool isIdleNoWait( uint64_t *epochOut = nullptr );
    bool isIdleExceptPlaybackLookaheadNoWait( int activePlaybackTarget,
                                              uint64_t activeGeneration,
                                              uint64_t *epochOut = nullptr );
    /* adversary r4 A1: a monotonic count of starts of pipeline work (a render request, a warm run starting, a slot
     * entering a busy state, a render starting). Two equal reads around an idle sample prove no work started between. */
    uint64_t busyEpoch( void ) const;
    /* adversary r4 A1 (probe-to-clear): runs onIdleLocked while holding m_mutex iff it is free now (never waits), the
     * pipeline is idle (the playback-advance decision when exceptPlaybackLookahead) and busyEpoch() == epoch. No render
     * request or warm start can begin while it runs. Returns whether onIdleLocked ran. */
    bool runIfIdleNoWait( bool exceptPlaybackLookahead, int activePlaybackTarget, uint64_t activeGeneration,
                          uint64_t epoch, const std::function<void()> &onIdleLocked );
    void resetPipelineOverlapMeter( void );
    playback_overlap::OverlapSnapshot pipelineOverlapSnapshot( void );
    /* CPU-AMAZE-FULL-RES-OVERLAP-1: the prep builds between two samples the caller has read (mlv_stage_timing_sample()). No
     * lock, unlike the two above. */
    playback_overlap::PrepOverlap pipelinePrepOverlap( const mlv_stage_timing_sample_t &play,
                                                       const mlv_stage_timing_sample_t &stop ) const
    {
        return m_overlapMeter.prepOverlap( overlapStampOf( play ), overlapStampOf( stop ) );
    }
    /* CPU-AMAZE-FULL-RES-OVERLAP-1: the playback prep thread's build span (that thread only). No lock at all: not
     * m_mutex and not the meter's own, which renderEnd takes before a frame is published. */
    void notePlaybackPrepBegin( void )
    {
        m_overlapMeter.announcePrepStamp();
        m_overlapMeter.prepBegin( overlapClock() );
    }
    void notePlaybackPrepEnd( void )
    {
        m_overlapMeter.announcePrepStamp();
        m_overlapMeter.prepEnd( overlapClock() );
    }
    /* HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 K1: lock-free, no clock read (the GUI samples it around one
     * texture present). r2 (adversary A1/A2 on 639d7cfc): no retained-slot count is kept beside the slot tokens. */
    playback_overlap::ReconActivity pipelineReconActivity( void ) const { return m_overlapMeter.reconActivity(); }
    // REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1 r8: oldestFirst (every-frame Play, playback_frame_range::
    // playbackAcquiresOldestReadyFirst) takes the OLDEST ready frame and keeps the newer ones ready; false is the previous
    // rule exactly (the newest ready frame; this one discards the older ready ones, the target-aware one keeps them).
    bool acquireLatestReadyFrame( ReadyFrame *frame, bool oldestFirst = false );
    bool acquireOldestGpuTextureNoReadbackReadyFrame( ReadyFrame *frame );
    bool acquireLatestGpuTextureNoReadbackReadyFrame( ReadyFrame *frame );
    bool acquireOldestGpuTextureNoReadbackReadyFrameForPlaybackTarget(
        ReadyFrame *frame,
        int activePlaybackTarget,
        uint64_t activeGeneration );
    bool acquireLatestReadyFrameForPlaybackTarget( ReadyFrame *frame,
                                                   int activePlaybackTarget,
                                                   uint64_t activeGeneration,
                                                   bool oldestFirst = false );
    bool hasGpuTextureNoReadbackReadyFrame( void );
    int gpuTextureNoReadbackReadyFrameCount( void );
    uint64_t decodeRequestsIssuedCount( void ) const;
    bool hasPlaybackLookaheadRequest( uint32_t frameNumber,
                                      uint64_t activeGeneration );
    bool hasReadyPlaybackLookaheadFrame( uint32_t frameNumber,
                                         uint64_t activeGeneration );
    /* HFR-NATIVE-60FPS-FULLRES-1 r27 fix iteration 2: a published Ready frame for
     * frameNumber in activeGeneration, lookahead or not (not yet acquired). */
    bool hasReadyFrameForPlaybackTarget( uint32_t frameNumber,
                                         uint64_t activeGeneration );
    int prunePlaybackLookaheadOutsideForwardWindow( int activePlaybackTarget,
                                                    uint64_t activeGeneration,
                                                    int cutInFrame,
                                                    int cutOutFrame,
                                                    int lookaheadDepth,
                                                    bool loopEnabled );
    int cancelPlaybackPresentationRequests( uint64_t presentationGeneration );
    void drainPendingRetainedBayerReleases( void );
    void releasePresentedFrame( void );
    void releasePresentedFrameForRequestSerial( uint64_t requestSerial );
    bool lastFrameUsedGpuBilinearDebayer( void ) const;
    QString lastGpuBilinearFallbackReason( void ) const;
    QString lastGpuBilinearRendererDescription( void ) const;
    bool lastFrameUsedGpuAmazeDebayer( void ) const;
    QString lastGpuAmazeFallbackReason( void ) const;
    QString lastGpuAmazeRendererDescription( void ) const;
    double lastDualIsoPreviewHistogramMilliseconds( void ) const;
    double lastDualIsoPreviewRegressionMilliseconds( void ) const;
    double lastDualIsoPreviewRowscaleMilliseconds( void ) const;
    QJsonObject lastStageTimingTelemetry( void ) const;
    double lastFrameReadyEmitStageTime( void ) const;
    void setPhase3Mode( Phase3Mode mode ) noexcept;
    Phase3Mode phase3Mode( void ) const noexcept;
    void stop( void );
    void lock( void );
    void unlock( void );

signals:
    void frameReady( void );
    /* Row W: emitted on this object's (the GUI) thread, posted from the recon worker. The receiver releases
     * done.outcome.retained.token whatever else it does. */
    void playbackReconWarmDone( const RenderFrameThread::PlaybackReconWarmDone &done );

private:
    struct FrameSlot
    {
        std::vector<uint8_t> rawImage8;
        std::vector<uint16_t> rawImage16;
        /* PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1 r1 A4: the frame rawImage16 was decoded from (the request's source
         * at decode time); drawFrame consumes the slot only while that is still the source and the decode succeeded. */
        uint32_t rawImage16SourceFrame = 0;
        std::vector<uint8_t> playbackScaledImage8;
        uint32_t frameNumber = 0;
        uint64_t requestSerial = 0;
        OutputMode outputMode = OutputProcessed8;
        bool ready = false;
        bool presenting = false;
        std::atomic<SlotState> state{ SlotState::Idle };
        Phase3Mode phase3Mode = Phase3Mode::Disabled;
        int renderedImageWidth = 0;
        int renderedImageHeight = 0;
        int playbackScaleFactorActive = 1;
        bool playbackFastScaleActive = false;
        int playbackScaledWidth = 0;
        int playbackScaledHeight = 0;
        int playbackScaledBytesPerLine = 0;
        bool usedGpuBilinearDebayer = false;
        QString gpuBilinearFallbackReason;
        QString gpuBilinearRendererDescription;
        bool usedGpuAmazeDebayer = false;
        QString gpuAmazeFallbackReason;
        QString gpuAmazeRendererDescription;
        bool gpuAmazeTexturePresentCandidate = false;
        std::vector<float> gpuAmazeTextureRawFrame;
        int gpuAmazeTextureWidth = 0;
        int gpuAmazeTextureHeight = 0;
        int gpuAmazeTextureBlackLevel = 0;
        std::array<double, 3> gpuAmazeTextureWbMultipliers{{1.0, 1.0, 1.0}};
        bool gpuPlaybackReconTexturePresentCandidate = false;
        bool gpuPlaybackReconTextureNoReadbackCandidate = false;
        std::vector<uint16_t> gpuPlaybackReconTextureInputBayerFrame;
        /* Normal admitted no-readback playback can borrow rawImage16 instead of
         * keeping a duplicate input snapshot; validation/fallback paths still use
         * the owned vector so proof and CPU-readback behavior stay fail-closed. */
        bool gpuPlaybackReconTextureInputBorrowedFromRawImage16 = false;
        const uint16_t *gpuPlaybackReconTextureRetainedDeviceBayer16 = nullptr;
        int gpuPlaybackReconTextureRetainedDeviceWidth = 0;
        int gpuPlaybackReconTextureRetainedDeviceHeight = 0;
        uint64_t gpuPlaybackReconTextureRetainedDeviceToken = 0;
        int gpuPlaybackReconAmazeOffloadSlot = -1;
        uint64_t gpuPlaybackReconAmazeOffloadLaunchSeq = 0;
        bool gpuPlaybackReconAmazeInputUnverified = false;
        /* Recon-output Dual ISO bayer, snapshotted right after the recon stage.
         * The slot's rawImage16 buffer is later overwritten by the process stage
         * (getMlvProcessedFrame16Scaled), so the recon bayer that the no-readback
         * GL R16 texture actually represents must be preserved separately when
         * output-validation is explicitly enabled. Normal no-readback playback
         * leaves this empty so it does not copy a proof-only full-resolution
         * oracle on every presented frame. */
        std::vector<uint16_t> gpuPlaybackReconTextureBayerFrame;
        /* CPU-DUALISO-AT-PREVIEW-SCALE-1: when reducedReconScale > 1 the recon
         * stage reconstructed reducedReconBayer (reducedReconWidth x
         * reducedReconHeight) at the playback preview scale and rawImage16 holds
         * the decoded frame, NOT a reconstruction; the process stage must
         * consume reducedReconBayer. 1 = rawImage16 is the full-res recon. */
        std::vector<uint16_t> reducedReconBayer;
        int reducedReconScale = 1;
        int reducedReconWidth = 0;
        int reducedReconHeight = 0;
        /* PLAYBACK-CUDA-HONOUR-SCALE-1: the reduced recon ran on the CUDA
         * texture route. reducedReconBayer is then the prepared recon INPUT
         * (not a reconstruction); the reconstruction is the retained device
         * Bayer at reducedReconWidth x reducedReconHeight. */
        bool reducedReconOnGpu = false;
        /* CPU-DEBAYERED16-REUSE-PHASE3-RECON-1 r2/r3: how rawImage16's recon was
         * made, for Debayered16ReconReusePolicy. The decode stage sets the decode
         * status and settings, the recon-done signal the done stamp;
         * resetMetadata clears it (fail closed: a slot nobody stamped is refused). */
        Debayered16ReconProvenance reconProvenance;
        /* PLAYBACK-LJ92-DECODE-THROUGHPUT-1: the raw-uint16 thread-locals drawFrame reports, snapshotted on the
         * DecodeWorker right after its getMlvRawFrameUint16. drawFrame runs on the render thread, where those
         * thread-locals read 0 for a frame the worker decoded. resetMetadata clears it. */
        struct RawUint16DecodeTelemetry
        {
            bool valid = false;
            bool prefetchHit = false;
            int source = 0;
            double frameLj92Ms = 0.0;
            double inflightWaitMs = 0.0;
            double rawUint16Ms = 0.0;
            double diskReadMs = 0.0;
            double decompressMs = 0.0;
            double decompressPrepareMs = 0.0;
            double decompressExecuteMs = 0.0;
            double unpackMs = 0.0;
            double copyMs = 0.0;
        };
        RawUint16DecodeTelemetry rawDecodeTelemetry;
        GpuPlaybackReconTextureState gpuPlaybackReconTextureState;
        int gpuPlaybackReconTextureWidth = 0;
        int gpuPlaybackReconTextureHeight = 0;
        int gpuPlaybackReconTextureBlackLevel = 0;
        std::array<double, 3> gpuPlaybackReconTextureWbMultipliers{{1.0, 1.0, 1.0}};
        double dualIsoPreviewHistogramMs = 0.0;
        double dualIsoPreviewRegressionMs = 0.0;
        double dualIsoPreviewRowscaleMs = 0.0;
        double frameReadyEmitStageTime = 0.0;
        ReadyFrame::PresentationContext presentationContext;
        bool processedFrame8Active = false;
        uint64_t processedFrame8Signature = 0;
        bool processedFrame16Active = false;
        uint64_t processedFrame16Signature = 0;
        int dualIsoPattern = 0;
        int dualIsoAutoCorrection = 0;
        double dualIsoEvCorrection = 0.0;
        int dualIsoBlackDelta = 0;
        QJsonObject stageTimingTelemetry;
        RenderRequest queuedRequest;

        void resetMetadata( void )
        {
            frameNumber = 0;
            requestSerial = 0;
            outputMode = OutputProcessed8;
            ready = false;
            presenting = false;
            phase3Mode = Phase3Mode::Disabled;
            renderedImageWidth = 0;
            renderedImageHeight = 0;
            playbackScaleFactorActive = 1;
            playbackFastScaleActive = false;
            playbackScaledWidth = 0;
            playbackScaledHeight = 0;
            playbackScaledBytesPerLine = 0;
            usedGpuBilinearDebayer = false;
            gpuBilinearFallbackReason.clear();
            gpuBilinearRendererDescription.clear();
            usedGpuAmazeDebayer = false;
            gpuAmazeFallbackReason.clear();
            gpuAmazeRendererDescription.clear();
            gpuAmazeTexturePresentCandidate = false;
            gpuAmazeTextureRawFrame.clear();
            gpuAmazeTextureWidth = 0;
            gpuAmazeTextureHeight = 0;
            gpuAmazeTextureBlackLevel = 0;
            gpuAmazeTextureWbMultipliers = {{1.0, 1.0, 1.0}};
            gpuPlaybackReconTexturePresentCandidate = false;
            gpuPlaybackReconTextureNoReadbackCandidate = false;
            gpuPlaybackReconTextureInputBayerFrame.clear();
            gpuPlaybackReconTextureInputBorrowedFromRawImage16 = false;
            gpuPlaybackReconTextureRetainedDeviceBayer16 = nullptr;
            gpuPlaybackReconTextureRetainedDeviceWidth = 0;
            gpuPlaybackReconTextureRetainedDeviceHeight = 0;
            gpuPlaybackReconTextureRetainedDeviceToken = 0;
            gpuPlaybackReconAmazeOffloadSlot = -1;
            gpuPlaybackReconAmazeOffloadLaunchSeq = 0;
            gpuPlaybackReconAmazeInputUnverified = false;
            gpuPlaybackReconTextureBayerFrame.clear();
            /* reducedRecon* deliberately survive: the process stage resets
             * metadata before it consumes them. The decode and recon stages
             * own them (both set reducedReconScale every frame). */
            reconProvenance = Debayered16ReconProvenance();
            rawDecodeTelemetry = RawUint16DecodeTelemetry();
            gpuPlaybackReconTextureState = GpuPlaybackReconTextureState();
            gpuPlaybackReconTextureWidth = 0;
            gpuPlaybackReconTextureHeight = 0;
            gpuPlaybackReconTextureBlackLevel = 0;
            gpuPlaybackReconTextureWbMultipliers = {{1.0, 1.0, 1.0}};
            dualIsoPreviewHistogramMs = 0.0;
            dualIsoPreviewRegressionMs = 0.0;
            dualIsoPreviewRowscaleMs = 0.0;
            frameReadyEmitStageTime = 0.0;
            processedFrame8Active = false;
            processedFrame8Signature = 0;
            processedFrame16Active = false;
            processedFrame16Signature = 0;
            dualIsoPattern = 0;
            dualIsoAutoCorrection = 0;
            dualIsoEvCorrection = 0.0;
            dualIsoBlackDelta = 0;
            presentationContext = ReadyFrame::PresentationContext();
            stageTimingTelemetry = QJsonObject();
            queuedRequest = RenderRequest();
        }
    };

    mutable QMutex m_mutex;
    QWaitCondition m_waitCondition;
    struct FrameSlotStorage
    {
        std::unique_ptr<FrameSlot[]> frames;
        int slotCount = 0;

        void reset( int count )
        {
            frames.reset( new FrameSlot[count] );
            slotCount = count;
        }

        int size( void ) const { return slotCount; }
        FrameSlot *begin( void ) { return frames.get(); }
        FrameSlot *end( void ) { return frames ? frames.get() + slotCount : nullptr; }
        const FrameSlot *begin( void ) const { return frames.get(); }
        const FrameSlot *end( void ) const { return frames ? frames.get() + slotCount : nullptr; }
        FrameSlot &operator[]( int index ) { return frames[index]; }
        const FrameSlot &operator[]( int index ) const { return frames[index]; }
    };

    static constexpr int kDefaultFrameSlotCount = 4;
    static constexpr int kMaxFrameSlotCount = 12;
    static constexpr int kRenderRequestQueueDepth = 4;
    static constexpr size_t kGpuPlaybackReconTextureLutCacheSlots = 8;
    mlvObject_t *m_pMlvObject;
    bool m_initialized;
    bool m_stop;
    bool m_renderFrame;
    bool m_renderingFrame;
    bool m_frameReady;
    std::deque<RenderRequest> m_renderRequests;
    OutputMode m_activeOutputMode;
    bool m_activeUseGpuBilinearDebayer;
    bool m_activeUseGpuAmazeDebayer;
    uint32_t m_activeFrameNumber;
    uint64_t m_activeFrameRequestSerial;
    ReadyFrame::PresentationContext m_activePresentationContext;
    PresentationPreparationOptions m_activePresentationPreparationOptions;
    RenderRequest m_activeRenderRequest;
    int m_activeQueuedPlaybackDropCount;
    bool m_loggedGpuBilinearSuccess;
    bool m_loggedGpuAmazeSuccess;
    bool m_lastFrameUsedGpuBilinearDebayer;
    QString m_lastGpuBilinearFallbackReason;
    QString m_lastGpuBilinearRendererDescription;
    bool m_lastFrameUsedGpuAmazeDebayer;
    QString m_lastGpuAmazeFallbackReason;
    QString m_lastGpuAmazeRendererDescription;
    QString m_lastDebayered16ReconReuseFallbackReason;
    /* CPU-DEBAYERED16-HONOUR-SCALE-1: the last logged admission (name and scale). */
    QString m_lastDebayered16HonourScaleLogKey;
    double m_lastDualIsoPreviewHistogramMs;
    double m_lastDualIsoPreviewRegressionMs;
    double m_lastDualIsoPreviewRowscaleMs;
    double m_activeFrameRequestStageTime;
    double m_lastRenderThreadQueueWaitMs;
    double m_lastRenderThreadWorkMs;
    double m_lastRenderThreadTotalMs;
    double m_lastFrameReadyEmitStageTime;
    QJsonObject m_lastStageTimingTelemetry;
    int m_lastLoggedPlaybackScaleFactorRequest = 0;
    int m_lastLoggedPlaybackScaleFactorActive = 0;
    int m_imageWidth;
    int m_imageHeight;
    int m_renderingSlotIndex;
    int m_presentingSlotIndex;
    std::atomic<Phase3Mode> m_phase3Mode;
    FrameSlotStorage m_frameSlots;
    FastPlaybackScaleCache m_playbackScaleCache;
    BilinearPlaybackScaleCache m_playbackBilinearScaleCache;
    CubicPlaybackScaleCache m_playbackCubicScaleCache;
    std::vector<float> m_gpuBilinearDebayerRawFrame;
    std::vector<float> m_gpuAmazeDebayerRawFrame;
    /* CPU-DEBAYERED16-REUSE-PHASE3-RECON-1: the debayer reads the worker's
     * reconstructed Bayer from here, because the debayer writes W*H*3 into the
     * slot's rawImage16 that holds it. Float-sized: the tail converts in place. */
    std::vector<float> m_debayered16ReconScratch;
    Debayered16ReconReuseCounters m_debayered16ReconReuseCounters;
    std::vector<uint16_t> m_gpuPlaybackReconStateRgb16;
    /* PLAYBACK-CUDA-HONOUR-SCALE-1: the reduced prepared Bayer with each sample
     * averaged with the same-colour sample two rows away (the opposite ISO), the
     * source of a reduced slot's shadows/highlights frame state. */
    std::vector<uint16_t> m_gpuReducedShSourceBayer;
    std::array<GpuPlaybackReconTextureState::LutCacheEntry,
               kGpuPlaybackReconTextureLutCacheSlots>
        m_gpuPlaybackReconTextureLutCache;
    uint64_t m_gpuPlaybackReconTextureLutCacheUseCounter = 0;
    std::atomic<uint64_t> m_gpuPlaybackReconTextureLutSnapshotGeneration{1};
    std::atomic<DualIsoPeaks> m_lastDualIsoPeaks{ DualIsoPeaks{ 0, 0 } };
    void handOverDualIsoPeaks( const processingObject_t *rendered ); // the render thread after a render, or init() while none runs
    struct PendingRetainedBayerRelease
    {
        const uint16_t *deviceBayer16 = nullptr;
        int width = 0;
        int height = 0;
        uint64_t token = 0;
        int offloadSlot = -1;
        uint64_t offloadLaunchSeq = 0;
        bool inputUnverified = false;
    };
    playback_amaze_offload::RetainedBayerReleaseQueue<PendingRetainedBayerRelease> m_pendingRetainedBayerReleases;
    bool m_retainedBayerDrainActive = false;
    DecodeWorker *m_decodeWorker;
    ReconWorker *m_reconWorker;
    bool m_decodeWorkerStop;
    bool m_reconWorkerStop;
    std::deque<DecodeQueueEntry> m_decodeRequests;
    std::atomic<uint64_t> m_decodeRequestsIssuedCount{ 0 };
    playback_overlap::OverlapMeter m_overlapMeter;
    /* CPU-AMAZE-FULL-RES-OVERLAP-1: the clock of every span the prep overlaps use. */
    static playback_overlap::ClockStamp overlapStampOf( const mlv_stage_timing_sample_t &sample )
    {
        return playback_overlap::ClockStamp{ sample.ticks, sample.ticks_per_second };
    }
    static playback_overlap::ClockStamp overlapClock( void ) { return overlapStampOf( mlv_stage_timing_sample() ); }
    bool downstreamFrameInFlightLocked( int excludeSlotIndex ) const;
    bool upstreamWorkInFlightLocked( int excludeSlotIndex ) const;
    std::deque<ReconQueueEntry> m_reconRequests;
    /* Row W: a warm is running on the recon worker (pipeline work: it reads m_pMlvObject). Under m_mutex. */
    bool m_warmRunning = false;
    /* Row W: the warm's throwaway decode and reduced buffers, touched only on the recon worker. */
    std::vector<uint16_t> m_warmRawScratch;
    std::vector<uint16_t> m_warmReducedScratch;
    std::deque<int> m_decodeReadySlots;
    std::deque<int> m_processReadySlots;
    QWaitCondition m_decodeWaitCondition;
    QWaitCondition m_reconWaitCondition;

    static int configuredFrameSlotCount( void );
    void run( void );
    void runSerial( void );
    void runPhase3( void );
    bool phase3DecodeAheadActive( Phase3Mode mode ) const;
    void ensureDecodeWorkerStartedLocked( void );
    void stopDecodeWorkerLocked( void );
    void ensureReconWorkerStartedLocked( void );
    void stopReconWorkerLocked( void );
    bool phase3WorkInFlightLocked( void ) const;
    /* PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: THE choke point. The frame every decode, recon, GPU upload and processed
     * render of `requested` reads: the core's resolution (hold the previous good frame; a leading bad run falls
     * forward; BadFramePlaybackPolicy.h). Slots, presentation, the clock, audio and telemetry keep `requested`. */
    uint32_t sourceFrameFor( uint32_t requested ) const;
    bool isIdleLocked( void ) const;
    bool isIdleExceptPlaybackLookaheadLocked( int activePlaybackTarget, uint64_t activeGeneration ) const;
    static bool slotStateIsBusy( SlotState state );
    void bumpBusyEpoch( void ) { m_busyEpoch.fetch_add( 1, std::memory_order_acq_rel ); }
    std::atomic<uint64_t> m_busyEpoch{ 0 };
    void queueDecodeRequestLocked( int slotIndex, const RenderRequest &request );
    bool takeDecodeRequestForWorker( DecodeQueueEntry *entry );
    void decodeFrameForWorker( const DecodeQueueEntry &entry );
    void signalDecodeDoneFromWorker( int slotIndex );
    bool takeReconRequestForWorker( ReconQueueEntry *entry );
    void reconFrameForWorker( const ReconQueueEntry &entry, llrawprocWorkerState_t *workerState );
    /* Row W: the warm entry's body, on the recon worker with its worker state. */
    void warmReconForWorker( const ReconQueueEntry &entry, llrawprocWorkerState_t *workerState );
    bool realWorkPendingLocked( void ) const;
    void signalReconDoneFromWorker( int slotIndex );
    int waitForDecodedSlotLocked( void );
    int waitForProcessReadySlotLocked( void );
    void setupActiveRequestLocked( const RenderRequest &request, int slotIndex );
    void renderDecodedSlot( int slotIndex, const RenderRequest &request, Phase3Mode activePhase3Mode );
    void publishRenderedSlot( int slotIndex, const RenderRequest &request, Phase3Mode activePhase3Mode );
    void transitionSlotState( int slotIndex,
                              SlotState from,
                              SlotState to,
                              Phase3Mode mode,
                              uint32_t frameNumber,
                              uint64_t requestSerial,
                              const char * context );
    void emitPhase3StageTelemetry( const RenderRequest &request,
                                   const FrameSlot &slot,
                                   int slotIndex,
                                   Phase3Mode mode ) const;
    void drawFrame( int slotIndex,
                    const uint16_t *decodedRawFrame = nullptr,
                    bool decodedRawFrameAlreadyReconned = false );
    bool acquireReadySlotLocked( ReadyFrame *frame,
                                 int readySlotIndex,
                                 bool discardOlderReady );
    int findLatestReadySlotLocked( void ) const;
    int findOldestReadySlotLocked( void ) const;
    int findFreeSlotLocked( void ) const;
    void enqueueSlotRetainedBayerReleaseLocked( FrameSlot &slot );
    void drainPendingRetainedBayerReleasesLocked( QMutexLocker<QMutex> &locker );
    void releaseSlotLocked( int slotIndex );
    // PLAYER-FULLSCREEN-KEEPS-PLAYING-1 r1 fix 2: frees every Ready lookahead slot of a retired generation (PlaybackSlotRelease.h)
    int releaseRetiredPlaybackLookaheadSlotsLocked( uint64_t activeGeneration );
    void copySlotTelemetryLocked( const FrameSlot &slot );

    friend class DecodeWorker;
    friend class ReconWorker;
};

#endif // RENDERFRAMETHREAD_H
