import QtQuick
import QtQuick.Controls.Basic
import OmaVector.Ui

// Dropdown menu in the Oma chrome; entries are SMenuItems (declared items
// do not pick up a Menu's delegate, so the delegate here only styles
// submenu titles).
Menu {
    id: m
    delegate: SMenuItem {}
    background: Rectangle {
        implicitWidth: 236
        color: Theme.panelRaised
        border.width: Theme.hairline
        border.color: Theme.border
        radius: Theme.rMenu
    }
    enter: Transition {
        NumberAnimation { property: "opacity"; from: 0; to: 1; duration: Theme.dFast; easing.type: Theme.easing }
    }
}
