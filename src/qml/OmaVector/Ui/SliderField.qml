import QtQuick
import QtQuick.Controls as C
import OmaVector.Controls 1.0

// Label + track + numeric readout, as used for Opacity and the colour
// controls. The readout is a real ValueField, so a value can always be typed
// exactly rather than hunted for with the handle.
Item {
    id: root

    property string label: ""
    property string tip: ""   // what the value does, in the tooltip
    property alias value: numeric.value
    property real from: 0
    property real to: 100
    property real stepSize: 0
    property int decimals: 1
    property string suffix: ""
    property int labelWidth: 84
    // Where the fill starts. Bipolar controls (a −1..1 offset) fill out
    // from the centre instead of from the left.
    property real origin: from

    signal edited(real value)
    // Emitted once at the end of a drag, for callers that must not commit an
    // undo step per pixel.
    signal editingFinished(real value)

    NumericValue { id: numeric }
    function edit(v) {
        // Retain external bindings while exposing a live value to the readout
        // and to dialogs that keep their settings locally until Apply.
        if (!Number.isFinite(v)) return
        const clamped = Math.max(from, Math.min(to, v))
        numeric.setValue(clamped)
        edited(clamped)
    }

    implicitHeight: Theme.hControl
    implicitWidth: labelWidth + 160 + Theme.s2 * 2
    opacity: enabled ? 1.0 : Theme.disabledOpacity

    Text {
        id: caption
        text: root.label
        visible: root.label !== ""
        width: root.labelWidth
        anchors.left: parent.left
        anchors.verticalCenter: parent.verticalCenter
        font.family: Theme.fontFamily
        font.pixelSize: Theme.fsLabel
        color: Theme.textSecondary
        elide: Text.ElideRight
    }

    C.Slider {
        id: slider
        objectName: "slider"
        anchors.left: root.label !== "" ? caption.right : parent.left
        anchors.leftMargin: root.label !== "" ? Theme.s2 : 0
        anchors.right: readout.left
        anchors.rightMargin: Theme.s2
        anchors.verticalCenter: parent.verticalCenter
        height: parent.height

        from: root.from
        to: root.to
        value: root.value
        stepSize: root.stepSize

        onMoved: root.edit(value)
        onPressedChanged: if (!pressed) root.editingFinished(value)

        // Qt's slider handles arrow steps. Endpoint keys should use the same
        // binding-preserving edit/commit path, once per changed value.
        Keys.onPressed: event => {
            if (event.key !== Qt.Key_Home && event.key !== Qt.Key_End) {
                event.accepted = false
                return
            }
            const endpoint = event.key === Qt.Key_Home ? from : to
            if (value !== endpoint) { root.edit(endpoint); root.editingFinished(endpoint) }
            event.accepted = true
        }

        Accessible.role: Accessible.Slider
        Accessible.name: root.label || root.tip
        Accessible.description: root.label ? root.tip : ""

        background: Rectangle {
            x: slider.leftPadding
            y: slider.topPadding + slider.availableHeight / 2 - height / 2
            width: slider.availableWidth
            height: 3
            radius: 1
            color: Theme.controlBg

            // Fill runs from `origin` to the handle, so a bipolar control
            // reads its direction from the centre outwards.
            Rectangle {
                readonly property real originPos:
                    (root.origin - slider.from) / (slider.to - slider.from)
                x: Math.min(originPos, slider.visualPosition) * parent.width
                width: Math.abs(slider.visualPosition - originPos) * parent.width
                height: parent.height
                radius: parent.radius
                color: Theme.accent
            }
        }

        handle: Rectangle {
            x: slider.leftPadding + slider.visualPosition
               * (slider.availableWidth - width)
            y: slider.topPadding + slider.availableHeight / 2 - height / 2
            width: 10
            height: 10
            radius: 5
            color: slider.pressed ? Theme.accentPressed : Theme.textPrimary
            border.width: slider.visualFocus ? Theme.focusRing : 0
            border.color: Theme.accent

            Behavior on color {
                ColorAnimation { duration: Theme.dFast; easing.type: Theme.easing }
            }
        }
    }

    ValueField {
        id: readout
        objectName: "readout"
        // The parent already dims the whole slider when disabled.
        opacity: 1
        tip: root.tip
        anchors.right: parent.right
        anchors.verticalCenter: parent.verticalCenter
        width: 64
        label: root.label
        value: root.value
        from: root.from
        to: root.to
        decimals: root.decimals
        suffix: root.suffix
        step: root.stepSize > 0 ? root.stepSize : (root.to - root.from) / 200
        onEdited: v => root.edit(v)
        onEditingFinished: v => root.editingFinished(v)
    }

    HoverHandler { id: tipHover }
    Tooltip {
        text: root.label
        detail: root.tip
        visible: tipHover.hovered && root.tip !== ""
    }
}
