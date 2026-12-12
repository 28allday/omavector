import QtQuick
import OmaVector.Ui
import OmaVector.Canvas

// One pattern swatch in the strip: the tile drawn repeating, click for the
// fill and Shift+click for the stroke, the same gesture as every other
// swatch. `patternId` shows a document pattern, `preset` a built-in one.
Item {
    id: root

    property string patternId: ""
    property string preset: ""
    property string label: ""
    property int size: Theme.szSwatch

    signal picked(string target)
    signal edit()                          // double-click: open the tile (document patterns only)

    implicitWidth: root.size * 2
    implicitHeight: root.size
    width: implicitWidth
    height: implicitHeight

    PatternPreview {
        anchors.fill: parent
        controller: backend
        patternId: root.patternId
        preset: root.preset
        radius: Theme.rControl
    }
    Rectangle {
        anchors.fill: parent
        color: "transparent"
        radius: Theme.rControl
        border.width: hover.hovered ? 2 : Theme.hairline
        border.color: hover.hovered ? Theme.accent : Theme.border
    }
    HoverHandler { id: hover }
    TapHandler { acceptedModifiers: Qt.NoModifier; onTapped: root.picked("fill"); onDoubleTapped: { if (root.patternId !== "") root.edit() } }
    TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: root.picked("stroke") }
    Tooltip { text: root.label + (root.patternId !== "" ? qsTr(" — double-click to edit the tile") : ""); visible: hover.hovered && root.label !== "" }
}
