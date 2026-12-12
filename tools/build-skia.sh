#!/usr/bin/env sh
# Builds Skia from source into ~/Projects/skia (set SKIA_DIR to put it
# elsewhere). Arch has
# no Skia development package — only the .NET binding — so the library is
# built once here with the system FreeType/HarfBuzz/ICU/zlib and reused.
#   tools/build-skia.sh            clone + sync + gn + ninja
#   SKIA_DIR=/elsewhere tools/build-skia.sh
set -eu
SKIA_DIR="${SKIA_DIR:-$HOME/Projects/skia}"
OUT="out/Release"
if [ ! -d "$SKIA_DIR/.git" ]; then
  git clone --depth 1 https://skia.googlesource.com/skia.git "$SKIA_DIR"
fi
cd "$SKIA_DIR"
python3 tools/git-sync-deps
[ -x bin/gn ] || python3 bin/fetch-gn
bin/gn gen "$OUT" --args='
  is_official_build=true
  is_debug=false
  cc="clang" cxx="clang++"
  extra_cflags=["-fPIC"]
  skia_use_system_expat=true
  skia_use_system_freetype2=true
  skia_use_system_harfbuzz=true
  skia_use_system_icu=true
  skia_use_system_libjpeg_turbo=true
  skia_use_system_libpng=true
  skia_use_system_libwebp=true
  skia_use_system_zlib=true
  skia_use_freetype=true
  skia_use_harfbuzz=true
  skia_use_icu=true
  skia_use_gl=true
  skia_use_vulkan=false
  skia_enable_ganesh=true
  skia_enable_pdf=true
  skia_enable_skshaper=true
  skia_enable_skparagraph=true
  skia_enable_svg=true
  skia_enable_tools=false
'
ninja -C "$OUT" skia skshaper skparagraph svg
ls -la "$OUT"/*.a
echo "Skia build OK"
