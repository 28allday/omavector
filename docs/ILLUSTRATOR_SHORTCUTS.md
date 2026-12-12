# Illustrator keyboard shortcuts in OmaVector

The reference is
[Adobe Illustrator's Windows defaults](https://helpx.adobe.com/illustrator/using/default-keyboard-shortcuts.html).
OmaVector uses Ctrl on Linux and includes a customizable Keyboard Shortcuts
editor (`Edit ▸ Keyboard Shortcuts…`). This covers equivalent artist tools and
common commands.
It is not a claim of complete Illustrator feature, gesture or file parity.

## Tool keys

| Keys | Tools, in the same order |
| --- | --- |
| V, A, Y, Q | Selection, Direct Selection, Magic Wand, Lasso |
| P, Shift+~, +, -, Shift+C | Pen, Curvature, Add Anchor Point, Delete Anchor Point, Anchor Point |
| T, Shift+T | Type, Touch Type |
| M, L, \ | Rectangle, Ellipse, Line |
| B, N, Shift+B, Shift+E | Paintbrush, Pencil, Blob Brush, Eraser |
| R, O, S, E | Rotate, Reflect, Scale, Free Transform |
| Shift+W, Shift+R, Shift+M, Shift+N | Width, Liquify, Shape Builder, Shaper |
| Shift+P, Shift+V | Perspective Grid, Perspective Selection |
| U, G, I, K, Shift+L | Gradient Mesh, Gradient, Eyedropper, Live Paint, Live Paint Selection |
| W, Shift+S, J, Shift+K | Blend, Symbol Sprayer, Graph, Slice |
| C, H, Z, Shift+O | Scissors, Hand, Zoom, Artboard |

Curvature accepts Shift with the tilde/backtick key variants reported by Qt.
Single tool and paint keys are disabled while typing in text or number fields.
Toolbar tooltips and F1 tool pages read the same catalogue as key activation.

### OmaVector extensions

| Shortcut | Action |
| --- | --- |
| Alt+Shift+C | Calligraphy |
| Alt+Shift+S | Smooth |
| Alt+Shift+D | Reshape |
| Alt+Shift+J | Join |
| Alt+Shift+K | Knife |
| Alt+Shift+U | Measure |
| Alt+Shift+R | Shear |
| Alt+Shift+E | Envelope |
| Alt+Shift+P | Puppet Warp |
| Alt+Shift+T | Convert selected text between point and area text |
| Ctrl+Shift+1–4 | Illustrate, Typography, Assets, Export workspaces |

The other drawing tools are in the toolbar. Duplicate, New Window, Scripts
and Edit Symbol are in the menus without a default key; Edit Symbol also
uses double-click.

## Common commands

| Shortcut | OmaVector action |
| --- | --- |
| Ctrl+D | Transform Again |
| Ctrl+F / Ctrl+B / Ctrl+Shift+V / Ctrl+Alt+Shift+V | Paste vector artwork in front / behind / in place / on all artboards |
| Shift+D | Cycle Drawing Mode (Draw Normal / Draw Behind / Draw Inside) |
| Ctrl+K | Preferences |
| Ctrl+Y / Ctrl+Alt+Y | Outline view / Pixel Preview |
| Ctrl+Shift+K | Colour Settings |
| Ctrl+Shift+N | New from Template (New dialog's template selector) |
| Ctrl+Alt+S | Save a Copy as SVG or compressed SVG |
| Ctrl+Alt+E | Export workspace |
| Ctrl+Alt+Shift+P | Package for sharing |
| F2 / F3 / F4 | Cut / Copy / Paste |
| F7 / Shift+F6 | Show Layers / Appearance panel |
| Shift+F7 / Shift+F8 / Ctrl+Shift+F9 | Show Align / Transform / Pathfinder panel |
| Ctrl+F6 / Ctrl+Shift+F6 | Next / previous document (Ctrl+Tab variants also work) |
| F8 | Make Symbol |
| X / Shift+X / D | Active fill or stroke / exchange colours / default colours |
| < / > / / | Solid / gradient / none for the active fill or stroke |
| [ / ] | Decrease / increase the plain brush, Blob, Eraser or Calligraphy width |

The usual keys also apply: New/Open/Save/Save As, Place, Undo/Redo,
Cut/Copy/Paste, Select/Deselect All, Group/Ungroup, Arrange, Lock/Unlock,
Hide/Show, Join/Average, clipping masks, outline, zoom, rulers, grid,
guides, Smart Guides, Tab canvas view and F1 help. Ctrl+Shift+O converts
selected text and supported shapes to paths.

### Behaviour details

- **Transform Again** repeats the last completed whole-object move, rotation,
  scale, reflection or shear, including the reference point. A copied transform
  repeats as another copy. Each repeat is one undo step. Cancelled drags and
  colour changes leave the previous transform available. Each document tab has
  its own transform memory; a new document starts without one. Point edits,
  envelope edits and other geometry changes are not captured as repeat transforms.
- **Paste placement** preserves vector artwork's document coordinates. Front
  and Behind insert next to a selection in the same parent; otherwise they
  use the active layer. Paste in Place uses the active layer. Definitions and
  fresh object IDs travel with the artwork. Ordinary Paste still handles
  bitmap images and plain text; placement variants require vector
  artwork. Across artboards, coordinates are absolute rather than relative
  to the currently viewed artboard.
- **Save a Copy** keeps the working filename, dirty state and undo history.
  A copy cannot overwrite a file already open in any app window, including
  the working document. AI, PDF and EPS copies use Export.
- **X** changes which overlapping toolbar paint chip is in front. Solid,
  gradient and None buttons use that same target. Clicking a paint chip also
  selects it. The Colour panel and colour, gradient and pattern swatches follow
  that target; choosing Fill/Stroke in the panel updates the toolbar too. Bracket keys change width by one pixel, bounded to 0.5–400 px;
  they do not resize symbol-based art, scatter or pattern brush presets.
- Panel keys show/focus the corresponding panel. OmaVector's shared dock means
  they do not independently hide a single panel as Illustrator's panels do.

## Not available

- Temporary `Ctrl+Space` scrubby zoom and full-screen mode cycling (`F`).
- Some in-gesture modifiers and text-editing shortcuts.
- Artboard-relative paste placement.

OmaVector is independent of Adobe. See [product-name attribution](THIRD_PARTY.md#product-names).
