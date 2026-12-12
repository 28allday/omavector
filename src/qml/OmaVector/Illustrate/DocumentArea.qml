import QtQuick
import OmaVector.Ui
import OmaVector.Canvas
import OmaVector.App

// Document tabs, rulers and the canvas. Keyboard handling for the tools
// lives here because the canvas owns focus while the pointer works.
Rectangle {
    id: root
    property var shell: null
    property string sessionViewKey: "illustrate"
    property alias canvas: canvas
    property alias textEditor: inlineText
    function insertInlineGlyph(ch) {
        if (inlineText.nodeId !== "") {
            const at = input.selectionStart
            if (backend.insertTextDraft(at, input.selectionEnd - at, ch)) {
                input.cursorPosition = at + ch.length
                return true
            }
        }
        return false
    }
    color: Theme.pasteboard

    Column {
        anchors.fill: parent
        spacing: 0
        // ── document tabs ──────────────────────────────────────────────
        DocumentTabs { width: parent.width; height: Theme.hDocTabs; shell: root.shell }
        // ── rulers + canvas ────────────────────────────────────────────
        Item {
            id: canvasHost
            width: parent.width
            height: parent.height - Theme.hDocTabs
            readonly property int r: root.shell && root.shell.rulersVisible ? Theme.hRuler : 0
            PixelGrid {
                id: canvasGrid
                viewport: canvasHost
                region: Qt.rect(canvasHost.r, canvasHost.r, canvasHost.width - canvasHost.r, canvasHost.height - canvasHost.r)
            }
            Rectangle { width: parent.r; height: parent.r; color: Theme.rulerBg; visible: parent.r > 0
                Rectangle { anchors.right: parent.right; width: Theme.hairline; height: parent.height; color: Theme.border }
                Rectangle { anchors.bottom: parent.bottom; height: Theme.hairline; width: parent.width; color: Theme.border } }
            CanvasRuler {
                visible: parent.r > 0
                x: canvas.x; y: 0; width: canvas.width; height: parent.r
                canvas: canvas
                background: Theme.rulerBg; tickColor: Theme.rulerTick; textColor: Theme.rulerText; accentColor: Theme.accent; fontFamily: Theme.fontFamily
            }
            CanvasRuler {
                visible: parent.r > 0
                vertical: true
                x: 0; y: canvas.y; width: parent.r; height: canvas.height
                canvas: canvas
                background: Theme.rulerBg; tickColor: Theme.rulerTick; textColor: Theme.rulerText; accentColor: Theme.accent; fontFamily: Theme.fontFamily
            }
            VectorCanvas {
                id: canvas
                objectName: "canvas"
                // Pinch on a touchpad or touch screen zooms about the fingers.
                PinchHandler { target: null; onScaleChanged: delta => canvas.zoomAt(canvas.zoom * delta, centroid.position) }
                x: canvasGrid.aligned.x; y: canvasGrid.aligned.y
                width: canvasGrid.aligned.width; height: canvasGrid.aligned.height
                sessionViewKey: root.sessionViewKey
                controller: backend
                pasteboardColor: Theme.pasteboard
                accentColor: Theme.accent
                labelColor: Theme.textSecondary
                gridColor: Theme.gridLine
                guideColor: Theme.guide
                fontFamily: Theme.fontFamily
                focus: true
                onTextPlaced: (id, fresh) => { inlineText.begin(id, fresh); if (!fresh && backend.tool === "text") inlineText.caretAtPointer() }
                onArtboardClicked: i => { if (root.shell && backend.artboards[i]) root.shell.artboardGeometryDialog.edit(backend.artboards[i].id) }
                Keys.onPressed: e => {
                    if (e.key === Qt.Key_Space && !e.isAutoRepeat) { canvas.spaceHeld = true; e.accepted = true }
                    else if (e.key === Qt.Key_Return || e.key === Qt.Key_Enter) { if (canvas.penActive) { canvas.finishPen(); e.accepted = true } }
                    else if (e.key === Qt.Key_Escape) { if (canvas.penActive || canvas.interacting) canvas.cancelInteraction(); else if (backend.tool === "livepaintselect" && backend.livePaintSelectionCount > 0) backend.clearLivePaintSelection(); else if (backend.tool === "slice" && backend.selectedSliceIndex >= 0) backend.selectedSliceIndex = -1; else if (backend.tool === "node" && canvas.selectedAnchors > 0) canvas.clearAnchors(); else if (backend.isolatedGroup !== "") backend.exitIsolation(); else if (backend.selectedCount > 0) backend.clearSelection(); else if (backend.editingSymbol !== "" || backend.editingClip !== "" || backend.editingPattern !== "") backend.exitSymbolEdit(true); else backend.tool = "select"; e.accepted = true }
                    else if (e.key === Qt.Key_Backspace) { if (canvas.penActive) canvas.penDeleteLast(); else if (backend.tool === "slice" && backend.selectedSliceIndex >= 0) backend.deleteSelectedSlice(); else if (backend.tool === "livepaintselect" && backend.livePaintSelectionCount > 0) backend.clearLivePaintSelectionPaint(); else if (backend.tool === "puppet" && backend.selectionHasPuppet) backend.removePuppetPin(backend.selectedPuppetPin); else if (backend.tool === "gradient" && backend.freeformActive) backend.removeFreeformPoint(backend.freeformTarget, backend.selectedFreeformPoint); else if (canvas.selectedAnchors > 0) canvas.deleteAnchors(); else if (backend.tool === "gradient" && backend.fillStops.length > 0) { if (backend.fillStops.length > 2) backend.removeStop("fill", backend.selectedStop) } else backend.deleteSelection(); e.accepted = true }
                    else if (e.key === Qt.Key_Delete) { if (canvas.penActive) canvas.penDeleteLast(); else if (backend.tool === "slice" && backend.selectedSliceIndex >= 0) backend.deleteSelectedSlice(); else if (backend.tool === "livepaintselect" && backend.livePaintSelectionCount > 0) backend.clearLivePaintSelectionPaint(); else if (backend.tool === "puppet" && backend.selectionHasPuppet) backend.removePuppetPin(backend.selectedPuppetPin); else if (backend.tool === "gradient" && backend.freeformActive) backend.removeFreeformPoint(backend.freeformTarget, backend.selectedFreeformPoint); else if (canvas.selectedAnchors > 0) canvas.deleteAnchors(); else if (backend.tool === "gradient" && backend.fillStops.length > 0) { if (backend.fillStops.length > 2) backend.removeStop("fill", backend.selectedStop) } else backend.deleteSelection(); e.accepted = true }
                    else if ((e.key === Qt.Key_Up || e.key === Qt.Key_Down) && (canvas.interacting || backend.selectedCount === 0) && (["polygon", "star", "spiral", "roundedrect", "arc", "rectgrid", "polargrid"].indexOf(backend.tool) >= 0)) { canvas.drawSidesDelta(e.key === Qt.Key_Up ? 1 : -1); e.accepted = true }
                    else if ((e.key === Qt.Key_Left || e.key === Qt.Key_Right) && (canvas.interacting || backend.selectedCount === 0) && (backend.tool === "rectgrid" || backend.tool === "polargrid")) { canvas.drawColumnsDelta(e.key === Qt.Key_Right ? 1 : -1); e.accepted = true }
                    else if (e.key === Qt.Key_Left || e.key === Qt.Key_Right || e.key === Qt.Key_Up || e.key === Qt.Key_Down) {
                        const s = backend.nudgeStep * ((e.modifiers & Qt.ShiftModifier) ? 10 : 1)
                        backend.nudge(e.key === Qt.Key_Left ? -s : e.key === Qt.Key_Right ? s : 0, e.key === Qt.Key_Up ? -s : e.key === Qt.Key_Down ? s : 0)
                        e.accepted = true
                    }
                }
                Keys.onReleased: e => { if (e.key === Qt.Key_Space && !e.isAutoRepeat) { canvas.spaceHeld = false; e.accepted = true } }
            }
            Rectangle {
                objectName: "previewErrorBanner"
                visible: canvas.previewError !== "" && !backend.outlineMode
                x: canvas.x + Theme.s3; y: canvas.y + Theme.s3
                width: Math.min(540, canvas.width - Theme.s3 * 2)
                height: failureContent.height + Theme.s3 * 2
                z: 10
                color: Theme.panelRaised
                border.color: Theme.accent
                radius: 4
                Column {
                    id: failureContent
                    x: Theme.s3; y: Theme.s3; width: parent.width - Theme.s3 * 2
                    spacing: Theme.s2
                    Text { text: qsTr("Artwork preview unavailable"); color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; font.bold: true }
                    Text { width: parent.width; text: canvas.previewError; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; wrapMode: Text.WordWrap }
                    Text { width: parent.width; text: qsTr("The document is still open. Outline view lets you inspect its paths."); color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; wrapMode: Text.WordWrap }
                    ToolButton { tip: qsTr("Switch to outline view, which draws every path as a thin line without fills or effects."); objectName: "previewShowOutlines"; text: qsTr("Show outlines"); showLabel: true; onClicked: backend.outlineMode = true }
                }
            }
            // ── symbol editing banner ──────────────────────────────────
            // Isolation mode: the symbol's content is the
            // document until Exit; the rest of the artwork is faded context.
            Rectangle {
                objectName: "symbolBanner"
                visible: backend.editingSymbol !== ""
                x: parent.r; y: parent.r
                width: parent.width - parent.r
                height: Theme.hContextBar
                color: Theme.panelRaised
                Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.accent }
                Row {
                    anchors.left: parent.left; anchors.leftMargin: Theme.s3
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.s2
                    Icon { anchors.verticalCenter: parent.verticalCenter; name: "diamond"; size: Theme.szIcon; color: Theme.accent }
                    Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Editing symbol"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                    Text { anchors.verticalCenter: parent.verticalCenter; text: backend.editingSymbolName; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; font.weight: Theme.wHeading; color: Theme.textPrimary }
                    Text { anchors.verticalCenter: parent.verticalCenter; text: backend.editingSymbolInstances === 1 ? qsTr("— 1 instance follows your changes") : qsTr("— %1 instances follow your changes").arg(backend.editingSymbolInstances); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                }
                Row {
                    anchors.right: parent.right; anchors.rightMargin: Theme.s2
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.s1
                    ToolButton { tip: qsTr("Leave without changing the symbol."); text: qsTr("Cancel"); showLabel: true; onClicked: backend.exitSymbolEdit(false) }
                    ToolButton { tip: qsTr("Finish editing the symbol; every instance takes the changes."); text: qsTr("Exit Symbol"); showLabel: true; shortcut: "Esc"; onClicked: backend.exitSymbolEdit(true) }
                }
            }
            // ── guide context menu (right-click a guide) ────────────────
            ContextMenu {
                id: guideMenu
                parent: canvas
                property string guideId: ""
                readonly property var guide: { for (const g of backend.guides) if (g.id === guideId) return g; return null }
                MenuAction { text: guideMenu.guide && guideMenu.guide.locked ? qsTr("Unlock Guide") : qsTr("Lock Guide"); onTriggered: backend.setGuideLocked(guideMenu.guideId, !(guideMenu.guide && guideMenu.guide.locked)) }
                MenuSep {}
                MenuAction { text: qsTr("Default Colour"); checkable: true; checked: guideMenu.guide && guideMenu.guide.color === ""; onTriggered: backend.setGuideColor(guideMenu.guideId, "transparent") }
                MenuAction { text: qsTr("Magenta"); checkable: true; checked: guideMenu.guide && guideMenu.guide.color === "#FF3DA6"; onTriggered: backend.setGuideColor(guideMenu.guideId, "#FF3DA6") }
                MenuAction { text: qsTr("Yellow"); checkable: true; checked: guideMenu.guide && guideMenu.guide.color === "#FFE066"; onTriggered: backend.setGuideColor(guideMenu.guideId, "#FFE066") }
                MenuAction { text: qsTr("Green"); checkable: true; checked: guideMenu.guide && guideMenu.guide.color === "#3DDC84"; onTriggered: backend.setGuideColor(guideMenu.guideId, "#3DDC84") }
                MenuAction { text: qsTr("Orange"); checkable: true; checked: guideMenu.guide && guideMenu.guide.color === "#FF8A3D"; onTriggered: backend.setGuideColor(guideMenu.guideId, "#FF8A3D") }
                MenuAction { text: qsTr("White"); checkable: true; checked: guideMenu.guide && guideMenu.guide.color === "#FFFFFF"; onTriggered: backend.setGuideColor(guideMenu.guideId, "#FFFFFF") }
                MenuSep {}
                MenuAction { text: qsTr("Delete Guide"); onTriggered: backend.removeGuide(guideMenu.guideId) }
            }
            Connections { target: canvas; function onGuideMenuRequested(id, x, y) { guideMenu.guideId = id; guideMenu.popup(x, y) } }
            // ── canvas context menu (right-click the artwork or the canvas) ──
            ContextMenu {
                id: canvasMenu
                objectName: "canvasMenu"
                gutter: false
                parent: canvas
                readonly property bool any: backend.selectedCount > 0
                MenuAction { text: qsTr("Cut"); shortcut: "Ctrl+X"; enabled: canvasMenu.any; onTriggered: backend.cut() }
                MenuAction { text: qsTr("Copy"); shortcut: "Ctrl+C"; enabled: canvasMenu.any; onTriggered: backend.copy() }
                MenuAction { text: qsTr("Paste"); shortcut: "Ctrl+V"; onTriggered: backend.paste() }
                MenuAction { text: qsTr("Paste in Place"); shortcut: "Ctrl+Shift+V"; onTriggered: backend.paste("place") }
                MenuAction { text: qsTr("Duplicate"); enabled: canvasMenu.any; onTriggered: backend.duplicateSelection() }
                MenuAction { text: qsTr("Delete"); shortcut: "Del"; enabled: canvasMenu.any; onTriggered: backend.deleteSelection() }
                MenuSep {}
                MenuAction { text: qsTr("Group"); shortcut: "Ctrl+G"; enabled: canvasMenu.any; onTriggered: backend.groupSelection() }
                MenuAction { text: qsTr("Ungroup"); shortcut: "Shift+Ctrl+G"; enabled: backend.selectionIsGroup; onTriggered: backend.ungroupSelection() }
                MenuSep {}
                ContextMenu {
                    title: qsTr("Arrange"); gutter: false
                    MenuAction { text: qsTr("Bring to Front"); shortcut: "Shift+Ctrl+]"; enabled: canvasMenu.any; onTriggered: backend.arrange("front") }
                    MenuAction { text: qsTr("Bring Forward"); shortcut: "Ctrl+]"; enabled: canvasMenu.any; onTriggered: backend.arrange("forward") }
                    MenuAction { text: qsTr("Send Backward"); shortcut: "Ctrl+["; enabled: canvasMenu.any; onTriggered: backend.arrange("backward") }
                    MenuAction { text: qsTr("Send to Back"); shortcut: "Shift+Ctrl+["; enabled: canvasMenu.any; onTriggered: backend.arrange("back") }
                }
                ContextMenu {
                    title: qsTr("Rotate and Flip"); gutter: false
                    MenuAction { text: qsTr("Rotate 90° Clockwise"); enabled: canvasMenu.any; onTriggered: backend.rotateSelection(90) }
                    MenuAction { text: qsTr("Rotate 90° Anticlockwise"); enabled: canvasMenu.any; onTriggered: backend.rotateSelection(-90) }
                    MenuAction { text: qsTr("Flip Horizontal"); enabled: canvasMenu.any; onTriggered: backend.flip("h") }
                    MenuAction { text: qsTr("Flip Vertical"); enabled: canvasMenu.any; onTriggered: backend.flip("v") }
                }
                ContextMenu {
                    title: qsTr("Clipping Mask"); gutter: false
                    MenuAction { text: qsTr("Make"); shortcut: "Ctrl+7"; enabled: backend.canMakeClip; onTriggered: backend.makeClippingMask() }
                    MenuAction { text: qsTr("Release"); shortcut: "Alt+Ctrl+7"; enabled: backend.selectionClipped; onTriggered: backend.releaseClippingMask() }
                }
                MenuSep {}
                MenuAction { text: qsTr("Lock"); shortcut: "Ctrl+2"; enabled: canvasMenu.any; onTriggered: backend.lockSelection() }
                MenuAction { text: qsTr("Unlock All"); shortcut: "Alt+Ctrl+2"; onTriggered: backend.unlockAll() }
                MenuAction { text: qsTr("Hide"); shortcut: "Ctrl+3"; enabled: canvasMenu.any; onTriggered: backend.hideSelection() }
                MenuAction { text: qsTr("Show All"); shortcut: "Alt+Ctrl+3"; onTriggered: backend.showAll() }
                MenuSep {}
                MenuAction { text: qsTr("Select All"); shortcut: "Ctrl+A"; onTriggered: backend.selectAll() }
            }
            Connections { target: canvas; function onContextMenuRequested(x, y) { canvasMenu.popup(x, y) } }
            // ── clip editing banner ────────────────────────────────────
            Rectangle {
                objectName: "clipBanner"
                readonly property bool pattern: backend.editingPattern !== ""
                visible: backend.editingClip !== "" || pattern
                x: parent.r; y: parent.r
                width: parent.width - parent.r
                height: Theme.hContextBar
                color: Theme.panelRaised
                Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.accent }
                Row {
                    anchors.left: parent.left; anchors.leftMargin: Theme.s3
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.s2
                    Icon { anchors.verticalCenter: parent.verticalCenter; name: parent.parent.pattern ? "grid-3x3" : backend.editingClipKind === "mask" ? "blend" : "crop"; size: Theme.szIcon; color: Theme.accent }
                    Text { anchors.verticalCenter: parent.verticalCenter; text: parent.parent.pattern ? qsTr("Editing the tile of pattern") : backend.editingClipKind === "mask" ? qsTr("Editing the opacity mask of") : qsTr("Editing the clipping path of"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                    Text { anchors.verticalCenter: parent.verticalCenter; text: parent.parent.pattern ? backend.editingPattern : backend.editingClipName; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; font.weight: Theme.wHeading; color: Theme.textPrimary }
                    Text { anchors.verticalCenter: parent.verticalCenter; text: parent.parent.pattern ? qsTr("— what lies inside the dashed tile repeats; every use follows") : qsTr("— move, reshape or restyle it; the rest of the artwork is context"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                }
                Row {
                    anchors.right: parent.right; anchors.rightMargin: Theme.s2
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.s1
                    ComboField {
                        objectName: "patternTileType"
                        visible: backend.editingPattern !== ""
                        width: 136
                        caption: qsTr("Tile")
                        tip: qsTr("Choose how the pattern repeats: Grid, Brick by Row/Column, or Hex by Row/Column.")
                        readonly property var types: ["grid", "brick-row", "brick-col", "hex-row", "hex-col"]
                        model: [qsTr("Grid"), qsTr("Brick by Row"), qsTr("Brick by Col"), qsTr("Hex by Row"), qsTr("Hex by Col")]
                        currentIndex: Math.max(0, types.indexOf(backend.editingPatternTileType))
                        onActivated: i => backend.setEditingPatternTiling(types[i], backend.editingPatternBrickOffset)
                    }
                    ComboField {
                        objectName: "patternBrickOffset"
                        visible: backend.editingPattern !== "" && (backend.editingPatternTileType === "brick-row" || backend.editingPatternTileType === "brick-col")
                        width: 96
                        caption: qsTr("Offset")
                        tip: qsTr("Fractional brick offset between alternating rows or columns.")
                        readonly property var offsets: [0.25, 1.0 / 3.0, 0.5, 2.0 / 3.0, 0.75]
                        model: ["1/4", "1/3", "1/2", "2/3", "3/4"]
                        currentIndex: {
                            let best = 2, bestD = 99
                            for (let k = 0; k < offsets.length; ++k) {
                                const d = Math.abs(offsets[k] - backend.editingPatternBrickOffset)
                                if (d < bestD) { bestD = d; best = k }
                            }
                            return best
                        }
                        onActivated: i => backend.setEditingPatternTiling(backend.editingPatternTileType, offsets[i])
                    }
                    ToolButton { tip: backend.editingPattern !== "" ? qsTr("Stop editing the tile and throw away the changes.") : backend.editingClipKind === "mask" ? qsTr("Stop editing the opacity mask and throw away the changes.") : qsTr("Stop editing the clipping path and throw away the changes."); text: qsTr("Cancel"); showLabel: true; onClicked: backend.exitSymbolEdit(false) }
                    ToolButton { tip: backend.editingPattern !== "" ? qsTr("Keep the new tile; every use of the pattern follows.") : backend.editingClipKind === "mask" ? qsTr("Keep the changes to the opacity mask.") : qsTr("Keep the changes to the clipping path."); text: qsTr("Apply"); showLabel: true; shortcut: "Esc"; onClicked: backend.exitSymbolEdit(true) }
                }
            }
            // ── Global Edit banner ─────────────────────────────────────
            Rectangle {
                objectName: "globalEditBanner"
                visible: backend.globalEditActive && backend.editingClip === "" && backend.editingPattern === ""
                x: parent.r; y: parent.r
                width: parent.width - parent.r
                height: Theme.hContextBar
                color: Theme.panelRaised
                Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.warning }
                Row {
                    anchors.left: parent.left; anchors.leftMargin: Theme.s3
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.s2
                    Icon { anchors.verticalCenter: parent.verticalCenter; name: "sparkles"; size: Theme.szIcon; color: Theme.warning }
                    Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Global Edit — %1 matching object(s)").arg(backend.globalEditMatchCount); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; font.weight: Theme.wHeading; color: Theme.textPrimary }
                }
                Row {
                    anchors.right: parent.right; anchors.rightMargin: Theme.s2
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.s1
                    ToolButton { objectName: "globalEditSyncBtn"; text: qsTr("Sync to Matches"); showLabel: true; checked: true; tip: qsTr("Propagate geometry and style edits from the source object to all matching objects."); onClicked: backend.propagateGlobalEdit() }
                    ToolButton { objectName: "globalEditSelectBtn"; text: qsTr("Select All"); showLabel: true; tip: qsTr("Select the source object together with every matching object."); onClicked: backend.selectGlobalEditMatches() }
                    ToolButton { objectName: "globalEditDoneBtn"; text: qsTr("Done"); showLabel: true; tip: qsTr("Exit Global Edit mode."); onClicked: backend.stopGlobalEdit() }
                }
            }
            // ── inline text editing ────────────────────────────────────
            // A TextInput laid over the text node at its own size, angle and
            // colour; the canvas skips drawing the node meanwhile. Enter starts
            // a new line; Esc, Ctrl+Enter or a click elsewhere commits (one
            // undo step), and an emptied text object is removed.
            Item {
                id: inlineText
                objectName: "inlineText"
                property string nodeId: ""
                property bool fresh: false
                property var frame: ({})
                property string baseText: ""
                property string draftText: ""
                property var editLog: []
                property alias text: input.text
                visible: nodeId !== ""
                x: canvas.x + (frame.x || 0); y: canvas.y + (frame.y || 0)
                rotation: frame.angle || 0
                transformOrigin: Item.TopLeft
                function refresh() { if (nodeId !== "") frame = canvas.textFrame(nodeId) }
                function insertGlyph(ch) {
                    if (nodeId === "" || !ch) return false
                    const at = input.selectionStart
                    if (backend.insertTextDraft(at, input.selectionEnd - at, ch)) {
                        input.cursorPosition = at + ch.length
                        return true
                    }
                    return false
                }
                function begin(id, isFresh) {
                    if (nodeId !== "" && nodeId !== id) { commit(); if (nodeId !== "") return }
                    backend.stopTextDraft()
                    nodeId = id; fresh = isFresh
                    refresh()
                    baseText = frame.text || ""; draftText = baseText; editLog = []
                    input.text = frame.text || ""
                    if (!backend.observeTextDraft(input.textDocument, frame.storyId, baseText)) { finish(false); return }
                    backend.paragraphEditContext = true
                    canvas.editingTextId = id
                    input.forceActiveFocus()
                    if (!isFresh) input.selectAll(); else input.cursorPosition = input.text.length
                }
                // The Type tool clicked existing text: the caret goes where the
                // click landed. Anywhere else the whole text stays selected.
                function caretAtPointer() {
                    if (nodeId === "") return
                    const v = canvas.docToView(canvas.pointer)
                    const p = input.mapFromItem(canvas, v.x, v.y)
                    if (p.x < -4 || p.y < -4 || p.x > input.width + 4 || p.y > input.height + 4) return
                    input.cursorPosition = input.positionAt(p.x, p.y)
                }
                function cancelEdit() { cancel() }
                function publishDraft() {
                    backend.setDocumentUiState("textDraft", {id: nodeId, storyId: frame.storyId, baseText: baseText, edits: editLog, text: draftText, fresh: fresh})
                }
                function commitDraft() {
                    if (nodeId === "") return true
                    backend.stopTextDraft()
                    if (!backend.editSelectionText(frame.storyId, baseText, editLog, draftText)) { finish(false); return false }
                    if (draftText !== "") fresh = false
                    baseText = draftText; editLog = []; publishDraft()
                    return true
                }
                function finish(preserveRange) {
                    const id = nodeId, hadFocus = input.activeFocus
                    backend.stopTextDraft(); backend.setDocumentUiState("textDraft", {})
                    nodeId = ""; editLog = []
                    if (!preserveRange) { backend.paragraphEditContext = false; backend.setEditRange(0, 0) }
                    canvas.editingTextId = ""; if (hadFocus) canvas.forceActiveFocus(); return id
                }
                // keepSelection: the keyboard moved to a panel, so characters
                // still selected stay the target of its character controls.
                // A bare caret never outlives the edit: the committed text is
                // then formatted as a whole object.
                function commit() { commitText(false) }
                function commitKeepingSelection() { commitText(true) }
                function commitText(keepSelection) {
                    if (nodeId === "") return
                    const t = draftText, wasFresh = fresh
                    if (t !== "") { if (!commitDraft()) return }
                    else {
                        backend.stopTextDraft()
                        // Verify the exact source selection before the
                        // empty-object deletion path; it remains one undo.
                        if (!backend.editSelectionText(frame.storyId, baseText, [], baseText)) { finish(false); return }
                    }
                    finish(keepSelection && backend.editRangeLength > 0)
                    if (t === "") { if (wasFresh) backend.undo(); else backend.deleteSelection(); return }
                }
                function cancel() {
                    if (nodeId === "") return
                    const wasFresh = fresh
                    finish(false)
                    if (wasFresh) backend.undo()
                }
                Connections {
                    target: backend
                    function onTextDraftChanged(storyId, edits, text, delta, caret) {
                        if (inlineText.nodeId === "" || storyId !== inlineText.frame.storyId) return
                        inlineText.editLog = edits; inlineText.draftText = text
                        if (caret >= 0) input.cursorPosition = Math.max(0, Math.min(caret, text.length))
                        inlineText.publishDraft()
                    }
                    function onTextDraftInvalidated(reason) { if (inlineText.nodeId !== "") inlineText.finish(false) }
                }
                Connections { target: canvas; function onViewChanged() { inlineText.refresh() } }
                Connections { target: backend; function onSceneChanged() { inlineText.refresh() } }
                FontMetrics { id: fm; font: input.font }
                Rectangle {
                    x: input.x - 3; y: input.y - 1; width: input.width + 6; height: input.height + 2
                    color: "transparent"; border.width: 1; border.color: Theme.accent; radius: 2
                }
                // Enter starts a new line; Esc, Ctrl+Enter or a click elsewhere
                // commits. Area text wraps inside its frame; point text grows.
                TextEdit {
                    id: input
                    textFormat: TextEdit.PlainText
                    onTextEdited: backend.confirmTextDraftEdit()
                    readonly property real textScale: inlineText.frame.scale || 1
                    readonly property bool area: inlineText.frame.kind === "area"
                    x: area || inlineText.frame.anchor === "start" || !inlineText.frame.anchor ? 0 : inlineText.frame.anchor === "middle" ? -contentWidth / 2 : -contentWidth
                    y: area ? 0 : -fm.ascent
                    width: area ? Math.max(inlineText.frame.boxWidth || 40, 12) : Math.max(contentWidth + 2, 12)
                    height: area ? Math.max(inlineText.frame.boxHeight || fm.height, fm.height) : Math.max(contentHeight, fm.height)
                    wrapMode: area ? TextEdit.WrapAtWordBoundaryOrAnywhere : TextEdit.NoWrap
                    horizontalAlignment: area ? (inlineText.frame.align === "center" ? TextEdit.AlignHCenter : inlineText.frame.align === "right" ? TextEdit.AlignRight : inlineText.frame.align === "justify" ? TextEdit.AlignJustify : TextEdit.AlignLeft) : TextEdit.AlignLeft
                    font.family: inlineText.frame.family || Theme.fontFamily
                    font.pixelSize: Math.max(1, (inlineText.frame.size || 24) * textScale)
                    font.weight: inlineText.frame.weight || 400
                    font.italic: inlineText.frame.italic || false
                    font.letterSpacing: (inlineText.frame.letterSpacing || 0) * textScale
                    font.wordSpacing: (inlineText.frame.wordSpacing || 0) * textScale
                    font.capitalization: inlineText.frame.uppercase ? Font.AllUppercase : Font.MixedCase
                    color: inlineText.frame.color || Theme.textPrimary
                    selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                    selectByMouse: true
                    persistentSelection: true
                    // The selected characters are what the character controls format next.
                    onSelectionStartChanged: if (inlineText.nodeId !== "") backend.setEditRange(selectionStart, selectionEnd - selectionStart)
                    onSelectionEndChanged: if (inlineText.nodeId !== "") backend.setEditRange(selectionStart, selectionEnd - selectionStart)
                    Keys.onShortcutOverride: e => { if (((e.modifiers & Qt.ControlModifier) && (e.key === Qt.Key_Z || e.key === Qt.Key_Y || e.key === Qt.Key_V)) || (e.key === Qt.Key_Insert && (e.modifiers & Qt.ShiftModifier))) e.accepted = true }
                    Keys.onPressed: e => {
                        if ((e.modifiers & Qt.ControlModifier) && (e.key === Qt.Key_Z || e.key === Qt.Key_Y)) {
                            if (e.key === Qt.Key_Y || (e.modifiers & Qt.ShiftModifier)) backend.redoTextDraft(); else backend.undoTextDraft()
                            e.accepted = true
                        }
                        else if (((e.modifiers & Qt.ControlModifier) && e.key === Qt.Key_V) || (e.key === Qt.Key_Insert && (e.modifiers & Qt.ShiftModifier))) {
                            const at = input.selectionStart, suffix = inlineText.draftText.length - input.selectionEnd
                            if (backend.pasteTextDraft(at, input.selectionEnd - at)) input.cursorPosition = inlineText.draftText.length - suffix
                            e.accepted = true
                        }
                        else if ((e.key === Qt.Key_Return || e.key === Qt.Key_Enter) && (e.modifiers & Qt.ControlModifier)) { inlineText.commit(); e.accepted = true }
                        else if ((e.key === Qt.Key_Return || e.key === Qt.Key_Enter) && (e.modifiers & Qt.ShiftModifier)) { const at = input.selectionStart; if (backend.insertTextDraft(at, input.selectionEnd - at, "\u2028")) input.cursorPosition = at + 1; e.accepted = true }
                        else if (e.key === Qt.Key_Escape) { inlineText.commit(); e.accepted = true }
                        else if (e.key === Qt.Key_Tab && !(e.modifiers & Qt.ControlModifier)) { const at = input.selectionStart; if (backend.insertTextDraft(at, input.selectionEnd - at, "\t")) input.cursorPosition = at + 1; e.accepted = true }
                        else if ((e.modifiers & Qt.ControlModifier) && (e.key === Qt.Key_B || e.key === Qt.Key_I || e.key === Qt.Key_U) && selectionEnd > selectionStart) {
                            const s = selectionStart, l = selectionEnd - selectionStart
                            if (!inlineText.commitDraft()) { e.accepted = true; return }
                            backend.setEditRange(s, l)
                            if (e.key === Qt.Key_B) backend.toggleRangeBold(); else if (e.key === Qt.Key_I) backend.toggleRangeItalic(); else backend.toggleRangeUnderline()
                            if (!backend.observeTextDraft(input.textDocument, inlineText.frame.storyId, inlineText.baseText)) inlineText.finish(false)
                            e.accepted = true
                        }
                    }
                    onActiveFocusChanged: if (!activeFocus && inlineText.nodeId !== "") inlineText.commitKeepingSelection()
                    Text { visible: input.text === ""; text: input.area ? qsTr("Type… (Enter for a new line, Esc to finish)") : qsTr("Type…"); font: input.font; color: Theme.textMuted; opacity: 0.6; width: input.width; wrapMode: Text.Wrap }
                }
            }
            DropArea {
                anchors.fill: parent
                keys: ["text/uri-list"]
                onDropped: drop => { for (const u of drop.urls) { if (String(u).toLowerCase().endsWith(".svg")) { if (root.shell) root.shell.requestDocumentAction({kind: "open", url: u}); break } } }
                Rectangle { anchors.fill: parent; color: "transparent"; border.width: parent.containsDrag ? 2 : 0; border.color: Theme.dropValid }
            }

            // Navigator minimap overlay (bottom-right)
            Timer {
                id: navRefreshTimer
                interval: 160
                repeat: false
                onTriggered: if (backend.showNavigator) backend.refreshNavigator()
            }
            Connections {
                target: backend
                function onSceneChanged() { if (backend.showNavigator) navRefreshTimer.restart() }
                function onStructureChanged() { if (backend.showNavigator) navRefreshTimer.restart() }
                function onViewChanged() { if (backend.showNavigator && backend.navigatorDataUri === "") backend.refreshNavigator() }
            }
            Rectangle {
                id: navigatorCard
                objectName: "navigatorPanel"
                visible: backend.showNavigator
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.rightMargin: Theme.s3
                anchors.bottomMargin: Theme.s3
                width: 236
                height: 204
                radius: Theme.rPanel
                color: Theme.panelBg
                border.width: Theme.hairline
                border.color: Theme.border
                z: 20
                MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onWheel: wheel => wheel.accepted = true }
                Column {
                    anchors.fill: parent
                    anchors.margins: 8
                    spacing: 6
                    Row {
                        width: parent.width
                        spacing: 4
                        Text {
                            width: parent.width - 24
                            anchors.verticalCenter: parent.verticalCenter
                            text: qsTr("Navigator")
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Font.DemiBold
                            color: Theme.textPrimary
                        }
                        IconButton {
                            objectName: "navigatorCloseBtn"
                            implicitWidth: 20; implicitHeight: 20
                            iconName: "x"; text: qsTr("Close Navigator")
                            tip: qsTr("Hide the Navigator minimap.")
                            onClicked: backend.showNavigator = false
                        }
                    }
                    Rectangle {
                        id: navThumb
                        objectName: "navigatorThumb"
                        width: 220; height: 148
                        radius: Theme.rControl
                        color: Theme.pasteboard
                        border.width: Theme.hairline; border.color: Theme.border
                        clip: true
                        Image {
                            anchors.fill: parent
                            source: backend.navigatorDataUri
                            fillMode: Image.PreserveAspectFit
                            smooth: true
                            cache: false
                        }
                        // Live viewport rectangle
                        Rectangle {
                            id: navViewportBox
                            readonly property rect nb: backend.navigatorBounds
                            readonly property rect vr: (canvas.panX, canvas.panY, canvas.zoom, canvas.width, canvas.height, canvas.visibleDocRect())
                            readonly property bool ok: nb.width > 0 && nb.height > 0 && vr.width > 0 && vr.height > 0
                            visible: ok
                            x: ok ? (vr.x - nb.x) / nb.width * navThumb.width : 0
                            y: ok ? (vr.y - nb.y) / nb.height * navThumb.height : 0
                            width: ok ? Math.max(8, vr.width / nb.width * navThumb.width) : 0
                            height: ok ? Math.max(8, vr.height / nb.height * navThumb.height) : 0
                            color: Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.14)
                            border.width: 1.5
                            border.color: Theme.accent
                        }
                        MouseArea {
                            anchors.fill: parent
                            function panTo(mx, my) {
                                const nb = backend.navigatorBounds
                                if (nb.width <= 0 || nb.height <= 0) return
                                const dx = nb.x + (mx / navThumb.width) * nb.width
                                const dy = nb.y + (my / navThumb.height) * nb.height
                                canvas.centerOnDoc(dx, dy)
                            }
                            onPressed: m => panTo(m.x, m.y)
                            onPositionChanged: m => { if (pressed) panTo(m.x, m.y) }
                        }
                    }
                    Row {
                        width: parent.width
                        spacing: 4
                        IconButton { objectName: "navigatorZoomOut"; implicitWidth: 22; implicitHeight: 20; iconName: "zoom-out"; text: qsTr("Zoom out"); tip: qsTr("Zoom out the canvas view."); onClicked: canvas.zoomOut() }
                        Text {
                            width: parent.width - 96
                            anchors.verticalCenter: parent.verticalCenter
                            horizontalAlignment: Text.AlignHCenter
                            text: Math.round(canvas.zoom * 100) + "%"
                            font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
                        }
                        IconButton { objectName: "navigatorZoomIn"; implicitWidth: 22; implicitHeight: 20; iconName: "zoom-in"; text: qsTr("Zoom in"); tip: qsTr("Zoom in the canvas view."); onClicked: canvas.zoomIn() }
                        ToolButton { objectName: "navigatorFit"; text: qsTr("Fit"); showLabel: true; tip: qsTr("Fit all artboards into the canvas view."); onClicked: canvas.fitAll() }
                    }
                }
            }
        }
    }
}
