pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import OmaVector.App

// Artboards: name, size, jump to, duplicate, add and delete.
Item {
    id: root
    objectName: "artboardsPanel"
    property var shell: null
    property var canvas: null
    function duplicate(withArtwork) {
        const boards = backend.artboards
        const index = boards.findIndex(board => board.id === copyMenu.sourceId)
        copyMenu.close()
        if (index < 0) return
        const result = backend.duplicateArtboard(index, withArtwork)
        if (result >= 0 && root.canvas) root.canvas.fitArtboard(result)
    }
    function reorder(delta) {
        const index = backend.artboards.findIndex(a => a.id === copyMenu.sourceId)
        copyMenu.close()
        if (backend.reorderArtboard(index, index + delta) && root.canvas) root.canvas.fitArtboard(index + delta)
    }
    Connections {
        target: backend
        function onActiveDocumentChanged() { copyMenu.close(); copyMenu.sourceId = "" }
    }
    onVisibleChanged: if (!visible) copyMenu.close()
    StyledMenu {
        id: copyMenu
        objectName: "artboardCopyMenu"
        property string sourceId: ""
        width: 300
        SMenuItem { objectName: "duplicateArtboardArtwork"; text: qsTr("Duplicate with visible artwork"); onTriggered: root.duplicate(true) }
        SMenuItem { objectName: "duplicateArtboardEmpty"; text: qsTr("Duplicate empty artboard"); onTriggered: root.duplicate(false) }
        C.MenuSeparator {}
        SMenuItem { objectName: "artboardEarlier"; text: qsTr("Move earlier in list"); enabled: backend.artboards.findIndex(a => a.id === copyMenu.sourceId) > 0; onTriggered: root.reorder(-1) }
        SMenuItem {
            objectName: "artboardLater"; text: qsTr("Move later in list")
            enabled: { const index = backend.artboards.findIndex(a => a.id === copyMenu.sourceId); return index >= 0 && index < backend.artboards.length - 1 }
            onTriggered: root.reorder(1)
        }
        SMenuItem { objectName: "artboardPositionSize"; text: qsTr("Position and size…"); onTriggered: { const id = copyMenu.sourceId; copyMenu.close(); root.shell.artboardGeometryDialog.edit(id) } }
        SMenuItem { objectName: "artboardFitArtwork"; text: qsTr("Fit to artwork bounds"); onTriggered: { const idx = backend.artboards.findIndex(a => a.id === copyMenu.sourceId); copyMenu.close(); if (idx >= 0) backend.fitArtboardToArtwork(idx) } }
        SMenuItem { objectName: "artboardFitSelection"; text: qsTr("Fit to selected art"); enabled: backend.selectedCount > 0; onTriggered: { const idx = backend.artboards.findIndex(a => a.id === copyMenu.sourceId); copyMenu.close(); if (idx >= 0) backend.fitArtboardToSelection(idx) } }
        C.MenuSeparator {}
        C.Label {
            width: parent.width
            padding: Theme.s2
            text: qsTr("Artwork duplication includes whole intersecting groups and linked text stories, even outside the artboard.")
            wrapMode: Text.WordWrap
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
            color: Theme.textSecondary
        }
    }
    ListView {
        id: list
        anchors.top: parent.top; anchors.left: parent.left; anchors.right: parent.right
        height: parent.height - Theme.hDockHeader - slicesBox.height - gridsBox.height
        clip: true
        model: backend.artboards
        boundsBehavior: Flickable.StopAtBounds
        C.ScrollBar.vertical: ScrollBar {}
        delegate: Rectangle {
            id: row
            required property int index
            required property var modelData
            objectName: "artboardRow" + index
            width: list.width; height: Theme.hObjectRow + Theme.fsLabel + Theme.s1
            color: hover.hovered ? Theme.hovered(Theme.panelBg) : "transparent"
            HoverHandler { id: hover }
            TapHandler { onTapped: root.canvas.fitArtboard(row.index); onDoubleTapped: { nameEdit.visible = true; nameEdit.forceActiveFocus(); nameEdit.selectAll() } }
            Tooltip { visible: hover.hovered && !nameEdit.visible; detail: qsTr("Click fits the artboard in the window; double-click renames it.") }
            Text {
                anchors.left: parent.left; anchors.leftMargin: Theme.s2; anchors.verticalCenter: parent.verticalCenter
                width: 22; text: String(row.index + 1).padStart(2, "0")
                font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted
            }
            Column {
                anchors.left: parent.left; anchors.leftMargin: 22 + Theme.s2 * 2
                anchors.right: actions.left; anchors.rightMargin: Theme.s1
                anchors.verticalCenter: parent.verticalCenter
                Item {
                    width: parent.width; height: Theme.hRow
                    Text { objectName: "artboardName"; anchors.fill: parent; verticalAlignment: Text.AlignVCenter; visible: !nameEdit.visible; text: row.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary; elide: Text.ElideRight }
                    TextInput {
                        id: nameEdit
                        anchors.fill: parent; verticalAlignment: TextInput.AlignVCenter
                        visible: false; clip: true
                        text: row.modelData.name
                        font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                        color: Theme.textPrimary; selectionColor: Theme.accent
                        // Enter and Escape hand the keyboard back to the canvas; a click
                        // elsewhere has already chosen where it goes. Renaming rebuilds
                        // the list, so everything this row needs is read first.
                        property bool byKey: false
                        onAccepted: byKey = true
                        onEditingFinished: {
                            const viaKey = byKey, shell = root.shell, index = row.index, name = text.trim(), was = visible
                            byKey = false
                            visible = false
                            if (was) backend.renameArtboard(index, name)
                            if (viaKey && shell && shell.returnCanvasFocus) shell.returnCanvasFocus()
                        }
                        Keys.onEscapePressed: { visible = false; text = row.modelData.name; if (root.shell && root.shell.returnCanvasFocus) root.shell.returnCanvasFocus() }
                        Rectangle { anchors.fill: parent; z: -1; color: Theme.controlBg; border.width: 1; border.color: Theme.accent }
                    }
                }
                Text { width: parent.width; elide: Text.ElideRight; text: (row.modelData.width / backend.unitScale).toFixed(backend.unitDecimals) + " × " + (row.modelData.height / backend.unitScale).toFixed(backend.unitDecimals) + " " + backend.unitLabel; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            }
            Row {
                id: actions
                anchors.right: parent.right; anchors.rightMargin: Theme.s1; anchors.verticalCenter: parent.verticalCenter
                IconButton { tip: qsTr("Duplicate this artboard, move it in the list, or set its position and size."); id: copyAction; objectName: "copyArtboard" + row.index; iconName: "copy"; text: qsTr("Artboard options"); onClicked: { copyMenu.sourceId = row.modelData.id; copyMenu.popup(copyAction, copyAction.width - copyMenu.width, copyAction.height) } }
                IconButton { tip: qsTr("Delete this artboard; its artwork stays on the pasteboard."); iconName: "trash-2"; text: qsTr("Delete artboard"); enabled: backend.artboards.length > 1; onClicked: backend.deleteArtboard(row.index) }
            }
        }
    }
    // Grids: the document's named grids; the ticked one is drawn and snapped
    // to. Double-click renames. Its spacing (and angle or spokes) edit below.
    Column {
        id: gridsBox
        objectName: "gridsList"
        anchors.bottom: slicesBox.top
        width: parent.width
        visible: backend.grids.length > 0
        height: visible ? implicitHeight : 0
        Rectangle {
            width: parent.width; height: Theme.hDockHeader
            color: Theme.panelBg
            Rectangle { width: parent.width; height: Theme.hairline; color: Theme.border }
            Text { anchors.left: parent.left; anchors.leftMargin: Theme.s2; anchors.verticalCenter: parent.verticalCenter; text: qsTr("GRIDS"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Theme.wHeading; color: Theme.textSecondary }
            IconButton { tip: qsTr("Show or hide the document grid."); anchors.right: parent.right; anchors.rightMargin: Theme.s1; anchors.verticalCenter: parent.verticalCenter; iconName: backend.showGrid ? "eye" : "eye-off"; text: backend.showGrid ? qsTr("Hide grid") : qsTr("Show grid"); onClicked: backend.showGrid = !backend.showGrid }
        }
        Repeater {
            model: backend.grids
            delegate: Rectangle {
                id: grow
                required property int index
                required property var modelData
                width: gridsBox.width; height: Theme.hObjectRow
                color: ghover.hovered ? Theme.hovered(Theme.panelBg) : "transparent"
                HoverHandler { id: ghover }
                TapHandler { onTapped: backend.activeGridId = grow.modelData.id; onDoubleTapped: { gname.visible = true; gname.forceActiveFocus(); gname.selectAll() } }
                Tooltip { visible: ghover.hovered && !gname.visible; detail: qsTr("Click makes this the active grid; double-click renames it.") }
                Row {
                    anchors.left: parent.left; anchors.leftMargin: Theme.s2; anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.s2
                    Icon { anchors.verticalCenter: parent.verticalCenter; name: grow.modelData.active ? "circle-check" : "circle"; size: 14; color: grow.modelData.active ? Theme.accent : Theme.textMuted }
                    Item {
                        width: 120; height: Theme.hRow
                        Text { anchors.fill: parent; verticalAlignment: Text.AlignVCenter; visible: !gname.visible; text: grow.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: grow.modelData.active ? Theme.textPrimary : Theme.textSecondary; elide: Text.ElideRight }
                        TextInput { id: gname; anchors.fill: parent; verticalAlignment: TextInput.AlignVCenter; visible: false; text: grow.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary; selectByMouse: true
                            onEditingFinished: { if (visible) backend.renameGrid(grow.index, text.trim()); visible = false }
                            Rectangle { anchors.fill: parent; z: -1; color: Theme.controlBg; border.width: 1; border.color: Theme.accent } }
                    }
                    Text { text: (grow.modelData.kind.startsWith("perspective") ? qsTr("perspective") : grow.modelData.kind === "iso" ? qsTr("iso") : grow.modelData.kind === "polar" ? qsTr("polar") : qsTr("rect")) + " · " + Math.round(grow.modelData.size * 10) / 10 + " px"; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                }
                IconButton { tip: qsTr("Delete this grid definition."); anchors.right: parent.right; anchors.rightMargin: Theme.s1; anchors.verticalCenter: parent.verticalCenter; iconName: "trash-2"; text: qsTr("Delete grid"); opacity: ghover.hovered ? 1 : 0.3; onClicked: backend.deleteGrid(grow.index) }
            }
        }
        Row {
            visible: backend.activeGridId !== ""
            height: visible ? Theme.hObjectRow : 0
            anchors.left: parent.left; anchors.leftMargin: Theme.s2
            spacing: Theme.s2
            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Spacing"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Spacing between grid lines."); anchors.verticalCenter: parent.verticalCenter; width: 72; value: backend.gridSize; from: 1; to: 1000; step: 1; decimals: 1; suffix: " px"; onEdited: v => backend.gridSize = v }
            Text { visible: backend.gridKind === "iso"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Angle"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("Slant of the isometric grid lines."); visible: backend.gridKind === "iso"; anchors.verticalCenter: parent.verticalCenter; width: 62; value: backend.gridAngle; from: 5; to: 85; step: 1; decimals: 0; suffix: "°"; onEdited: v => backend.gridAngle = v }
            Text { visible: backend.gridKind === "polar"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Spokes"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ValueField { tip: qsTr("How many spokes the polar grid draws."); visible: backend.gridKind === "polar"; anchors.verticalCenter: parent.verticalCenter; width: 56; value: backend.gridDivisions; from: 2; to: 90; step: 1; decimals: 0; onEdited: v => backend.gridDivisions = v }
        }
    }
    // Slices: named export regions (Object ▸ Slices). Double-click renames.
    Column {
        id: slicesBox
        objectName: "slicesList"
        anchors.bottom: parent.bottom; anchors.bottomMargin: Theme.hDockHeader
        width: parent.width
        visible: backend.slices.length > 0
        height: visible ? implicitHeight : 0
        Rectangle {
            width: parent.width; height: Theme.hDockHeader
            color: Theme.panelBg
            Rectangle { width: parent.width; height: Theme.hairline; color: Theme.border }
            Text { anchors.left: parent.left; anchors.leftMargin: Theme.s2; anchors.verticalCenter: parent.verticalCenter; text: qsTr("SLICES"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Theme.wHeading; font.letterSpacing: 0.6; color: Theme.textSecondary }
            IconButton { tip: qsTr("Show or hide slice outlines on the canvas."); anchors.right: parent.right; anchors.rightMargin: Theme.s1; anchors.verticalCenter: parent.verticalCenter; iconName: backend.showSlices ? "eye" : "eye-off"; text: backend.showSlices ? qsTr("Hide slices") : qsTr("Show slices"); onClicked: backend.showSlices = !backend.showSlices }
        }
        Repeater {
            model: backend.slices
            delegate: Rectangle {
                id: srow
                required property int index
                required property var modelData
                width: slicesBox.width; height: Theme.hObjectRow
                color: shover.hovered ? Theme.hovered(Theme.panelBg) : "transparent"
                HoverHandler { id: shover }
                TapHandler { onTapped: root.canvas.fitRectPublic(Qt.rect(srow.modelData.x, srow.modelData.y, srow.modelData.width, srow.modelData.height)); onDoubleTapped: { sname.visible = true; sname.forceActiveFocus(); sname.selectAll() } }
                Tooltip { visible: shover.hovered && !sname.visible; detail: qsTr("Click zooms to the slice; double-click renames it.") }
                Row {
                    anchors.left: parent.left; anchors.leftMargin: Theme.s2; anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.s2
                    Icon { anchors.verticalCenter: parent.verticalCenter; name: "crop"; size: 14; color: "#F97316" }
                    Item {
                        width: 140; height: Theme.hRow
                        Text { anchors.fill: parent; verticalAlignment: Text.AlignVCenter; visible: !sname.visible; text: srow.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary; elide: Text.ElideRight }
                        TextInput { id: sname; anchors.fill: parent; verticalAlignment: TextInput.AlignVCenter; visible: false; text: srow.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary; selectionColor: Theme.accent
                            onEditingFinished: { if (visible) backend.renameSlice(srow.index, text.trim()); visible = false }
                            Rectangle { anchors.fill: parent; z: -1; color: Theme.controlBg; border.width: 1; border.color: Theme.accent } }
                    }
                    Text { text: Math.round(srow.modelData.width) + " × " + Math.round(srow.modelData.height); font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                }
                IconButton { tip: qsTr("Delete this slice."); anchors.right: parent.right; anchors.rightMargin: Theme.s1; anchors.verticalCenter: parent.verticalCenter; iconName: "trash-2"; text: qsTr("Delete slice"); opacity: shover.hovered ? 1 : 0.3; onClicked: backend.deleteSlice(srow.index) }
            }
        }
    }
    Rectangle {
        anchors.bottom: parent.bottom; width: parent.width; height: Theme.hDockHeader
        color: Theme.panelBg
        Rectangle { width: parent.width; height: Theme.hairline; color: Theme.border }
        Row {
            anchors.left: parent.left; anchors.leftMargin: Theme.s1; anchors.verticalCenter: parent.verticalCenter
            IconButton { tip: qsTr("Add an artboard beside the others."); iconName: "plus"; text: qsTr("New artboard…"); onClicked: root.shell.artboardDialog.open() }
            IconButton { tip: qsTr("Mark the selection’s bounds as a named export region."); iconName: "crop"; text: qsTr("Make a slice from the selection"); enabled: backend.selectedCount > 0; onClicked: backend.makeSliceFromSelection() }
            IconButton { tip: qsTr("Add another grid of the kind currently showing."); objectName: "newGrid"; iconName: "grid-3x3"; text: qsTr("New grid (of the kind showing)"); onClicked: backend.addGrid(backend.gridKind) }
            IconButton { tip: qsTr("Switch to the Artboard tool and drag a new artboard on the pasteboard."); iconName: "frame"; text: qsTr("Artboard tool — drag on the pasteboard"); shortcut: "Shift+O"; checked: backend.tool === "artboard"; onClicked: backend.tool = "artboard" }
            IconButton { tip: qsTr("Lay every artboard out in a grid, row or column."); objectName: "arrangeArtboards"; iconName: "grid-2x2"; text: qsTr("Arrange artboards…"); enabled: backend.artboards.length > 1; onClicked: root.shell.arrangeArtboardsDialog.open() }
            IconButton { tip: qsTr("Choose the document’s units, precision and origin."); objectName: "documentUnits"; iconName: "ruler"; text: qsTr("Document units and origin…"); onClicked: root.shell.unitsDialog.open() }
            IconButton { tip: qsTr("Zoom out until every artboard is in view."); iconName: "maximize"; text: qsTr("Fit all artboards"); shortcut: "Alt+Ctrl+0"; onClicked: root.canvas.fitAll() }
        }
    }
}
