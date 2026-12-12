import QtQuick
import QtQuick.Controls as C

// Icon-only button. Because it carries no visible label it MUST be given a
// `text` — that is what the tooltip shows and what a screen reader announces.
C.AbstractButton {
    id: root

    // `text` is the accessible name and tooltip title; `shortcut` is appended
    // to the tooltip ("Pen Tool  P").
    property string iconName: ""
    property string shortcut: ""
    // One sentence on what the button does, shown under the title in the tooltip.
    property string tip: ""
    property color iconColor: checked ? Theme.accent : Theme.textSecondary
    // Flat buttons carry no chrome until hovered — used in dense toolbars
    // where a grid of filled boxes would read as noise.
    property bool flat: true

    implicitWidth: Theme.szIconHit
    implicitHeight: Theme.szIconHit
    hoverEnabled: true
    // Tab reaches it; a click never takes focus — the keyboard belongs to the
    // editing shortcuts (V, P, Space) and must survive a toolbar click.
    focusPolicy: Qt.TabFocus
    onPressed: Theme.commitPendingEdit(root)
    opacity: enabled ? 1.0 : Theme.disabledOpacity

    Accessible.role: Accessible.Button
    Accessible.onPressAction: { Theme.commitPendingEdit(root); root.click() }
    Accessible.onToggleAction: root.click()
    Accessible.name: text
    Accessible.description: shortcut ? qsTr("Shortcut: %1").arg(shortcut) : ""

    background: Rectangle {
        radius: Theme.rControl
        color: {
            if (root.checked)
                return root.down ? Theme.pressedOn(Theme.controlBg) : Theme.controlBg
            if (root.down)
                return Theme.pressedOn(Theme.controlBg)
            if (root.hovered)
                return Theme.hovered(Theme.panelRaised)
            return root.flat ? "transparent" : Theme.controlBg
        }
        border.width: root.visualFocus ? Theme.focusRing : 0
        border.color: Theme.accent

        Behavior on color {
            ColorAnimation { duration: Theme.dFast; easing.type: Theme.easing }
        }
    }

    // AbstractButton stretches contentItem to fill, so the glyph is centred
    // inside a filling wrapper rather than being the contentItem itself.
    contentItem: Item {
        Icon {
            anchors.centerIn: parent
            name: root.iconName
            size: Theme.szIcon
            color: root.iconColor
        }
    }

    Tooltip {
        text: root.text
        shortcut: root.shortcut
        detail: root.tip
        visible: root.hovered && !root.down && (root.text !== "" || root.tip !== "")
    }
}
