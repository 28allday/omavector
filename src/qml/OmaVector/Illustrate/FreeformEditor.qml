pragma ComponentBehavior: Bound
import QtQuick
import OmaVector.Ui

Column {
    id: root
    objectName: "freeformEditor"
    property string target: "fill"
    property int revision: 0
    Connections { target: backend; function onAppearanceChanged() { root.revision++ } function onSelectionChanged() { root.revision++ } }
    readonly property var info: (revision, backend.paintInfo(target))
    readonly property var points: info.freeformPoints || []
    readonly property int selected: info.freeformPoint || 0
    readonly property var point: points[selected] || ({x: 0, y: 0, color: Qt.rgba(1, 1, 1, 1), spread: 1})
    readonly property real fieldWidth: (width - Theme.s2) / 2
    spacing: Theme.s1
    Row {
        spacing: Theme.s2
        ToolButton { objectName: "freeformPointsMode"; text: qsTr("Points"); showLabel: true; checked: !backend.freeformLineMode; tip: qsTr("Add independent colour points."); onClicked: backend.freeformLineMode = false }
        ToolButton { objectName: "freeformLinesMode"; text: qsTr("Lines"); showLabel: true; checked: backend.freeformLineMode; tip: qsTr("New points extend a colour line from the selected point. Shift+click another point on the canvas to connect it."); onClicked: backend.freeformLineMode = true }
        ToolButton { objectName: "freeformDisconnect"; text: qsTr("Disconnect"); showLabel: true; tip: qsTr("Remove the selected point's connections and keep its colour point."); onClicked: backend.disconnectFreeformPoint(root.target, root.selected) }
    }
    Text {
        width: parent.width; wrapMode: Text.WordWrap
        text: qsTr("Point %1 of %2 — the colour controls edit this point.").arg(root.selected + 1).arg(root.points.length)
        color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
    }
    Flow {
        width: parent.width; spacing: Theme.s1
        Repeater {
            model: root.points.length
            SwatchButton {
                required property int index
                objectName: "freeformPoint" + index
                swatch: root.points[index] ? root.points[index].color : Qt.rgba(0, 0, 0, 0); size: 25
                border.width: index === root.selected ? 2 : Theme.hairline
                border.color: index === root.selected ? Theme.accent : Theme.borderStrong
                label: qsTr("Point %1").arg(index + 1)
                tip: qsTr("Select this colour point. Drag it on the canvas with the Gradient tool.")
                onClicked: { backend.editFreeform(root.target); backend.selectedFreeformPoint = index }
            }
        }
    }
    Row {
        spacing: Theme.s2
        ValueField { objectName: "freeformSpread"; width: root.fieldWidth; label: qsTr("Spread"); showLabel: true; suffix: "%"; from: 5; to: 400; step: 10; decimals: 0; value: root.point.spread * 100; tip: qsTr("Increase how far this point's colour reaches compared with the other points."); onEdited: v => backend.setFreeformPointSpread(root.target, root.selected, v / 100) }
        ValueField { objectName: "freeformAlpha"; width: root.fieldWidth; label: qsTr("Opacity"); showLabel: true; suffix: "%"; from: 0; to: 100; step: 5; decimals: 0; value: root.point.color.a * 100; tip: qsTr("Opacity of this colour point. Transparent points blend smoothly with their neighbours."); onEdited: v => { const c = root.point.color; backend.setFreeformPointColor(root.target, root.selected, Qt.rgba(c.r, c.g, c.b, v / 100), false) } }
    }
    Row {
        spacing: Theme.s2
        ValueField { width: root.fieldWidth; label: "X"; showLabel: true; suffix: "%"; from: -1000; to: 1000; step: 1; decimals: 1; value: root.point.x * 100; tip: qsTr("Horizontal position in the gradient's coordinate space. Points can sit outside the shape."); onEdited: v => backend.setFreeformPointPosition(root.target, root.selected, v / 100, root.point.y) }
        ValueField { width: root.fieldWidth; label: "Y"; showLabel: true; suffix: "%"; from: -1000; to: 1000; step: 1; decimals: 1; value: root.point.y * 100; tip: qsTr("Vertical position in the gradient's coordinate space."); onEdited: v => backend.setFreeformPointPosition(root.target, root.selected, root.point.x, v / 100) }
    }
    Row {
        spacing: Theme.s2
        ToolButton { objectName: "freeformEditCanvas"; text: qsTr("Edit on canvas"); showLabel: true; tip: qsTr("Click inside to add; drag to move; Shift+click connects the selected point; Alt+click or Delete removes."); onClicked: backend.editFreeform(root.target) }
        IconButton { objectName: "freeformAddPoint"; iconName: "plus"; text: qsTr("Add point"); tip: qsTr("Add a colour point at the centre. Click the canvas to choose another position."); enabled: root.points.length < 64; onClicked: backend.addFreeformPoint(root.target, 0.5, 0.5) }
        IconButton { objectName: "freeformRemovePoint"; iconName: "trash-2"; text: qsTr("Remove point"); tip: qsTr("Remove the selected colour point; keep at least one."); enabled: root.points.length > 1; onClicked: backend.removeFreeformPoint(root.target, root.selected) }
    }
}
