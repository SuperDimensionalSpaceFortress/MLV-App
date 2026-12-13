QT += gui opengl
DEFINES += MLVAPP_GL_RECON_PARITY_PROBE
CONFIG += console c++17 release
CONFIG -= app_bundle
ROOT = $$PWD/../../../platform/qt
INCLUDEPATH += $$ROOT
SOURCES += main.cpp scalar_amaze.c $$ROOT/GpuGlComputeAmaze.cpp $$ROOT/GpuGlComputeRecon.cpp $$ROOT/GpuGlComputeContext.cpp
win32:LIBS += -lopengl32
