TEMPLATE = app
TARGET = generate-canvas-shaders
QT += core gui
CONFIG += c++17 console
CONFIG -= app_bundle
INCLUDEPATH += ../src
SOURCES += generate-canvas-shaders.cpp ../src/core/readbudget.cpp
include(../color.pri)
