.pragma library
.import "ToolShortcuts.js" as ToolShortcuts
// The in-app user guide. Each section is {id, group, title, html}. Tool
// sections use the tool's key ("tool-pen"), so F1 can open the guide on
// the active tool. Keep this in step with the README: it is the same manual,
// told for the screen.

function k(s) { return "<b>" + s + "</b>" }
function key(s) { return "<span style=\"font-family:'" + monoFamily + "'; color:" + keyColor + "\">" + s + "</span>" }
function p(s) { return "<p>" + s + "</p>" }
function h3(s) { return "<h3>" + s + "</h3>" }
function ul(items) { return "<ul>" + items.map(i => "<li>" + i + "</li>").join("") + "</ul>" }
function ol(items) { return "<ol>" + items.map(i => "<li>" + i + "</li>").join("") + "</ol>" }
function link(id, label) { return "<a href=\"" + id + "\">" + label + "</a>" }
function tool(id, title, what, how, example, tips, group) {
    const shortcut = ToolShortcuts.forTool(id)
    return { id: "tool-" + id, group: group || toolGroup(id), title: title, shortcut: shortcut,
             html: "<h2>" + title + (shortcut ? " <span style=\"color:#A7B1C1\">" + key(shortcut) + "</span>" : "") + "</h2>"
                 + h3("What it does") + p(what)
                 + h3("How to use it") + ol(how)
                 + h3("Try it") + p(example)
                 + (tips && tips.length ? h3("Good to know") + ul(tips) : "") }
}
function topic(id, title, html, group) { return { id: id, group: group || "Start here", title: title, shortcut: "", html: "<h2>" + title + "</h2>" + html } }

function toolGroup(id) {
    if (["select", "node", "lasso", "magicwand", "hand", "zoom", "artboard", "slice", "measure"].indexOf(id) >= 0)
        return "Selection & view tools"
    if (["pen", "curvature", "addanchor", "deleteanchor", "anchorconvert", "pencil", "smooth", "reshape", "join", "shaper", "scissors", "knife", "eraser",
         "rect", "roundedrect", "ellipse", "polygon", "star", "line", "arc", "spiral", "arrow", "callout", "rectgrid", "polargrid"].indexOf(id) >= 0)
        return "Drawing & path tools"
    if (["brush", "calligraphy", "blob", "width", "shapebuilder", "livepaint", "livepaintselect", "gradient", "mesh", "eyedropper", "blend", "liquify", "symbolspray"].indexOf(id) >= 0)
        return "Brushes, paint & blends"
    return "Transform, type & graphs"
}

var monoFamily = "monospace"
// Shortcuts are set in the accent, so the guide wears the desktop theme too.
var keyColor = "#27C2FF"
// A QML colour stringifies as #AARRGGBB when it carries alpha; rich text wants
// the plain #RRGGBB form.
function hex(c) { const s = String(c || "#27C2FF"); return s.length === 9 ? "#" + s.slice(3) : s }

