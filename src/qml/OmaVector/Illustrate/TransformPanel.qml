import QtQuick
import OmaVector.Ui

Column {
    id: root
    padding: Theme.s2
    spacing: Theme.s1
    property bool keepRatio: false
    Grid {
        columns: 2
        columnSpacing: Theme.s2; rowSpacing: Theme.s1
        Repeater {
            model: ["X", "Y", "W", "H"]
            UnitField {
                required property int index
                required property string modelData
                tip: index === 0 ? qsTr("Left edge of the selection.") : index === 1 ? qsTr("Top edge of the selection.") : index === 2 ? qsTr("Width of the selection; Keep proportions links it to the height.") : qsTr("Height of the selection.")
                width: 150
                label: modelData; axis: index === 0 ? "x" : index === 1 ? "y" : ""
                enabled: backend.selectedCount > 0
                step: 1; minimumPixels: index < 2 ? -100000 : 0; maximumPixels: 100000
                pixels: { const b = backend.selectionBounds; return index === 0 ? b.x : index === 1 ? b.y : index === 2 ? b.width : b.height }
                onPixelEdited: v => { const b = backend.selectionBounds; backend.setSelectionBounds(index === 0 ? v : b.x, index === 1 ? v : b.y, index === 2 ? v : b.width, index === 3 ? v : b.height, root.keepRatio && index >= 2) }
            }
        }
    }
    Row {
        spacing: Theme.s1
        IconButton { tip: qsTr("Keep width and height in proportion when either changes."); iconName: root.keepRatio ? "link" : "unlink"; text: qsTr("Keep proportions"); checked: root.keepRatio; onClicked: root.keepRatio = !root.keepRatio }
        ValueField { tip: qsTr("Rotate the selection by this angle."); id: rot; objectName: "transformRotation"; width: 96; label: "∠"; suffix: "°"; decimals: 1; step: 5; from: -360; to: 360; value: 0; enabled: backend.selectedCount > 0;
            // A scrub reports the angle reached since the press; rotate only by
            // what this move adds, and show the gesture's angle until it ends.
            property real appliedScrub: 0
            onEdited: v => { if (rot.scrubbing) { backend.rotateSelection(v - rot.appliedScrub); rot.appliedScrub = v } else { backend.rotateSelection(v); rot.value = 0 } }
            onEditingFinished: { rot.appliedScrub = 0; rot.value = 0 } }
        IconButton { tip: qsTr("Turn the selection a quarter turn clockwise."); iconName: "rotate-cw"; text: qsTr("Rotate 90° clockwise"); enabled: backend.selectedCount > 0; onClicked: backend.rotateSelection(90) }
        IconButton { tip: qsTr("Mirror the selection left to right."); iconName: "flip-horizontal-2"; text: qsTr("Flip horizontal"); enabled: backend.selectedCount > 0; onClicked: backend.flip("h") }
        IconButton { tip: qsTr("Mirror the selection top to bottom."); iconName: "flip-vertical-2"; text: qsTr("Flip vertical"); enabled: backend.selectedCount > 0; onClicked: backend.flip("v") }
    }
}
