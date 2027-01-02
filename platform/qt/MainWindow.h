/*!
 * \file MainWindow.h
 * \author masc4ii
 * \copyright 2017
 * \brief The main window
 */

#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <QFileDialog>
#include <QDebug>
#include <QTimerEvent>
#include <QTimer>
#include <QResizeEvent>
#include <QFileOpenEvent>
#include <QThreadPool>
#include <QProcess>
#include <QVector>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QMap>
#include <QImage>
#include <QPixmap>
#include <QGraphicsPixmapItem>
#include <QCloseEvent>
#include <QXmlStreamWriter>
#include <QActionGroup>
#include <QSortFilterProxyModel>
#include <QItemSelectionModel>
#include <QToolButton>
#include "../../src/batch/LookAssistAnalysis.h"   // LookAssistFlavor, and the LookAssistAppliedMarker member below
#include "../../src/batch/RawLevelsValidator.h"   // rawlevels::Policy (RAW-LEVELS-AUTO-DETECT-1)
#include "LookAssistAnalysisPump.h"
#include "LookAssistLifecyclePolicy.h"
#include "ModalPromptHold.h"
#include "PromptGates.h"
#include "Updater/StartupUpdateCheck.h"
#include "Updater/Updater.h"
#include "DynamicLookAssistSampler.h"
#include "SessionThumbnailLookAssistWorker.h"
#include "ExportReceiptClone.h"
#include <QHash>
#include <QSet>
#include "LogLineField.h"                           // log_line_field::RunSizes member below
#include "LookLabelPolicy.h"                        // look_label::LabelGrade member below (r16)
#include "PlaybackInfoLabelPolicy.h"                // playback_info_label::Toggles member below
#include "ViewerCursorSurfaces.h"                   // PLAYER-CURSOR-AUTOHIDE-1 viewer_idle members below
#include "ViewerDoubleClickPolicy.h"                // viewer_dblclick::Gate member below (PLAYER-DOUBLECLICK-FULLSCREEN-1)
#include "SessionModel.h"
#include "PlaybackFrameRange.h"
#include "BadFramePlaybackPolicy.h"
#include "PlaybackNativePaceGuard.h"
#include "PlaybackAvSyncPolicy.h"
#include "PlaybackDueWake.h"
#include "PlaybackDueWakeSamples.h"
#include "PlaybackPrepInFlightGate.h"
#include "PlaybackPrepOwnership.h"
#include "PlaybackPresentTrace.h"
#include "PlaybackScopesDuringPlayback.h"
#include "PlaybackAutoHideEditPanelPolicy.h"
#include "PlaybackSlipHistogram.h"
#include "PlaybackBlurUploadSplit.h"
#include "PlaybackStartupSplit.h"
#include "PlaybackGpuClockKickPolicy.h"
#include "PlaybackFirstPresentIdentity.h"
#include "PlaybackRoutePrewarmPolicy.h"
#include "PlaybackReconWarmRunPolicy.h"
#include "GuiPresentGapIdle.h"
#include "GuiHopWaitSplit.h"
#include "ReconWorkerSplit.h"
#include "LookAssistFlavorUiLabels.h"
#include "LookAssistAnalysisCache.h"
#include "../../src/mlv_include.h"
#include "InfoDialog.h"
#include "StatusDialog.h"
#include "AudioWave.h"
#include "ReceiptSettings.h"
#include "AudioPlayback.h"
#include "GraphicsPickerScene.h"
#include "MainWindowGpuPreviewPolicy.h"
#include "GpuPreviewProcessing.h"
#include "PlaybackPrepCpuRoute.h"   // r3: PlaybackPrepRgb8Pool member below; after mlv_include.h, whose extern "C" block must see the C processing headers first
#include "RenderFrameThread.h"
#include "ClipLifecycleBarrier.h"
#include "GradientElement.h"
#include "CrossElement.h"
#include "TimeCodeLabel.h"
#include "DoubleClickLabel.h"
#include "Scripting.h"
#include "ReceiptCopyMaskDialog.h"
#include "QRecentFilesMenu.h"
#include "PlaybackQualityPolicy.h"
#include "PlaybackQualityStatusLabel.h"
#include "PlaybackConformPolicy.h"
#include "PlaybackSourceAdvanceTracker.h"
#include "batch/BatchTypes.h"
#include "FullscreenControlBarPolicy.h"   // PLAYER-FULLSCREEN-CONTROL-BAR-1 fullscreen_bar members below
#include <atomic>
#include <deque>
#include <functional>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>
#include <memory>

namespace Ui {
class MainWindow;
}
namespace visual_capture_source_difference {
class SourceWriteGuard;
}

class QAction;
class BatchManager;
class BatchPanel;
class QElapsedTimer;
class QScreen;
class QWindow;
class FullscreenControlBarWidget;
class QProgressBar;

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(int &argc, char **argv, QWidget *parent = 0);
    ~MainWindow();

    // A receipt as the XML a receipt file holds, for the Keyframed Look Assist sampler child (DynamicLookAssistRequest.h).
    static QByteArray lookAssistSamplerReceiptXml( ReceiptSettings receipt );

    enum class PlaybackProfileScope
    {
        None = 0,
        Histogram,
        Waveform,
        Parade,
        Vectorscope
    };

    enum class PlaybackProfileDebayerRequest
    {
        Auto = 0,
        Receipt,
        None,
        Simple,
        Bilinear,
        LMMSE,
        IGV,
        AMaZE,
        AHD,
        RCD,
        DCB,
        AmazeCached
    };

    enum class PlaybackProfileProcessingRequest
    {
        Auto = 0,
        Receipt,
        Subset
    };

    struct PlaybackProfileOptions
    {
        QString inputPath;
        QString receiptPath;
        QString outputPath;
        int startFrame = 0;
        int frameCount = 0;
        int frameStep = 1;
        int workerThreads = 1;
        bool forceWorkerThreads = true;
        uint64_t rawCacheMB = 0;
        int cacheCpuCores = 1;
        bool zebras = false;
        bool fastOpen = false;
        bool showWindow = false;
        bool waitForPaint = false;
        bool exercisePlayAction = false;
        bool exerciseLookAssistSettle = false;
        bool exerciseLookAssistToggle = false;
        bool exerciseScaleFactorToggle = false;
        int exerciseScaleFactorToggleFrom = 2;
        PlaybackProfileScope scope = PlaybackProfileScope::None;
        PlaybackProfileDebayerRequest playbackDebayer =
            PlaybackProfileDebayerRequest::Auto;
        PlaybackProfileProcessingRequest playbackProcessing =
            PlaybackProfileProcessingRequest::Auto;
        GpuPreviewProcessingBackendRequest gpuPreviewProcessingBackend =
            GpuPreviewProcessingBackendRequest::Auto;
        GpuBilinearDebayerBackendRequest gpuBilinearDebayerBackend =
            GpuBilinearDebayerBackendRequest::Auto;
        GpuAmazeDebayerBackendRequest gpuAmazeDebayerBackend =
            GpuAmazeDebayerBackendRequest::Auto;
    };

    struct GuiPlaybackSmokeOptions
    {
        QString inputPath;
        QString receiptPath;
        int startFrame = 0;
        int durationMs = 8000;
        int targetPresentedFrames = 0; // test-only: stop after exactly N fresh presentations; durationMs remains the timeout
        bool loopPlayback = false;   // never true: --loop is refused in main.cpp (owner rule 2026-09-30)
        bool launchOnly = false;     // --launch-only: open the clip and return without ever calling Play
        int settleMs = 2500;
        double settleCpuPercent = -1.0;
        int settleCpuStableMs = 1000;
        int settleCpuMaxMs = 45000;
        QString screenshotOutputPath;
        QString windowScreenshotOutputPath;
        QString contactSheetDir; // --contact-sheet-dir: opt-in, default empty (off). Paired with contactSheetFrames.
        int contactSheetFrames = 0; // --contact-sheet-frames: N evenly spaced presented-frame grabs; 0 = off.
        // --contact-sheet-seek-mode: opt-in, default off. The default capture grabs N frames as the
        // MEASURED Play presents them (CONTACT-SHEET-PLAYBACK-PARITY-1: no replay), so every grab
        // comes from the real playback fast path (CUDA texture-present included) the owner is
        // auditing -- never a paused/seeked frame, which is rendered by a different, non-playback
        // path and can show a different look. This flag replaces that capture with the seek-then-
        // grab one, an explicit, labelled alternative (its sidecars record playback_path=false).
        bool contactSheetSeekMode = false;
        // --contact-sheet-seek-dir: opt-in, default empty. Keeps the in-pass capture AND writes a
        // paired seek capture of the same N targets here, after the measured Play has stopped
        // (it never plays; its sidecars record playback_path=false).
        QString contactSheetSeekDir;
        QVector<int> contactSheetSeekFrames; // --contact-sheet-seek-frames: explicit seek targets; empty = off
        // --visual-capture-dir: opt-in, default empty (off: nothing runs and nothing is logged).
        // PLAYBACK-VISUAL-INSPECTION-1: AFTER the measured Play's own stop condition, its telemetry
        // session is closed (the playback_smoke summary is written first), Play keeps running UNTIMED
        // for a short tail and the WINDOW is captured with PrintWindow(PW_RENDERFULLCONTENT): play
        // frames across the tail, the frame on screen the instant Play is paused, and the same frame
        // re-rendered by the paused full-quality path. PNGs + visual.json land in this directory.
        QString visualCaptureDir;
        PlaybackProfileScope scope = PlaybackProfileScope::None;
        PlaybackProfileDebayerRequest playbackDebayer =
            PlaybackProfileDebayerRequest::Auto;
        PlaybackProfileProcessingRequest playbackProcessing =
            PlaybackProfileProcessingRequest::Subset;
        GpuPreviewProcessingBackendRequest gpuPreviewProcessingBackend =
            GpuPreviewProcessingBackendRequest::Auto;
        GpuBilinearDebayerBackendRequest gpuBilinearDebayerBackend =
            GpuBilinearDebayerBackendRequest::Auto;
        GpuAmazeDebayerBackendRequest gpuAmazeDebayerBackend =
            GpuAmazeDebayerBackendRequest::Auto;
        bool forceScope = false;
        bool forcePlaybackDebayer = false;
        bool disableLookAssist = false;
        bool zebras = false;
        bool forceZebras = false;
        bool dropFrame = true;
        bool forceDropFrame = false;
        bool exerciseClipLifecycleStress = false;
        QString stressSwitchInputPath;
        // ENFORCE-2 round 2: the switch stops Play on the first clip, so it may not happen before the
        // clip's play floor (playback_frame_range::minPlayWindowMs: 20 s, 10 s for an HFR clip); runGuiPlaybackSmoke
        // refuses less.
        int stressSwitchAtMs = 20000;
        int stressSeekFrame = 8;
        // UM-DISPLAY-SELECT-AND-LOG-1: when true, the smoke session is placed and maximized
        // (deterministic size) on the chosen target display instead of going full screen --
        // see MainWindow::runGuiPlaybackSmoke() and choosePlaybackSmokeDisplayTarget().
        bool windowed = false;
        // UM-DISPLAY-SELECT-AND-LOG-1 round 1c (measured topology, project-memory
        // um-display-topology-lg-tv-denon-fallback-20260926.md): a per-venue name substring
        // (case-insensitive, matched against name/model/manufacturer), used ONLY as a
        // tie-break among the candidates already tied for the most physical pixels -- real
        // resolution always wins first. Empty means no preference (the pre-round-1c rule:
        // max physical pixels, then refresh, then primary).
        QString displayPreferSubstring;
    };

    int runHeadlessPlaybackProfile(const PlaybackProfileOptions & options);
    /* BATCH-RECEIPT-ENGINE-UNIFY-1: one frame through setSliders and through the headless engine, compared
     * pixel by pixel; writes a JSON report. 0 = identical, 1 = differs, 3 = clip, 5 = receipt. */
    int runReceiptParity(const QString & clipPath, const QString & receiptPath, int frameIndex, const QString & reportPath);
    int runGuiPlaybackSmoke(const GuiPlaybackSmokeOptions & options);

protected:
    void timerEvent( QTimerEvent *t );
    void resizeEvent( QResizeEvent *event );
    void changeEvent( QEvent *event );
    bool event( QEvent *event );
    void dragEnterEvent( QDragEnterEvent *event );
    void dropEvent( QDropEvent *event );
    void closeEvent( QCloseEvent *event );
    bool eventFilter(QObject *watched, QEvent *event);
#ifdef Q_OS_WIN
    // Refuses the screen-saver/monitor-off WM_SYSCOMMAND while playback holds the display
    // required (CUDA-PERF-DISPLAY-WAKE-2) -- see MainWindow.cpp for why
    // SetThreadExecutionState(ES_DISPLAY_REQUIRED) alone is not enough.
    // CUDA-PERF-DISPLAY-WAKE-3 round 1 (fable note): `override` so a future Qt signature change
    // fails to COMPILE instead of silently compiling as a new, never-called overload -- which
    // would stop the screen-saver refusal above from ever engaging without any build error to
    // catch it.
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    bool nativeEvent( const QByteArray &eventType, void *message, qintptr *result ) override;
#else
    bool nativeEvent( const QByteArray &eventType, void *message, long *result ) override;
#endif
#endif

signals:
    void frameReady( void );

