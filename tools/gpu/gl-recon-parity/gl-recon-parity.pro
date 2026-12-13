QT += gui opengl
CONFIG += console c++17 release
CONFIG -= app_bundle
ROOT = $$PWD/../../../platform/qt
INCLUDEPATH += $$ROOT
SOURCES += main.cpp $$ROOT/GpuGlComputeRecon.cpp $$ROOT/GpuGlComputeContext.cpp
win32:LIBS += -lopengl32
