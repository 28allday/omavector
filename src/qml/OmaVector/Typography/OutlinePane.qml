import QtQuick
import OmaVector.Ui
import OmaVector.Canvas

// The outline pane: the selected text's glyph outlines,
// fitted large, anchors marked, baselines and size shown. Convert the text
// to outlines from here when it is time to edit the letterforms.
Rectangle {
    id: root
    property var workspace: null
    color: Theme.panelBg
    Rectangle { anchors.left: parent.left; width: Theme.hairline; height: parent.height; color: Theme.border }

    Column {
        anchors.fill: parent
        anchors.leftMargin: Theme.hairline
        spacing: 0
        Rectangle {
            width: parent.width; height: Theme.hContextBar
            color: Theme.panelBg
            Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
            Row {
                anchors.left: parent.left; anchors.leftMargin: Theme.s3
                anchors.verticalCenter: parent.verticalCenter
                spacing: Theme.s2
                Icon { anchors.verticalCenter: parent.verticalCenter; name: "scan-line"; size: Theme.szIcon; color: Theme.accent }
                Text { anchors.verticalCenter: parent.verticalCenter; width: Math.max(40, root.width - 210); elide: Text.ElideRight; text: backend.selectionIsText ? (backend.selectionText.length > 18 ? backend.selectionText.substring(0, 18) + "…" : backend.selectionText) : qsTr("Outline"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                Text { visible: false; anchors.verticalCenter: parent.verticalCenter; text: qsTr("/ Outline"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            }
            Row {
                anchors.right: parent.right; anchors.rightMargin: Theme.s2
                anchors.verticalCenter: parent.verticalCenter
                spacing: Theme.s1
                Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("%1%").arg(Math.round(preview.zoom * 100)); font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                IconButton { objectName: "closeOutlinePane"; text: qsTr("Close outline pane"); tip: qsTr("Hide the pane that shows the letterforms as paths."); iconName: "x"; onClicked: root.workspace.outlineVisible = false }
                IconButton { tip: qsTr("Show the anchors and handles of the letterforms."); iconName: "circle-dot"; text: qsTr("Show anchors"); checked: preview.showNodes; onClicked: preview.showNodes = !preview.showNodes }
            }
        }
        TextOutlinePreview {
            id: preview
            objectName: "outlinePreview"
            width: parent.width
            height: parent.height - Theme.hContextBar - footer.height
            controller: backend
            background: Theme.rulerBg
            gridColor: Theme.gridLine
            accentColor: Theme.accent
            inkColor: Theme.textPrimary
            labelColor: Theme.textSecondary
            fontFamily: Theme.fontFamily
        }
        Rectangle {
            id: footer
            width: parent.width; height: Theme.hContextBar
            color: Theme.panelBg
            Rectangle { anchors.top: parent.top; width: parent.width; height: Theme.hairline; color: Theme.border }
            Row {
                anchors.left: parent.left; anchors.leftMargin: Theme.s3
                anchors.verticalCenter: parent.verticalCenter
                spacing: Theme.s2
                Text { anchors.verticalCenter: parent.verticalCenter; visible: root.width >= 400; text: backend.selectionIsText ? qsTr("%1 anchors in the outline").arg(preview.anchorCount) : qsTr("Nothing selected"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            }
            ToolButton { tip: qsTr("Convert the text to paths; the letters stop being editable text."); anchors.right: parent.right; anchors.rightMargin: Theme.s2; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Create Outlines"); showLabel: true; shortcut: "Shift+Ctrl+O"; enabled: backend.selectionIsText; onClicked: backend.convertToPath() }
        }
    }
}