function sections(mono, accent) {
    monoFamily = mono || "monospace"
    keyColor = hex(accent)
    const items = [
        topic("overview", "Welcome",
            p("OmaVector is a vector illustration app: you draw shapes, paths and text, colour them, arrange them on artboards, and export them as pictures, pages or files other programs open. Everything you make is an object you can select, move, restyle and undo.")
            + h3("The window")
            + ul([k("Tool dock") + " on the left: every drawing and editing tool. Rest the pointer on a tool for its name, shortcut and how it is driven.",
                  k("Options bar") + " above the canvas: the settings of the active tool and the selection (sides of a polygon, brush width, fill and stroke, X/Y/W/H).",
                  k("Canvas") + " in the middle: the artboards and the pasteboard around them.",
                  k("Panels") + " on the right: Properties, Layers, Appearance, History, then Pathfinder, Align, Transform, Artboards, then Colour. Any panel detaches into its own window from the arrow in its header.",
                  k("Swatch strip") + " under the canvas: swatches, global colours, gradients, patterns and symbols.",
                  k("Status bar") + " at the bottom: zoom, the active tool, what is selected, the latest message from the app (hints, refusals, what was just saved or exported: hover it to read all of a long one), the pointer position, file warnings and whether the document is saved."])
            + h3("Quick jumps")
            + ul([link("live-objects", "Live Corners, Repeat & Drawing Modes") + " — interactive bullseyes, mirror/radial/grid repeat, and Draw Normal / Behind / Inside (" + key("Shift+D") + ").",
                  link("blends-intertwine", "Live Blends & Intertwine") + " — GPU-native editable path blends and interactive over/under overlap weaving.",
                  link("effects-distort", "Live Effects & Free Distort") + " — 24 live vector and Vulkan SkSL effects plus the on-canvas 4-corner distortion cage.",
                  link("dimensions-mockup", "Dimensions, Mockup & 3D Map Art") + " — live draggable technical callouts, surface wrapping, and 3D symbol mapping.",
                  link("appearance", "Colour, Appearance & Colour Guide") + " — harmonies, Recolour Artwork, variable-width profiles and bristle brushes.",
                  link("print", "Print, Separations & GPU Soft Proof") + " — C/M/Y/K plate toggles, Ink Limit TAC, PDF/X-4 and spot inks.",
                  link("export", "Asset Export & Exporting") + " — batch 1x/2x/3x multi-format asset export and full export queue.",
                  link("keyboard", "Keyboard & custom shortcuts") + " — press " + key("?") + " for the quick sheet or open Edit ▸ Keyboard Shortcuts… to rebind."])
            + h3("Reading this guide")
            + p("Topics on the left are grouped by task and tool family. Type any feature, tool name or shortcut into the search box (" + key("Ctrl+F") + ") to filter instantly. Press " + key("F1") + " at any time to open this guide on the tool in hand, and " + key("?") + " for the keyboard sheet.")
        ),
        topic("workspaces", "Workspaces",
            p("The four tabs in the title bar are workspaces. They share the same document; each one arranges the window for a job.")
            + ul([k("Illustrate") + " — drawing: the tool dock, the panels and the swatch strip.",
                  k("Typography") + " — setting type: Character, Paragraph, OpenType and Glyph panels beside the canvas, with the text tools in the options bar.",
                  k("Assets") + " — what you reuse: symbols, brush presets, colours, gradients, patterns, graphic styles, arrowheads, templates and libraries you save from other documents.",
                  k("Export") + " — jobs, presets and the background queue: what to export, which format, how big, and where."])
            + p("Window ▸ Reset Layout puts the panels back. Tab, pressed while the keyboard is on the Illustrate canvas, hides everything but the canvas; View ▸ Canvas Only does the same from any workspace, and Tab or Esc brings everything back. Preferences ▸ Interface density makes every control, bar and gap compact (the default), normal or comfortable.")
        ),
        topic("navigation", "Moving around the canvas",
            ul([k("Zoom") + ": " + key("Ctrl") + " + wheel zooms at the pointer, and so does a two-finger pinch on a touchpad; " + key("Ctrl+0") + " fits the artboard, " + key("Ctrl+1") + " shows 100%; the zoom field in the status bar takes a number.",
                k("Pan") + ": hold " + key("Space") + " and drag with any tool, or use the Hand tool (" + key("H") + "), or the wheel (Shift+wheel scrolls sideways).",
                k("Rotate the view") + ": View ▸ Rotate View turns the canvas on screen in 15° steps (" + key("Alt+Ctrl+]") + " clockwise, " + key("Alt+Ctrl+[") + " anticlockwise); " + key("Alt+Ctrl+\\") + " or the ↻ in the status bar straightens it. The artwork is not rotated, only your view of it.",
                k("Navigator") + ": click " + k("Navigator") + " in the status bar (or View ▸ Navigator) for a floating minimap with live viewport box and click-drag panning.",
                k("Grids and guides") + ": View ▸ Grid shows the document grid (named grids live in the Artboards panel); drag a guide out of a ruler, use View ▸ Guides ▸ New Guide…, or convert any shape into a custom snapping guide with View ▸ Guides ▸ Make Path Guides. Snap to Grid, Guides and Smart Guides are in the View menu.",
                k("Rulers") + " show the document units; the Artboards panel button Document units and origin… changes them, the precision and where zero sits.",
                k("View modes") + ": View ▸ Outline (" + key("Ctrl+Y") + ") shows every shape as a thin wireframe. View ▸ Pixel Preview (" + key("Ctrl+Alt+Y") + ") shows the artwork as it will rasterise at 100%: zoom in and each pixel is a hard-edged block, so you can see where edges land on the pixel grid. Smooth Preview and Overprint Preview are beside them. The status bar says when Outline or Pixel Preview is on; click its label to turn it off. These change only what you see — saved files and exports are not affected."])
        ),
        topic("selecting", "Selecting, aligning & Global Edit",
            p("The Selection tool (" + key("V") + ") picks whole objects; Direct Selection (" + key("A") + ") reaches inside a path to its anchors and handles. Click selects, Shift+click adds, a marquee from empty space selects what it touches, and Select ▸ Same finds objects that share a fill, stroke, weight, font family, blending mode or similar colour. Select ▸ Object picks Stray Points, Empty Text Objects, Clipping Masks or Path Guides. Select ▸ Save Selection… keeps a set by name.")
            + h3("Moving, scaling, Transform Each & Paste")
            + ul(["Drag a selected object to move it (Shift keeps to one axis, Alt drags a copy). Arrow keys nudge; Shift+arrow nudges ten times as far.",
                  "Drag a handle to scale (Shift keeps proportions, Alt scales from the centre). Drag just outside a corner to rotate (Shift snaps to 15°).",
                  "Object ▸ Transform ▸ Transform Each… scales, moves and rotates every selected object about its own centre (with optional Random variation and seed).",
                  "Edit ▸ Paste on All Artboards (" + key("Ctrl+Alt+Shift+V") + ") pastes the clipboard into the matching position on every artboard at once."])
            + h3("Align to Key Object & Distribute Spacing")
            + p("In the Align panel, click " + k("Set Key") + " (double-accent outline on the canvas) to lock one object in place while the others align or distribute to it. Enter an exact pixel gap in " + k("Spacing") + " to distribute objects at a fixed distance.")
            + h3("Global Edit")
            + p("Choose Select ▸ Start Global Edit to highlight structurally matching objects across the document in dashed orange. Edit one shape, then click " + k("Sync to Matches") + " in the banner above the canvas to propagate the change to every match while keeping each match's own position.")
            + h3("Right-click menus")
            + ul(["Right-click an object for Cut, Copy, Paste, Duplicate, Delete, Group, Arrange, Rotate and Flip, Clipping Mask, Lock and Hide. With the Selection tool an object that is not selected is selected first; right-clicking empty canvas keeps the selection, so Paste and Select All are always to hand.",
                  "Right-click a row in the Layers panel to rename, duplicate, delete, lock, hide, group or arrange it.",
                  "Right-click any text box or number field, or text you are typing on the canvas, for Cut, Copy, Paste and Select All.",
                  "Right-click a guide for its own menu (lock, colour, delete), and a document tab to close it, reorder it or move it to a new window."])
            + h3("Groups, order and layers")
            + p("Object ▸ Group (" + key("Ctrl+G") + ") keeps objects together; double-click a group to work inside it. Object ▸ Arrange moves things to the front or back. The Layers panel shows everything as a tree: click a row to select it, click the chevron beside a layer or group to open or close it, drag rows to reorder or into a group, click the eye to hide, the padlock to lock, double-click to rename. New objects go into the active layer, marked with a bar on the left. The bin at the foot of the panel deletes the selected objects; with no object selected it deletes the active layer. New Sublayer adds a layer inside the current one.")
        ),
        topic("live-objects", "Live Corners, Repeat & Drawing Modes",
            h3("Per-corner Live Corners")
            + p("Select any Rectangle or Path with Selection (" + key("V") + ") or Direct Selection (" + key("A") + ") to see corner bullseye widgets inside sharp vertices. Drag a bullseye inward to round all corners at once (or hold " + key("Alt") + " / use Direct Selection to round a single corner). Alt+click a widget or use Properties to cycle corner style between " + k("Round") + ", " + k("Inverted") + " and " + k("Chamfer") + ".")
            + h3("GPU-native Live Repeat")
            + p("Object ▸ Repeat wraps any selection in a live group whose copies update as you edit the source:")
            + ul([k("Mirror") + " — reflects across an interactive axis line on the canvas: drag the centre handle to shift the axis or the outer handle to rotate it (Shift snaps to 15°).",
                  k("Radial") + " — arranges copies around a live circle with adjustable instance count and radius.",
                  k("Grid") + " — tiles rows and columns with horizontal/vertical spacing and brick offsets."])
            + p("Use Object ▸ Repeat ▸ Expand Repeat to bake copies into ordinary objects, or Release Repeat to return to the single source.")
            + h3("Drawing Modes (" + key("Shift+D") + ")")
            + p("Press " + key("Shift+D") + " (or click the Drawing Mode button at the bottom of the tool dock) to cycle between " + k("Draw Normal") + " (adds on top), " + k("Draw Behind") + " (adds beneath existing artwork), and " + k("Draw Inside") + " (clips every new object inside the selected shape, marked with dashed corner brackets).")
        , "Live objects & handles"),
        topic("blends-intertwine", "Live Blends & Intertwine",
            h3("Live Editable Path Blends")
            + p("Use the Blend tool (" + key("W") + ") or Object ▸ Blend ▸ Make… to interpolate shapes and colours between two or more paths. Blends render live on the GPU and stay editable:")
            + ul(["Select a blend and switch its spacing between " + k("Steps") + ", " + k("Distance") + " and " + k("Smooth") + " in the options bar above the canvas.",
                  "Select a blend and a path, then choose Object ▸ Blend ▸ Replace Spine to flow the steps along any custom curve.",
                  "Toggle Page vs Path orientation, Reverse Spine, Reverse Front to Back, Expand Blend or Release Blend at any time."])
            + h3("Intertwine (interactive over/under weaving)")
            + p("Select two or more overlapping objects and choose Object ▸ Intertwine ▸ Make to weave them over and under each other non-destructively. Dashed magenta weave zones appear on the canvas:")
            + ul([k("Click inside a zone") + " with Selection (" + key("V") + ") to cycle which object weaves in front.",
                  k("Drag a corner handle") + " to resize a zone, or drag inside a zone to move it.",
                  k("Shift+drag") + " across another overlap to add a new weave zone directly on the canvas.",
                  k("Alt+click") + " inside a zone to remove it, or use Object ▸ Intertwine ▸ Release to restore the plain group."])
        , "Live objects & handles"),
        topic("effects-distort", "Live Effects & Free Distort",
            p("Add non-destructive effects from the " + k("Effect") + " menu or the Appearance panel. Effects stay editable, reorderable and toggleable, and save inside SVG.")
            + h3("Vector path effects")
            + p("Offset Path, Round Corners, Zigzag, Roughen, Pucker & Bloat, Twist, Tweak, Free Distort, Scribble, Convert to Shape (Rectangle / Rounded Rectangle / Ellipse), Envelope Warp presets (Arc, Arch, Bulge, Flag, Wave, Rise, Inflate, Squeeze, Twist, Fisheye), and Transform copies.")
            + h3("Interactive Free Distort cage")
            + p("Apply Effect ▸ Distort & Transform ▸ Free Distort… to any shape or path. When the object is selected with Selection (" + key("V") + "), a dashed cyan 4-corner cage appears directly on the canvas — drag any diamond corner handle to pull the perspective live (Shift constrains to one axis; Escape cancels; release commits one undo step).")
            + h3("GPU-accelerated raster & artistic effects")
            + p("Blur, Drop Shadow, Inner Shadow, Outer Glow, Inner Glow, Feather, Recolour, plus artistic texture filters " + k("Film Grain") + ", " + k("Colour Halftone") + ", " + k("Mezzotint") + " and " + k("Glass Distortion") + " — all 11 raster effects run natively on Vulkan SkSL shaders when the GPU canvas is active.")
        , "Live objects & handles"),
        topic("dimensions-mockup", "Dimensions, Mockup & 3D Map Art",
            h3("Live Draggable Dimension Callouts")
            + p("Choose Object ▸ Dimension ▸ Add Width Dimension, Add Height Dimension, Add Radial Dimension or Add Angular Dimension to generate a portable SVG technical callout in the document's active units. Select any dimension group with Selection (" + key("V") + ") and drag its blue endpoint, offset, radius or ray handles directly on the canvas — the extension lines, arrows and measurement label recalculate live.")
            + h3("Mockup Surface Wrapping")
            + p("Select artwork and choose Object ▸ Mockup (Perspective Card, Cylinder / Mug, Curved Poster or T-Shirt Drape) to wrap the artwork onto a curved Coons-patch surface with Multiply lighting integration. Object ▸ Mockup ▸ Release Mockup restores the flat artwork.")
            + h3("3D & Materials + Map Art")
            + p("Path ▸ 3D & Materials extrudes, revolves or inflates any vector shape with rotation, roughness/metallic shading, procedural textures, " + k("Glass") + " and " + k("Brushed Metal") + " materials, and " + k("Studio") + " / " + k("Dramatic") + " / " + k("Soft Top") + " lighting presets. Choose a document symbol under " + k("Map Art") + " to project vector artwork cleanly onto the 3D surface UV.")
        , "Live objects & handles"),
        topic("appearance", "Colour, Appearance & Colour Guide",
            p("Every object has a fill and a stroke. The two wells at the bottom of the tool dock show them; the Colour panel edits them with HSL, RGB, CMYK or Lab sliders, a hue strip and a hex field. Click a swatch to set the fill, Shift+click for the stroke; " + key("Shift+X") + " swaps them and " + key("D") + " returns to white with a thin black stroke.")
            + h3("Colour Guide & Harmony Rules")
            + p("Open View ▸ Colour Guide to generate Complementary, Analogous, Triadic, Split Complementary, Tetradic and Monochromatic palettes with a live Tints / Base / Shades matrix. Click any cell to set the fill, Shift+click for the stroke, or save the harmony straight to Global Colours.")
            + h3("Gradients, patterns (Brick / Hex) and meshes")
            + p("Choose Linear or Radial in the Colour panel's paint type menu: double-click the bar to add a stop, drag to move it, or use the Gradient tool (" + key("G") + ") on the canvas. Choose Freeform for arbitrary colour points and lines. Patterns live in the Patterns tab; while editing a pattern, switch tile geometry between Grid, Brick by Row, Brick by Col, Hex by Row and Hex by Col.")
            + h3("Appearance, Width Profiles & Bristle Brush")
            + p("The Appearance panel lists fills, strokes and live effects in paint order. In Properties, apply built-in or custom saved " + k("Width Profile") + " presets (taper, bulge, double-wave, wedge) or switch on the GPU-native multi-strand " + k("Bristle Brush") + " for organic painterly strokes.")
            + h3("Global colours & Recolour Artwork")
            + p("Named global colours update every object that uses them; mark one as a spot colour for a named PDF plate. Select an illustration and choose Edit ▸ Recolour Artwork… to remap colours by harmony rule, preset palette or colour wheel, compare Original vs Recoloured, and apply in one undo step.")
        , "Colour, type & assets"),
        topic("typography", "Typography, Text Wrap & Fonts",
            p("The Type tool (" + key("T") + ") makes point text with a click and area text with a drag. To run text along a path, select the text and the path together and choose Type ▸ Text on Path. Editing happens on the canvas at the text's own size and angle: Enter starts a new line; Escape, Ctrl+Enter or a click elsewhere finishes and keeps the text.")
            + ul([k("Character") + " panel: family, weight, italic, size, leading, tracking, word spacing, horizontal and vertical scale, baseline shift, kerning, case, underline, strike-through and variable-font axes.",
                  k("Paragraph & Multi-column Area Type") + ": alignment, RTL and vertical text, indents, hyphenation, tab stops, linked text frames, plus 1–12 columns with adjustable gutter and Auto-Size height expansion.",
                  k("Area Text Wrap") + ": select any shape and enable Object ▸ Text Wrap ▸ Make Text Wrap (with adjustable offset) so nearby area text flows cleanly around it. Individual text frames can opt out with Ignore Text Wrap.",
                  k("OpenType & Glyphs") + ": quick toggles for stylistic sets (ss01–ss05), swashes, ligatures, small caps and fractions, plus a cross-workspace Glyphs panel (Type ▸ Glyphs…) with font picker, Unicode names and cursor-aware insertion.",
                  k("Find & Replace Font…") + ": Type ▸ Find & Replace Font… opens Document Fonts directly on the replacement tab to swap fonts across the entire document in one step.",
                  "Type ▸ Create Outlines… converts letters to paths; Touch Type (" + key("Shift+T") + ") moves, scales and turns individual characters while keeping text live."])
        , "Colour, type & assets"),
        topic("assets", "Symbols, brushes, styles & libraries",
            p("A " + k("symbol") + " is artwork you place many times; edit the original (double-click an instance) and every instance follows. Instances can be tinted, sprayed with Symbol Sprayer (" + key("Shift+S") + "), or mapped onto 3D shapes with Map Art. Object ▸ Symbol ▸ Make Symbol (" + key("F8") + ") turns a selection into one.")
            + p(k("Brushes") + " ride a path in place of its stroke: calligraphic, multi-strand bristle, scatter, art and pattern brushes. Properties ▸ Brush applies or expands a preset.")
            + p(k("Graphic styles") + " save an Appearance stack; " + k("text styles") + " save formatting. " + k("Libraries") + " (Assets workspace) share reusable items across documents, and " + k("Templates") + " start new documents from saved starters.")
        , "Colour, type & assets"),
        topic("trace-variables", "Image Trace & Data Variables",
            h3("Image Trace")
            + p("Select a placed raster image and choose Object ▸ Vectorize Image… to convert it into editable vector paths. Pick from 7 tracing presets (" + k("3 / 6 / 16 Colours") + ", " + k("High Fidelity Photo") + ", " + k("Silhouettes") + ", " + k("Line Art") + ", " + k("Technical Drawing") + "), toggle " + k("Ignore white") + " to drop background paper, or enable " + k("Thin lines (Line Art)") + " to thin strokes down to hairline filled shapes.")
            + h3("Data-Driven Variables")
            + p("Open File ▸ Data Variables… to paste a CSV table, bind its columns to text objects, images or shapes, then step through the rows or batch export one file per row to generate personalised variants (badges, packaging, labels) from a single template.")
        , "Colour, type & assets"),
        topic("artboards", "Artboards, grids & slices",
            p("An artboard is a page. The Artboards panel lists, renames, duplicates and arranges artboards, and each artboard's menu there includes " + k("Fit to artwork bounds") + " and " + k("Fit to selected art") + ". Object ▸ Artboards ▸ " + k("Convert Selection to Artboards") + " turns the selected objects into artboards. The Artboard tool (" + key("Shift+O") + ") draws and moves boards directly on the canvas.")
            + p("Named grids (rectangular, isometric or polar) and slices (also drawable directly with the Slice tool, " + key("Shift+K") + ") live in the same panel.")
        , "Print, files & export"),
        topic("print", "Print, Separations & GPU Soft Proof",
            p("File ▸ Colour Settings sets the working space (sRGB, Display P3 or Adobe RGB) and the press ICC profile used by CMYK sliders, CMYK Soft Proof and CMYK PDF export.")
            + h3("GPU CMYK 3D-LUT Soft Proof")
            + p("View ▸ Soft Proof ▸ CMYK previews your document through the active press ICC profile directly on the Vulkan GPU display shader (with Gamut Warning greying out-of-gamut colours) at full interactive frame rate.")
            + h3("Separations Preview & Ink Limit")
            + p("Open View ▸ Separations Preview to toggle Cyan, Magenta, Yellow and Black plates individually, enable Overprint Preview, set a Total Area Coverage (TAC) Ink Limit threshold with live peak readout, and click anywhere on the preview to sample exact C/M/Y/K ink percentages.")
            + h3("Press PDF & PDF/X-4")
            + p("PDF export writes DeviceCMYK and named Separation / DeviceN spot plates with tints and overprint, optional Ghostscript TIFF plate proofs, and PDF/X-4 with embedded output intent, trim/bleed boxes and internal preflight checks.")
        , "Print, files & export"),
        topic("export", "Asset Export & Exporting",
            h3("Asset Export batch panel")
            + p("Choose File ▸ Asset Export… to collect selected objects or artboards as named assets and export them all at once across multiple scales (" + k("1x") + ", " + k("2x") + ", " + k("3x") + ") and formats (" + k("PNG") + ", " + k("SVG") + ", " + k("WEBP") + ", " + k("PDF") + "). Asset lists save inside the SVG document.")
            + h3("Export workspace & background queue")
            + p("The Export workspace builds detailed jobs (document, one artboard, every artboard, slices or selection) with preflight checks, reusable presets and a background queue:")
            + ul([k("Pixels") + ": PNG (16-bit), JPEG, WebP, TIFF (16-bit), and layered OpenRaster (.ora) or Photoshop (.psd).",
                  k("Vectors") + ": SVG / SVGZ, PDF (embedded fonts, bleed, crop marks, RGB or press CMYK), Illustrator-compatible .ai, EPS, and DXF."])
        , "Print, files & export"),
        topic("files", "Files, AI/PDF import & recovery",
            p("SVG is the native format. File ▸ Open also imports " + k("AI, PDF, EPS, DXF, PSD and OpenRaster") + " locally on Linux — including modern native Illustrator editing data, PDF soft masks, transparency groups, mesh gradients, spot/DeviceN inks and embedded fonts — with one artboard per page. File ▸ Save As / Save a Copy also exports Illustrator-compatible AI, PDF and EPS copies without touching the original file.")
            + p("File ▸ Place Artwork brings in editable vectors or layered images; File ▸ Files & Linked Resources manages linked and embedded images (including one-click " + k("Unembed") + " and relink); Package for sharing bundles the document with its resources.")
            + p("Autosave keeps background recovery copies (File ▸ Recover Documents…), File ▸ Recent Versions… keeps five earlier snapshots per document, Help ▸ Import Report… details any import approximations, and Help ▸ Performance Report… reports the active Vulkan GPU and frame timings.")
        , "Print, files & export"),
        topic("keyboard", "Keyboard & custom shortcuts",
            p("Press " + key("?") + " for the full quick-reference sheet, or open " + k("Edit ▸ Keyboard Shortcuts…") + " to search, rebind or reset any tool shortcut.")
            + p("Essentials to learn first: " + key("V") + " select, " + key("A") + " direct select, " + key("P") + " pen, " + key("M") + " rectangle, " + key("L") + " ellipse, " + key("T") + " type, " + key("W") + " blend, " + key("Shift+R") + " liquify, " + key("Shift+N") + " shaper, " + key("Shift+D") + " drawing mode, " + key("Space") + " pan, " + key("Ctrl") + "+wheel zoom, " + key("Ctrl+Z") + " undo, " + key("Ctrl+G") + " group, " + key("Ctrl+D") + " transform again, " + key("Ctrl+Alt+Shift+V") + " paste on all artboards, " + key("Shift+X") + " swap colours, " + key("Tab") + " canvas only, " + key("F1") + " this guide on the active tool.")
        , "Print, files & export"),

        // ── tools, in the order of the dock ──────────────────────────────
        tool("select", "Selection",
            "Picks whole objects so you can move, scale, rotate or restyle them.",
            ["Click an object; Shift+click adds or removes one; drag from empty space for a marquee that takes everything it touches.",
             "Drag the object to move it; drag a handle to scale it; drag just outside a corner to rotate it.",
             "Double-click a group to work inside it, double-click text to edit it, press Escape to step back out."],
            "Draw two rectangles, click one, Shift+click the other, then drag a corner handle with Shift held: both scale together in proportion. Press Ctrl+G and they become a group that moves as one.",
            ["Shift keeps a move to one axis and a rotation to 15° steps; Alt drags a copy; Alt on a handle scales from the centre.",
             "The arrow keys nudge; Preferences sets how far.",
             "A locked or hidden object is not clickable; the Layers panel unlocks it."]),
        tool("node", "Direct Selection",
            "Edits the anchors and Bézier handles inside a path, and the parts of a group or compound shape, without moving the whole object.",
            ["Click a path to see its anchors; click an anchor to select it, Shift+click to gather several, or drag a marquee from empty space to take anchors from any path.",
             "Drag an anchor to move it, drag a handle to bend the curve on either side.",
             "Double-click a segment to add an anchor; double-click an anchor to switch it between corner and smooth; Delete removes selected anchors."],
            "Draw an ellipse, press A and click its edge. Drag the top anchor upward: the ellipse becomes an egg. Double-click that anchor and it turns into a corner with a point.",
            ["Shift+click a second path to edit both at once; a drag, Average or Delete lands on every selected anchor as one undo step.",
             "Path ▸ Anchor Type sets corner, smooth or symmetric for the selection."]),
        tool("lasso", "Lasso",
            "Selects everything inside a loop you draw, which is handy among crowded objects where a marquee would catch too much.",
            ["Drag a loop around the objects you want; let go and they are selected.",
             "Hold Shift to add another loop's worth to the selection."],
            "Scatter a dozen small circles, then lasso the six on the left with one sweep and press Delete.",
            ["Anything the loop only partly encloses is not selected: it goes by the object's bounds being inside."]),
        tool("pen", "Pen",
            "Draws paths anchor by anchor: straight segments from clicks, curves from drags.",
            ["Click to place a corner anchor; click again for a straight segment.",
             "Press and drag to place a smooth anchor: the drag pulls out its handles and the segment curves.",
             "Click the first anchor to close the shape, press Enter to leave it open, Backspace removes the last anchor, Escape cancels."],
            "Click four times for a diamond and close it on the first anchor. Now draw a wave: press-drag to the right on each anchor, alternating the drag up and down.",
            ["Switch to Direct Selection afterwards to adjust any anchor or handle.",
             "Alt+drag a handle to break the pair, so the two sides of an anchor bend independently."]),
        tool("curvature", "Curvature",
            "Draws a smooth curve that passes through the points you click, working out the handles for you.",
            ["Click each point the curve should pass through; the curve updates as you go.",
             "Alt+click for a corner point.",
             "Double-click, press Enter, or click the first point to finish."],
            "Click five points in a gentle S: the tool fits one flowing curve through them. Alt+click a sixth for a sharp turn and double-click to end.",
            ["Direct Selection edits the result like any path."]),
        tool("pencil", "Pencil",
            "Draws freehand; the stroke is simplified and smoothed into a clean path.",
            ["Drag to draw. Finish near where you started to close the shape, which keeps its fill.",
             "Smoothing in the options bar sets how much detail is dropped (in pixels); Steady lags the stroke behind the pointer to iron out shakes.",
             "With a stylus, Pressure varies nothing here; that is for the brushes."],
            "Set Smoothing to 4 and draw a loose cloud shape, ending where you began. It closes into a filled path with a handful of anchors.",
            ["A rectangle or ellipse under the Pencil is left alone; it draws a new path.",
             "Smooth (Alt+Shift+S) refines any path after the fact."]),
        tool("brush", "Paintbrush",
            "Paints a calligraphic stroke in the stroke colour with pointed ends, or applies the current brush preset (bristle, scatter, art or pattern) along the stroke.",
            ["Choose a preset or Plain stroke, and a width, in the brush strip above the canvas.",
             "Drag to paint. With a stylus, pressure narrows the nib; Pressure in the strip turns that off, Steady smooths a shaky hand.",
             "Save preset… keeps a setup; Use selected takes the brush from a selected path."],
            "Set width 12, paint a quick signature, then pick a scatter preset and drag again: copies of the preset's symbol follow the stroke.",
            ["Every stroke is an ordinary path with a brush on it; Properties ▸ Brush changes or removes the brush later, Expand turns it into plain artwork."]),
        tool("calligraphy", "Calligraphy",
            "Paints with a flat nib held at an angle: wide where the stroke crosses the nib, thin where it runs along it, the way a broad pen writes.",
            ["Set Width, Angle, Thinness (the least the nib leaves) and Fixation (100% holds the angle, 0% keeps the nib square to the stroke) in the options bar.",
             "Drag to write; the stroke thickens and thins on its own.",
             "With a stylus, pressure applies and a pen that reports tilt turns the nib to its lean (Tilt turns that off)."],
            "Width 16, Angle 30°, Thinness 15%: write a lowercase letter and watch the down-strokes come out thick and the joins thin.",
            ["Sharp turns become corners in the outline so the letter stays crisp."]),
        tool("blob", "Blob Brush",
            "Paints filled shapes rather than strokes, and merges each stroke into any shape it touches that wears the same fill, so a drawing builds up as a few clean shapes.",
            ["Set a Width; the ink colour is the stroke colour, or the fill when there is no stroke.",
             "Drag to paint; a click is a dab.",
             "Paint over an existing same-coloured shape and the two become one object."],
            "Paint a blue blob, then another overlapping it: one shape, not two. Now change the fill to red and paint again: a separate shape, because the colour differs.",
            ["Only shapes with that fill and no stroke merge.",
             "Pressure and Steady work as for the Paintbrush."]),
        tool("smooth", "Smooth",
            "Refits a stretch of a path as a smoother curve through fewer anchors, keeping the ends of the stretch where they are.",
            ["Select a path (or let the tool pick up the one under the pointer).",
             "Drag along the part that needs smoothing; the anchors under the drag are refitted.",
             "Smoothing in the options bar sets how much detail goes."],
            "Draw a jagged line with the Pencil at Smoothing 0, then drag the Smooth tool over its middle: the bumps flatten while both ends stay put.",
            ["A rectangle or ellipse becomes a path the first time it is smoothed."]),
        tool("reshape", "Reshape",
            "Pulls a path as if it were elastic: the point you grab follows the pointer exactly and nearby anchors follow by less the further away they are.",
            ["Select a path.",
             "Press on it (an anchor is added there if you press on a segment) and drag.",
             "Radius in the options bar sets how far the pull reaches."],
            "Draw a straight line, set Radius 200, press its middle and drag downward: the whole line bows into a curve instead of one corner jumping.",
            ["A small radius moves a detail; a large one moves a region."]),
        tool("shapebuilder", "Shape Builder",
            "Merges or erases the regions where selected shapes overlap, so overlapping outlines become the pieces you actually want.",
            ["Select two or more overlapping shapes.",
             "Drag across the regions to join; they become one shape. Hold Alt and drag to erase regions instead.",
             "Gap in the options bar bridges outlines that nearly meet."],
            "Draw three overlapping circles, select them all, and drag through the two outer lobes and the centre: a single shape remains, with the leftover crescents still there as their own objects.",
            ["Whatever nobody claimed stays behind untouched.",
             "The Pathfinder panel does the same by button: Unite, Minus Front, Intersect, Exclude, and the pathfinders."]),
        tool("livepaint", "Live Paint",
            "The bucket creates linked fills inside editable boundaries. Move a boundary and its regions follow.",
            ["Select plain shapes or open lines that enclose an area. The first fill creates a Live Paint group; Path ▸ Live Paint ▸ Make creates it beforehand.",
             "Choose the default fill with nothing selected, select the group, then click a highlighted region. Alt+click samples its actual fill; None clears it.",
             "Use Direct Selection to move or edit the boundary paths. Gap in the options bar joins nearby endpoints without changing the visible strokes.",
             "Paint edges applies the default stroke between intersections. Alt+click samples its stroke; None clears it. Path ▸ Live Paint ▸ Merge Groups joins selected groups in one parent."],
            "Draw a circle with a line through it, select both, and colour each half. Move the line with Direct Selection: both colours follow the new divider.",
            ["Path ▸ Live Paint ▸ Expand to Paths freezes the current fills as ordinary paths. Release Boundaries discards the region fills and returns the original outlines.",
             "Live Paint survives SVG save/reopen and copying; other SVG viewers see the current appearance. Split regions inherit colour; merged regions use a compatible existing fill, preferring the most recently painted when tied."]),
        tool("knife", "Knife",
            "Cuts shapes apart along a line you drag, or splits a path at a click.",
            ["Drag through one or more shapes; each is cut into two along the line.",
             "Click on a path to split it at that point (scissors); a closed shape becomes open."],
            "Draw a rectangle and drag the knife diagonally through it: two triangles, each with the original appearance.",
            ["Shift keeps the cut straight."]),
        tool("eraser", "Eraser",
            "Takes the swept nib out of shapes: a bite leaves a notch, a stroke right through splits the shape, and a shape with nothing left goes.",
            ["Set a Width. With a selection, only the selected shapes are erased; with none, anything under the nib.",
             "Drag across the artwork.",
             "Pressure narrows the nib on a stylus; Steady smooths the sweep."],
            "Draw a filled circle and drag the eraser across its top: a bite. Drag straight through the middle: two halves.",
            ["Strokes, lines, images and text are left alone; the eraser works on fills."]),
        tool("width", "Width",
            "Varies a stroke's width along its length by placing width points; the stroke draws as a tapered outline.",
            ["Select a stroked path.",
             "Drag on the path where the width should change: outward widens, inward narrows. Add as many points as you like.",
             "Alt+click a point removes it; Uniform width in the options bar drops the profile."],
            "Draw a curved line with a 6 px stroke, then drag outward at its middle and inward near each end: a brush-like stroke that swells and tapers.",
            ["Shift snaps a width to quarters of the base width.",
             "Path ▸ Outline Stroke bakes the profile into a filled shape; plain SVG viewers see the base width."]),
        tool("rotate", "Rotate",
            "Turns the selection about a reference point you can move.",
            ["Select something. The reference point starts at the centre; click anywhere to move it.",
             "Drag to rotate; Shift snaps to 15°.",
             "Alt+drag rotates a copy; Alt+click opens the numeric dialog."],
            "Draw a petal, click at its base to put the point there, then Alt+drag round by 45° six times: a flower of copies around one centre.",
            ["The reference point clears when the selection changes."]),
        tool("scale", "Scale",
            "Resizes the selection about a reference point.",
            ["Select something; click to place the reference point.",
             "Drag away from the point to enlarge, toward it to shrink; Shift keeps proportions.",
             "Alt+drag scales a copy; Alt+click opens the numeric dialog."],
            "Put the point at a shape's bottom-left corner and drag: it grows from that corner instead of the centre.",
            []),
        tool("shear", "Shear",
            "Slants the selection about a reference point.",
            ["Select something; click to place the reference point.",
             "Drag sideways to slant; Shift holds the shear to one axis.",
             "Alt+drag shears a copy; Alt+click opens the numeric dialog."],
            "Shear a rectangle sideways by dragging along its base: a parallelogram, the start of a cast shadow.",
            []),
        tool("reflect", "Reflect",
            "Mirrors the selection across an axis through a reference point.",
            ["Select something; click to place the reference point.",
             "Drag to set the mirror axis through the point; Shift snaps it to 45° steps.",
             "Alt+drag mirrors a copy; Alt+click opens the numeric dialog."],
            "Draw half a face, put the point on its centre line, and Alt+drag straight down: the other half appears as a mirrored copy.",
            []),
        tool("envelope", "Envelope",
            "Bends artwork to fit a mesh you pull about; the object stays live underneath.",
            ["Path ▸ Envelope Distort ▸ Make with Mesh… lays a rows × columns mesh over the selection.",
             "With the Envelope tool, drag the mesh points and their handles; the artwork follows.",
             "Release takes the envelope off; Expand bakes the bent outline into a path."],
            "Set a word in large type, make a 2 × 2 envelope, and drag the top two points upward: the word arches. Edit the text and the arch stays.",
            ["It is a live effect in the Appearance panel, so it saves with the file and can be switched off."]),
        tool("perspective", "Perspective Grid",
            "Draws shapes on planes that converge to one or two vanishing points.",
            ["View ▸ Perspective Grid creates a one- or two-point grid. Drag the origin, horizon and vanishing points with the Perspective Grid tool.",
             "Choose Left, Right or Ground (Front, Side or Ground in one-point mode). Keep Draw on Plane enabled, then use a shape tool.",
             "Shift constrains the shape on its plane; Alt draws from the centre. Snap to Grid uses uniform spacing in plane coordinates.",
             "Turn Draw on Plane off for ordinary shapes. Named grids and all their settings are saved in the document and can be undone."],
            "Draw a tall rectangle on the left plane, switch to the right plane and draw its other wall. Both walls converge toward their vanishing points.",
            ["Projected shapes become editable vector paths. Existing artwork stays where it is when the grid changes."]),
        tool("puppet", "Puppet Warp",
            "Bends a vector shape with holding pins while keeping its source geometry editable.",
            ["Choose Puppet Warp and click a shape to add pins. Place a few pins before posing: a pin left in place holds that part still.",
             "Drag a pin to pose the artwork; Shift keeps the movement on one axis. The X/Y fields set precise positions.",
             "Alt+click or Delete removes a pin without changing the pose. Escape cancels a drag; Undo reverses the whole drag.",
             "Reset Pose restores the source shape with the remaining pins. Release removes the warp; Expand bakes its appearance."],
            "Draw an arm, add pins at the shoulder, elbow and wrist, then drag the wrist upward. The other pins hold the shoulder and elbow.",
            ["Works on a vector shape, compound path, unformatted text, image or shared group rig. Rotate turns artwork around a pin; Depth orders overlapping group pieces and image regions. Expand symbols, nested rigs and clipped artwork first.",
             "Up to 32 pins. After 16 changes to an already posed pin layout, reset or expand before changing the layout again.",
             "Saved SVGs retain the source and include posed paths or images for other viewers. Image previews are limited to 2048 pixels per side; Release restores original pixels."]),
        tool("freetransform", "Free Transform",
            "One box for scaling, rotating, shearing and distorting the selection.",
            ["Drag a handle to scale; drag just outside a corner to rotate.",
             "Hold Ctrl on a side handle to shear along that edge, or on a corner to pull that corner alone.",
             "Perspective mode moves the corner's partner the opposite way for a symmetric trapezoid; Distort mode frees every corner. Alt works from the centre."],
            "Draw a rectangle, switch to Perspective and drag a top corner inward: a road running into the distance.",
            ["A distorted rectangle, ellipse or line becomes a path; text, images and symbol instances take the nearest affine fit."]),
        tool("roundedrect",
            "Rounded Rectangle",
            "Draws a rectangle with rounded corners that remain editable in Properties.",
            ["Set Radius above the canvas, then drag the box.", "Hold Shift for a square or Alt to draw from the centre; Up/Down changes the radius.", "Change corner radii in Properties after drawing."],
            "Set Radius to 12 and draw a 160 by 80 box for a button.",
            ["The radius is clamped to half the shorter side."]),
        tool("arc",
            "Arc",
            "Draws an editable open curve between two endpoints.",
            ["Choose Bend: 1 and -1 curve in opposite directions, 0 is straight.", "Drag from the start to the end; Shift makes equal width and height.", "Use Direct Selection to reshape the curve later."],
            "Set Bend to 1, hold Shift and drag diagonally to draw a quarter-circle arc.",
            ["Up/Down adjusts Bend. The arc uses a stroke with no fill."]),
        tool("rectgrid",
            "Rectangular Grid",
            "Draws an outer rectangle with evenly spaced horizontal and vertical divider lines.",
            ["Set H dividers and V dividers in the options bar.", "Drag a box; Shift keeps it square, Alt draws from the centre.", "Up/Down changes horizontal dividers; Left/Right changes vertical dividers."],
            "Set both divider counts to 2 and draw a three-by-three grid.",
            ["The result is one editable compound path, not a guide grid or live table."]),
        tool("polargrid",
            "Polar Grid",
            "Draws concentric elliptical rings and radial spokes as an editable path.",
            ["Set Rings and Spokes in the options bar.", "Drag an oval, or hold Shift for circles; Alt draws from the centre.", "Up/Down changes rings; Left/Right changes spokes."],
            "Set Rings to 4 and Spokes to 8, then Shift-drag a circular grid.",
            ["Rings includes the outer ring. Zero spokes gives rings only."]),
        tool("addanchor",
            "Add Anchor Point",
            "Inserts an anchor on an existing path without changing the curve.",
            ["Click a path edge between two anchors.", "Use Direct Selection to move the new anchor or its handles."],
            "Add an anchor halfway along an arc, then use A to pull it outward.",
            ["Rectangles, ellipses and lines become editable paths in the same undo step. Existing anchors are not duplicated."]),
        tool("deleteanchor",
            "Delete Anchor Point",
            "Removes an anchor and reconnects the remaining path.",
            ["Click the anchor to remove.", "Undo restores the anchor if the new curve is not what you intended."],
            "Remove a corner from a rectangle to turn it into a triangle.",
            ["Removing an anchor can change the curve. Removing the final anchor removes the object."]),
        tool("anchorconvert",
            "Anchor Point",
            "Changes an anchor between a sharp corner and a point with symmetric curve handles.",
            ["Click an anchor to collapse its handles into a corner.", "Drag from an anchor to pull out equal, opposite handles; Shift constrains their angle.", "Escape cancels a drag. Direct Selection edits the handles afterward."],
            "Drag out handles from the middle anchor of an angular path, then click it to make a corner again.",
            ["The anchor stays in place while you pull its handles. Shape conversion and the edit undo together."]),
        tool("scissors",
            "Scissors",
            "Splits a path at a clicked point on its edge.",
            ["Click inside an open path to split it into two objects.", "Click a closed path to open it at that point; a second cut can separate a piece.", "Use Direct Selection to move the new endpoints."],
            "Draw a circle, click its top with Scissors, then click its bottom to separate two halves.",
            ["Click the outline, not the filled interior. Open endpoints are already split. Knife remains available for dragging cuts through filled shapes."]),
        tool("magicwand",
            "Magic Wand",
            "Selects objects whose representative fill colours are within an RGB colour tolerance.",
            ["Set Tolerance above the canvas; 0 matches the same colour.", "Click an object to select matching fills; Shift adds matches and Alt removes them.", "Click empty space to clear the selection."],
            "Draw two red shapes and one blue shape, then click a red shape to select both reds.",
            ["Hidden and locked shapes are excluded. A match inside a group selects the group. Gradients use a representative colour; this is not a per-pixel colour selection."]),
        tool("rect", "Rectangle",
            "Draws rectangles and squares.",
            ["Drag from one corner to the opposite one.",
             "Shift keeps it square; Alt draws from the centre.",
             "The Corner radius in the Properties panel rounds the corners afterwards."],
            "Drag a wide rectangle, then set Corner radius to 12: a rounded button.",
            ["It stays a rectangle you can resize until an edit turns it into a path."]),
        tool("ellipse", "Ellipse",
            "Draws ellipses and circles, and arcs, chords and pie slices of them.",
            ["Drag across the bounding box.",
             "Shift keeps it a circle; Alt draws from the centre.",
             "In the Properties panel, Start and End angles cut an arc; Kind chooses slice (through the centre), chord or open arc."],
            "Draw a circle and set Start 0, End 270, Kind slice: a pie with a quarter missing.",
            ["It stays an ellipse: move, resize and edit it as one."]),
        tool("polygon", "Polygon",
            "Draws regular polygons.",
            ["Drag from the centre; the pointer sets the size and rotation.",
             "Press Up or Down while dragging to change the number of sides; Shift keeps it upright.",
             "Sides also sits in the options bar."],
            "Drag out a hexagon (six sides is the default), then copy it six times around a centre with the Rotate tool for a honeycomb.",
            ["The shape is an ordinary path; its sides are remembered in the file."]),
        tool("star", "Star",
            "Draws stars.",
            ["Drag from the centre; Up and Down change the number of points; Shift keeps it upright.",
             "Points and the inner radius (how spiky) are in the options bar."],
            "Five points at 40% inner radius is a classic star; 12 points at 85% makes a badge.",
            []),
        tool("spiral", "Spiral",
            "Draws a spiral as a stroked path.",
            ["Drag from the centre; Up and Down change the number of segments (quarter turns).",
             "Decay in the options bar sets how fast it tightens; Shift keeps the start upright."],
            "Segments 12, Decay 80% gives a nautilus; Decay 95% gives a loose coil.",
            []),
        tool("arrow", "Arrow",
            "Draws an arrow as a filled shape.",
            ["Drag from the tail to the tip; Shift snaps the angle.",
             "Head, Width and Shaft are in the options bar."],
            "Drag a short arrow and set the head width larger than the shaft: a pointer for a diagram. Afterwards, Direct Selection moves any corner.",
            ["For an arrowhead on an existing stroke, use the Appearance panel's Arrowheads row instead."]),
        tool("callout", "Callout",
            "Draws a speech box with a tail.",
            ["Drag the box; the tail comes out below. Shift keeps the box square.",
             "Corner radius is in the options bar."],
            "Drag a callout, then with Direct Selection drag the tail's tip to the mouth it belongs to.",
            []),
        tool("line", "Line",
            "Draws a straight line.",
            ["Drag from one end to the other; Shift snaps to 45° steps."],
            "Draw a line, then in the Appearance section of the Properties panel switch Dashed on and choose an arrowhead for the End. Dash and Gap fields appear below the switch: type the length of each.",
            []),
        tool("gradient", "Gradient",
            "Edits gradient handles and freeform colour points on the canvas, and slides, scales or turns a pattern fill.",
            ["Give the shape a linear or radial gradient in the Colour panel, then choose the Gradient tool.",
             "Drag across the shape to set the direction (Shift constrains); drag the round start or square end handle to adjust.",
             "Double-click the line to add a stop, click a stop to edit its colour in the Colour panel, drag a stop's diamond off to remove it.",
             "For Freeform, choose it in the Colour panel: click inside the shape to add a colour point, drag points to move, Alt+click or Delete to remove. The colour controls, Spread and Opacity edit the selected point."],
            "Fill a rectangle with a linear gradient and drag from its top to its bottom: the sky. Double-click the middle of the line and give that stop a pale colour: a horizon glow.",
            ["Over a pattern fill the tool outlines a tile: drag inside to slide the tiling, the corner handle scales, the ring rotates."]),
        tool("mesh", "Gradient Mesh",
            "Gives a shape a grid of coloured points blended smoothly between them: skies, skin, metal.",
            ["Click a plain shape: it gets a 2 × 2 mesh with its lines through the click. Object ▸ Create Gradient Mesh… lays a chosen grid instead.",
             "Click a point and colour it with the Colour panel or a swatch; drag a point to move it, drag its handles to bend the lines.",
             "Click inside a patch to add a row and a column through the pointer (Shift adds only the row, Ctrl only the column); Alt+click an inner point to remove its lines."],
            "Draw a circle, click it with the Mesh tool, click the top-left point and pick white: a highlight fades out across a sphere.",
            ["Adding lines never changes the picture, only what you can pull.",
             "Saved as an SVG 2 mesh with a flat fallback colour, so browsers show a flat fill where OmaVector and Inkscape show the mesh."]),
        tool("eyedropper", "Eyedropper",
            "Copies the look of one object onto the selection: its whole appearance, just the fill, just the stroke, or its text formatting.",
            ["Select the objects to change; choose what to copy in the options bar.",
             "Click the object to copy from.",
             "With nothing selected the click sets the defaults for the next shapes; Alt+click paints the selection's look onto the clicked object instead."],
            "Style one heading, select three more, set the eyedropper to Text and click the styled one: all four match.",
            []),
        tool("text", "Type",
            "Sets type: point text from a click, area text from a drag.",
            ["Click to start point text and type; it grows as you go.",
             "Drag a frame for area text; the words wrap inside it.",
             "For text along a path, select the text and the path with the Selection tool and choose Type ▸ Text on Path; Type ▸ Release from Path takes it off again.",
             "Enter starts a new line. Escape, Ctrl+Enter or a click elsewhere finishes and keeps the text; Ctrl+Z steps back while you type."],
            "Drag a frame, type a paragraph, then in the Paragraph panel set Justify and turn on hyphenation: a clean column of text. Alt+Shift+T switches between point and area text.",
            ["The Character and Paragraph panels in the Typography workspace hold every setting; that workspace's options bar has the common ones.",
             "Double-click any text with the Selection tool to edit it."]),
        tool("touchtype", "Touch Type",
            "Moves, scales and turns single characters while the text stays live and editable.",
            ["Click one character: it gets its own box.",
             "Drag it anywhere; pull a corner to scale it; turn it with the handle above (Shift snaps to 15°).",
             "Alt+click puts a character back."],
            "Set the word 'jump', click the 'j' and drag it a little higher and larger: a playful logotype that still spell-checks.",
            ["Edit the words or change the font and the moved characters keep their moves."]),
        tool("artboard", "Artboard",
            "Draws new artboards and moves or resizes existing ones on the canvas.",
            ["Drag on the pasteboard to draw a new artboard.",
             "Drag an existing board to move it with its artwork (Alt leaves the artwork behind, Shift keeps to one axis); drag a handle to resize it (Shift keeps the proportions).",
             "Click a board to open its options: name, size, bleed, margin, background."],
            "Draw a second artboard beside the first and drag a copy of your logo onto it: two pages in one file, each exportable on its own.",
            ["The Artboards panel renames, reorders, duplicates and arranges them."]),
        tool("hand", "Hand",
            "Scrolls the canvas.",
            ["Drag to pan.",
             "Holding Space does the same from any tool, without switching."],
            "Zoom in on a detail, hold Space and drag to slide around it, let go to carry on drawing.",
            []),
        tool("zoom", "Zoom",
            "Zooms the view.",
            ["Click to zoom in at that point; Alt+click zooms out.",
             "Drag a box to zoom to it.",
             "Ctrl + wheel zooms at the pointer from any tool; Ctrl+0 fits the artboard, Ctrl+1 shows 100%."],
            "Drag a box around a small logo to fill the window with it, then Ctrl+0 to see the whole artboard again.",
            []),
        tool("measure", "Measure",
            "Measures the distance, offsets and angle between two points.",
            ["Drag from the first point to the second.",
             "Read the distance, the X and Y offsets and the angle on the canvas and in the options bar, in the document units."],
            "Measure from the corner of an artboard to a logo to check its margin before export.",
            []),
        tool("liquify", "Liquify",
            "Deforms path outlines organically with a brush: Warp, Twirl, Pucker, Bloat, Scallop, Crystallize and Wrinkle.",
            ["Choose a distortion mode, Radius and Intensity in the options bar.",
             "Drag across a selected path (or any path under the brush) to push, swirl or pinch its outline.",
             "Hold Alt to reverse directional modes such as Twirl, Pucker and Bloat; Escape cancels the stroke."],
            "Draw a circle, pick Liquify (Shift+R), choose Twirl and hold over its edge to pull a smooth vortex swirl.",
            ["Bracket keys [ and ] resize the Liquify brush directly on the canvas.",
             "Segments inside the brush subdivide automatically so curves stay smooth."]),
        tool("join", "Join",
            "Scrubs across two open path endpoints or crossing open tails to trim and connect them into one continuous path.",
            ["Draw two open paths whose ends nearly touch or cross each other.",
             "Drag the Join tool across the meeting area: crossing tails trim cleanly at their intersection, and nearby ends link together."],
            "Sketch two overlapping corner strokes with the Pen or Pencil, then scrub across the X they form with Join to produce a sharp, clean corner.",
            ["Scrubbing across both ends of a single open path closes it."]),
        tool("shaper", "Shaper",
            "Turns rough hand-drawn sketches into crisp rectangles, circles, triangles, polygons and lines, and merges or removes overlapping shapes with a scribble.",
            ["Sketch a rough circle, box, triangle, polygon or straight line: it snaps into clean vector geometry on release.",
             "Hold Shift while sketching to snap squares and circles.",
             "Scribble back and forth across overlapping shapes to unite them (hold Alt to subtract the front shape instead)."],
            "Sketch a circle overlapping a rectangle, then scribble across both with Shaper to merge them into a single silhouette.",
            []),
        tool("blend", "Blend",
            "Creates smooth intermediate shapes and colour steps between two vector objects.",
            ["Set the number of Steps in the options bar.",
             "Click the first vector shape (marked with a badge), then click the second shape.",
             "Hold Shift while clicking the second shape to keep chaining blends onto a third shape."],
            "Draw a small blue circle and a large orange square, pick Blend (W), set 8 steps and click both shapes.",
            ["Each blend creates one editable group and undoes in a single step."]),
        tool("symbolspray", "Symbol Sprayer",
            "Sprays instances of the active symbol across the canvas and lets you Shift, Scrunch, Size, Spin, Stain or Screen existing instances with a brush.",
            ["Choose Spray mode to scatter instances along your drag, setting Radius and Density in the options bar.",
             "Switch to Shift, Scrunch, Size, Spin, Stain or Screen to adjust existing symbol instances within the brush circle.",
             "Hold Alt in Scrunch, Size, Spin or Screen mode to reverse the effect."],
            "Pick Symbol Sprayer (Shift+S), drag across the artboard to scatter stars, then switch to Size and Spin to vary them naturally.",
            ["Bracket keys [ and ] resize the brush radius.",
             "If the document has no symbols yet, spraying creates one from your selection or a starter star symbol automatically."]),
        tool("slice", "Slice",
            "Draws, selects, moves and resizes named export slices directly on the canvas.",
            ["Drag on empty space to draw a new slice (Shift constrains a square).",
             "Click an existing slice to select it, drag inside to move it, or pull its eight handles to resize it.",
             "Edit X, Y, W and H in the options bar or press Delete to remove the selected slice."],
            "Drag slices around three icons on an artboard, then export Slices from the Export workspace to write one file per icon.",
            []),
        tool("livepaintselect", "Live Paint Selection",
            "Selects individual faces and boundary edges inside a Live Paint group without expanding it.",
            ["Click a face or edge inside a Live Paint group (Shift+click adds or removes regions).",
             "Use Apply Fill, Apply Stroke or Clear Paint in the options bar — or press Delete to clear paint from the selection."],
            "Create a Live Paint group, pick Live Paint Selection (Shift+L), Shift+click three faces and click Apply Fill to colour them together.",
            []),
        tool("perspectiveselect", "Perspective Selection",
            "Moves and duplicates objects directly along the active Perspective Grid plane with real foreshortening.",
            ["Create a grid from View ▸ Perspective Grid and pick Left, Right or Ground in the options bar.",
             "Drag an object with Perspective Selection (Shift+V) to slide it deeper or closer along that plane.",
             "Hold Shift to lock to one plane axis, or Alt+drag to leave a copy behind in perspective."],
            "Draw a rectangle on the Left wall, then Alt+drag it with Perspective Selection to place evenly foreshortened windows down the wall.",
            []),
        tool("graph", "Graph",
            "Draws editable vector Column, Bar, Line, Pie and Area charts from tabular data.",
            ["Choose a chart type in the options bar and drag a box (or click) on the canvas.",
             "Click Edit Data… in the options bar to enter comma- or tab-separated rows (Label, Series 1, Series 2…).",
             "Select any existing graph group later to change its chart type or edit its data live."],
            "Pick Graph (J), drag a box on the artboard, then switch between Column, Line and Pie in the options bar.",
            ["Graphs save as ordinary portable SVG groups so they open cleanly in browsers and other editors."])
    ]
    const order = [
        "Start here",
        "Live objects & handles",
        "Colour, type & assets",
        "Print, files & export",
        "Selection & view tools",
        "Drawing & path tools",
        "Brushes, paint & blends",
        "Transform, type & graphs"
    ]
    const out = []
    for (var gi = 0; gi < order.length; ++gi) {
        for (var ii = 0; ii < items.length; ++ii)
            if (items[ii].group === order[gi]) out.push(items[ii])
    }
    return out
}
