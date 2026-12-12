#!/bin/sh
# Build the Vulkan backend from the pinned Skia source, leaving its checkout and CPU build alone.
set -eu
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
SKIA_SOURCE="${SKIA_DIR:-$HOME/Projects/skia}"
SKIA_BUILD="${SKIA_VULKAN_OUT:-$ROOT/build-deps/skia-vulkan}"
if [ -n "${SKIA_PATCH:-}" ]; then SKIA_PATCH="$(realpath -- "$SKIA_PATCH")"; fi
EXPECTED=3bd3310143c3674945e6a8c92492a5c14496dc62
[ "$(git -C "$SKIA_SOURCE" rev-parse HEAD)" = "$EXPECTED" ] || { echo "Skia source must be $EXPECTED" >&2; exit 1; }
[ -x "$SKIA_SOURCE/bin/gn" ] || { echo "Skia GN tool is missing" >&2; exit 1; }
mkdir -p "$SKIA_BUILD"
SKIA_FLAGS=$(python3 - "$SKIA_SOURCE" "$SKIA_BUILD" <<'PYFLAGS'
import json, os, sys
source, build = map(os.path.abspath, sys.argv[1:])
# __FILE__ in diagnostic strings must not encode the checkout location.
flags = ["-fPIC", "-ffile-prefix-map=" + source + "/=skia/",
         "-ffile-prefix-map=" + os.path.relpath(source, build) + "/=skia/"]
print("extra_cflags=" + json.dumps(flags))
PYFLAGS
)
cd "$SKIA_SOURCE"
bin/gn gen "$SKIA_BUILD" --args="
 $SKIA_FLAGS
 is_official_build=true is_debug=false cc=\"clang\" cxx=\"clang++\"
 skia_use_system_expat=true skia_use_system_freetype2=true
 skia_use_system_harfbuzz=true skia_use_system_icu=true
 skia_use_system_libjpeg_turbo=true skia_use_system_libpng=true
 skia_use_system_libwebp=true skia_use_system_zlib=true
 skia_use_freetype=true skia_use_harfbuzz=true skia_use_icu=true
 skia_use_gl=false skia_use_vulkan=true skia_enable_ganesh=true
 skia_enable_pdf=true skia_enable_skshaper=true skia_enable_skparagraph=true
 skia_enable_svg=true skia_enable_tools=false
"
# An optional exact patch is only accepted in a caller-prepared source copy.
# The original pinned checkout is never edited by this build script.
set --
if [ -n "${SKIA_PATCH:-}" ]; then set -- --patch "$SKIA_PATCH"; fi
python3 "$ROOT/tools/skia-build-record.py" begin --source "$SKIA_SOURCE" --build "$SKIA_BUILD" "$@"
ninja -C "$SKIA_BUILD" -j"${SKIA_JOBS:-8}" skia skshaper skparagraph svg
python3 "$ROOT/tools/skia-build-record.py" finish --source "$SKIA_SOURCE" --build "$SKIA_BUILD" "$@"
printf '%s\n' "$EXPECTED" > "$SKIA_BUILD/omavector-skia-revision.txt"
echo "Vulkan Skia built in $SKIA_BUILD"
