pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import OmaVector.App

// The object hierarchy: layers, groups and objects, front-most
// first; visibility, lock, selection, active layer, inline rename, drag
// to reorder or re-parent (a layer dropped into a layer becomes its
// sublayer), search.
Item {
    id: root
    property var shell: null

    Column {
        anchors.fill: parent
        spacing: 0
        Rectangle {
            width: parent.width; height: Theme.hControl + Theme.s2 * 2
            color: Theme.panelBg
            SearchField { objectName: "layersSearch"; tip: qsTr("Filter the object tree by name.");
                anchors.fill: parent; anchors.margins: Theme.s2
                placeholder: qsTr("Search objects")
                onAccepted: t => objects.setFilter(t)
                onCleared: objects.setFilter("")
            }
        }
        ListView {
            id: list; objectName: "layersList"
            width: parent.width
            height: parent.height - Theme.hControl - Theme.s2 * 2 - footer.height
            clip: true
            model: objects
            // Rows are made when they scroll in, never ahead of time: a row still being made
            // when the document changes is cancelled against a list that has already shrunk.
            cacheBuffer: 0
            boundsBehavior: Flickable.StopAtBounds
            C.ScrollBar.vertical: ScrollBar {}
            // A selection made on the canvas opens the groups above it and scrolls its row into view;
            // one made here, with the pointer over the list, leaves the list where it is.
            HoverHandler { id: listHover }
            function showSelection() {
                if (listHover.hovered || dragId !== "" || backend.selectedCount === 0) return
                objects.revealSelection()
                const row = objects.rowOf(backend.selectedIds[0])
                if (row >= 0) positionViewAtIndex(row, ListView.Contain)
            }
            Connections { target: backend; function onSelectionChanged() { Qt.callLater(list.showSelection) } }
            property string dragId: ""
            property int dropRow: -1
            property string dropWhere: ""
            delegate: ObjectTreeRow {
                width: list.width
                list: list
                shell: root.shell
            }
            // A right-clicked row is selected first, unless it already is.
            function openRowMenu(row, x, y) {
                if (row.clipRow !== "") return
                const id = row.id, isLayer = row.isLayer, at = list.mapFromItem(row, x, y)
                rowMenu.rowId = id; rowMenu.rowIndex = row.index; rowMenu.isLayer = isLayer; rowMenu.locked = row.locked; rowMenu.shown = row.shown
                if (root.shell && root.shell.textEditor) root.shell.textEditor.commit()
                if (!row.selected) { if (isLayer) backend.activeLayerId = id; backend.select(id, false) }
                rowMenu.popup(at.x, at.y)
            }
            ContextMenu {
                id: rowMenu
                objectName: "layerRowMenu"
                gutter: false
                parent: list
                property string rowId: ""
                property int rowIndex: -1
                property bool isLayer: false
                property bool locked: false
                property bool shown: true
                MenuAction { text: qsTr("Rename"); onTriggered: { for (let i = 0; i < list.count; ++i) { const it = list.itemAtIndex(i); if (it && it.id === rowMenu.rowId) { it.startRename(); break } } } }
                MenuAction { text: qsTr("Duplicate"); enabled: !rowMenu.isLayer && backend.selectedCount > 0; onTriggered: backend.duplicateSelection() }
                MenuAction { text: qsTr("Delete"); shortcut: rowMenu.isLayer ? "" : "Del"; onTriggered: { if (rowMenu.isLayer) backend.deleteLayer(rowMenu.rowId); else backend.deleteSelection() } }
                MenuSep {}
                MenuAction { text: rowMenu.locked ? qsTr("Unlock") : qsTr("Lock"); onTriggered: backend.setNodeLocked(rowMenu.rowId, !rowMenu.locked) }
                MenuAction { text: rowMenu.shown ? qsTr("Hide") : qsTr("Show"); onTriggered: backend.setNodeVisible(rowMenu.rowId, !rowMenu.shown) }
                MenuSep {}
                MenuAction { text: qsTr("Group"); shortcut: "Ctrl+G"; enabled: !rowMenu.isLayer && backend.selectedCount > 0; onTriggered: backend.groupSelection() }
                MenuAction { text: qsTr("Ungroup"); shortcut: "Shift+Ctrl+G"; enabled: backend.selectionIsGroup; onTriggered: backend.ungroupSelection() }
                ContextMenu {
                    title: qsTr("Arrange"); gutter: false
                    enabled: !rowMenu.isLayer
                    MenuAction { text: qsTr("Bring to Front"); shortcut: "Shift+Ctrl+]"; onTriggered: backend.arrange("front") }
                    MenuAction { text: qsTr("Bring Forward"); shortcut: "Ctrl+]"; onTriggered: backend.arrange("forward") }
                    MenuAction { text: qsTr("Send Backward"); shortcut: "Ctrl+["; onTriggered: backend.arrange("backward") }
                    MenuAction { text: qsTr("Send to Back"); shortcut: "Shift+Ctrl+["; onTriggered: backend.arrange("back") }
                }
            }
            Rectangle {
                visible: list.dropRow >= 0 && list.dropWhere !== "into"
                x: 0; width: list.width; height: 2; color: Theme.accent
                y: { const it = list.itemAtIndex(list.dropRow); return it ? it.y - list.contentY + (list.dropWhere === "after" ? it.height : 0) - 1 : -10 }
            }
            EmptyState {
                anchors.fill: parent
                visible: objects.count === 0
                iconName: "layers"; title: qsTr("No objects")
                description: qsTr("Draw with the Rectangle, Ellipse, Line, Pen or Type tool.")
            }
        }
        Rectangle {
            id: footer
            width: parent.width; height: Theme.hDockHeader
            color: Theme.panelBg
            Rectangle { width: parent.width; height: Theme.hairline; color: Theme.border }
            Row {
                anchors.left: parent.left; anchors.leftMargin: Theme.s1; anchors.verticalCenter: parent.verticalCenter
                spacing: 0
                IconButton { tip: qsTr("Add a layer above the current one."); iconName: "file-plus"; text: qsTr("New layer"); onClicked: backend.addLayer() }
                IconButton { tip: qsTr("Add a sublayer inside the current layer."); iconName: "folder-plus"; text: qsTr("New sublayer"); onClicked: backend.addSublayer() }
                IconButton { tip: qsTr("Group the selected objects so they move together (Ctrl+G)."); iconName: "group"; text: qsTr("Group"); shortcut: "Ctrl+G"; enabled: backend.selectedCount > 0; onClicked: backend.groupSelection() }
                IconButton { tip: qsTr("Split the selected group back into its objects (Shift+Ctrl+G)."); iconName: "ungroup"; text: qsTr("Ungroup"); shortcut: "Shift+Ctrl+G"; enabled: backend.selectionIsGroup; onClicked: backend.ungroupSelection() }
                IconButton { tip: qsTr("Duplicate the selection in place."); iconName: "copy"; text: qsTr("Duplicate"); enabled: backend.selectedCount > 0; onClicked: backend.duplicateSelection() }
            }
            Row {
                anchors.right: parent.right; anchors.rightMargin: Theme.s1; anchors.verticalCenter: parent.verticalCenter
                IconButton {
                    objectName: "layersDelete"
                    // A layer clicked in the list is both selected and active: it goes
                    // through deleteLayer, which keeps the document's last layer.
                    readonly property bool layerOnly: backend.selectedCount === 0 || (backend.selectedCount === 1 && backend.selectedIds[0] === backend.activeLayerId)
                    tip: qsTr("Delete the selection. With no object selected, delete the active layer and everything in it; a document keeps at least one layer.")
                    iconName: "trash-2"; text: layerOnly ? qsTr("Delete layer") : qsTr("Delete"); shortcut: layerOnly ? "" : "Del"
                    enabled: backend.selectedCount > 0 || backend.activeLayerId !== ""
                    onClicked: { if (layerOnly) backend.deleteLayer(backend.activeLayerId); else backend.deleteSelection() }
                }
            }
        }
    }
}
