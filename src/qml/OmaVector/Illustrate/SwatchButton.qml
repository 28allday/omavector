import QtQuick
import OmaVector.Ui
import OmaVector.Canvas

// A colour well: the colour, or a red slash on a checker for "none".
Rectangle {
    id: root
    property color swatch: "white"
    property bool none: false
    property var stops: []              // gradient preview when 2+ stops
    property string patternId: ""       // pattern preview when set
    property string label: ""
    property string tip: ""           // what clicking does, under the label
    property int size: Theme.szMiniSwatch + 6
    signal clicked()
    width: size; height: size
    radius: Theme.rControl
    color: none ? Theme.controlBg : (backend.colorProfile, backend.displayColor(swatch))
    border.width: Theme.hairline
    border.color: hover.hovered ? Theme.accent : Theme.borderStrong
    Rectangle { visible: root.none; anchors.centerIn: parent; width: parent.width * 1.2; height: 2; rotation: -45; color: Theme.danger }
    GradientPreview { workingSpace: backend.colorProfile; visible: !root.none && root.patternId === "" && root.stops.length > 1; anchors.fill: parent; anchors.margins: 1; stops: root.stops; radius: Math.max(0, root.radius - 1) }
    PatternPreview { visible: !root.none && root.patternId !== ""; anchors.fill: parent; anchors.margins: 1; controller: backend; patternId: root.patternId; radius: Math.max(0, root.radius - 1) }
    HoverHandler { id: hover }
    // Plain clicks only: callers layer a Shift+click handler (stroke), and
    // both firing would recolour fill and stroke as two undo steps.
    TapHandler { acceptedModifiers: Qt.NoModifier; onTapped: root.clicked() }
    Tip { visible: hover.hovered && (root.label !== "" || root.tip !== ""); text: root.label; detail: root.tip }
}
