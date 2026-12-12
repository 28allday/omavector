import QtQuick
import QtQuick.Controls.Basic
import OmaVector.Ui

// Menu entry: label left, shortcut right in muted tabular type, a check
// glyph for checkable entries, a chevron for submenu titles.
MenuItem {
    id: mi
    property string shortcut: ""
    // An optional sentence shown after a pause over the entry.
    property string help: ""
    implicitHeight: Theme.hRow + Theme.s1
    padding: 0
    contentItem: Item {
        Text {
            anchors.left: parent.left
            anchors.leftMargin: Theme.s3 + (mi.checkable ? Theme.szIcon : 0)
            anchors.right: hint.left
            anchors.rightMargin: Theme.s2
            anchors.verticalCenter: parent.verticalCenter
            text: mi.text
            textFormat: Text.PlainText
            font.family: Theme.fontFamily
            font.pixelSize: Theme.fsControl
            color: !mi.enabled ? Theme.textMuted
                 : mi.highlighted ? Theme.textPrimary : Theme.textSecondary
            elide: Text.ElideRight
        }
        Text {
            id: hint
            anchors.right: parent.right
            anchors.rightMargin: mi.subMenu ? Theme.s2 + Theme.szIcon : Theme.s3
            anchors.verticalCenter: parent.verticalCenter
            text: mi.shortcut
            font.family: Theme.monoFamily
            font.pixelSize: Theme.fsLabel
            color: Theme.textMuted
        }
        Icon {
            visible: mi.checkable && mi.checked
            anchors.left: parent.left
            anchors.leftMargin: Theme.s2
            anchors.verticalCenter: parent.verticalCenter
            name: "check"; color: Theme.accent
        }
        Icon {
            visible: mi.subMenu !== null
            anchors.right: parent.right
            anchors.rightMargin: Theme.s1
            anchors.verticalCenter: parent.verticalCenter
            name: "chevron-right"; color: Theme.textMuted
        }
    }
    Tooltip { visible: mi.help !== "" && mi.hovered; detail: mi.help }
    indicator: null
    arrow: null
    background: Rectangle {
        anchors.fill: parent
        anchors.leftMargin: Theme.s1; anchors.rightMargin: Theme.s1
        radius: Theme.rControl
        color: mi.highlighted ? Theme.controlBg : "transparent"
    }
}
