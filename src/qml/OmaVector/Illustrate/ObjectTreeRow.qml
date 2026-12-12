pragma ComponentBehavior: Bound
import QtQuick
import OmaVector.Ui

// One row of the Objects panel.
Rectangle {
    id: row
    required property int index
    required property string id
    required property string name
    required property string type
    required property string icon
    required property int depth
    required property bool shown
    required property bool locked
    required property bool selected
    required property bool expanded
    required property bool hasChildren
    required property bool isLayer
    required property bool isActiveLayer
    required property string fill
    required property string stroke
    required property bool effectiveHidden
    required property int childCount
    required property string clipKind
    required property string clipRow            // "" for an object; "clip" | "mask" for its clip row
    property var list: null
    property var shell: null
    readonly property bool rowVisible: shown

    implicitHeight: Theme.hObjectRow
    color: selected ? Theme.selectionWash : hover.hovered ? Theme.hovered(Theme.panelBg) : isLayer ? Theme.panelRaised : "transparent"
    opacity: effectiveHidden ? 0.5 : 1

    Rectangle { visible: row.isLayer; anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
    Rectangle { visible: row.isActiveLayer; anchors.left: parent.left; width: 2; height: parent.height; color: Theme.accent }
    Rectangle { visible: row.list && row.list.dropRow === row.index && row.list.dropWhere === "into"; anchors.fill: parent; color: "transparent"; border.width: 1; border.color: Theme.accent }

    HoverHandler { id: hover }
    Tooltip { visible: hover.hovered && !editor.visible; text: row.name; detail: qsTr("Click selects (Shift adds); double-click renames; drag reorders, or drops it into a group or layer.") }
    Row {
        anchors.left: parent.left
        anchors.leftMargin: Theme.s1 + row.depth * Theme.s3
        anchors.right: trailing.left
        anchors.verticalCenter: parent.verticalCenter
        spacing: Theme.s1
        IconButton { tip: qsTr("Show or hide what is inside this group or layer.");
            implicitWidth: 16; implicitHeight: 16
            anchors.verticalCenter: parent.verticalCenter
            iconName: row.expanded ? "chevron-down" : "chevron-right"
            text: row.expanded ? qsTr("Collapse") : qsTr("Expand")
            opacity: row.hasChildren ? 1 : 0
            enabled: row.hasChildren
            onClicked: objects.toggleExpanded(row.id)
        }
        Icon { anchors.verticalCenter: parent.verticalCenter; name: row.icon; size: 14; color: row.isLayer || row.clipRow !== "" ? Theme.accent : Theme.textSecondary }
        Item {
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width - 16 - 14 - Theme.s1 * 3 - miniFill.width - clipBadge.width - Theme.s1
            height: Theme.hRow
            Text {
                anchors.fill: parent
                verticalAlignment: Text.AlignVCenter
                visible: !editor.visible
                text: row.name + (row.isLayer && row.childCount > 0 ? "  " + row.childCount : "")
                textFormat: Text.PlainText
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                font.weight: row.isLayer ? Theme.wHeading : Theme.wNormal
                font.italic: row.clipRow !== ""
                color: row.selected ? Theme.textPrimary : row.isLayer ? Theme.textPrimary : Theme.textSecondary
                elide: Text.ElideRight
            }
            TextInput {
                id: editor
                anchors.fill: parent
                verticalAlignment: TextInput.AlignVCenter
                visible: false
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                // Enter and Escape hand the keyboard back to the canvas; a click
                // elsewhere has already chosen where it goes. Renaming rebuilds
                // the list, so everything this row needs is read first.
                property bool byKey: false
                onAccepted: byKey = true
                onEditingFinished: {
                    const viaKey = byKey, shell = row.shell
                    byKey = false
                    if (!visible) return
                    const id = row.id, name = text.trim()
                    visible = false
                    backend.setNodeName(id, name)
                    if (viaKey && shell && shell.returnCanvasFocus) shell.returnCanvasFocus()
                }
                Keys.onEscapePressed: { visible = false; if (row.shell && row.shell.returnCanvasFocus) row.shell.returnCanvasFocus() }
                Rectangle { anchors.fill: parent; z: -1; color: Theme.controlBg; border.width: 1; border.color: Theme.accent }
            }
        }
        Icon {
            id: clipBadge
            anchors.verticalCenter: parent.verticalCenter
            visible: row.clipKind !== ""
            width: visible ? 14 : 0
            name: row.clipKind === "mask" ? "blend" : "crop"
            size: 12
            color: Theme.accent
            HoverHandler { id: badgeHover }
            TapHandler { onTapped: backend.editClipPath(row.id, row.clipKind === "mask") }
            Tooltip {
                text: row.clipKind === "mask" ? qsTr("Opacity mask — click to edit it") : qsTr("Clipping mask — click to edit the path")
                shortcut: row.clipKind === "mask" ? "Alt+Shift+Ctrl+7" : "Alt+Ctrl+7"
                visible: badgeHover.hovered
            }
        }
        Rectangle { id: miniFill; anchors.verticalCenter: parent.verticalCenter; width: row.fill || row.stroke ? Theme.szMiniSwatch : 0; height: Theme.szMiniSwatch; radius: 2; color: row.fill ? row.fill : "transparent"; border.width: row.stroke ? 2 : 0; border.color: row.stroke ? row.stroke : "transparent"; visible: row.fill !== "" || row.stroke !== "" }
    }
    Row {
        id: trailing
        anchors.right: parent.right; anchors.rightMargin: Theme.s1; anchors.verticalCenter: parent.verticalCenter
        spacing: 0
        IconButton { tip: qsTr("Lock it so clicks on the canvas pass through; unlock to edit again."); visible: row.clipRow === ""; implicitWidth: 20; implicitHeight: 20; iconName: row.locked ? "lock" : "lock-open"; text: row.locked ? qsTr("Unlock") : qsTr("Lock"); iconColor: row.locked ? Theme.warning : Theme.textMuted; opacity: row.locked || hover.hovered ? 1 : 0.25; onClicked: backend.setNodeLocked(row.id, !row.locked) }
        IconButton { tip: qsTr("Hide it from the canvas and from exports; show it again here."); visible: row.clipRow === ""; implicitWidth: 20; implicitHeight: 20; iconName: row.rowVisible ? "eye" : "eye-off"; text: row.rowVisible ? qsTr("Hide") : qsTr("Show"); iconColor: row.rowVisible ? Theme.textSecondary : Theme.textMuted; onClicked: backend.setNodeVisible(row.id, !row.rowVisible) }
    }
    function startRename() { if (row.clipRow !== "") return; editor.text = row.name; editor.visible = true; editor.forceActiveFocus(); editor.selectAll() }
    // Right-click opens the row's menu.
    TapHandler { acceptedButtons: Qt.RightButton; onTapped: point => { if (row.list && row.list.openRowMenu) row.list.openRowMenu(row, point.position.x, point.position.y) } }
    // Click selects (Shift extends); layers become the active layer.
    // Press-and-drag reorders: above or below another row, or into a group.
    // The area starts after the chevron so that a click there expands or
    // collapses; a drag begins only once the pointer has really moved.
    MouseArea {
        anchors.left: parent.left; anchors.right: trailing.left; anchors.top: parent.top; anchors.bottom: parent.bottom
        anchors.leftMargin: row.hasChildren ? Theme.s1 + row.depth * Theme.s3 + 16 : 0
        acceptedButtons: Qt.LeftButton
        property bool dragging: false
        property real pressX: 0
        property real pressY: 0
        onPressed: e => { dragging = false; pressX = e.x; pressY = e.y; if (row.list && row.clipRow === "") row.list.dragId = row.id }
        onDoubleClicked: row.startRename()
        onPositionChanged: e => {
            if (!pressed || !row.list || row.clipRow !== "") return
            if (!dragging && Math.abs(e.x - pressX) < Theme.dragThreshold && Math.abs(e.y - pressY) < Theme.dragThreshold) return
            dragging = true
            const p = mapToItem(row.list.contentItem, e.x, e.y)
            const idx = row.list.indexAt(p.x, p.y)
            if (idx < 0 || idx === row.index) { row.list.dropRow = -1; return }
            const it = row.list.itemAtIndex(idx)
            const rel = (p.y - it.y) / it.height
            row.list.dropRow = idx
            row.list.dropWhere = it.hasChildren || it.isLayer ? (rel < 0.25 ? "before" : rel > 0.75 ? "after" : "into") : (rel < 0.5 ? "before" : "after")
        }
        onReleased: e => {
            if (row.list && dragging && row.list.dropRow >= 0) {
                const target = row.list.itemAtIndex(row.list.dropRow)
                // Panel order is front-most first: "before" in the list = above in stacking.
                if (target) backend.moveNode(row.id, target.id, row.list.dropWhere === "before" ? "after" : row.list.dropWhere === "after" ? "before" : "into")
            } else if (!dragging) {
                // Committing text typed in place can rebuild the list under this
                // row, so the row is read and the drag state cleared first.
                const id = row.id, clipRow = row.clipRow, isLayer = row.isLayer, shell = row.shell, be = backend
                const extend = (e.modifiers & Qt.ShiftModifier) !== 0
                if (row.list) { row.list.dropRow = -1; row.list.dragId = "" }
                if (shell && shell.textEditor) shell.textEditor.commit()
                // A clip row opens the clip for editing in place.
                if (clipRow !== "") be.editClipPath(id, clipRow === "mask")
                else {
                    if (isLayer) be.activeLayerId = id
                    be.select(id, extend)
                }
                return
            }
            if (row.list) { row.list.dropRow = -1; row.list.dragId = "" }
            dragging = false
        }
    }
}
