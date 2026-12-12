pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import OmaVector.Canvas
import OmaVector.Illustrate

// Assets: the document's reusable things. Symbols are the real
// library here — make, place, edit, rename, duplicate, delete, select the
// instances; colours, gradients and patterns are browsed and applied the
// same way the swatch strip does it. Brush presets and libraries retain
// reusable artwork and its settings between documents.
Item {
    id: root
    property var shell: null
    property string category: "symbols"     // symbols | brushes | colours | gradients | patterns | library
    property string library: ""
    readonly property var lib: backend.libraries.find(l => l.name === root.library) || null
    property bool savingLibrary: false
    property string selectedSymbol: ""
    property string filter: ""
    readonly property var symbolList: backend.documentSymbols.filter(s => root.filter === "" || s.name.toLowerCase().indexOf(root.filter.toLowerCase()) >= 0)
    readonly property var current: backend.documentSymbols.find(s => s.id === root.selectedSymbol) || null
    readonly property var defaults: ["#FFFFFF", "#0B0E13", "#E7EDF7", "#A7B1C1", "#727E90", "#27C2FF", "#139BCF", "#8B5CF6", "#34D399", "#FBBF24", "#EF4444", "#F97316", "#EC4899", "#14B8A6", "#6366F1", "#FFF3E3", "#2A1E3F", "#5B3B8C", "#F4A261", "#264653"]

    component PaletteGrid: GridView {
        width: parent.width
        cellWidth: 44; cellHeight: 44
        height: Math.min(240, Math.max(cellHeight, Math.ceil(count / Math.max(1, Math.floor(width / cellWidth))) * cellHeight))
        clip: true; reuseItems: true; cacheBuffer: cellHeight * 2
        boundsBehavior: Flickable.StopAtBounds
        C.ScrollBar.vertical: ScrollBar {}
    }

    function placeAndShow(id) { backend.placeSymbol(id); root.shell.workspace = "Illustrate" }
    function editAndShow(id) { backend.editSymbol(id); root.shell.workspace = "Illustrate" }

    Rectangle { anchors.fill: parent; color: Theme.windowBg }

    Row {
        anchors.fill: parent
        spacing: 0
        // ── rail ────────────────────────────────────────────────────────
        Rectangle {
            width: 220; height: parent.height
            color: Theme.panelBg
            Rectangle { anchors.right: parent.right; width: Theme.hairline; height: parent.height; color: Theme.border }
            Column {
                width: parent.width
                spacing: 0
                Rectangle {
                    width: parent.width; height: Theme.hDockHeader
                    color: Theme.panelBg
                    Text { anchors.left: parent.left; anchors.leftMargin: Theme.s3; anchors.verticalCenter: parent.verticalCenter; text: qsTr("ASSETS"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Theme.wHeading; font.letterSpacing: 0.6; color: Theme.textSecondary }
                    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
                }
                Repeater {
                    model: root.visible ? [["symbols", "diamond", qsTr("Symbols"), backend.symbolCount], ["brushes", "brush", qsTr("Brushes"), backend.documentBrushPresets.length], ["colours", "palette", qsTr("Colours"), backend.documentColors.length],
                            ["gradients", "blend", qsTr("Gradients"), backend.documentGradients.length], ["patterns", "grid-3x3", qsTr("Patterns"), backend.documentPatternIds.length],
                            ["markers", "move-up-right", qsTr("Arrowheads"), backend.markerPresets().length],
                            ["templates", "file-plus", qsTr("Templates"), backend.templates.length]] : []
                    Rectangle {
                        id: railRow
                        activeFocusOnTab: true
                        Accessible.role: Accessible.Button
                        Accessible.name: modelData[2]
                        Accessible.onPressAction: root.category = modelData[0]
                        Keys.onReturnPressed: root.category = modelData[0]
                        Keys.onSpacePressed: root.category = modelData[0]
                        border.width: activeFocus ? 1 : 0; border.color: Theme.accent
                        required property var modelData
                        readonly property bool active: root.category === modelData[0]
                        width: parent.width; height: Theme.hRow + Theme.s2
                        color: active ? Theme.selectionWash : railHover.hovered ? Theme.hovered(Theme.panelBg) : "transparent"
                        Rectangle { visible: railRow.active; width: 2; height: parent.height; color: Theme.accent }
                        Row {
                            anchors.left: parent.left; anchors.leftMargin: Theme.s3
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Theme.s2
                            Icon { anchors.verticalCenter: parent.verticalCenter; name: railRow.modelData[1]; size: Theme.szIcon; color: railRow.active ? Theme.accent : Theme.textSecondary }
                            Text { anchors.verticalCenter: parent.verticalCenter; text: railRow.modelData[2]; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: railRow.active ? Theme.textPrimary : Theme.textSecondary }
                        }
                        Text { anchors.right: parent.right; anchors.rightMargin: Theme.s3; anchors.verticalCenter: parent.verticalCenter; text: railRow.modelData[3]; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                        HoverHandler { id: railHover }
                        TapHandler { onTapped: root.category = railRow.modelData[0] }
                        Tooltip { visible: railHover.hovered; text: railRow.modelData[2]; detail: qsTr("Show this kind of asset.") }
                    }
                }
                Item { width: parent.width; height: Theme.s3 }
                Rectangle {
                    width: parent.width; height: Theme.hDockHeader
                    color: Theme.panelBg
                    Text { anchors.left: parent.left; anchors.leftMargin: Theme.s3; anchors.verticalCenter: parent.verticalCenter; text: qsTr("LIBRARIES"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Theme.wHeading; font.letterSpacing: 0.6; color: Theme.textSecondary }
                    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
                }
                Repeater {
                    model: backend.libraries
                    Rectangle {
                        id: libRow
                        required property var modelData
                        readonly property bool active: root.category === "library" && root.library === modelData.name
                        width: parent.width; height: Theme.hRow + Theme.s2
                        color: active ? Theme.selectionWash : libHover.hovered ? Theme.hovered(Theme.panelBg) : "transparent"
                        Rectangle { visible: libRow.active; width: 2; height: parent.height; color: Theme.accent }
                        Row {
                            anchors.left: parent.left; anchors.leftMargin: Theme.s3
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Theme.s2
                            Icon { anchors.verticalCenter: parent.verticalCenter; name: "book-image"; size: Theme.szIcon; color: libRow.active ? Theme.accent : Theme.textSecondary }
                            Text { anchors.verticalCenter: parent.verticalCenter; text: libRow.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: libRow.active ? Theme.textPrimary : Theme.textSecondary }
                        }
                        Text { anchors.right: parent.right; anchors.rightMargin: Theme.s3; anchors.verticalCenter: parent.verticalCenter; text: libRow.modelData.count; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                        HoverHandler { id: libHover }
                        TapHandler { onTapped: { root.category = "library"; root.library = libRow.modelData.name } }
                        Tooltip { visible: libHover.hovered; text: libRow.modelData.name; detail: qsTr("Open this library’s symbols, colours, patterns and styles.") }
                    }
                }
                Text { visible: backend.libraries.length === 0; x: Theme.s3; width: parent.width - Theme.s3 * 2; topPadding: Theme.s2; wrapMode: Text.WordWrap; text: qsTr("No libraries yet. Save this document's symbols, brushes, colours, gradients, patterns and styles under a name and every document can take from it."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                Item { width: parent.width; height: Theme.s2 }
                Rectangle {
                    x: Theme.s3; width: parent.width - Theme.s3 * 2; height: Theme.hControl; radius: Theme.rControl
                    color: Theme.controlBg; border.width: Theme.hairline; border.color: libName.activeFocus ? Theme.accent : Theme.border
                    TextInput {
                        HoverHandler { id: libNameHover } Tooltip { visible: libNameHover.hovered && !parent.activeFocus; detail: qsTr("Type a name and press Enter to save the document’s assets as a library.") }
                        id: libName
                        objectName: "libraryName"
                            Accessible.name: qsTr("New asset library name")
                        anchors.fill: parent; anchors.leftMargin: Theme.s2
                        verticalAlignment: TextInput.AlignVCenter
                        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                        color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                        onAccepted: { if (text.trim() !== "") { backend.saveToLibrary(text.trim(), {}); root.category = "library"; root.library = text.trim(); text = "" }; focus = false }
                        Text { visible: libName.text === "" && !libName.activeFocus; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Save this document's assets as… ⏎"); font: libName.font; color: Theme.textMuted }
                    }
                }
                Text { x: Theme.s3; width: parent.width - Theme.s3 * 2; topPadding: Theme.s2; wrapMode: Text.WordWrap; text: qsTr("A library is an OmaVector SVG in your data folder; saving into an existing name adds what is new."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            }
        }
        // ── browser ─────────────────────────────────────────────────────
        Item {
            width: parent.width - 220 - (detail.visible ? detail.width : 0); height: parent.height
            Column {
                anchors.fill: parent
                spacing: 0
                Rectangle {
                    width: parent.width; height: Theme.hContextBar
                    color: Theme.panelBg
                    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
                    Row {
                        anchors.left: parent.left; anchors.leftMargin: Theme.s3
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Theme.s2
                        Text { anchors.verticalCenter: parent.verticalCenter; text: root.category === "symbols" ? qsTr("Symbols") : root.category === "brushes" ? qsTr("Brushes") : root.category === "colours" ? qsTr("Colours") : root.category === "gradients" ? qsTr("Gradients") : root.category === "patterns" ? qsTr("Patterns") : qsTr("Library — %1").arg(root.library); font.family: Theme.fontFamily; font.pixelSize: Theme.fsHeading; font.weight: Theme.wHeading; color: Theme.textPrimary }
                        Text { anchors.verticalCenter: parent.verticalCenter; visible: root.category === "symbols"; text: backend.symbolCount === 1 ? qsTr("1 symbol") : qsTr("%1 symbols").arg(backend.symbolCount); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                        SearchField { id: symbolSearch; objectName: "symbolSearch"; tip: qsTr("Filter the symbols by name."); visible: root.category === "symbols"; anchors.verticalCenter: parent.verticalCenter; width: 200; placeholder: qsTr("Filter symbols…"); onTextChanged: root.filter = text }
                    }
                    Row {
                        visible: root.category === "symbols"
                        anchors.right: parent.right; anchors.rightMargin: Theme.s2
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Theme.s1
                        ToolButton { tip: qsTr("Save the selected artwork as a new symbol."); text: qsTr("New from Selection"); showLabel: true; shortcut: "F8"; enabled: backend.selectedCount > 0 && backend.editingSymbol === ""; onClicked: { const id = backend.makeSymbol(); if (id) root.selectedSymbol = id } }
                        ToolButton { tip: qsTr("Return to the Illustrate workspace."); text: qsTr("Back to Illustrate"); showLabel: true; onClicked: root.shell.workspace = "Illustrate" }
                    }
                    Row {
                        visible: root.category === "library"
                        anchors.right: parent.right; anchors.rightMargin: Theme.s2
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Theme.s1
                        ToolButton { tip: qsTr("Add the current document’s symbols, brushes, colours, patterns and styles to this library."); text: qsTr("Add this document's assets"); showLabel: true; onClicked: backend.saveToLibrary(root.library, {}) }
                        ToolButton { tip: qsTr("Open the folder the library is stored in."); text: qsTr("Show folder"); showLabel: true; onClicked: backend.openLibraryFolder() }
                        ToolButton { tip: qsTr("Delete this library from disk."); text: qsTr("Delete library"); showLabel: true; onClicked: { backend.deleteLibrary(root.library); root.category = "symbols" } }
                    }
                }
                Item {
                    width: parent.width; height: parent.height - Theme.hContextBar
                    // Symbols grid
                    EmptyState {
                        anchors.fill: parent
                        visible: root.category === "symbols" && backend.symbolCount === 0
                        iconName: "diamond"
                        title: qsTr("No symbols in this document")
                        description: qsTr("Select artwork in Illustrate and press F8. Every instance placed from a symbol follows edits to its source.")
                        actionText: backend.selectedCount > 0 ? qsTr("Make a symbol from the selection") : qsTr("Go to Illustrate")
                        actionTip: backend.selectedCount > 0 ? qsTr("Turn the selected artwork into a symbol you can place many times.") : qsTr("Switch to the Illustrate workspace to select artwork.")
                        onActionTriggered: { if (backend.selectedCount > 0) root.selectedSymbol = backend.makeSymbol(); else root.shell.workspace = "Illustrate" }
                    }
                    EmptyState {
                        objectName: "noMatchingSymbols"
                        anchors.fill: parent
                        visible: root.category === "symbols" && backend.symbolCount > 0 && root.symbolList.length === 0
                        iconName: "search"
                        title: qsTr("No matching symbols")
                        description: qsTr("Try another name or clear the search to see every symbol.")
                        actionText: qsTr("Clear search")
                        actionTip: qsTr("Empty the search field and show every symbol again.")
                        onActionTriggered: { symbolSearch.text = ""; symbolSearch.focusInput() }
                    }
                    GridView {
                        id: grid
                        objectName: "symbolGrid"
                        visible: root.category === "symbols" && root.symbolList.length > 0
                        anchors.fill: parent
                        anchors.margins: Theme.s3
                        clip: true
                        cellWidth: 148; cellHeight: 156
                        model: root.symbolList
                        C.ScrollBar.vertical: ScrollBar {}
                        delegate: Item {
                            id: card
                            activeFocusOnTab: true
                            Accessible.role: Accessible.Button
                            Accessible.name: modelData.name
                            Accessible.description: qsTr("Press Enter to place this symbol, or Space to select it.")
                            Accessible.onPressAction: root.placeAndShow(modelData.id)
                            Keys.onReturnPressed: root.placeAndShow(modelData.id)
                            Keys.onSpacePressed: root.selectedSymbol = modelData.id
                            objectName: "symbolCard-" + modelData.id
                            required property var modelData
                            readonly property bool active: root.selectedSymbol === modelData.id
                            width: grid.cellWidth; height: grid.cellHeight
                            Rectangle {
                                anchors.fill: parent; anchors.margins: Theme.s1
                                radius: Theme.rPanel
                                color: card.active ? Theme.selectionFill : cardHover.hovered ? Theme.hovered(Theme.panelBg) : Theme.panelBg
                                border.width: card.active || card.activeFocus ? 2 : Theme.hairline
                                border.color: card.active || card.activeFocus ? Theme.accent : Theme.border
                                Column {
                                    anchors.fill: parent; anchors.margins: Theme.s2
                                    spacing: Theme.s1
                                    SymbolPreview { width: parent.width; height: 96; controller: backend; symbolId: card.modelData.id; radius: Theme.rControl; padding: 8 }
                                    Text { width: parent.width; text: card.modelData.name; elide: Text.ElideRight; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                                    Text { width: parent.width; text: card.modelData.instances === 1 ? qsTr("1 instance") : qsTr("%1 instances").arg(card.modelData.instances); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                }
                            }
                            HoverHandler { id: cardHover }
                            TapHandler { onTapped: root.selectedSymbol = card.modelData.id; onDoubleTapped: root.placeAndShow(card.modelData.id) }
                            Tooltip { visible: cardHover.hovered; text: card.modelData.name; detail: qsTr("Click selects the symbol for the actions below; double-click places it on the artboard.") }
                        }
                    }
                    Flickable {
                        visible: root.category === "brushes"
                        anchors.fill: parent; anchors.margins: Theme.s3
                        contentHeight: brushBrowser.implicitHeight; clip: true
                        C.ScrollBar.vertical: ScrollBar {}
                        BrushPresetBrowser { id: brushBrowser; objectName: "documentBrushBrowser"; width: parent.width; shell: root.shell }
                    }
                    // Templates: whole documents to start from. Save this one, start a new one from any.
                    Flickable {
                        visible: root.category === "templates"
                        anchors.fill: parent; anchors.margins: Theme.s3
                        contentHeight: templateCol.implicitHeight
                        clip: true
                        Column {
                            id: templateCol
                            width: parent.width
                            spacing: Theme.s3
                            Row {
                                spacing: Theme.s2
                                SearchField { tip: qsTr("Name to save the current document under as a template."); id: templateName; objectName: "templateName"; width: 260; placeholder: qsTr("Save this document as a template…"); live: false; onAccepted: { if (text.trim() !== "" && backend.saveAsTemplate(text.trim())) text = "" } }
                                ToolButton { tip: qsTr("Save the document as a template that appears in the New dialog."); text: qsTr("Save"); showLabel: true; enabled: templateName.text.trim() !== ""; onClicked: { if (backend.saveAsTemplate(templateName.text.trim())) templateName.text = "" } }
                                ToolButton { tip: qsTr("Open the templates folder."); text: qsTr("Show folder"); showLabel: true; onClicked: backend.openTemplateFolder() }
                            }
                            Text { width: parent.width; wrapMode: Text.WordWrap; text: backend.templates.length === 0 ? qsTr("No templates yet. A template is a whole document — artboards, grids, swatches, artwork — kept to start new documents from. Name this one above to save it.") : qsTr("New document starts an untitled document with the template's content; the template itself is never changed."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            Flow {
                                width: parent.width; spacing: Theme.s2
                                Repeater {
                                    model: backend.templates
                                    delegate: Rectangle {
                                        id: templateTile
                                        required property var modelData
                                        width: 220; height: 196; radius: Theme.rPanel; color: tileHover.hovered ? Theme.hovered(Theme.panelBg) : Theme.panelBg; border.width: Theme.hairline; border.color: Theme.border
                                        HoverHandler { id: tileHover }
                                        TapHandler { onDoubleTapped: backend.newDocumentFromTemplate(templateTile.modelData.name) }
                                        Tooltip { visible: tileHover.hovered; text: templateTile.modelData.name; detail: qsTr("Double-click starts a new document from this template.") }
                                        Column {
                                            anchors.fill: parent; anchors.margins: Theme.s2; spacing: Theme.s1
                                            Rectangle { width: parent.width; height: 120; radius: Theme.rControl; color: "#ffffff"; clip: true
                                                Image { anchors.centerIn: parent; width: parent.width - 8; height: parent.height - 8; source: templateTile.modelData.thumb; fillMode: Image.PreserveAspectFit } }
                                            Text { width: parent.width; text: templateTile.modelData.name; elide: Text.ElideRight; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                                            Text { width: parent.width; text: Math.round(templateTile.modelData.width) + " × " + Math.round(templateTile.modelData.height) + " px · " + (templateTile.modelData.artboards === 1 ? qsTr("1 artboard") : qsTr("%1 artboards").arg(templateTile.modelData.artboards)) + " · " + qsTr("%1 objects").arg(templateTile.modelData.objects); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary; elide: Text.ElideRight }
                                            Row {
                                                spacing: Theme.s1
                                                ToolButton { tip: qsTr("Start a new document from this template."); text: qsTr("New document"); showLabel: true; onClicked: backend.newDocumentFromTemplate(templateTile.modelData.name) }
                                                ToolButton { tip: qsTr("Delete this template."); text: qsTr("Delete"); showLabel: true; onClicked: backend.deleteTemplate(templateTile.modelData.name) }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    // Arrowheads: the marker presets; Start / End put one on the selection's stroke.
                    Flickable {
                        visible: root.category === "markers"
                        anchors.fill: parent; anchors.margins: Theme.s3
                        contentHeight: markerCol.implicitHeight
                        clip: true
                        Column {
                            id: markerCol
                            width: parent.width
                            spacing: Theme.s3
                            Text { width: parent.width; wrapMode: Text.WordWrap; text: backend.selectedCount > 0 ? qsTr("Arrowheads go on the selection's stroke, in its colour, scaled by its width. Start puts one where a path begins, End where it ends.") : qsTr("Select a stroked path, then choose a Start or End arrowhead. They draw in the stroke's colour, scaled by its width."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            Flow {
                                width: parent.width; spacing: Theme.s2
                                Repeater {
                                    model: backend.markerPresets()
                                    delegate: Rectangle {
                                        id: markerTile
                                        required property var modelData
                                        width: 150; height: 92; radius: Theme.rPanel; color: Theme.panelBg; border.width: 1; border.color: (backend.markerStart === modelData.id || backend.markerEnd === modelData.id) ? Theme.accent : Theme.border
                                        Column {
                                            anchors.fill: parent; anchors.margins: Theme.s2; spacing: Theme.s1
                                            Image { width: 96; height: 40; source: markerTile.modelData.thumb; fillMode: Image.PreserveAspectFit; anchors.horizontalCenter: parent.horizontalCenter }
                                            Text { anchors.horizontalCenter: parent.horizontalCenter; text: markerTile.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary }
                                            Row {
                                                anchors.horizontalCenter: parent.horizontalCenter; spacing: Theme.s1
                                                ToolButton { tip: qsTr("Put this arrowhead at the start of the selected paths."); text: qsTr("Start"); showLabel: true; checked: backend.markerStart === markerTile.modelData.id; onClicked: backend.markerStart = backend.markerStart === markerTile.modelData.id ? "" : markerTile.modelData.id }
                                                ToolButton { tip: qsTr("Put this arrowhead at the end of the selected paths."); text: qsTr("End"); showLabel: true; checked: backend.markerEnd === markerTile.modelData.id; onClicked: backend.markerEnd = backend.markerEnd === markerTile.modelData.id ? "" : markerTile.modelData.id }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                    // Colours
                    Flickable {
                        visible: root.category === "colours"
                        anchors.fill: parent; anchors.margins: Theme.s3
                        contentHeight: colourCol.implicitHeight
                        clip: true
                        Column {
                            id: colourCol
                            width: parent.width
                            spacing: Theme.s3
                            Text { text: qsTr("Document colours — click sets the fill, Shift+click the stroke"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            PaletteGrid {
                                objectName: "assets-colours-palette"
                                cellWidth: 44
                                model: root.visible && root.category === "colours" ? (backend.documentColors) : []
                                Text { visible: root.visible && root.category === "colours" && backend.documentColors.length === 0; text: qsTr("No colours in the document yet"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                delegate: SwatchButton { tip: qsTr("Click to fill the selection with this colour; Shift+click sets the stroke."); objectName: "document-color-chip"; required property var modelData; swatch: modelData; size: 40; label: modelData; onClicked: backend.fill = modelData; TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.stroke = parent.swatch } }
                            }
                            Text { text: qsTr("Default palette"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            Flow {
                                width: parent.width; spacing: Theme.s1
                                Repeater { model: root.defaults; SwatchButton { tip: qsTr("Click to fill the selection with this colour; Shift+click sets the stroke."); required property var modelData; swatch: modelData; size: 40; label: modelData; onClicked: backend.fill = modelData; TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.stroke = parent.swatch } } }
                            }
                            Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Manage named colours that update every use in Illustrate's Global Colours tab."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                        }
                    }
                    // Gradients
                    Flickable {
                        visible: root.category === "gradients"
                        anchors.fill: parent; anchors.margins: Theme.s3
                        contentHeight: gradCol.implicitHeight
                        clip: true
                        Column {
                            id: gradCol
                            width: parent.width
                            spacing: Theme.s3
                            Text { text: qsTr("Document gradients — click applies to the fill, Shift+click to the stroke"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            PaletteGrid {
                                objectName: "assets-gradients-palette"
                                cellWidth: 84
                                model: root.visible && root.category === "gradients" ? (backend.documentGradients) : []
                                Text { visible: backend.documentGradients.length === 0; text: qsTr("No gradients in this document yet — press G in Illustrate and drag across a shape"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                delegate: SwatchButton { tip: qsTr("Click to fill the selection with this gradient; Shift+click puts it on the stroke."); required property var modelData; stops: modelData.stops; size: 40; width: 80; label: qsTr("Document gradient"); onClicked: backend.applyGradient("fill", modelData.stops, modelData.kind); TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.applyGradient("stroke", parent.stops, "linear") } }
                            }
                            Text { text: qsTr("Presets"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            Flow {
                                width: parent.width; spacing: Theme.s1
                                Repeater {
                                    model: [[["#FFFFFF", "#0B0E13"]], [["#27C2FF", "#8B5CF6"]], [["#FBBF24", "#EF4444"]], [["#34D399", "#139BCF"]], [["#FFF3E3", "#F4A261"]], [["#EC4899", "#6366F1"]], [["#2A1E3F", "#5B3B8C", "#27C2FF"]], [["#0B0E13", "#727E90", "#E7EDF7"]]]
                                    SwatchButton { tip: qsTr("Click to fill the selection with this gradient.");
                                        required property var modelData
                                        readonly property var preset: modelData[0].map((c, i) => ({ offset: i / (modelData[0].length - 1), color: c }))
                                        stops: preset; size: 40; width: 80; label: qsTr("Preset gradient")
                                        onClicked: backend.applyGradient("fill", preset, "linear")
                                        TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.applyGradient("stroke", parent.preset, "linear") }
                                    }
                                }
                            }
                        }
                    }
                    // A library: everything it holds, by kind.
                    Flickable {
                        visible: root.category === "library" && root.lib !== null
                        objectName: "libraryBrowser"
                        anchors.fill: parent; anchors.margins: Theme.s3
                        contentHeight: libCol.implicitHeight
                        clip: true
                        C.ScrollBar.vertical: ScrollBar {}
                        Column {
                            id: libCol
                            width: parent.width
                            spacing: Theme.s3
                            BrushPresetBrowser { objectName: "libraryBrushBrowser"; width: parent.width; shell: root.shell; libraryName: root.library }
                            Text { text: qsTr("Symbols — double-click places one on the artboard"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            Flow {
                                width: parent.width; spacing: Theme.s2
                                Text { visible: !root.lib || root.lib.symbols.length === 0; text: qsTr("No symbols in this library"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                Repeater {
                                    model: root.lib ? root.lib.symbols : []
                                    delegate: Rectangle {
                                        id: libCard
                                        required property var modelData
                                        width: 140; height: 148; radius: Theme.rPanel
                                        color: libCardHover.hovered ? Theme.hovered(Theme.panelBg) : Theme.panelBg
                                        border.width: Theme.hairline; border.color: Theme.border
                                        Column {
                                            anchors.fill: parent; anchors.margins: Theme.s2
                                            spacing: Theme.s1
                                            Image { width: parent.width; height: 96; source: libCard.modelData.thumb; fillMode: Image.PreserveAspectFit; smooth: true }
                                            Text { width: parent.width; text: libCard.modelData.name; elide: Text.ElideRight; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                                            Text { width: parent.width; text: qsTr("%1 × %2 px").arg(Math.round(libCard.modelData.width)).arg(Math.round(libCard.modelData.height)); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                        }
                                        HoverHandler { id: libCardHover }
                                        TapHandler { onDoubleTapped: { backend.placeLibrarySymbol(root.library, libCard.modelData.id); root.shell.workspace = "Illustrate" } }
                                        Tooltip { visible: libCardHover.hovered; text: libCard.modelData.name; detail: qsTr("Double-click places this library symbol on the artboard.") }
                                    }
                                }
                            }
                            Text { text: qsTr("Colours — click sets the fill, Shift+click the stroke"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            PaletteGrid {
                                objectName: "assets-library-palette"
                                cellWidth: 44
                                model: root.visible && root.category === "library" ? (root.lib ? root.lib.colours : []) : []
                                Text { visible: !root.lib || root.lib.colours.length === 0; text: qsTr("No colours"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                delegate: SwatchButton { tip: qsTr("Click to fill the selection with this colour; Shift+click sets the stroke."); required property var modelData; swatch: modelData; size: 40; label: modelData; onClicked: backend.fill = modelData; TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.stroke = parent.swatch } }
                            }
                            Text { text: qsTr("Global colours — click brings the named colour into this document and applies it to the fill, Shift+click to the stroke"); width: parent.width; wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            PaletteGrid {
                                objectName: "assets-library-global-colours"
                                cellWidth: 44
                                model: root.visible && root.category === "library" ? (root.lib && root.lib.globalColors ? root.lib.globalColors : []) : []
                                Text { visible: !root.lib || !root.lib.globalColors || root.lib.globalColors.length === 0; text: qsTr("No global colours"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                delegate: SwatchButton { tip: qsTr("Click to fill the selection with this library colour; Shift+click sets the stroke."); required property var modelData; swatch: modelData.color; size: 40; label: modelData.spot ? qsTr("%1 (spot)").arg(modelData.name) : modelData.name; onClicked: backend.applyLibraryGlobalColor(root.library, modelData.name, "fill"); TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.applyLibraryGlobalColor(root.library, parent.modelData.name, "stroke") } }
                            }
                            Text { text: qsTr("Gradients — click applies to the fill, Shift+click to the stroke"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            PaletteGrid {
                                objectName: "assets-library-palette"
                                cellWidth: 84
                                model: root.visible && root.category === "library" ? (root.lib ? root.lib.gradients : []) : []
                                Text { visible: !root.lib || root.lib.gradients.length === 0; text: qsTr("No gradients"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                delegate: SwatchButton { tip: qsTr("Click to fill the selection with this gradient; Shift+click puts it on the stroke."); required property var modelData; stops: modelData.stops; size: 40; width: 80; label: modelData.id; onClicked: backend.applyGradient("fill", modelData.stops, modelData.kind); TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.applyGradient("stroke", parent.stops, "linear") } }
                            }
                            Text { text: qsTr("Patterns — click applies to the fill, Shift+click to the stroke"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            PaletteGrid {
                                objectName: "assets-library-palette"
                                cellWidth: 60
                                model: root.visible && root.category === "library" ? (root.lib ? root.lib.patterns : []) : []
                                Text { visible: !root.lib || root.lib.patterns.length === 0; text: qsTr("No patterns"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                delegate: Rectangle {
                                        id: libPat
                                        required property var modelData
                                        width: 56; height: 56; radius: Theme.rControl
                                        color: Theme.controlBg; border.width: Theme.hairline; border.color: Theme.border
                                        Image { anchors.fill: parent; anchors.margins: 2; source: libPat.modelData.thumb; fillMode: Image.PreserveAspectFit; smooth: true }
                                        TapHandler { acceptedModifiers: Qt.NoModifier; onTapped: backend.applyLibraryPattern(root.library, libPat.modelData.id, "fill") }
                                        TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.applyLibraryPattern(root.library, libPat.modelData.id, "stroke") }
                                        Tip { visible: libPatHover.hovered; text: libPat.modelData.name }
                                        HoverHandler { id: libPatHover }
                                    }
                            }
                            Text { text: qsTr("Graphic styles — click applies the whole appearance"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            Flow {
                                width: parent.width; spacing: Theme.s1
                                Text { visible: !root.lib || root.lib.styles.length === 0; text: qsTr("No styles"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                Repeater {
                                    model: root.lib ? root.lib.styles : []
                                    Rectangle {
                                        id: libStyle
                                        required property var modelData
                                        width: styleRow.implicitWidth + Theme.s2 * 2; height: Theme.hControl; radius: Theme.rControl
                                        color: styleHover.hovered ? Theme.controlHover : Theme.controlBg
                                        border.width: Theme.hairline; border.color: Theme.border
                                        HoverHandler { id: styleHover }
                                        TapHandler { onTapped: backend.applyLibraryStyle(root.library, libStyle.modelData.name) }
                                        Tooltip { visible: styleHover.hovered; text: libStyle.modelData.name; detail: qsTr("Click applies this graphic style from the library to the selection.") }
                                        Row { id: styleRow; anchors.centerIn: parent; spacing: Theme.s1
                                            Rectangle { anchors.verticalCenter: parent.verticalCenter; width: 10; height: 10; radius: 2; color: libStyle.modelData.color; border.width: 1; border.color: Theme.border }
                                            Text { anchors.verticalCenter: parent.verticalCenter; text: libStyle.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary } }
                                    }
                                }
                            }
                        }
                    }
                    // Patterns
                    Flickable {
                        visible: root.category === "patterns"
                        anchors.fill: parent; anchors.margins: Theme.s3
                        contentHeight: patCol.implicitHeight
                        clip: true
                        Column {
                            id: patCol
                            width: parent.width
                            spacing: Theme.s3
                            Text { text: qsTr("Document patterns — click applies to the fill, Shift+click to the stroke"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            PaletteGrid {
                                objectName: "assets-patterns-palette"
                                cellWidth: 44
                                model: root.visible && root.category === "patterns" ? (backend.documentPatternIds) : []
                                Text { visible: backend.documentPatternIds.length === 0; text: qsTr("No patterns in this document yet — pick a preset"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                delegate: PatternSwatch { required property var modelData; patternId: modelData; size: 40; label: qsTr("Document pattern"); onPicked: t => backend.applyPattern(t, modelData); onEdit: backend.editPattern(modelData) }
                            }
                            Text { text: qsTr("Presets"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            Flow {
                                width: parent.width; spacing: Theme.s1
                                Repeater { model: backend.patternPresets(); PatternSwatch { required property var modelData; preset: modelData; size: 40; label: modelData; onPicked: t => backend.applyPatternPreset(t, modelData) } }
                            }
                        }
                    }
                }
            }
        }
        // ── detail ──────────────────────────────────────────────────────
        Rectangle {
            id: detail
            visible: root.category === "symbols" && root.current !== null
            width: 300; height: parent.height
            color: Theme.panelBg
            Rectangle { anchors.left: parent.left; width: Theme.hairline; height: parent.height; color: Theme.border }
            Column {
                anchors.fill: parent
                anchors.leftMargin: Theme.hairline
                spacing: 0
                Rectangle {
                    width: parent.width; height: Theme.hDockHeader
                    color: Theme.panelBg
                    Text { anchors.left: parent.left; anchors.leftMargin: Theme.s3; anchors.verticalCenter: parent.verticalCenter; text: qsTr("SYMBOL"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Theme.wHeading; font.letterSpacing: 0.6; color: Theme.textSecondary }
                    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
                }
                Column {
                    width: parent.width
                    padding: Theme.s3
                    spacing: Theme.s2
                    SymbolPreview { width: parent.width - Theme.s3 * 2; height: 180; controller: backend; symbolId: root.current ? root.current.id : ""; radius: Theme.rPanel; padding: 12 }
                    Text { text: qsTr("Name"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                    Rectangle {
                        width: parent.width - Theme.s3 * 2; height: Theme.hControl; radius: Theme.rControl
                        color: Theme.controlBg; border.width: Theme.hairline; border.color: nameInput.activeFocus ? Theme.accent : Theme.border
                        TextInput {
                            HoverHandler { id: symbolNameHover } Tooltip { visible: symbolNameHover.hovered && !parent.activeFocus; detail: qsTr("Rename the symbol; every instance keeps following it.") }
                            id: nameInput
                            objectName: "symbolNameInput"
                            Accessible.name: qsTr("Symbol name")
                            anchors.fill: parent; anchors.leftMargin: Theme.s2
                            verticalAlignment: TextInput.AlignVCenter
                            text: root.current ? root.current.name : ""
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                            color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                            onEditingFinished: { if (root.current && text.trim() !== "" && text !== root.current.name) backend.renameSymbol(root.current.id, text.trim()); focus = false }
                        }
                    }
                    Grid {
                        columns: 2; columnSpacing: Theme.s3; rowSpacing: Theme.s1
                        Text { text: qsTr("Instances"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                        Text { text: root.current ? root.current.instances : 0; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary }
                        Text { text: qsTr("Size"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                        Text { text: root.current ? qsTr("%1 × %2 px").arg(Math.round(root.current.width)).arg(Math.round(root.current.height)) : ""; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary }
                        Text { text: qsTr("Id"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                        Text { text: root.current ? root.current.id : ""; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                    }
                    Item { width: 1; height: Theme.s2 }
                    Column {
                        width: parent.width - Theme.s3 * 2
                        spacing: Theme.s1
                        ToolButton { tip: qsTr("Place an instance of the symbol on the artboard."); width: parent.width; text: qsTr("Place on the artboard"); showLabel: true; onClicked: root.placeAndShow(root.current.id) }
                        ToolButton { tip: qsTr("Open the symbol’s artwork for editing; every instance follows."); width: parent.width; text: qsTr("Edit source"); showLabel: true; onClicked: root.editAndShow(root.current.id) }
                        ToolButton { tip: qsTr("Select every instance of this symbol in the document."); width: parent.width; text: qsTr("Select all instances"); showLabel: true; enabled: root.current && root.current.instances > 0; onClicked: { backend.selectSymbolInstances(root.current.id); root.shell.workspace = "Illustrate" } }
                        ToolButton { tip: qsTr("Replace the symbol’s artwork with the selection."); width: parent.width; text: qsTr("Redefine from selection"); showLabel: true; enabled: backend.selectedCount > 0 && backend.editingSymbol === ""; onClicked: backend.redefineSymbol(root.current.id) }
                        ToolButton { tip: qsTr("Copy the symbol as a new one."); width: parent.width; text: qsTr("Duplicate"); showLabel: true; onClicked: root.selectedSymbol = backend.duplicateSymbol(root.current.id) }
                        ToolButton { tip: qsTr("Delete the symbol; any instances become ordinary artwork."); width: parent.width; text: root.current && root.current.instances > 0 ? qsTr("Delete (instances become artwork)") : qsTr("Delete"); showLabel: true; onClicked: { const id = root.current.id; root.selectedSymbol = ""; backend.deleteSymbol(id) } }
                    }
                }
            }
        }
    }
}
