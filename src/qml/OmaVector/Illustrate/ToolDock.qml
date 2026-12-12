pragma ComponentBehavior: Bound
import QtQuick
import OmaVector.Ui
import "../App/ToolShortcuts.js" as ToolShortcuts

// Two-column, scrollable tool grid. Every entry has a working canvas tool.
Rectangle {
    id: root
    property var shell: null
    property var canvas: null
    readonly property string paintTarget: shell ? shell.activePaintTarget : "fill"
    readonly property string paintKind: paintTarget === "fill" ? backend.fillKind : backend.strokeKind
    implicitWidth: Theme.wToolGrid
    color: Theme.panelBg
    Rectangle { anchors.right: parent.right; width: Theme.hairline; height: parent.height; color: Theme.border }

    readonly property var tools: [
        ["select", "mouse-pointer-2", qsTr("Selection — click or drag a marquee to select whole objects; drag them to move, handles to scale; Shift adds to the selection"), ToolShortcuts.forTool("select"), true],
        ["node", "mouse-pointer", qsTr("Direct Selection — select and drag anchors and handles inside a path; drag a marquee across several paths at once"), ToolShortcuts.forTool("node"), true],
        ["magicwand", "sparkles", qsTr("Magic Wand — click a colour to select objects with similar fills; Shift adds matches, Alt removes; Tolerance in the options bar"), ToolShortcuts.forTool("magicwand"), true],
        ["lasso", "lasso", qsTr("Lasso — draw a loop around objects to select them (Shift adds)"), ToolShortcuts.forTool("lasso"), true],
        ["addanchor", "plus", qsTr("Add Anchor Point — click a path edge to insert an anchor without changing the curve"), ToolShortcuts.forTool("addanchor"), true],
        ["deleteanchor", "minus", qsTr("Delete Anchor Point — click an anchor to remove it from its path"), ToolShortcuts.forTool("deleteanchor"), true],
        ["anchorconvert", "spline", qsTr("Anchor Point — click an anchor for a sharp corner; drag from it to pull symmetric curve handles; Shift constrains the handle angle"), ToolShortcuts.forTool("anchorconvert"), true],
        ["pen", "pen-tool", qsTr("Pen — click for corners, drag for curves; click the first anchor to close; Enter ends an open path"), ToolShortcuts.forTool("pen"), true],
        ["curvature", "spline", qsTr("Curvature — click points and a smooth curve runs through them; Alt+click for a corner; double-click or Enter ends"), ToolShortcuts.forTool("curvature"), true],
        ["pencil", "pencil", qsTr("Pencil — draw freehand; end near the start to close"), ToolShortcuts.forTool("pencil"), true],
        ["brush", "paintbrush", qsTr("Paintbrush — a calligraphic stroke in the stroke colour; Width in the options bar"), ToolShortcuts.forTool("brush"), true],
        ["calligraphy", "pen", qsTr("Calligraphy — a flat nib held at an angle: wide across it, thin along it; Width, Angle, Thinness and Fixation in the options bar"), ToolShortcuts.forTool("calligraphy"), true],
        ["blob", "brush", qsTr("Blob Brush — paint a filled shape in the ink colour; it joins any shape it touches that already wears that fill; Width in the options bar"), ToolShortcuts.forTool("blob"), true],
        ["smooth", "waves", qsTr("Smooth — drag along a selected path to smooth its anchors and take out the fussy ones; Smoothing in the options bar sets how much; nothing selected: the path under the pointer"), ToolShortcuts.forTool("smooth"), true],
        ["reshape", "spline-pointer", qsTr("Reshape — press on a selected path and drag to pull it; anchors within the Radius follow, fading with distance; nothing selected: the path under the pointer"), ToolShortcuts.forTool("reshape"), true],
        ["liquify", "droplet", qsTr("Liquify — drag across paths to Warp, Twirl, Pucker, Bloat, Scallop, Crystallize or Wrinkle them; Mode, Radius and Intensity in the options bar; Alt reverses"), ToolShortcuts.forTool("liquify"), true],
        ["join", "link-2", qsTr("Join — scrub across two open path endpoints or crossing tails to trim and join them into one continuous path"), ToolShortcuts.forTool("join"), true],
        ["shaper", "shapes", qsTr("Shaper — sketch rough shapes to snap them into clean rectangles, circles, triangles, polygons or lines; scribble over overlapping shapes to merge them (Alt subtracts)"), ToolShortcuts.forTool("shaper"), true],
        ["shapebuilder", "combine", qsTr("Shape Builder — select overlapping shapes, then drag across regions to merge them (Alt erases)"), ToolShortcuts.forTool("shapebuilder"), true],
        ["livepaint", "paint-bucket", qsTr("Live Paint — select shapes or lines that enclose an area, then click to create a live group and fill a region; colours follow boundary edits; Alt+click samples; Gap joins nearby endpoints"), ToolShortcuts.forTool("livepaint"), true],
        ["livepaintselect", "wand", qsTr("Live Paint Selection — click faces or edges inside a Live Paint group to select them (Shift adds); apply fill or stroke from the options bar, Delete clears paint"), ToolShortcuts.forTool("livepaintselect"), true],
        ["scissors", "scissors", qsTr("Scissors — click a path edge or anchor to split an open path or open a closed path"), ToolShortcuts.forTool("scissors"), true],
        ["knife", "scissors", qsTr("Knife — drag through shapes to cut them apart; click on a path to split it there (scissors)"), ToolShortcuts.forTool("knife"), true],
        ["eraser", "eraser", qsTr("Eraser — drag across shapes to take the nib out of them; Width in the options bar; with a selection it erases from that alone"), ToolShortcuts.forTool("eraser"), true],
        ["width", "move-horizontal", qsTr("Width — drag on a stroked path to set its width there; Shift snaps to quarters, Alt+click removes a point"), ToolShortcuts.forTool("width"), true],
        ["rotate", "rotate-cw", qsTr("Rotate — drag to turn the selection around the reference point; click moves the point; Shift snaps to 15°; Alt+drag copies; Alt+click opens the dialog"), ToolShortcuts.forTool("rotate"), true],
        ["scale", "maximize-2", qsTr("Scale — drag to resize the selection from the reference point; click moves the point; Shift keeps proportions; Alt+drag copies; Alt+click opens the dialog"), ToolShortcuts.forTool("scale"), true],
        ["shear", "move-diagonal", qsTr("Shear — drag to slant the selection about the reference point; click moves the point; Shift keeps to one axis; Alt+drag copies; Alt+click opens the dialog"), ToolShortcuts.forTool("shear"), true],
        ["reflect", "flip-horizontal-2", qsTr("Reflect — drag to set the mirror axis through the reference point; click moves the point; Shift snaps to 45°; Alt+drag copies; Alt+click opens the dialog"), ToolShortcuts.forTool("reflect"), true],
        ["envelope", "grid-2x2", qsTr("Envelope — drag the points and handles of an object's envelope mesh to bend it (Path ▸ Envelope Distort ▸ Make with Mesh… puts one on)"), ToolShortcuts.forTool("envelope"), true],
        ["perspective", "grid-3x3", qsTr("Perspective Grid — View menu creates a grid; drag its horizon, vanishing points and origin; choose a plane before drawing shapes"), ToolShortcuts.forTool("perspective"), true],
        ["perspectiveselect", "axis-3d", qsTr("Perspective Selection — drag objects along the active perspective plane with foreshortening; Shift constrains to one plane axis; Alt+drag copies"), ToolShortcuts.forTool("perspectiveselect"), true],
        ["puppet", "pin", qsTr("Puppet Warp — click a vector shape to add holding pins, then drag a pin to pose it; Shift constrains movement; Alt+click or Delete removes a pin; Escape cancels a drag"), ToolShortcuts.forTool("puppet"), true],
        ["freetransform", "scan", qsTr("Free Transform — drag the handles to scale, outside a corner to rotate; Ctrl on a side handle shears, Ctrl on a corner distorts; Perspective and Free Distort modes in the options bar"), ToolShortcuts.forTool("freetransform"), true],
        ["rect", "square", qsTr("Rectangle — drag a box; Shift keeps it square, Alt draws from the centre; round the corners in Properties"), ToolShortcuts.forTool("rect"), true],
        ["roundedrect", "rectangle-horizontal", qsTr("Rounded Rectangle — drag a rounded box; Radius in the options bar; Shift keeps it square, Alt draws from the centre"), ToolShortcuts.forTool("roundedrect"), true],
        ["ellipse", "circle", qsTr("Ellipse — drag an oval; Shift keeps it a circle, Alt draws from the centre; arcs and pies in Properties"), ToolShortcuts.forTool("ellipse"), true],
        ["polygon", "pentagon", qsTr("Polygon — drag from the centre; Up/Down change sides; Shift keeps it upright"), ToolShortcuts.forTool("polygon"), true],
        ["star", "star", qsTr("Star — drag from the centre; Up/Down change points; Shift keeps it upright"), ToolShortcuts.forTool("star"), true],
        ["arc", "spline", qsTr("Arc — drag between endpoints; Bend changes the curve direction; Shift makes a quarter circle at full bend"), ToolShortcuts.forTool("arc"), true],
        ["rectgrid", "grid-3x3", qsTr("Rectangular Grid — drag an editable grid; Up/Down change horizontal dividers, Left/Right vertical dividers; Shift keeps it square"), ToolShortcuts.forTool("rectgrid"), true],
        ["polargrid", "circle-dot", qsTr("Polar Grid — drag concentric rings and spokes; Up/Down change rings, Left/Right spokes; Shift keeps it circular"), ToolShortcuts.forTool("polargrid"), true],
        ["spiral", "shell", qsTr("Spiral — drag from the centre; Up/Down change the segments; Decay in the options bar; Shift keeps the start upright"), ToolShortcuts.forTool("spiral"), true],
        ["arrow", "move-up-right", qsTr("Arrow — drag from the tail to the tip; Shift snaps the angle; head and shaft sizes in the options bar"), ToolShortcuts.forTool("arrow"), true],
        ["callout", "message-square", qsTr("Callout — drag the box; the tail comes out below; Shift keeps it square; reshape the tail with Direct Selection"), ToolShortcuts.forTool("callout"), true],
        ["line", "slash", qsTr("Line — drag from one end to the other; Shift snaps the angle to 45°"), ToolShortcuts.forTool("line"), true],
        ["gradient", "blend", qsTr("Gradient — drag linear/radial handles; double-click the line to add a stop. For Freeform, click inside to add a colour point, drag points to move; Alt+click removes."), ToolShortcuts.forTool("gradient"), true],
        ["mesh", "grid-3x3", qsTr("Gradient Mesh — click a shape to give it a mesh; click a point to colour it (the Colour panel), drag it or its handles; click inside to add lines (Shift: row only, Ctrl: column only); Alt+click a point removes its lines"), ToolShortcuts.forTool("mesh"), true],
        ["blend", "blend", qsTr("Blend — click one vector shape, then click a second shape to interpolate smooth colour and shape steps between them; Steps in the options bar"), ToolShortcuts.forTool("blend"), true],
        ["symbolspray", "spray-can", qsTr("Symbol Sprayer — drag to spray symbol instances onto the canvas, or switch modes in the options bar to Shift, Scrunch, Size, Spin, Stain or Screen existing instances"), ToolShortcuts.forTool("symbolspray"), true],
        ["graph", "chart-column", qsTr("Graph — drag a box or click to create an editable Column, Bar, Line, Pie or Area chart; edit the type and data in the options bar"), ToolShortcuts.forTool("graph"), true],
        ["slice", "crop", qsTr("Slice — drag to draw a named export slice, click a slice to select it, drag to move or pull handles to resize; Delete removes the selected slice"), ToolShortcuts.forTool("slice"), true],
        ["eyedropper", "pipette", qsTr("Eyedropper — click to copy an object's look onto the selection (or into the defaults); Alt+click paints the selection's look onto it"), ToolShortcuts.forTool("eyedropper"), true],
        ["text", "type", qsTr("Type — click to start point text, drag a frame for area text, click a path to type along it"), ToolShortcuts.forTool("text"), true],
        ["touchtype", "move-3d", qsTr("Touch Type — click a character to pick it up, drag to move it; the corner handles scale it, the handle above turns it (Shift snaps 15°); Alt+click puts it back"), ToolShortcuts.forTool("touchtype"), true],
        ["artboard", "frame", qsTr("Artboard — drag on the pasteboard for a new artboard; drag an existing one to move or resize it"), ToolShortcuts.forTool("artboard"), true],
        ["hand", "hand", qsTr("Hand — drag to scroll the canvas; Space does the same from any tool"), ToolShortcuts.forTool("hand"), true],
        ["zoom", "zoom-in", qsTr("Zoom — click to zoom in, Alt+click out, drag a box to zoom to it"), ToolShortcuts.forTool("zoom"), true],
        ["measure", "ruler", qsTr("Measure — drag between two points; distance and angle in the options bar"), ToolShortcuts.forTool("measure"), true]
    ]

    // At the 1280 × 720 minimum the dock is taller than the window: it scrolls
    // rather than losing the tools at the bottom.
    Flickable {
        anchors.fill: parent
        anchors.topMargin: Theme.s2
        contentHeight: toolColumn.implicitHeight + Theme.s2
        clip: true
        interactive: contentHeight > height
        boundsBehavior: Flickable.StopAtBounds
    Column {
        id: toolColumn
        anchors.horizontalCenter: parent.horizontalCenter
        spacing: Theme.s2
        Grid {
            columns: 2
            spacing: 2
            Repeater {
                model: root.tools
                IconButton {
                    required property var modelData
                    objectName: "tool-" + modelData[0]
                    implicitWidth: Theme.szToolCell; implicitHeight: Theme.szToolCell
                    iconName: modelData[1]
                    // "Name — what it does": the name titles the tooltip, the rest explains.
                    readonly property int dash: modelData[2].indexOf(" — ")
                    text: dash > 0 ? modelData[2].slice(0, dash) : modelData[2]
                    tip: dash > 0 ? modelData[2].slice(dash + 3) : ""
                    // The key the user has bound to the tool, not only the default.
                    readonly property string toolKey: (backend.customShortcuts, backend.shortcutFor("tool." + modelData[0], modelData[3]))
                    shortcut: toolKey === "None" ? "" : toolKey
                    enabled: modelData[4]
                    checked: backend.tool === modelData[0]
                    onClicked: backend.tool = modelData[0]
                }
            }
        }
        Rectangle { width: Theme.wToolGrid - Theme.s3 * 2; height: Theme.hairline; color: Theme.border; anchors.horizontalCenter: parent.horizontalCenter }
        // Fill over stroke, the classic pair.
        Item {
            width: 56; height: 56
            anchors.horizontalCenter: parent.horizontalCenter
            SwatchButton { tip: qsTr("The stroke colour for new shapes, or of the selection."); objectName: "strokePaintTarget"; z: root.paintTarget === "stroke" ? 1 : 0; x: 16; y: 16; size: 34; swatch: backend.stroke; none: backend.strokeNone; stops: backend.strokePreviewStops; label: qsTr("Stroke colour — click to edit"); onClicked: { if (root.shell) root.shell.activePaintTarget = "stroke"; strokePop.open() } Rectangle { anchors.centerIn: parent; width: 18; height: 18; color: Theme.panelBg } }
            SwatchButton { tip: qsTr("The fill colour for new shapes, or of the selection."); objectName: "fillPaintTarget"; z: root.paintTarget === "fill" ? 1 : 0; x: 0; y: 0; size: 34; swatch: backend.fill; none: backend.fillNone; stops: backend.fillPreviewStops; label: qsTr("Fill colour — click to edit"); onClicked: { if (root.shell) root.shell.activePaintTarget = "fill"; fillPop.open() } }
            IconButton { tip: qsTr("Exchange the fill and stroke colours (Shift+X)."); z: 2; x: 40; y: -4; implicitWidth: 18; implicitHeight: 18; iconName: "arrow-left-right"; text: qsTr("Swap fill and stroke"); shortcut: "Shift+X"; onClicked: backend.swapFillStroke() }
            IconButton { tip: qsTr("Back to a white fill and a black one-pixel stroke (D)."); z: 2; x: -4; y: 40; implicitWidth: 18; implicitHeight: 18; iconName: "rotate-ccw"; text: qsTr("Default fill and stroke"); shortcut: "D"; onClicked: backend.resetColors() }
            ColorPopup { id: fillPop; target: "fill"; x: 60; y: 0 }
            ColorPopup { id: strokePop; target: "stroke"; x: 60; y: 0 }
        }
        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 2
            IconButton { tip: qsTr("Make the active paint a solid colour."); iconName: "square"; text: qsTr("Solid colour"); shortcut: "<"; checked: root.paintKind === "color"; onClicked: backend.setPaintKind(root.paintTarget, "color") }
            IconButton { tip: qsTr("Make the active paint a gradient."); iconName: "blend"; text: qsTr("Gradient"); shortcut: ">"; checked: root.paintKind === "linear" || root.paintKind === "radial"; onClicked: backend.setPaintKind(root.paintTarget, "linear") }
            IconButton { tip: qsTr("Remove the active paint: no fill, or no stroke."); iconName: "ban"; text: qsTr("None"); shortcut: "/"; checked: root.paintTarget === "fill" ? backend.fillNone : backend.strokeNone; onClicked: backend.setPaintNone(root.paintTarget, true) }
        }
        Rectangle { width: Theme.wToolGrid - Theme.s3 * 2; height: Theme.hairline; color: Theme.border; anchors.horizontalCenter: parent.horizontalCenter }
        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 2
            IconButton { objectName: "drawMode-normal"; tip: qsTr("Draw Normal (Shift+D) — stack new shapes above existing artwork."); iconName: "square"; text: qsTr("Draw Normal"); shortcut: "Shift+D"; checked: backend.drawMode === "normal"; onClicked: backend.drawMode = "normal" }
            IconButton { objectName: "drawMode-behind"; tip: qsTr("Draw Behind (Shift+D) — stack new shapes behind existing artwork."); iconName: "layers"; text: qsTr("Draw Behind"); shortcut: "Shift+D"; checked: backend.drawMode === "behind"; onClicked: backend.drawMode = "behind" }
            IconButton { objectName: "drawMode-inside"; tip: qsTr("Draw Inside (Shift+D) — clip new shapes inside the selected vector shape."); iconName: "frame"; text: qsTr("Draw Inside"); shortcut: "Shift+D"; enabled: backend.canDrawInside || backend.drawMode === "inside"; checked: backend.drawMode === "inside"; onClicked: backend.drawMode = "inside" }
        }
    }
    }
}
