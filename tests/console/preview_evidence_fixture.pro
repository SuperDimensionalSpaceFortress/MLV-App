include(../common/test_defaults.pri)

# GPU-PREVIEW-PRESENTATION-RUNTIME-1: drives the app's preview evidence writer (linked unchanged) through scripted
# presentation sequences; tools/repo_hygiene/test_preview_presentation_runtime.py feeds its output to the producer.
QT += core
QT -= gui

TEMPLATE = app
TARGET = preview_evidence_fixture

SOURCES += $$REPO_ROOT/tests/console/preview_evidence_fixture.cpp \
           $$REPO_ROOT/platform/qt/PreviewPresentationEvidence.cpp
HEADERS += $$REPO_ROOT/platform/qt/PreviewPresentationEvidence.h
