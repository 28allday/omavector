pragma ComponentBehavior: Bound
import QtQuick
import OmaVector.Ui
import OmaVector.Canvas

// The gradient bar for the fill or stroke: stops as markers under a live
// preview. Click a marker to select it (the colour controls then edit that
// stop), drag it to move, double-click the bar to add one, the bin removes
// it. Angle, spread and reverse alongside. Every change is one undo step.
Column {
    id: root
    property string target: "fill"      // fill | stroke | extra:N
    property int rev: 0
    Connections { target: backend; function onAppearanceChanged() { root.rev++ } function onSelectionChanged() { root.rev++ } }
    readonly property var info: (root.rev, backend.paintInfo(root.target))
    readonly property var stops: info.stops
    readonly property string kind: info.kind
    readonly property int selected: Math.max(0, Math.min(root.info.selectedStop || 0, stops.length - 1))
    width: parent ? parent.width : 300
    spacing: Theme.s1

    Item {
        width: parent.width; height: 34
        Rectangle {
            id: bar
            width: parent.width; height: 16; radius: Theme.rControl
            color: Theme.controlBg; border.width: Theme.hairline; border.color: Theme.border
            clip: true
            GradientPreview { workingSpace: backend.colorProfile; anchors.fill: parent; anchors.margins: 1; stops: root.info.previewStops || root.stops; radius: Math.max(0, Theme.rControl - 1) }
            TapHandler { onDoubleTapped: e => backend.addStop(root.target, e.position.x / bar.width) }
            HoverHandler { id: barHover }
            Tooltip { visible: barHover.hovered; detail: qsTr("Double-click the bar to add a stop; click a marker to edit its colour, drag it to move it.") }
        }
        Repeater {
            model: root.stops.length
            Item {
                id: marker
                required property int index
                readonly property var stop: root.stops[index]
                Accessible.role: Accessible.RadioButton
                Accessible.name: qsTr("Gradient stop %1 (%2%)").arg(index + 1).arg(Math.round(stop.offset * 100))
                Accessible.checked: index === root.selected
                Accessible.onPressAction: backend.selectedStop = index
                Accessible.onToggleAction: backend.selectedStop = index
                property real dragX: -1
                x: (dragX >= 0 ? dragX : stop.offset * bar.width) - 6
                y: 16; width: 12; height: 18
                // A diamond point on top of a colour chip.
                Rectangle { x: 2; y: 1; width: 8; height: 8; rotation: 45; color: Qt.rgba(marker.stop.color.r, marker.stop.color.g, marker.stop.color.b, 1); border.width: 1; border.color: marker.index === root.selected ? Theme.accent : "#FFFFFF" }
                Rectangle { x: 0; y: 6; width: 12; height: 12; radius: 2; color: Qt.rgba(marker.stop.color.r, marker.stop.color.g, marker.stop.color.b, 1); border.width: marker.index === root.selected ? 2 : 1; border.color: marker.index === root.selected ? Theme.accent : "#FFFFFF" }
                MouseArea {
                    anchors.fill: parent
                    cursorShape: Qt.SizeHorCursor
                    onPressed: backend.selectedStop = marker.index
                    onPositionChanged: e => { if (pressed) marker.dragX = Math.max(0, Math.min(bar.width, marker.x + 6 + e.x - 6)) }
                    onReleased: { if (marker.dragX >= 0) { const off = marker.dragX / bar.width; marker.dragX = -1; backend.setStopOffset(root.target, marker.index, off) } }
                }
            }
        }
    }
    Row {
        width: parent.width
        spacing: Theme.s2
        ValueField { tip: qsTr("Direction of a linear gradient in degrees.");
            anchors.verticalCenter: parent.verticalCenter
            width: 92; visible: root.kind === "linear"
            label: qsTr("Angle")
            value: root.info.angle
            from: 0; to: 360; step: 15; decimals: 0; suffix: "°"
            onEdited: v => backend.setGradientAngle(root.target, v)
        }
        ValueField { tip: qsTr("Where the selected stop sits along the gradient.");
            anchors.verticalCenter: parent.verticalCenter
            width: 92
            value: Math.round((root.stops[root.selected] ? root.stops[root.selected].offset : 0) * 100)
            from: 0; to: 100; step: 5; decimals: 0; suffix: "%"
            onEdited: v => backend.setStopOffset(root.target, root.selected, v / 100)
        }
        ValueField { tip: qsTr("Opacity of the selected stop; the gradient fades between stops.");
            anchors.verticalCenter: parent.verticalCenter
            width: 92
            value: Math.round((root.stops[root.selected] ? root.stops[root.selected].color.a : 1) * 100)
            from: 0; to: 100; step: 5; decimals: 0; suffix: "% α"
            onEdited: v => { const c = root.stops[root.selected].color; backend.setStopColor(root.target, root.selected, Qt.rgba(c.r, c.g, c.b, v / 100), false) }
        }
        IconButton { tip: qsTr("Swap the order of the stops end for end."); anchors.verticalCenter: parent.verticalCenter; iconName: "flip-horizontal"; text: qsTr("Reverse gradient"); onClicked: backend.reverseGradient(root.target) }
        IconButton { tip: qsTr("Remove the selected stop; a gradient keeps at least two."); anchors.verticalCenter: parent.verticalCenter; iconName: "trash-2"; text: qsTr("Delete stop"); enabled: root.stops.length > 2; onClicked: backend.removeStop(root.target, root.selected) }
        ComboField { tip: qsTr("What happens past the last stop: hold the end colour, mirror the gradient, or repeat it.");
            anchors.verticalCenter: parent.verticalCenter
            width: 84
            model: [qsTr("Pad"), qsTr("Reflect"), qsTr("Repeat")]
            currentIndex: root.info.spread
            onActivated: i => backend.setGradientSpread(root.target, i)
        }
    }
}
