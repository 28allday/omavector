TEMPLATE = app
TARGET = omavector
CONFIG += release
DEFINES += OMAVECTOR_VERSION=\\\"0.2.3\\\"
include(application.pri)
SOURCES += src/main.cpp
