import QtQuick
import OmaVector.Ui

// Collapsible panel section: chevron + uppercase title, then the content.
Column {
    id: root
    property string title: ""
    property bool expanded: true
    property alias trailing: trailingSlot.data
    default property alias content: body.data
    width: parent ? parent.width : 300
    spacing: 0
    Rectangle {
        width: parent.width; height: Theme.hDockHeader
        color: Theme.panelBg
        Row {
            anchors.left: parent.left
            anchors.leftMargin: Theme.s2
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s1
            Icon { anchors.verticalCenter: parent.verticalCenter; name: root.expanded ? "chevron-down" : "chevron-right"; size: 14; color: Theme.textMuted }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: root.title.toUpperCase()
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Theme.wHeading; font.letterSpacing: 0.6
                color: Theme.textSecondary
            }
        }
        Item { id: trailingSlot; anchors.right: parent.right; anchors.rightMargin: Theme.s2; anchors.verticalCenter: parent.verticalCenter; width: childrenRect.width; height: parent.height }
        TapHandler { onTapped: root.expanded = !root.expanded }
        HoverHandler { id: headHover }
        Tooltip { visible: headHover.hovered; detail: qsTr("Click to collapse or expand this section.") }
        Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
    }
    Column {
        id: body
        width: parent.width
        visible: root.expanded
        spacing: Theme.s1
        topPadding: Theme.s2
        bottomPadding: Theme.s2
        leftPadding: Theme.s2
        rightPadding: Theme.s2
    }
}
