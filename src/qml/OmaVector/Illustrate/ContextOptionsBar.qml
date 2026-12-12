import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// The 40 px strip under the title bar: what the current tool and selection
// let you set right now. Everything is live and
// undoable; disabled items say what is missing.
Rectangle {
    id: root
    objectName: "contextOptionsBar"
    property var shell: null
    property var canvas: null
    readonly property var puppetPoint: backend.puppetPins[backend.selectedPuppetPin] || ({x: 0, y: 0, rotation: 0, depth: 0})
    implicitHeight: Theme.hContextBar
    color: Theme.panelBg
    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
    property bool keepRatio: false

    ColorPopup { id: fillPopup; target: "fill"; parent: fillWell; y: fillWell.height + Theme.s1 }
    ColorPopup { id: strokePopup; target: "stroke"; parent: strokeWell; y: strokeWell.height + Theme.s1 }
    C.Popup {
        id: graphDataPopup
        parent: graphDataBtn; y: graphDataBtn.height + Theme.s1
        width: 300; padding: Theme.s2; modal: false; focus: true
        background: Rectangle { color: Theme.panelRaised; radius: Theme.rMenu; border.width: Theme.hairline; border.color: Theme.border }
        onOpened: { graphDataArea.text = backend.graphData; graphDataArea.forceActiveFocus() }
        contentItem: Column {
            spacing: Theme.s2
            Text { text: qsTr("Chart data (Label, Series 1, Series 2…)"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            Rectangle {
                width: parent.width; height: 130; radius: Theme.rControl; color: Theme.fieldBg; border.width: Theme.hairline; border.color: Theme.border
                C.TextArea {
                    id: graphDataArea
                    objectName: "graphDataInput"
                    anchors.fill: parent; anchors.margins: Theme.s1
                    font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary; selectionColor: Theme.accent
                    background: null
                }
            }
            Row {
                anchors.right: parent.right; spacing: Theme.s1
                ToolButton { tip: qsTr("Close without changing the chart data."); text: qsTr("Cancel"); showLabel: true; onClicked: graphDataPopup.close() }
                ToolButton { objectName: "graphDataApply"; tip: qsTr("Apply these rows to the chart data."); text: qsTr("Apply"); showLabel: true; onClicked: { backend.graphData = graphDataArea.text; graphDataPopup.close() } }
            }
        }
    }

    ScrollStrip {
        id: strip
        objectName: "contextOptionsStrip"
        anchors.fill: parent
        contentWidth: row.implicitWidth
        Row {
            id: row
            height: parent.height
            spacing: Theme.s2
            leftPadding: Theme.s3

            Text { anchors.verticalCenter: parent.verticalCenter; width: Math.min(164, Math.max(72, implicitWidth)); text: backend.toolLabel; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary; elide: Text.ElideRight }
            Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }

            // Tool options: only what the current tool can use.
            ValueField { objectName: "option-roundedRectRadius"; tip: qsTr("Corner radius in document pixels; clamped to half the size of the new rectangle."); visible: backend.tool === "roundedrect"; anchors.verticalCenter: parent.verticalCenter; width: 150; label: qsTr("Radius"); showLabel: true; value: backend.roundedRectRadius; from: 0; to: 10000; step: 1; decimals: 1; onEdited: v => backend.roundedRectRadius = v }
            ValueField { objectName: "option-arcBend"; tip: qsTr("-1 and 1 bend in opposite directions; 0 draws a straight segment."); visible: backend.tool === "arc"; anchors.verticalCenter: parent.verticalCenter; width: 150; label: qsTr("Bend"); showLabel: true; value: backend.arcBend; from: -1; to: 1; step: 0.1; decimals: 1; onEdited: v => backend.arcBend = v }
            ValueField { objectName: "option-rectGridRows"; tip: qsTr("Interior horizontal dividers; Up/Down change the count while drawing."); visible: backend.tool === "rectgrid"; anchors.verticalCenter: parent.verticalCenter; width: 150; label: qsTr("H dividers"); showLabel: true; value: backend.rectGridRows; from: 0; to: 100; step: 1; decimals: 0; onEdited: v => backend.rectGridRows = v }
            ValueField { objectName: "option-rectGridColumns"; tip: qsTr("Interior vertical dividers; Left/Right change the count while drawing."); visible: backend.tool === "rectgrid"; anchors.verticalCenter: parent.verticalCenter; width: 150; label: qsTr("V dividers"); showLabel: true; value: backend.rectGridColumns; from: 0; to: 100; step: 1; decimals: 0; onEdited: v => backend.rectGridColumns = v }
            ValueField { objectName: "option-polarGridRings"; tip: qsTr("Total concentric rings, including the outside ring."); visible: backend.tool === "polargrid"; anchors.verticalCenter: parent.verticalCenter; width: 150; label: qsTr("Rings"); showLabel: true; value: backend.polarGridRings; from: 1; to: 100; step: 1; decimals: 0; onEdited: v => backend.polarGridRings = v }
            ValueField { objectName: "option-polarGridSpokes"; tip: qsTr("Radial lines from the centre; use zero for rings only."); visible: backend.tool === "polargrid"; anchors.verticalCenter: parent.verticalCenter; width: 150; label: qsTr("Spokes"); showLabel: true; value: backend.polarGridSpokes; from: 0; to: 180; step: 1; decimals: 0; onEdited: v => backend.polarGridSpokes = v }
            ValueField { objectName: "option-magicTolerance"; tip: qsTr("Maximum RGB distance between representative fill colours; 0 requires the same colour."); visible: backend.tool === "magicwand"; anchors.verticalCenter: parent.verticalCenter; width: 150; label: qsTr("Tolerance"); showLabel: true; value: backend.magicTolerance; from: 0; to: 255; step: 1; decimals: 0; onEdited: v => backend.magicTolerance = v }

            Text { visible: backend.tool === "polygon"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Sides"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Number of sides of the polygon (Up and Down change it while drawing too)."); visible: backend.tool === "polygon"; anchors.verticalCenter: parent.verticalCenter; width: 66; value: backend.polygonSides; from: 3; to: 100; step: 1; decimals: 0; onEdited: v => backend.polygonSides = v }
            Text { visible: backend.tool === "star"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Points"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Number of points on the star."); visible: backend.tool === "star"; anchors.verticalCenter: parent.verticalCenter; width: 66; value: backend.starPoints; from: 3; to: 100; step: 1; decimals: 0; onEdited: v => backend.starPoints = v }
            Text { visible: backend.tool === "star"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Inner"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Inner radius as a percentage of the outer: low is spiky, high is blunt."); visible: backend.tool === "star"; anchors.verticalCenter: parent.verticalCenter; width: 70; value: Math.round(backend.starRatio * 100); from: 5; to: 95; step: 5; decimals: 0; suffix: "%"; onEdited: v => backend.starRatio = v / 100 }
            Text { visible: backend.tool === "spiral"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Segments"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("How many quarter turns the spiral makes."); visible: backend.tool === "spiral"; anchors.verticalCenter: parent.verticalCenter; width: 66; value: backend.spiralSegments; from: 1; to: 400; step: 1; decimals: 0; onEdited: v => backend.spiralSegments = v }
            Text { visible: backend.tool === "spiral"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Decay"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("How much smaller each turn gets, as a percentage of the one before."); visible: backend.tool === "spiral"; anchors.verticalCenter: parent.verticalCenter; width: 70; value: backend.spiralDecay; from: 5; to: 99; step: 1; decimals: 0; suffix: "%"; onEdited: v => backend.spiralDecay = v }
            ValueField { tip: qsTr("Length of the arrowhead."); visible: backend.tool === "arrow"; anchors.verticalCenter: parent.verticalCenter; width: 110; label: qsTr("Head"); value: backend.arrowHead; from: 1; to: 1000; step: 1; decimals: 0; suffix: " px"; onEdited: v => backend.arrowHead = v }
            ValueField { tip: qsTr("Width of the arrowhead."); visible: backend.tool === "arrow"; anchors.verticalCenter: parent.verticalCenter; width: 110; label: qsTr("Width"); value: backend.arrowHeadWidth; from: 1; to: 1000; step: 1; decimals: 0; suffix: " px"; onEdited: v => backend.arrowHeadWidth = v }
            ValueField { tip: qsTr("Thickness of the arrow shaft."); visible: backend.tool === "arrow"; anchors.verticalCenter: parent.verticalCenter; width: 110; label: qsTr("Shaft"); value: backend.arrowShaft; from: 0.5; to: 1000; step: 1; decimals: 1; suffix: " px"; onEdited: v => backend.arrowShaft = v }
            ValueField { tip: qsTr("Corner radius of the callout box."); visible: backend.tool === "callout"; anchors.verticalCenter: parent.verticalCenter; width: 120; label: qsTr("Corner"); value: backend.calloutRadius; from: 0; to: 1000; step: 1; decimals: 0; suffix: " px"; onEdited: v => backend.calloutRadius = v }
            Text { visible: backend.tool === "pencil" || backend.tool === "smooth"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Smoothing"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("How much a drawn line is relaxed: 0 keeps every wobble, higher gives fewer, smoother anchors."); visible: backend.tool === "pencil" || backend.tool === "smooth"; anchors.verticalCenter: parent.verticalCenter; width: 74; value: backend.pencilSmoothing; from: 0; to: 20; step: 0.5; decimals: 1; suffix: " px"; onEdited: v => backend.pencilSmoothing = v }
            Text { visible: backend.tool === "shapebuilder" || backend.tool === "livepaint"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Gap"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Join nearby boundary endpoints when finding regions. Live Paint saves this gap with the group; the visible paths stay unchanged."); visible: backend.tool === "shapebuilder" || backend.tool === "livepaint"; anchors.verticalCenter: parent.verticalCenter; width: 74; value: backend.shapeGap; from: 0; to: 200; step: 1; decimals: 1; suffix: " px"; onEdited: v => backend.shapeGap = v }
            Text { visible: backend.tool === "shapebuilder"; anchors.verticalCenter: parent.verticalCenter; text: backend.shapeRegionCount > 0 ? qsTr("%1 regions").arg(backend.shapeRegionCount) : qsTr("select two overlapping shapes"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Text { visible: backend.tool === "brush"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Width"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Width of the paintbrush stroke in pixels."); visible: backend.tool === "brush"; anchors.verticalCenter: parent.verticalCenter; width: 74; value: backend.brushWidth; from: 0.5; to: 400; step: 1; decimals: 1; suffix: " px"; onEdited: v => backend.brushWidth = v }
            Text { visible: backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Width"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Width of the calligraphy nib."); visible: backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; width: 74; value: backend.calligraphyWidth; from: 0.5; to: 400; step: 1; decimals: 1; suffix: " px"; onEdited: v => backend.calligraphyWidth = v }
            Text { visible: backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Angle"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Angle the nib is held at: strokes across it are wide, along it thin."); visible: backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; width: 70; value: backend.calligraphyAngle; from: -180; to: 180; step: 5; decimals: 0; suffix: "°"; onEdited: v => backend.calligraphyAngle = v }
            Text { visible: backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Thinness"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("How thin the nib gets along its angle, as a percentage of its width."); visible: backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; width: 66; value: backend.calligraphyThinness * 100; from: 2; to: 100; step: 5; decimals: 0; suffix: " %"; onEdited: v => backend.calligraphyThinness = v / 100 }
            Text { visible: backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Fixation"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("How much the nib angle follows the stroke direction (0) or stays fixed (100)."); visible: backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; width: 66; value: backend.calligraphyFixation * 100; from: 0; to: 100; step: 10; decimals: 0; suffix: " %"; onEdited: v => backend.calligraphyFixation = v / 100 }
            Text { visible: backend.tool === "reshape"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Radius"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("How far from the pointer anchors are pulled; the pull fades with distance."); visible: backend.tool === "reshape"; anchors.verticalCenter: parent.verticalCenter; width: 82; value: backend.reshapeRadius; from: 1; to: 4000; step: 5; decimals: 0; suffix: " px"; onEdited: v => backend.reshapeRadius = v }
            Text { visible: backend.tool === "blob"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Width"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Width of the blob brush."); visible: backend.tool === "blob"; anchors.verticalCenter: parent.verticalCenter; width: 74; value: backend.blobWidth; from: 0.5; to: 400; step: 1; decimals: 1; suffix: " px"; onEdited: v => backend.blobWidth = v }
            Text { visible: backend.tool === "eraser"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Width"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Width of the eraser."); visible: backend.tool === "eraser"; anchors.verticalCenter: parent.verticalCenter; width: 74; value: backend.eraserWidth; from: 0.5; to: 400; step: 1; decimals: 1; suffix: " px"; onEdited: v => backend.eraserWidth = v }
            Toggle { tip: qsTr("Pen pressure drives the width of the stroke on a tablet."); visible: backend.tool === "blob" || backend.tool === "eraser" || backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; label: qsTr("Pressure"); checkable: false; checked: backend.pressureEnabled; onClicked: backend.pressureEnabled = !backend.pressureEnabled }
            Toggle { tip: qsTr("Pen tilt drives the nib angle on a tablet."); visible: backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; label: qsTr("Tilt"); checkable: false; checked: backend.calligraphyTilt; onClicked: backend.calligraphyTilt = !backend.calligraphyTilt }
            Text { visible: backend.tool === "pencil" || backend.tool === "blob" || backend.tool === "eraser" || backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Steady"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Steadies the pointer: higher smooths shaky hands but lags behind the pen."); visible: backend.tool === "pencil" || backend.tool === "blob" || backend.tool === "eraser" || backend.tool === "calligraphy"; anchors.verticalCenter: parent.verticalCenter; width: 62; value: backend.strokeStabilisation * 100; from: 0; to: 95; step: 5; decimals: 0; suffix: " %"; onEdited: v => backend.strokeStabilisation = v / 100 }
            Text { visible: backend.tool === "eyedropper"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Sample"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            SegmentedControl { tips: [qsTr("Copy the whole appearance: fills, strokes, effects."), qsTr("Copy only the fill."), qsTr("Copy only the stroke."), qsTr("Copy the text formatting.")]; tip: qsTr("What the eyedropper copies: the whole appearance, only the fill, only the stroke, or text formatting.");
                visible: backend.tool === "eyedropper"
                anchors.verticalCenter: parent.verticalCenter
                labels: [qsTr("Appearance"), qsTr("Fill"), qsTr("Stroke"), qsTr("Text")]
                currentIndex: Math.max(0, ["appearance", "fill", "stroke", "text"].indexOf(backend.eyedropperMode))
                onActivated: i => backend.eyedropperMode = ["appearance", "fill", "stroke", "text"][i]
            }
            Text { visible: backend.tool === "envelope"; anchors.verticalCenter: parent.verticalCenter; text: backend.selectionHasEnvelope ? qsTr("drag the mesh points and handles; Object ▸ Envelope Distort releases or expands") : qsTr("select an object, then Object ▸ Envelope Distort ▸ Make with Mesh…"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            ToolButton { visible: backend.selectionHasSolid3D; anchors.verticalCenter: parent.verticalCenter; text: qsTr("3D & Materials…"); tip: qsTr("Edit this object’s 3D shape, rotation, material and lighting."); onClicked: root.shell.solid3DDialog.open() }
            Row {
                visible: backend.perspectiveActive
                anchors.verticalCenter: parent.verticalCenter; spacing: Theme.s1
                Repeater {
                    model: backend.perspectiveSettings.points === 2 ? [qsTr("Left"), qsTr("Right"), qsTr("Ground")] : [qsTr("Front"), qsTr("Side"), qsTr("Ground")]
                    delegate: ToolButton {
                        required property int index; required property string modelData
                        objectName: "perspectivePlane" + index; anchors.verticalCenter: parent.verticalCenter
                        text: modelData; checkable: true; checked: backend.perspectiveSettings.plane === index
                        tip: qsTr("Draw and snap on this perspective plane."); onClicked: backend.setPerspectiveSetting("plane", index)
                    }
                }
                ToolButton { objectName: "drawOnPerspective"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Draw on Plane"); checkable: true; checked: backend.perspectiveSettings.drawing; tip: qsTr("Project new shapes onto the selected plane. Shift constrains in plane coordinates; Alt draws from the centre."); onClicked: backend.setPerspectiveSetting("drawing", !backend.perspectiveSettings.drawing) }
                IconButton { anchors.verticalCenter: parent.verticalCenter; iconName: "grid-3x3"; text: qsTr("Edit perspective grid"); checked: backend.tool === "perspective"; tip: qsTr("Show the horizon, vanishing point and origin handles."); onClicked: { backend.showGrid = true; backend.tool = "perspective" } }
            }
            Row {
                visible: backend.tool === "perspective" && backend.perspectiveActive
                anchors.verticalCenter: parent.verticalCenter; spacing: Theme.s1
                Repeater {
                    model: [{key: "horizon", label: qsTr("Horizon")}, {key: "left", label: backend.perspectiveSettings.points === 2 ? qsTr("Left VP") : qsTr("VP X")}, {key: "right", label: qsTr("Right VP")}, {key: "x", label: qsTr("Origin X")}, {key: "y", label: qsTr("Origin Y")}]
                    delegate: ValueField {
                        required property var modelData
                        visible: modelData.key !== "right" || backend.perspectiveSettings.points === 2
                        objectName: "perspective_" + modelData.key; anchors.verticalCenter: parent.verticalCenter; width: 140
                        label: modelData.label; showLabel: true; decimals: 1; from: -1000000; to: 1000000; suffix: "px"
                        value: backend.perspectiveSettings[modelData.key]
                        tip: qsTr("Set this perspective guide position in document coordinates."); onEdited: v => backend.setPerspectiveSetting(modelData.key, v)
                    }
                }
            }
            Text { visible: backend.tool === "perspective" && !backend.perspectiveActive; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Create a grid from View > Perspective Grid"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Text { visible: backend.tool === "puppet"; anchors.verticalCenter: parent.verticalCenter; text: backend.selectionHasPuppet ? qsTr("Pin %1 / %2").arg(Math.max(0, backend.selectedPuppetPin + 1)).arg(backend.puppetPins.length) : qsTr("Click a vector shape to add pins, then drag to pose"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            ValueField { objectName: "puppetPinX"; visible: backend.tool === "puppet" && backend.selectionHasPuppet; enabled: backend.selectedPuppetPin >= 0; anchors.verticalCenter: parent.verticalCenter; width: 130; label: "X"; showLabel: true; suffix: "px"; decimals: 1; value: root.puppetPoint.x; tip: qsTr("Selected pin's horizontal position in the object's local coordinates."); onEditingFinished: v => backend.movePuppetPin(backend.selectedPuppetPin, v, root.puppetPoint.y) }
            ValueField { objectName: "puppetPinY"; visible: backend.tool === "puppet" && backend.selectionHasPuppet; enabled: backend.selectedPuppetPin >= 0; anchors.verticalCenter: parent.verticalCenter; width: 130; label: "Y"; showLabel: true; suffix: "px"; decimals: 1; value: root.puppetPoint.y; tip: qsTr("Selected pin's vertical position in the object's local coordinates."); onEditingFinished: v => backend.movePuppetPin(backend.selectedPuppetPin, root.puppetPoint.x, v) }
            IconButton { objectName: "removePuppetPin"; anchors.verticalCenter: parent.verticalCenter; visible: backend.tool === "puppet" && backend.selectionHasPuppet; enabled: backend.selectedPuppetPin >= 0; iconName: "pin-off"; text: qsTr("Remove pin"); tip: qsTr("Remove the selected pin while keeping the current pose. Delete does the same."); onClicked: backend.removePuppetPin(backend.selectedPuppetPin) }
            ValueField { objectName: "puppetPinRotation"; visible: backend.tool === "puppet" && backend.selectionHasPuppet; enabled: backend.selectedPuppetPin >= 0; anchors.verticalCenter: parent.verticalCenter; width: 130; label: qsTr("Rotate"); showLabel: true; suffix: "°"; from: -180; to: 180; decimals: 1; value: root.puppetPoint.rotation; tip: qsTr("Rotate the artwork around this pin while the other pins hold their positions."); onEdited: v => backend.setPuppetPinSetting(backend.selectedPuppetPin, "rotation", v) }
            ValueField { objectName: "puppetPinDepth"; visible: backend.tool === "puppet" && backend.selectionHasPuppet; enabled: backend.selectedPuppetPin >= 0; anchors.verticalCenter: parent.verticalCenter; width: 125; label: qsTr("Depth"); showLabel: true; from: -1000; to: 1000; decimals: 0; value: root.puppetPoint.depth; tip: qsTr("Higher values bring overlapping group pieces or warped image regions forward."); onEdited: v => backend.setPuppetPinSetting(backend.selectedPuppetPin, "depth", v) }
            ToolButton { objectName: "resetPuppetPose"; anchors.verticalCenter: parent.verticalCenter; visible: backend.tool === "puppet" && backend.selectionHasPuppet; text: qsTr("Reset Pose"); showLabel: true; tip: qsTr("Return to the original geometry while keeping the remaining pins."); onClicked: backend.resetPuppetPose() }
            ToolButton { visible: backend.tool === "puppet" && backend.selectionHasPuppet; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Release"); showLabel: true; tip: qsTr("Remove Puppet Warp and restore the source artwork."); onClicked: backend.releasePuppetWarp() }
            ToolButton { visible: backend.tool === "puppet" && backend.selectionHasPuppet; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Expand"); showLabel: true; tip: qsTr("Bake the current appearance into ordinary artwork and remove the editable pins."); onClicked: backend.expandPuppetWarp() }
            Text { visible: backend.tool === "touchtype"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("click a character, then drag it; corner handles scale, the handle above rotates; Alt+click resets"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Toggle { objectName: "livePaintEdges"; visible: backend.tool === "livepaint"; anchors.verticalCenter: parent.verticalCenter; label: qsTr("Paint edges"); checked: backend.livePaintEdges; checkable: false; tip: qsTr("Paint an edge between intersections with the default stroke. Turn off to paint faces with the default fill. Alt+click samples."); onClicked: backend.livePaintEdges = !backend.livePaintEdges }
            Text { visible: backend.tool === "livepaint"; anchors.verticalCenter: parent.verticalCenter; text: backend.livePaintEdges ? qsTr("click an edge to apply the default stroke · Alt+click samples") : qsTr("click a region to apply the default fill · Alt+click samples"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Text { visible: backend.tool === "knife"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("drag through shapes to cut, click a path to split it"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Text { visible: backend.tool === "width"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("drag on a stroke to set its width there; Alt+click removes a point"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Text { visible: backend.tool === "measure"; anchors.verticalCenter: parent.verticalCenter; text: backend.measureInfo !== "" ? backend.measureInfo : qsTr("drag between two points"); font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: backend.measureInfo !== "" ? Theme.textPrimary : Theme.textMuted }
            Text { visible: backend.tool === "rotate" || backend.tool === "scale" || backend.tool === "shear" || backend.tool === "reflect"; anchors.verticalCenter: parent.verticalCenter; text: backend.tool === "rotate" ? qsTr("drag to rotate around the reference point; click moves it; Shift snaps; Alt+drag copies; Alt+click for the dialog") : backend.tool === "scale" ? qsTr("drag to scale from the reference point; click moves it; Shift keeps proportions; Alt+drag copies; Alt+click for the dialog") : backend.tool === "shear" ? qsTr("drag to shear about the reference point; click moves it; Shift keeps to one axis; Alt+drag copies; Alt+click for the dialog") : qsTr("drag to set the mirror axis through the reference point; click moves it; Shift snaps to 45°; Alt+drag copies; Alt+click for the dialog"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            ToolButton { tip: qsTr("Move the reference point back to the centre of the selection."); visible: (backend.tool === "rotate" || backend.tool === "scale" || backend.tool === "shear" || backend.tool === "reflect") && backend.hasTransformPivot; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Reset point"); showLabel: true; onClicked: backend.clearTransformPivot() }
            Text { visible: backend.tool === "lasso"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("draw a loop around objects; Shift adds to the selection"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Text { visible: backend.tool === "gradient" && backend.freeformActive; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Freeform: click to add · drag to move · Shift+click connects · Alt+click removes"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Text { visible: backend.tool === "gradient" && backend.fillPattern !== ""; anchors.verticalCenter: parent.verticalCenter; text: qsTr("pattern: drag inside the tile to move it, the corner handle scales, the ring rotates; Shift constrains"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            ToolButton { tip: qsTr("Put the pattern tile back to its saved position and scale."); visible: backend.tool === "gradient" && backend.fillPattern !== "" && backend.patternTransformed("fill"); anchors.verticalCenter: parent.verticalCenter; text: qsTr("Reset pattern"); showLabel: true; onClicked: backend.resetPatternTransform("fill") }
            ValueField { tip: qsTr("Rows of mesh points to create."); visible: backend.tool === "mesh"; anchors.verticalCenter: parent.verticalCenter; width: 96; label: qsTr("Rows"); decimals: 0; step: 1; from: 1; to: 50; value: backend.meshRows; onEdited: v => backend.meshRows = Math.round(v) }
            ValueField { tip: qsTr("Columns of mesh points to create."); visible: backend.tool === "mesh"; anchors.verticalCenter: parent.verticalCenter; width: 96; label: qsTr("Cols"); decimals: 0; step: 1; from: 1; to: 50; value: backend.meshCols; onEdited: v => backend.meshCols = Math.round(v) }
            ToolButton { tip: qsTr("Give the selected shape a gradient mesh with this many rows and columns."); visible: backend.tool === "mesh"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Create Mesh"); showLabel: true; enabled: backend.selectedCount > 0; onClicked: backend.makeMesh("fill", backend.meshRows, backend.meshCols) }
            Toggle { tip: qsTr("Blend colours smoothly between mesh points; off shows flat patches."); visible: backend.tool === "mesh" && backend.paintInfo(backend.meshTarget).kind === "mesh"; anchors.verticalCenter: parent.verticalCenter; label: qsTr("Smooth"); checkable: false; checked: backend.meshSmooth; onClicked: backend.meshSmooth = !backend.meshSmooth }
            Text { visible: backend.tool === "mesh"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("click a shape for a mesh; click a point, then colour it; drag points and handles; click inside to add lines, Alt+click a point to remove them"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Text { visible: backend.tool === "freetransform"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Mode"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            SegmentedControl { tips: [qsTr("Scale, rotate and move with the handles."), qsTr("Drag a corner to make the shape recede in a plane."), qsTr("Drag any corner on its own.")]; tip: qsTr("Free scales and rotates; Perspective moves corners independently in a plane; Distort moves any corner freely.");
                visible: backend.tool === "freetransform"
                anchors.verticalCenter: parent.verticalCenter
                labels: [qsTr("Free"), qsTr("Perspective"), qsTr("Distort")]
                currentIndex: Math.max(0, ["free", "perspective", "distort"].indexOf(backend.freeTransformMode))
                onActivated: i => backend.freeTransformMode = ["free", "perspective", "distort"][i]
            }
            Text { visible: backend.tool === "freetransform"; anchors.verticalCenter: parent.verticalCenter; text: backend.freeTransformMode === "free" ? qsTr("handles scale, outside a corner rotates; Ctrl on a side shears, Ctrl on a corner distorts") : backend.freeTransformMode === "perspective" ? qsTr("drag a corner: its partner on the same edge mirrors the move") : qsTr("drag a corner on its own; rectangles and ellipses become paths"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            ToolButton { tip: qsTr("Remove every width point so the stroke is the same width all along."); visible: backend.tool === "width" && backend.selectionStrokeVariable; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Uniform width"); showLabel: true; onClicked: backend.clearStrokeProfile() }
            Text { visible: backend.tool === "curvature"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("click points; Alt+click for a corner; double-click, Enter or the first point ends"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }

            // Liquify tool options
            SegmentedControl {
                objectName: "option-liquifyMode"
                visible: backend.tool === "liquify"
                anchors.verticalCenter: parent.verticalCenter
                labels: [qsTr("Warp"), qsTr("Twirl"), qsTr("Pucker"), qsTr("Bloat"), qsTr("Scallop"), qsTr("Crystallize"), qsTr("Wrinkle")]
                tips: [qsTr("Push path outlines along the brush stroke."), qsTr("Swirl outlines around the brush centre (Alt reverses)."), qsTr("Pull outlines inward toward the brush centre."), qsTr("Push outlines outward away from the brush centre."), qsTr("Pull curved ridges inward around the brush."), qsTr("Push sharp crystalline spikes outward."), qsTr("Add wavy ripples across the stroke direction.")]
                tip: qsTr("Choose how the Liquify brush distorts path geometry.")
                currentIndex: Math.max(0, ["warp", "twirl", "pucker", "bloat", "scallop", "crystallize", "wrinkle"].indexOf(backend.liquifyMode))
                onActivated: i => backend.liquifyMode = ["warp", "twirl", "pucker", "bloat", "scallop", "crystallize", "wrinkle"][i]
            }
            ValueField { objectName: "option-liquifyRadius"; tip: qsTr("Reach of the Liquify brush in document pixels ([ and ] resize)."); visible: backend.tool === "liquify"; anchors.verticalCenter: parent.verticalCenter; width: 112; label: qsTr("Radius"); showLabel: true; value: backend.liquifyRadius; from: 4; to: 1000; step: 4; decimals: 0; suffix: " px"; onEdited: v => backend.liquifyRadius = v }
            ValueField { objectName: "option-liquifyIntensity"; tip: qsTr("Strength of each Liquify stroke."); visible: backend.tool === "liquify"; anchors.verticalCenter: parent.verticalCenter; width: 120; label: qsTr("Intensity"); showLabel: true; value: Math.round(backend.liquifyIntensity * 100); from: 5; to: 100; step: 5; decimals: 0; suffix: "%"; onEdited: v => backend.liquifyIntensity = v / 100 }

            // Join & Shaper tool hints
            Text { visible: backend.tool === "join"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("scrub across two open path endpoints or crossing tails to join them"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Text { visible: backend.tool === "shaper"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("sketch shapes to snap them clean; scribble across overlapping shapes to merge (Alt subtracts)"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }

            // Blend tool options
            ValueField { objectName: "option-blendSteps"; tip: qsTr("Number of intermediate shapes created between the two clicked shapes."); visible: backend.tool === "blend"; anchors.verticalCenter: parent.verticalCenter; width: 112; label: qsTr("Steps"); showLabel: true; value: backend.blendSteps; from: 1; to: 200; step: 1; decimals: 0; onEdited: v => backend.blendSteps = Math.round(v) }
            Text { visible: backend.tool === "blend"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("click one shape, then click a second shape to blend between them"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }

            // Symbol Sprayer options
            SegmentedControl {
                objectName: "option-symbolSprayMode"
                visible: backend.tool === "symbolspray"
                anchors.verticalCenter: parent.verticalCenter
                labels: [qsTr("Spray"), qsTr("Shift"), qsTr("Scrunch"), qsTr("Size"), qsTr("Spin"), qsTr("Stain"), qsTr("Screen")]
                tips: [qsTr("Spray new symbol instances along the drag."), qsTr("Push existing symbol instances along the brush."), qsTr("Pull instances together (Alt pushes apart)."), qsTr("Scale instances up (Alt shrinks)."), qsTr("Rotate instances (Alt reverses)."), qsTr("Tint instances with the default fill colour."), qsTr("Lower instance opacity (Alt restores).")]
                tip: qsTr("Choose whether to spray new symbol instances or modify existing ones.")
                currentIndex: Math.max(0, ["spray", "shift", "scrunch", "size", "spin", "stain", "screen"].indexOf(backend.symbolSprayMode))
                onActivated: i => backend.symbolSprayMode = ["spray", "shift", "scrunch", "size", "spin", "stain", "screen"][i]
            }
            ValueField { objectName: "option-symbolSprayRadius"; tip: qsTr("Brush radius for spraying or modifying symbol instances ([ and ] resize)."); visible: backend.tool === "symbolspray"; anchors.verticalCenter: parent.verticalCenter; width: 112; label: qsTr("Radius"); showLabel: true; value: backend.symbolSprayRadius; from: 8; to: 1000; step: 4; decimals: 0; suffix: " px"; onEdited: v => backend.symbolSprayRadius = v }
            ValueField { objectName: "option-symbolSprayDensity"; tip: qsTr("How closely sprayed symbol instances pack together."); visible: backend.tool === "symbolspray" && backend.symbolSprayMode === "spray"; anchors.verticalCenter: parent.verticalCenter; width: 120; label: qsTr("Density"); showLabel: true; value: Math.round(backend.symbolSprayDensity * 100); from: 10; to: 100; step: 10; decimals: 0; suffix: "%"; onEdited: v => backend.symbolSprayDensity = v / 100 }

            // Slice tool options
            Text { visible: backend.tool === "slice" && backend.selectedSliceIndex < 0; anchors.verticalCenter: parent.verticalCenter; text: qsTr("drag to draw a slice; click an existing slice to move or resize it"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            ValueField {
                objectName: "option-sliceX"
                visible: backend.tool === "slice" && backend.selectedSliceIndex >= 0
                tip: qsTr("Left edge of the selected slice in document pixels.")
                anchors.verticalCenter: parent.verticalCenter; width: 92; label: "X"; showLabel: true; decimals: 0; from: -100000; to: 100000
                value: backend.selectedSliceIndex >= 0 && backend.slices[backend.selectedSliceIndex] ? backend.slices[backend.selectedSliceIndex].x : 0
                onEdited: v => { const s = backend.slices[backend.selectedSliceIndex]; if (s) backend.setSliceRect(backend.selectedSliceIndex, v, s.y, s.width, s.height) }
            }
            ValueField {
                objectName: "option-sliceY"
                visible: backend.tool === "slice" && backend.selectedSliceIndex >= 0
                tip: qsTr("Top edge of the selected slice in document pixels.")
                anchors.verticalCenter: parent.verticalCenter; width: 92; label: "Y"; showLabel: true; decimals: 0; from: -100000; to: 100000
                value: backend.selectedSliceIndex >= 0 && backend.slices[backend.selectedSliceIndex] ? backend.slices[backend.selectedSliceIndex].y : 0
                onEdited: v => { const s = backend.slices[backend.selectedSliceIndex]; if (s) backend.setSliceRect(backend.selectedSliceIndex, s.x, v, s.width, s.height) }
            }
            ValueField {
                objectName: "option-sliceW"
                visible: backend.tool === "slice" && backend.selectedSliceIndex >= 0
                tip: qsTr("Width of the selected slice in document pixels.")
                anchors.verticalCenter: parent.verticalCenter; width: 96; label: "W"; showLabel: true; decimals: 0; from: 4; to: 100000
                value: backend.selectedSliceIndex >= 0 && backend.slices[backend.selectedSliceIndex] ? backend.slices[backend.selectedSliceIndex].width : 0
                onEdited: v => { const s = backend.slices[backend.selectedSliceIndex]; if (s) backend.setSliceRect(backend.selectedSliceIndex, s.x, s.y, v, s.height) }
            }
            ValueField {
                objectName: "option-sliceH"
                visible: backend.tool === "slice" && backend.selectedSliceIndex >= 0
                tip: qsTr("Height of the selected slice in document pixels.")
                anchors.verticalCenter: parent.verticalCenter; width: 96; label: "H"; showLabel: true; decimals: 0; from: 4; to: 100000
                value: backend.selectedSliceIndex >= 0 && backend.slices[backend.selectedSliceIndex] ? backend.slices[backend.selectedSliceIndex].height : 0
                onEdited: v => { const s = backend.slices[backend.selectedSliceIndex]; if (s) backend.setSliceRect(backend.selectedSliceIndex, s.x, s.y, s.width, v) }
            }
            ToolButton { objectName: "option-deleteSlice"; tip: qsTr("Delete the selected export slice (Delete key does the same)."); visible: backend.tool === "slice" && backend.selectedSliceIndex >= 0; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Delete Slice"); showLabel: true; onClicked: backend.deleteSelectedSlice() }

            // Live Paint Selection options
            Text { visible: backend.tool === "livepaintselect"; anchors.verticalCenter: parent.verticalCenter; text: backend.livePaintSelectionCount > 0 ? qsTr("%1 region(s) selected").arg(backend.livePaintSelectionCount) : qsTr("click faces or edges in a Live Paint group (Shift adds)"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            ToolButton { objectName: "option-lpApplyFill"; tip: qsTr("Apply the default fill paint to all selected Live Paint faces."); visible: backend.tool === "livepaintselect"; enabled: backend.livePaintSelectionCount > 0; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Apply Fill"); showLabel: true; onClicked: backend.applyFillToLivePaintSelection() }
            ToolButton { objectName: "option-lpApplyStroke"; tip: qsTr("Apply the default stroke paint to all selected Live Paint edges."); visible: backend.tool === "livepaintselect"; enabled: backend.livePaintSelectionCount > 0; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Apply Stroke"); showLabel: true; onClicked: backend.applyStrokeToLivePaintSelection() }
            ToolButton { objectName: "option-lpClearPaint"; tip: qsTr("Clear fill or stroke paint from the selected Live Paint faces and edges."); visible: backend.tool === "livepaintselect"; enabled: backend.livePaintSelectionCount > 0; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Clear Paint"); showLabel: true; onClicked: backend.clearLivePaintSelectionPaint() }

            // Perspective Selection hint
            Text { visible: backend.tool === "perspectiveselect"; anchors.verticalCenter: parent.verticalCenter; text: backend.perspectiveActive ? qsTr("drag objects along the active plane; Shift constrains axis; Alt+drag copies") : qsTr("create a grid from View > Perspective Grid, or drag to move normally"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }

            // Graph tool options (shown while holding Graph tool or whenever a Graph group is selected)
            SegmentedControl {
                objectName: "option-graphType"
                visible: backend.tool === "graph" || backend.selectionIsGraph
                anchors.verticalCenter: parent.verticalCenter
                labels: [qsTr("Column"), qsTr("Bar"), qsTr("Line"), qsTr("Pie"), qsTr("Area")]
                tips: [qsTr("Vertical column chart."), qsTr("Horizontal bar chart."), qsTr("Connected line series chart."), qsTr("Proportional pie chart."), qsTr("Filled area series chart.")]
                tip: qsTr("Choose the chart type for new or selected graphs.")
                currentIndex: Math.max(0, ["column", "bar", "line", "pie", "area"].indexOf(backend.graphType))
                onActivated: i => backend.graphType = ["column", "bar", "line", "pie", "area"][i]
            }
            ToolButton { id: graphDataBtn; objectName: "option-graphData"; tip: qsTr("Open the CSV data editor for the chart series."); visible: backend.tool === "graph" || backend.selectionIsGraph; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Edit Data…"); showLabel: true; onClicked: graphDataPopup.open() }

            // Live Repeat options (Mirror / Radial / Grid)
            ValueField {
                objectName: "option-repeatInstances"
                tip: qsTr("Number of copies around the Radial Repeat circle.")
                visible: backend.selectionIsRepeat && backend.selectionRepeatKind === "radial"
                anchors.verticalCenter: parent.verticalCenter
                width: 96; label: qsTr("Instances"); decimals: 0; step: 1; from: 1; to: 120
                value: backend.selectionRepeatInfo.instances || 8
                onEdited: v => backend.updateRepeat({instances: Math.round(v)})
            }
            ValueField {
                objectName: "option-repeatRadius"
                tip: qsTr("Radius of the Radial Repeat circle.")
                visible: backend.selectionIsRepeat && backend.selectionRepeatKind === "radial"
                anchors.verticalCenter: parent.verticalCenter
                width: 96; label: qsTr("Radius"); decimals: 1; step: 4; from: 0; to: 2000; suffix: " px"
                value: backend.selectionRepeatInfo.radius !== undefined ? backend.selectionRepeatInfo.radius : 80
                onEdited: v => backend.updateRepeat({radius: v})
            }
            ValueField {
                objectName: "option-repeatRows"
                tip: qsTr("Number of rows in the Grid Repeat.")
                visible: backend.selectionIsRepeat && backend.selectionRepeatKind === "grid"
                anchors.verticalCenter: parent.verticalCenter
                width: 82; label: qsTr("Rows"); decimals: 0; step: 1; from: 1; to: 30
                value: backend.selectionRepeatInfo.rows || 3
                onEdited: v => backend.updateRepeat({rows: Math.round(v)})
            }
            ValueField {
                objectName: "option-repeatCols"
                tip: qsTr("Number of columns in the Grid Repeat.")
                visible: backend.selectionIsRepeat && backend.selectionRepeatKind === "grid"
                anchors.verticalCenter: parent.verticalCenter
                width: 82; label: qsTr("Cols"); decimals: 0; step: 1; from: 1; to: 30
                value: backend.selectionRepeatInfo.cols || 3
                onEdited: v => backend.updateRepeat({cols: Math.round(v)})
            }
            ValueField {
                objectName: "option-repeatGapX"
                tip: qsTr("Horizontal spacing between Grid Repeat copies.")
                visible: backend.selectionIsRepeat && backend.selectionRepeatKind === "grid"
                anchors.verticalCenter: parent.verticalCenter
                width: 92; label: qsTr("H Gap"); decimals: 1; step: 2; from: -500; to: 2000; suffix: " px"
                value: backend.selectionRepeatInfo.spacingX !== undefined ? backend.selectionRepeatInfo.spacingX : 20
                onEdited: v => backend.updateRepeat({spacingX: v})
            }
            ValueField {
                objectName: "option-repeatGapY"
                tip: qsTr("Vertical spacing between Grid Repeat copies.")
                visible: backend.selectionIsRepeat && backend.selectionRepeatKind === "grid"
                anchors.verticalCenter: parent.verticalCenter
                width: 92; label: qsTr("V Gap"); decimals: 1; step: 2; from: -500; to: 2000; suffix: " px"
                value: backend.selectionRepeatInfo.spacingY !== undefined ? backend.selectionRepeatInfo.spacingY : 20
                onEdited: v => backend.updateRepeat({spacingY: v})
            }
            SegmentedControl {
                objectName: "option-repeatGridType"
                visible: backend.selectionIsRepeat && backend.selectionRepeatKind === "grid"
                anchors.verticalCenter: parent.verticalCenter
                labels: [qsTr("Grid"), qsTr("Brick Row"), qsTr("Brick Col")]
                tips: [qsTr("Aligned rectangular grid."), qsTr("Stagger alternate rows by half a column."), qsTr("Stagger alternate columns by half a row.")]
                tip: qsTr("Choose the tiling pattern for Grid Repeat.")
                currentIndex: Math.max(0, ["grid", "brick-row", "brick-col"].indexOf(backend.selectionRepeatInfo.gridType || "grid"))
                onActivated: i => backend.updateRepeat({gridType: ["grid", "brick-row", "brick-col"][i]})
            }
            ValueField {
                objectName: "option-repeatMirrorAngle"
                tip: qsTr("Angle of the Mirror Repeat symmetry axis in degrees.")
                visible: backend.selectionIsRepeat && backend.selectionRepeatKind === "mirror"
                anchors.verticalCenter: parent.verticalCenter
                width: 94; label: qsTr("Axis"); decimals: 1; step: 5; from: -180; to: 180; suffix: "°"
                value: backend.selectionRepeatInfo.axisAngle !== undefined ? backend.selectionRepeatInfo.axisAngle : 90
                onEdited: v => backend.updateRepeat({axisAngle: v})
            }
            Toggle {
                objectName: "option-repeatMirrorClip"
                tip: qsTr("Clip artwork crossing the symmetry axis so the two halves meet cleanly.")
                visible: backend.selectionIsRepeat && backend.selectionRepeatKind === "mirror"
                anchors.verticalCenter: parent.verticalCenter
                label: qsTr("Clip Axis")
                checked: backend.selectionRepeatInfo.clipHalf !== false
                onToggled: backend.updateRepeat({clipHalf: checked})
            }
            ToolButton { objectName: "option-repeatExpand"; tip: qsTr("Convert the Live Repeat into ordinary editable copies."); visible: backend.selectionIsRepeat; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Expand"); showLabel: true; onClicked: backend.expandRepeat() }
            ToolButton { objectName: "option-repeatRelease"; tip: qsTr("Remove the Live Repeat and keep only the original artwork."); visible: backend.selectionIsRepeat; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Release"); showLabel: true; onClicked: backend.releaseRepeat() }

            // Live Blend options
            SegmentedControl {
                objectName: "option-liveBlendSpacing"
                visible: backend.selectionIsLiveBlend
                anchors.verticalCenter: parent.verticalCenter
                labels: [qsTr("Steps"), qsTr("Distance"), qsTr("Smooth")]
                tips: [qsTr("Specify an exact number of intermediate steps."), qsTr("Place steps at a fixed distance along the spine."), qsTr("Choose steps automatically for smooth colour transitions.")]
                tip: qsTr("Choose how intermediate steps are spaced in the Live Blend.")
                currentIndex: Math.max(0, ["steps", "distance", "smooth"].indexOf(backend.selectionBlendInfo.spacing || "steps"))
                onActivated: i => backend.updateBlend({spacing: ["steps", "distance", "smooth"][i]})
            }
            ValueField {
                objectName: "option-liveBlendSteps"
                tip: qsTr("Number of intermediate steps between each pair of key shapes.")
                visible: backend.selectionIsLiveBlend && (backend.selectionBlendInfo.spacing || "steps") === "steps"
                anchors.verticalCenter: parent.verticalCenter
                width: 88; label: qsTr("Steps"); decimals: 0; step: 1; from: 1; to: 200
                value: backend.selectionBlendInfo.steps || 8
                onEdited: v => backend.updateBlend({steps: Math.round(v)})
            }
            ValueField {
                objectName: "option-liveBlendDistance"
                tip: qsTr("Distance between consecutive steps in the Live Blend.")
                visible: backend.selectionIsLiveBlend && backend.selectionBlendInfo.spacing === "distance"
                anchors.verticalCenter: parent.verticalCenter
                width: 100; label: qsTr("Dist"); decimals: 1; step: 2; from: 1; to: 1000; suffix: " px"
                value: backend.selectionBlendInfo.distance || 12
                onEdited: v => backend.updateBlend({distance: v})
            }
            SegmentedControl {
                objectName: "option-liveBlendOrient"
                visible: backend.selectionIsLiveBlend
                anchors.verticalCenter: parent.verticalCenter
                labels: [qsTr("Page"), qsTr("Path")]
                tips: [qsTr("Keep blended shapes upright relative to the page."), qsTr("Rotate blended shapes to follow the spine tangent.")]
                tip: qsTr("Choose how blended steps orient along the spine.")
                currentIndex: (backend.selectionBlendInfo.orientation || "page") === "path" ? 1 : 0
                onActivated: i => backend.updateBlend({orientation: i === 1 ? "path" : "page"})
            }
            ToolButton { objectName: "option-liveBlendReverse"; tip: qsTr("Reverse the order of shapes along the blend spine."); visible: backend.selectionIsLiveBlend; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Flip Spine"); showLabel: true; onClicked: backend.reverseBlendSpine() }
            ToolButton { objectName: "option-liveBlendExpand"; tip: qsTr("Bake the Live Blend into concrete vector paths."); visible: backend.selectionIsLiveBlend; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Expand"); showLabel: true; onClicked: backend.expandBlend() }
            ToolButton { objectName: "option-liveBlendRelease"; tip: qsTr("Release the Live Blend back into its original key shapes."); visible: backend.selectionIsLiveBlend; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Release"); showLabel: true; onClicked: backend.releaseBlend() }

            // Text Wrap options
            ValueField {
                objectName: "option-textWrapOffset"
                tip: qsTr("Margin around this wrap object that repels flowing area text.")
                visible: backend.selectionHasTextWrap
                anchors.verticalCenter: parent.verticalCenter
                width: 108; label: qsTr("Wrap"); decimals: 1; step: 1; from: 0; to: 200; suffix: " px"
                value: backend.selectionTextWrapOffset
                onEdited: v => backend.setTextWrapOffset(v)
            }
            ToolButton { objectName: "option-textWrapRelease"; tip: qsTr("Stop area text from wrapping around this object."); visible: backend.selectionHasTextWrap; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Release Wrap"); showLabel: true; onClicked: backend.releaseTextWrap() }
            Toggle {
                objectName: "option-ignoreTextWrap"
                tip: qsTr("Let this area text frame ignore nearby Text Wrap objects.")
                visible: backend.selectionIsText && backend.selectionTextKind === "area"
                anchors.verticalCenter: parent.verticalCenter
                label: qsTr("Ignore Wrap")
                checked: backend.selectionIgnoreTextWrap
                onToggled: backend.setSelectionIgnoreTextWrap(checked)
            }

            Rectangle { visible: backend.tool === "polygon" || backend.tool === "star" || backend.tool === "pencil" || backend.tool === "shapebuilder" || backend.tool === "brush" || backend.tool === "eyedropper" || backend.tool === "knife" || backend.tool === "eraser" || backend.tool === "blob" || backend.tool === "smooth" || backend.tool === "reshape" || backend.tool === "calligraphy" || backend.tool === "curvature" || backend.tool === "width" || backend.tool === "measure" || backend.tool === "lasso" || backend.tool === "rotate" || backend.tool === "scale" || backend.tool === "shear" || backend.tool === "reflect" || backend.tool === "freetransform" || backend.tool === "mesh" || backend.tool === "livepaint" || backend.tool === "livepaintselect" || backend.tool === "touchtype" || backend.tool === "envelope" || backend.tool === "spiral" || backend.tool === "arrow" || backend.tool === "callout" || backend.tool === "liquify" || backend.tool === "join" || backend.tool === "shaper" || backend.tool === "blend" || backend.tool === "symbolspray" || backend.tool === "slice" || backend.tool === "perspectiveselect" || backend.tool === "graph" || backend.selectionIsGraph || backend.selectionIsRepeat || backend.selectionIsLiveBlend || backend.selectionHasTextWrap || (backend.tool === "gradient" && backend.fillPattern !== ""); width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }

            // A symbol instance: say which, and offer the two things it can do.
            Icon { visible: backend.selectionIsSymbol; anchors.verticalCenter: parent.verticalCenter; name: "diamond"; size: Theme.szIcon; color: Theme.accent }
            Text { visible: backend.selectionIsSymbol; anchors.verticalCenter: parent.verticalCenter; text: backend.symbolName(backend.selectionSymbolId); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary; elide: Text.ElideRight; width: Math.min(implicitWidth, 160) }
            ToolButton { tip: qsTr("Open the symbol’s artwork for editing; every instance follows."); visible: backend.selectionIsSymbol; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Edit Symbol"); showLabel: true; onClicked: backend.editSymbol() }
            ToolButton { tip: qsTr("Turn this instance into ordinary artwork that no longer follows the symbol."); visible: backend.selectionIsSymbol; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Break Link"); showLabel: true; onClicked: backend.breakSymbolLink() }
            Text { visible: backend.selectionIsSymbol && backend.selectedPart !== ""; anchors.verticalCenter: parent.verticalCenter; text: qsTr("part: %1").arg(backend.selectedPartName); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary; elide: Text.ElideRight; width: Math.min(implicitWidth, 180) }
            ToolButton { tip: qsTr("Undo the override on this part so it matches the symbol again."); visible: backend.selectionIsSymbol && backend.selectedPart !== "" && backend.partOverridden; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Reset part"); showLabel: true; onClicked: backend.resetPartOverride() }
            Text { visible: backend.selectionIsSymbol && backend.selectedPart === "" && backend.tool === "node"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("click a part to recolour it in this instance only"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            // Instance tint: this instance's colours take the tint's hue at their own lightness.
            Text { visible: backend.selectionIsSymbol; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Tint"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            SwatchButton {
                tip: qsTr("A tint recolours the symbol instance without breaking its link.")
                id: tintWell
                visible: backend.selectionIsSymbol; anchors.verticalCenter: parent.verticalCenter
                swatch: backend.selectionTint; none: backend.selectionTintAmount <= 0; size: Theme.hControl - 4
                label: backend.selectionTintAmount > 0 ? qsTr("Tint colour — click to change") : qsTr("No tint — click to pick one")
                onClicked: tintPopup.open()
                C.Popup {
                    id: tintPopup
                    parent: tintWell; y: tintWell.height + Theme.s1
                    padding: Theme.s2
                    background: Rectangle { color: Theme.panelRaised; radius: Theme.rMenu; border.width: Theme.hairline; border.color: Theme.border }
                    contentItem: Grid {
                        columns: 8; spacing: Theme.s1
                        Repeater {
                            model: ["#FFFFFF", "#0B0E13", "#727E90", "#27C2FF", "#139BCF", "#8B5CF6", "#34D399", "#FBBF24", "#EF4444", "#F97316", "#EC4899", "#14B8A6", "#6366F1", "#FFF3E3", "#2A1E3F", "#5B3B8C", "#F4A261", "#264653"]
                            Rectangle {
                                required property string modelData
                                width: 18; height: 18; radius: 3; color: modelData; border.width: 1; border.color: Theme.border
                                TapHandler { onTapped: { backend.setSelectionTint(parent.color, backend.selectionTintAmount > 0 ? backend.selectionTintAmount : 1); tintPopup.close() } }
                                HoverHandler { id: tintHover }
                                Tooltip { visible: tintHover.hovered; detail: qsTr("Tint the symbol instance with this colour.") }
                            }
                        }
                    }
                }
            }
            ValueField { tip: qsTr("How strongly the tint colour covers the symbol instance."); visible: backend.selectionIsSymbol && backend.selectionTintAmount > 0; anchors.verticalCenter: parent.verticalCenter; width: 66; value: Math.round(backend.selectionTintAmount * 100); from: 0; to: 100; step: 10; decimals: 0; suffix: "%"; onEdited: v => backend.setSelectionTint(backend.selectionTint, v / 100) }
            IconButton { tip: qsTr("Remove the tint so the instance shows the symbol’s own colours."); visible: backend.selectionIsSymbol && backend.selectionTintAmount > 0; anchors.verticalCenter: parent.verticalCenter; implicitWidth: 20; implicitHeight: 20; iconName: "x"; text: qsTr("Clear tint"); onClicked: backend.setSelectionTint(backend.selectionTint, 0) }
            Rectangle { visible: backend.selectionIsSymbol; width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }

            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Fill"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            SwatchButton { tip: qsTr("Fill colour of the selection; click to edit."); id: fillWell; anchors.verticalCenter: parent.verticalCenter; swatch: backend.fill; none: backend.fillNone; stops: backend.fillPreviewStops; label: qsTr("Fill colour"); size: Theme.hControl; onClicked: fillPopup.open() }
            Text { anchors.verticalCenter: parent.verticalCenter; leftPadding: Theme.s1; text: qsTr("Stroke"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            SwatchButton { tip: qsTr("Stroke colour of the selection; click to edit."); id: strokeWell; anchors.verticalCenter: parent.verticalCenter; swatch: backend.stroke; none: backend.strokeNone; stops: backend.strokePreviewStops; label: qsTr("Stroke colour"); size: Theme.hControl; onClicked: strokePopup.open() }
            ValueField { tip: qsTr("Width of the stroke."); objectName: "optionsStrokeWidth"; anchors.verticalCenter: parent.verticalCenter; width: 74; label: qsTr("Stroke width"); value: backend.strokeWidth; from: 0; to: 1000; step: 0.5; decimals: 1; suffix: " px"; onEdited: v => backend.strokeWidth = v }
            IconButton { tip: qsTr("Dash the stroke. Set the dash and gap lengths in the Appearance section of the Properties panel."); anchors.verticalCenter: parent.verticalCenter; iconName: "minus"; text: qsTr("Dashed stroke"); checked: backend.dashed; onClicked: backend.dashed = !backend.dashed }
            Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }

            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Opacity"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { label: qsTr("Selection opacity"); tip: qsTr("Opacity of the whole selection."); anchors.verticalCenter: parent.verticalCenter; width: 66; value: Math.round(backend.opacity * 100); from: 0; to: 100; step: 5; decimals: 0; suffix: "%"; onEdited: v => backend.opacity = v / 100 }
            Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }

            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Align"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            Repeater {
                model: [["align-start-horizontal", "left", qsTr("Align left"), qsTr("Line the left edges up; one object aligns to the artboard.")], ["align-center-horizontal", "hcenter", qsTr("Align horizontal centres"), qsTr("Line the centres up left to right.")], ["align-end-horizontal", "right", qsTr("Align right"), qsTr("Line the right edges up.")],
                        ["align-start-vertical", "top", qsTr("Align top"), qsTr("Line the top edges up.")], ["align-center-vertical", "vcenter", qsTr("Align vertical centres"), qsTr("Line the centres up top to bottom.")], ["align-end-vertical", "bottom", qsTr("Align bottom"), qsTr("Line the bottom edges up.")]]
                IconButton { required property var modelData; tip: modelData[3]; anchors.verticalCenter: parent.verticalCenter; iconName: modelData[0]; text: modelData[2]; enabled: backend.selectedCount > 0; onClicked: backend.align(modelData[1], backend.selectedCount === 1) }
            }
            Text { anchors.verticalCenter: parent.verticalCenter; leftPadding: Theme.s1; text: qsTr("Distribute"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            IconButton { tip: qsTr("Space the selected objects evenly across; needs three or more."); anchors.verticalCenter: parent.verticalCenter; iconName: "align-horizontal-distribute-center"; text: qsTr("Distribute horizontally"); enabled: backend.selectedCount > 2; onClicked: backend.distribute("h") }
            IconButton { tip: qsTr("Space the selected objects evenly down; needs three or more."); anchors.verticalCenter: parent.verticalCenter; iconName: "align-vertical-distribute-center"; text: qsTr("Distribute vertically"); enabled: backend.selectedCount > 2; onClicked: backend.distribute("v") }
            Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }

            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Transform"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            Repeater {
                model: ["X", "Y", "W", "H"]
                UnitField {
                    required property int index
                    required property string modelData
                    tip: index === 0 ? qsTr("Left edge of the selection.") : index === 1 ? qsTr("Top edge of the selection.") : index === 2 ? qsTr("Width of the selection; Keep proportions links it to the height.") : qsTr("Height of the selection.")
                    objectName: "optionsTransform-" + modelData
                    anchors.verticalCenter: parent.verticalCenter
                    width: 110
                    label: modelData; axis: index === 0 ? "x" : index === 1 ? "y" : ""
                    enabled: backend.selectedCount > 0
                    step: 1; minimumPixels: index < 2 ? -100000 : 0; maximumPixels: 100000
                    pixels: { const b = backend.selectionBounds; return index === 0 ? b.x : index === 1 ? b.y : index === 2 ? b.width : b.height }
                    onPixelEdited: v => {
                        const b = backend.selectionBounds
                        backend.setSelectionBounds(index === 0 ? v : b.x, index === 1 ? v : b.y, index === 2 ? v : b.width, index === 3 ? v : b.height, root.keepRatio && index >= 2)
                    }
                }
            }
            IconButton { tip: qsTr("Keep width and height in proportion when either changes."); anchors.verticalCenter: parent.verticalCenter; iconName: root.keepRatio ? "link" : "unlink"; text: qsTr("Keep proportions"); checked: root.keepRatio; onClicked: root.keepRatio = !root.keepRatio }
            Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }

            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Boolean"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            Repeater {
                model: [["combine", "unite", qsTr("Unite"), qsTr("Join the selected shapes into one.")], ["square-minus", "minusFront", qsTr("Minus Front"), qsTr("Cut the front shapes out of the back one.")], ["diff", "intersect", qsTr("Intersect"), qsTr("Keep only where every shape overlaps.")], ["diamond", "exclude", qsTr("Exclude"), qsTr("Keep everything except the overlaps.")]]
                IconButton { required property var modelData; tip: modelData[3]; objectName: "optionsBoolean-" + modelData[1]; anchors.verticalCenter: parent.verticalCenter; iconName: modelData[0]; text: modelData[2]; enabled: backend.selectedCount > 1; onClicked: backend.startNativeJob("pathfinder", {op: modelData[1]}) }
            }
            Rectangle { visible: backend.selectionHasLiveCorners; width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }
            ValueField {
                objectName: "option-liveCornerRadius"
                tip: qsTr("Corner radius of the selected rectangle or path corners; drag the bullseye widgets on the canvas for per-corner editing.")
                visible: backend.selectionHasLiveCorners
                anchors.verticalCenter: parent.verticalCenter
                width: 96; label: qsTr("Corners"); decimals: 1; step: 1; from: 0; to: 500; suffix: " px"
                value: backend.selectionLiveCornerRadius
                onEdited: v => backend.setSelectionLiveCorner(v)
            }
            SegmentedControl {
                objectName: "option-liveCornerStyle"
                visible: backend.selectionHasLiveCorners
                anchors.verticalCenter: parent.verticalCenter
                labels: [qsTr("Round"), qsTr("Inverted"), qsTr("Chamfer")]
                tips: [qsTr("Rounded circular arc corner."), qsTr("Inverted inward circular corner."), qsTr("Straight chamfered corner cut.")]
                tip: qsTr("Choose the Live Corner shape style; Alt+click a canvas corner widget to cycle.")
                currentIndex: Math.max(0, ["round", "inverted", "chamfer"].indexOf(backend.selectionLiveCornerStyle))
                onActivated: i => backend.setSelectionCornerStyle(["round", "inverted", "chamfer"][i])
            }
            Item { width: Theme.s3; height: 1 }
        }
    }
    Connections { target: backend; function onToolChanged() { strip.scrollTo(0) } }
}
