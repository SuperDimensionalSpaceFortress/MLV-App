include(../common/test_defaults.pri)

QT += core gui opengl
# test_look_assist_sampler_process.cpp counts file lookups through a QAbstractFileEngineHandler
win32:greaterThan(QT_MAJOR_VERSION, 5): QT += core-private

TEMPLATE = app
TARGET = pipeline_tests

DEFINES += STDOUT_SILENT

# Compile video_mlv.c's real JPEG2000 frame-read branch into the test binary so
# the upstream-sync hardening regressions run the production lines rather than
# the "codec not enabled" stub. The ojph_* codec entry points video_mlv.c calls
# come from tests/pipeline/ojph_decoder_test_stub.cpp, which is the only thing
# replaced. See that file for why (and r9 below for the real codec beside it).
DEFINES += ENABLE_JPEG2K

# PLAYBACK-SOURCE-FRAME-IDENTITY-1 r9: the JPEG2K source identity is the DECODED picture, so a real codestream must go
# through the real decoder. OpenJPH is linked as MLVApp.pro links it (same source list, same AVX/AVX2/AVX512 and WASM
# exclusions), plus SSSE3 excluded because this build's C++ flags have no -mssse3 (OpenJPH then selects its generic block
# decoder, as it does at run time on a CPU without SSSE3). The product wrapper is compiled only through
# tests/pipeline/ojph_real_codec.cpp, under ojph_real_* names, so the stub keeps the ojph_* names (OjphRealCodecScope).
DEFINES += OJPH_DISABLE_AVX512 OJPH_DISABLE_AVX2 OJPH_DISABLE_AVX OJPH_DISABLE_SSSE3
OPENJPH = $$REPO_ROOT/src/mlv/OpenJPH
INCLUDEPATH += $$OPENJPH $$OPENJPH/openjph $$OPENJPH/codestream $$OPENJPH/coding $$OPENJPH/transform $$OPENJPH/others
SOURCES += \
    $$files($$OPENJPH/codestream/*.cpp) \
    $$files($$OPENJPH/coding/*.cpp) \
    $$files($$OPENJPH/transform/*.cpp) \
    $$files($$OPENJPH/others/*.cpp) \
    $$OPENJPH/others/ojph_mem_c.c \
    $$REPO_ROOT/tests/pipeline/ojph_real_codec.cpp
SOURCES -= \
    $$OPENJPH/codestream/ojph_codestream_wasm.cpp \
    $$OPENJPH/coding/ojph_block_decoder_wasm.cpp \
    $$OPENJPH/coding/ojph_block_decoder_avx2.cpp \
    $$OPENJPH/coding/ojph_block_decoder_ssse3.cpp \
    $$OPENJPH/coding/ojph_block_encoder_avx2.cpp \
    $$OPENJPH/coding/ojph_block_encoder_avx512.cpp \
    $$OPENJPH/transform/ojph_colour_wasm.cpp \
    $$OPENJPH/transform/ojph_colour_avx.cpp \
    $$OPENJPH/transform/ojph_colour_avx2.cpp \
    $$OPENJPH/transform/ojph_transform_wasm.cpp \
    $$OPENJPH/transform/ojph_transform_avx.cpp \
    $$OPENJPH/transform/ojph_transform_avx2.cpp \
    $$OPENJPH/transform/ojph_transform_avx512.cpp \
    $$OPENJPH/codestream/ojph_codestream_avx.cpp \
    $$OPENJPH/codestream/ojph_codestream_avx2.cpp

SOURCES += \
    $$REPO_ROOT/tests/common/test_artifacts.cpp \
    $$REPO_ROOT/tests/common/frame_compare.cpp \
    $$REPO_ROOT/tests/common/hash_helpers.cpp \
    $$REPO_ROOT/tests/common/repo_paths.cpp \
    $$REPO_ROOT/platform/qt/CrashForensics.cpp \
    $$REPO_ROOT/platform/qt/Phase3Breadcrumbs.cpp \
    $$REPO_ROOT/platform/qt/Phase3Checksums.cpp \
    $$REPO_ROOT/platform/qt/Phase3Mode.cpp \
    $$REPO_ROOT/platform/qt/Phase3StageTelemetry.cpp \
    $$REPO_ROOT/src/debug/ForceSingleThread.cpp \
    $$REPO_ROOT/src/debug/FrameChecksum.cpp \
    $$REPO_ROOT/src/debug/StageTimingCsvSink.cpp \
    $$REPO_ROOT/platform/qt/GpuDebayer.cpp \
    $$REPO_ROOT/platform/qt/GpuFieldTelemetry.cpp \
    $$REPO_ROOT/platform/qt/GpuDeviceLossBreaker.cpp \
    $$REPO_ROOT/platform/qt/GpuCardIdentity.cpp \
    $$REPO_ROOT/platform/qt/PlaybackBackend.cpp \
    $$REPO_ROOT/platform/qt/GpuPreviewProcessing.cpp \
    $$REPO_ROOT/platform/qt/PlaybackPrepCpuRoute.cpp \
    $$REPO_ROOT/platform/qt/ReceiptSettings.cpp \
    $$REPO_ROOT/src/debayer/amaze_demosaic.c \
    $$REPO_ROOT/src/debayer/debayer.c \
    $$REPO_ROOT/src/debayer/conv.c \
    $$REPO_ROOT/src/debayer/basic.c \
    $$REPO_ROOT/src/debayer/ahdOld.c \
    $$REPO_ROOT/src/debayer/wb_conversion.c \
    $$REPO_ROOT/src/ca_correct/CA_correct_RT.c \
    $$REPO_ROOT/src/matrix/matrix.c \
    $$REPO_ROOT/src/mlv/frame_caching.c \
    $$REPO_ROOT/src/mlv/pipeline_stage_capture.c \
    $$REPO_ROOT/src/mlv/video_mlv.c \
    $$REPO_ROOT/src/mlv/video_mlv_misc.c \
    $$REPO_ROOT/src/mlv/audio_mlv.c \
    $$REPO_ROOT/src/mlv/liblj92/lj92.c \
    $$REPO_ROOT/src/mlv/camid/camera_id.c \
    $$REPO_ROOT/src/mlv/mcraw/mcraw.c \
    $$REPO_ROOT/src/mlv/mcraw/cJSON.c \
    $$REPO_ROOT/src/mlv/mcraw/RawData.cpp \
    $$REPO_ROOT/src/mlv/mcraw/RawData_Legacy.cpp \
    $$REPO_ROOT/src/mlv/llrawproc/llrawproc.c \
    $$REPO_ROOT/src/mlv/llrawproc/pixelproc.c \
    $$REPO_ROOT/src/mlv/llrawproc/stripes.c \
    $$REPO_ROOT/src/mlv/llrawproc/patternnoise.c \
    $$REPO_ROOT/src/mlv/llrawproc/chroma_smooth.c \
    $$REPO_ROOT/src/mlv/llrawproc/hist.c \
    $$REPO_ROOT/src/mlv/llrawproc/darkframe.c \
    $$REPO_ROOT/src/mlv/llrawproc/dualiso.c \
    $$REPO_ROOT/src/processing/raw_processing.c \
    $$REPO_ROOT/src/processing/playback_downsample.c \
    $$REPO_ROOT/src/processing/blur_threaded.c \
    $$REPO_ROOT/src/processing/filter/filter.c \
    $$REPO_ROOT/src/processing/filter/genann/genann.c \
    $$REPO_ROOT/src/processing/cube_lut.c \
    $$REPO_ROOT/src/processing/denoiser/denoiser_2d_median.c \
    $$REPO_ROOT/src/processing/interpolation/spline_helper.cpp \
    $$REPO_ROOT/src/processing/interpolation/cosine_interpolation.c \
    $$REPO_ROOT/src/processing/rbfilter/rbf_wrapper.cpp \
    $$REPO_ROOT/src/processing/rbfilter/RBFilterPlain.cpp \
    $$REPO_ROOT/src/processing/sobel/sobel.c \
    $$REPO_ROOT/src/processing/cafilter/ColorAberrationCorrection.c \
    $$REPO_ROOT/src/processing/tinyexpr/tinyexpr.c \
    $$REPO_ROOT/src/dng/dng.c \
    $$REPO_ROOT/src/dng/dng_reader.c \
    $$REPO_ROOT/platform/mlv_blender/MLVBlender.c \
    $$REPO_ROOT/src/batch/BatchLogger.cpp \
    $$REPO_ROOT/src/batch/BatchProgressJson.cpp \
    $$REPO_ROOT/src/batch/BatchJob.cpp \
    $$REPO_ROOT/src/batch/BatchContext.cpp \
    $$REPO_ROOT/src/batch/BatchPrompts.cpp \
    $$REPO_ROOT/src/batch/CdngSequenceExport.cpp \
    $$REPO_ROOT/src/batch/BatchRunner.cpp \
    $$REPO_ROOT/src/batch/BatchRenderedVideoPlan.cpp \
    $$REPO_ROOT/src/batch/ReceiptLoader.cpp \
    $$REPO_ROOT/src/batch/LookAssistAnalysis.cpp \
    $$REPO_ROOT/src/batch/ReceiptApplier.cpp \
    $$REPO_ROOT/src/batch/RawLevelsValidator.cpp \
    $$REPO_ROOT/tests/pipeline/test_raw_levels_pipeline.cpp \
    $$REPO_ROOT/tests/pipeline/test_bw_level_invariants_rows.cpp \
    $$REPO_ROOT/src/batch/ReceiptGradeApplier.cpp \
    $$REPO_ROOT/src/librtprocess/src/include/librtprocesswrapper.cpp \
    $$REPO_ROOT/src/librtprocess/src/demosaic/ahd.cc \
    $$REPO_ROOT/src/librtprocess/src/demosaic/amaze.cc \
    $$REPO_ROOT/src/librtprocess/src/demosaic/bayerfast.cc \
    $$REPO_ROOT/src/librtprocess/src/demosaic/border.cc \
    $$REPO_ROOT/src/librtprocess/src/demosaic/dcb.cc \
    $$REPO_ROOT/src/librtprocess/src/demosaic/hphd.cc \
    $$REPO_ROOT/src/librtprocess/src/demosaic/igv.cc \
    $$REPO_ROOT/src/librtprocess/src/demosaic/lmmse.cc \
    $$REPO_ROOT/src/librtprocess/src/demosaic/markesteijn.cc \
    $$REPO_ROOT/src/librtprocess/src/demosaic/rcd.cc \
    $$REPO_ROOT/src/librtprocess/src/demosaic/vng4.cc \
    $$REPO_ROOT/src/librtprocess/src/demosaic/xtransfast.cc \
    $$REPO_ROOT/src/librtprocess/src/postprocess/hilite_recon.cc \
    $$REPO_ROOT/src/librtprocess/src/preprocess/CA_correct.cc \
    $$REPO_ROOT/tests/pipeline/ojph_decoder_test_stub.cpp \
    $$REPO_ROOT/tests/pipeline/mlv_pipeline_fixture.cpp \
    $$REPO_ROOT/tests/pipeline/backend_parametric_fixture.cpp \
    $$REPO_ROOT/tests/pipeline/test_main.cpp \
    $$REPO_ROOT/tests/pipeline/test_dual_iso_pipeline.cpp \
    $$REPO_ROOT/tests/pipeline/test_dual_iso_vertical_stripes.cpp \
    $$REPO_ROOT/tests/pipeline/test_async_preupload_pipeline.cpp \
    $$REPO_ROOT/tests/pipeline/test_gpu_preview_processing.cpp \
    $$REPO_ROOT/tests/pipeline/test_backend_parametric_shell.cpp \
    $$REPO_ROOT/tests/pipeline/test_backend_parametric_debayer_shell.cpp \
    $$REPO_ROOT/tests/pipeline/test_processing_filters.cpp \
    $$REPO_ROOT/tests/pipeline/test_playback_scaling.cpp \
    $$REPO_ROOT/tests/pipeline/test_crash_forensics.cpp \
    $$REPO_ROOT/tests/pipeline/test_playback_backend_apply.cpp \
    $$REPO_ROOT/tests/pipeline/test_playback_backend_dll_search.cpp \
    $$REPO_ROOT/tests/pipeline/test_phase3_infrastructure.cpp \
    $$REPO_ROOT/tests/pipeline/test_batch_render_stage_timing.cpp \
    $$REPO_ROOT/tests/pipeline/test_dual_iso_applied_stage_log.cpp \
    $$REPO_ROOT/tests/pipeline/test_upstream_sync_hardening.cpp \
    $$REPO_ROOT/tests/pipeline/test_phase3_parity.cpp \
    $$REPO_ROOT/tests/pipeline/test_cdng_sequence_export.cpp \
    $$REPO_ROOT/tests/pipeline/test_batch_runner_cli.cpp \
    $$REPO_ROOT/tests/pipeline/test_look_assist_fixture_scene.cpp \
    $$REPO_ROOT/tests/pipeline/test_look_assist_wb_gate_probe.cpp \
    $$REPO_ROOT/tests/pipeline/test_repo_root_pin.cpp \
    $$REPO_ROOT/tests/pipeline/test_look_assist_fixture_neutral_probe.cpp \
    $$REPO_ROOT/tests/pipeline/test_look_assist_flavors.cpp \
    $$REPO_ROOT/tests/pipeline/test_export_rendered_look_assist_grade.cpp \
    $$REPO_ROOT/tests/pipeline/test_look_assist_flavor_distinctness.cpp \
    $$REPO_ROOT/tests/pipeline/test_sh_frame_state_proxy.cpp \
    $$REPO_ROOT/tests/pipeline/test_look_assist_analysis_render_race.cpp \
    $$REPO_ROOT/tests/pipeline/test_look_assist_analysis_thread_identity.cpp \
    $$REPO_ROOT/tests/pipeline/test_look_assist_sampler_process.cpp \
    $$REPO_ROOT/tests/pipeline/test_raw_uint16_prefetch_ring.cpp \
    $$REPO_ROOT/tests/pipeline/test_corrupt_frame_playback.cpp \
    $$REPO_ROOT/tests/pipeline/test_cache_thread_detach.cpp \
    $$REPO_ROOT/tests/pipeline/test_mcraw_decoder_throw.cpp \
    $$REPO_ROOT/tests/pipeline/test_raw_uint16_prefetch_parallel.cpp \
    $$REPO_ROOT/tests/pipeline/test_cpu_dualiso_preview_scale.cpp \
    $$REPO_ROOT/tests/pipeline/test_gpu_dualiso_preview_scale.cpp \
    $$REPO_ROOT/tests/pipeline/test_debayered16_recon_reuse.cpp \
    $$REPO_ROOT/tests/pipeline/test_debayered16_honour_scale.cpp \
    $$REPO_ROOT/tests/pipeline/test_playback_hq_avir_quality.cpp \
    $$REPO_ROOT/tests/pipeline/test_playback_prep_worker.cpp \
    $$REPO_ROOT/tests/pipeline/test_prep_pointwise_fast.cpp \
    $$REPO_ROOT/tests/pipeline/test_gpu_field_telemetry_capture.cpp \
    $$REPO_ROOT/tests/pipeline/test_gpu_playback_recon_preload.cpp \
    $$REPO_ROOT/tests/pipeline/test_gpu_device_loss_selfheal.cpp \
    $$REPO_ROOT/tests/pipeline/test_visual_capture_source_hash.cpp \
    $$REPO_ROOT/tests/pipeline/test_dualiso_gpu_split_timing.cpp \
    $$REPO_ROOT/tests/pipeline/test_dualiso_gpu_configure_cache.cpp \
    $$REPO_ROOT/tests/pipeline/test_dualiso_amaze_partition.cpp \
    $$REPO_ROOT/tests/pipeline/test_dualiso_static_ev_lut.cpp \
    $$REPO_ROOT/tests/pipeline/test_pixelproc_ev_lut.cpp \
    $$REPO_ROOT/tests/pipeline/test_dualiso_gpu_amaze_export.cpp \
    $$REPO_ROOT/tests/pipeline/test_lj92_pred1_reader.cpp \
    $$REPO_ROOT/tests/pipeline/curve_engine_faults.cpp \
    $$REPO_ROOT/tests/pipeline/test_receipt_grade_engine.cpp \
    $$REPO_ROOT/tests/pipeline/test_receipt_grade_masks.cpp \
    $$REPO_ROOT/src/batch/DebayerAdvisor.cpp \
    $$REPO_ROOT/src/batch/DebayerAdvisorClip.cpp \
    $$REPO_ROOT/tests/pipeline/test_debayer_advisor_fixture.cpp \
    $$REPO_ROOT/tests/pipeline/test_look_assist_dynamic_pipeline.cpp \
    $$REPO_ROOT/tests/pipeline/test_wrong_test_selection.cpp \
    $$REPO_ROOT/tests/pipeline/test_hdr_clip_probe.cpp

RESOURCES += \
    $$REPO_ROOT/src/batch/DebayerAdvisor.qrc

HEADERS += \
    $$REPO_ROOT/src/batch/ReceiptXmlWalk.h \
    $$REPO_ROOT/src/processing/ThreadExitCache.h \
    $$REPO_ROOT/platform/qt/Debayered16ReconReusePolicy.h \
    $$REPO_ROOT/tests/common/minitest.h \
    $$REPO_ROOT/tests/common/selection_rows.h \
    $$REPO_ROOT/tests/common/test_artifacts.h \
    $$REPO_ROOT/tests/common/test_runtime.h \
    $$REPO_ROOT/tests/common/frame_compare.h \
    $$REPO_ROOT/tests/common/hash_helpers.h \
    $$REPO_ROOT/tests/common/repo_paths.h \
    $$REPO_ROOT/platform/qt/CrashForensics.h \
    $$REPO_ROOT/platform/qt/Phase3Breadcrumbs.h \
    $$REPO_ROOT/platform/qt/Phase3Checksums.h \
    $$REPO_ROOT/platform/qt/Phase3Mode.h \
    $$REPO_ROOT/platform/qt/Phase3StageTelemetry.h \
    $$REPO_ROOT/src/debug/ForceSingleThread.h \
    $$REPO_ROOT/src/debug/FrameChecksum.h \
    $$REPO_ROOT/src/debug/StageTimingCsvSink.h \
    $$REPO_ROOT/platform/qt/GpuDebayer.h \
    $$REPO_ROOT/platform/qt/GpuFieldTelemetry.h \
    $$REPO_ROOT/platform/qt/GpuFieldTelemetryCore.h \
    $$REPO_ROOT/platform/qt/GpuDeviceLossBreaker.h \
    $$REPO_ROOT/platform/qt/GpuDeviceLossBreakerCore.h \
    $$REPO_ROOT/platform/qt/GpuCardIdentity.h \
    $$REPO_ROOT/platform/qt/AutomationSettings.h \
    $$REPO_ROOT/platform/qt/DetachedThread.h \
    $$REPO_ROOT/platform/qt/PlaybackBackend.h \
    $$REPO_ROOT/platform/qt/PlaybackBackendPolicy.h \
    $$REPO_ROOT/platform/qt/HdrClipProbe.h \
    $$REPO_ROOT/platform/qt/GpuPreviewProcessing.h \
    $$REPO_ROOT/platform/qt/PlaybackPrepCpuRoute.h \
    $$REPO_ROOT/platform/qt/GpuPreviewHostRoute.h \
    $$REPO_ROOT/platform/qt/PlaybackReconWarmRunPolicy.h \
    $$REPO_ROOT/platform/qt/PlaybackReconWarmRun.h \
    $$REPO_ROOT/tests/pipeline/ojph_decoder_test_stub.h \
    $$REPO_ROOT/tests/pipeline/ojph_real_codec.h \
    $$REPO_ROOT/tests/pipeline/mlv_pipeline_fixture.h \
    $$REPO_ROOT/tests/pipeline/curve_engine_faults.h \
    $$REPO_ROOT/tests/pipeline/corrupt_clip_fixture.h \
    $$REPO_ROOT/tests/pipeline/dualiso_mesh_metrics.h \
    $$REPO_ROOT/tests/pipeline/dualiso_alias_gauss_saturation_fixture.h \
    $$REPO_ROOT/tests/pipeline/backend_parametric_fixture.h \
    $$REPO_ROOT/tests/pipeline/playback_path_test_state.h \
    $$REPO_ROOT/platform/qt/DynamicLookAssistSampler.h \
    $$REPO_ROOT/platform/qt/DynamicLookAssistDelivery.h \
    $$REPO_ROOT/platform/qt/DynamicLookAssistProcess.h \
    $$REPO_ROOT/platform/qt/DynamicLookAssistRequest.h \
    $$REPO_ROOT/platform/qt/DynamicLookAssistSource.h \
    $$REPO_ROOT/tests/pipeline/look_assist_sampler_test_child.h \
    $$REPO_ROOT/src/batch/BatchRenderedVideoPlan.h \
    $$REPO_ROOT/src/batch/CdngSequenceExport.h \
    $$REPO_ROOT/src/batch/DebayerAdvisor.h \
    $$REPO_ROOT/src/batch/DebayerAdvisorClip.h

win32{
    QMAKE_CFLAGS_RELEASE -= -O2
    QMAKE_CFLAGS_RELEASE += -O3
    QMAKE_CXXFLAGS_RELEASE -= -O2
    QMAKE_CXXFLAGS_RELEASE += -O3
    QMAKE_CFLAGS += -O3 -fopenmp -mssse3 -msse3 -msse2 -msse -D_FILE_OFFSET_BITS=64 -std=c99 -ftree-vectorize
    LIBS += -llibgomp-1
    # dbghelp: CrashForensics links MiniDumpWriteDump via dbghelp.
    LIBS += -ldbghelp
    QMAKE_CXXFLAGS += -fopenmp -std=c++17 -ftree-vectorize
    # test_cache_thread_detach.cpp defines the __wrap_ functions: its seam in add_mlv_cache_thread's own pthread calls.
    QMAKE_LFLAGS += -Wl,--wrap=pthread_create -Wl,--wrap=pthread_attr_init -Wl,--wrap=pthread_attr_setdetachstate
    # curve_engine_faults.cpp defines these: malloc and operator new can refuse one request, the hue setter is recorded.
    # Its operator new (_Znwy) also asks test_mcraw_decoder_throw.cpp, so one program holds one definition.
    QMAKE_LFLAGS += -Wl,--wrap=malloc -Wl,--wrap=_Znwy -Wl,--wrap=processingSetHueVsCurves
    # test_mcraw_decoder_throw.cpp defines these: the copies of the processing settings, the thumbnail renders.
    QMAKE_LFLAGS += -Wl,--wrap=processingCloneForAnalysis -Wl,--wrap=processingFreeClone \
        -Wl,--wrap=get_area_average_downscale_thumnail_with_processing \
        -Wl,--wrap=get_area_average_downscale_thumnail_with_processing_cachefree \
        -Wl,--wrap=prepare_area_average_downscale_thumnail_source_cachefree \
        -Wl,--wrap=render_area_average_downscale_thumnail_from_prepared_rgb16 \
        -Wl,--wrap=get_area_average_downscale_thumnail -Wl,--wrap=get_area_average_downscale_raw_thumnail \
        -Wl,--wrap=get_fast_subsampled_raw_thumbnail -Wl,--wrap=findMlvWhiteBalanceAtAnalysisLevels
    WINDOWS_TEST_RUNTIME_DEPLOY = $$relative_path($$REPO_ROOT/tools/testing/deploy-windows-test-runtime.ps1, $$OUT_PWD)
    QMAKE_POST_LINK += powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $$WINDOWS_TEST_RUNTIME_DEPLOY -TargetDir release -QtBinDir $$[QT_INSTALL_BINS] $$escape_expand(\n\t)
}

linux-g++*{
    gcc {
        QMAKE_CFLAGS += -std=gnu99
    } else {
        QMAKE_CFLAGS += -std=c99
    }
    QMAKE_CFLAGS += -O3 -fopenmp -ftree-vectorize
    QMAKE_CXXFLAGS += -fopenmp -std=c++17 -ftree-vectorize
    LIBS += -lgomp
    equals(QT_ARCH, x86_64) {
        QMAKE_CFLAGS += -msse4.1 -mssse3 -msse3 -msse2 -msse
    }
}

macx{
    equals(QT_ARCH, x86_64) {
        QMAKE_CFLAGS += -fopenmp -ftree-vectorize
        QMAKE_CXXFLAGS += -fopenmp -std=c++17 -ftree-vectorize
        INCLUDEPATH += -I/usr/local/opt/llvm/include
        LIBS += -L/usr/local/opt/llvm/lib -lomp -L/usr/local/opt/openssl/lib -lssl
    }
    equals(QT_ARCH, arm64) {
        QMAKE_CFLAGS += -fopenmp -ftree-vectorize
        QMAKE_CXXFLAGS += -fopenmp -std=c++17 -ftree-vectorize
        INCLUDEPATH += -I/opt/homebrew/opt/llvm/include
        LIBS += -L/opt/homebrew/opt/llvm/lib -lomp -L/opt/homebrew/opt/llvm/lib/unwind -lunwind -L/opt/homebrew/opt/openssl/lib -lssl -L/opt/homebrew/opt/llvm/lib/c++ -lc++ -lc++abi
    }
}

include($$REPO_ROOT/platform/qt/avx_optin.pri)
