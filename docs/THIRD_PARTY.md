# Third-party components and licences

OmaVector is licensed under the GNU General Public License, version 3 or
later (see `LICENSE`). Every component below is compatible with that
licence. All GPU code is OmaVector's own source. Packages built with `tools/stage-package.py` carry the
notices listed here under `usr/share/licenses/omavector/`.

## Compiled into the executable or shipped as data

| Component | Where | Licence | Notes |
|---|---|---|---|
| Lucide icons | `src/icons` | ISC | Icon geometry vendored from Lucide; `src/icons/LICENSE.lucide`. |
| British English hyphenation patterns (`hyph_en_GB.dic`) | `assets/hyphen` | BSD-style, with the original `ukhyphen.tex` conditions (unmodified copying; modified copies must not be named `ukhyph*`) | The patterns may be freely distributed; the OUP word list they were derived from is not included. `README_hyph_en_GB.txt` ships with the package. |
| US English hyphenation patterns (`hyph_en_US.dic`) | `assets/hyphen` | BSD-style, with the `hyphen.tex` naming condition; exceptions © 2007 TeX Users Group, freely usable | `README_hyph_en_US.txt` ships with the package. |
| Oma Design OCIO configurations | `assets/color` | Part of OmaVector (GPL-3.0-or-later) | Written for this project. |

## Linked libraries

| Library | Licence | How it is used |
|---|---|---|
| Qt 6 (Core, Gui, Network, Qml, Quick, Quick Controls 2, Svg, ImageFormats, Wayland) | LGPL-3.0-only (also offered under GPL and commercial terms) | Dynamically linked system libraries. |
| Skia (optional, `skia.pri`) | BSD-3-Clause | Static library built from a pinned checkout; its own third-party notices (HarfBuzz MIT, Expat MIT, wuffs Apache-2.0, skcms BSD-3-Clause, and the rest under `skia/third_party`) are copied by the stager. |
| OpenColorIO | BSD-3-Clause | Colour management. When bundled privately the stager also copies notices for Imath (BSD-3-Clause), minizip-ng (Zlib), pystring (BSD-3-Clause) and yaml-cpp (MIT). |
| Little CMS 2 | MIT | ICC bridge for images and the print path (Lab and CMYK). |
| Poppler GLib | GPL-2.0-or-later | Public image extraction API decodes CCITT/JBIG2 samples; no external converter executable. |
| GLib / GObject | LGPL-2.1-or-later | Poppler document, error and image handling. |
| Cairo | LGPL-2.1-or-later OR MPL-1.1 | Reads the original image surfaces returned by Poppler. |
| QPDF | Apache-2.0 (or Artistic-2.0) | PDF post-processing: colour-space tagging, page images, output intent. |
| libhyphen | GPL-2.0-only OR LGPL-2.1-or-later OR MPL-1.1 | Hyphenation; used under the LGPL-2.1-or-later option. |
| Vulkan loader | Apache-2.0 | The interface's Vulkan backend and the Skia Vulkan canvas. |
| FreeType | FTL OR GPL-2.0-or-later | Font rasterisation through Qt/Skia and bounded embedded PDF character/glyph recovery. |
| HarfBuzz | MIT | Text shaping. |
| fontconfig | HPND and Unicode-DFS-2016 | Font discovery. |
| ICU | Unicode-3.0 (with BSD parts) | Unicode data for Qt and Skia. |
| libwebp | BSD-3-Clause | WebP import and export. |
| libpng | libpng-2.0 | PNG. |
| libjpeg-turbo | IJG and BSD-3-Clause | JPEG. |
| zlib | Zlib | Compression (SVGZ, PDF streams). |
| Expat | MIT | XML parsing inside Skia. |
| Inter | SIL Open Font License 1.1 | Interface font, a runtime package dependency; not bundled. |

## Read from the user's system at runtime, never shipped

- CMYK ICC profiles for the print path are discovered in the user's colour
  directories and Ghostscript's profile folder. They stay where they are;
  a chosen profile is embedded only into PDFs the user exports.
- `poppler-data` supplies standard Adobe CJK CMaps (Adobe BSD-3-Clause) and
  CID-to-Unicode tables (GPL-2.0-only OR GPL-3.0-only). They are read locally
  and supplied by the runtime package dependency, never copied into the bundle.
- Fonts come from fontconfig. Embedding into PDFs follows the font's own
  permissions as reported by Qt.

## Product names

OmaVector is an independent project and is not affiliated with, endorsed by or
sponsored by Adobe. Adobe and Illustrator are either registered trademarks or
trademarks of Adobe in the United States and/or other countries. References to
Adobe Illustrator software describe migration workflows and specific supported
behaviour; they do not imply complete compatibility.
