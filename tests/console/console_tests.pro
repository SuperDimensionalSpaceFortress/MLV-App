include(../common/test_defaults.pri)

QT += core network

TEMPLATE = app
TARGET = console_tests

# PLAYBACK-DUE-WAKE-EXPIRY-STAMP-SEAM-1 r10 (sol r9 B3): the PlaybackDueWake timing-stamp test seam is compiled only here;
# MLVApp.pro never defines it, so the app build carries none of the seam
DEFINES += MLV_PLAYBACK_DUE_WAKE_TIMING_SEAM

# CPU-CONVERT-ACTUAL-TEAM-COVERAGE-1060-1: the converter's actual-team observation seam (PlaybackRgb16ToRgb8.h) is compiled only
# here; MLVApp.pro never defines it
DEFINES += MLV_PLAYBACK_RGB16_TO_RGB8_TEAM_SEAM

SOURCES += \
    $$REPO_ROOT/tests/console/test_fpm_name_validator.cpp \
    $$REPO_ROOT/tests/console/test_atomic_file_replace.cpp \
    $$REPO_ROOT/tests/common/test_artifacts.cpp \
    $$REPO_ROOT/tests/common/frame_compare.cpp \
    $$REPO_ROOT/tests/common/hash_helpers.cpp \
    $$REPO_ROOT/tests/common/repo_paths.cpp \
    $$REPO_ROOT/platform/qt/ReceiptSettings.cpp \
    $$REPO_ROOT/platform/qt/DownloadManager.cpp \
    $$REPO_ROOT/platform/qt/Updater/Updater.cpp \
    $$REPO_ROOT/tests/console/test_updater_async.cpp \
    $$REPO_ROOT/tests/console/test_modal_prompt_hold.cpp \
    $$REPO_ROOT/tests/console/test_transcode_runner.cpp \
    $$REPO_ROOT/src/mlv/frame_caching.c \
    $$REPO_ROOT/src/mlv/pipeline_stage_capture.c \
    $$REPO_ROOT/src/batch/BatchContext.cpp \
    $$REPO_ROOT/src/batch/BatchRenderedVideoPlan.cpp \
    $$REPO_ROOT/src/batch/BatchLogger.cpp \
    $$REPO_ROOT/src/batch/BatchProgressJson.cpp \
    $$REPO_ROOT/src/batch/BatchJob.cpp \
    $$REPO_ROOT/platform/qt/BatchJobStore.cpp \
    $$REPO_ROOT/platform/qt/BatchWorkerPool.cpp \
    $$REPO_ROOT/platform/qt/BatchManager.cpp \
    $$REPO_ROOT/tests/console/test_batch_manager.cpp \
    $$REPO_ROOT/src/batch/ReceiptLoader.cpp \
    $$REPO_ROOT/src/batch/LookAssistAnalysis.cpp \
    $$REPO_ROOT/src/batch/ReceiptApplier.cpp \
    $$REPO_ROOT/src/batch/RawLevelsValidator.cpp \
    $$REPO_ROOT/tests/console/test_raw_levels_validator.cpp \
    $$REPO_ROOT/tests/console/stubs/pipeline_stubs.cpp \
    $$REPO_ROOT/tests/console/test_main.cpp \
    $$REPO_ROOT/tests/console/test_clip_golden.cpp \
    $$REPO_ROOT/tests/console/test_cache_behavior.cpp \
    $$REPO_ROOT/tests/console/test_corrupt_frame_resilience.cpp \
    $$REPO_ROOT/tests/console/test_avx_golden.cpp \
    $$REPO_ROOT/tests/console/test_worker_thread_count.cpp \
    $$REPO_ROOT/tests/console/test_playback_rgb16_to_rgb8.cpp \
    $$REPO_ROOT/tests/console/test_env_flags.cpp \
    $$REPO_ROOT/tests/console/test_dual_iso_playback_policy.cpp \
    $$REPO_ROOT/tests/console/test_dual_iso_level_sync_policy.cpp \
    $$REPO_ROOT/tests/console/test_frame_compare.cpp \
    $$REPO_ROOT/tests/console/test_phase3_quality_policy.cpp \
    $$REPO_ROOT/tests/console/test_clip_lifecycle_barrier.cpp \
    $$REPO_ROOT/tests/console/test_look_assist_analysis_pump.cpp \
    $$REPO_ROOT/tests/console/test_playback_stop_lifetime.cpp \
    $$REPO_ROOT/tests/console/test_playback_prep_inflight_gate.cpp \
    $$REPO_ROOT/tests/console/test_clip_open_abort_callers.cpp \
    $$REPO_ROOT/tests/console/test_playback_rgb8_source.cpp \
    $$REPO_ROOT/tests/console/test_cpu_lut_and_gl_rgb_fastpath.cpp \
    $$REPO_ROOT/tests/console/test_export_dimensions.cpp \
    $$REPO_ROOT/tests/console/test_export_process.cpp \
    $$REPO_ROOT/tests/console/test_playback_frame_range.cpp \
    $$REPO_ROOT/tests/console/test_playback_outer_last_frame_dispatch.cpp \
    $$REPO_ROOT/tests/console/test_automation_settings.cpp \
    $$REPO_ROOT/tests/console/test_hub_host_playback_guard.cpp \
    $$REPO_ROOT/tests/console/test_playback_quality_settings.cpp \
    $$REPO_ROOT/tests/console/test_shipping_defaults.cpp \
    $$REPO_ROOT/tests/console/test_playback_quality_auto_mode.cpp \
    $$REPO_ROOT/tests/console/test_receipt_loader.cpp \
    $$REPO_ROOT/tests/console/test_receipt_applier.cpp \
    $$REPO_ROOT/tests/console/test_thumbnail_look_assist_worker.cpp \
    $$REPO_ROOT/tests/console/test_look_assist_scene.cpp \
    $$REPO_ROOT/tests/console/test_look_assist_flavors.cpp \
    $$REPO_ROOT/tests/console/test_look_assist_dynamic.cpp \
    $$REPO_ROOT/tests/console/test_rendered_video_runner.cpp \
    $$REPO_ROOT/tests/console/test_sync_download_waiter.cpp \
    $$REPO_ROOT/tests/console/test_download_manager.cpp \
    $$REPO_ROOT/platform/qt/FocusPixelMapManager.cpp \
    $$REPO_ROOT/tests/console/test_focus_pixel_map_folder.cpp \
    $$REPO_ROOT/tests/console/test_playback_gate_policy.cpp \
    $$REPO_ROOT/tests/console/test_async_h2d_counter_contract.cpp \
    $$REPO_ROOT/tests/console/test_gpu_window_swap_telemetry.cpp \
    $$REPO_ROOT/tests/console/test_gpu_window_swap_wiring.cpp \
    $$REPO_ROOT/tests/console/test_playback_smoke_foreground_wiring.cpp \
    $$REPO_ROOT/tests/console/test_playback_smoke_processed8_liveness_wiring.cpp \
    $$REPO_ROOT/tests/console/test_playback_smoke_gui_present_attribution_wiring.cpp \
    $$REPO_ROOT/tests/console/test_gui_hop_wait_split.cpp \
    $$REPO_ROOT/tests/console/test_playback_smoke_fullscreen_wiring.cpp \
    $$REPO_ROOT/tests/console/test_gui_smoke_display_select_wiring.cpp \
    $$REPO_ROOT/tests/console/test_display_device_mapping.cpp \
    $$REPO_ROOT/tests/console/test_playback_fullscreen_ui_wiring.cpp \
    $$REPO_ROOT/tests/console/test_gpu_window_viewer_input.cpp \
    $$REPO_ROOT/tests/console/test_gpu_window_viewer_input_wiring.cpp \
    $$REPO_ROOT/tests/console/test_viewer_double_click_policy.cpp \
    $$REPO_ROOT/tests/console/test_viewer_double_click_wiring.cpp \
    $$REPO_ROOT/tests/console/test_playback_display_wake_wiring.cpp \
    $$REPO_ROOT/tests/console/test_pre_dualiso_telemetry_reset_wiring.cpp \
    $$REPO_ROOT/tests/console/test_llrawproc_residual_telemetry_wiring.cpp \
    $$REPO_ROOT/tests/console/test_export_render_pipe_timing_wiring.cpp \
    $$REPO_ROOT/tests/console/test_avir_scale_pool_reuse.cpp \
    $$REPO_ROOT/tests/console/test_dualiso_gpu_split_telemetry_wiring.cpp \
    $$REPO_ROOT/tests/console/test_debayered16_recon_provenance_wiring.cpp \
    $$REPO_ROOT/tests/console/test_debayered16_honour_scale_wiring.cpp \
    $$REPO_ROOT/tests/console/test_contact_sheet_capture_wiring.cpp \
    $$REPO_ROOT/tests/console/test_playback_achieved_scale_policy.cpp \
    $$REPO_ROOT/tests/console/test_gpu_texture_present_availability_policy.cpp \
    $$REPO_ROOT/tests/console/test_gl_compute_amaze.cpp \
    $$REPO_ROOT/tests/console/test_gl_compute_recon.cpp \
    $$REPO_ROOT/platform/qt/GpuGlComputeContext.cpp \
    $$REPO_ROOT/platform/qt/GpuGlComputeAmaze.cpp \
    $$REPO_ROOT/platform/qt/GpuGlComputeRecon.cpp \
    $$REPO_ROOT/tests/console/test_playback_frame_population_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_lookahead_loop_position_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_drop_frame_advance_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_conform_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_conform_wiring.cpp \
    $$REPO_ROOT/tests/console/test_export_receipt_debayer_wiring.cpp \
    $$REPO_ROOT/tests/console/test_export_rendered_look_assist_wiring.cpp \
    $$REPO_ROOT/src/batch/DebayerAdvisor.cpp \
    $$REPO_ROOT/tests/console/test_debayer_advisor.cpp \
    $$REPO_ROOT/tests/console/test_debayer_advisor_wiring.cpp \
    $$REPO_ROOT/tests/console/test_bayer_border_bounds.cpp \
    $$REPO_ROOT/src/librtprocess/src/demosaic/border.cc \
    $$REPO_ROOT/tests/console/test_playback_conform_env_override.cpp \
    $$REPO_ROOT/tests/console/test_playback_source_advance_tracker.cpp \
    $$REPO_ROOT/tests/console/test_playback_source_advance_wiring.cpp \
    $$REPO_ROOT/tests/console/test_playback_fps_meter_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_fps_meter_wiring.cpp \
    $$REPO_ROOT/tests/console/test_playback_native_pace_guard.cpp \
    $$REPO_ROOT/tests/console/test_playback_due_wake_native.cpp \
    $$REPO_ROOT/platform/qt/PlaybackDueWake.cpp \
    $$REPO_ROOT/tests/console/test_playback_slip_histogram.cpp \
    $$REPO_ROOT/tests/console/test_look_assist_sampler_process_wiring.cpp \
    $$REPO_ROOT/tests/console/test_playback_blur_upload_split.cpp \
    $$REPO_ROOT/tests/console/test_playback_texture_present_split.cpp \
    $$REPO_ROOT/tests/console/test_playback_startup_split.cpp \
    $$REPO_ROOT/tests/console/test_playback_audio_start_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_av_sync_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_audio_start_engine.cpp \
    $$REPO_ROOT/tests/console/test_playback_audio_gate.cpp \
    $$REPO_ROOT/platform/qt/AudioWave.cpp \
    $$REPO_ROOT/tests/console/test_audio_wave.cpp \
    $$REPO_ROOT/src/mlv/audio_mlv.c \
    $$REPO_ROOT/tests/console/test_audio_mlv_corrupt.cpp \
    $$REPO_ROOT/tests/console/test_playback_env_flags.cpp \
    $$REPO_ROOT/tests/console/test_playback_amaze_offload_policy.cpp \
    $$REPO_ROOT/tests/console/test_windows_fullscreen_border_wiring.cpp \
    $$REPO_ROOT/tests/console/test_windows_fullscreen_border_policy.cpp \
    $$REPO_ROOT/tests/console/test_log_line_field.cpp \
    $$REPO_ROOT/tests/console/test_playback_run_identity_wiring.cpp \
    $$REPO_ROOT/tests/console/test_playback_first_present_identity.cpp \
    $$REPO_ROOT/tests/console/test_playback_route_prewarm_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_route_staged_slot_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_recon_warm_run_policy.cpp \
    $$REPO_ROOT/tests/console/test_resize_still_drawing_wait.cpp \
    $$REPO_ROOT/tests/console/test_resize_playback_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_lookahead_published_ready.cpp \
    $$REPO_ROOT/tests/console/test_smoke_window_toggle_schedule.cpp \
    $$REPO_ROOT/tests/console/test_playback_gpu_clock_kick_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_warm_output_reuse_policy.cpp \
    $$REPO_ROOT/tests/console/test_playback_decode_render_overlap.cpp \
    $$REPO_ROOT/tests/console/test_playback_swap_interval.cpp \
    $$REPO_ROOT/tests/console/test_look_label_policy.cpp \
    $$REPO_ROOT/tests/console/test_cuda_launch_timing.cpp \
    $$REPO_ROOT/tests/console/test_gpu_field_telemetry.cpp \
    $$REPO_ROOT/tests/console/test_gpu_device_loss_breaker.cpp \
    $$REPO_ROOT/tests/console/test_gpu_launch_budget.cpp \
    $$REPO_ROOT/tests/console/test_playback_present_trace.cpp \
    $$REPO_ROOT/tests/console/test_playback_scopes_during_playback.cpp \
    $$REPO_ROOT/tests/console/test_playback_autohide_edit_panel.cpp \
    $$REPO_ROOT/tests/console/test_look_assist_flavor_ui_labels.cpp \
    $$REPO_ROOT/tests/console/test_playback_scale_label.cpp \
    $$REPO_ROOT/tests/console/test_playback_info_label.cpp \
    $$REPO_ROOT/tests/console/test_playback_backend_policy.cpp \
    $$REPO_ROOT/tests/console/test_app_toggle_settings.cpp \
    $$REPO_ROOT/tests/console/test_visual_capture_source_difference.cpp \
    $$REPO_ROOT/tests/console/test_viewer_idle_wiring.cpp \
    $$REPO_ROOT/tests/console/test_viewer_idle_policy.cpp \
    $$REPO_ROOT/tests/console/test_fullscreen_control_bar_policy.cpp \
    $$REPO_ROOT/tests/console/test_fullscreen_control_bar_wiring.cpp \
    $$REPO_ROOT/tests/console/test_batch_job_progress.cpp \
    $$REPO_ROOT/tests/console/test_batch_job_store.cpp \
    $$REPO_ROOT/platform/qt/GpuExportProof.cpp \
    $$REPO_ROOT/tests/console/test_gpu_export_proof.cpp \
    $$REPO_ROOT/tests/console/test_cuda_reduced_recon_fallback_tex_nr.cpp \
    $$REPO_ROOT/tests/console/test_main_window_gpu_preview_policy.cpp \
    $$REPO_ROOT/tests/console/test_cpu_gl_upload_and_lut.cpp \
    $$REPO_ROOT/tests/console/test_wrong_test_selection.cpp \
    $$REPO_ROOT/src/processing/cube_lut.c

