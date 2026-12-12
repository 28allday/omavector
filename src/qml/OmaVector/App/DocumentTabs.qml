pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

Rectangle {
    id: root
    property var shell
    color: Theme.panelBg
    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
    ListView {
        id: tabs
        anchors.fill: parent; anchors.rightMargin: add.width
        orientation: ListView.Horizontal; clip: true
        model: backend.documents
        currentIndex: backend.documents.findIndex(d => d.id === backend.activeDocumentId)
        onCurrentIndexChanged: if (currentIndex >= 0) positionViewAtIndex(currentIndex, ListView.Contain)
        C.ScrollBar.horizontal: C.ScrollBar { height: 3; Accessible.name: qsTr("Scroll documents") }
        delegate: Rectangle {
            id: tab
            required property var modelData
            required property int index
            objectName: "documentTab-" + modelData.id
            width: Math.min(230, Math.max(130, label.implicitWidth + 62)); height: tabs.height
            color: modelData.active ? Theme.windowBg : (hover.containsMouse ? Theme.panelRaised : Theme.panelBg)
            Rectangle { visible: tab.modelData.active; anchors.top: parent.top; width: parent.width; height: Theme.activeUnderline; color: Theme.accent }
            Text {
                id: label
                anchors.left: parent.left; anchors.leftMargin: Theme.s3; anchors.right: close.left; anchors.rightMargin: Theme.s2; anchors.verticalCenter: parent.verticalCenter
                text: (tab.modelData.external ? "! " : "") + tab.modelData.title + (tab.modelData.dirty ? "*" : ""); elide: Text.ElideMiddle
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: tab.modelData.active ? Theme.textPrimary : Theme.textSecondary
            }
            MouseArea {
                id: hover
                anchors.fill: parent; anchors.rightMargin: close.width + Theme.s2
                hoverEnabled: true; acceptedButtons: Qt.LeftButton | Qt.MiddleButton | Qt.RightButton
                property real startX: 0
                property real startY: 0
                onPressed: mouse => { startX = mouse.x; startY = mouse.y }
                onReleased: mouse => {
                    if (root.shell.documentBusy) return
                    const globalPoint = mapToGlobal(mouse.x, mouse.y)
                    const windowPoint = root.shell.contentItem.mapFromGlobal(globalPoint.x, globalPoint.y)
                    if (mouse.button === Qt.LeftButton && backend.windowManagementEnabled && (Math.abs(mouse.y - startY) > 40 || windowPoint.x < 0 || windowPoint.x > root.shell.width || windowPoint.y < 0 || windowPoint.y > root.shell.height)) { backend.moveDocumentAt(tab.modelData.id, globalPoint); return }
                    if (mouse.button === Qt.MiddleButton) root.shell.closeDocument(tab.modelData.id)
                    else if (mouse.button === Qt.RightButton) menu.popup()
                    else if (Math.abs(mouse.x - startX) > 35) backend.moveDocument(tab.modelData.id, Math.max(0, Math.min(backend.documents.length - 1, tab.index + Math.round((mouse.x - startX) / tab.width))))
                    else root.shell.activateDocument(tab.modelData.id)
                }
                C.ToolTip.visible: containsMouse && !pressed
                C.ToolTip.delay: 700
                C.ToolTip.text: (tab.modelData.path || tab.modelData.title) + (tab.modelData.external ? qsTr("\nChanged on disk · File → Files & Linked Resources") : "")
            }
            IconButton { tip: qsTr("Close this document; you are asked about unsaved changes."); id: close; anchors.right: parent.right; anchors.rightMargin: Theme.s2; anchors.verticalCenter: parent.verticalCenter; implicitWidth: 18; implicitHeight: 18; iconName: "x"; text: qsTr("Close document"); enabled: !root.shell.documentBusy; onClicked: root.shell.closeDocument(tab.modelData.id) }
            C.Menu {
                id: menu
                C.MenuItem { text: qsTr("Move tab left"); enabled: tab.index > 0; onTriggered: backend.moveDocument(tab.modelData.id, tab.index - 1) }
                C.MenuItem { text: qsTr("Move tab right"); enabled: tab.index < backend.documents.length - 1; onTriggered: backend.moveDocument(tab.modelData.id, tab.index + 1) }
                C.MenuItem { objectName: "tabNewWindow-" + tab.modelData.id; text: qsTr("Move to new window"); enabled: backend.windowManagementEnabled && !root.shell.documentBusy; onTriggered: backend.moveDocumentToWindow(tab.modelData.id, "") }
                C.Menu {
                    id: destinations
                    objectName: "tabDestinations-" + tab.modelData.id
                    title: qsTr("Move to window")
                    enabled: backend.otherWindows.length > 0 && !root.shell.documentBusy
                    Instantiator {
                        model: backend.otherWindows
                        delegate: C.MenuItem {
                            required property var modelData
                            objectName: "tabMoveWindow-" + modelData.id
                            text: modelData.title
                            onTriggered: backend.moveDocumentToWindow(tab.modelData.id, modelData.id)
                        }
                        onObjectAdded: (index, object) => destinations.insertItem(index, object)
                        onObjectRemoved: (index, object) => destinations.removeItem(object)
                    }
                }
                C.MenuItem { text: qsTr("Close document"); onTriggered: root.shell.closeDocument(tab.modelData.id) }
            }
        }
    }
    IconButton { tip: qsTr("Start another document in a new tab."); id: add; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; iconName: "plus"; text: qsTr("New document"); shortcut: "Ctrl+N"; enabled: !root.shell.documentBusy; onClicked: root.shell.newDialog.open() }
}
