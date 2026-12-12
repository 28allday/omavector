import QtQuick
import QtQuick.Controls as C

// Delayed tooltip carrying an optional shortcut: appears after
// 450 ms and reads "Pen Tool  P". The shortcut sits in a dimmer weight so
// the label still reads first.
C.ToolTip {
    id: root
    // A hint can overlap a neighbouring control while appearing or fading.
    // It must never consume the click intended for that control.
    enabled: false
    QtObject { id: inputMask; function contains(position: point): bool { return false } }

    property string shortcut: ""
    // A sentence explaining what the control does, wrapped under the title.
    property string detail: ""
    property int maxWidth: 300

    delay: Theme.tooltipDelay
    padding: 0

    contentItem: Column {
        // Popup's overlay checks its frame before item.enabled. Exclude that
        // frame from hit testing too, using Item's public containment mask.
        onParentChanged: if (parent) parent.containmentMask = inputMask
        Component.onCompleted: if (parent) parent.containmentMask = inputMask
        spacing: Theme.s1
        leftPadding: Theme.s2
        rightPadding: Theme.s2
        topPadding: Theme.s1
        bottomPadding: Theme.s1

        Row {
            spacing: Theme.s2
            visible: root.text !== "" || root.shortcut !== ""
            Text {
                text: root.text
                visible: root.text !== ""
                font.family: Theme.fontFamily
                font.pixelSize: Theme.fsLabel
                color: Theme.textPrimary
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                text: root.shortcut
                visible: root.shortcut !== ""
                font.family: Theme.monoFamily
                font.pixelSize: Theme.fsLabel
                color: Theme.textMuted
                anchors.verticalCenter: parent.verticalCenter
            }
        }
        Text {
            visible: root.detail !== ""
            text: root.detail
            width: Math.min(implicitWidth, root.maxWidth)
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            font.family: Theme.fontFamily
            font.pixelSize: Theme.fsLabel
            color: root.text !== "" ? Theme.textSecondary : Theme.textPrimary
        }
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
