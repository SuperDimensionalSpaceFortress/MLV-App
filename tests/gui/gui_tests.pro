include(../common/test_defaults.pri)

QT += core gui widgets testlib opengl openglwidgets

TEMPLATE = app
CONFIG += testcase
TARGET = gui_tests

# GpuDisplayWindow.cpp's swap telemetry calls mlv_stage_timing_now(), whose non-QPC fallback is omp_get_wtime();
# the app links libgomp in MLVApp.pro, gui_tests must too (hosted Windows GUI Pilot link failure on #159/#161).
win32: LIBS += -llibgomp-1 -lole32
# tests/pipeline/curve_engine_faults.cpp defines these, so the paint code of the curve widgets can run out of memory.
win32: QMAKE_LFLAGS += -Wl,--wrap=malloc -Wl,--wrap=free -Wl,--wrap=_Znwy -Wl,--wrap=processingSetGCurve -Wl,--wrap=processingSetHueVsCurves

SOURCES += \
    $$REPO_ROOT/src/processing/cube_lut.c \
    $$REPO_ROOT/src/processing/interpolation/spline_helper.cpp \
    $$REPO_ROOT/src/processing/interpolation/cosine_interpolation.c \
    $$REPO_ROOT/platform/qt/ColorToolButton.cpp \
    $$REPO_ROOT/platform/qt/Curves.cpp \
    $$REPO_ROOT/platform/qt/HueVsDiagram.cpp \
    $$REPO_ROOT/platform/qt/ReceiptSettings.cpp \
    $$REPO_ROOT/platform/qt/GpuDebayer.cpp \
    $$REPO_ROOT/platform/qt/GpuPreviewProcessing.cpp \
    $$REPO_ROOT/platform/qt/GpuGlComputeContext.cpp \
    $$REPO_ROOT/platform/qt/GpuGlComputeAmaze.cpp \
    $$REPO_ROOT/platform/qt/GpuGlComputeRecon.cpp \
    $$REPO_ROOT/platform/qt/GpuDisplayWindow.cpp \
    $$REPO_ROOT/platform/qt/LookLabelOverlay.cpp \
    $$REPO_ROOT/platform/qt/GpuDisplayViewport.cpp \
    $$REPO_ROOT/platform/qt/Histogram.cpp \
    $$REPO_ROOT/platform/qt/ScopesLabel.cpp \
    $$REPO_ROOT/platform/qt/VectorScope.cpp \
    $$REPO_ROOT/platform/qt/WaveFormMonitor.cpp \
    $$REPO_ROOT/tests/common/hash_helpers.cpp \
    $$REPO_ROOT/tests/common/image_regression.cpp \
    $$REPO_ROOT/tests/common/repo_paths.cpp \
    $$REPO_ROOT/tests/gui/raw_processing_gpu_preview_stubs.cpp \
    $$REPO_ROOT/tests/gui/gpu_field_telemetry_stub.cpp \
    $$REPO_ROOT/tests/gui/curve_engine_recorder.cpp \
    $$REPO_ROOT/tests/pipeline/curve_engine_faults.cpp \
    $$REPO_ROOT/tests/gui/test_gui_smoke.cpp \
    $$REPO_ROOT/platform/qt/FullscreenControlBar.cpp \
    $$REPO_ROOT/platform/qt/GraphicsZoomView.cpp \
    $$REPO_ROOT/platform/qt/ToggleSettingsDialog.cpp

HEADERS += \
    $$REPO_ROOT/src/processing/cube_lut.h \
    $$REPO_ROOT/src/processing/ThreadExitCache.h \
    $$REPO_ROOT/platform/qt/ColorToolButton.h \
    $$REPO_ROOT/platform/qt/Curves.h \
    $$REPO_ROOT/platform/qt/HueVsDiagram.h \
    $$REPO_ROOT/platform/qt/ReceiptSettings.h \
    $$REPO_ROOT/tests/common/curve_text_cases.h \
    $$REPO_ROOT/tests/gui/curve_engine_recorder.h \
    $$REPO_ROOT/tests/pipeline/curve_engine_faults.h \
    $$REPO_ROOT/platform/qt/Debayered16ReconReusePolicy.h \
    $$REPO_ROOT/platform/qt/GpuDebayer.h \
    $$REPO_ROOT/platform/qt/GpuPreviewProcessing.h \
    $$REPO_ROOT/platform/qt/DualIsoPatternMapping.h \
    $$REPO_ROOT/platform/qt/GpuGlComputeContext.h \
    $$REPO_ROOT/platform/qt/GpuGlComputeAmaze.h \
    $$REPO_ROOT/platform/qt/GpuGlComputeRecon.h \
    $$REPO_ROOT/platform/qt/GpuDisplayWindow.h \
    $$REPO_ROOT/platform/qt/GpuWindowViewerInput.h \
    $$REPO_ROOT/platform/qt/GpuWindowViewerInputForwarder.h \
    $$REPO_ROOT/platform/qt/ViewerDoubleClickPolicy.h \
    $$REPO_ROOT/platform/qt/ViewerDoubleClickFilter.h \
    $$REPO_ROOT/platform/qt/LookLabelOverlay.h \
    $$REPO_ROOT/platform/qt/LookLabelPolicy.h \
    $$REPO_ROOT/platform/qt/RawLevelsAutoButton.h \
    $$REPO_ROOT/platform/qt/ViewerIdlePolicy.h \
    $$REPO_ROOT/platform/qt/ViewerCursorSurfaces.h \
    $$REPO_ROOT/platform/qt/ViewerMouseRetrievalHook.h \
    $$REPO_ROOT/platform/qt/GpuDisplayViewport.h \
    $$REPO_ROOT/platform/qt/Histogram.h \
    $$REPO_ROOT/platform/qt/MainWindowGpuPreviewPolicy.h \
    $$REPO_ROOT/platform/qt/PlayerShortcutBinding.h \
    $$REPO_ROOT/platform/qt/PlayerTransportToolbar.h \
    $$REPO_ROOT/platform/qt/ScopesLabel.h \
    $$REPO_ROOT/platform/qt/VectorScope.h \
    $$REPO_ROOT/platform/qt/WaveFormMonitor.h \
    $$REPO_ROOT/platform/qt/ZebraThresholds.h \
    $$REPO_ROOT/src/batch/RawAspectStretchPolicy.h \
    $$REPO_ROOT/tests/common/hash_helpers.h \
    $$REPO_ROOT/tests/common/image_regression.h \
    $$REPO_ROOT/tests/common/repo_paths.h \
    $$REPO_ROOT/tests/common/test_runtime.h \
    $$REPO_ROOT/platform/qt/FullscreenControlBarPolicy.h \
    $$REPO_ROOT/platform/qt/FullscreenControlBar.h \
    $$REPO_ROOT/platform/qt/GraphicsZoomView.h \
    $$REPO_ROOT/platform/qt/WindowsFullscreenBorderPolicy.h \
    $$REPO_ROOT/platform/qt/AppToggleSettings.h \
    $$REPO_ROOT/platform/qt/ToggleSettingsDialog.h \
    $$REPO_ROOT/tests/gui/look_label_lift_view_check.h
