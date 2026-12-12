import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// What the selection is and where it sits; type-specific groups below.
Item {
    id: root
    property var shell: null
    property var canvas: null
    property bool keepRatio: false

    EmptyState {
        anchors.fill: parent
        visible: backend.selectedCount === 0
        iconName: "mouse-pointer-2"; title: qsTr("Nothing selected")
        description: qsTr("Click an object on the canvas or in Layers. Drawing tools use the fill and stroke shown in the options bar.")
    }
    Flickable {
        anchors.fill: parent
        visible: backend.selectedCount > 0
        contentHeight: col.implicitHeight
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        C.ScrollBar.vertical: ScrollBar {}
        Column {
            id: col
            width: parent.width
            PanelSection {
                title: qsTr("Object")
                Row {
                    width: parent.width - Theme.s2 * 2
                    spacing: Theme.s2
                    Text { anchors.verticalCenter: parent.verticalCenter; width: 48; text: qsTr("Name"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                    Rectangle {
                        width: parent.width - 48 - Theme.s2; height: Theme.hControl; radius: Theme.rControl
                        color: Theme.controlBg; border.width: Theme.hairline; border.color: nameInput.activeFocus ? Theme.accent : Theme.border
                        TextInput {
                            HoverHandler { id: nameHover } Tooltip { visible: nameHover.hovered && !parent.activeFocus; detail: qsTr("The object’s name, as shown in Layers.") }
                            id: nameInput
                            objectName: "nameInput"
                            anchors.fill: parent; anchors.leftMargin: Theme.s2
                            verticalAlignment: TextInput.AlignVCenter
                            text: backend.selectionName
                            enabled: backend.selectedCount === 1
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                            color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                            onEditingFinished: { if (text !== backend.selectionName) backend.setSelectionName(text.trim()); focus = false }
                        }
                    }
                }
                Row {
                    width: parent.width - Theme.s2 * 2
                    spacing: Theme.s2
                    Text { anchors.verticalCenter: parent.verticalCenter; width: 48; text: qsTr("Type"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                    Text { anchors.verticalCenter: parent.verticalCenter; text: backend.selectionType + (backend.selectionIsPath ? qsTr(" · %1 anchors").arg(backend.anchorCount) : ""); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                }
            }
            PanelSection {
                title: qsTr("Transform")
                trailing: IconButton { iconName: root.keepRatio ? "link" : "unlink"; text: qsTr("Keep proportions"); tip: qsTr("When on, changing the width or the height changes the other to match."); checked: root.keepRatio; onClicked: root.keepRatio = !root.keepRatio }
                Grid {
                    columns: 2
                    columnSpacing: Theme.s2; rowSpacing: Theme.s1
                    width: parent.width - Theme.s2 * 2
                    Repeater {
                        model: ["X", "Y", "W", "H"]
                        UnitField {
                            required property int index
                            required property string modelData
                            tip: index === 0 ? qsTr("Left edge of the selection.") : index === 1 ? qsTr("Top edge of the selection.") : index === 2 ? qsTr("Width of the selection; Keep proportions links it to the height.") : qsTr("Height of the selection.")
                            width: (parent.width - Theme.s2) / 2
                            objectName: "propertyUnit-" + modelData
                            label: modelData; axis: index === 0 ? "x" : index === 1 ? "y" : ""
                            step: 1; minimumPixels: index < 2 ? -100000 : 0; maximumPixels: 100000
                            pixels: { const b = backend.selectionBounds; return index === 0 ? b.x : index === 1 ? b.y : index === 2 ? b.width : b.height }
                            onPixelEdited: v => { const b = backend.selectionBounds; backend.setSelectionBounds(index === 0 ? v : b.x, index === 1 ? v : b.y, index === 2 ? v : b.width, index === 3 ? v : b.height, root.keepRatio && index >= 2) }
                        }
                    }
                }
                Row {
                    spacing: Theme.s1
                    ValueField { tip: qsTr("Rotate the selection by this angle."); id: rot; width: 96; label: "∠"; suffix: "°"; decimals: 1; step: 5; from: -360; to: 360; value: 0;
                        // A scrub reports the angle reached since the press; rotate only by
                        // what this move adds, and show the gesture's angle until it ends.
                        property real appliedScrub: 0
                        onEdited: v => { if (rot.scrubbing) { backend.rotateSelection(v - rot.appliedScrub); rot.appliedScrub = v } else { backend.rotateSelection(v); rot.value = 0 } }
                        onEditingFinished: { rot.appliedScrub = 0; rot.value = 0 } }
                    IconButton { tip: qsTr("Turn the selection a quarter turn clockwise."); iconName: "rotate-cw"; text: qsTr("Rotate 90° clockwise"); onClicked: backend.rotateSelection(90) }
                    IconButton { tip: qsTr("Mirror the selection left to right."); iconName: "flip-horizontal-2"; text: qsTr("Flip horizontal"); onClicked: backend.flip("h") }
                    IconButton { tip: qsTr("Mirror the selection top to bottom."); iconName: "flip-vertical-2"; text: qsTr("Flip vertical"); onClicked: backend.flip("v") }
                }
            }
            PanelSection {
                title: qsTr("Appearance")
                AppearanceRows { width: parent.width - Theme.s2 * 2 }
            }
            PanelSection {
                title: qsTr("Rectangle")
                visible: backend.selectionIsRect
                SliderField { tip: qsTr("Round the rectangle’s corners by this radius."); width: parent.width - Theme.s2 * 2; label: qsTr("Corner radius"); labelWidth: 96; from: 0; to: 200; decimals: 1; suffix: " px"; value: backend.cornerRadius; onEditingFinished: v => backend.cornerRadius = v }
            }
            PanelSection {
                title: qsTr("Ellipse")
                visible: backend.selectionIsEllipse
                SliderField { tip: qsTr("Where the arc begins, in degrees around the ellipse."); width: parent.width - Theme.s2 * 2; label: qsTr("Start"); labelWidth: 96; from: 0; to: 360; decimals: 0; suffix: "°"; value: backend.arcStart; onEditingFinished: v => backend.arcStart = v }
                SliderField { tip: qsTr("Where the arc ends; 360 apart is a full ellipse."); width: parent.width - Theme.s2 * 2; label: qsTr("End"); labelWidth: 96; from: 0; to: 360; decimals: 0; suffix: "°"; value: backend.arcEnd; onEditingFinished: v => backend.arcEnd = v }
                ComboField { tip: qsTr("A pie closes the arc through the centre; a chord closes it straight across; open leaves it as a curve.");
                    width: parent.width - Theme.s2 * 2
                    caption: qsTr("Kind")
                    property var keys: ["slice", "chord", "arc"]
                    model: [qsTr("Slice (through the centre)"), qsTr("Chord (closed straight across)"), qsTr("Arc (open)")]
                    currentIndex: Math.max(0, keys.indexOf(backend.arcKind))
                    onActivated: i => backend.arcKind = keys[i]
                }
                Text { width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("Equal angles make the whole ellipse. The arc stays an ellipse: move, resize and edit it as one."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            }
            PanelSection {
                title: qsTr("Image")
                visible: backend.selectionIsImage
                ComboField { tip: qsTr("How the image sits in its frame: stretched, fitted inside or filling it.");
                    width: parent.width - Theme.s2 * 2
                    caption: qsTr("Fit")
                    property var keys: ["fit", "fill", "stretch"]
                    model: [qsTr("Fit inside (keep proportions)"), qsTr("Fill and crop"), qsTr("Stretch to the box")]
                    currentIndex: Math.max(0, keys.indexOf(backend.imageFit))
                    onActivated: i => backend.imageFit = keys[i]
                }
            }
            PanelSection {
                title: qsTr("Width Profile & Bristle")
                visible: backend.selectedCount > 0
                ComboField {
                    objectName: "widthProfileCombo"
                    width: parent.width - Theme.s2 * 2
                    caption: qsTr("Profile")
                    tip: qsTr("Apply a variable-width stroke profile preset to the selected path(s).")
                    model: backend.widthProfilePresets
                    currentIndex: Math.max(0, backend.widthProfilePresets.indexOf(backend.selectionWidthProfile))
                    onActivated: i => backend.applyWidthProfilePreset(backend.widthProfilePresets[i])
                }
                Row {
                    spacing: Theme.s2
                    ToolButton {
                        objectName: "applyBristleBtn"
                        text: backend.selectionHasBristle ? qsTr("Remove Bristle") : qsTr("Bristle Brush")
                        showLabel: true
                        checked: backend.selectionHasBristle
                        tip: qsTr("Toggle a procedural multi-strand Bristle Brush along the selected path(s).")
                        onClicked: backend.selectionHasBristle ? backend.removeBristleBrush() : backend.applyBristleBrush(7, 12, 0.45)
                    }
                }
            }
            PanelSection {
                title: qsTr("Brush")
                visible: backend.selectionHasBrush
                property var brush: backend.selectionBrush
                ComboField { tip: qsTr("Scatter sprinkles copies of a symbol; Art stretches one copy; Pattern tiles copies; Bristle paints tapered multi-strand strokes.");
                    width: parent.width - Theme.s2 * 2
                    caption: qsTr("Kind")
                    property var keys: ["scatter", "art", "pattern", "bristle"]
                    model: [qsTr("Scatter"), qsTr("Art"), qsTr("Pattern"), qsTr("Bristle")]
                    currentIndex: Math.max(0, keys.indexOf(backend.selectionBrush.kind))
                    onActivated: i => backend.setBrushParam("kind", keys[i])
                }
                ComboField { tip: qsTr("The symbol this brush paints with.");
                    visible: backend.selectionBrush.kind !== "bristle"
                    width: parent.width - Theme.s2 * 2
                    caption: qsTr("Symbol")
                    model: backend.documentSymbols.map(s => s.name)
                    currentIndex: Math.max(0, backend.documentSymbols.findIndex(s => s.id === backend.selectionBrush.symbol))
                    onActivated: i => { const s = backend.documentSymbols[i]; if (s) backend.setBrushParam("symbol", s.id) }
                }
                SliderField { tip: qsTr("Size of each copy as a percentage of the symbol."); visible: backend.selectionBrush.kind !== "bristle"; width: parent.width - Theme.s2 * 2; label: qsTr("Size"); labelWidth: 96; from: 1; to: 400; decimals: 0; suffix: " %"; value: Math.round(backend.selectionBrush.size * 100); onEditingFinished: v => backend.setBrushParam("size", v / 100) }
                SliderField { tip: qsTr("Width of the bristle brush stroke in pixels."); visible: backend.selectionBrush.kind === "bristle"; width: parent.width - Theme.s2 * 2; label: qsTr("Width"); labelWidth: 96; from: 2; to: 200; decimals: 0; suffix: " px"; value: Math.round(backend.selectionBrush.size || 12); onEditingFinished: v => backend.setBrushParam("size", v) }
                SliderField { tip: qsTr("Number of bristle strands in the stroke."); visible: backend.selectionBrush.kind === "bristle"; width: parent.width - Theme.s2 * 2; label: qsTr("Bristles"); labelWidth: 96; from: 3; to: 25; decimals: 0; value: Math.round(backend.selectionBrush.spacing || 7); onEditingFinished: v => backend.setBrushParam("spacing", Math.round(v)) }
                SliderField { tip: qsTr("How thick each bristle strand is relative to the brush width."); visible: backend.selectionBrush.kind === "bristle"; width: parent.width - Theme.s2 * 2; label: qsTr("Thickness"); labelWidth: 96; from: 10; to: 100; decimals: 0; suffix: " %"; value: Math.round(backend.selectionBrush.rotation || 45); onEditingFinished: v => backend.setBrushParam("rotation", v) }
                SliderField { tip: qsTr("Gap between copies along the path."); visible: backend.selectionBrush.kind === "scatter"; width: parent.width - Theme.s2 * 2; label: qsTr("Spacing"); labelWidth: 96; from: 5; to: 500; decimals: 0; suffix: " %"; value: Math.round(backend.selectionBrush.spacing * 100); onEditingFinished: v => backend.setBrushParam("spacing", v / 100) }
                SliderField { tip: qsTr("Angle of each copy."); visible: backend.selectionBrush.kind === "scatter"; width: parent.width - Theme.s2 * 2; label: qsTr("Rotation"); labelWidth: 96; from: -180; to: 180; decimals: 0; suffix: "°"; value: backend.selectionBrush.rotation; onEditingFinished: v => backend.setBrushParam("rotation", v) }
                Row {
                    visible: backend.selectionBrush.kind !== "bristle"
                    spacing: Theme.s4
                    Toggle { tip: qsTr("Rotate each copy to follow the direction of the path."); visible: backend.selectionBrush.kind === "scatter"; label: qsTr("Turn with the path"); checked: backend.selectionBrush.along === true; onToggled: backend.setBrushParam("along", checked) }
                    Toggle { tip: qsTr("Mirror the copies to the other side of the path."); label: qsTr("Flip"); checked: backend.selectionBrush.flip === true; onToggled: backend.setBrushParam("flip", checked) }
                }
                ComboField { tip: qsTr("How the stroke colour tints the artwork: not at all, as tints, or by shifting its hue.");
                    visible: backend.selectionBrush.kind !== "bristle"
                    width: parent.width - Theme.s2 * 2
                    caption: qsTr("Colourise")
                    property var keys: ["", "tints", "hue"]
                    model: [qsTr("Artwork colours"), qsTr("Tints of the stroke"), qsTr("Stroke hue")]
                    currentIndex: Math.max(0, keys.indexOf(backend.selectionBrush.colorize || ""))
                    onActivated: i => backend.setBrushParam("colorize", keys[i])
                }
                Row {
                    spacing: Theme.s2
                    ToolButton { tip: qsTr("Turn the brushed stroke into ordinary artwork you can edit."); text: qsTr("Expand"); showLabel: true; onClicked: backend.expandBrush() }
                    ToolButton { tip: qsTr("Take the brush off the path, leaving a plain stroke."); text: qsTr("Remove"); showLabel: true; onClicked: backend.removeBrush() }
                    ToolButton { tip: qsTr("Save this brush setup as a preset in the Assets workspace."); text: qsTr("Save preset…"); showLabel: true; onClicked: { root.shell.assetCategory = "brushes"; root.shell.workspace = "Assets" } }
                }
                BrushVariationControls {
                    objectName: "selectionBrushVariation"
                    width: parent.width - Theme.s2 * 2
                    visible: backend.selectionBrush.kind === "scatter"
                    settings: backend.selectionBrush
                    onEdited: (key, value) => backend.setBrushParam(key, value)
                }
            }
            PanelSection {
                title: qsTr("Text")
                // Several text objects: size, weight and font go to all of them;
                // the wording itself is one object's.
                visible: backend.selectionAllText === undefined ? backend.selectionIsText : backend.selectionAllText
                Rectangle {
                    visible: backend.selectionIsText
                    width: parent.width - Theme.s2 * 2; height: 64; radius: Theme.rControl
                    color: Theme.controlBg; border.width: Theme.hairline; border.color: textEdit.activeFocus ? Theme.accent : Theme.border
                    Flickable {
                        anchors.fill: parent; anchors.margins: Theme.s1
                        contentHeight: textEdit.implicitHeight; clip: true
                        TextEdit {
                            id: textEdit
                            objectName: "textEdit"
                            width: parent.width
                            text: backend.selectionText
                            wrapMode: TextEdit.Wrap
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                            color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                            onEditingFinished: if (text !== backend.selectionText) backend.selectionText = text
                            Keys.onPressed: e => { if (e.key === Qt.Key_Return && !(e.modifiers & Qt.ShiftModifier)) { backend.selectionText = text; focus = false; e.accepted = true } }
                        }
                    }
                }
                Row {
                    spacing: Theme.s1
                    ValueField { tip: qsTr("Font size in pixels."); width: 100; label: qsTr("Size"); suffix: " px"; decimals: 1; step: 1; from: 1; to: 2000; value: backend.selectionFontSize; onEdited: v => backend.selectionFontSize = v }
                    ComboField { tip: qsTr("Weight of the face, from light (300) to heavy (800).");
                        width: 120
                        model: ["300", "400", "500", "600", "700", "800"]
                        currentIndex: Math.max(0, model.indexOf(String(backend.selectionFontWeight)))
                        onActivated: i => backend.selectionFontWeight = parseInt(model[i])
                    }
                }
                ComboField { tip: qsTr("The font family of the selected text.");
                    width: parent.width - Theme.s2 * 2
                    caption: qsTr("Font")
                    model: Qt.fontFamilies().filter(f => !f.startsWith("."))
                    currentIndex: Math.max(0, model.indexOf(backend.selectionFontFamily))
                    onActivated: i => backend.selectionFontFamily = model[i]
                }
            }
            PanelSection {
                title: qsTr("Path")
                visible: backend.selectionIsPath
                Row {
                    spacing: Theme.s1
                    ToolButton { tip: qsTr("Reverse the path’s direction; affects arrowheads, brushes and text on the path."); text: qsTr("Reverse"); showLabel: true; onClicked: backend.reversePath() }
                    ToolButton { tip: qsTr("Switch to Direct Selection to move the path’s anchors and handles."); text: qsTr("Edit Nodes"); showLabel: true; checked: backend.tool === "node"; onClicked: backend.tool = "node" }
                }
                Text { text: qsTr("Direct Selection: drag anchors and handles, double-click a segment to add an anchor, double-click an anchor to toggle corner/smooth, Delete removes it."); width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            }
        }
    }
}
