# Building OmaVector from source

Most people should install the package from the
[newest release](https://github.com/28allday/omavector/releases/latest); see
the [README](README.md#install). This page is for building it yourself.

## The short way, on Arch or Omarchy

```sh
git clone https://github.com/28allday/omavector.git
cd omavector
./bin/install
```

`bin/install` builds the app and hands the result to `makepkg -fsi`, which
fetches any missing build dependencies and installs the package. Without a
Skia build beside the app the canvas draws through Qt; the released package is
built with Skia and Vulkan as described below.

On anything that is not Arch-based there is no package. Install the
dependencies listed here, run `./bin/build` and start `build/omavector` from
the checkout.

## What it needs

Qt 6.8+ (base, declarative), OpenColorIO 2, Little CMS 2, QPDF,
Poppler GLib (including GLib and Cairo), librsvg 2.46+, FreeType, libhyphen (`hyphen` on Arch),
a C++20 compiler and Python 3 for the icon
generator. The two English dictionaries are
embedded in the binary with their upstream notices in `assets/hyphen/`.
Install `poppler-data` for standard Adobe CJK character maps. Skia is optional: `tools/build-skia.sh` builds it from source
into `~/Projects/skia` (set `SKIA_DIR` to put it elsewhere) and the build
picks it up from there for the canvas renderer; without it the app runs
on the Qt renderer alone. `NO_SKIA=1 ./bin/build` forces the Qt-only
build. For Vulkan artwork rendering, run `tools/build-skia-vulkan.sh` against
that pinned checkout, then `bin/build`. It writes to this project's
`build-deps/skia-vulkan` without changing the Skia checkout or its CPU output.

Retained PDF/Illustrator hue, saturation, colour and luminosity groups need
32-bit component layers and shaders to preserve nearly neutral ICC colours.
The optional `tools/skia-vulkan-f32.patch` adds this to the pinned Vulkan
backend, including a separate shader-cache key for full precision. It also
keeps solid paint colours at full precision in vertex data: stock Ganesh
packs any in-range colour into 8 bits, which in a linear float canvas loses
most precision in dark colours (and moves gamut warnings). Apply it
to an isolated copy of the pinned source, including its dependencies, then
build with `SKIA_DIR` pointing to that copy, `SKIA_VULKAN_OUT` to its separate
output, and `SKIA_PATCH` to the exact patch file. The build recorder rejects
any additional tracked SDK changes. Pass the same source/output variables to
qmake. With the conventional paths `build-deps/skia-rgb-f32-source` and
`build-deps/skia-rgb-f32`, qmake selects the verified local build automatically.
Unpatched backends retain the CPU PDF preview for these groups.

Precise groups
keep an 8 MP layer limit and a 12 MP image-component limit; larger component
images retain the reference preview. Image colour conversion is cached on the
CPU, while vector drawing, image sampling and compositing run on the GPU.
`SKIA_OUT` can select an explicit build; `SKIA_VULKAN_OUT` changes the Vulkan
output location. The app automatically uses the completed Vulkan build when
available.

The Vulkan canvas and 3D triangulation need Qt's matching private GUI headers
(included in Arch's `qt6-base`, or the matching Qt private development package
on distributions that split it). `NO_CANVAS_GPU=1 ./bin/build` retains the
canvas cache and CPU colour display; 3D still requires the private triangulator. Runtime Qt
version, format, size and colour-configuration checks also select CPU display
when needed. `OMAVECTOR_CANVAS_CPU_ARTWORK=1` selects CPU drawing while
retaining the Vulkan colour preview. The OCIO shader packages are checked in;
Skia includes its own runtime effect/pipeline compiler. OCIO shader regeneration uses `qt6-shadertools` and `tools/generate-canvas-shaders.sh`.

On Arch the colour dependencies are `opencolorio lcms2 qpdf`. `color.pri`
can also use an `OMACOLOR_PREFIX` containing an OCIO installation, and a
`build-deps/usr` prefix inside the checkout is used when system OCIO is absent.

```
./bin/build          # → build/omavector
./bin/stage /tmp/omavector-root  # stage a standalone package without installing
./bin/install        # build and install the Arch package
```

Staged packages carry their own colour libraries and declare their system Qt,
image-plugin and font dependencies.

`examples/northern-trails.svg` is a small document to try things on;
`examples/northern-cabin.svg` has symbols (scaled instances, a symbol
nested in another, and a clone of an in-document shape);
`examples/wild-lines.svg` is a typography sheet (variable weight, area
text, text on a path, fractions, tabular figures).