private slots:
    void openMlvSet( QStringList list );
    void timerFrameEvent( bool predictivePlaybackAdvance = false );
    void on_actionOpen_triggered();
    /* Open a folder of CinemaDNG frames as a clip (added programmatically). */
    void openDngFolderDialog();
    void on_actionTranscodeAndImport_triggered();
    void on_actionFcpxmlImportAssistant_triggered();
    void on_actionFcpxmlSelectionAssistant_triggered();
    void on_actionAbout_triggered();
    void on_actionAboutQt_triggered();
    void on_horizontalSliderPosition_valueChanged(int position);
    void on_actionClip_Information_triggered();
    void on_horizontalSliderGamma_valueChanged(int position);
    void on_horizontalSliderExposure_valueChanged(int position);
    void on_horizontalSliderExposureGradient_valueChanged(int position);
    void on_horizontalSliderContrast_valueChanged(int position);
    void on_horizontalSliderPivot_valueChanged(int position);
    void on_horizontalSliderContrastGradient_valueChanged(int position);
    void on_horizontalSliderTemperature_valueChanged(int position);
    void on_horizontalSliderTint_valueChanged(int position);
    void on_horizontalSliderClarity_valueChanged(int position);
    void on_horizontalSliderVibrance_valueChanged(int position);
    void on_horizontalSliderSaturation_valueChanged(int position);
    void on_horizontalSliderDS_valueChanged(int position);
    void on_horizontalSliderDR_valueChanged(int position);
    void on_horizontalSliderLS_valueChanged(int position);
    void on_horizontalSliderLR_valueChanged(int position);
    void on_horizontalSliderLighten_valueChanged(int position);
    void on_horizontalSliderShadows_valueChanged(int position);
    void on_horizontalSliderHighlights_valueChanged(int position);
    void on_horizontalSliderSharpen_valueChanged(int position);
    void on_horizontalSliderShMasking_valueChanged(int position);
    void on_horizontalSliderChromaBlur_valueChanged(int position);
    void on_horizontalSliderDenoiseStrength_valueChanged(int position);
    void on_horizontalSliderRbfDenoiseLuma_valueChanged(int position);
    void on_horizontalSliderRbfDenoiseChroma_valueChanged(int position);
    void on_horizontalSliderRbfDenoiseRange_valueChanged(int position);
    void on_horizontalSliderGrainStrength_valueChanged(int position);
    void on_horizontalSliderGrainLumaWeight_valueChanged(int position);
    void on_horizontalSliderLutStrength_valueChanged(int position);
    void on_horizontalSliderFilterStrength_valueChanged(int position);
    void on_horizontalSliderVignetteStrength_valueChanged(int position);
    void on_horizontalSliderVignetteRadius_valueChanged(int position);
    void on_horizontalSliderVignetteShape_valueChanged(int position);
    void on_horizontalSliderCaRed_valueChanged(int position);
    void on_horizontalSliderCaBlue_valueChanged(int position);
    void on_horizontalSliderCaDesaturate_valueChanged(int position);
    void on_horizontalSliderCaRadius_valueChanged(int position);
    void on_horizontalSliderRawWhite_valueChanged(int position);
    void on_horizontalSliderRawBlack_valueChanged(int position);
    void on_horizontalSliderDualIsoEvCorrection_valueChanged(int position);
    void on_horizontalSliderDualIsoBlackDelta_valueChanged(int position);
    void on_horizontalSliderTone_valueChanged(int position);
    void on_horizontalSliderToningStrength_valueChanged(int position);
    void on_horizontalSliderVidstabStepsize_valueChanged(int position);
    void on_horizontalSliderVidstabShakiness_valueChanged(int position);
    void on_horizontalSliderVidstabAccuracy_valueChanged(int position);
    void on_horizontalSliderVidstabZoom_valueChanged(int position);
    void on_horizontalSliderVidstabSmoothing_valueChanged(int position);

    void on_horizontalSliderExposure_doubleClicked();
    void on_horizontalSliderExposureGradient_doubleClicked();
    void on_horizontalSliderContrast_doubleClicked();
    void on_horizontalSliderPivot_doubleClicked();
    void on_horizontalSliderContrastGradient_doubleClicked();
    void on_horizontalSliderTemperature_doubleClicked();
    void on_horizontalSliderTint_doubleClicked();
    void on_horizontalSliderClarity_doubleClicked();
    void on_horizontalSliderVibrance_doubleClicked();
    void on_horizontalSliderSaturation_doubleClicked();
    void on_horizontalSliderDS_doubleClicked();
    void on_horizontalSliderDR_doubleClicked();
    void on_horizontalSliderLS_doubleClicked();
    void on_horizontalSliderLR_doubleClicked();
    void on_horizontalSliderLighten_doubleClicked();
    void on_horizontalSliderShadows_doubleClicked();
    void on_horizontalSliderHighlights_doubleClicked();
    void on_horizontalSliderSharpen_doubleClicked();
    void on_horizontalSliderShMasking_doubleClicked();
    void on_horizontalSliderChromaBlur_doubleClicked();
    void on_horizontalSliderDenoiseStrength_doubleClicked();
    void on_horizontalSliderRbfDenoiseLuma_doubleClicked();
    void on_horizontalSliderRbfDenoiseChroma_doubleClicked();
    void on_horizontalSliderRbfDenoiseRange_doubleClicked();
    void on_horizontalSliderGrainStrength_doubleClicked();
    void on_horizontalSliderGrainLumaWeight_doubleClicked();
    void on_horizontalSliderLutStrength_doubleClicked();
    void on_horizontalSliderFilterStrength_doubleClicked();
    void on_horizontalSliderVignetteStrength_doubleClicked();
    void on_horizontalSliderVignetteRadius_doubleClicked();
    void on_horizontalSliderVignetteShape_doubleClicked();
    void on_horizontalSliderCaRed_doubleClicked();
    void on_horizontalSliderCaBlue_doubleClicked();
    void on_horizontalSliderCaDesaturate_doubleClicked();
    void on_horizontalSliderCaRadius_doubleClicked();
    void on_horizontalSliderRawWhite_doubleClicked();
    void on_horizontalSliderRawBlack_doubleClicked();
    void on_horizontalSliderDualIsoEvCorrection_doubleClicked();
    void on_horizontalSliderDualIsoBlackDelta_doubleClicked();
    void on_horizontalSliderTone_doubleClicked();
    void on_horizontalSliderToningStrength_doubleClicked();
    void on_horizontalSliderVidstabStepsize_doubleClicked();
    void on_horizontalSliderVidstabShakiness_doubleClicked();
    void on_horizontalSliderVidstabAccuracy_doubleClicked();
    void on_horizontalSliderVidstabZoom_doubleClicked();
    void on_horizontalSliderVidstabSmoothing_doubleClicked();

    void on_actionGoto_First_Frame_triggered();
    void on_actionGoto_Last_Frame_triggered();
    void on_actionStop_triggered();
    void on_actionExport_triggered();
    void on_actionExportCurrentFrame_triggered();
    void on_checkBoxHighLightReconstruction_toggled(bool checked);
    void on_checkBoxLookAssistEnable_clicked(bool checked);
    void on_checkBoxLookAssistDynamic_clicked(bool checked);
    void on_comboBoxLookAssistFlavor_currentIndexChanged(int index);
    void on_comboBoxLookAssistFlavor_activated(int index);
    void on_toolButtonLookAssistSetDefault_clicked();
    void on_comboBoxUseCameraMatrix_currentIndexChanged(int index);
    void on_checkBoxCreativeAdjustments_toggled(bool checked);
    void on_checkBoxExrMode_toggled(bool checked);
    void on_checkBoxAgX_toggled(bool checked);
    void on_checkBoxChromaSeparation_toggled(bool checked);
    void on_comboBoxProfile_currentIndexChanged(int index);
    void on_comboBoxProfile_activated(int index);
    void on_comboBoxTonemapFct_currentIndexChanged(int index);
    void on_comboBoxProcessingGamut_currentIndexChanged(int index);
    void on_comboBoxFilterName_currentIndexChanged(int index);
    void on_comboBoxDenoiseWindow_currentIndexChanged(int index);
    void on_actionZoomFit_triggered(bool on);
    void on_actionZoom100_triggered();
    void on_actionShowHistogram_triggered(void);
    void on_actionShowWaveFormMonitor_triggered(void);
    void on_actionShowParade_triggered(void);
    void on_actionShowVectorScope_triggered(void);
    void on_actionUseNoneDebayer_triggered();
    void on_actionUseSimpleDebayer_triggered();
    void on_actionUseBilinear_triggered();
    void on_actionUseLmmseDebayer_triggered();
    void on_actionUseIgvDebayer_triggered();
    void on_actionUseAhdDebayer_triggered();
    void on_actionUseRcdDebayer_triggered();
    void on_actionUseDcbDebayer_triggered();
    void on_actionAlwaysUseAMaZE_triggered();
    void on_actionCaching_triggered();
    void on_actionDontSwitchDebayerForPlayback_triggered();
    void on_actionUseFastProcessingForPlayback_triggered();
    /* Phase 4E: Playback Quality dial (Fast / HighQuality / Auto). */
    void on_actionPlaybackQualityFast_triggered();
    void on_actionPlaybackQualityHQ_triggered();
    void on_actionPlaybackQualityAuto_triggered();
    void on_actionPlaybackQualityPhase3Fast_triggered();
    void on_actionPlaybackQualityPhase3HQ_triggered();
    void on_actionPlaybackPreviewSharpSmooth_triggered();
    void on_actionPlaybackPreviewAggressive_triggered();
    void on_actionPlaybackPreviewResAuto_triggered();
    void on_actionPlaybackPreviewResFull_triggered();
    void on_actionPlaybackPreviewResHalf_triggered();
    void on_actionPlaybackPreviewResQuarter_triggered();
    void on_actionPlaybackShowQualityIndicator_triggered();
    void on_actionPlaybackVSync_triggered();
    void on_actionShowLookLabelInFullscreen_triggered();
    void on_actionDoubleClickViewerFullscreen_triggered();
    void on_actionPlaybackScopesHide_triggered();
    void on_actionPlaybackScopesThrottled_triggered();
    void on_actionPlaybackScopesLive_triggered();
    void on_actionAutoHideEditPanelDuringPlayback_triggered();
    void on_actionPlaybackAutoTarget24_triggered();
    void on_actionPlaybackAutoTarget30_triggered();
    void on_actionPlaybackAutoTarget60_triggered();
    void cyclePlaybackQualityMode();
    void showPlaybackQualityContextMenu( const QPoint &pos );
    void on_actionExportSettings_triggered();
    void on_actionResetReceipt_triggered();
    void on_actionCopyRecept_triggered();
    void on_actionPasteReceipt_triggered();
    void on_actionNewSession_triggered();
    void on_actionOpenSession_triggered();
    void on_actionSaveSession_triggered();
    void on_actionSaveAsSession_triggered();
    void on_actionSaveSessionMetadata_triggered();
    void on_actionImportReceipt_triggered();
    void on_actionExportReceipt_triggered();
    void on_actionUseDefaultReceipt_triggered(bool checked);
    void on_actionNext_Clip_triggered();
    void on_actionPrevious_Clip_triggered();
    void on_actionAutoPlayNext_triggered( bool checked );
    void on_actionLoop_toggled( bool checked );
    void on_actionSelectAllClips_triggered();
    void on_actionDeleteSelectedClips_triggered();
    void on_actionHelp_triggered();
    void on_actionCreateAllMappFilesNow_triggered();
    void on_actionBetterResizer_triggered();
    void on_actionShowInstalledFocusPixelMaps_triggered();
    void on_actionShowInstalledBadPixelMaps_triggered();
    void on_actionViewerBackgroundColor_triggered();
    void on_listViewSession_activated(const QModelIndex &index);
    void on_tableViewSession_activated(const QModelIndex &index);
    void on_dockWidgetSession_visibilityChanged(bool visible);
    void on_dockWidgetEdit_visibilityChanged(bool visible);
    void on_actionShowAudioTrack_toggled(bool checked);
    void on_listViewSession_customContextMenuRequested(const QPoint &pos);
    void on_tableViewSession_customContextMenuRequested(const QPoint &pos);
    void deleteFileFromSession( void );
    void renameActiveClip( void );
    void on_actionShowInFinder_triggered( void );
    void on_actionOpenWithExternalApplication_triggered( void );
    void rightClickShowFile( void );
    void selectAllFiles( void );
    void pictureCustomContextMenuRequested(const QPoint &pos);
    void on_labelScope_customContextMenuRequested(const QPoint &pos);
    void on_label_GammaVal_doubleClicked( void );
    void on_label_ExposureVal_doubleClicked( void );
    void on_label_ExposureGradient_doubleClicked( void );
    void on_label_ContrastVal_doubleClicked( void );
    void on_label_PivotVal_doubleClicked( void );
    void on_label_ContrastGradientVal_doubleClicked( void );
    void on_label_TemperatureVal_doubleClicked( void );
    void on_label_TintVal_doubleClicked( void );
    void on_label_ClarityVal_doubleClicked( void );
    void on_label_VibranceVal_doubleClicked( void );
    void on_label_SaturationVal_doubleClicked( void );
    void on_label_DrVal_doubleClicked( void );
    void on_label_DsVal_doubleClicked( void );
    void on_label_LrVal_doubleClicked( void );
    void on_label_LsVal_doubleClicked( void );
    void on_label_LightenVal_doubleClicked( void );
    void on_label_ShadowsVal_doubleClicked( void );
    void on_label_HighlightsVal_doubleClicked( void );
    void on_label_Sharpen_doubleClicked( void );
    void on_label_ShMasking_doubleClicked( void );
    void on_label_ChromaBlur_doubleClicked( void );
    void on_label_DenoiseStrength_doubleClicked( void );
    void on_label_RbfDenoiseLuma_doubleClicked( void );
    void on_label_RbfDenoiseChroma_doubleClicked( void );
    void on_label_RbfDenoiseRange_doubleClicked( void );
    void on_label_GrainStrength_doubleClicked( void );
    void on_label_GrainLumaWeight_doubleClicked( void );
    void on_labelAudioTrack_sizeChanged( void );
    void on_label_LutStrengthVal_doubleClicked( void );
    void on_label_FilterStrengthVal_doubleClicked( void );
    void on_label_VignetteStrengthVal_doubleClicked( void );
    void on_label_VignetteRadiusVal_doubleClicked( void );
    void on_label_VignetteShapeVal_doubleClicked( void );
    void on_label_CaRedVal_doubleClicked( void );
    void on_label_CaBlueVal_doubleClicked( void );
    void on_label_CaDesaturateVal_doubleClicked( void );
    void on_label_CaRadiusVal_doubleClicked( void );
    void on_label_RawWhiteVal_doubleClicked( void );
    void on_label_RawBlackVal_doubleClicked( void );
    void on_DualIsoEvCorrectionVal_doubleClicked( void );
    void on_DualIsoBlackDeltaVal_doubleClicked( void );
    void on_label_ToneVal_doubleClicked( void );
    void on_label_ToningStrengthVal_doubleClicked( void );
    void on_label_VidstabStepsizeVal_doubleClicked( void );
    void on_label_VidstabShakinessVal_doubleClicked( void );
    void on_label_VidstabAccuracyVal_doubleClicked( void );
    void on_label_VidstabZoomVal_doubleClicked( void );
    void on_label_VidstabSmoothingVal_doubleClicked( void );
    void on_actionFullscreen_triggered(bool checked);
    void exportHandler( void );
    void on_actionPlay_triggered(bool checked);
    void on_actionPlay_toggled(bool checked);
    void on_actionShowZebras_triggered();
    void toolButtonFocusPixelsChanged( void );
    void toolButtonFocusPixelsIntMethodChanged( void );
    void toolButtonBadPixelsChanged( void );
    void toolButtonBadPixelsSearchMethodChanged( void );
    void toolButtonBadPixelsIntMethodChanged( void );
    void toolButtonChromaSmoothChanged( void );
    void toolButtonPatternNoiseChanged( void );
    void toolButtonUpsideDownChanged( void );
    void toolButtonVerticalStripesChanged( void );
    void on_spinBoxDeflickerTarget_valueChanged(int arg1);
    void toolButtonDualIsoChanged( void );
    void on_DualIsoPatternComboBox_currentIndexChanged(int index);
    void on_toolButtonDualIsoMatchExposures1_clicked();
    void on_toolButtonDualIsoMatchExposures2_clicked();
    void toolButtonDualIsoInterpolationChanged( void );
    void toolButtonDualIsoAliasMapChanged( void );
    void toolButtonDualIsoFullresBlendingChanged( void );
    void toolButtonDarkFrameSubtractionChanged( bool checked );
    void toolButtonGCurvesChanged( void );
    void on_toolButtonGCurvesReset_clicked();
    void on_toolButtonGCurvesResetOne_clicked();
    void on_toolButtonHueVsHueReset_clicked();
    void on_toolButtonHueVsHueResetDefaultPoints_clicked();
    void on_toolButtonHueVsSatReset_clicked();
    void on_toolButtonHueVsSatResetDefaultPoints_clicked();
    void on_toolButtonHueVsLumaReset_clicked();
    void on_toolButtonHueVsLumaResetDefaultPoints_clicked();
    void on_toolButtonLumaVsSatReset_clicked();
    void on_actionNextFrame_triggered();
    void on_actionPreviousFrame_triggered();
    void on_actionSeekBackwardOneSecond_triggered();
    void on_actionSeekForwardOneSecond_triggered();
    void on_actionKeyboardShortcuts_triggered();
    void on_checkBoxRawFixEnable_clicked(bool checked);
    void on_checkBoxLutEnable_clicked(bool checked);
    void on_checkBoxFilterEnable_clicked(bool checked);
    void on_checkBoxVidstabEnable_toggled(bool checked);
    void on_checkBoxVidstabTripod_toggled(bool checked);
    void on_toolButtonDeleteBpm_clicked( void );
    void on_toolButtonBadPixelsSearchMethodEdit_toggled(bool checked);
    void on_toolButtonBadPixelsCrosshairEnable_toggled(bool checked);
    void badPixelPicked( int x, int y );
    void on_actionWhiteBalancePicker_toggled(bool checked);
    void whiteBalancePicked( int x, int y );
    void on_toolButtonWbMode_clicked();
    void gradientAnchorPicked( int x, int y );
    void gradientFinalPosPicked(int x, int y , bool isFinished);
    void on_groupBoxRawCorrection_toggled(bool arg1);
    void on_groupBoxCutInOut_toggled(bool arg1);
    void on_groupBoxDebayer_toggled(bool arg1);
    void on_groupBoxProfiles_toggled(bool arg1);
    void on_groupBoxProcessing_toggled(bool arg1);
    void on_groupBoxDetails_toggled(bool arg1);
    void on_groupBoxHsl_toggled(bool arg1);
    void on_groupBoxToning_toggled(bool arg1);
    void on_groupBoxColorWheels_toggled(bool arg1);
    void on_groupBoxLut_toggled(bool arg1);
    void on_groupBoxFilter_toggled(bool arg1);
    void on_groupBoxVignette_toggled(bool arg1);
    void on_groupBoxLinearGradient_toggled(bool arg1);
    void on_groupBoxTransformation_toggled(bool arg1);
    void exportAbort( void );
    void drawFrameReady( void );

    void on_toolButtonGradientPaint_toggled(bool checked);
    void on_checkBoxGradientEnable_toggled(bool checked);
    void on_spinBoxGradientX_valueChanged(int arg1);
    void on_spinBoxGradientY_valueChanged(int arg1);
    void on_spinBoxGradientLength_valueChanged(int arg1);
    void on_labelGradientAngle_doubleClicked( void );
    void on_dialGradientAngle_valueChanged(int value);
    void gradientGraphicElementMoved( int x, int y );
    void gradientGraphicElementHovered( bool isHovered );

    void on_toolButtonCutIn_clicked(void);
    void on_toolButtonCutOut_clicked(void);
    void on_toolButtonCutInDelete_clicked(void);
    void on_toolButtonCutOutDelete_clicked(void);
    void on_spinBoxCutIn_valueChanged(int arg1);
    void on_spinBoxCutOut_valueChanged(int arg1);

    void on_actionPreviewDisabled_triggered();
    void on_actionPreviewList_triggered();
    void on_actionPreviewPicture_triggered();
    void on_actionPreviewPictureBottom_triggered();
    void on_actionPreviewTableModeBottom_triggered();

    void on_comboBoxHStretch_currentIndexChanged(int index);
    void on_comboBoxVStretch_currentIndexChanged(int index);

    void mpTcLabel_customContextMenuRequested(const QPoint &pos);
    void on_actionTimecodePositionMiddle_triggered();
    void on_actionTimecodePositionRight_triggered();
    void tcLabelDoubleClicked();
    void on_actionToggleTimecodeDisplay_triggered();

    void on_toolButtonDarkFrameSubtractionFile_clicked();
    void on_lineEditDarkFrameFile_textChanged(const QString &arg1);

    void on_actionCheckForUpdates_triggered(void);
    void updateCheck(void);

    void on_toolButtonLoadLut_clicked();
    void on_toolButtonNextLut_clicked();
    void on_toolButtonPrevLut_clicked();
    void on_lineEditLutName_textChanged(const QString &arg1);

    void on_actionPlaybackScaleAuto_triggered();
    void on_actionPlaybackScale1_triggered();
    void on_actionPlaybackScale2_triggered();
    void on_actionPlaybackScale4_triggered();
    void on_actionPlaybackScale8_triggered();

    void on_actionSelectExternalApplication_triggered();
    void openRecentSession( QString fileName );

    void on_actionDarkThemeStandard_triggered(bool checked);
    void on_actionDarkThemeModern_triggered(bool checked);

    void on_comboBoxDebayer_currentIndexChanged( int index );

    void on_actionMarkRed_triggered();
    void on_actionMarkYellow_triggered();
    void on_actionMarkGreen_triggered();
    void on_actionUnmark_triggered();

    void on_actionShowRedClips_toggled(bool arg1);
    void on_actionShowYellowClips_toggled(bool arg1);
    void on_actionShowGreenClips_toggled(bool arg1);
    void on_actionShowUnmarkedClips_toggled(bool arg1);

    void on_lineEditTransferFunction_textChanged(const QString &arg1);
    void onPlaybackPrepResultReady( void );