HEADERS += \
    $$REPO_ROOT/src/batch/ReceiptXmlWalk.h \
    $$REPO_ROOT/platform/qt/FpmNameValidator.h \
    $$REPO_ROOT/platform/qt/AtomicFileReplace.h \
    $$REPO_ROOT/platform/qt/SyncDownloadWaiter.h \
    $$REPO_ROOT/platform/qt/DownloadManager.h \
    $$REPO_ROOT/platform/qt/FocusPixelMapManager.h \
    $$REPO_ROOT/platform/qt/ProgramFolder.h \
    $$REPO_ROOT/platform/qt/Updater/Updater.h \
    $$REPO_ROOT/platform/qt/Updater/StartupUpdateCheck.h \
    $$REPO_ROOT/platform/qt/ModalPromptHold.h \
    $$REPO_ROOT/platform/qt/PromptGates.h \
    $$REPO_ROOT/platform/qt/TranscodeJobRunner.h \
    $$REPO_ROOT/platform/qt/GpuExportProof.h \
    $$REPO_ROOT/platform/qt/BatchWorkerPool.h \
    $$REPO_ROOT/platform/qt/BatchManager.h \
    $$REPO_ROOT/tests/common/minitest.h \
    $$REPO_ROOT/tests/common/selection_rows.h \
    $$REPO_ROOT/tests/common/test_artifacts.h \
    $$REPO_ROOT/tests/common/test_runtime.h \
    $$REPO_ROOT/tests/common/frame_compare.h \
    $$REPO_ROOT/tests/common/hash_helpers.h \
    $$REPO_ROOT/tests/common/repo_paths.h \
    $$REPO_ROOT/src/batch/BatchTypes.h \
    $$REPO_ROOT/src/batch/BatchRenderedVideoPlan.h \
    $$REPO_ROOT/src/batch/EnvFlags.h \
    $$REPO_ROOT/src/batch/BatchRunner.h \
    $$REPO_ROOT/src/batch/RawAspectStretchPolicy.h \
    $$REPO_ROOT/platform/qt/ClipLifecycleBarrier.h \
    $$REPO_ROOT/platform/qt/ExportDimensions.h \
    $$REPO_ROOT/platform/qt/ExportProcess.h \
    $$REPO_ROOT/platform/qt/DualIsoLevelSyncPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackFrameRange.h \
    $$REPO_ROOT/platform/qt/GpuWindowViewerInput.h \
    $$REPO_ROOT/platform/qt/ViewerDoubleClickPolicy.h \
    $$REPO_ROOT/platform/qt/OutputDirIdentity.h \
    $$REPO_ROOT/platform/qt/AutomationSettings.h \
    $$REPO_ROOT/platform/qt/HubHostPlaybackGuard.h \
    $$REPO_ROOT/platform/qt/ReceiptParityPaths.h \
    $$REPO_ROOT/platform/qt/PlaybackPrepPresentationPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackSlotRelease.h \
    $$REPO_ROOT/platform/qt/PlaybackPrepInFlightGate.h \
    $$REPO_ROOT/platform/qt/PlaybackPrepOwnership.h \
    $$REPO_ROOT/platform/qt/ClipOpenAbortPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackGatePolicy.h \
    $$REPO_ROOT/platform/qt/AsyncH2dCounterContract.h \
    $$REPO_ROOT/platform/qt/GpuWindowSwapTelemetry.h \
    $$REPO_ROOT/platform/qt/PlaybackFramePopulationPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackPresentedFrameIdentityTracker.h \
    $$REPO_ROOT/platform/qt/PlaybackDropFrameAdvancePolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackConformPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackSourceAdvanceTracker.h \
    $$REPO_ROOT/platform/qt/PlaybackAchievedScalePolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackScaleLabel.h \
    $$REPO_ROOT/platform/qt/PlaybackInfoLabelPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackBackendPolicy.h \
    $$REPO_ROOT/platform/qt/AppToggleSettings.h \
    $$REPO_ROOT/platform/qt/PlaybackLookaheadLoopPositionPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackFpsMeterPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackDecodeRenderOverlap.h \
    $$REPO_ROOT/platform/qt/GuiHopWaitSplit.h \
    $$REPO_ROOT/platform/qt/PlaybackNativePaceGuard.h \
    $$REPO_ROOT/platform/qt/PlaybackDueWake.h \
    $$REPO_ROOT/platform/qt/PlaybackRgb16ToRgb8.h \
    $$REPO_ROOT/platform/qt/PlaybackDueWakeSamples.h \
    $$REPO_ROOT/platform/qt/PlaybackPresentTrace.h \
    $$REPO_ROOT/platform/qt/PlaybackSwapInterval.h \
    $$REPO_ROOT/platform/qt/LookLabelPolicy.h \
    $$REPO_ROOT/platform/qt/ViewerIdlePolicy.h \
    $$REPO_ROOT/platform/qt/ViewerMouseRetrievalHook.h \
    $$REPO_ROOT/platform/qt/PlaybackScopesDuringPlayback.h \
    $$REPO_ROOT/platform/qt/PlaybackSlipHistogram.h \
    $$REPO_ROOT/platform/qt/PlaybackBlurUploadSplit.h \
    $$REPO_ROOT/platform/qt/PresentSetupSampleReader.h \
    $$REPO_ROOT/platform/qt/PlaybackTexturePresentSplit.h \
    $$REPO_ROOT/platform/qt/PlaybackStrideSampler.h \
    $$REPO_ROOT/platform/qt/PlaybackStartupSplit.h \
    $$REPO_ROOT/platform/qt/PlaybackAudioStartPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackAvSyncPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackAudioGate.h \
    $$REPO_ROOT/platform/qt/AudioWave.h \
    $$REPO_ROOT/platform/qt/PlaybackEnvFlags.h \
    $$REPO_ROOT/platform/qt/PlaybackAmazeOffloadPolicy.h \
    $$REPO_ROOT/platform/qt/WindowsFullscreenBorderPolicy.h \
    $$REPO_ROOT/platform/qt/LogLineField.h \
    $$REPO_ROOT/tests/console/log_line_field_fixture.h \
    $$REPO_ROOT/platform/qt/PlaybackWorkerJoin.h \
    $$REPO_ROOT/platform/qt/PlaybackFirstPresentIdentity.h \
    $$REPO_ROOT/platform/qt/PlaybackRoutePrewarmPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackRouteStagedSlotPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackReconWarmRunPolicy.h \
    $$REPO_ROOT/platform/qt/ResizeStillDrawingWait.h \
    $$REPO_ROOT/platform/qt/ResizePlaybackPolicy.h \
    $$REPO_ROOT/platform/qt/SmokeWindowToggleSchedule.h \
    $$REPO_ROOT/platform/qt/PlaybackGpuClockKickPolicy.h \
    $$REPO_ROOT/platform/qt/GpuTexturePresentAvailabilityPolicy.h \
    $$REPO_ROOT/platform/qt/GpuPlaybackReconScaleEligibilityPolicy.h \
    $$REPO_ROOT/platform/qt/DisplayDeviceMapping.h \
    $$REPO_ROOT/tools/gpu/backend/igpu_launch_timing_format.h \
    $$REPO_ROOT/tools/gpu/backend/igpu_launch_budget.h \
    $$REPO_ROOT/platform/qt/GpuFieldTelemetryCore.h \
    $$REPO_ROOT/platform/qt/GpuDeviceLossBreakerCore.h \
    $$REPO_ROOT/platform/qt/VisualCaptureSourceDifference.h \
    $$REPO_ROOT/platform/qt/VisualCaptureSourceGuard.h \
    $$REPO_ROOT/platform/qt/FullscreenControlBarPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackAutoHideEditPanelPolicy.h \
    $$REPO_ROOT/platform/qt/LookAssistFlavorUiLabels.h \
    $$REPO_ROOT/platform/qt/MainWindowGpuPreviewPolicy.h \
    $$REPO_ROOT/platform/qt/GpuImageUploadPolicy.h \
    $$REPO_ROOT/src/processing/cube_lut.h \
    $$REPO_ROOT/src/batch/DebayerAdvisor.h \
    $$REPO_ROOT/platform/qt/GpuGlComputeContext.h \
    $$REPO_ROOT/platform/qt/GpuGlComputeAmaze.h \
    $$REPO_ROOT/platform/qt/GpuGlComputeRecon.h

win32 {
    QMAKE_CFLAGS += -fopenmp
    QMAKE_CXXFLAGS += -fopenmp
    LIBS += -llibgomp-1
}
unix:!macx {
    QMAKE_CFLAGS += -fopenmp
    QMAKE_CXXFLAGS += -fopenmp
    LIBS += -lgomp
}

RESOURCES += \
    $$REPO_ROOT/src/batch/DebayerAdvisor.qrc

win32{
    WINDOWS_TEST_RUNTIME_DEPLOY = $$relative_path($$REPO_ROOT/tools/testing/deploy-windows-test-runtime.ps1, $$OUT_PWD)
    QMAKE_POST_LINK += powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $$WINDOWS_TEST_RUNTIME_DEPLOY -TargetDir release -QtBinDir $$[QT_INSTALL_BINS] -ExeName console_tests.exe $$escape_expand(\n\t)
}
