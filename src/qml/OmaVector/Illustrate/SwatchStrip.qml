pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// Bottom strip: the document's colours and a default palette. Click sets
// the active paint, Shift+click the stroke; the Gradients and Patterns tabs apply
// presets and the document's own the same way.
Rectangle {
    id: root
    property var shell: null
    readonly property string paintTarget: shell && shell.activePaintTarget ? shell.activePaintTarget : "fill"
    readonly property int tab: root.shell ? root.shell.swatchTab : 0
    color: Theme.panelBg
    readonly property var defaults: ["#FFFFFF", "#0B0E13", "#E7EDF7", "#A7B1C1", "#727E90", "#27C2FF", "#139BCF", "#8B5CF6", "#34D399", "#FBBF24", "#EF4444", "#F97316", "#EC4899", "#14B8A6", "#6366F1", "#FFF3E3", "#2A1E3F", "#5B3B8C", "#F4A261", "#264653"]

    // Views instantiate only visible chips. A file may contain thousands of
    // distinct colours, gradients or symbols, including on inactive tabs.
    component PaletteView: ListView {
        orientation: ListView.Horizontal
        height: Theme.szSwatch
        spacing: Theme.s1
        clip: true
        reuseItems: true
        cacheBuffer: Theme.szSwatch * 2
        boundsBehavior: Flickable.StopAtBounds
        C.ScrollBar.horizontal: ScrollBar {}
    }

    Column {
        anchors.fill: parent
        spacing: 0
        DockHeader {
            width: parent.width
            tabs: [qsTr("Swatches"), qsTr("Global Colours"), qsTr("Gradients"), qsTr("Patterns"), qsTr("Symbols")]
            tips: [qsTr("Document and default colours: click to colour the active fill or stroke, Shift+click to stroke."), qsTr("Named colours; change one and everything that follows it changes."), qsTr("Saved and preset gradients."), qsTr("Repeating pattern fills."), qsTr("Symbols to place; copies follow the original.")]
            currentIndex: root.tab
            onActivated: i => root.shell.swatchTab = i
            trailing: IconButton { iconName: "chevron-down"; text: qsTr("Hide swatches"); tip: qsTr("Close the swatch strip; the View menu brings it back."); onClicked: root.shell.swatchesVisible = false }
        }
        Item {
            width: parent.width
            height: parent.height - Theme.hDockHeader
            Row {
                visible: root.tab === 0
                anchors.fill: parent
                anchors.margins: Theme.s2
                spacing: Theme.s3
                Column {
                    spacing: Theme.s2
                    width: 64
                    Text { text: qsTr("Document"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary; height: Theme.szSwatch; verticalAlignment: Text.AlignVCenter }
                    Text { text: qsTr("Default"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary; height: Theme.szSwatch; verticalAlignment: Text.AlignVCenter }
                }
                Rectangle { width: Theme.hairline; height: parent.height; color: Theme.border }
                Column {
                    spacing: Theme.s2
                    width: parent.width - 64 - Theme.s3 * 2
                    PaletteView {
                        id: documentPalette
                        objectName: "documentColorPalette"
                        width: parent.width
                        model: root.visible && root.tab === 0 ? backend.documentColors : []
                        Text { visible: documentPalette.count === 0; text: qsTr("No colours in the document yet"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted; height: Theme.szSwatch; verticalAlignment: Text.AlignVCenter }
                        delegate: SwatchButton { tip: qsTr("Click to colour the active fill or stroke (X switches); Shift+click always colours the stroke."); objectName: "document-color-chip"; required property var modelData; swatch: modelData; size: Theme.szSwatch; label: modelData; onClicked: backend.setPaintColor(root.paintTarget, modelData); TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.stroke = parent.swatch } }
                    }
                    Flow {
                        width: parent.width
                        spacing: Theme.s1
                        Repeater {
                            model: root.defaults
                            SwatchButton { tip: qsTr("Click to colour the active fill or stroke (X switches); Shift+click always colours the stroke."); required property var modelData; swatch: modelData; size: Theme.szSwatch; objectName: "default-swatch-" + modelData; label: modelData + qsTr(" — click active paint, Shift+click stroke"); onClicked: backend.setPaintColor(root.paintTarget, modelData); TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.stroke = parent.swatch } }
                        }
                    }
                }
            }
            // Global colours: a chip each; click applies to the fill, Shift+click
            // to the stroke, double-click edits the colour (every use follows).
            Row {
                visible: root.tab === 1
                anchors.fill: parent
                anchors.margins: Theme.s2
                spacing: Theme.s3
                Column {
                    width: 150
                    spacing: Theme.s1
                    Text { text: qsTr("Global colours"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                    Rectangle {
                        width: parent.width; height: Theme.hControl - 4; radius: Theme.rControl
                        color: Theme.controlBg; border.width: Theme.hairline; border.color: newGlobal.activeFocus ? Theme.accent : Theme.border
                        TextInput {
                            HoverHandler { id: globalNameHover } Tooltip { visible: globalNameHover.hovered && !parent.activeFocus; detail: qsTr("Type a name and press Enter to make a global colour from the current fill.") }
                            id: newGlobal
                            Accessible.name: qsTr("New global colour name")
                            objectName: "newGlobalName"
                            anchors.fill: parent; anchors.leftMargin: Theme.s2
                            verticalAlignment: TextInput.AlignVCenter
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                            color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                            onAccepted: { backend.addGlobalColor(text.trim()); text = ""; focus = false }
                            Text { visible: newGlobal.text === "" && !newGlobal.activeFocus; anchors.verticalCenter: parent.verticalCenter; text: qsTr("New from the fill… ⏎"); font: newGlobal.font; color: Theme.textMuted }
                        }
                    }
                    Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Every use follows an edit; double-click a chip."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                }
                Rectangle { width: Theme.hairline; height: parent.height; color: Theme.border }
                PaletteView {
                    id: globalPalette
                    objectName: "globalColors"
                    width: parent.width - 150 - Theme.s3 * 2
                    height: parent.height
                    model: root.visible && root.tab === 1 ? backend.globalColors : []
                    Text { visible: globalPalette.count === 0; text: qsTr("None yet — type a name to make one from the current fill"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                    delegate: Rectangle {
                                id: chip
                                required property var modelData
                                width: chipRow.implicitWidth + Theme.s2 * 2; height: Theme.szSwatch
                                radius: Theme.rControl
                                color: chipHover.hovered ? Theme.controlHover : Theme.controlBg
                                border.width: Theme.hairline; border.color: Theme.border
                                HoverHandler { id: chipHover }
                                TapHandler { acceptedModifiers: Qt.NoModifier; onTapped: backend.applyGlobalColor(chip.modelData.name, root.paintTarget); onDoubleTapped: chipPopup.open() }
                                TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.applyGlobalColor(chip.modelData.name, "stroke") }
                                Tooltip { visible: chipHover.hovered; text: chip.modelData.name; detail: qsTr("Click fills the selection, Shift+click strokes it, double-click edits the colour; every use follows.") }
                                ContextMenu {
                                    id: chipMenu
                                    MenuAction { text: qsTr("Edit Colour…"); onTriggered: chipPopup.open() }
                                    MenuAction { text: qsTr("Apply to Stroke"); onTriggered: backend.applyGlobalColor(chip.modelData.name, "stroke") }
                                    MenuAction { text: chip.modelData.spot ? qsTr("Make Process Colour") : qsTr("Make Spot Colour (its own ink)"); onTriggered: backend.setGlobalColorSpot(chip.modelData.name, !chip.modelData.spot) }
                                    MenuAction { text: qsTr("Delete (uses keep their colour)"); onTriggered: backend.deleteGlobalColor(chip.modelData.name) }
                                }
                                ColorPopup { id: chipPopup; target: "global:" + chip.modelData.name; parent: chip; y: -height - Theme.s1 }
                                Row {
                                    id: chipRow
                                    anchors.centerIn: parent
                                    spacing: Theme.s1
                                    Rectangle { anchors.verticalCenter: parent.verticalCenter; width: 18; height: 18; radius: 3; color: chip.modelData.color; border.width: 1; border.color: Theme.border
                                        Rectangle { anchors.right: parent.right; anchors.bottom: parent.bottom; width: 6; height: 6; color: "white" } }
                                    Text { anchors.verticalCenter: parent.verticalCenter; text: chip.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary }
                                    Text { visible: chip.modelData.spot; anchors.verticalCenter: parent.verticalCenter; text: qsTr("spot"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.accent }
                                    Text { anchors.verticalCenter: parent.verticalCenter; text: chip.modelData.uses; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                    IconButton { tip: qsTr("Edit, rename or delete this global colour."); anchors.verticalCenter: parent.verticalCenter; implicitWidth: 16; implicitHeight: 16; iconName: "ellipsis-vertical"; text: qsTr("Options"); onClicked: chipMenu.popup() }
                                }
                            }
                }
            }
            Row {
                visible: root.tab === 2
                anchors.fill: parent
                anchors.margins: Theme.s2
                spacing: Theme.s3
                Column {
                    spacing: Theme.s1
                    Text { text: qsTr("Document"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary; height: Theme.szSwatch; verticalAlignment: Text.AlignVCenter }
                    Text { text: qsTr("Presets"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary; height: Theme.szSwatch; verticalAlignment: Text.AlignVCenter }
                }
                Column {
                    width: parent.width - 90 - Theme.s3
                    spacing: Theme.s1
                    PaletteView {
                        id: documentGradientsPalette
                        width: parent.width
                        model: root.visible && root.tab === 2 ? backend.documentGradients : []
                        Text { visible: documentGradientsPalette.count === 0; height: Theme.szSwatch; verticalAlignment: Text.AlignVCenter; text: qsTr("No gradients in this document yet — pick a preset or press G and drag across a shape"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                        delegate: SwatchButton { tip: qsTr("A gradient saved with this document."); required property var modelData; stops: modelData.stops; size: Theme.szSwatch; width: Theme.szSwatch * 2; label: qsTr("Document gradient — click active paint, Shift+click stroke"); onClicked: backend.applyGradient(root.paintTarget, modelData.stops, modelData.kind); TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.applyGradient("stroke", parent.stops, parent.modelData.kind) } }
                    }
                    Row {
                        spacing: Theme.s1
                        height: Theme.szSwatch
                        Repeater {
                            model: [[["#FFFFFF", "#0B0E13"]], [["#27C2FF", "#8B5CF6"]], [["#FBBF24", "#EF4444"]], [["#34D399", "#139BCF"]], [["#FFF3E3", "#F4A261"]], [["#EC4899", "#6366F1"]], [["#2A1E3F", "#5B3B8C", "#27C2FF"]], [["#0B0E13", "#727E90", "#E7EDF7"]]]
                            SwatchButton { tip: qsTr("A built-in gradient.");
                                required property var modelData
                                readonly property var preset: modelData[0].map((c, i) => ({ offset: i / (modelData[0].length - 1), color: c }))
                                stops: preset; size: Theme.szSwatch; width: Theme.szSwatch * 2
                                label: qsTr("Preset gradient — click active paint, Shift+click stroke")
                                onClicked: backend.applyGradient(root.paintTarget, preset, "linear")
                                TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.applyGradient("stroke", parent.preset, "linear") }
                            }
                        }
                    }
                }
            }
            Row {
                visible: root.tab === 3
                anchors.fill: parent
                anchors.margins: Theme.s2
                spacing: Theme.s3
                Column {
                    spacing: Theme.s1
                    Text { text: qsTr("Document"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary; height: Theme.szSwatch; verticalAlignment: Text.AlignVCenter }
                    Text { text: qsTr("Presets"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary; height: Theme.szSwatch; verticalAlignment: Text.AlignVCenter }
                }
                Column {
                    width: parent.width - 90 - Theme.s3
                    spacing: Theme.s1
                    PaletteView {
                        id: documentPatternIdsPalette
                        width: parent.width
                        model: root.visible && root.tab === 3 ? backend.documentPatternIds : []
                        Text { visible: documentPatternIdsPalette.count === 0; height: Theme.szSwatch; verticalAlignment: Text.AlignVCenter; text: qsTr("No patterns in this document yet — pick a preset below"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                        delegate: PatternSwatch { required property var modelData; patternId: modelData; label: qsTr("Document pattern — click active paint, Shift+click stroke"); onPicked: t => backend.applyPattern(t === "fill" ? root.paintTarget : t, modelData); onEdit: backend.editPattern(modelData) }
                    }
                    Row {
                        spacing: Theme.s1
                        height: Theme.szSwatch
                        Repeater {
                            model: backend.patternPresets()
                            PatternSwatch { required property var modelData; preset: modelData; label: qsTr("Preset pattern — click active paint, Shift+click stroke"); onPicked: t => backend.applyPatternPreset(t === "fill" ? root.paintTarget : t, modelData) }
                        }
                    }
                }
            }
            // Symbols: the document's definitions. Click places one
            // in the middle of the view; the Assets workspace has the full browser.
            Item {
                visible: root.tab === 4
                anchors.fill: parent
                anchors.margins: Theme.s2
                Row {
                    anchors.fill: parent
                    spacing: Theme.s3
                    Column {
                            spacing: Theme.s1
                            anchors.verticalCenter: parent.verticalCenter
                            ToolButton { tip: qsTr("Save the selection as a symbol; place copies that all follow it."); iconName: "diamond"; text: qsTr("New symbol from the selection (F8)"); enabled: backend.selectedCount > 0 && backend.editingSymbol === ""; onClicked: backend.makeSymbol() }
                            ToolButton { tip: qsTr("Go to the Assets workspace for symbols, brushes, colours and libraries."); iconName: "layout-grid"; text: qsTr("Open the Assets workspace"); onClicked: root.shell.workspace = "Assets" }
                        }
                    Rectangle { width: Theme.hairline; height: parent.height; color: Theme.border }
                    PaletteView {
                        id: symbolPalette
                        width: Math.max(0, parent.width - parent.children[0].width - Theme.s3 * 2 - Theme.hairline)
                        height: parent.height
                        spacing: Theme.s3
                        model: root.visible && root.tab === 4 ? backend.documentSymbols : []
                        Text { visible: symbolPalette.count === 0; anchors.verticalCenter: parent.verticalCenter; text: qsTr("No symbols yet — select artwork and press F8"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                        delegate: SymbolSwatch {
                                required property var modelData
                                symbolId: modelData.id; name: modelData.name; instances: modelData.instances
                                onPlace: { const c = root.shell.canvas; backend.placeSymbolAt(modelData.id, c.viewToDoc(Qt.point(c.width / 2, c.height / 2))) }
                                onSelectInstances: backend.selectSymbolInstances(modelData.id)
                                onEdit: backend.editSymbol(modelData.id)
                            }
                    }
                }
            }
        }
    }
}