private:
    /* PLAYBACK-CORRUPT-FRAME-SKIP-AND-SEEK-1: status-bar "Skipped N bad frames" / "Cut <in>-<out> of <total>", the
     * tick strip over the position slider, and one INFO "playback.bad_frame" line per newly bad frame. Cheap when
     * nothing changed (an atomic count read); called from drawFrameReady, the cut spin boxes and the clip open. */
    void refreshBadFrameIndicators( bool force );
    class BadFrameTickStrip *m_badFrameTickStrip = nullptr;
    int64_t m_badFrameIndicatorCount = -1;
    int m_badFrameIndicatorCutIn = -1;
    int m_badFrameIndicatorCutOut = -1;
    int m_badFrameIndicatorTotal = -1;
    int m_badFrameIndicatorWidth = -1;
    QString m_badFrameStatusText;
    BadFramePlaybackPolicy::LogDedup m_badFrameLogDedup;
    uint64_t m_badFramesSkippedThisPlay = 0;   /* playback_smoke.summary bad_frames_skipped= */
    uint64_t m_badFrameIndicatorClipGeneration = ~0ull;   /* m_lookAssistAsyncGeneration of the clip shown */
    void installGlWindowViewerInput( QWindow *glWindow );
    struct DisplayPreviewCacheEntry
    {
        bool valid = false;
        bool zoomFit = false;
        bool betterResizer = false;
        bool zebras = false;
        bool gpuScaling = false;
        uint64_t frameIndex = 0;
        uint64_t signature = 0;
        int sourceWidth = 0;
        int sourceHeight = 0;
        int sceneWidth = 0;
        int sceneHeight = 0;
        int imageWidth = 0;
        int imageHeight = 0;
        int transformationMode = 0;
        int devicePixelRatioMilli = 0;
        uint8_t underOver = 0;
        QImage image;
        QPixmap pixmap;
    };

    using PresentationRequestContext = RenderFrameThread::ReadyFrame::PresentationContext;

    // Immutable inputs to the playback-prep worker. Non-owning views point
    // into the ready render slot while it is pinned as presenting; owned
    // vectors remain available for fallback paths that must detach storage.
    struct PlaybackPrepTask
    {
        RenderFrameThread::ReadyFrame readyFrame;
        PresentationRequestContext requestContext;
        uint64_t requestSerial = 0;
        uint64_t presentationGeneration = 0;
        // EVERY-FRAME-PREP-PENDING-OVERWRITE-1: Play with Drop Frame OFF, set by drawFrameReady on the GUI thread before the
        // enqueue. The prep worker reads only this flag, never the UI: the task is neither replaced pending, nor dropped as
        // superseded, nor its result cleared by a newer one (every accepted frame is prepared and presented, in order).
        bool everyFrame = false;
        double displayStart = 0.0;
        double enqueueTime = 0.0;
        double preEnqueueMs = 0.0;
        double workerQueueMs = 0.0;
        uint64_t displayFrame = 0;
        double stretchX = 1.0;
        double stretchY = 1.0;
        const uint8_t *scopeSourceImage = nullptr;
        size_t scopeSourceImageSize = 0;
        const uint8_t *sourceImage = nullptr;
        size_t sourceImageSize = 0;
        int sourceWidth = 0;
        int sourceHeight = 0;
        // The clip's full size (getMlvWidth/Height), so the prep worker can tell
        // how much of the requested playback scale the source already honours.
        int mlvWidth = 0;
        int mlvHeight = 0;
        int sceneWidth = 0;
        int sceneHeight = 0;
        int transformationMode = 0;
        int devicePixelRatioMilli = 0;
        const uint16_t *sourceImage16 = nullptr;
        size_t sourceImage16Size = 0;
        const float *gpuAmazeTextureRawFrame = nullptr;
        size_t gpuAmazeTextureRawFrameSize = 0;
        const uint16_t *gpuPlaybackReconTextureBayerFrame = nullptr;
        size_t gpuPlaybackReconTextureBayerFrameSize = 0;
        const uint16_t *gpuPlaybackReconTextureInputBayerFrame = nullptr;
        size_t gpuPlaybackReconTextureInputBayerFrameSize = 0;
        const uint16_t *gpuPlaybackReconTextureRetainedDeviceBayer16 = nullptr;
        int gpuPlaybackReconTextureRetainedDeviceWidth = 0;
        int gpuPlaybackReconTextureRetainedDeviceHeight = 0;
        uint64_t gpuPlaybackReconTextureRetainedDeviceToken = 0;
        RenderFrameThread::GpuPlaybackReconTextureState gpuPlaybackReconTextureState;
        bool gpu16PreviewActive = false;
        bool gpuPreviewProcessingActive = false;
        bool cpuPreviewProcessingActive = false;
        bool useGpuImagePresentation = false;
        bool useGpuShaderZebras = false;
        bool zoomFitEnabled = false;
        bool zebrasEnabled = false;
        bool betterResizerEnabled = false;
        bool displayPreviewCachingAllowed = false;
        bool playbackFastScaleActive = false;
        // GUI-thread snapshots for hybrid CPU-decode + OpenGL display shader prep passthrough
        // (never query GpuDisplayWindow from the background prep worker thread).
        bool openGlRgb16ShaderEligible = false;
        bool frameGrabActive = false;
        GpuDisplayViewport::PresentationOptions gpuPresentationOptions;
        // CPU-S1-PACE-NEXT-LEVER-1 (Part A): sourceImage16 is the pinned slot's buffer, not a
        // copy (playbackPrepMayBorrowSlotRgb16). The hash is set only under smoke frame
        // telemetry; the prep worker re-hashes after its build (fail-closed lifetime check).
        bool borrowedSlotRgb16 = false;
        bool borrowedRgb16HashValid = false;
        uint32_t borrowedRgb16Fnv = 0;
        size_t borrowedRgb16Words = 0;
        std::vector<uint8_t> ownedSourceImage;
        std::vector<uint16_t> ownedSourceImage16;
        std::vector<float> ownedGpuAmazeTextureRawFrame;
        std::vector<uint16_t> ownedGpuPlaybackReconTextureBayerFrame;
        std::vector<uint16_t> ownedGpuPlaybackReconTextureInputBayerFrame;
        std::vector<uint8_t> ownedPlaybackScaledImage8;

        void rebindOwnedImagePointers()
        {
            if( !ownedSourceImage.empty() )
            {
                sourceImage = ownedSourceImage.data();
                sourceImageSize = ownedSourceImage.size();
                scopeSourceImage = sourceImage;
                scopeSourceImageSize = sourceImageSize;
                readyFrame.rawImage8 = sourceImage;
                readyFrame.rawImage8Bytes = sourceImageSize;
            }
            if( !ownedSourceImage16.empty() )
            {
                sourceImage16 = ownedSourceImage16.data();
                sourceImage16Size = ownedSourceImage16.size() * sizeof( uint16_t );
                readyFrame.rawImage16 = sourceImage16;
                readyFrame.rawImage16Words = ownedSourceImage16.size();
            }
            if( !ownedGpuAmazeTextureRawFrame.empty() )
            {
                gpuAmazeTextureRawFrame = ownedGpuAmazeTextureRawFrame.data();
                gpuAmazeTextureRawFrameSize = ownedGpuAmazeTextureRawFrame.size();
                readyFrame.gpuAmazeTextureRawFrame = gpuAmazeTextureRawFrame;
                readyFrame.gpuAmazeTextureRawFrameSize = gpuAmazeTextureRawFrameSize;
            }
            if( !ownedGpuPlaybackReconTextureBayerFrame.empty() )
            {
                gpuPlaybackReconTextureBayerFrame =
                    ownedGpuPlaybackReconTextureBayerFrame.data();
                gpuPlaybackReconTextureBayerFrameSize =
                    ownedGpuPlaybackReconTextureBayerFrame.size();
                readyFrame.gpuPlaybackReconTextureBayerFrame =
                    gpuPlaybackReconTextureBayerFrame;
                readyFrame.gpuPlaybackReconTextureBayerFrameSize =
                    gpuPlaybackReconTextureBayerFrameSize;
            }
            if( !ownedGpuPlaybackReconTextureInputBayerFrame.empty() )
            {
                gpuPlaybackReconTextureInputBayerFrame =
                    ownedGpuPlaybackReconTextureInputBayerFrame.data();
                gpuPlaybackReconTextureInputBayerFrameSize =
                    ownedGpuPlaybackReconTextureInputBayerFrame.size();
                readyFrame.gpuPlaybackReconTextureInputBayerFrame =
                    gpuPlaybackReconTextureInputBayerFrame;
                readyFrame.gpuPlaybackReconTextureInputBayerFrameSize =
                    gpuPlaybackReconTextureInputBayerFrameSize;
            }
            if( !ownedPlaybackScaledImage8.empty() )
            {
                readyFrame.playbackScaledImage8 = ownedPlaybackScaledImage8.data();
            }
        }
    };

    // Worker output. Composes the originating Task so the presenter has the
    // full input context without field duplication.
    struct PlaybackPrepResult
    {
        PlaybackPrepTask task;
        int preparedWidth = 0;
        int preparedHeight = 0;
        // Bytes per scanline in preparedImage. Always rounded up to a
        // multiple of 4 so the buffer is safe to wrap as a Format_RGB888
        // QImage on the GUI thread (Qt requires 32-bit-aligned scanlines;
        // an unpadded width*3 stride for odd widths overshoots the buffer
        // by up to one row inside qt_convert_rgb888_to_rgb32_ssse3 and
        // segfaults — see the 2026-04-24 crash investigation).
        int preparedBytesPerLine = 0;
        // Dims of the developed 8-bit frame (scopeSourceImage). Equal to the
        // task's source dims unless the CPU route processed a reduced frame
        // (CPU-PLAYBACK-PREP-WORKER-BUILD-1 tier 2); 0 = the source dims.
        int processedWidth = 0;
        int processedHeight = 0;
        const uint8_t *preparedBorrowedImage = nullptr;
        size_t preparedBorrowedImageSize = 0;
        bool preparedImageMoved = false;
        uint8_t underOver = 0;
        double imageBuildMs = 0.0;
        double workerQueueMs = 0.0;
        double workerTotalMs = 0.0;
        double resultReadyTime = 0.0;
        QImage preparedOwnedImage;
        std::vector<uint8_t> preparedImage;
        std::vector<uint8_t> scopeSourceImage;
        // EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r4 (adversary A2 on 245169a5): the CPU pixmap route's present-nothing classification,
        // taken once before any paint wait (MainWindow::everyFramePrepCpuPresentShowsNothingLocked): 0 = not yet, 1 = presents,
        // -1 = shows nothing.
        int everyFrameCpuPresentProbe = 0;
        // r4 fix iteration 1 (adversary A3/A5 on b09a82c7): the probe's conversion and the bytes it converted. The presenter uses this
        // pixmap when its conversion input is still those bytes, unmodified, so the probe IS the conversion (never a second one that
        // could disagree with the classification). Taken out of the queue mutex; mutable so the const presenter can move it out.
        mutable QPixmap everyFrameCpuPresentPixmap;
        const uchar *everyFrameCpuPresentSourceBits = nullptr;
    };

    Ui::MainWindow *ui;
    InfoDialog *m_pInfoDialog;
    StatusDialog *m_pStatusDialog;
    AudioWave *m_pAudioWave;
    AudioPlayback *m_pAudioPlayback = nullptr;
    RenderFrameThread *m_pRenderThread = nullptr;
    mlvObject_t *m_pMlvObject = nullptr;
    processingObject_t *m_pProcessingObject = nullptr;
    QGraphicsPixmapItem *m_pGraphicsItem;
    GradientElement *m_pGradientElement;
    QVector<CrossElement*> m_pBadPixelCrosses;
    bool m_badPixelCrosshairVisible = false;
    GraphicsPickerScene* m_pScene;
    TimeCodeLabel* m_pTimeCodeImage;
    ReceiptCopyMaskDialog *m_pCopyMask;
    Scripting* m_pScripting;
    uint8_t m_timeCodePosition;
    QLabel *m_pCachingStatus;
    QLabel *m_pFpsStatus;
    QString m_lastPlaybackFpsStatusText;
    double m_playbackFpsEmaFrameMs = 0.0;
    bool m_playbackFpsMeterNewPlay = false;   // r12 (adversary pass 13 A2): the next draw is a new Play's first (feeds no interval)
    quint64 m_playbackPresentedFrameCount = 0;           // r21 (adversary pass 20 A3): frames recordPresentedFrame has recorded
    quint64 m_playbackFpsMeterSeenPresentedCount = 0;    // r21: the count the fps meter last stepped on; a draw feeds it only when this moved
    QElapsedTimer m_lastPlaybackFpsStatusUpdateTime;
    QElapsedTimer m_playbackFpsMeterPresentedStamp;   // INFO-2 r2 (pass 1 A2): monotonic stamp taken when recordPresentedFrame ran for the latest presented frame (the handoff); r22: off the wall clock with PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1
    QElapsedTimer m_lookLabelPaintOwedClock;      // INFO-2 r2 (pass 1 A7): armed when a playing relabel stored its text for the next paint (monotonic); invalid = no debt
    quint64 m_lookLabelPaintOwedPresentedCount = 0;   // INFO-2 r2: the presented-frame count when it was armed; a frame since carries the text
    qint64 m_lookLabelPaintOwedExpectedFloorMs = 0;   // INFO-2 r7 (pass 10 A3): the fps meter reset's pre-zeroing period; the debt never waits less
    QElapsedTimer m_playbackFpsMeterPrevPresentedStamp;   // INFO-2 r2: the presentation stamp the meter last stepped on (the interval's start)
    QLabel *m_pFrameNumber;
    QLabel *m_pChosenDebayer;
    QLabel *m_pLookLabelStatus = nullptr;   // LOOK-FULLSCREEN-PARITY-1: the current look, windowed
    QString m_lookLabelText;                // the text both labels show (updateLookLabel)
    bool m_lookLabelFullscreenShown = false;
    bool m_lookLabelShowInFullscreen = true; // the persisted "Show Look Label in Fullscreen" setting
    // LOOK-LABEL-PLAYBACK-INFO-1 (updatePlaybackInfoLabel): the info lines, the corner text actually pushed, the twin.
    QLabel *m_pPlaybackInfoStatus = nullptr;
    QString m_playbackInfoText;             // overlay form (with fps and DF dropped count)
    QString m_playbackInfoStatusText;       // status-bar twin form (no fps, with DF dropped count)
    QString m_playbackInfoLogKey;           // log-diff key (no fps, no DF dropped count) so count ticks never spam logs
    QString m_lookLabelOverlayText;         // what the corner surface was asked to draw (look line + info lines)
    bool m_lookLabelOverlayGpuWindow = false;
    playback_info_label::Toggles m_playbackInfoToggles;
    // r1 adversary A1: the rate the label shows, a snapshot written ONLY at the fps meter's 250 ms gate and its reset.
    double m_playbackInfoFpsShown = 0.0;
    // PLAYBACK-INFO-DF-DROPPED-COUNT-1: the overlay's "DF on (N dropped)" run (GUI thread only; playbackHandling's Drop Frame branch adds).
    playback_info_label::DropFrameRunCount m_dropFrameRun;
    // r2 iteration 1 (adversary bdd2c06a A1): bumped by every restart (restartDropFrameRunCount) and keyed by the relabel key, so a
    // restarted run that regrows to the cached count still relabels. Outside the run struct: the Stop's restore never rolls it back.
    quint64 m_dropFrameRunGeneration = 0;
    // r9 (sol DC-07): the last value each Cut box's valueChanged handler saw (signal or setSliders' direct call); only a moved
    // value with the box focused is the user's Cut edit, so Reset Receipt with unchanged cuts keeps the run's count.
    playback_info_label::CutValueSeen m_cutInSeen;
    playback_info_label::CutValueSeen m_cutOutSeen;
    bool m_playbackInfoInputsDirty = false;  // an info input changed while playing; flushPlaybackInfoIfDue relabels (r1 pass-3 A2)
    QElapsedTimer m_playbackInfoRelabelClock; // r2 A1: monotonic, restarted by every relabel; the deferred relabel's 250 ms gate
    bool m_playbackInfoRateWithdrawn = false; // r2 pass-2 A2: a measured rate was reset; the next overlay push repaints at once
    bool m_playbackFramesStalled = false;     // r3 pass-2 A1: playing, but no draw for > 500 ms; overlay pushes repaint at once
    // r1 adversary A1/A3: the info inputs last relabelled for (refreshPlaybackInfoOnInputChange compares them, ints only).
    struct PlaybackInfoInputs
    {
        int pipelineStatus = -1;
        bool scopeCaveat = false;
        int requestedScale = 0;
        int presentedScale = 0;
        bool requestContextValid = false;
        int requestContextScale = 0;
        bool gpuAmaze = false;
        bool gpuBilinear = false;
        int presentedRoute = 0;   // r12 adversary A1: the presented frame's CPU render-path code (a proxy route relabels)
        int debayerScale = 0;     // r13 adversary pass 15 A1: a prep frame's debayer scale (presentedPlaybackDebayerScale)
        QString debayer;          // INFO-2 r1 (pass 21 A1): the debayer name the label shows (playbackInfoDebayerName)
        bool dualIsoOn = false;   // INFO-2 r2 (pass 1 A5): the displayed image's Dual-ISO state (playbackInfoDualIsoOn)
        double playbackRate = 0.0;   // INFO-2 r2 (pass 1 A8): the effective conform rate (getPlaybackFramerate) the fps field shows
        QString backend;          // PLAYBACK-BACKEND-SETTING-UI-1 (pass-2 A3): the backend label, so a CUDA loss relabels on a CPU frame too
        // PLAYBACK-INFO-DF-DROPPED-COUNT-1 r2 (adversary ca3839a6 A1): the overlay's DF run (m_dropFrameRun), so a presented frame
        // whose count grew relabels through the 250 ms gate even when frames come > 500 ms apart and the fps gate never fires.
        bool dropCountArmed = false;
        qint64 droppedFrames = 0;
        quint64 dropRunGeneration = 0;   // r2 iteration 1 (adversary bdd2c06a A1): the run's identity (m_dropFrameRunGeneration)
        bool operator==( const PlaybackInfoInputs &o ) const
        {
            return pipelineStatus == o.pipelineStatus && scopeCaveat == o.scopeCaveat && requestedScale == o.requestedScale
                && presentedScale == o.presentedScale && requestContextValid == o.requestContextValid
                && requestContextScale == o.requestContextScale && gpuAmaze == o.gpuAmaze && gpuBilinear == o.gpuBilinear
                && presentedRoute == o.presentedRoute
                && debayerScale == o.debayerScale
                && debayer == o.debayer
                && dualIsoOn == o.dualIsoOn
                && playbackRate == o.playbackRate
                && backend == o.backend
                && dropCountArmed == o.dropCountArmed && droppedFrames == o.droppedFrames
                && dropRunGeneration == o.dropRunGeneration;   // presentedFrameScaleOf is a function of presentedScale + requestContextValid, both keyed
        }
    };
    PlaybackInfoInputs m_playbackInfoInputs;
    QString m_lookLabelPlayingShown;        // the last drawn corner text sampled at the fps hook while playing
    QString m_lookLabelPlayingSurface;
    int m_lookLabelPlayingSamples = 0;
    bool m_doubleClickViewerFullscreen = true; // PLAYER-DOUBLECLICK-FULLSCREEN-1: the persisted "Double-Click Viewer Toggles Fullscreen" setting
    viewer_dblclick::Gate m_viewerDoubleClickGate; // first-press tool record for the viewer double-click
    viewer_dblclick::ViewerState viewerDoubleClickState( const QObject *target, const QPointF &pos ) const;
    PlaybackQualityStatusLabel *m_pPlaybackQualityIndicator = nullptr; // Phase 4E
    // Phase 4F-toolbar: Playback Quality dropdown on the main toolbar. The
    // button is a second view onto the same Playback Quality QActions used
    // by the Playback -> Playback Quality menu and the Q shortcut.
    QToolButton *m_pPlaybackQualityToolButton = nullptr;
    QMenu *m_pPlaybackQualityToolButtonMenu = nullptr;
    QToolButton *m_pPlaybackSlowSignButton = nullptr;
    QAction *m_pPlaybackSlowSignAction = nullptr;
    MainWindowGpuPlaybackSlowdownInfo m_lastPlaybackSlowdownInfo;
    int m_playbackScaleFactorOverride = 0;
    QActionGroup *m_darkFrameGroup;
    QActionGroup *m_previewDebayerGroup;
    QActionGroup *m_sessionListGroup;
    QActionGroup *m_playbackElementGroup;
    QActionGroup *m_scopeGroup;
    QActionGroup *m_playbackQualityGroup = nullptr;       // Phase 4E
    QActionGroup *m_playbackPreviewModeGroup = nullptr;   // Phase 4E
    QActionGroup *m_playbackPreviewResolutionGroup = nullptr; // Round-3 item 1
    QActionGroup *m_playbackAutoTargetFpsGroup = nullptr; // Phase 4E
    QActionGroup *m_playbackScopesModeGroup = nullptr;    // PLAYBACK-SCOPES-OPTION-1
    QActionGroup *m_playbackScaleFactorGroup = nullptr;   // Phase 4E
    DoubleClickLabel *m_pTcLabel;
    bool m_tcModeDuration;
    int m_lastTimeCodeFrameIndex = -1;
    bool m_lastTimeCodeDurationMode = false;
    double m_lastTimeCodeFps = -1.0;
    uint8_t *m_pRawImage;
    uint16_t *m_pRawImage16;
    uint32_t m_cacheSizeMB;
    uint8_t m_codecProfile;
    uint8_t m_codecOption;
    uint8_t m_exportDebayerMode;
    uint8_t m_previewMode;
    uint8_t m_wbMode;
    bool m_frameChanged;
    // PLAYER-FULLSCREEN-KEEPS-PLAYING-1 (adversary A2): a resize during Play redraws the current position once, past
    // timerFrameEvent's duplicate-position suppression (a Play that holds one frame never advances to redraw it).
    bool m_playbackRedrawAfterResize = false;
    int m_currentFrameIndex;
    double m_newPosDropMode;
    bool m_dontDraw;
    bool m_frameStillDrawing;
    int m_pendingDualIsoPattern = -1;   // the Dual ISO pattern picked while a frame was drawing; -1: none
    void applyPendingDualIsoPattern();
    bool m_fileLoaded = false;
    // PLAYER-CURSOR-AUTOHIDE-1: fullscreen cursor auto-hide (one idle clock, shared later by
    // PLAYER-FULLSCREEN-CONTROL-BAR-1; no second timer).
    viewer_idle::Surfaces viewerIdleSurfaces( void ) const;
    viewer_idle::Inputs viewerIdleInputs( void ) const;
    void viewerIdleRestore( void );
    void viewerIdleFullscreenChanged( bool on );
    void viewerIdleWindowStateChanged( void );
    void viewerIdleTimeout( void );
    void viewerIdleNoteEvent( QObject *watched, QEvent *event );
    QTimer *m_viewerIdleTimer = nullptr;
    QElapsedTimer m_viewerIdleClock;
    viewer_idle::Controller m_viewerIdle;
    viewer_idle::CursorHider m_viewerCursorHider;
    QPointF m_viewerIdleLastGlobal;
    bool m_viewerIdleHaveLast = false;
    viewer_idle::PointerWatch m_viewerIdlePointer;
    // PLAYER-FULLSCREEN-CONTROL-BAR-1: the fullscreen control bar on the idle clock above (no second timer).
    void viewerIdleApplyShown( bool shown, bool byActivity );
    bool fullscreenBarShown( void ) const;
    void fullscreenBarSetShown( bool shown );
    void fullscreenBarFeed( int frameIndex = -1 );
    void fullscreenBarSyncPlayState( void );
    bool fullscreenBarHeld( void ) const;
    bool fullscreenBarInput( const fullscreen_bar::Layout &layout, QEvent *event, const QPointF &devicePos, bool fromWidget );
    bool fullscreenBarRouteGpuEvent( QObject *watched, QEvent *event );
    void fullscreenBarEmitSummary( void );
    FullscreenControlBarWidget *m_fullscreenBarWidget = nullptr;
    QMetaObject::Connection m_fullscreenBarSliderFeed;
    bool m_fullscreenBarFrameFeed = false;   // true only while shown: drawFrameNumberLabel feeds each presented frame
    fullscreen_bar::InputState m_fullscreenBarInput;
    QPoint m_fullscreenBarEntryPos;
    bool m_fullscreenBarSawMove = false;
    bool m_fullscreenBarSummaryEmitted = false;
    bool m_inOpeningProcess;
    bool m_workPumping = false;   // ASYNC-UPDATER-1138-1: in the event pump of an import, or between the old clip and the new one
    bool m_closing = false;       // ASYNC-UPDATER-1138-1: in closeEvent(), and for good after a close that was not cancelled
    bool m_setSliders;
    int m_timerId;
    int m_timerCacheId;
    int8_t m_countTimeDown;
    bool m_resizeFilterEnabled;
    bool m_resizeFilterHeightLocked;
    uint8_t m_smoothFilterSetting;
    uint16_t m_resizeWidth;
    uint16_t m_resizeHeight;
    bool m_fpsOverride;
    double m_frameRate;
    bool m_tryToSyncAudio;
    bool m_audioExportEnabled;
    bool m_hdrExport;
    bool m_exportAbortPressed;
    bool m_exportRenderFailed = false; // RENDER-DEBAYER-FAILURE-BLACK-FRAME-1: a frame of this batch could not be rendered
    // r3: an export job whose open a busy prep task refused is retried, not dropped.
    bool m_exportRetryHeadJob = false;
    int m_exportOpenAbortRetries = 0;
    // r3: true while the sliders describe no receipt (a prep-refused open left them); setReceipt is a no-op.
    // r4: setSliders applies nothing either; only a successful open (markClipOpenSucceeded) re-attaches them.
    bool m_slidersDetachedFromReceipt = false;
    // r4 (adversary A4): bumped by every successful clip open; a deferred reopen scheduled under an older value
    // is a no-op, and so is one that fires while an export holds a clip (GUI block to final reopen).
    unsigned long long m_clipOpenGeneration = 0;
    // RAW-LEVELS-AUTO-DETECT-1 r2 (adversary f89f0590 A10): bumped by every explicit RAW-level decision (Revert, Auto-fix,
    // double-click, numeric entry, setSliders); a slider mark queued under an older value is dropped.
    unsigned long long m_rawLevelsDecisionSerial = 0;
    // r5 (Dot 29eac4d5 A1): the file the last successful open loaded; receiptOwnedByLoadedClip compares it with
    // the active row. A refused direct receipt write is logged once per clip-open generation.
    QString m_loadedClipFileName;
    // LOOK-FULLSCREEN-PARITY-1 r12: the receipt of the row that open loaded for (two rows can hold one path). Compared, never read.
    const ReceiptSettings *m_loadedClipReceipt = nullptr;
    // r12b: the key the look outcome is read under: the recorded row's receipt, or the running export job's clone. Compared, never read.
    const void *m_lookLabelAppliedReceipt = nullptr;
    // r13: the export clone's Look Assist switch, recorded with the clone as the key (look_label::appliedLookSwitch).
    bool m_lookLabelAppliedCloneLookAssist = false;
    // r16 (adversary r15 1834b72e A1): setSliders applications so far, and the grade the label text was last derived for. An
    // inactive owner's text is kept only while the grade is unchanged (look_label::sameGrade).
    quint64 m_lookLabelSlidersApplied = 0;
    look_label::LabelGrade m_lookLabelDerivedGrade;
    unsigned long long m_receiptWriteSkipLoggedGeneration = ~0ull;
    bool m_exportInProgress = false;
    // r4 (adversary A3): bumped at each export batch start; a retry timer of an earlier batch is a no-op.
    unsigned long long m_exportBatchGeneration = 0;
    // r4: set while a deferred reopen runs, so a refusal inside it is not retried again.
    bool m_inClipReopenRetry = false;
    bool m_zoomTo100Center;
    bool m_zoomModeChanged;
    bool m_playbackStopped;
    bool m_dualIsoPlaybackPreviewActive;
    int m_dualIsoPlaybackPolicyScale = 0;
    /* Phase 4E: Playback Quality state. m_playbackQualityMode reflects the
     * persisted user choice; m_playbackQualityActiveScale and
     * m_playbackQualityActiveHq reflect the *effective* state for the next
     * frame (equal to the user choice for Fast/HighQuality, dynamically
     * decided by the auto sampler for Auto). */
    int m_playbackQualityMode = 0;
    int m_playbackPreviewMode = 0;
    int m_playbackPreviewResolution = 0; // Round-3 item 1: PlaybackPreviewResolution
    int m_playbackAutoTargetFps = 30;
    int m_playbackQualityActiveScale = 1;
    bool m_playbackQualityActiveHq = false;
    PlaybackQualityAutoDecisionReason m_playbackQualityAutoDecisionReason =
        PlaybackQualityAutoDecisionReason::WarmupHq;
    double m_playbackQualityAutoDecisionAverageMs = 0.0;
    double m_playbackQualityAutoDecisionBudgetMs = 1000.0 / 30.0;
    size_t m_playbackQualityAutoDecisionSampleCount = 0;
    bool m_playbackQualityAutoHeadroomCapability = false;
    PlaybackQualityAutoCapabilityTracker m_playbackQualityAutoCapabilityTracker;
    bool m_playbackQualityIndicatorVisible = true;
    struct PlaybackQualityIndicatorCache
    {
        int playbackQualityMode = -1;
        int playbackAutoTargetFps = -1;
        int playbackScaleFactorOverride = -1;
        int playbackQualityActiveScale = -1;
        bool playbackQualityActiveHq = false;
        int playbackQualityAutoDecisionReason = -1;
        double playbackQualityAutoDecisionAverageMs = -1.0;
        double playbackQualityAutoDecisionBudgetMs = -1.0;
        size_t playbackQualityAutoDecisionSampleCount = static_cast<size_t>( -1 );
        bool playbackQualityAutoHeadroomCapability = false;
        bool playbackQualityAutoValidatedNoReadbackCapability = false;
        bool playbackQualityAutoValidatedNoReadbackDemoted = false;
        int envScale = -2;
        bool envHq = false;
        int envPreviewOverride = -2;
        bool aggressivePreviewActive = false;
        int lastPresentedPlaybackScaleFactorActive = -1;   // r12 (pass 14 A1): presentedPlaybackScaleShown(), the scale the label shows
        bool lastPresentedRequestContextValid = false;
        int lastPresentedRequestScaleFactor = -1;
        int phase3Tier = -1;
        int gpuPlaybackPipelineStatus = -1;
        bool scopePerformanceCaveat = false;
        bool slowSignVisible = false;
        QString slowdownTooltip;
    };
    PlaybackQualityIndicatorCache m_playbackQualityIndicatorCache;
    bool m_playbackQualityIndicatorCacheValid = false;
    bool m_scopePerformanceWarningShown = false;
    struct R16AdmissionSeedGuard
    {
        std::mutex mutex;
        bool alive = true;
    };
    MainWindowR16AdmissionSeedState m_r16AdmissionSeedState;
    std::shared_ptr<R16AdmissionSeedGuard> m_r16SeedGuard;
    QThread *m_r16SeedThread = nullptr;
    uint64_t m_currentPlayRunSerialFloor = 0;
    const mlvObject_t *m_lastPresentedPostReconMapMlvObject = nullptr;
    bool m_lastPresentedPostReconFocusMapReady = false;
    bool m_lastPresentedPostReconBadPixelMapReady = false;
    struct DualIsoPlaybackUiCache
    {
        int toolMode = -1;
        int pattern = -2;
        int autoCorrection = 0;
        double evCorrection = 0.0;
        int blackDelta = 0;
    };
    DualIsoPlaybackUiCache m_dualIsoPlaybackUiCache;
    bool m_dualIsoPlaybackUiCacheValid = false;
    uint64_t m_playbackQualityFrameCounter = 0;
    double m_playbackQualityLastPresentedTime = 0.0;
    PlaybackQualityAutoSampler m_playbackQualitySampler;
    PlaybackQualityCpuAutoScaleController m_cpuAutoScaleController;
    double m_cpuAutoScaleLastPresentTime = 0.0;
    // LOOK-ASSIST-CLIP-OPEN-GUI-BLOCK-1: writes look_assist.apply.timing when the outermost apply returns.
    class LookAssistApplyTimingScope
    {
    public:
        explicit LookAssistApplyTimingScope( MainWindow *window );
        ~LookAssistApplyTimingScope();
        LookAssistApplyTimingScope( const LookAssistApplyTimingScope & ) = delete;
        LookAssistApplyTimingScope &operator=( const LookAssistApplyTimingScope & ) = delete;

    private:
        MainWindow *m_window;
        QElapsedTimer m_clock;
    };
    look_assist_pump::ApplyTiming m_lookAssistApplyTiming;
    int m_lookAssistApplyTimingDepth = 0;
    // A session is open while a first-frame analysis runs with the GUI thread pumping.
    look_assist_pump::AnalysisPump m_lookAssistPump;
    // Open while the Transcode and Import dialog runs: prompts that arrive by themselves wait for its import.
    ModalPromptHold m_modalPromptHold;
    // Those prompts go through here: they wait for that import, for an analysis and for any other running work.
    PromptGates<look_assist_pump::AnalysisPump> m_promptGates{ m_modalPromptHold, m_lookAssistPump,
        [this]() { return automaticPromptWouldInterrupt(); },
        [this]( int ms, std::function<void()> wake ) { QTimer::singleShot( ms, this, std::move( wake ) ); } };
    Updater *m_pUpdateChecker = nullptr;
    StartupUpdateCheck m_startupCheck;
    bool m_lookAssistResizeHeld = false;
    bool m_lastLookAssistFrameReadyAborted = false;
    bool m_lastLookAssistSyncGradeApplied = false;
    int m_lookAssistProgrammaticSliderUpdateDepth = 0;
    int m_lookAssistForceSyncDepth = 0;
    uint64_t m_lookAssistManualEditSerial = 0;
    uint64_t m_lookAssistDeferredGeneration = 0;
    uint64_t m_cutInLookPending = 0;
    ReceiptSettings *m_lookAssistPendingAfterPlayReceipt = nullptr;
    // The GUI thread owns these checks. A Stop, held callback or modal edit
    // must not give an old automated preparation a fresh clock.
    using LookAdmission = std::function<bool()>;
    LookAdmission m_pendingAfterPlayAllowed;
    LookAdmission m_suppressedResumeAllowed;
    LookAdmission m_asyncResumeAllowed;
    uint64_t m_lookAssistPendingAfterPlayManualEditSerial = 0;
    void applyLookAssistFromFrameReady( ReceiptSettings *receipt, int analysisFrame );
    bool drainRenderAndPrepBoundedNoPump( int boundMs, int *waitedMs = nullptr );
    void invalidateLookAssistAsyncOnManualEdit( const char *control );
    void markManualRawLevelsUserOwned();
    void scheduleLookAssistAfterPlay( ReceiptSettings *receipt, uint64_t manualEditSerial, LookAdmission allowed );
    void clearLookAssistPendingAfterPlay();
    void resumePendingLookAssistAfterPlayStop();
    void executePendingLookAssistResume( ReceiptSettings *targetReceipt,
                                         uint64_t resumeGen,
                                         uint64_t expectedManualEditSerial, LookAdmission allowed );
    bool m_lastLookAssistDiagnosticsValid = false;
    QString m_lastWarnedLookAssistFlavorValue;
    lookassist::LookAssistFlavorOutcome m_lookAssistFlavorOutcome;   // how the last analysis ended: telemetry and setReceipt read it
    QString m_lastLookAssistScene;
    double m_lastLookAssistMedian = 0.0;
    double m_lastLookAssistP05 = 0.0;
    double m_lastLookAssistP95 = 0.0;
    double m_lastLookAssistP99 = 0.0;
    double m_lastLookAssistMedianR = 0.0;
    double m_lastLookAssistMedianG = 0.0;
    double m_lastLookAssistMedianB = 0.0;
    double m_lastLookAssistBalanceR = 0.0;
    double m_lastLookAssistBalanceG = 0.0;
    double m_lastLookAssistBalanceB = 0.0;
    int m_lastLookAssistBalanceSamples = 0;
    QString m_lastLookAssistBalanceSource;
    int m_lastLookAssistExposure = 0;
    int m_lastLookAssistContrast = 0;
    int m_lastLookAssistPivot = 75;
    int m_lastLookAssistShadows = 0;
    int m_lastLookAssistHighlights = 0;
    int m_lastLookAssistVibrance = 0;
    int m_lastLookAssistTemperatureDelta = 0;
    int m_lastLookAssistTintDelta = 0;
    bool m_lastLookAssistAutoWhiteBalanceValid = false;
    QString m_lastLookAssistAutoWhiteBalanceSource;
    int m_lastLookAssistAutoWhiteBalanceTemperature = 0;
    int m_lastLookAssistAutoWhiteBalanceTint = 0;
    QString m_lastLookAssistAutoWhiteBalanceDecision;
    double m_lastLookAssistAutoWhiteBalanceDamping = 1.0;
    int m_lastLookAssistAutoWhiteBalanceCandidateTemperature = 0;
    int m_lastLookAssistAutoWhiteBalanceCandidateTint = 0;
    int m_lastLookAssistAutoWhiteBalanceRawX = -1;
    int m_lastLookAssistAutoWhiteBalanceRawY = -1;
    double m_lastLookAssistAutoWhiteBalanceLuma = 0.0;
    double m_lastLookAssistAutoWhiteBalanceChroma = 0.0;
    QString m_lastLookAssistColorCastWarning;
    bool m_lastLookAssistSafetyFallback = false;
    bool m_lastLookAssistPostBalanceValid = false;
    double m_lastLookAssistPostBalanceR = 0.0;
    double m_lastLookAssistPostBalanceG = 0.0;
    double m_lastLookAssistPostBalanceB = 0.0;
    int m_lastLookAssistPostBalanceSamples = 0;
    double m_lastLookAssistPostGreenArtifactRatio = 0.0;
    double m_lastLookAssistPostGreenArtifactMeanAxis = 0.0;
    double m_lastLookAssistPostVisibleGreenAxis = 0.0;
    int m_lastLookAssistPostTemperatureDelta = 0;
    int m_lastLookAssistPostTintDelta = 0;
    int m_lastLookAssistChromaSmooth = 0;
    bool m_lastLookAssistChromaSmoothAutoApplied = false;
    int m_lastLookAssistAnalysisFrame = -1;
    QString m_lastLookAssistAnalysisAutoReason;
    size_t m_lastLookAssistAnalysisAutoSampleCount = 0;
    bool m_lastLookAssistAnalysisAfterAutoSteady = false;
    int m_lookAssistUnsettledAnalysisCount = 0;
    int m_lookAssistAutoWarmupDeferralCount = 0;
    // De-dupe guard: the receipt whose Auto Look Assist analysis already ran this clip-open. A second
    // setSliders/deferral must not re-run the ~3s auto-WB analysis (it derives the same look and just
    // re-freezes the UI). Keyed on the receipt pointer so different clips re-analyze naturally.
    // A flavor change forgets the clip (LookAssistAppliedMarker::flavorChanged), so the next analysis is not de-duped away.
    lookassist::LookAssistAppliedMarker m_lookAssistApplied;
    QSet<const ReceiptSettings *> m_sessionCapturedBaselineReceipts;
    // User-persisted default Look Assist flavor ID (LookAssist/DefaultFlavor, default "classic")
    // applied to all newly opened / ungraded clips that carry no explicit saved flavor.
    QString m_defaultLookAssistFlavor = QStringLiteral( "classic" );
    QList<QAction *> m_defaultLookFlavorActions;
    // Generation counter bumped on every clip open/close. The async look-assist
    // worker captures it at dispatch; the queued apply lambda re-checks before
    // touching any UI state, ensuring stale results from a previous clip are dropped.
    std::atomic<int> m_lookAssistAsyncGeneration{0};
    // LOOK-FULLSCREEN-PARITY-1 r15 (sol r14 B1): the receipt the newest async analysis was dispatched for. Identity only (UI
    // thread), never dereferenced: turning Look Assist off on it invalidates that analysis (invalidateLookAssistAsyncOnDisable).
    const void *m_lookAssistAsyncTarget = nullptr;
    int m_lookAssistResumeSuppressDepth = 0;
    ReceiptSettings *m_lookAssistSuppressedResumeReceipt = nullptr;
    uint64_t m_lookAssistSuppressedResumeManualEditSerial = 0;
    // Round-4 debt block: count of detached look-assist workers still running.
    // The worker reads m_pMlvObject (findMlvWhiteBalance renders from raw), so
    // every freeMlvObject path must drainLookAssistWorkers() first or the
    // worker reads freed memory (0xC0000005 on fast clip switching).
    std::atomic<int> m_lookAssistWorkersInFlight{0};
    // LOOK-ASSIST-DYNAMIC-1: active keyframe curve & background sampler for Dynamic Look Assist.
    lookassist::LookAssistKeyframeCurve m_activeDynamicLookCurve;
    const void *m_activeDynamicLookReceipt = nullptr;
    QByteArray m_sampledDarkFrame;   // the external dark frame the landed curve was measured with; empty when it used none
    DynamicLookAssistSampler m_dynamicLookAssistSampler;
    // LOOK-ASSIST-SAMPLER-YIELDS-TO-PLAY-1: whether Play is on. The sampler thread reads it, and lowers its child's priority by it.
    const std::shared_ptr<std::atomic<bool>> m_playingForLookAssistSampler = std::make_shared<std::atomic<bool>>( false );
    uint64_t m_failedAutomatedLookGeneration = 0;
    look_assist_lifecycle::CompletedLookSample m_completedLookSample;
    bool m_privateLookMeasuredAsOnScreen = false;   // from the private solve to applyLookAssistEntry(), which puts its grade on screen
    llrawproc_runtime_state_t m_privateLookRawState{};   // the Dual ISO match on screen in that same read
    void bindPrivateLookToGradeOnScreen();
    bool m_waitingForAutomatedLook = false;
    int m_profileLookStartFrame = -1;
    QElapsedTimer m_automatedLookWaitTimer;
    QElapsedTimer m_startupLookWaitTimer;
    look_assist_lifecycle::LookTarget m_startupLookTarget;
    QElapsedTimer currentLookTimer() const;
    bool hasMeasuredLookCurve( const lookassist::LookAssistKeyframeCurve &curve );
    look_assist_lifecycle::SampledGrade measuredLookCurveGrade( const lookassist::LookAssistKeyframeCurve &curve );
    bool canReuseLookCurve( const lookassist::LookAssistKeyframeCurve &curve );
    look_assist_lifecycle::AutomatedLook automatedLookState();
    bool curveMatchesPlaybackCut( const lookassist::LookAssistKeyframeCurve &curve,
                                  int sampledFirst = -1, int sampledLast = -1, int sampledAnchor = -1 ) const;
    bool waitForAutomatedLookAssist( const char *site, int *waitMs = nullptr, bool refreshDiagnostics = false );
    bool m_dynamicAutoCalibrationWaitActive = false;
    uint64_t m_dynamicAutoCalibrationWaitGeneration = 0;
    uint64_t m_dynamicAutoCalibrationWaitSamplerGeneration = 0;
    QMetaObject::Connection m_dynamicAutoCalibrationReadyConnection;
    QPointer<QTimer> m_dynamicAutoCalibrationTimeoutTimer;
    bool isDynamicAutoCalibrationWaitActive() const
    {
        return m_dynamicAutoCalibrationWaitActive
            && m_dynamicAutoCalibrationWaitSamplerGeneration == m_dynamicLookAssistSampler.generation();
    }
    void clearDynamicAutoCalibrationWait()
    {
        m_dynamicAutoCalibrationWaitActive = false;
        m_dynamicAutoCalibrationWaitSamplerGeneration = 0;
        ++m_dynamicAutoCalibrationWaitGeneration;
        if( m_dynamicAutoCalibrationReadyConnection )
        {
            QObject::disconnect( m_dynamicAutoCalibrationReadyConnection );
            m_dynamicAutoCalibrationReadyConnection = QMetaObject::Connection();
        }
        if( QTimer *timer = m_dynamicAutoCalibrationTimeoutTimer )
        {
            m_dynamicAutoCalibrationTimeoutTimer = nullptr;
            timer->stop();
            timer->deleteLater();
        }
    }
    void clearLookAssistProgressIfUnowned()
    {
        const int activeWorkers = look_assist_lifecycle::activeAsyncLookAssistWorkersForProgress(
            m_lookAssistWorkersInFlight.load( std::memory_order_acquire ),
            m_lookAssistAsyncTarget != nullptr );
        if( look_assist_lifecycle::shouldClearLookAssistProgressWhenIdle(
                isDynamicAutoCalibrationWaitActive(),
                m_dynamicLookAssistSampler.isSamplingInFlight(),
                m_lookAssistPump.sessionOpen(),
                activeWorkers ) )
        {
            clearLookAssistProgress();
        }
    }
    void releaseDynamicAutoCalibrationWaitProgress()
    {
        clearDynamicAutoCalibrationWait();
        clearLookAssistProgressIfUnowned();
    }
    SessionThumbnailLookAssistWorker m_sessionThumbnailLookAssistWorker;
    bool m_sessionThumbnailLookAssistCallbackWired = false;
    QSet<quintptr> m_preGradedThumbnailClips;
    QByteArray m_lastWindowedGeometry;
    lookassist::LookAssistWhiteBalanceBounds m_lastLookAssistWbBounds;
    const void *m_dynamicPendingTrimReceipt = nullptr;
    int m_dynamicPendingTrimLaunchExp = 0;
    int m_dynamicPendingTrimLaunchTemp = 6000;
    int m_dynamicPendingTrimLaunchTint = 0;
    QHash<const ReceiptSettings *, export_receipt::DynamicPendingTrimDelta> m_exportPendingDynamicTrims;
    QSet<const void *> m_lookAssistSafetyFallbackReceipts;
    // Landed grades that the other Dynamic mode would make differently, each with the sliders it left (LookAssistPreset::dependsOnDynamic).
    QHash<const void *, QString> m_lookAssistDependsOnDynamic;
    bool m_lastLookAssistDependsOnDynamic = false;
    bool m_lookToggleRenderIdle = false;   // only during the regrade of a click on Dynamic, which has waited for the render already
    const void *m_dynamicRegradeReceipt = nullptr;   // whose grade the last such regrade asked for; compared only
    bool activeLookIsDynamic() const;
    QString lookAssistSliderState() const;
    QSet<const void *> m_lookAssistFallbackRetryAttemptedReceipts;
    QHash<const void *, QVector<int>> m_lookAssistFallbackRetryQueues;
    bool m_lookAssistFallbackRetryInProgress = false;
    lookassist::LookAssistAnalysisCache m_lookAssistAnalysisCache;
    lookassist::LookAssistAnalysisCacheKey buildLookAssistAnalysisCacheKey( ReceiptSettings *receipt, int analysisFrame );
    void storeLookAssistAnalysisCache( ReceiptSettings *receipt, int requestedFrame, int representativeFrame, bool safetyFallback, int baseTemp, int baseTint );
    bool tryApplyCachedLookAssist( ReceiptSettings *receipt, int analysisFrame );
    void applyLookAssistEntry( ReceiptSettings *receipt, int analysisFrame,
                               const lookassist::LookAssistAnalysisCacheEntry &cached );
    bool m_autoPlayNextWaitingForLookAssist = false;
    look_assist_lifecycle::NextClipAdmission m_nextClipAdmission;
    look_assist_lifecycle::LookTarget m_nextClipTarget;
    look_assist_lifecycle::SessionPlayOrigin m_sessionPlayOrigin;
    look_assist_lifecycle::LookTarget automatedLookTarget() const;
    void recordAutomatedLookRefusal( const char *site, const QString &detail );
    const ReceiptSettings *m_autoPlayNextPendingReceipt = nullptr;
    QWidget *m_autoPlayNextFullscreenOverlay = nullptr;
    QLabel *m_autoPlayNextFullscreenLabel = nullptr;
    QProgressBar *m_autoPlayNextFullscreenProgressBar = nullptr;
    QProgressBar *m_lookAssistProgressBar = nullptr;
    look_assist_lifecycle::ProgressMessage m_lookAssistProgressMessage;
    void showAutoPlayNextFullscreenOverlay( const QString &text );
    void hideAutoPlayNextFullscreenOverlay( void );
    void scheduleAutoPlayNextSafetyTimeout( const ReceiptSettings *pendingReceipt, quint64 ticket );
    void maybeStartAutoSessionSmokeFromEnv( void );
    void updateLookAssistProgress( int percent, const QString &message );
    void clearLookAssistProgress( void );
    void clearDynamicPendingTrim()
    {
        m_dynamicPendingTrimReceipt = nullptr;
        m_dynamicPendingTrimLaunchExp = 0;
        m_dynamicPendingTrimLaunchTemp = 6000;
        m_dynamicPendingTrimLaunchTint = 0;
    }
    void resetDynamicLookAssistStateForReceipt( ReceiptSettings *receipt )
    {
        m_dynamicLookAssistSampler.cancel();
        releaseDynamicAutoCalibrationWaitProgress();
        clearDynamicPendingTrim();
        if( receipt ) receipt->setLookAssistKeyframes( QString() );
        m_activeDynamicLookCurve.keyframes.clear();
        m_activeDynamicLookReceipt = nullptr;
        m_dynamicGpuConfigCache.clear();
        m_dynamicGpuConfigCachePrewarmedDigest = 0;
        m_lookAssistSafetyFallbackReceipts.remove( receipt );
        m_lookAssistFallbackRetryAttemptedReceipts.remove( receipt );
        m_lookAssistAnalysisCache.invalidateReceipt( receipt );
    }
    int m_lastSliderExposureValue = 0;
    int m_lastSliderTemperatureValue = 6000;
    int m_lastSliderTintValue = 0;
    void refreshActiveDynamicLookCurveFromReceipt( ReceiptSettings *receipt );
    void noteDynamicLookSampleRefused();
    void startDynamicLookAssistSamplingForReceipt( ReceiptSettings *receipt,
                                                   int anchorFrame,
                                                   const lookassist::LookAssistWhiteBalanceBounds &wbBounds );
    void applyDynamicLookAssistManualOffset( int dExp, int dTemp, int dTint );
    RenderFrameThread::DynamicLookOverride dynamicLookOverrideForFrame( int frameIndex );
    GpuPreviewProcessingConfig gpuPreviewProcessingConfigForDynamicOverride(
        int exposure, int temperature, int tint, QString *reason = nullptr );
    ClipLifecycleBarrier m_clipLifecycleBarrier;
    // PLAYBACK-SOURCE-FRAME-IDENTITY-1 r8 (fable r7 key A1): the open clip's files as they were when it was opened, before
    // any frame of it was decoded (SourceWriteGuard::openStamp), and the clip (lifecycle generation + object) they belong to.
    // The --visual-capture-dir source guard is held only while the files still match it.
    QByteArray m_clipOpenSourceStamp;
    quint64 m_clipOpenSourceStampGeneration = 0;
    const void *m_clipOpenSourceStampObject = nullptr;
    // r8 pass 1 A1: a stamp alone can be forged (an edit, then the last-write time restored with SetFileTime). A --visual-capture-dir
    // run therefore HOLDS the clip from its open until it is freed: share-read-only handles, so no writer can change a byte a cache
    // may already have decoded. Taken only when m_holdClipSourceFromOpen (set at the visual-capture smoke entry); released on free.
    bool m_holdClipSourceFromOpen = false;
    std::shared_ptr<visual_capture_source_difference::SourceWriteGuard> m_clipOpenSourceGuard;
    void recordClipOpenSourceStamp();
    QString m_phase3ClipPlaytimeFingerprint;
    qint64 m_phase3ClipPlaytimePendingMs = 0;
    qint64 m_phase3ClipPlaytimeSinceFlushMs = 0;
    double m_phase3LastPresentedStageTime = 0.0;
    bool m_playbackFrameAdvancePending = false;
    // Last playback frame number accepted for presentation; drives the forward-only
    // present guard in drawFrameReady() that drops stale backward-jumping renders.
    long long m_lastPresentedPlaybackFrame = -1;
    // HFR-NATIVE-60FPS-FULLRES-1 r28 (CoS B1 on c4efe7e3): the playback frame last put on screen (finishPresentedFrame). An
    // accepted frame is not displayed yet: the non-inline prep may still hold it, and a newer enqueue can replace it.
    long long m_lastDisplayedPlaybackFrame = -1;
    // The frame drawFrameReady accepted and has not dispatched yet (its inline present or its enqueue); -1 outside that window.
    long long m_playbackPresentDispatchFrame = -1;
    // r28 fix iteration 1 (adversary A1 on e052947c): the request serial and stage time finishPresentedFrame recorded with it, so a
    // GL surface's deferred paint can be seen still to come (conformDisplayedFramePaintPending).
    quint64 m_lastDisplayedPlaybackSerial = 0;
    double m_lastDisplayedPlaybackStageTime = 0.0;
    bool m_skipImmediateTimecodeLabel = false;
    bool m_playToFirstFramePending = false;
    bool m_playToFirstFrameTargetFrameValid = false;
    bool m_lastPlayToFirstFrameValid = false;
    bool m_lastPlayStartPrerollRequested = false;
    bool m_playbackInternalSliderAdvance = false;
    bool m_inClipDeleteProcess;
    bool m_renderThreadUsing16BitPreview;
    bool m_renderThreadUsingGpuPreviewProcessing;
    bool m_renderThreadUsingGpuBilinearDebayer;
    bool m_renderThreadUsingGpuAmazeDebayer;
    bool m_renderThreadUsingPlaybackPreviewProcessing = false;
    bool m_renderThreadUsingCpuPreviewProcessing = false;
    int m_playToFirstFrameTargetFrame = -1;
    double m_playToFirstFrameStartSeconds = 0.0;
    double m_lastPlayToFirstFrameMs = 0.0;
    bool m_gpuTexNrImmediateDrainActive = false;
    double m_lastDrawFrameReadyQueueMs = 0.0;
    // CPU-S1-GUI-HOP-SLEEP-AND-PRESENT-1 r1 (adversary A2): the request serial of the drawFrameReady that last wrote it.
    uint64_t m_lastDrawFrameReadyQueueSerial = 0;
    double m_lastDrawFrameReadyAdvanceMs = 0.0;
    double m_lastDrawFrameReadySceneMs = 0.0;
    double m_lastDrawFrameReadyImageMs = 0.0;
    double m_lastDrawFrameReadyPresentMs = 0.0;
    double m_lastDrawFrameReadyScopesMs = 0.0;
    double m_lastDrawFrameReadyOverlayMs = 0.0;
    double m_lastDrawFrameReadyTotalMs = 0.0;
    bool m_playbackTimelineAdvancePending = false;
    uint64_t m_playbackTimelineExpectedRequestSerial = 0;
    uint64_t m_playbackTimelineIssuedRequestSerial = 0;
    uint64_t m_playbackTimelineSourceRequestSerial = 0;
    uint32_t m_playbackTimelineSourceFrame = 0;
    bool m_playbackTimelineAdvanceEarly = false;
    bool m_playbackTimelinePredictiveGpuTexNr = false;
    double m_playbackTimelineAdvanceIssueStageTime = 0.0;
    double m_playbackTimelineSourceFrameReadyEmitStageTime = 0.0;
    double m_playbackTimelineSourceDrawBeginStageTime = 0.0;
    double m_playbackScopeLastUpdateTime = 0.0;
    // PLAYBACK-SCOPES-OPTION-1: the "Scopes During Playback" mode in effect, cached so the per-frame
    // policy reads never touch the settings store (refreshed at start and on every menu change).
    PlaybackScopesMode m_playbackScopesMode = PlaybackScopesSettings::kDefaultMode();
    // PLAYBACK-AUTOHIDE-EDIT-PANEL-1: temporary windowed playback auto-hide state for dockWidgetEdit.
    playback_autohide_edit_panel::EditPanelPlaybackState m_autoHideEditPanelState;
    bool m_programmaticEditPanelToggle = false;
    uint64_t m_playbackScopeUpdateCount = 0;
    uint64_t m_playbackScopeSkipCount = 0;
    uint64_t m_playbackAudioSyncRequestCount = 0;
    uint64_t m_playbackAudioSyncAppliedCount = 0;
    uint64_t m_playbackAudioSyncSkippedCount = 0;
    /* PLAYBACK-AV-SYNC-CONTINUOUS-1: continuous A/V drift correction while playing (PlaybackAvSyncPolicy.h). */
    playback_av_sync::Controller m_avSync;
    playback_av_sync::CatchUpLogCoalescer m_avSyncCatchUpLog;
    uint64_t m_avSyncChecks = 0;
    uint64_t m_avSyncCatchUps = 0;
    double m_avSyncCatchUpFramesSum = 0.0;
    uint64_t m_avSyncAudioResyncs = 0;
    uint64_t m_avSyncSuppressed = 0;
    double m_avSyncMaxAbsDriftMs = 0.0;   // since the smoke start (reset there)
    double m_avSyncLastDriftMs = 0.0;
    bool m_avSyncResyncRequested = false;   // a ResyncAudio is waiting for the consumer
    playback_av_sync::Cause m_avSyncResyncCause = playback_av_sync::Cause::None;   // r4 (pass 9 A2): why it was asked for
    playback_av_sync::Decision m_avSyncResyncDecision;   // r5 (G7): the request, logged where it is applied or refused
    // the audio sync tickets A/V resyncs posted, each booked once its own outcome is known (r2, A2: more than one may be
    // in flight when a re-open is slower than the resync interval)
    std::vector<quint64> m_avSyncResyncAwaitTickets;
    // r5 (G7; passes 13 A1 and 14 A1): each awaited resync's cause and apply time, booked against the rate limits when it lands
    struct AvSyncResyncBooking { quint64 ticket; quint64 token; };   // r6: the Controller's booking, made at the apply
    std::vector<AvSyncResyncBooking> m_avSyncResyncAwaitBookings;
    playback_av_sync::ShownStamp m_avSyncShown;   // r2 (A5): the present's drift is read when the frame is shown
    int m_avSyncDeferredFrame = -1;               // r2 (A5): the frame whose check waits for its paint
    double m_lastPlaybackPresentEndStageTime = 0.0;   // r2 (A5): the end of the newest playback hand-off (seconds)
    /* PLAYBACK-HFR-CONFORM-DEFAULT-1: high-frame-rate clips play at a lower conform rate. */
    bool m_conformEnabled = playback_conform::kDefaultEnabled;
    // The persisted value. m_conformEnabled is the effective one (MLVAPP_PLAYBACK_CONFORM may override
    // it); only a user toggle changes this, so the env value never reaches settings.
    bool m_conformEnabledSetting = playback_conform::kDefaultEnabled;
    double m_conformTargetFps = playback_conform::kDefaultTargetFps;
    double m_conformThresholdFps = playback_conform::kDefaultThresholdFps;
    // MERGE-MASTER r5 (AUDIO-A1): the clip's conform state and playback rate just BEFORE a conform control changed
    // them (noteConformStateBeforeChange), so applyPlaybackConformSettings touches a pending audio start only on a change.
    bool m_conformActiveBeforeChange = false;
    double m_conformPlaybackFpsBeforeChange = 0.0;
    QActionGroup *m_conformTargetGroup = nullptr;
    QActionGroup *m_conformThresholdGroup = nullptr;
    // PRESENTED-frame timeline advance (source fps, max jump) for playback_smoke.conform. m_sourceAdvance counts
    // ENGINE ticks and has no clock, so it cannot say whether every source frame reached the screen.
    PlaybackSourceAdvanceTracker m_playbackSmokeSourceAdvance;
    // HFR-NATIVE-60FPS-FULLRES-1 r29 (adversary A1 on cf403dba, A2 on 4201a437): m_playbackSmokeSourceAdvance is credited at a
    // surface's PAINT (playback_paint_credit -> notePlaybackSmokePainted), never at the hand-off; a frame replaced before its paint
    // is superseded and never credited.
    PlaybackPaintCreditLedger m_playbackSmokePaintCredit;
    // Times the conform gate's paint wait (kConformPaintWaitMs) expired on an unpainted frame, one per frame. The escape lets the
    // engine move on; it never counts the frame as displayed (only its paint credits it). Printed as paint_wait_escapes.
    uint64_t m_playbackSmokeConformPaintWaitEscapes = 0;
    quint64 m_conformPaintWaitEscapedSerial = 0;
    static void playbackPaintCreditSink( void *context, uint64_t serial );
    void notePlaybackSmokePainted( uint64_t serial );
    void noteAvSyncPainted( uint64_t serial );   // PLAYBACK-AV-SYNC-CONTINUOUS-1 r2 (A5)
    QPixmap grabGraphicsViewportOffscreen();
    int m_lastPlaybackAudioSyncFrame = -1;
    double m_lastPlaybackAudioSyncTime = 0.0;
    bool m_playbackSmokeActive = false;
    bool m_playbackSmokeFrameTelemetry = false;
    bool m_playbackSmokeFrameLogEnabled = false;
    bool m_playbackSmokeTimelineTelemetry = false;
    uint64_t m_playbackSmokeSessionId = 0;
    // Display-wake state (CUDA-PERF-DISPLAY-WAKE-1/2): m_playbackDisplayRequiredActive is true
    // for exactly the window between setPlaybackDisplayRequiredExecutionState(true) on play-start
    // and its (false) release on play-stop/close -- independent of any telemetry flag, and it is
    // what gates nativeEvent()'s WM_SYSCOMMAND screen-saver refusal below.
    // m_playbackDisplayRequiredAcquired is the Win32 acquisition OUTCOME (SetThreadExecutionState's
    // return value), not just the request, reported by playback_smoke.display_required.
    // m_playbackScreensaverBlockedCount counts WM_SYSCOMMAND SC_SCREENSAVE/SC_MONITORPOWER
    // refusals during the current session, reset at play-start, reported at session end.
    bool m_playbackDisplayRequiredActive = false;
    bool m_playbackDisplayRequiredAcquired = false;
    uint64_t m_playbackScreensaverBlockedCount = 0;
    // CUDA-PLAYBACK-CONTACT-SHEET-2 (HARDENING): set once runGuiPlaybackSmoke() has logged the
    // explicit playback_smoke.measured_session marker for the session opened by ITS OWN measured
    // play trigger, so a Bachelor job's parser can bind to that id instead of assuming the first
    // playback_smoke.summary line is always the measured one. Never reset -- each Bachelor job
    // launches a fresh MLVApp.exe process, so "once" here already means "once per run".
    bool m_playbackSmokeMeasuredSessionLogged = false;
    // Foreground-state telemetry (CUDA-PERF-PLAYBACK-FOREGROUND-1): gated on the same
    // MLVAPP_PLAYBACK_SMOKE_TELEMETRY env var as the swap telemetry above, not a new flag
    // -- see beginPlaybackSmokeTelemetry()/finishPlaybackSmokeTelemetry() and
    // onPlaybackSmokeApplicationStateChanged(). m_playbackSmokeForegroundLostCount counts
    // ApplicationInactive/Hidden transitions during the session (event-driven via
    // QGuiApplication::applicationStateChanged, never polled per frame).
    bool m_playbackSmokeForegroundAtBegin = false;
    uint64_t m_playbackSmokeForegroundLostCount = 0;
    // Fullscreen-state telemetry (CUDA-PERF-PLAYBACK-FULLSCREEN-1): same
    // MLVAPP_PLAYBACK_SMOKE_TELEMETRY gate as the foreground fields above, sampled at
    // session begin in beginPlaybackSmokeTelemetry() and again (fresh, not reused) at the
    // gate in finishPlaybackSmokeTelemetry() -- see playbackSmokeViewportSize().
    bool m_playbackSmokeFullscreenAtBegin = false;
    // PLAYBACK-SUMMARY-SELF-DESCRIBING-1: Look Assist as the run identity record reports it: 1, 0, or -1 when it could not be read,
    // with the clip it was read for (compared, never dereferenced). The Play-time copy is taken in LIGHT runs too.
    struct PlaybackSmokeLookAssistState
    {
        const ClipInformation *clip = nullptr;
        int on = -1;
        int landed = -1;
        int dynamic = -1;
    };
    PlaybackSmokeLookAssistState m_playbackSmokeLookAssistAtBegin;
    // A clip dropped on the window is loaded before Play stops for it: the played clip's frame rate is taken at Play, and its last
    // presented sizes are kept when an open clears them.
    double m_playbackSmokeNativeFpsAtBegin = 0.0;
    log_line_field::RunSizes m_playbackSmokeSizesKeptAtClipOpen;
    int m_playbackSmokeViewportWidthAtBegin = 0;
    int m_playbackSmokeViewportHeightAtBegin = 0;
    // Mid-session fullscreen-loss latch (CUDA-PLAYBACK-FULLSCREEN-UI-2): the end-of-loop
    // isFullScreen() check alone is a point sample and misses a lose-then-regain interval
    // within the measured window -- see changeEvent() and runGuiPlaybackSmoke(). Armed only
    // for the measured interval itself (after full screen is verified, right before the
    // play trigger) and disarmed at loop exit, so entry/verification and end-of-session
    // teardown never count.
    bool m_playbackSmokeFullscreenLossLatchArmed = false;
    uint64_t m_playbackSmokeFullscreenLostCount = 0;
    int m_playbackSmokeStartPosition = 0;
    int m_playbackSmokeStartCutIn = 0;
    int m_playbackSmokeStartCutOut = 0;
    int m_playbackSmokeStartScaleRequest = 1;
    int m_playbackSmokeStartQualityMode = 0;
    int m_playbackSmokeStartWorkerThreads = 0;
    int m_playbackSmokePresentedFrames = 0;
    // REFERENCE-FRAME-PRESENTED-COUNT-LOOP-EXIT-1 r8: the distinct pinned-window source frames shown, which the pinned capture's
    // present-path stop, its measured-play loop and its exit-11 check all count (PlaybackFrameRange.h PinnedWindowPresents)
    playback_frame_range::PinnedWindowPresents m_playbackSmokePinnedWindow;
    int m_playbackSmokeParityMatchCount = 0;
    int m_playbackSmokeTargetPresentedFrames = 0;
    int m_playbackSmokeFirstPresentedFrame = -1;
    int m_playbackSmokeLastPresentedFrame = -1;
    // r16 (adversary A1): engine wraps the source-advance tracker has taken (presentationLoopWraps)
    int m_playbackSmokeTrackerEngineWraps = 0;
    // PLAYBACK-STALE-POSITION-FOLD-CONTRACT-1 r1: engine position corrections the tracker has taken (presentationLoopWraps)
    int m_playbackSmokeTrackerEngineCorrections = 0;
    // CUDA-PLAYBACK-CONTACT-SHEET-2 (BLOCKER fix): set when a presented display_frame goes
    // backwards during the measured session -- the only way that happens is a Loop wrap
    // (cutOut back to cutIn), since playback otherwise only advances. Reset per session in
    // beginPlaybackSmokeTelemetry(). Once true, the measured span for the contact sheet must
    // be the whole loop range (cutIn..cutOut), not first..lastPresentedFrame, or a short clip
    // that wraps mid-measurement would sample only whatever arbitrary sub-range it happened to
    // land on at the end -- different on every host. See runGuiPlaybackSmoke's span snapshot.
    bool m_playbackSmokeWrapped = false;
    // PLAYBACK-CLIP-LENGTH-ENFORCE-1 round 2: the engine's own wrap count (process-cumulative, never reset:
    // a wrap during a warm-up play is a wrap) -- see playback_frame_range::PlaybackWrapRecorder.
    playback_frame_range::PlaybackWrapRecorder m_playbackWrapRecorder;
    // PLAYBACK-CLIP-LENGTH-ENFORCE-2: the app-side play gate. One ledger per process: the ONE programmatic
    // Play admitted (programmaticPlay) and every refusal; m_playStartsInProcess counts every Play start of
    // any origin so a second start is recorded as a restart (-> INVALID_LOOPED); the message is the last
    // refusal's path-free text, printed by the caller with its own prefix.
    playback_frame_range::ProgrammaticPlayLedger m_programmaticPlayLedger;
    int m_playStartsInProcess = 0;
    QString m_lastPlayGateRefusalMessage;
    // PLAYBACK-CLIP-LENGTH-ENFORCE-3 (owner rule 2026-10-01): "20 s of real footage" is a SOURCE-FRAME quantity.
    // The engine tick (playbackHandling, every backend) feeds m_sourceAdvance; programmaticPlay() records how many
    // frames the admitted Play must consume (m_playRequiredSourceFrames); every automation stop waits on
    // programmaticPlayState(). m_automationPacingIsolated makes getFramerate() ignore the venue's persisted
    // fpsOverride/frameRate for automation runs (smoke, profile, autoplay) -- evidence never reads venue pacing.
    playback_frame_range::SourceFrameAdvanceCounter m_sourceAdvance;
    playback_frame_range::SourceFrameAdvanceCounter m_autoSessionSmokeClipAdvance;
    int64_t m_playRequiredSourceFrames = 0;
    double m_playRequestedSeconds = 0.0;
    double m_playPaceFps = 0.0;
    // MERGE-MASTER r11 (ADV-A1b): the pace this Play has demonstrated, noted by programmaticPlayState() on every
    // observation, so a recovered startup wait or stall is paid once and not projected onto every remaining frame.
    playback_frame_range::PlayPaceHistory m_playPaceHistory;
    QElapsedTimer m_lastProgrammaticPlayStartClock;
    // PLAYBACK-CUDA-NATIVE-PACE-1: the ceiling on every engine advance in playbackHandling() -- the timeline never
    // runs faster than getFramerate() (native, or the explicit fpsOverride). Reset on every Play start and stop.
    playback_native_pace::NativePaceGuard m_playbackPaceGuard;
    // HFR-NATIVE-M16-1457-GUI-PRESENT-CADENCE-1: after a paced present, a one-shot wake at the guard's due time for the
    // next whole frame (msUntilCredit), so the advance never waits for the 10-16 ms Windows poll tick. The poll timer
    // stays as the fallback. MLVAPP_PLAYBACK_DUE_WAKE=0 is the kill switch. Counters: playback_due_wake line.
    std::unique_ptr<PlaybackDueWake> m_playbackDueWake;
    bool m_playbackTailAdvanceMovedFrame = false;   // finishPresentedFrame's tail timerFrameEvent reached a new frame
    bool m_playbackDueWakeHiRes = false;            // the wake ran on a high-resolution timer this Play (summary line)
    double m_playbackDueWakeDueAtMs = 0.0;      // stage-time ms the armed wake is due
    int m_playbackDueWakeRearmsThisPresent = 0;         // bounded: reset every present, capped at kPlaybackDueWakeMaxRearms
    // r5 adversary pass 8 A2: the per-Play counters are unsigned 64-bit (a signed int overflowed, UB, after 2^31 events of a
    // looping Play that never resets)
    quint64 m_playbackDueWakeArmed = 0;
    quint64 m_playbackDueWakeFired = 0;
    quint64 m_playbackDueWakeAdvanced = 0;
    quint64 m_playbackDueWakeRearmed = 0;
    quint64 m_playbackDueWakeBusyDeferred = 0;
    quint64 m_playbackDueWakeUnpresentedDeferred = 0;   // r2 A1: every-frame wake held until the requested frame presented
    quint64 m_playbackDueWakePostUnsplit = 0;           // r5 pass 9 A1: native deliveries taken before the post-return stamp
    quint64 m_playbackDueWakePostRefusedBase = 0;       // r7 passes 13-15 A1: the wake's cumulative counters at this Play's reset
    quint64 m_playbackDueWakePostFailedBase = 0;
    quint64 m_playbackDueWakePostRescuedBase = 0;
    bool m_playbackDueWakePostBaselineSettled = true;   // r8 pass 17 A1: the reset's settlePostCounters() answered in time
    long long m_playbackDueWakePresentedFrame = -1;     // r2 pass 4 A1: the frame whose present last ENDED (presentPlaybackPreparedFrame)
    QString m_playbackDueWakeDelivery = QStringLiteral( "none" );   // r2: native-msg | notifier | qtimer, "+"-joined if arms differed
    bool m_playbackDueWakeMechanismSeen = false;                    // r2 pass 5 A1: an arm of this Play recorded its mechanism
    // r4 (Dot B1): bounded per Play (PlaybackDueWakeSamples.h), released at the Play-start reset
    PlaybackDueWakeSamples m_playbackDueWakeLatenessMs;
    // r6 (adversary pass 10 A2): the split at the post as BOUNDS (playbackDueWakeSplitBounds), native-message deliveries only:
    // the post lies between the wait thread's first stamp and PostMessageW's return stamp, so no point split is claimed
    PlaybackDueWakeSamples m_playbackDueWakeDueToPostLoMs;       // first stamp - due time
    PlaybackDueWakeSamples m_playbackDueWakeDueToPostHiMs;       // return stamp - due time
    PlaybackDueWakeSamples m_playbackDueWakePostToReceiveLoMs;   // GUI-thread receive time - return stamp
    PlaybackDueWakeSamples m_playbackDueWakePostToReceiveHiMs;   // GUI-thread receive time - first stamp
    PlaybackDueWakeSamples m_playbackDueWakePostCallMs;          // return stamp - first stamp (the attribution uncertainty)
    // HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1 (measurement): each fired wake's post classified by what the GUI thread
    // was doing at the return stamp (PlaybackDueWake::guiStateAt, playbackDueWakeClassifyPost), bounded per Play
    quint64 m_playbackDueWakePostAsleep = 0;          // in the dispatcher's wait or the smoke runner's sleep
    quint64 m_playbackDueWakePostRunnerSleep = 0;     // ...of which the smoke runner's sleep
    quint64 m_playbackDueWakePostAwake = 0;           // running (occupancy)
    quint64 m_playbackDueWakePostStateUnknown = 0;
    quint64 m_playbackDueWakeReentrantDeferred = 0;   // a delivery inside a present / advance scope, not advanced
    PlaybackDueWakeSamples m_playbackDueWakePostToAwakeMs;     // asleep cases: left the sleep - post
    PlaybackDueWakeSamples m_playbackDueWakeAwakeToReceiveMs;  // receive - max( post, left the sleep )
    // HFR-NATIVE-60FPS-FULLRES-1 r24 (adversary A1 on 9b900412): whole frames a conformed drop-frame tick held back
    // (playback_frame_range::conformDropFrameDelta), repaid one presented frame per later tick. Cleared with the pace guard.
    double m_conformDropDebtFrames = 0.0;
    playback_present_trace::Recorder m_playbackPresentTrace;   // PLAYBACK-STARTUP-CATCHUP-BURST-1 r7, opt-in
    // PLAYBACK-FPS-METER-MONOTONIC-CLOCK-1 r7 (sol r6 on 9f3f5ebd): the source frames the last playbackHandling() call
    // applied (its grant; 0 when it held). Cleared on entry, set on each grant path; the present trace reads it.
    double m_playbackTickAppliedFrames = 0.0;
    // PLAYBACK-BACHELOR-PRESENT-JITTER-1: per-present slip accounting and timeline-path reconciliation for the
    // smoke session (playback_smoke.slip_summary); fed only while m_playbackSmokeActive.
    playback_slip::SlipHistogram m_playbackSlipHistogram;
    // HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 K1: the texture-present split per path
    // (playback_smoke.texture_present_split); fed and reset exactly like m_playbackSlipHistogram.
    playback_texture_split::Aggregator m_playbackTextureSplit;
    // PLAYBACK-CUDA-BLUR-UPLOAD-STALL-CODE-1: the session's slowest steady blur upload, and the present on hand's own.
    playback_blur_split::Slowest m_playbackBlurUploadSplit;
    playback_blur_split::Sample m_lastPresentBlurUpload;
    // Notes the blur upload of the setup that m_playbackSlipHistogram was given last, when that was a steady one.
    void noteSteadyBlurUpload( playback_blur_split::Sample sample, int displayFrame );
    // Notes the one the GPU window just made on its AMaZE or RGB16 route, whose setups m_playbackSlipHistogram is never given.
    void noteWindowBlurUpload( playback_blur_split::Sampling sampling, int displayFrame );
    // PLAYBACK-PRESENT-TAIL-TIMING-1: the GpuDisplayWindow recon present tail of the frame presentPlaybackPreparedFrame
    // is presenting (reset at its entry); notePlaybackSmokePresentedFrame reads it for that same frame.
    GpuPresentTailTiming m_lastPresentTailTiming;
    bool m_lastPresentTailTimingKnown = false;
    // PLAYBACK-SUMMARY-SELF-DESCRIBING-1 r4: that same frame was taken by a GPU present call (never an RGB8 image the CPU graded); not yet drawn.
    bool m_lastFramePresentedByGpu = false;
    // PLAYBACK-STARTUP-WAIT-PREWARM-1: where the Play -> first-present wait goes (playback_smoke.startup_split);
    // fed only while m_playbackSmokeActive, reset at every smoke session start.
    playback_startup_split::StartupSplit m_playbackStartupSplit;
    // PLAYBACK-DECODE-RENDER-OVERLAP-1: the last drawFrame() request was on the CUDA texture route (play, texture
    // present requested and admitted, scale 1), where the playback lookahead is on by default
    // (playback_overlap::effectiveLookaheadFrames). The counters feed playback_smoke.overlap_summary.
    bool m_playbackLookaheadTextureRouteAdmitted = false;
    uint64_t m_playbackLookaheadRequestsIssued = 0;
    uint64_t m_playbackLookaheadCoveredRequests = 0;
    int playbackRenderLookaheadFrames() const;
    int currentPlaybackAdvanceTarget();
    bool renderThreadBusyForPlaybackAdvance( int activePlaybackTarget );
    bool conformTargetPresentOutstanding( double position );       // r2: the tick's corrected start
    bool conformAcceptedTargetPresentPending( double position );   // r2: the tick's corrected start
    bool conformDisplayedFramePaintPending();
    long long conformDisplayedPlaybackFrame();
    // EVERY-FRAME-PREP-PENDING-OVERWRITE-1: the three-surface paint check conformDisplayedFramePaintPending and the every-frame
    // holds share, each with its own bounded wait and escape counter.
    bool displayedPlaybackSerialSubmittedUnpainted();
    bool everyFrameDisplayedPaintPending( bool *boundExpired );
    bool everyFramePrepCpuPresentProbeSourceLocked( PlaybackPrepResult &result, bool cpuPixmapRoute, QImage *probeSource );
    static void everyFramePrepStoreCpuPresentProbeLocked( PlaybackPrepResult &result, QPixmap &&probe );
    static QImage playbackPrepPreparedSourceImage( const PlaybackPrepResult &result, bool *ownsData );
    bool everyFramePrepAdvanceHeld();
    void postEveryFramePresentRetry();
    void postEveryFramePresentRetryIfQueued();
    bool everyFramePrepQueueOwesPresent();
    bool renderThreadIdleNoWait( int activePlaybackTarget, uint64_t *epochOut );
    bool clearStaleStillDrawingIfIdle( int activePlaybackTarget, uint64_t epoch );
    bool waitForResizeStillDrawing( const QString &site );
    bool m_automationPacingIsolated = false;
    // ENFORCE-4: the autoplay hook's verdict is a fail-closed LATCH (PlaybackFrameRange.h): armed failing (14) when the hook
    // is installed, cleared only by consumption (Reached). Closing the app before the poll resolves exits 14, never 0.
    // r2 (fable H6): the autoplay hook's verdict (0 = consumed the window, 14 = refused / ended early / timed out),
    // returned by main() as the process exit code even when MLVAPP_AUTOPLAY_EXIT is not set.
    playback_frame_range::AutomationVerdictLatch m_automationVerdict;
    // Contact-sheet capture-during-playback (CUDA-PLAYBACK-CONTACT-SHEET-1 r1b): an un-timed
    // SECOND playback pass, run after the measured interval closes and playback_smoke telemetry
    // has finished, so every grab below is of a genuinely presented playback frame -- never a
    // paused/seeked one. Independent of m_playbackSmokeActive/m_playbackSmokePresentedFrames on
    // purpose: this must keep working (and keep counting) even though the measured-interval
    // telemetry session it runs after is already closed. See noteContactSheetPresentedFrame().
    bool m_contactSheetCaptureActive = false;
    // CUDA-PLAYBACK-CONTACT-SHEET-2 (HARDENING, default-off): true only while a
    // --contact-sheet-dir/--contact-sheet-frames capture pass is actually running for this
    // process. finishPresentedFrame() gates its noteContactSheetPresentedFrame() call on this
    // member directly, so a smoke run with the options off never even makes that call on the
    // measured-frame hot path (m_contactSheetCaptureActive alone would still cost a call +
    // early-return on every presented frame). Never true outside runGuiPlaybackSmoke's own
    // contact-sheet block.
    bool m_contactSheetOptionsPresent = false;
    // CONTACT-SHEET-PLAYBACK-PARITY-1: the in-pass capture's targets are times since the measured
    // Play started (m_contactSheetCaptureClock, started with the measured playbackClock). The hook
    // only reads the presented framebuffer back (timed) and parks the image + sidecar here; the
    // PNG encode and every file write happen after the measured Play has stopped.
    struct ContactSheetPendingGrab
    {
        QImage image;
        QJsonObject sidecar;
        double grabMs = 0.0;
        qint64 grabElapsedMs = 0;
    };
    QElapsedTimer m_contactSheetCaptureClock;
    QVector<qint64> m_contactSheetCaptureTargetMs;
    // VENUE-LEG-AGXOFF-UNPACED-HEADROOM-1 r2: an unpaced measured Play keys its targets to source frames consumed
    // (contactSheetInPassTargetDue), so a run that outpaces the wall-clock centres still takes them before it stops.
    QVector<qint64> m_contactSheetCaptureTargetSourceFrames;
    bool m_contactSheetCaptureUnpaced = false;
    QVector<ContactSheetPendingGrab> m_contactSheetPendingGrabs;
    int m_contactSheetCaptureNextTargetIndex = 0;
    int m_contactSheetCaptureStartFrame = 0;
    double m_contactSheetCaptureFps = 0.0;
    QString m_contactSheetCaptureError;
    // PLAYBACK-STARTUP-WAIT-PREWARM-1 (opt-in, MLVAPP_SMOKE_FIRST_PRESENT_CAPTURE=1, needs --contact-sheet-dir): the paused
    // start frame grabbed untimed before the measured Play, and the measured Play's first present grabbed right after it
    // is swapped (noteContactSheetPresentedFrame); written as identity-* beside the contact sheet after the Play stops.
    bool m_identityFirstPresentArmed = false;
    QImage m_identityPrePlayImage;
    QImage m_identityFirstPresentImage;
    int m_identityPrePlayFrame = -1;
    int m_identityFirstPresentFrame = -1;
    QString m_identityPrePlayReason;
    QString m_identityFirstPresentReason;
    uint64_t m_dualIsoWarmupTelemetryPresentationGeneration = 0;
    int m_dualIsoWarmupTelemetryPresentedFrames = 0;
    uint64_t m_playbackSmokeStartRequestSerial = 0;
    uint64_t m_playbackSmokeStartDecodeRequestsIssued = 0;
    uint64_t m_playbackSmokeStartPrepStaleDrops = 0;
    uint64_t m_playbackSmokeStartPrepGenerationDrops = 0;
    uint64_t m_playbackSmokeStartPresentNothingDrops = 0;
    uint64_t m_playbackSmokeStartPrepReplacedBefore = 0;
    uint64_t m_playbackSmokeStartPrepBorrowedRgb16Mutated = 0;
    uint64_t m_playbackSmokeStartPrepReplacedAfter = 0;
    uint64_t m_playbackSmokeStartScopeUpdates = 0;
    uint64_t m_playbackSmokeStartScopeSkips = 0;
    uint64_t m_playbackSmokeStartAudioSyncRequests = 0;
    uint64_t m_playbackSmokeStartAudioSyncApplied = 0;
    uint64_t m_playbackSmokeStartAudioSyncSkipped = 0;
    uint64_t m_playbackSmokeStartAvSyncChecks = 0;           // PLAYBACK-AV-SYNC-CONTINUOUS-1
    uint64_t m_playbackSmokeStartAvSyncCatchUps = 0;
    double m_playbackSmokeStartAvSyncCatchUpFrames = 0.0;
    uint64_t m_playbackSmokeStartAvSyncAudioResyncs = 0;
    uint64_t m_playbackSmokeStartAvSyncSuppressed = 0;
    double m_playbackSmokeStartTime = 0.0;
    mlv_stage_timing_sample_t m_playbackSmokeStartSample = {};   // the same clock read, with the counter itself
    double m_playbackSmokeLastPresentedTime = 0.0;
    double m_playbackSmokeFirstPresentMs = 0.0;
    int m_playbackSmokeFirstPresentTimelineDeltaAbs = 0; // slider travel from Play, sampled at the first present
    int m_playbackSmokeStartupSkippedFrames = 0;         // timeline frames jumped past in the first 2 s after Play
    double m_playbackSmokePresentedIntervalSumMs = 0.0;
    double m_playbackSmokePresentedIntervalMaxMs = 0.0;
    // PLAYBACK-CUDA-HONOUR-SCALE-1 r2: present-gap attribution (present_gap_summary).
    qint64 m_playbackSmokePresentedIntervalMaxFrame = -1;
    int m_playbackSmokePresentIntervalOverBudget[4] = { 0, 0, 0, 0 };
    uint64_t m_playbackSmokeStartGpuSetClipCount = 0;
    uint64_t m_playbackSmokeStartGpuSetLutsCount = 0;
    // HFR-NATIVE-M16-1457-GUI-TEXTURE-PRESENT-OFFLOAD-1 r7: deferred-release baselines (playback_smoke.recon_release).
    uint64_t m_playbackSmokeStartReconReleaseDeferred = 0;
    uint64_t m_playbackSmokeStartReconReleaseSync = 0;
    uint64_t m_playbackSmokeStartReconReleaseDrained = 0;
    quint64 m_playbackSmokeStartPresentTextureReallocs = 0;
    double m_playbackSmokeRenderTotalSumMs = 0.0;
    double m_playbackSmokeRenderTotalMaxMs = 0.0;
    double m_playbackSmokeRenderWorkSumMs = 0.0;
    double m_playbackSmokeQueueWaitSumMs = 0.0;
    double m_playbackSmokePresentUiSignalLatencySumMs = 0.0;
    // CPU-S1-GUI-HOP-SLEEP-AND-PRESENT-1 (Gate 0): uiLat sampled from each present's OWN window
    // (displayStart - frameReadyEmitStageTime), and how many presents a later drawFrameReady had
    // overwritten m_lastDrawFrameReadyQueueMs for (the legacy sum reads that member).
    double m_playbackSmokePresentUiSignalLatencyOwnWindowSumMs = 0.0;
    uint64_t m_playbackSmokePresentUiSignalLatencyOwnWindowFrames = 0;
    uint64_t m_playbackSmokePresentUiSignalLatencyOverwrittenFrames = 0;
    // CPU-S1-GUI-HOP-SLEEP-AND-PRESENT-1: the measured gui-smoke loop's bounded event waits.
    uint64_t m_playbackSmokeRunnerEventWaits = 0;
    uint64_t m_playbackSmokeRunnerEventWaitTimeouts = 0;
    uint64_t m_playbackSmokeRunnerEventWaitOverruns = 0;
    // r2 fix iteration 1 (adversary A1 on 9f2a3316): the measured wait still dispatching (null outside one). It is
    // counted once, by whichever comes first: its own return or the session's finish (which can run inside it).
    struct SmokeEventWaitInFlight
    {
        QElapsedTimer clock;          // started BEFORE the bound is armed
        const QTimer *bound = nullptr;
        int maxMs = 0;
        uint64_t session = 0;         // 0 = no active session when the wait began: never counted
        bool counted = false;         // fix iteration 2 (adversary A1 on fdb754e3): closed for its session ...
        qint64 countedAtNs = 0;       // ... at this point on clock (the finish's, if the session ended inside it)
    };
    SmokeEventWaitInFlight *m_smokeEventWaitInFlight = nullptr;
    // GUI-SMOKE-PACED-STOP-STARVATION-1: the session the measured loop armed the paced required-frame hold for (0 = disarmed),
    // and the measured loop's dispatch calls by site (playback_smoke.measured_dispatch). The call in flight is a member so the
    // hold and the finish, which can both run inside a dispatch, read which call it is and how long it has run.
    uint64_t m_pacedMeasuredHoldSession = 0;
    enum MeasuredDispatchSite { MeasuredDispatchNone = 0, MeasuredDispatchLoopTop = 1, MeasuredDispatchEventWait = 2 };
    struct MeasuredDispatchInFlight
    {
        int site = MeasuredDispatchNone;   // None outside a dispatch, or outside the open session's measured loop
        double startS = 0.0;               // mlv_stage_timing_now() at the call's start
    };
    MeasuredDispatchInFlight m_measuredDispatchInFlight;
    uint64_t m_measuredDispatchLoopSession = 0;            // the session whose measured loop is running (0 = none)
    double m_measuredDispatchLoopStartS = 0.0;
    uint64_t m_measuredDispatchCalls[3] = { 0, 0, 0 };     // by MeasuredDispatchSite
    double m_measuredDispatchMaxMs[3] = { 0.0, 0.0, 0.0 };
    int64_t m_measuredDispatchConsumedAtLoopExit = -1;     // -1 = the session's measured loop has not exited
    bool m_pacedHoldArmedSeen = false;
    bool m_pacedHoldEngaged = false;
    int m_pacedHoldSiteAtEngage = MeasuredDispatchNone;
    double m_pacedHoldInFlightMsAtEngage = 0.0;
    double m_pacedHoldEngagedS = 0.0;
    double m_pacedHoldReleasedS = 0.0;                     // 0 = not released before the finish
    uint64_t m_pacedHoldTicks = 0;
    double m_playbackSmokePresentDrawPresentSumMs = 0.0;
    double m_playbackSmokePresentOverlaysScopesSumMs = 0.0;
    double m_playbackSmokePresentRenderSlotReleaseSumMs = 0.0;
    double m_playbackSmokePresentPacingSumMs = 0.0;
    double m_playbackSmokeLlrawprocSumMs = 0.0;
    double m_playbackSmokeProcessed8SumMs = 0.0;
    // PROCESSED8-MS-TELEMETRY-STUCK-1: presented frames whose render ran the
    // processed8 / processed16 stage; the divisors of the processed8/16 averages.
    int m_playbackSmokeProcessed8MeasuredFrames = 0;
    int m_playbackSmokeProcessed16MeasuredFrames = 0;
    double m_playbackSmokeProcessed8CacheStoreSumMs = 0.0;
    double m_playbackSmokeRawUint16SumMs = 0.0;
    double m_playbackSmokeRawUint16DecompressSumMs = 0.0;
    double m_playbackSmokeRawUint16UnpackSumMs = 0.0;
    double m_playbackSmokeLlrawprocTotalSumMs = 0.0;
    double m_playbackSmokeLlrawprocDualIsoSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20TotalSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20PatternSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20NoiseSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20ScratchSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20Convert20SumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MatchSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20InterpSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20FullresSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixCurveSelectSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixCurveBuildSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixCurveFloatSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixEvLutSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixHalfresSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixHalfresAvx2BulkSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixHalfresScalarTailSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaCopySumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaFullresSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHorizProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaVertProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaCenterProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaCenterGatherProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaCenterArithmeticProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaCenterStoreProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaCenterStoreRLookupProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaCenterStoreBLookupProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaCenterAverageProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaCenterNonAverageProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaCenterNonAverageChooseTrueProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaCenterNonAverageChooseFalseProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterGatherProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterArithmeticProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterStoreProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterStoreRProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterStoreBProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterStoreRLookupProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterStoreBLookupProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterAverageProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterNonAverageProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterNonAverageChooseTrueProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterNonAverageChooseFalseProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixChromaHalfresCenterNonAverageWriteBothProbeSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixAliasMapSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20MixOverexposedSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20FinalBlendSumMs = 0.0;
    double m_playbackSmokeDualIsoFull20Convert16SumMs = 0.0;
    double m_playbackSmokeDualIsoFull20OtherSumMs = 0.0;
    double m_playbackSmokeLlrawprocChromaSmoothSumMs = 0.0;
    double m_playbackSmokeLlrawprocOtherSumMs = 0.0;
    double m_playbackSmokeDebayeredFrameSumMs = 0.0;
    double m_playbackSmokeDebayerExclusiveSumMs = 0.0;
    double m_playbackSmokeDebayerWbPrepareSumMs = 0.0;
    double m_playbackSmokeDebayerCaSumMs = 0.0;
    double m_playbackSmokeDebayerKernelSumMs = 0.0;
    double m_playbackSmokeDebayerWbUndoSumMs = 0.0;
    double m_playbackSmokeDebayerPipelineOtherSumMs = 0.0;
    double m_playbackSmokeProcessingSumMs = 0.0;
    double m_playbackSmokeProcessingSetupSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsPrepSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsResizeSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsCopySumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsFilterSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsFilterHalfresDownsampleSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsFilterHalfresRbfSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsFilterHalfresUpsampleSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsFilterQuarterresDownsampleSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsFilterQuarterresRbfSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsFilterQuarterresUpsampleSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfTotalSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfBoundarySumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfRangeTableSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfLeftSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfRightSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfHorizontalAverageSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfVerticalDownSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfVerticalUpFirstLineSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfVerticalUpBodySumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfVerticalUpBodyDiffSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfVerticalUpBodyStoreSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfVerticalUpBodyStoreFactorSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfVerticalUpBodyStoreColorSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfVerticalUpBodyStoreColorSrcSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfVerticalUpBodyStoreColorPrevSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfVerticalUpBodyStoreColorAssignSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfVerticalUpSumMs = 0.0;
    double m_playbackSmokeProcessingShadowsHighlightsRbfOutputSumMs = 0.0;
    double m_playbackSmokeProcessingHighestGreenSumMs = 0.0;
    double m_playbackSmokeProcessingCoreSumMs = 0.0;
    double m_playbackSmokeProcessingCoreLevelsSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorGradientSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeVignetteSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeCreativeSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeCreativeShadowsSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeCreativeContrastSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeWbSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeWbMatrixSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeWbMatrixRSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeWbMatrixGSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeWbMatrixBSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeWbGradientMatrixSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeWbExposureSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeWbGamutSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorMainPreludeWbReconSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamMainSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamGradientSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamWbSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamWbMatrixSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamWbGamutSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamWbDesatSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxClipSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxClipNegRCountSum = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxClipNegGCountSum = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxClipNegBCountSum = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxMatrixSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxMatrixRSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxMatrixGSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxMatrixBSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxMatrixRHiCountSum = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxMatrixGHiCountSum = 0.0;
    double m_playbackSmokeProcessingCoreColorCamAgxMatrixBHiCountSum = 0.0;
    double m_playbackSmokeProcessingCoreColorGammaSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorGammaMainSumMs = 0.0;
    double m_playbackSmokeProcessingCoreColorGammaGradientSumMs = 0.0;
    double m_playbackSmokeProcessingCoreCreativeSumMs = 0.0;
    double m_playbackSmokeProcessingCoreCreativeHueVsSumMs = 0.0;
    double m_playbackSmokeProcessingCoreCreativeVibranceSumMs = 0.0;
    double m_playbackSmokeProcessingCoreCreativeSaturationSumMs = 0.0;
    double m_playbackSmokeProcessingCoreCreativeToningSumMs = 0.0;
    double m_playbackSmokeProcessingCoreCreativeCurveSumMs = 0.0;
    double m_playbackSmokeProcessingCoreCreativeGradationSumMs = 0.0;
    double m_playbackSmokeProcessingCoreCreativeAgxInverseSumMs = 0.0;
    double m_playbackSmokeProcessingCoreOutputSumMs = 0.0;
    double m_playbackSmokeProcessingCoreOtherSumMs = 0.0;
    double m_playbackSmokeProcessingChromaSumMs = 0.0;
    double m_playbackSmokeProcessingSharpenSumMs = 0.0;
    double m_playbackSmokeProcessingGrainSumMs = 0.0;
    double m_playbackSmokeProcessingDirect8MatrixSumMs = 0.0;
    double m_playbackSmokeProcessingDirect8GammaSumMs = 0.0;
    double m_playbackSmokeProcessingDirect8CurvesSumMs = 0.0;
    double m_playbackSmokeProcessed16SumMs = 0.0;
    double m_playbackSmokeProcessed16For8BitSumMs = 0.0;
    double m_playbackSmokeProcessed16To8BitSumMs = 0.0;
    double m_playbackSmokeProcessed16CacheStoreSumMs = 0.0;
    double m_playbackSmokeProcessed16SetupSumMs = 0.0;
    double m_playbackSmokeProcessed16CoreMathSumMs = 0.0;
    double m_playbackSmokeProcessed16LocalToneSumMs = 0.0;
    double m_playbackSmokeProcessed16ThreadingOverheadSumMs = 0.0;
    double m_playbackSmokeProcessed8SetupSumMs = 0.0;
    double m_playbackSmokeProcessed8CoreMathSumMs = 0.0;
    double m_playbackSmokeProcessed8LocalToneSumMs = 0.0;
    double m_playbackSmokeProcessed8ThreadingOverheadSumMs = 0.0;
    double m_playbackSmokePlaybackScaleSumMs = 0.0;
    double m_playbackSmokeDrawImageSumMs = 0.0;
    double m_playbackSmokeDrawPresentSumMs = 0.0;
    double m_playbackSmokeDrawAdvanceSumMs = 0.0;
    double m_playbackSmokeDrawScopesSumMs = 0.0;
    double m_playbackSmokeDrawTotalSumMs = 0.0;
    double m_playbackSmokeDrawTotalMaxMs = 0.0;
    double m_playbackSmokePrepPreEnqueueSumMs = 0.0;
    double m_playbackSmokePrepWorkerQueueSumMs = 0.0;
    double m_playbackSmokePrepWorkerBuildSumMs = 0.0;
    // CPU-PLAYBACK-PREP-WORKER-BUILD-1: per-span sums of the prep worker's build
    // (playback_smoke.prep_summary).
    struct PlaybackSmokePrepSpanTotals
    {
        double allocMs = 0.0;
        double reduceMs = 0.0;
        double shExpandMs = 0.0;
        double pointwiseMs = 0.0;
        double chromaMs = 0.0;
        double sharpenMs = 0.0;
        double medianMs = 0.0;
        double rgb16to8Ms = 0.0;
        double downscaleMs = 0.0;
        double postMs = 0.0;
        double spanBuildMs = 0.0;
        quint64 cpuRouteFrames = 0;
        quint64 fused8Frames = 0;
        quint64 reducedFrames = 0;
        qint64 stageMaskLast = -1;
        int reducedFactorLast = 0;
        QString refusalLast;
        QString downscaleBranchLast;
        QMap<QString, quint64> refusalCounts;
        QMap<QString, quint64> downscaleBranchCounts;
        // CPU-LOOKASSIST-PLAYBACK-COST-1: the pointwise fast path (empty refusal = it ran).
        quint64 pointwiseFastFrames = 0;
        double pointwiseOmpThreadsSum = 0.0;
        int pointwiseOmpThreadsLast = 0;
        QString pointwiseFastRefusalLast;
        QMap<QString, quint64> pointwiseFastRefusalCounts;
        // CPU-S2-WINDOWED-GUI-PRESENT-TELEMETRY-1: the GUI-thread prep-present regions
        // (playback_prep_region_*_ms), CPU-route frames only.
        double regionSetupMs = 0.0;
        double regionImageMs = 0.0;
        double regionPresentMs = 0.0;
        double regionFinishMs = 0.0;
        double regionTotalMs = 0.0;
        double regionUnattributedMs = 0.0;
        // CPU-S1-RECON-UNDER-LOOK-PACE-LEVER-1 (Part B): region_image's QPixmap::fromImage and
        // GpuDisplayViewport::presentImage calls.
        double regionImageFromImageMs = 0.0;
        double regionImageViewportMs = 0.0;
        // CPU-S1-PACE-NEXT-LEVER-1: drawFrameReady's hand-off (ownership block through the
        // pending-task store) and region_image's remaining calls, CPU-route frames only.
        double handoffMs = 0.0;
        quint64 handoffBorrowedRgb16Frames = 0;
        quint64 handoffOwnedRgb16Bytes = 0;
        double regionImageMagentaMs = 0.0;
        double regionImageHashMs = 0.0;
        double regionImageSetPixmapMs = 0.0;
        double regionImageReleaseMs = 0.0;
    };
    PlaybackSmokePrepSpanTotals m_playbackSmokePrepSpans;
    // CPU-S1-RECON-UNDER-LOOK-PACE-LEVER-1 (Part A): the recon worker's sub-spans on presented frames.
    recon_worker_split::Totals m_playbackSmokeReconWorkerSplit;
    // CPU-S2-WINDOWED-GUI-PRESENT-TELEMETRY-1: GUI-thread wall time from one prep present's exit to
    // the next prep result's entry, less the event loop's blocked (idle) time in between, and less
    // the preview viewport paint inside it for "other busy" (playback_smoke.gui_present_summary).
    struct GuiPresentGapTotals
    {
        quint64 gaps = 0;
        double gapSumMs = 0.0;
        double gapMaxMs = 0.0;
        double idleSumMs = 0.0;
        double runnerSleepSumMs = 0.0;
        double busySumMs = 0.0;
        double busyMaxMs = 0.0;
        double otherBusySumMs = 0.0;
        double otherBusyMaxMs = 0.0;
        // CPU-S1-PACE-POST-785-LEVER-1 (FREEZE attribution; salvaged by CPU-S1-PRESENT-INTERVAL-BOUND-1): the gap
        // that set busyMaxMs -- its start in ms since the measured Play start, and the frame whose present opened it.
        double busyMaxAtMs = -1.0;
        long long busyMaxFrame = -1;
    };
    GuiPresentGapTotals m_guiPresentGaps;
    long long m_guiPresentGapFrame = -1;
    double m_guiPresentGapStartSinceSmokeMs = -1.0;
    // CPU-S1-PACE-POST-785-LEVER-1 r2 fix iteration 1 (adversary A1 on 482616a5): the gap clock IS the smoke clock
    // (mlv_stage_timing_now, the clock m_playbackSmokeStartTime is read on), so a gap's opening instant is placed
    // against the measured Play start with no second clock and no second baseline read. Same interface as the
    // QElapsedTimer it replaces (start / nsecsElapsed); only differences between two reads are durations.
    struct GuiPresentGapClock
    {
        void start( void ) {}
        qint64 nsecsElapsed( void ) const;   // mlv_stage_timing_now() in ns (MainWindow.cpp)
    };
    GuiPresentGapClock m_guiPresentGapClock;
    qint64 m_guiPresentGapStartNs = -1;
    gui_present_gap::IdleWaits m_guiPresentGapIdle;
    qint64 m_guiPresentGapRunnerSleepNs = 0;
    double m_guiPresentGapPaintStartMs = 0.0;
    bool m_guiPresentIdleProbeConnected = false;
    // CPU-S1-RECON-UNDER-LOOK-PACE-LEVER-1 (Part B): other busy split by GUI handler (GuiPresentGapIdle.h).
    // The serial names the open gap (0 = none), so a span counts only inside one gap.
    quint64 m_guiPresentGapSerial = 0;
    gui_present_gap::OtherBusySpans m_guiOtherBusySpans;
    gui_present_gap::SpanClock guiOtherBusySpanClock( void ) const;
    class GuiOtherBusyScope
    {
    public:
        GuiOtherBusyScope( MainWindow *window, gui_present_gap::OtherBusySpan span );
        ~GuiOtherBusyScope();
        GuiOtherBusyScope( const GuiOtherBusyScope & ) = delete;
        GuiOtherBusyScope &operator=( const GuiOtherBusyScope & ) = delete;
    private:
        MainWindow *m_window;
        gui_present_gap::OtherBusySpan m_span;
    };
    // HFR-NATIVE-M16-1457-FULLSCREEN-S1S2-PRESENT-GAP-1: the due wake is now a SENT message, which a nested non-Qt PeekMessage
    // (a driver, a modal helper) also dispatches. Across a present (drawFrameReady -> presentPlaybackPreparedFrame ->
    // finishPresentedFrame -> armPlaybackDueWake) and an advance (timerFrameEvent) a wake does not advance: it is counted
    // (reentrant_deferred) and the arm that follows re-arms it; when no arm followed, the outermost scope's end re-arms.
    class PlaybackDueWakeDeferScope
    {
    public:
        explicit PlaybackDueWakeDeferScope( MainWindow *window );
        ~PlaybackDueWakeDeferScope();
        PlaybackDueWakeDeferScope( const PlaybackDueWakeDeferScope & ) = delete;
        PlaybackDueWakeDeferScope &operator=( const PlaybackDueWakeDeferScope & ) = delete;
    private:
        MainWindow *m_window;
    };
    int m_playbackDueWakeDeferDepth = 0;
    bool m_playbackDueWakeDeferredSinceArm = false;   // a deferred wake that no arm has replaced yet
    // CPU-S1-PRESENT-INTERVAL-BOUND-1: the GUI hop on the CPU route's serial loop, split by the GUI
    // work inside it (GuiHopWaitSplit.h; playback_smoke.critical_hop_summary). Fed only while a
    // playback smoke session is active.
    gui_hop_wait::Recorder m_guiHopWait;
    gui_hop_wait::Accumulator m_guiHopFrameReadyWait;
    gui_hop_wait::Accumulator m_guiHopPrepResultWait;
    gui_hop_wait::MeanMs m_guiHopEmitToRequestIssue;
    // drawFrame's stamp at a request's hand-off to the render thread, and how many it stamped (smoke only).
    double m_guiHopLastRequestIssueStageTime = 0.0;
    uint64_t m_guiHopRequestIssues = 0;
    double m_playbackSmokePrepWorkerTotalSumMs = 0.0;
    double m_playbackSmokePrepResultQueueSumMs = 0.0;
    double m_playbackSmokePrepTotalBeforeFinishSumMs = 0.0;
    int m_playbackSmokePrepInlinePresentFrames = 0;
    int m_playbackSmokeProcessed8DirectPathFrames = 0;
    int m_playbackSmokeBorrowedPreparedRgb8Frames = 0;
    int m_playbackSmokeOwnedPreparedRgb8Frames = 0;
    int m_playbackSmokeMovedPreparedRgb8Frames = 0;
    int m_playbackSmokeQImagePreparedRgb8Frames = 0;
    uint64_t m_playbackSmokeBorrowedPreparedRgb8Bytes = 0;
    uint64_t m_playbackSmokeOwnedPreparedRgb8Bytes = 0;
    uint64_t m_playbackSmokeMovedPreparedRgb8Bytes = 0;
    uint64_t m_playbackSmokeQImagePreparedRgb8Bytes = 0;
    int m_playbackSmokeDualIsoFull20ValidFrames = 0;
    int m_playbackSmokeDualIsoFull20LastInterpMethod = -1;
    int m_playbackSmokeDualIsoFull20LastMixChromaProbeMode = -1;
    int m_playbackSmokeDualIsoFull20LastMixHalfresProbeMode = -1;
    int m_playbackSmokeDualIsoFull20LastThreads = 0;
    bool m_playbackSmokeDualIsoFull20LastAliasMap = false;
    bool m_playbackSmokeDualIsoFull20LastFullres = false;
    int m_playbackSmokeLastDebayerEngineMode = -1;
    int m_playbackSmokeDebayerBasicU16Avx2AvailableFrames = 0;
    int m_playbackSmokeDebayerBasicU16Avx2UsedFrames = 0;
    /* CPU-S1-DUALISO-MIX-CHROMA-LEVER-2: full20 frames whose matched-source
     * 2x2 smooth ran the AVX2 kernel. */
    int m_playbackSmokeDualIsoMixChromaAvx2UsedFrames = 0;
    int m_playbackSmokeProcessed8CacheHits = 0;
    int m_playbackSmokeCpuDualIsoReducedReconFrames = 0;
    int m_playbackSmokeCpuDualIsoFullReconFrames = 0;
    int m_playbackSmokeCpuDualIsoReconScaleLast = 0;
    QString m_playbackSmokeCpuDualIsoReconFallbackReasonLast;
    double m_playbackSmokeCpuDualIsoReconFullResFixesSumMs = 0.0;
    double m_playbackSmokeCpuDualIsoReconDownsampleSumMs = 0.0;
    quint64 m_playbackSmokeReducedIsoNotchFramesAtBegin = 0;
    quint64 m_playbackSmokeReducedIsoNotchMicrosAtBegin = 0;
    int m_playbackSmokeDebayered16ReconConsumedFrames = 0;
    int m_playbackSmokeDebayered16OwnReconFrames = 0;
    QString m_playbackSmokeDebayered16ReconFallbackReasonLast;
    double m_playbackSmokeDebayered16WorkerLlrawprocSumMs = 0.0;
    double m_playbackSmokeDebayered16RenderLlrawprocSumMs = 0.0;
    /* r2: presented debayered-16 frames by outcome name, and the render
     * thread's all-attempts counters at session begin. */
    QMap<QString, int> m_playbackSmokeDebayered16OutcomeFrames;
    /* CPU-DEBAYERED16-HONOUR-SCALE-1: presented debayered-16 frames debayered from
     * the reduced recon, and each frame's request admission by name. */
    int m_playbackSmokeDebayered16ReducedConsumedFrames = 0;
    QString m_playbackSmokeDebayered16HonourScaleRefusalLast;
    QMap<QString, quint64> m_playbackSmokeDebayered16HonourScaleRefusalCounts;
    std::array<uint64_t, static_cast<size_t>( Debayered16ReconRefusal::Count )>
        m_playbackSmokeDebayered16AttemptsAtBegin{};
    int m_playbackSmokeProcessed8PrefetchHits = 0;
    int m_playbackSmokeRawPrefetchHits = 0;
    int m_playbackSmokeGpuStatusCpuFrames = 0;
    int m_playbackSmokeGpuStatusPreviewFrames = 0;
    log_line_field::GpuPreviewPaints m_playbackSmokeGpuPreviewPaints;   // of those, the ones a GPU surface drew (playback_smoke.run_identity)
    int m_playbackSmokeGpuStatusReconReadbackFrames = 0;
    int m_playbackSmokeGpuStatusTextureReadbackFrames = 0;
    int m_playbackSmokeGpuStatusTextureNoReadbackFrames = 0;
    int m_playbackSmokeFallbackCount = 0;
    QJsonObject m_playbackSmokeFallbackReasonCounts;
    QJsonObject m_playbackSmokeAsyncH2dBooleanTrueCounts;
    QJsonObject m_playbackSmokeAsyncH2dBooleanSampleCounts;
    QJsonObject m_playbackSmokeAsyncH2dTimingSums;
    QJsonObject m_playbackSmokeAsyncH2dTimingMaxima;
    QJsonObject m_playbackSmokeAsyncH2dTimingSampleCounts;
    uint64_t m_playbackSmokeQueuedPlaybackDropSum = 0;
    uint64_t m_playbackSmokeQueuedPlaybackDropMax = 0;
    int m_playbackSmokeLastWorkerThreads = 0;
    bool m_playbackSmokeLastWorkerThreadCapActive = false;
    int m_playbackSmokeLastOpenMpThreads = 0;
    bool m_playbackSmokeLastOpenMpThreadCapActive = false;
    int m_playbackSmokeLastScaleRequest = 1;
    int m_playbackSmokeLastScaleActive = 1;
    mutable bool m_playbackScaleClampedForGpuTextureRouteActive = false;
    mutable int m_playbackScaleClampedForGpuTextureRouteRequestedScale = 0;
    /* PLAYBACK-CUDA-HONOUR-SCALE-1: the texture-route scale is decided once per
     * play session (the CUDA backend frees in-flight outputs on a size change):
     * latched at the first playing request, released when playback stops. */
    mutable bool m_gpuReducedReconSessionLatched = false;
    mutable int m_gpuReducedReconSessionScale = 1;
    mutable QString m_gpuReducedReconSessionReason;
    int m_playbackSmokeGpuDualIsoReducedReconFrames = 0;
    int m_playbackSmokeGpuDualIsoFullReconFrames = 0;
    int m_playbackSmokeGpuDualIsoReconScaleLast = 0;
    QString m_playbackSmokeGpuDualIsoReconFallbackReasonLast;
    /* CUDA-S4-TEXTURE-ROUTE-CLAMP-1 round 2: gpuPlaybackReconTextureRouteEligibleAtScaleOne()
     * touches m_pProcessingObject, which initLib() does not assign until after initGui() has
     * already run (and already called into the eligibility predicate via
     * initPlaybackScaleFactorFromSettings()). m_pProcessingObject has no default member
     * initializer, so reading it before initLib() runs is an indeterminate-pointer read, not a
     * null one -- gpuPreviewProcessingIsSupported()'s null check cannot catch it. Gate the whole
     * predicate on this flag instead of relying on pointer nullness. */
    bool m_gpuPlaybackReconPolicyLibraryReady = false;
    bool m_headlessPlaybackProfileUsePlaybackPolicy = false;
    bool m_headlessPlaybackProfileActive = false;
    // Only this window's receipt verification import bypasses cached metadata.
    bool m_receiptParityScan = false;
    /* INAPP-BATCH-SPLIT-C-GUI-1 r6 (adversary b5b3d699 A1): set while an automation run opens a clip or applies a receipt.
     * reportUnattended then writes the message to stderr instead of a dialog (true = handled), keeping each error here. */
    QStringList *m_unattendedProblems = nullptr;
    struct UnattendedScope
    {
        QStringList *&slot;
        UnattendedScope( QStringList *&s, QStringList *problems ) : slot( s ) { slot = problems; }
        ~UnattendedScope() { slot = nullptr; }
    };
    bool reportUnattended( const QString &text, bool isError );
    uint64_t m_nextRenderRequestSerial = 1;
    uint64_t m_lastPresentedRequestSerial = 0;
    // PLAYBACK-CPU-VISUAL-CAPTURE-TIMING-1: the requestSerial whose pixmap m_pGraphicsItem holds (0: none / a placeholder).
    uint64_t m_graphicsItemPresentedSerial = 0;
    GpuPreviewProcessingBackendRequest m_gpuPreviewProcessingBackendRequest =
        GpuPreviewProcessingBackendRequest::Auto;
    GpuBilinearDebayerBackendRequest m_gpuBilinearDebayerBackendRequest =
        GpuBilinearDebayerBackendRequest::Auto;
    GpuAmazeDebayerBackendRequest m_gpuAmazeDebayerBackendRequest =
        GpuAmazeDebayerBackendRequest::Auto;
    MainWindowGpuPreviewPolicyState m_lastQueuedGpuPreviewPolicy;
    GpuDisplayViewport::PresentationOptions m_lastQueuedGpuPresentationOptions;
    GpuPreviewProcessingConfig m_lastQueuedGpuPreviewProcessingConfig;
    QString m_lastQueuedPlaybackProcessingReason;
    bool m_gpuPreviewProcessingConfigCacheValid = false;
    uint64_t m_gpuPreviewProcessingConfigCacheGeneration = 1;
    uint64_t m_gpuPreviewProcessingConfigCacheEntryGeneration = 0;
    const processingObject_t *m_gpuPreviewProcessingConfigCacheProcessing = nullptr;
    int m_gpuPreviewProcessingConfigCacheDualIso = 0;
    int m_gpuPreviewProcessingConfigCacheHighestGreenDiso = 0;
    int m_gpuPreviewProcessingConfigCacheGradientHighestGreenDiso = 0;
    GpuPreviewProcessingConfig m_gpuPreviewProcessingConfigCache;
    QString m_gpuPreviewProcessingConfigCacheReason;
    struct DynamicGpuConfigCacheEntry
    {
        uint64_t baseConfigGen = 0;
        int exposure = 0;
        int temperature = 6000;
        int tint = 0;
        uint64_t lastUse = 0;
        GpuPreviewProcessingConfig config;
        QString reason;
        std::shared_ptr<processingObject_t> processingClone;
    };
    static constexpr size_t kDynamicGpuConfigCacheCapacity = 256;
    std::vector<DynamicGpuConfigCacheEntry> m_dynamicGpuConfigCache;
    uint64_t m_dynamicGpuConfigCacheUseCounter = 0;
    uint64_t m_dynamicGpuConfigCachePrewarmedDigest = 0;
    const DynamicGpuConfigCacheEntry *dynamicOverrideCacheEntry(
        int exposure, int temperature, int tint );
    void prewarmDynamicGpuConfigCacheForActiveCurve( void );
    std::deque<PresentationRequestContext> m_pendingPresentationRequests;
    PresentationRequestContext m_lastPresentedRequestContext;
    bool m_lastPresentedRequestContextValid = false;

    // Playback-prep worker: background image preparation with request-conflated
    // delivery to the UI thread.
    // - `m_latestRequestedSerial` conflates queued/pre-compute work. A frame
    //   that already finished prep may still present when its generation is
    //   current; latest-serial equality after compute can starve presentation
    //   forever when requests arrive faster than prep completes.
    // - `m_playbackPresentationGeneration` invalidates in-flight work whose
    //   request serial is still current but whose display assumptions changed
    //   underneath it, such as Playback Scale x2/x4 -> x1.
    // - Conflation queue semantics: at most one in-flight task ("current") and
    //   at most one queued task ("pending"). New enqueues replace pending.
    //   Drop Frame OFF (task.everyFrame) never replaces: it queues behind pending
    //   in m_playbackPrepEveryFrameBacklog (EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r2).
    std::atomic<uint64_t> m_latestRequestedSerial{0};
    std::atomic<uint64_t> m_playbackPresentationGeneration{1};
    std::thread m_playbackPrepThread;
    std::mutex m_playbackPrepMutex;
    std::condition_variable m_playbackPrepCv;
    // EVERY-FRAME-PREP-PENDING-OVERWRITE-1: notified by the worker right after it takes the pending head, so an every-frame
    // enqueue that found the FIFO at its cap gets room (bounded by kEveryFramePrepEnqueueWaitMs; its predicate also wakes on
    // m_playbackPrepStop).
    std::condition_variable m_playbackPrepTakenCv;
    std::atomic<bool> m_playbackPrepStop{false};
    bool m_playbackPrepPendingValid = false;
    PlaybackPrepTask m_playbackPrepPending;
    // EVERY-FRAME-PREP-PENDING-OVERWRITE-1 r2 (hub ruling shape (i)): Drop Frame OFF tasks that arrived while the pending head was
    // full, in order. Non-empty only while m_playbackPrepPendingValid; the worker promotes its front into the head when it takes
    // the head. At most kPlaybackPrepEveryFramePendingCap pending in all (each pins a render slot); nothing in it is overwritten.
    std::deque<PlaybackPrepTask> m_playbackPrepEveryFrameBacklog;
    std::deque<PlaybackPrepResult> m_playbackPrepResults;
    PlaybackPrepInFlightGate m_playbackPrepInFlight;
    // CPU-S1-PACE-NEXT-LEVER-1 r3: the CPU route's 8-bit buffers, taken by the prep thread and
    // given back by onPlaybackPrepResultReady once the frame is presented (thread-safe).
    PlaybackPrepRgb8Pool m_playbackPrepRgb8Pool;
    // Wave F4a: separate bounded pool for displayImageBacking / result.preparedImage (e.g.
    // 3840x1605x3 = 18.49 MB fullscreen scaled RGB8) so buildPlaybackPrepResult does not
    // allocate and page-fault a fresh ~18 MB vector every playback frame.
    PlaybackPrepRgb8Pool m_playbackPrepPreparedImagePool;
    std::atomic<uint64_t> m_playbackPrepStaleDropCount{0};
    std::atomic<uint64_t> m_playbackPrepGenerationDropCount{0};
    std::atomic<uint64_t> m_playbackPrepReplacedBeforeComputeCount{0};
    std::atomic<uint64_t> m_playbackPrepReplacedAfterComputeCount{0};
    // EVERY-FRAME-PREP-PENDING-OVERWRITE-1 (Drop Frame OFF). GUI-thread counters, zeroed at each smoke session's start and printed
    // on playback_smoke.every_frame_prep. Enqueue (r2): tasks appended behind a pending head (the FIFO), the deepest the FIFO got,
    // appends past kPlaybackPrepEveryFramePendingCap after the room wait ran out (still appended, never overwritten), and enqueues
    // whose WHOLE duration (initial lock + wait + reacquire) exceeded kEveryFramePrepEnqueueWaitMs. Tick: holds, and
    // displayed-paint waits that ran out (kConformPaintWaitMs). Present: results whose present waited for the displayed frame's
    // paint, and those presented anyway when that bound ran out (counted only for a result that is then presented).
    uint64_t m_playbackPrepEveryFrameBacklogAppends = 0;
    uint64_t m_playbackPrepEveryFrameBacklogMax = 0;
    uint64_t m_playbackPrepEveryFrameCapEscapes = 0;
    uint64_t m_playbackPrepEveryFrameEnqueueBudgetEscapes = 0;
    uint64_t m_playbackEveryFramePrepHolds = 0;
    uint64_t m_playbackEveryFrameHoldPaintEscapes = 0;
    quint64 m_everyFrameHoldPaintEscapedSerial = 0;
    uint64_t m_playbackEveryFramePresentPaintWaits = 0;
    uint64_t m_playbackEveryFramePresentPaintEscapes = 0;
    quint64 m_everyFramePresentPaintEscapedSerial = 0;
    // r2 fix iteration 2 (adversary A3 on 417d5b1d): the result whose present-paint escape is counted when finishPresentedFrame
    // records its serial (0 = none armed), and the displayed serial it superseded
    quint64 m_everyFramePresentEscapeArmedSerial = 0;
    quint64 m_everyFramePresentEscapeSupersededSerial = 0;
    uint64_t m_everyFramePresentPaintWaitSerial = 0;
    bool m_everyFramePresentRetryPosted = false;
    // r1 fix iteration 1 (adversary A3): the hand-off to the surface of the frame presentPlaybackPreparedFrame last presented
    // (m_lastPlaybackPresentEndStageTime for that serial); the every-frame paint bound runs from it.
    quint64 m_everyFramePaintSubmitSerial = 0;
    double m_everyFramePaintSubmitStageTime = 0.0;
    // CPU-S1-PACE-NEXT-LEVER-1: borrowed RGB16 frames whose sampled hash changed between the
    // enqueue and the end of the prep worker's build (must stay 0).
    std::atomic<uint64_t> m_playbackPrepBorrowedRgb16MutatedCount{0};
    std::atomic<uint64_t> m_presentNothingDropCount{0};
    bool m_lastPresentedFrameUsedGpuBilinearDebayer = false;
    int m_lastPresentedPlaybackScaleFactorActive = 1;
    QString m_lastPresentedGpuBilinearFallbackReason;
    QString m_lastPresentedGpuBilinearRendererDescription;
    bool m_lastPresentedFrameUsedGpuAmazeDebayer = false;
    QString m_lastPresentedGpuAmazeFallbackReason;
    QString m_lastPresentedGpuAmazeRendererDescription;
    double m_lastPresentedDualIsoPreviewHistogramMs = 0.0;
    double m_lastPresentedDualIsoPreviewRegressionMs = 0.0;
    double m_lastPresentedDualIsoPreviewRowscaleMs = 0.0;
    QJsonObject m_lastPresentedStageTimingTelemetry;
    QJsonObject m_lastPresentedFrameColorTelemetry;
    uint32_t m_displayPreviewCacheNextSlot;
    int m_lastDisplaySceneWidth = -1;
    int m_lastDisplaySceneHeight = -1;
    DisplayPreviewCacheEntry m_displayPreviewCache[8];
    QString m_lastExportPath;
    QString m_lastSessionFileName;
    QString m_lastMlvOpenFileName;
    QString m_lastReceiptFileName;
    QString m_lastDarkframeFileName;
    QString m_lastLutFileName;
    QString m_externalApplicationName;
    QString m_sessionFileName;
    QString m_defaultReceiptFileName;
    ReceiptSettings *m_pReceiptClipboard;
    QVector<ReceiptSettings*> m_exportQueue;
    SessionModel* m_pModel;
    QSortFilterProxyModel* m_pProxyModel;
    QItemSelectionModel* m_pSelectionModel;
    int m_lastClipBeforeExport;
    void drawFrame( bool updateTimecodeLabel = true );
    void queuePresentationRequest( const PresentationRequestContext &context );
    bool consumePresentationRequest( uint64_t requestSerial,
                                     PresentationRequestContext *context );
    void queuePlaybackLookaheadRequests(
        const PresentationRequestContext &baseContext,
        RenderFrameThread::OutputMode renderOutputMode,
        bool useGpuBilinearDebayer,
        bool useGpuAmazeDebayer,
        const RenderFrameThread::PresentationPreparationOptions &presentationPreparation,
        int requestedFrame );
    void computeDisplaySceneGeometry( int sourceWidth,
                                      int sourceHeight,
                                      bool zoomFitEnabled,
                                      double stretchX,
                                      double stretchY,
                                      int *sceneWidth,
                                      int *sceneHeight ) const;
    void recordPresentedFrame( const RenderFrameThread::ReadyFrame &readyFrame,
                               const PresentationRequestContext &requestContext );
    bool isFrameSettledForAnalysis( int frameIndex,
                                    uint64_t requestSerialFloor ) const;
    bool isLookAssistFrameSettledForAnalysis( int baselineFrame,
                                              uint64_t requestSerialFloor,
                                              int *analysisFrame );
    void beginPlaybackSmokeTelemetry( void );
    void notePlaybackSmokePresentedFrame( uint64_t displayFrame,
                                          const RenderFrameThread::ReadyFrame &readyFrame,
                                          const PresentationRequestContext &requestContext );
    void finishPlaybackSmokeTelemetry( const char *reason );
    // --contact-sheet-dir's playback-mode capture pass only (CUDA-PLAYBACK-CONTACT-SHEET-1 r1b):
    // called from the same real-presented-frame call site as notePlaybackSmokePresentedFrame
    // (finishPresentedFrame), gated on m_contactSheetCaptureActive, never on m_playbackSmokeActive
    // -- see runGuiPlaybackSmoke()'s contact-sheet capture block.
    void noteContactSheetPresentedFrame( uint64_t displayFrame,
                                        const RenderFrameThread::ReadyFrame &readyFrame,
                                        const PresentationRequestContext &requestContext );
    // PLAYBACK-STARTUP-WAIT-PREWARM-1 identity capture: the presented viewport (GL framebuffer when the GPU window is
    // active, else the graphics view), and the after-stop writer of identity-pre-play.png / identity-first-present.png /
    // identity.json.
    QImage grabIdentityViewport( QString *reason );
    // PLAYBACK-STARTUP-WAIT-PREWARM-1 Row B: armed at clip load, run once from the event loop after the clip's first paused
    // present (PlaybackRoutePrewarmPolicy.h decides; GpuDisplayWindow::prewarmPlaybackReconRouteIfActive warms).
    void armPlaybackRoutePrewarm();
    void runPlaybackRoutePrewarm( quint64 clipGeneration );
    bool m_playbackRoutePrewarmArmed = false;
    quint64 m_playbackRoutePrewarmClipGeneration = 0;
    // PLAYBACK-STARTUP-WAIT-S1-FIRST-PRESENT-SETUP-1 Row B: this clip's prewarm loaded the recon backend (first_present_split)
    bool m_playbackReconBackendPreloaded = false;
    // PLAYBACK-STARTUP-WAIT-S1-RECON-WARM-RUN-1 Row W (PlaybackReconWarmRunPolicy.h): after the prewarm, ONE paused recon
    // warm run per clip on the recon worker; a skip for real work pending is re-posted kRepostDelayMs later.
    void postPlaybackReconWarm( quint64 clipGeneration );
    void onPlaybackReconWarmDone( const RenderFrameThread::PlaybackReconWarmDone &done );
    void schedulePlaybackReconWarmRepost( playback_recon_warm_run::Reason reason, quint64 clipGeneration );
    bool m_playbackReconWarmPrewarmRan = false;   // this clip's route prewarm decided Run
    int m_playbackReconWarmScale = 1;             // the Play-time scale the prewarm sized for
    int m_playbackReconWarmPosts = 0;             // posts this clip (PlaybackReconWarmRunPolicy.h kMaxPosts)
    bool m_playbackReconWarmRepostArmed = false;  // a re-post timer is pending
    bool m_playbackReconWarmRan = false;          // first_present_split warm_run
    // PLAYBACK-STARTUP-WAIT-S1-FIRST-AMAZE-AT-PLAY-1 Row K (PlaybackGpuClockKickPolicy.h): at Play, before the play-start
    // frame request, one bounded GPU clock kick on the loaded AMaZE backend; ended (and logged) at the first present,
    // Play stop, a clip change, a device loss, the next Play or its deadline. Also arms Row 0's session probe.
    void beginPlaybackGpuClockKick();
    void endPlaybackGpuClockKick( const char *site );
    void nudgeMidPlaybackGpuClockIfSlow( double amazeKernelMs );
    bool m_playbackGpuClockKickActive = false;
    playback_gpu_clock_kick::Decision m_playbackGpuClockKickDecision;   // this Play's (first_present_split)
    double m_playbackGpuClockKickBeginSteadyMs = 0.0;
    quint64 m_playbackGpuClockKickSerial = 0;     // cancels a stale deadline timer
    quint64 m_playbackGpuClockKickSession = 0;
    QString m_playbackGpuClockKickEndedAt;         // the first site that asked for the end (ended_at)
    int m_playbackGpuClockKickPendingRetries = 0;  // collects that found the feeder still draining
    int m_playbackGpuClockKickDeadlineRearms = 0;  // bounded re-arms while Play is still waiting on first present
    void writeFirstPresentIdentity( const QString &dir, int startPosition );
    // --gui-smoke-playback only (CUDA-PERF-PLAYBACK-FOREGROUND-1): forces the main window
    // and the GPU display window to the OS foreground and verifies with
    // GetForegroundWindow(); never called from normal (non-smoke) startup or from the
    // generic Play toggle. See MainWindow::runGuiPlaybackSmoke().
    void forcePlaybackSmokeWindowForeground( void );
    // --gui-smoke-playback only (CUDA-PERF-PLAYBACK-FULLSCREEN-1): enters/leaves full
    // screen via the existing actionFullscreen toggle (unhidden for normal use since
    // CUDA-PLAYBACK-FULLSCREEN-UI-1) for the measured interval; never called from normal
    // (non-smoke) startup. See MainWindow::runGuiPlaybackSmoke(). UM-DISPLAY-SELECT-AND-LOG-1
    // round 1c (sol BLOCKER 3): takes the CHOSEN target screen and re-verifies this->screen()
    // == target on every settle pass -- a null target is a typed failure, never a vacuous pass.
    bool enterPlaybackSmokeFullscreen( QScreen *target );
    void leavePlaybackSmokeFullscreen( void );
    QSize playbackSmokeViewportSize( void ) const;
    PlaybackSmokeLookAssistState playbackSmokeLookAssistState( void ) const;
    log_line_field::RunSizes playbackSmokeRunSizes( void ) const;
    // UM-DISPLAY-SELECT-AND-LOG-1 (--gui-smoke-playback only): a GUI smoke leg must never
    // silently benchmark whatever screen the window's persisted geometry happened to leave
    // it on -- log every attached QScreen, choose the one with the most physical pixels
    // (ties -> higher refresh rate, then primary), and move the window there before any
    // fullscreen request or windowed maximize. See runGuiPlaybackSmoke(), the only caller.
    void logPlaybackSmokeDisplayInventory( void ) const;
    // UM-DISPLAY-SELECT-AND-LOG-1 round 1c: -PreferSubstring (case-insensitive, matched
    // against name/model/manufacturer) tie-breaks ONLY among the candidates already tied for
    // the most physical pixels -- real resolution always wins first. Empty means no
    // preference (the pre-round-1c rule unchanged: max physical pixels, refresh, primary).
    QScreen *choosePlaybackSmokeDisplayTarget( bool *outFallback,
                                               int *outCandidateCount,
                                               QString *outReason,
                                               const QString &preferSubstring = QString(),
                                               QString *outPreferredStatus = nullptr ) const;
    void movePlaybackSmokeWindowToScreen( QScreen *target );
    bool placePlaybackSmokeWindowWindowed( QScreen *target,
                                           QRect *outGeometry,
                                           QSize *outPreviewSize );
    void onPlaybackSmokeApplicationStateChanged( Qt::ApplicationState state );
    void enqueuePlaybackPrepTask( PlaybackPrepTask &&task, double handoffStartStageTime );
    void invalidatePlaybackPrepForDisplayChange( const char *reason );
    PlaybackPrepDrainOutcome drainPlaybackPrepInFlight( const char *reason, int timeoutMs );
    // Returns playbackPrepBorrowFreeingMutationAllowed for its drain: a caller that
    // then frees memory a prep task borrows must abort on false.
    bool waitForRenderThreadIdleBeforeCoreMutation( const char *reason );
    bool playbackPrepQuiescentBeforeClipReplacement( const char *reason );
    struct PlaybackPrepThreadState;
    PlaybackPrepResult buildPlaybackPrepResult( const PlaybackPrepTask &task,
                                                PlaybackPrepThreadState *threadState = nullptr );
    void playbackPrepThreadLoop( void );
    void presentPlaybackPreparedFrame( const PlaybackPrepResult &result );
    void openGuiPresentGap( void );
    void closeGuiPresentGap( void );
    void endGuiPresentIdleWait( void );
    // r17 (r16 adversary A1 on 522f72c6): one slept segment of a runner sleep, charged to the windows open when it ended
    void chargeSmokeRunnerSleepSegment( double startS, double endS );
    static void chargeSmokeRunnerSleepSegmentSink( void *context, double startS, double endS );
    void sleepGuiThreadForSmokeRunner( unsigned long ms );
    void waitGuiThreadForSmokeEvents( int maxMs );
    void closeSmokeEventWait( SmokeEventWaitInFlight &wait );
    bool measuredDispatchCounting( void ) const;
    MeasuredDispatchInFlight measuredDispatchBegin( int site );
    void measuredDispatchEnd( const MeasuredDispatchInFlight &outer );
    void beginMeasuredDispatchLoop( void );
    void endMeasuredDispatchLoop( void );
    void notePacedMeasuredHold( void );
    void finishPresentedFrame( uint64_t displayFrame,
                               RenderFrameThread::ReadyFrame &readyFrame,
                               const PresentationRequestContext &requestContext,
                               const uint8_t *rgb8DisplaySource,
                               uint8_t underOver,
                               bool releasePresentedFrameEarly,
                               QElapsedTimer &prepRegionClock,
                               qint64 prepRegionStartNs,
                               double displayStart,
                               int rgb8DisplaySourceWidth = 0,
                               int rgb8DisplaySourceHeight = 0,
                               bool presentedZoom100OnGraphicsView = false );
    void setBadPixelCrosshairVisibility( bool visible, bool force = false );
    bool playbackPolicyActive( void ) const;
    void applyPlaybackDebayerSelection( void );
    void setPlaybackProfileDebayerRequest(
        PlaybackProfileDebayerRequest request );
    void setPlaybackProfileProcessingRequest(
        PlaybackProfileProcessingRequest request );
    void restorePlaybackDebayerSelection( const QString & label );
    QString selectedPlaybackDebayerLabel( void ) const;
    QString playbackDebayerLabel( void ) const;
    QString selectedPlaybackProcessingLabel( void ) const;
    QString playbackProcessingLabel( void ) const;
    bool importNewMlv(QString fileName);
    int openMlvForPreview(QString fileName);
    int openMlv( QString fileName, quint64 nextTicket = 0 );
    void playbackHandling( int timeDiff );
    void initGui( void );
    void showPerformanceProfilingDialog( void );
    void showToggleSettingsDialog( void );
    void applyToggleSettingsToMainWindow( bool anyRestartRequired, bool partialWriteWarning );
    void initLib( void );
    void readSettings( void );
    void writeSettings( void );
    void startExportPipe( QString fileName );
    void startExportCdng( QString fileName );
    void startExportMlv( QString fileName );
    void startExportAVFoundation( QString fileName );
    ClipInformation *addFileToSession( QString fileName );
    int askToSaveCurrentSession( void );
    void openSession(QString fileNameSession );
    void saveSession( QString fileName );
    void applyEffectiveDualIsoPlaybackSettings( void );
    /* Phase 4E: Playback Quality dial helpers. */
    void initPlaybackQualityFromSettings( void );
    void initPlaybackPreviewModeFromSettings( void );
    void initPlaybackPreviewResolutionFromSettings( void );
    void drainLookAssistWorkers( const char *reason );
    void recordSuppressedLookAssistResume( ReceiptSettings *receipt, uint64_t expectedManualEditSerial,
                                          LookAdmission allowed );
    void invalidateLookAssistAsyncOnDisable( ReceiptSettings *receipt, const char *reason );
    bool freeActiveMlvObjectAfterLifecycleBarrier( const char *reason );
    void initPlaybackScaleFactorFromSettings( void );
    void seedPlaybackQualityActiveStateForCurrentContext( void );
    void resetPlaybackQualityAutoRunState( void );
    void applyPlaybackQualityMode( int mode, bool persist, bool forceRefresh );
    void applyPlaybackPreviewMode( int mode, bool persist, bool forceRefresh );
    void applyPlaybackPreviewResolution( int res, bool persist, bool forceRefresh );
    void applyPlaybackScaleFactorOverride( int scaleFactor, bool persist );
    void applyPlaybackAutoTargetFps( int targetFps, bool persist );
    void setPlaybackQualityIndicatorVisible( bool visible, bool persist );
    void updatePlaybackQualityIndicator( void );
    void updatePhase3PlaybackQualityUi( void );
    bool maybeShowPhase3AcknowledgementDialog( int mode );
    void promotePlaybackQualityTier( int mode, PlaybackQualityTier tier );
    void demotePlaybackQualityTier( int mode );
    QString playbackQualityTierStatusText( int mode ) const;
    void notePhase3PlaybackTime( int measuredFrameMs );
    void flushPhase3PlaybackTime( bool force );
    QString activeClipPhase3Fingerprint( void ) const;
    QStringList pinnedClipFingerprintsForPhase3( void ) const;
    int  effectivePlaybackScaleFactorForRequest( void ) const;
    int  gpuReducedReconHonouredSessionScale( void ) const;
    int  playbackScaleFactorPolicyDecision( void ) const;
    bool gpuPlaybackReconTextureRouteEligibleAtScaleOne( void ) const;
    bool hasNextVisibleClipInSession( void ) const;
    void scheduleAutoPlayNextClip( void );
    void openNextVisibleClip( quint64 nextTicket );
    void clearRefusedAutoNext( const QString &reason );
    void maybeResumeAutoPlayNextAfterLookAssist( const ReceiptSettings *receipt );
    bool tryRetryLookAssistOnBrighterProcessedFrame( ReceiptSettings *receipt, int failedFrame );
    Phase3Mode effectivePhase3ModeForPlayback( PlaybackQualityMode mode ) const;
    bool scopeDisplayConsumesPresentedPixels( bool editAreaVisible ) const;
    void applyPlaybackScopesMode( PlaybackScopesMode mode, bool persist );
    void setEditPanelVisibleProgrammatically( bool visible );
    void syncAutoHideEditPanelForPlayback( bool playing );
    MainWindowGpuPreviewPolicyState gpuPreviewPolicyForCurrentScopeState(
        bool includeVisibleScopes ) const;
    bool visibleScopesBlockGpuTexturePlayback( void ) const;
    bool isAutomationPlaybackSession( void ) const;
    bool cudaPlaybackReconBackendUsable( void ) const;
    MainWindowR16AdmissionSeedInputs currentR16AdmissionSeedInputs( void ) const;
    void scheduleR16AmazeTextureAdmissionSeedIfNeeded( void );
    void seedR16AmazeTextureAdmissionIfNeeded( void );
    void shutdownR16AdmissionSeedWorker( void );
    bool clipRawCorrectionsAllowGpuTextureNoReadback( void ) const;
    bool gpuTextureNoReadbackInfrastructureEligible( void ) const;
    bool visibleScopesBlockGpuTexturePlaybackDuringPlayback( void ) const;
    QString activeGpuPreviewProcessingFallbackReason( void ) const;
    MainWindowGpuPlaybackSlowdownInfo evaluateCurrentGpuPlaybackSlowdown(
        GpuPlaybackPipelineStatus status ) const;
    void maybeShowGpuPlaybackSlowdownStatusHint(
        const MainWindowGpuPlaybackSlowdownInfo &slowdown );
    void onPlaybackSlowSignClicked( void );
    void maybeShowScopePerformanceWarning( QAction *scopeAction );
    static bool dualIsoPlaybackPreferHqMean23GuiFallback( void );
    void beginPlayToFirstFrameMeasurement( void );
    void notePlayToFirstFramePresentation( int presentedFrame );
    bool primePlaybackCacheOnPlayStart( void );
    void invalidateDisplayPreviewCache( void );
    void invalidateGpuPreviewProcessingConfigCache( void );
    GpuPreviewProcessingConfig gpuPreviewProcessingConfigForCurrentSettings(
        QString *reason );
    void clearPresentationForClipOpen( const char *reason );
    // mayStart: asked until the draw starts; once it says no, this refresh is dropped. Without it a refresh has no last moment.
    void requestFrameRefresh( bool resetCurrentFrameCache, const char *reason = nullptr, const std::function<bool()> &mayStart = {} );
    void readXmlElementsFromFile(QXmlStreamReader *Rxml, ReceiptSettings *receipt , int version);
    static void writeXmlElementsToFile( QXmlStreamWriter *xmlWriter, ReceiptSettings *receipt );
    QString dynamicReplayBinding( const llrawproc_runtime_state_t *sampled = nullptr );
    QByteArray dynamicSamplingGrade( llrawproc_runtime_state_t *snapshot = nullptr );
    void deleteSession( void );
    bool isFileInSession( QString fileName );
    void pasteReceiptFromClipboardTo( int row );
    void setSliders(ReceiptSettings *sliders , bool paste);
    void resetSliders( void );
    void setReceipt( ReceiptSettings *sliders );
    void captureReceiptControls( ReceiptSettings *receipt );
    void replaceReceipt(ReceiptSettings *receiptTarget, ReceiptSettings *receiptSource , bool paste);
    void resetReceiptWithDefault( ReceiptSettings *receipt );
    int showFileInEditor( int row, quint64 nextTicket = 0 );
    void markClipOpenSucceeded( quint64 nextTicket = 0 );
    bool loadedClipIsRow( int row ) const;
    void recordLoadedClipReceipt( const QString &fileName, int openerRow = -1 );
    bool receiptOwnedByLoadedClip( const char *site );
    void retryClipReopenAfterPrepAbort( int row );
    void scheduleClipReopenRetry( int row, unsigned long long generation, int deferrals );
    void resetExportOpenAbortRetries( void );
    bool addClipToExportQueue( int row, QString fileName );
    void previewPicture( int row, int frameIndex = 0, bool keepRawFix = false );
    void refreshActiveClipLookAssistThumbnail( ReceiptSettings *targetReceipt );
    void enqueueSessionThumbnailLookAssist( ClipInformation *clip );
    void setPreviewMode( void );
    double getFramerate( void );
    double getPlaybackFramerate( void );
    bool playbackConformActive( void );
    int effectivePlaybackAutoTargetFps( void );
    void requestPlaybackAudioSync( void );
    void setupPlaybackConformMenu( void );
    void noteConformStateBeforeChange( void );
    void forgetAppliedPlaybackAudioSync( void );
    // PLAYBACK-AV-SYNC-CONTINUOUS-1: the drift check's eligibility, read at the tick (catch-ups) and the present (resyncs)
    playback_av_sync::Eligibility playbackAvSyncEligibility( void );
    void noteAvSyncAction( const playback_av_sync::Decision &decision, int displayFrame, double nowMs, double appliedCatchUpFrames );
    void runAvSyncPresentCheck( int displayFrame, double timelinePos, double nowMs, double shownFromMs );   // r2 (A5), r3 (p7 A1/A6)
    bool avSyncResyncWithdrawn( int displayFrame, double nowMs );                     // r4 (p9 A2)
    void noteAvSyncResyncRefused( int displayFrame, double nowMs );                   // r5 (G7)
    // r2 (A2); r11 (sol pass 25 A2): \a finals, when given, is the smoke end's final snapshot (one outcome per awaited ticket)
    void settleAvSyncResyncAwait( const std::vector<playback_audio_start::SyncOutcomeLog::Outcome> *finals = nullptr );
    void abandonAvSyncResyncAwait( void );                                            // r3 (pass 6 A6)
    void refundAvSyncResyncBookings( void );                                          // r6 (G8)
    void applyPlaybackConformSettings( bool persist );
    void refreshPlaybackFpsStatus( void );
    double playbackPaceGuardFps( void );
    // HFR-NATIVE-M16-1457-GUI-PRESENT-CADENCE-1: wake the paced advance at the frame's due time, not the next poll tick
    void armPlaybackDueWake( void );
    void notePlaybackDueWakeArmMechanism( void );
    void onPlaybackDueWake( void );
    void cancelPlaybackDueWake( void );
    void resetPlaybackDueWakeCounters( void );
    QString playbackDueWakeSummaryLine( void ) const;
    void paintAudioTrack( void );
    uint8_t drawZebras( QImage *image );
    void drawFrameNumberLabel( int frameIndex = -1 );
    void updateTimeCodeLabelForFrame( int frameIndex );
    bool shouldUseGpu16PreviewPath( void ) const;
    bool shouldUseGpuPreviewProcessingPath( void ) const;
    bool shouldUseGpuBilinearDebayerPath( void ) const;
    bool shouldUseGpuAmazeDebayerPath( void ) const;
    bool gpuPreviewSurfaceActive( void ) const;
    void setToolButtonFocusPixels( int index );
    void setToolButtonFocusPixelsIntMethod( int index );
    void setToolButtonBadPixels( int index );
    void setToolButtonBadPixelsSearchMethod( int index );
    void setToolButtonBadPixelsIntMethod( int index );
    void setToolButtonChromaSmooth( int index );
    void setToolButtonPatternNoise( int index );
    void setToolButtonUpsideDown( int index );
    void setToolButtonVerticalStripes( int index );
    void setToolButtonDualIso( int index );
    void setToolButtonDualIsoInterpolation( int index );
    void setToolButtonDualIsoAliasMap( int index );
    void setToolButtonDualIsoFullresBlending( int index );
    void setToolButtonDarkFrameSubtraction( int index );
    void setToolButtonGCurves( int index );
    int toolButtonFocusPixelsCurrentIndex( void );
    int toolButtonFocusPixelsIntMethodCurrentIndex( void );
    int toolButtonBadPixelsCurrentIndex( void );
    int toolButtonBadPixelsSearchMethodCurrentIndex( void );
    int toolButtonBadPixelsIntMethodCurrentIndex( void );
    int toolButtonChromaSmoothCurrentIndex( void ) const;
    int toolButtonPatternNoiseCurrentIndex( void );
    int toolButtonUpsideDownCurrentIndex( void );
    int toolButtonVerticalStripesCurrentIndex( void );
    int toolButtonDualIsoCurrentIndex( void );
    int toolButtonDualIsoInterpolationCurrentIndex( void );
    int toolButtonDualIsoAliasMapCurrentIndex( void );
    int toolButtonDualIsoFullresBlendingCurrentIndex( void );
    int toolButtonDarkFrameSubtractionCurrentIndex( void );
    int toolButtonGCurvesCurrentIndex( void );
    bool initCutInOut( int frames, const QString &loadedFileName = QString() );
    bool normalizePlaybackCutRangeForLoadedClip( const char *where );
    // PLAYBACK-CLIP-LENGTH-ENFORCE-2: THE APP IS THE GATE. Every PROGRAMMATIC Play (autoplay hook, profile
    // exercise modes, GUI-smoke measured Play) goes through programmaticPlay(); user input handlers
    // (on_actionPlay_triggered, the Loop menu) are never gated. See PlaybackFrameRange.h.
    playback_frame_range::PlayableWindowVerdict checkPlayableWindow( const char *site, double requestedSeconds );
    void reportPlayRefusal( const char *site, const playback_frame_range::PlayableWindowVerdict &verdict,
                            bool lookReady );
    // PLAYBACK-CLIP-LENGTH-HFR-10S-1: the loaded clip's NATIVE fps (0 when no clip: the 20 s floor) and the play floor
    // derived from it (playback_frame_range::minPlayWindowSeconds).
    double playGateNativeFps() const;
    double playGateMinPlayWindowSeconds() const;
    bool programmaticPlay( const char *site, double requestedSeconds );
    QByteArray m_preparedSmokeGrade;
    QByteArray automatedGradeSnapshot();
    bool automatedLookBudgetAvailable( int requiredMs = 1 ) const;
    std::chrono::steady_clock::time_point automatedLookWorkDeadline() const;
    std::function<bool()> captureBaselineAdmission() const;
    void programmaticStop( const char *site );
    void forceLoopOffForAutomation( const char *site );
    void uncheckLoopForAutoPlayNext();
    void startPlayForAutoPlayNext();
    void startPlayForAutoSessionSmoke();
    // ENFORCE-3: the one decision every automation Play wait makes (reached / ended early / safety timeout /
    // keep going) and the "required source frames consumed" predicate the presented-frames stop and the
    // lifecycle stress share. See playback_frame_range::evaluatePlayStop.
    playback_frame_range::PlayStopState programmaticPlayState( qint64 elapsedMs, qint64 safetyMs );
    bool programmaticPlayConsumed() const;
