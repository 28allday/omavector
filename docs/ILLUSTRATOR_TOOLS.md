# Tools for people moving from Adobe Illustrator

This is a tool migration reference, not a claim of complete
Illustrator feature or file compatibility.
Check Help → Import Report… before moving production artwork.

## Tools

| Tool | Shortcut | How it works |
| --- | --- | --- |
| Liquify (7 modes) | `Shift+R` | Brush distortion with Warp, Twirl, Pucker, Bloat, Scallop, Crystallize and Wrinkle modes, adjustable brush size and intensity. |
| Join | `Alt+Shift+J` | Scrub across nearby open endpoints to trim and join them into a single continuous path. |
| Shaper | `Shift+N` | Freehand shape recognition (rectangles, ellipses, polygons, lines) plus scribble-across merge and subtract. |
| Blend | `W` | Click two or more objects to create a live editable GPU-native path blend (Steps, Distance, or Smooth spacing). |
| Symbol Sprayer (7 modes) | `Shift+S` | Spray symbol instances and adjust them with Shifter, Scruncher, Sizer, Spinner, Stainer, Screener and Styler modes. |
| Slice | `Shift+K` | Drag directly on the canvas to draw, move and resize named export slices. |
| Live Paint Selection | `Shift+L` | Click or Shift+click individual Live Paint faces and edges to select and restyle them independently. |
| Perspective Selection | `Shift+V` | Move, duplicate and scale artwork directly along active perspective grid planes. |
| Graph | `J` | Drag to place live SVG vector charts (Column, Stacked Column, Bar, Line, Area, Pie, Radar) with an inline data editor. |
| Rounded Rectangle | Toolbar | Drag a rounded box; choose Radius before drawing. Shift makes a square, Alt draws from the centre. Corner radii remain editable in Properties. |
| Arc | Toolbar | Drag between endpoints. Bend from -1 to 1 controls the direction and amount; 0 is straight. At full bend, Shift gives a quarter circle. |
| Rectangular Grid | Toolbar | Drag an outer box and interior dividers. Up/Down changes horizontal dividers; Left/Right changes vertical dividers. |
| Polar Grid | Toolbar | Drag concentric rings and radial spokes. Up/Down changes rings; Left/Right changes spokes. Shift makes circles; Alt draws from the centre. |
| Add Anchor Point | `+` | Click a path edge to insert an anchor while preserving the curve. |
| Delete Anchor Point | `-` | Click an anchor to remove it and reconnect the remaining path. |
| Anchor Point | `Shift+C` | Click an anchor to make a sharp corner; drag from it to pull symmetric handles. Shift constrains the angle; Escape cancels the drag. |
| Scissors | `C` | Click an open path to split it into two objects, or a closed path to open it at the cut. |
| Magic Wand | `Y` | Click a fill colour to select similar fills. Shift adds matches; Alt removes matches. Tolerance controls the RGB colour distance. |

Each drawing or path edit is one undo step. Escape cancels drawing and anchor
conversion drags. Scissors retains clipping, brush settings and metadata on both pieces.
Rectangles, ellipses and lines become paths when an anchor
edit or Scissors cut requires it; that conversion undoes with the edit.

Try the editable [tool sample](../examples/illustrator-tools.svg).

Grids are ordinary compound paths, with editable anchors and portable SVG
geometry. Their counts are drawing settings, not live table properties after
creation. Rectangular grids allow 0–100 interior dividers per direction.
Polar grids allow 1–100 total rings and 0–180 spokes. Arc is an open cubic
curve with no fill. New arcs and grids receive a visible stroke.

Magic Wand compares representative fill colours using RGB distance (0–255).
It excludes hidden and locked shapes; matching members select their group.
Gradients use their representative colour, not a comparison of every stop.
It does not select pixels in a placed image. Point tools edit paths and basic
shapes; text and symbol instances need explicit conversion first.

Every tool has an F1 guide page with steps and an example. The toolbar scrolls
at the minimum window size, and the options bar scrolls when necessary.

## Drawing and shaping tools

- **Pen and Curvature:** editable Bezier drawing, corners and curves.
- **Pencil, Smooth and Reshape:** freehand paths, cleanup and local adjustments.
- **Paintbrush:** plain calligraphic strokes, procedural multi-strand bristle
  brushes, variable-width stroke profile presets, and scatter, art and pattern
  presets; save and reuse presets, then expand when needed.
- **Calligraphy:** angled flat nib, width, thinness, fixation, pressure and tilt.
- **Blob Brush and Eraser:** build filled shapes and remove areas.
- **Width:** vary the width along a stroke.
- **Shape Builder and Live Paint:** merge regions and colour enclosed areas.
- **Gradient and Gradient Mesh:** colour transitions and editable mesh points.
- **Envelope, Puppet Warp, Perspective Grid and Free Transform:** shape and pose
  artwork with direct canvas controls.

## Illustrator keyboard defaults

Equivalent tools use Illustrator's Windows defaults: Live Paint `K`, Gradient Mesh `U`, Eraser `Shift+E`, Touch Type
`Shift+T`, Perspective Grid `Shift+P` and Curvature `Shift+~`. Blob Brush
keeps `Shift+B`. Tool activation, toolbar hints and guide headings share one
catalogue. See [the shortcut reference](ILLUSTRATOR_SHORTCUTS.md) for every
tool and command binding.

## Reference

Tool names and the conventional anchor and Scissors shortcuts follow
[Adobe's tool overview](https://helpx.adobe.com/nz/illustrator/using/tools-in-illustrator.html)
and [grid drawing documentation](https://helpx.adobe.com/uk/illustrator/using/draw-rectangular-and-polar-grids.html).
The behaviour and limits above are OmaVector's own.
