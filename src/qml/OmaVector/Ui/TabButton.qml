import QtQuick
import QtQuick.Controls as C

// Panel tab: uppercase label, cyan text plus a 2 px underline when active.
// Used for both the panel tab strips (LAYERS / APPEARANCE / HISTORY) and
// the workspace bar, which differ only in type size.
C.AbstractButton {
    id: root

    property bool uppercase: true
    property string tip: ""   // what the tab holds, in the tooltip
    property int fontSize: Theme.fsControl
    // Optional trailing count, as on a layer row.
    property string badge: ""

    implicitWidth: label.implicitWidth + Theme.s3 * 2
                   + (badge ? count.implicitWidth + Theme.s2 : 0)
    implicitHeight: Theme.hTab
    hoverEnabled: true
    // Tab reaches it; a click never takes focus — the keyboard belongs to the
    // editing shortcuts (V, P, Space) and must survive a toolbar click.
    focusPolicy: Qt.TabFocus
    checkable: true
    opacity: enabled ? 1.0 : Theme.disabledOpacity

    Accessible.role: Accessible.PageTab
    Accessible.onPressAction: root.click()
    Accessible.onToggleAction: root.click()
    Accessible.name: text

    background: Rectangle {
        color: root.hovered && !root.checked
               ? Theme.hovered(Theme.panelBg) : "transparent"

        // The active marker. Sits flush to the bottom edge of the strip so a
        // row of tabs reads as one ruled line with one lit segment.
        Rectangle {
            anchors.bottom: parent.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            height: Theme.activeUnderline
            color: Theme.accent
            visible: root.checked
        }

        Rectangle {
            anchors.fill: parent
            color: "transparent"
            border.width: root.visualFocus ? Theme.focusRing : 0
            border.color: Theme.accent
        }
    }

    contentItem: Row {
        spacing: Theme.s2
        anchors.centerIn: parent

        Text {
            id: label
            text: root.uppercase ? root.text.toUpperCase() : root.text
            font.family: Theme.fontFamily
            font.pixelSize: root.fontSize
            font.weight: root.checked ? Theme.wHeading : Theme.wNormal
            font.letterSpacing: root.uppercase ? 0.4 : 0
            color: root.checked ? Theme.accent
                 : root.hovered ? Theme.textPrimary : Theme.textSecondary
            anchors.verticalCenter: parent.verticalCenter

            Behavior on color {
                ColorAnimation { duration: Theme.dFast; easing.type: Theme.easing }
            }
        }

        Text {
            id: count
            text: root.badge
            visible: root.badge !== ""
            font.family: Theme.fontFamily
            font.pixelSize: Theme.fsLabel
            color: Theme.textMuted
            anchors.verticalCenter: parent.verticalCenter
        }
    }

    Tooltip {
        text: root.text
        detail: root.tip
        visible: root.hovered && !root.down && root.tip !== ""
    }
}