public:
    int automationVerdictExitCode() const { return m_automationVerdict.exitCode(); }
private:
    void isolateAutomationPacing( const char *site );
    int normalizePlaybackRequestedFrame( int requestedFrame, const char *where );
    void initRawBlackAndWhite( void );
    double getHorizontalStretchFactor( bool downScale );
    double getVerticalStretchFactor( bool downScale );
    void setWhiteBalanceFromMlv( ReceiptSettings *sliders );
    void captureLookAssistBaseline( ReceiptSettings *receipt );
    void restoreLookAssistBaseline( ReceiptSettings *receipt );
    void restoreLookAssistBaselineGradationCurve( ReceiptSettings *receipt );
    QString applyLookAssistFilmGrade( ReceiptSettings *receipt, lookassist::LookAssistScene scene,
                                      lookassist::LookAssistFlavor flavor );
    void applyLookAssistToReceipt( ReceiptSettings *receipt,
                                   int analysisFrame = -1 );
    void syncLookAssistDerivedUiToReceipt( ReceiptSettings *receipt );
    lookassist::LookAssistFlavor currentLookAssistFlavor();
    void updateLookAssistFlavorSummary( void );
    void setupDefaultLookAssistFlavorMenu( void );
    void setDefaultLookAssistFlavor( const QString &rawFlavor );
    void updateDefaultLookAssistFlavorUi( void );
    // LOOK-FULLSCREEN-PARITY-1: re-derives the look label from the state the grade uses (Look Assist
    // on, the flavor in force) and pushes it to the status bar and, in fullscreen, to the preview
    // surface's corner. Does nothing when neither the text nor where it shows changed.
    void updateLookLabel( void );
    // r17 (adversary r17 4fcae002 A1): a grade applied to the attached sliders for the active row's receipt makes it the
    // label key, with its switch (look_label::activeGradeMovesKey).
    void labelFollowsActiveSliders( ReceiptSettings *receipt );
    // The look label text actually on screen now, and where ("fullscreen_gpu_window",
    // "fullscreen_cpu_viewport", "windowed_status_bar" or "none"): the receipt's lookLabelShown.
    QString lookLabelShownText( QString *surface );
    // LOOK-LABEL-PLAYBACK-INFO-1: the info lines under the fullscreen look label (pipeline, scale, debayer, fps, Dual-ISO,
    // resolution) and their status-bar twin (no fps). Change-only: composes only while the overlay is shown or the twin is
    // visible, and pushes only when a text or the overlay route changed.
    // r3: forceWithdrawal (only the fps meter's reset of a measured rate) skips the playing gate.
    void updatePlaybackInfoLabel( bool forceWithdrawal = false );
    // PLAYBACK-INFO-DF-DROPPED-COUNT-1: restart the dropped-frame run (Play start, a seek, a clip change, a DF toggle).
    void restartDropFrameRunCount( bool armed, bool callerRelabels = false );
    void flushPlaybackInfoIfDue( void );
    void settleLookLabelPaintIfOwed( void );   // INFO-2 r2 (pass 1 A7, pass 2 A1): the paint a stored playing label is owed when no frame comes
    // The one push of the look label (plus the info lines in fullscreen) to the status bar and the corner surfaces.
    void pushLookLabelOverlay( void );
    playback_info_label::Facts playbackInfoFacts( void );
    bool playbackInfoLiveDualIsoOn( void ) const;    // INFO-2 r2 (pass 1 A5): Dual-ISO applied by the live settings (the next frame's request)
    bool playbackInfoDualIsoOn( void ) const;        // INFO-2 r2 (pass 1 A5): the displayed image's own (the presented frame's context)
    QString playbackInfoDebayerName( void ) const;   // INFO-2 r1 (pass 21 A1): the shown debayer name, also the relabel key's
    // r12 adversary A1: the presented frame's CPU render-path code, read from its own telemetry (0 = full recon or unknown).
    int presentedPlaybackRouteCode( void ) const;
    // r12 pass-13 A1: the presented frame's shown scale (a CPU prep frame: the render's achieved size times the prep's factor).
    int presentedPlaybackScaleShown( void ) const;
    // r13 adversary pass 15 A1: the scale a CPU prep frame was debayered at (the render's achieved size; 0 = not a prep frame).
    int presentedPlaybackDebayerScale( void ) const;
    // r13 adversary pass 16 A1: an unreduced CPU-debayered frame's achieved scale (0 = not such a frame).
    int presentedPlaybackUnreducedCpuDebayerScale( void ) const;
    // The presented pipeline status and the scope caveat, shared by the toolbar indicator and the info label.
    void presentedGpuPlaybackPipelineStatus( GpuPlaybackPipelineStatus &status, bool &scopePerformanceCaveat ) const;
    // r1 adversary A1/A3: relabels only when a pipeline/scale/debayer input changed (int compares; safe per presented frame).
    void refreshPlaybackInfoOnInputChange( GpuPlaybackPipelineStatus status, bool scopePerformanceCaveat );
    void setPlaybackInfoToggle( bool playback_info_label::Toggles::*field, bool on );
    void setLookLabelSizePreset( look_label::SizePreset preset );   // LOOK-LABEL-FONT-SETTINGS-1
    void setGradientMask( void );
    uint16_t autoCorrectRawBlackLevel( void );
    uint16_t autoCorrectRawWhiteLevel( void );
    uint16_t restrictedLosslessDualIsoOutputWhiteLevel( void );
    void applyRawLevelsAutoFix( ReceiptSettings *graded );
    // RAW-LEVELS-AUTO-DETECT-1: thin GUI shims over src/batch/RawLevelsValidator
    rawlevels::Policy rawLevelsImportPolicy( bool forceRemeasure );
    void resolveRawLevelsForReceipt( ReceiptSettings *receipt, bool forceRemeasure );
    void markActiveRawLevelsSource( int source );
    ReceiptSettings *rawLevelsActionOwner( void );
    void markRawLevelsSourceForAction( int source, ReceiptSettings *owner, unsigned long long generation );
    void setRawLevelSliders( int blackX10, int white );
    void autoFixRawLevelsForRows( const QList<int> &rows );
    void revertRawLevelsForRows( const QList<int> &rows );
    QList<int> rawLevelsSelectedRows( void );
    void setupRawLevelsActions( void );
    QRecentFilesMenu *m_pRecentFilesMenu;
    void selectDebayerAlgorithm( void );
    void enableCreativeAdjustments( bool enable );
    void resultingResolution( void );
    bool isExportSequence( void );
    void setMarkColor(int clipNr , uint8_t mark);
    void focusPixelCheckAndInstallation( void );
    // An empty changelog lets the dialog make its own request.
    void showUpdateDialog( const Updater::ChangeLog &found, const QString &downloadUrl );
    void armStartupUpdateCheck( void );
    bool automaticPromptWouldInterrupt( void ) const;
    void checkFocusPixelUpdate( void );
    QModelIndexList selectedClipsList( void );
    //IN-APP-BATCH-QUEUE-1: the Batch Queue dock (created on first use).
    void showBatchQueue( void );
    void batchQueueAddClips( const QStringList &paths );
    bool writeReceiptFile( const QString &fileName, ReceiptSettings *receipt );
    BatchManager *m_pBatchManager = nullptr;
    BatchPanel *m_pBatchPanel = nullptr;
    QString m_batchPersistWarning;
    void listViewSessionUpdate( void );
    void checkDiskFull( QString path );

signals:
    void exportReady( void );
    void playbackPrepResultReady( void );
};

#endif // MAINWINDOW_H
