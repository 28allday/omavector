#!/bin/sh
# Regenerate checked-in OCIO GLSL and portable Qt shader packages. Run after
# deliberately changing the immutable colour configuration/renderer contract.
set -eu
ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
BUILD="$ROOT/build/shader-tools"
mkdir -p "$BUILD"
cd "$BUILD"
qmake6 "$ROOT/tools/generate-canvas-shaders.pro"
make -j2
./generate-canvas-shaders "$ROOT/assets/color/oma-design-v2.ocio" "$ROOT/src/shaders"
QSB="$(qmake6 -query QT_INSTALL_BINS)/qsb"
for STAGE in vert frag; do
  "$QSB" --qt6 --glsl '440,330,300 es' --hlsl 50 --msl 12 \
    -o "$ROOT/src/shaders/canvas-display.$STAGE.qsb" "$ROOT/src/shaders/canvas-display.$STAGE"
done
# Shader selection is guarded by the configuration fingerprint in the surface.
HASH="$(sha256sum "$ROOT/assets/color/oma-design-v2.ocio" | cut -d ' ' -f 1)"
if ! rg -q "$HASH" "$ROOT/src/canvassurface.cpp"; then
  echo "Update the renderer's configuration fingerprint after reviewing the generated shaders." >&2
  exit 1
fi
