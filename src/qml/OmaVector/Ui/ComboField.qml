pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls as C

// Dropdown. Styled rather than themed, because the Material combo brings its
// own ripple, elevation and radius that all fight this design.
C.ComboBox {
    id: root

    // Optional leading caption rendered inside the control, for the dense
    // settings rows where a separate label column would waste width.
    property string caption: ""
    property string tip: ""   // what the choice does, in the tooltip
    // Mouse-opened choices need the same arrow/Enter navigation as Tab focus.
    focusPolicy: Qt.StrongFocus
    // A choice made from the open list hands the keyboard back to the canvas
    // once the list has closed; arrow keys on the closed field keep it here.
    property bool pickedFromList: false
    onActivated: if (popup.visible) pickedFromList = true

    implicitWidth: 140
    implicitHeight: Theme.hControl
    font.family: Theme.fontFamily
    font.pixelSize: Theme.fsControl
    opacity: enabled ? 1.0 : Theme.disabledOpacity

    Accessible.role: Accessible.ComboBox
    Accessible.onPressAction: { root.forceActiveFocus(); root.popup.open() }
    Accessible.name: caption || tip
    Accessible.description: caption ? tip : ""

    background: Rectangle {
        color: root.pressed ? Theme.pressedOn(Theme.controlBg)
             : root.hovered ? Theme.hovered(Theme.controlBg) : Theme.controlBg
        radius: Theme.rControl
        border.width: root.visualFocus ? Theme.focusRing : Theme.hairline
        border.color: root.visualFocus ? Theme.accent : Theme.border

        Behavior on color {
            ColorAnimation { duration: Theme.dFast; easing.type: Theme.easing }
        }
    }

    contentItem: Row {
        id: labelRow
        leftPadding: Theme.s2
        spacing: Theme.s2

        Text {
            id: captionLabel
            text: root.caption
            visible: root.caption !== ""
            font.family: Theme.fontFamily
            font.pixelSize: Theme.fsLabel
            color: Theme.textMuted
            anchors.verticalCenter: parent.verticalCenter
        }

        Text {
            text: root.displayText
            font: root.font
            color: Theme.textPrimary
            elide: Text.ElideRight
            anchors.verticalCenter: parent.verticalCenter
            width: Math.max(0, root.width - root.indicator.width - Theme.s2 * 3
                   - (captionLabel.visible ? captionLabel.implicitWidth + labelRow.spacing : 0))
        }
    }

    indicator: Icon {
        name: "chevron-down"
        size: Theme.szIcon
        color: Theme.textMuted
        x: root.width - width - Theme.s2
        y: root.topPadding + (root.availableHeight - height) / 2
    }

    delegate: C.ItemDelegate {
        id: option
        required property int index
        required property var modelData

        Accessible.name: String(option.modelData)
        Accessible.onPressAction: option.click()
        width: root.width
        height: Theme.hRow + Theme.s1 * 2
        highlighted: root.highlightedIndex === index

        contentItem: Text {
            text: option.modelData
            font.family: Theme.fontFamily
            font.pixelSize: Theme.fsControl
            color: option.highlighted ? Theme.textPrimary : Theme.textSecondary
            verticalAlignment: Text.AlignVCenter
            elide: Text.ElideRight
        }

        background: Rectangle {
            color: option.highlighted ? Theme.controlBg : "transparent"
        }
    }

    popup: C.Popup {
        y: root.height
        width: root.width
        implicitHeight: Math.min(contentItem.implicitHeight + Theme.s1 * 2, 320)
        padding: Theme.s1
        onClosed: {
            if (!root.pickedFromList) return
            root.pickedFromList = false
            const w = root.Window.window
            if (w && typeof w.returnCanvasFocus === "function") w.returnCanvasFocus(root)
        }

        contentItem: ListView {
            clip: true
            implicitHeight: contentHeight
            model: root.popup.visible ? root.delegateModel : null
            currentIndex: root.highlightedIndex
            boundsBehavior: Flickable.StopAtBounds
            C.ScrollIndicator.vertical: C.ScrollIndicator {}
        }

        background: Rectangle {
            color: Theme.panelRaised
            radius: Theme.rMenu
            border.width: Theme.hairline
            border.color: Theme.border
        }

        enter: Transition {
            NumberAnimation {
                property: "opacity"; from: 0; to: 1
                duration: Theme.dFast; easing.type: Theme.easing
            }
        }
        exit: Transition {
            NumberAnimation {
                property: "opacity"; from: 1; to: 0
                duration: Theme.dFast; easing.type: Theme.easing
            }
        }
    }

    Tooltip {
        text: root.caption
        detail: root.tip
        visible: root.hovered && !root.popup.visible && root.tip !== ""
    }
}
