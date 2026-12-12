# The Skia viewport engine. Arch has no Skia development
# package, so the library is built from source beside the app by
# tools/build-skia.sh into $SKIA_DIR/out/Release (default
# ~/Projects/skia). When it is there the app links it statically and the
# viewport renders through it; when it is not, everything builds and runs
# on the Qt renderer alone. Set NO_SKIA=1 to force the Qt-only build.
SKIA_DIR = $$(SKIA_DIR)
SKIA_OUT = $$(SKIA_OUT)
SKIA_VULKAN_OUT = $$(SKIA_VULKAN_OUT)
# Prefer the F32 backend under build-deps when it is there. An SDK chosen
# through SKIA_DIR, SKIA_OUT or SKIA_VULKAN_OUT takes precedence.
isEmpty(SKIA_DIR):isEmpty(SKIA_OUT):isEmpty(SKIA_VULKAN_OUT):exists($$PWD/build-deps/skia-rgb-f32/omavector-skia-build.json) {
    SKIA_DIR = $$PWD/build-deps/skia-rgb-f32-source
    SKIA_VULKAN_OUT = $$PWD/build-deps/skia-rgb-f32
}
isEmpty(SKIA_DIR): SKIA_DIR = $$(HOME)/Projects/skia
isEmpty(SKIA_VULKAN_OUT): SKIA_VULKAN_OUT = $$PWD/build-deps/skia-vulkan
isEmpty(SKIA_OUT) {
    exists($$SKIA_VULKAN_OUT/omavector-skia-revision.txt): SKIA_OUT = $$SKIA_VULKAN_OUT
    else: SKIA_OUT = $$SKIA_DIR/out/Release
}
NO_SKIA = $$(NO_SKIA)
!isEmpty(NO_SKIA) {
    message("NO_SKIA set: building with the Qt renderer only")
} else:exists($$SKIA_OUT/libskia.a) {
    DEFINES += HAVE_SKIA
    isEmpty(NO_CANVAS_GPU):exists($$SKIA_OUT/omavector-skia-revision.txt) {
        DEFINES += HAVE_SKIA_VULKAN SK_GANESH SK_VULKAN
        message("Vulkan artwork rendering enabled")
    }
    INCLUDEPATH += $$SKIA_DIR
    CONFIG += link_pkgconfig
    PKGCONFIG += freetype2 harfbuzz libpng libjpeg libwebp zlib expat
    LIBS += -Wl,--start-group $$files($$SKIA_OUT/*.a) -Wl,--end-group
    LIBS += -lwebpdemux -lwebpmux -licuuc -lfontconfig -lGL -lpthread -ldl
    message("Skia viewport engine: $$SKIA_OUT")
} else {
    message("Skia not found at $$SKIA_OUT: building with the Qt renderer only (tools/build-skia.sh builds it)")
}
