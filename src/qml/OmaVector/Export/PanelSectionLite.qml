import QtQuick
import OmaVector.Ui

// Uppercase heading + content, for the export settings column.
Column {
    id: root
    property string title: ""
    default property alias content: body.data
    width: parent ? parent.width : 300
    spacing: 0
    Rectangle {
        width: parent.width; height: Theme.hDockHeader
        color: Theme.panelBg
        Text { anchors.left: parent.left; anchors.leftMargin: Theme.s3; anchors.verticalCenter: parent.verticalCenter; text: root.title.toUpperCase(); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Theme.wHeading; font.letterSpacing: 0.6; color: Theme.textSecondary }
        Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
    }
    Column { id: body; width: parent.width; spacing: Theme.s2; padding: Theme.s3 }
}
