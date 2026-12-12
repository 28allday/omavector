# OmaVector

Vector illustration for [Omarchy](https://omarchy.org). Draw with shapes, the
pen and brushes, set type, and export for screen or print. Your documents are
ordinary SVG files, and everything you make stays editable.

![OmaVector with an illustration opened from an AI file](screenshots/omavector.png)

<sub>Artwork in the screenshot: designed by Freepik, opened from its AI file.</sub>

**First test release · Omarchy x86_64.** Expect some rough edges, and keep
copies of work that matters. The canvas runs on your graphics card when it has
a Vulkan driver, and on the processor when it does not.

## Install

You need one file: the package whose name ends in **`x86_64.pkg.tar.zst`**, on
the newest [release](https://github.com/28allday/omavector/releases/latest).

**The quick way:** the release page starts with a single command. Open a
terminal (**Super+Enter** on Omarchy), paste it, press Enter and give your
password. It downloads the package and installs it in one go.

**Or by hand:**

1. On the [newest release](https://github.com/28allday/omavector/releases/latest),
   under **Assets**, download the file ending in `x86_64.pkg.tar.zst`. The other
   files (the source and the checksums) are not needed to install.
2. Open a terminal and install it:

   ```sh
   sudo pacman -U ~/Downloads/omavector-*.pkg.tar.zst
   ```

3. Enter your password when asked and confirm the packages to install.

Then open **OmaVector** from your application launcher (**Super+Space** on
Omarchy).

Everything it needs comes with the package or is fetched by `pacman`. You do
not need to compile anything. If your system has not been updated for a while,
run `sudo pacman -Syu` first.

## Getting started

OmaVector has four workspaces across the top:

- **Illustrate** — draw and edit. Tools on the left, the artboard in the
  centre, layers, appearance and colour on the right, swatches underneath.
- **Typography** — the same document with the type controls to hand: fonts,
  paragraph settings, OpenType features, styles and glyphs.
- **Assets** — symbols, brushes, swatches, graphic styles and libraries.
- **Export** — choose what to export, the format, the scale and the folder.

To make your first drawing:

1. Press **M** for the Rectangle and drag on the artboard. **L** is the
   Ellipse; hold **Shift** for a square or a circle.
2. Click a swatch under the canvas to set the fill.
3. Press **P** for the Pen. Click to place corners, drag to pull a curve, and
   click the first point to close the shape.
4. Press **T** and click to type. Press **Escape** when you are done.
5. Press **V** to select things and move them. **Ctrl+S** saves an SVG.
6. Open **Export**, pick a format and a scale, and export.

Press **F1** for the built-in guide, which opens on the tool you are holding,
or rest the pointer on any control to see what it does. The same
[guide, with short films](https://www.omatools.org/omavector/help/), is on the
website.

## Draw and edit

The tool dock holds shapes, the pen, pencil and brushes, Shape Builder, Live
Paint, blends, gradients and gradient meshes, envelopes, perspective, graphs
and more. Direct Selection (**A**) moves the anchors and handles of any path.

Many things stay live after you make them. Round one corner or all of them and
change your mind later. Repeat a shape around a circle, across a grid or in a
mirror, and the copies follow the original. Blends, Intertwine and effects such
as Drop Shadow, Roughen and Film Grain can be edited or removed at any time.

Layers, groups, symbols, clipping masks, compound paths and the Pathfinder
commands work as you would expect, with full undo and a History panel.

## Colour and type

Fill and stroke with solid colours, gradients, patterns or a gradient mesh. An
object can carry several fills and strokes in its Appearance. Global colours
change everywhere they are used, and the Colour Guide suggests harmonies.

Type sits on a point, in an area, in columns or along a path, and can wrap
around other objects. Variable fonts, OpenType features, paragraph and
character styles, tab stops, hyphenation and a Glyphs panel are included.

## Open other formats

**File → Open** reads AI, PDF, EPS and DXF as editable objects, on your own
machine: no other software or online service is involved. Layered PSD and
OpenRaster files and ordinary pictures open too. The original file is never
changed; what you open becomes a new SVG document.

Not everything in every file can be kept. **Help → Import Report…** lists what
was changed or approximated and can take you to the object. Check it before
relying on an imported file for print.

Large files open too: up to 2 GB for AI, PDF, EPS, DXF, PSD and pictures, and
up to 448 MB for SVG. A very large file can take a minute or two. What matters
is how big the artwork is once opened: a document can hold about 450 MB of
pictures and drawing data, and a file that would pass that is refused with a
message. A PSD layer far bigger than its canvas is trimmed to the canvas.

Pictures export at up to 192 megapixels (A0 at 300 dpi fits), and a PDF that
has to be flattened at up to 128 megapixels across its pages.

## Export and print

Export the document, an artboard, a selection or a list of assets to SVG, PDF,
PNG, JPEG, WebP or TIFF, at several scales in one go. **Save As** also writes
copies as AI, PDF and EPS for people using other applications.

For print there are artboards with bleed, ink plates, Overprint Preview, an ink
limit warning and a CMYK soft proof.

## Use OmaVector with an agent

The package includes an **OmaVector skill** that teaches coding agents to make,
edit and export artwork from the command line, with no window open. Link it
once for your user, then start a new agent session:

```sh
omavector skill --link   # set it up
omavector skill          # show the installed skill and its links
```

The [command-line guide](docs/CLI.md) covers the commands an agent or a script
can use, and the [scripting guide](docs/SCRIPTING.md) covers JavaScript inside
the app.

## Your documents and settings

| Where | What |
| --- | --- |
| Wherever you save | Your documents, as SVG. Any SVG viewer or browser shows them |
| `~/.config/omavector/` | Your settings, panel layout and recent files |
| `~/.local/share/omavector/` | Your scripts and recovery copies |

Recovery copies are written in the background while you work. After a crash
OmaVector offers them the next time it opens, and **File → Recent Versions…**
lists earlier copies of a document.

## Useful keys

| Key | Action |
| --- | --- |
| `F1` | The guide, on the current tool |
| `?` | Every shortcut |
| `V` / `A` | Selection / Direct Selection |
| `P` / `T` | Pen / Type |
| `M` / `L` | Rectangle / Ellipse |
| `B` / `N` | Paintbrush / Pencil |
| `G` / `I` | Gradient / Eyedropper |
| `Ctrl+G` / `Shift+Ctrl+G` | Group / ungroup |
| `Ctrl+0` / `Ctrl+1` | Fit the artboard / actual size |
| `Ctrl+Y` | Outline view |
| `Ctrl+Alt+E` | Export |
| `Ctrl+K` | Preferences |

Change any of them in the Keyboard Shortcuts editor, which the **?** sheet
opens with **Customize…**.

## What you need

- Omarchy on an x86_64 computer. Other Wayland desktops should work too; file
  dialogs use your desktop's own file picker.
- A graphics card with a Vulkan driver for the accelerated canvas. Without one
  OmaVector still runs, drawing on the processor.

## Updating or removing

To update, close OmaVector, download the newer package and install it the same
way.

To remove it:

```sh
sudo pacman -R omavector
```

Your documents and settings stay where they are.

## Feedback

Please [report a problem](https://github.com/28allday/omavector/issues) with
your OmaVector version (shown at the right of the status bar, or by
`omavector --version`), your graphics card and the steps that reproduce it. A
small file that shows the problem helps, if you are comfortable sharing it.

## Licence

OmaVector is free software under **GPL-3.0-or-later**; see [LICENSE](LICENSE).
It builds on Qt, Skia, OpenColorIO and other open-source components.
[Third-party notices](docs/THIRD_PARTY.md) list each one with its licence.

OmaVector is independent of Adobe and is not affiliated with or endorsed by
Adobe.

[Build from source](BUILDING.md) · [How OmaVector writes SVG](docs/FILE_FORMAT.md)

Copyright © 2026 Gavin Nugent.
