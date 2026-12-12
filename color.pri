# Shared OCIO colour module. Prefer system packages; OMACOLOR_PREFIX may
# point at a locally built/extracted dependency prefix for development.
OMACOLOR_PREFIX = $$(OMACOLOR_PREFIX)
isEmpty(OMACOLOR_PREFIX):!packagesExist(OpenColorIO):exists($$PWD/build-deps/usr/include/OpenColorIO/OpenColorIO.h): OMACOLOR_PREFIX = $$PWD/build-deps/usr
!isEmpty(OMACOLOR_PREFIX) {
    INCLUDEPATH += $$OMACOLOR_PREFIX/include
    LIBS += -L$$OMACOLOR_PREFIX/lib -lOpenColorIO -llcms2
    QMAKE_LFLAGS += -Wl,--disable-new-dtags
    QMAKE_RPATHDIR += $$OMACOLOR_PREFIX/lib
} else {
    CONFIG += link_pkgconfig
    PKGCONFIG += OpenColorIO lcms2
}
HEADERS += $$PWD/src/color/colorpipeline.h
SOURCES += $$PWD/src/color/colorpipeline.cpp
RESOURCES += $$PWD/assets/color/color.qrc
