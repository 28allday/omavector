import QtCore
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import OmaVector.App
import "qml/OmaVector/App/ToolShortcuts.js" as ToolShortcuts
import OmaVector.Illustrate
import OmaVector.Typography
import OmaVector.Assets
import OmaVector.Export

// The application shell: frameless window, title bar with menus and the
// workspace bar, one workspace at a time, status bar. Layout persists.
C.ApplicationWindow {
    id: win
    visible: true
    width: 1600; height: 960
    minimumWidth: 1280; minimumHeight: 720
    flags: Qt.Window | Qt.FramelessWindowHint
    title: backend.title + " — " + Theme.appName
    color: Theme.windowBg
    onClosing: close => {
        if (closeApproved) { closeApproved = false; return }
        close.accepted = false
        if (backend.applicationQuitPending && quitReviewSubmitted) return
        quitReviewSubmitted = false
        if (backend.nativeRunning) { backend.cancelNativeJob(); return }
        if (backend.packageRunning) { backend.cancelPackage(); return }
        if (backend.scriptRunning) { backend.cancelScript(); return }
        if (backend.exportRunning) { backend.cancelExportQueue(); return }
        if (fileDialogOpen) { noteFileDialogOpen(); return }
        if (documentAction) return
        if (backend.macros.dirty) { finishDocumentEdits(); macroDialog.requestQuit(); return }
        if (scriptDialog.dirty) { scriptDialog.requestQuit(); return }
        requestDocumentAction({kind: "quit"})
    }

    // ── shell state (persisted) ─────────────────────────────────────────
    property string workspace: "Illustrate"
    onWorkspaceChanged: Qt.callLater(focusVisibleWorkspace)
    readonly property bool overlayVisible: C.Overlay.overlay ? C.Overlay.overlay.visible : false
    onOverlayVisibleChanged: if (!overlayVisible) Qt.callLater(focusVisibleWorkspace)
    function focusVisibleWorkspace() {
        // Visibility bindings settle after a workspace change. Keep focus in
        // a visible editor or popup; only recover it from the hidden workspace.
        // A popup can own focus before the window has an activeFocusItem.
        if (overlayVisible) return
        if (activeFocusItem && activeFocusItem.visible) return
        // Commit before handing off: finishing inline text focuses its old
        // canvas, which must not take the keyboard back from the new workspace.
        if (workspace !== "Illustrate") illustrate.textEditor.commit()
        if (workspace !== "Typography") typography.textEditor.commit()
        const target = workspace === "Assets" ? assets
                     : workspace === "Export" ? exportWorkspace : canvas
        if (target) target.forceActiveFocus(Qt.OtherFocusReason)
    }
    property bool toolDockVisible: true
    property bool rightDockVisible: true
    property bool swatchesVisible: true
    property bool rulersVisible: true
    property bool canvasOnly: false
    property int rightDockWidth: Theme.wRightDock
    property int swatchStripHeight: Theme.hSwatchStrip
    property int rightTab: 1
    property int lowerTab: 0
    property string activePaintTarget: "fill"
    function togglePaintTarget() { activePaintTarget = activePaintTarget === "fill" ? "stroke" : "fill" }
    function resizeActiveBrush(delta) {
        const field = ({brush: "brushWidth", blob: "blobWidth", eraser: "eraserWidth", calligraphy: "calligraphyWidth", liquify: "liquifyRadius", symbolspray: "symbolSprayRadius"})[backend.tool]
        if (field) backend[field] = Math.max(0.5, Math.min(1000, backend[field] + delta * (field.indexOf("Radius") >= 0 ? 4 : 1)))
    }
    function showShortcutPanel(key, tab, lower) {
        if (isDetached(key)) { detachPanel(key); return }
        workspace = "Illustrate"; canvasOnly = false; rightDockVisible = true
        if (lower) lowerTab = tab; else rightTab = tab
    }
    // Detached panels: keys of the dock panels living in their
    // own windows. Reassigned on every change so bindings follow.
    property var detachedPanels: []
    property var panelWindows: ({})
    function isDetached(key) { return detachedPanels.indexOf(key) >= 0 }
    function detachPanel(key) {
        if (isDetached(key)) { const w = panelWindows[key]; if (w) { w.show(); w.raise(); w.requestActivate() } return }
        const w = panelWindowComponent.createObject(win, {panel: key, shell: win, canvas: win.canvas})
        if (!w) return
        const wins = Object.assign({}, panelWindows); wins[key] = w; panelWindows = wins
        detachedPanels = detachedPanels.concat([key])
        w.show()
    }
    function attachPanel(key) {
        if (!isDetached(key)) return
        const w = panelWindows[key]
        const wins = Object.assign({}, panelWindows); delete wins[key]; panelWindows = wins
        detachedPanels = detachedPanels.filter(k => k !== key)
        if (w) { w.visible = false; w.destroy() }
    }
    function attachAllPanels() { detachedPanels.slice().forEach(k => attachPanel(k)) }
    Component { id: panelWindowComponent; PanelWindow {} }
    // Panels left in their own windows come back as windows after a restart.
    Component.onCompleted: {
        const restored = detachedPanels.slice()
        if (restored.length) { detachedPanels = []; Qt.callLater(function() { restored.forEach(k => detachPanel(k)) }) }
    }
    property int swatchTab: 0
    property alias assetCategory: assets.category
    property bool shortcutsVisible: false
    // The canvas the shortcuts and status bar talk to: Typography has its own.
    readonly property var canvas: workspace === "Typography" ? typography.canvas : illustrate.canvas
    readonly property var textEditor: workspace === "Typography" ? typography.textEditor : illustrate.textEditor
    // Interface density (Preferences): compact, normal or comfortable. The
    // Theme tokens derive every control height, padding and gap from it.
    property string interfaceDensity: "compact"
    Binding { target: Theme; property: "density"; value: ["compact", "normal", "comfortable"].indexOf(win.interfaceDensity) >= 0 ? win.interfaceDensity : "compact" }
    Settings {
        category: "shell"
        property alias windowWidth: win.width
        property alias windowHeight: win.height
        property alias workspace: win.workspace
        property alias toolDockVisible: win.toolDockVisible
        property alias rightDockVisible: win.rightDockVisible
        property alias swatchesVisible: win.swatchesVisible
        property alias rulersVisible: win.rulersVisible
        property alias rightDockWidth: win.rightDockWidth
        property alias swatchStripHeight: win.swatchStripHeight
        property alias rightTab: win.rightTab
        property alias swatchTab: win.swatchTab
        property alias lowerTab: win.lowerTab
        property alias detachedPanels: win.detachedPanels
        property alias interfaceDensity: win.interfaceDensity
        function isDetached(key) { return win.isDetached(key) }
        function detachPanel(key) { win.detachPanel(key) }
        function attachPanel(key) { win.attachPanel(key) }
        function attachAllPanels() { win.attachAllPanels() }
    }
    function resetLayout() {
        attachAllPanels()
        toolDockVisible = true; rightDockVisible = true; swatchesVisible = true; rulersVisible = true; canvasOnly = false
        rightDockWidth = Theme.wRightDock; swatchStripHeight = Theme.hSwatchStrip; rightTab = 1; lowerTab = 0; swatchTab = 0
    }
    function toggleCanvasOnly() { canvasOnly = !canvasOnly }
    function about() { aboutDialog.open() }
    signal draftStateChanged()
    function checkpointDrafts() { return {script: scriptDialog.checkpointDraft(), macroName: macroDialog.draftName} }
    function restoreDrafts(state) {
        if (!state) return true
        macroDialog.draftName = typeof state.macroName === "string" ? state.macroName : ""
        return scriptDialog.restoreDraft(state.script || {})
    }
    property var documentAction: null
    property string documentError: ""
    property bool closeApproved: false
    property bool quitReviewSubmitted: false
    readonly property bool documentBusy: backend.saving || backend.nativeRunning || backend.packageRunning || backend.scriptRunning || backend.exportRunning || (backend.applicationQuitPending && quitReviewSubmitted) || documentAction !== null || fileDialogOpen || discardDialog.visible || packageDialog.visible
    // The system file chooser is its own window and cannot be made modal to
    // this one, so the document waits and says why.
    readonly property bool fileDialogOpen: openDialog.visible || saveDialog.visible || copyDialog.visible
    function noteFileDialogOpen() { backend.setStatus(qsTr("A file dialog is open. Finish or cancel it first.")) }
    // One document file dialog at a time; asking again for the one showing brings it back.
    function openFileDialog(dialog) {
        if (fileDialogOpen && !dialog.visible) { noteFileDialogOpen(); return }
        dialog.open()
    }
    function finishDocumentEdits() {
        illustrate.textEditor.commit(); typography.textEditor.commit()
        for (const view of [illustrate.canvas, typography.canvas]) {
            if (view.penActive) view.finishPen()
            else if (view.interacting) view.cancelInteraction()
        }
        backend.exitSymbolEdit(true)
    }
    // Hands the keyboard back to the canvas once a panel or bar field is done
    // with it, so Delete, the arrows, Esc and Space work without a click on
    // the artwork. `from` is the control giving it up (the focused item when
    // left out): one inside a dialog or popup keeps the keyboard there, and
    // text being typed on the canvas keeps it too.
    function returnCanvasFocus(from) {
        const view = canvas
        if ((workspace !== "Illustrate" && workspace !== "Typography") || !view || !view.visible) return
        if (view.editingTextId !== "" || openDialogCount > 0) return
        const overlay = C.Overlay.overlay
        for (let item = from || activeFocusItem; item; item = item.parent)
            if (item === overlay) return
        view.forceActiveFocus(Qt.OtherFocusReason)
    }
    function save() {
        if (documentAction) { savePendingDocument(); return }
        finishDocumentEdits()
        if (backend.saving) return
        if (backend.canSaveInPlace) backend.saveAsync(); else openFileDialog(saveDialog)
    }
    function activateDocument(id) {
        if (documentBusy) return false
        finishDocumentEdits()
        return backend.activateDocument(id)
    }
    function cycleDocument(delta) {
        const docs = backend.documents
        const i = docs.findIndex(d => d.id === backend.activeDocumentId)
        if (docs.length > 1) activateDocument(docs[(i + delta + docs.length) % docs.length].id)
    }
    function requestDocumentAction(action) {
        if (fileDialogOpen) { noteFileDialogOpen(); return }
        if (documentBusy) return
        finishDocumentEdits()
        documentError = ""
        if (action.kind === "close") {
            action.id = action.id || backend.activeDocumentId
            if (!backend.activateDocument(action.id)) return
        }
        documentAction = action
        if (action.kind === "quit") { documentAction = {kind: "quit", reviewed: [], discarded: [], active: backend.activeDocumentId}; reviewQuit(); return }
        if (action.kind === "close" && backend.dirty) discardDialog.open()
        else performDocumentAction()
    }
    function reviewQuit() {
        const action = documentAction
        if (!action || action.kind !== "quit") return
        const next = backend.documents.find(d => d.dirty && action.reviewed.indexOf(d.id) < 0)
        if (next) {
            backend.activateDocument(next.id)
            documentError = ""; discardDialog.open()
        } else {
            if (!backend.prepareSessionCheckpoint(action.discarded || [])) { documentError = qsTr("Could not prepare the session copy. Try again."); discardDialog.open() }
            else checkpointProgress.open()
        }
    }
    function performDocumentAction(choice) {
        const action = documentAction
        if (!action) return
        if (action.kind === "quit") {
            const id = backend.activeDocumentId
            const discarded = action.discarded.filter(other => other !== id)
            documentAction = {kind: "quit", reviewed: action.reviewed.concat([id]), discarded: choice === "discard" ? discarded.concat([id]) : discarded, active: action.active}
            reviewQuit(); return
        }
        if (action.kind === "close") {
            if (!backend.prepareSessionCheckpoint()) { documentError = qsTr("Could not prepare the session copy. Try again."); discardDialog.open() }
            else checkpointProgress.open()
            return
        }
        documentAction = null; discardDialog.close()
        if (action.kind === "new") {
            backend.newDocument(action.width || 1920, action.height || 1080, "", action.unit || "px")
            win.workspace = "Illustrate"
        } else if (action.kind === "open") {
            if (backend.openAsync(action.url)) win.workspace = "Illustrate"
        } else if (action.kind === "recover") {
            if (backend.startFileAction("recover", action.id)) win.workspace = "Illustrate"
        }
    }
    function savePendingDocument() {
        documentError = ""
        if (backend.saving) return
        if (backend.canSaveInPlace) backend.saveAsync()
        else { saveDialog.forPendingAction = true; discardDialog.close(); saveDialog.open() }
    }
    function saveDocumentAs(url) {
        finishDocumentEdits()
        const pending = saveDialog.forPendingAction
        saveDialog.forPendingAction = false
        // An AI, PDF or EPS copy keeps nothing editable: the document is still
        // unsaved, so whatever was waiting on the save asks again.
        if (backend.isInterchangeFile(url)) {
            if (backend.saveAs(url) && pending) documentError = qsTr("The copy is being written. Save the document as SVG to keep it editable.")
            if (pending && documentAction) discardDialog.open()
            return
        }
        if (!backend.saveAsync(url) && pending && documentAction) discardDialog.open()
    }
    Connections {
        target: backend
        function onSessionCheckpointReady(success, failure) {
            checkpointProgress.close()
            const action = win.documentAction
            if (!action) return
            if (!success) { win.documentError = failure || qsTr("Could not save the session copy. Your documents remain open."); discardDialog.open(); return }
            if (action.kind === "quit") {
                if (!backend.finishSession(action.discarded || [], action.active || backend.activeDocumentId)) { discardDialog.open(); return }
                win.quitReviewSubmitted = true
                win.documentAction = null; discardDialog.close()
                if (!backend.applicationQuitPending) { win.closeApproved = true; Qt.callLater(win.close) }
            } else if (action.kind === "close") {
                if (!backend.closeDocument(action.id, true)) { discardDialog.open(); return }
                win.documentAction = null; discardDialog.close()
            }
        }
        function onSaveFinished(complete, failure) {
            if (!win.documentAction) return
            if (complete) win.performDocumentAction()
            else { win.documentError = failure || qsTr("There are newer edits. Save again before continuing."); discardDialog.open() }
        }
    }
    function openTemplateDocument() { newDialog.fromTemplate = backend.templates.length ? 1 : 0; newDialog.open() }
    function saveDocumentCopy() { if (documentBusy) return; finishDocumentEdits(); copyDialog.open() }
    function editText() { if (backend.selectedCount === 1 && backend.selectionIsText) win.textEditor.begin(backend.selectedIds[0], false) }
    function openDocumentFonts() { win.textEditor.commit(); documentFontsDialog.open() }
    function openFindReplaceFont() { win.textEditor.commit(); documentFontsDialog.page = "replace"; documentFontsDialog.open() }
    function openRecolorArtwork() { win.textEditor.commit(); recolorArtworkDialog.open() }
    property alias recolorArtworkDialog: recolorArtworkDialog
    property alias solid3DDialog: solid3DDialog
    function closeDocument(id) { requestDocumentAction({kind: "close", id: id || backend.activeDocumentId}) }
    property alias newDialog: newDialog
    property alias openDialog: openDialog
    property alias saveDialog: saveDialog
    property alias overwriteDialog: overwriteDialog
    property alias artboardDialog: artboardDialog
    property alias artboardGeometryDialog: artboardGeometryDialog
    property alias arrangeArtboardsDialog: arrangeArtboardsDialog
    property alias unitsDialog: unitsDialog
    property alias guideDialog: guideDialog
    property alias redefineDialog: redefineDialog
    property alias offsetDialog: offsetDialog
    property alias placeDialog: placeDialog
    property alias rasterizeDialog: rasterizeDialog
    property alias preferencesDialog: preferencesDialog
    property alias brushDialog: brushDialog
    property alias scriptDialog: scriptDialog
    property alias macroDialog: macroDialog
    property alias colorSettingsDialog: colorSettingsDialog
    property alias shortcutsEditorDialog: shortcutsEditorDialog
    property alias variablesDialog: variablesDialog
    property alias transformEachDialog: transformEachDialog
    property alias assetExportDialog: assetExportDialog
    property alias userGuide: userGuide
    // F1 opens the guide on the tool in hand; the Help menu opens it on the front page.
    function openGuide(sectionId) { userGuide.open(sectionId === "" ? "overview" : sectionId) }
    function openFiles() { if (backend.nativeRunning || backend.scriptRunning || backend.exportRunning) return; finishDocumentEdits(); filesDialog.open() }
    function openPackage() { if (documentBusy) return; finishDocumentEdits(); packageDialog.open() }
    property alias packageDialog: packageDialog
    property alias filesDialog: filesDialog
    property alias documentFontsDialog: documentFontsDialog
    property alias scriptFileDialog: scriptFileDialog
    property alias vectorizeDialog: vectorizeDialog
    property alias patternDialog: patternDialog
    property alias transformDialog: transformDialog
    property alias blendDialog: blendDialog
    property alias simplifyDialog: simplifyDialog
    property alias outlinesDialog: outlinesDialog

    // ── dialogs ─────────────────────────────────────────────────────────
    SystemFileDialog {
        id: openDialog
        objectName: "openDocumentDialog"
        title: qsTr("Open document")
        nameFilters: [qsTr("Documents and pictures (*.svg *.svgz *.ai *.pdf *.eps *.dxf *.psd *.ora *.png *.jpg *.jpeg *.webp *.tif *.tiff *.gif *.bmp)"), qsTr("Vector documents (*.svg *.svgz *.ai *.pdf *.eps *.dxf)"), qsTr("Layered images (*.psd *.ora)"), qsTr("Pictures (*.png *.jpg *.jpeg *.webp *.tif *.tiff *.gif *.bmp)"), qsTr("All files (*)")]
        onAccepted: win.requestDocumentAction({kind: "open", url: selectedFile})
        onFailed: message => win.showError(message)
    }
    SystemFileDialog {
        id: placeDialog
        title: qsTr("Place image")
        nameFilters: [qsTr("Images (*.png *.jpg *.jpeg *.webp *.gif *.bmp *.svg)"), qsTr("All files (*)")]
        onAccepted: { backend.placeImage(selectedFile, backend.embedImages); win.workspace = "Illustrate" }
        onFailed: message => win.showError(message)
    }
    property alias placeArtworkDialog: placeArtworkDialog
    SystemFileDialog {
        id: placeArtworkDialog
        title: qsTr("Place artwork")
        nameFilters: [qsTr("Artwork (*.svg *.svgz *.pdf *.ai *.eps *.dxf *.ora *.psd)"), qsTr("SVG (*.svg *.svgz)"), qsTr("PDF and Illustrator (*.pdf *.ai)"), qsTr("EPS (*.eps)"), qsTr("DXF (*.dxf)"), qsTr("OpenRaster and Photoshop (*.ora *.psd)"), qsTr("All files (*)")]
        onAccepted: {
            backend.placeArtworkAsync(selectedFile); win.workspace = "Illustrate"
        }
        onFailed: message => win.showError(message)
    }
    Connections {
        target: backend
        function onArtworkPageChoiceRequired(file, pages) { pageDialog.file = file; pageDialog.pages = pages; pageDialog.open() }
    }
    // Only known editing conversions and successful fallback routes are notes.
    // Missing/unsupported findings and every unknown code still need attention.
    function importIssueIsNote(issue) {
        return !!issue && issue.effect === "changed"
            && (issue.code === "ai.expanded-calligraphic-brush" || issue.code === "ai.cached-appearance"
                || issue.code === "ai.public-artwork" || issue.code === "eps.converted" || issue.code === "ai.native-stopped"
                || issue.code === "ai.unused-effect-text-styles")
    }
    function importReportNeedsAttention(report) {
        if (!report) return false
        if (report.omitted) return true
        return (report.issues || []).some(issue => !importIssueIsNote(issue))
    }
    readonly property int importFindingCount: (backend.importReport.issues || []).length
    readonly property bool importNeedsAttention: importReportNeedsAttention(backend.importReport)
    readonly property bool importNotesOnly: !!backend.importReport.source && importFindingCount > 0 && !importNeedsAttention
    readonly property string importReportLabel: importNotesOnly ? qsTr("Import notes (%1)").arg(importFindingCount) : qsTr("Import report")
    property alias importReportDialog: importReportDialog
    property alias performanceDialog: performanceDialog
    property alias recentVersionsDialog: recentVersionsDialog
    property alias recoveryDialog: recoveryDialog
    property alias pageDialog: pageDialog
    property alias meshDialog: meshDialog
    property alias saveSelectionDialog: saveSelectionDialog
    property alias envelopeDialog: envelopeDialog
    Dialog {
        id: envelopeDialog
        title: qsTr("Envelope distort")
        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("A mesh goes over the selection; the Envelope tool then pulls its points and handles and the artwork follows. It stays live — Release takes it off, Expand bakes it."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        Row {
            spacing: Theme.s2
            ValueField { tip: qsTr("How many rows of mesh points the new gradient mesh gets."); id: envRows; objectName: "envelopeRows"; width: 150; label: qsTr("Rows"); decimals: 0; step: 1; from: 1; to: 20; value: 2 }
            ValueField { tip: qsTr("How many columns of mesh points the new gradient mesh gets."); id: envCols; objectName: "envelopeCols"; width: 150; label: qsTr("Columns"); decimals: 0; step: 1; from: 1; to: 20; value: 2 }
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without making a mesh."); text: qsTr("Cancel"); showLabel: true; onClicked: envelopeDialog.close() }
            ToolButton { tip: qsTr("Turn the selected shape into a gradient mesh with this grid; each point can then take its own colour."); text: qsTr("Make"); showLabel: true; onClicked: { backend.addEnvelope(Math.round(envRows.value), Math.round(envCols.value)); backend.tool = "envelope"; win.workspace = "Illustrate"; envelopeDialog.close() } }
        }
    }
    Dialog {
        id: saveSelectionDialog
        title: qsTr("Save selection")
        onOpened: { selectionName.text = ""; selectionName.forceActiveFocus() }
        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("%n object(s) will be remembered under this name — Select ▸ Saved brings them back, and the name is stored in the file.", "", backend.selectedCount); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        Rectangle {
            width: parent.width; height: Theme.hControl; radius: Theme.rControl
            color: Theme.controlBg; border.width: Theme.hairline; border.color: selectionName.activeFocus ? Theme.accent : Theme.border
            TextInput { id: selectionName; objectName: "selectionName"; anchors.fill: parent; anchors.leftMargin: Theme.s2; verticalAlignment: TextInput.AlignVCenter; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                HoverHandler { id: selectionNameHover } Tooltip { visible: selectionNameHover.hovered && !parent.activeFocus; detail: qsTr("Name for the saved selection.") }
                onAccepted: { if (text.trim() !== "") { backend.saveSelection(text); saveSelectionDialog.close() } }
                Text { visible: selectionName.text === "" && !selectionName.activeFocus; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Name"); font: selectionName.font; color: Theme.textMuted } }
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without saving the selection."); text: qsTr("Cancel"); showLabel: true; onClicked: saveSelectionDialog.close() }
            ToolButton { tip: qsTr("Remember the selected objects under this name; Select ▸ Saved selects them again."); text: qsTr("Save"); showLabel: true; enabled: selectionName.text.trim() !== ""; onClicked: { backend.saveSelection(selectionName.text); saveSelectionDialog.close() } }
        }
    }
    Dialog {
        id: meshDialog
        title: qsTr("Create gradient mesh")
        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("The selection's fill becomes a grid of mesh points in its colour. Pick a point with the Mesh tool (U) and colour it in the Colour panel; drag points and handles to bend the blend."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        Row {
            spacing: Theme.s2
            ValueField { tip: qsTr("How many rows the new mesh has."); id: meshRowsField; objectName: "meshRows"; width: 150; label: qsTr("Rows"); decimals: 0; step: 1; from: 1; to: 50; value: backend.meshRows }
            ValueField { tip: qsTr("How many columns the new mesh has."); id: meshColsField; objectName: "meshCols"; width: 150; label: qsTr("Columns"); decimals: 0; step: 1; from: 1; to: 50; value: backend.meshCols }
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without creating a mesh."); text: qsTr("Cancel"); showLabel: true; onClicked: meshDialog.close() }
            ToolButton { tip: qsTr("Turn the selection's fill into a gradient mesh with these rows and columns, and switch to the Mesh tool."); text: qsTr("Create"); showLabel: true; onClicked: { backend.meshRows = Math.round(meshRowsField.value); backend.meshCols = Math.round(meshColsField.value); backend.makeMesh("fill", backend.meshRows, backend.meshCols); backend.tool = "mesh"; win.workspace = "Illustrate"; meshDialog.close() } }
        }
    }
    Dialog {
        id: pageDialog
        title: qsTr("Place a page")
        property url file
        property int pages: 1
        onOpened: pageField.value = 1
        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("%1 has %2 pages. Which one comes in?").arg(decodeURIComponent(String(pageDialog.file).split("/").pop())).arg(pageDialog.pages); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary }
        ValueField { tip: qsTr("Which page of the PDF to place as artwork."); id: pageField; objectName: "placePage"; width: 150; label: qsTr("Page"); decimals: 0; step: 1; from: 1; to: pageDialog.pages; value: 1 }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without placing anything."); text: qsTr("Cancel"); showLabel: true; onClicked: pageDialog.close() }
            ToolButton { tip: qsTr("Place the chosen page on the artboard as vector artwork."); text: qsTr("Place"); showLabel: true; onClicked: { backend.placeArtworkAsync(pageDialog.file, Math.round(pageField.value)); win.workspace = "Illustrate"; pageDialog.close() } }
        }
    }
    Dialog {
        id: importReportDialog
        objectName: "importReportDialog"
        title: win.importNotesOnly ? qsTr("Import notes") : qsTr("Import report")
        width: Math.min(700, win.width - 40)
        property var report: backend.importReport
        Text { width: parent.width; text: importReportDialog.report.source || ""; textFormat: Text.PlainText; wrapMode: Text.Wrap; color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        Text { width: parent.width; text: qsTr("Findings from the last import into this document. This report is available while the document is open."); wrapMode: Text.Wrap; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        ListView {
            id: importIssues
            width: parent.width; height: Math.min(360, win.height - 290); clip: true; spacing: Theme.s4
            model: importReportDialog.report.issues || []
            C.ScrollBar.vertical: C.ScrollBar {}
            delegate: Column {
                required property var modelData
                required property int index
                width: importIssues.width; spacing: Theme.s1
                Text {
                    objectName: "importReportText"
                    width: parent.width; wrapMode: Text.Wrap; textFormat: Text.PlainText
                    color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                    text: (modelData.page ? qsTr("Page %1 · ").arg(modelData.page) : "") + modelData.location + "\n"
                        + (win.importIssueIsNote(modelData) ? qsTr("Note: ")
                           : modelData.effect === "missing" ? qsTr("Missing: ")
                           : modelData.effect === "unsupported" ? qsTr("Unsupported: ")
                           : modelData.effect === "changed" ? qsTr("Changed: ") : qsTr("Finding: ")) + modelData.message
                        + (modelData.count > 1 ? qsTr(" (%1 occurrences)").arg(modelData.count) : "")
                }
                ToolButton {
                    objectName: "locateImportIssue"
                    text: qsTr("Show affected artwork"); showLabel: true
                    tip: qsTr("Select the affected shapes when known, or show their page or imported group. Missing objects may have no exact location.")
                    onClicked: {
                        const target = backend.importIssueTarget(index)
                        if (!target.kind) return
                        importReportDialog.close(); win.workspace = "Illustrate"
                        Qt.callLater(() => { if (target.kind === "objects") win.canvas.fitSelection(); else win.canvas.fitArtboard(target.index) })
                    }
                }
            }
            footer: Text {
                width: importIssues.width; wrapMode: Text.Wrap; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                text: importReportDialog.report.omitted ? qsTr("%1 additional findings omitted.").arg(importReportDialog.report.omitted) : (!importIssues.count ? qsTr("No import issues detected.") : "")
            }
        }
        Row { spacing: Theme.s2
            ToolButton { tip: qsTr("Copy the report as plain text."); text: qsTr("Copy report"); showLabel: true; onClicked: backend.copyImportReport() }
            ToolButton { tip: qsTr("Close the report and return to the artwork."); text: qsTr("Close"); showLabel: true; onClicked: importReportDialog.close() }
        }
    }
    Connections {
        target: backend
        function onImportReportReady() {
            const id = backend.activeDocumentId
            if (!backend.scriptRunning) Qt.callLater(() => {
                if (backend.activeDocumentId === id && win.importNeedsAttention) importReportDialog.open()
            })
        }
        function onDocumentAboutToChange() { importReportDialog.close(); performanceDialog.close() }
    }
    Dialog {
        id: recoveryDialog
        objectName: "recoveryDialog"
        title: qsTr("Recover documents")
        width: Math.min(720, win.width - 40)
        onOpened: backend.scanRecovery()
        Text { width: parent.width; text: qsTr("Open a saved recovery copy to continue working. Closing this window keeps the copies for later."); wrapMode: Text.WordWrap; textFormat: Text.PlainText; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        ListView {
            id: recoveryList
            objectName: "recoveryList"
            width: parent.width; height: Math.min(320, win.height - 310); clip: true; spacing: Theme.s3
            model: backend.recoveryFiles
            C.ScrollBar.vertical: C.ScrollBar {}
            delegate: Row {
                id: recoveryEntry
                required property var modelData
                width: recoveryList.width - Theme.s3; spacing: Theme.s2
                Text {
                    width: parent.width - recoverCopy.width - discardCopy.width - Theme.s2 * 2
                    text: recoveryEntry.modelData.title + (recoveryEntry.modelData.savedAt ? "\n" + new Date(recoveryEntry.modelData.savedAt).toLocaleString() : "")
                    textFormat: Text.PlainText; elide: Text.ElideRight; maximumLineCount: 2
                    color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                }
                ToolButton {
                    id: recoverCopy; objectName: "recover-" + recoveryEntry.modelData.id
                    text: qsTr("Recover"); showLabel: true; enabled: !win.documentBusy
                    tip: qsTr("Open this recovery copy in a separate tab.")
                    onClicked: { const id = recoveryEntry.modelData.id; recoveryDialog.close(); win.requestDocumentAction({kind: "recover", id: id}) }
                }
                ToolButton {
                    id: discardCopy; objectName: "discard-recovery-" + recoveryEntry.modelData.id
                    text: qsTr("Discard"); showLabel: true; enabled: !win.documentBusy
                    tip: qsTr("Permanently delete this recovery copy.")
                    onClicked: backend.discardRecovery(recoveryEntry.modelData.id)
                }
            }
            Text { visible: recoveryList.count === 0; anchors.centerIn: parent; text: qsTr("No recovery copies are available."); color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        }
        ToolButton { objectName: "closeRecoveryDialog"; text: qsTr("Close"); showLabel: true; tip: qsTr("Return to the artwork and keep the recovery copies."); onClicked: recoveryDialog.close() }
    }
    Dialog {
        id: recentVersionsDialog
        objectName: "recentVersionsDialog"
        title: qsTr("Recent versions")
        width: Math.min(720, win.width - 40)
        property var versions: []
        onOpened: versions = backend.recentVersions
        Connections { target: backend; function onBackgroundSaveChanged() { if (recentVersionsDialog.visible) recentVersionsDialog.versions = backend.recentVersions } }
        Text { width: parent.width; text: qsTr("Up to five automatic recovery versions per document, subject to a shared 512 MiB history target. Current recovery copies are protected. Open a copy in a separate tab, then use Save As to keep it."); wrapMode: Text.Wrap; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        Text { objectName: "autosaveStatus"; width: parent.width; text: backend.autosaveStatus || qsTr("A copy is made after unsaved changes at your autosave interval."); wrapMode: Text.Wrap; color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        ListView {
            id: versionList
            width: parent.width; height: Math.min(320, win.height - 310); clip: true; spacing: Theme.s3
            model: recentVersionsDialog.versions
            C.ScrollBar.vertical: C.ScrollBar {}
            delegate: Row {
                required property var modelData
                width: versionList.width; spacing: Theme.s2
                Text {
                    width: parent.width - openVersion.width - Theme.s2; wrapMode: Text.Wrap; textFormat: Text.PlainText
                    text: modelData.title + "\n" + new Date(modelData.savedAt).toLocaleString()
                    color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                }
                ToolButton { id: openVersion; objectName: "openRecentVersion"; text: qsTr("Open copy"); showLabel: true; enabled: !backend.nativeRunning; tip: qsTr("Open this version in a new unsaved tab."); onClicked: { if (backend.restoreVersion(modelData.documentId, modelData.snapshot)) { recentVersionsDialog.close(); win.workspace = "Illustrate" } } }
            }
            footer: Text { visible: !versionList.count; width: versionList.width; text: qsTr("No recent versions yet. Make a change, then create a recovery copy below or wait for autosave."); wrapMode: Text.Wrap; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        }
        Row { spacing: Theme.s2
            ToolButton { text: qsTr("Create recovery copy"); showLabel: true; enabled: !backend.backgroundSaving; tip: qsTr("Save a recovery version of documents with unsaved changes in the background."); onClicked: backend.requestBackgroundSave(true) }
            ToolButton { text: qsTr("Close"); showLabel: true; tip: qsTr("Return to the artwork."); onClicked: recentVersionsDialog.close() }
        }
    }
    Dialog {
        id: performanceDialog
        objectName: "performanceDialog"
        title: qsTr("Performance report")
        width: Math.min(820, win.width - 40)
        property var report: win.canvas ? win.canvas.performanceReport : ({})
        onOpened: { if (win.canvas) win.canvas.capturePerformanceReport() }
        Text {
            objectName: "performanceSummary"; width: parent.width; wrapMode: Text.Wrap; textFormat: Text.PlainText
            color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
            text: !performanceDialog.report.stats ? qsTr("Capturing a frame…") : performanceDialog.report.status + "\n" + graphics.status + "\n"
                + qsTr("Frame preparation: %1 ms · Canvas GPU cache: %2 MiB · CPU fallback entries: %3")
                    .arg(Number(performanceDialog.report.stats.lastPrepareMs || 0).toFixed(1))
                    .arg((Number(performanceDialog.report.stats.gpuCacheBytes || 0) / 1048576).toFixed(1))
                    .arg((performanceDialog.report.cpuFallbacks || []).length)
        }
        Text { width: parent.width; text: qsTr("Slowest object/group preparation in this frame. Group times include their children. Cached groups may represent many shapes."); wrapMode: Text.Wrap; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        ListView {
            id: performanceRows
            width: parent.width; height: Math.min(300, win.height - 390); clip: true; spacing: Theme.s3
            model: (performanceDialog.report.cpuFallbacks || []).concat(performanceDialog.report.objects || [])
            C.ScrollBar.vertical: C.ScrollBar {}
            delegate: Row {
                required property var modelData
                width: performanceRows.width; spacing: Theme.s2
                Text {
                    width: parent.width - showPerformanceObject.width - Theme.s2; wrapMode: Text.Wrap; textFormat: Text.PlainText
                    color: modelData.reason ? Theme.warning : Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                    text: modelData.name + " · " + (modelData.reason || qsTr("%1 ms").arg(Number(modelData.milliseconds || 0).toFixed(2)))
                        + (modelData.cachedSubtree ? qsTr(" · retained drawing") : "")
                        + (modelData.anchors ? qsTr(" · %1 anchors").arg(modelData.anchors) : "")
                        + (modelData.children ? qsTr(" · %1 children").arg(modelData.children) : "")
                        + (modelData.effects ? "\n" + modelData.effects : "")
                }
                ToolButton {
                    id: showPerformanceObject; text: qsTr("Show"); showLabel: true; enabled: !!modelData.id
                    tip: qsTr("Select this object if it still exists on the current canvas.")
                    onClicked: { if (backend.selectDiagnosticObject(performanceDialog.report.documentId, modelData.id)) { performanceDialog.close(); Qt.callLater(() => win.canvas.fitSelection()) } }
                }
            }
        }
        Text { width: parent.width; text: performanceDialog.report.limitations || ""; wrapMode: Text.Wrap; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        Row { spacing: Theme.s2
            ToolButton { text: qsTr("Refresh"); showLabel: true; tip: qsTr("Measure another frame using the current caches."); onClicked: win.canvas.capturePerformanceReport() }
            ToolButton { objectName: "copyPerformanceReport"; text: qsTr("Copy report"); showLabel: true; enabled: !!performanceDialog.report.stats; tip: qsTr("Copy device details, measured paths, object costs and cache counters."); onClicked: win.canvas.copyPerformanceReport(graphics.status) }
            ToolButton { text: qsTr("Close"); showLabel: true; tip: qsTr("Return to the artwork."); onClicked: performanceDialog.close() }
        }
    }
    SystemFileDialog {
        id: scriptFileDialog
        title: qsTr("Run script")
        nameFilters: [qsTr("Scripts (*.js)"), qsTr("All files (*)")]
        onAccepted: { const r = backend.runScriptFile(selectedFile); scriptDialog.resultName = (selectedPath || selectedFile.toString()).split("/").pop(); scriptDialog.lastResult = r; scriptDialog.open() }
        onFailed: message => win.showError(message)
    }
    // SVG is the document; the rest are copies written through Export.
    readonly property var saveFilters: [qsTr("SVG documents (*.svg)"), qsTr("Compressed SVG (*.svgz)"),
        qsTr("Illustrator-compatible copy (*.ai)"), qsTr("PDF copy (*.pdf)"), qsTr("EPS copy (*.eps)")]
    readonly property var saveSuffixes: ["svg", "svgz", "ai", "pdf", "eps"]
    SystemFileDialog {
        id: saveDialog
        objectName: "saveDocumentDialog"
        property bool forPendingAction: false
        title: qsTr("Save document")
        fileMode: SystemFileDialog.SaveFile
        nameFilters: win.saveFilters
        defaultSuffix: win.saveSuffixes[selectedNameFilterIndex] || "svg"
        currentName: (backend.title.replace(/\*$/, "") || "Untitled").replace(/\.[^.\/]+$/, "") + "." + defaultSuffix
        overwritePrompt: overwriteDialog
        onAccepted: win.saveDocumentAs(selectedFile)
        onRejected: { forPendingAction = false; win.documentAction = null; backend.cancelApplicationQuit() }
        onFailed: message => win.showError(message)
    }
    SystemFileDialog {
        id: copyDialog
        objectName: "saveCopyDialog"
        title: qsTr("Save a Copy")
        fileMode: SystemFileDialog.SaveFile
        nameFilters: win.saveFilters
        defaultSuffix: win.saveSuffixes[selectedNameFilterIndex] || "svg"
        currentName: (backend.title.replace(/\*$/, "") || "Untitled").replace(/\.[^.\/]+$/, "") + "." + defaultSuffix
        overwritePrompt: overwriteDialog
        onAccepted: backend.saveCopy(selectedFile)
        onFailed: message => win.showError(message)
    }
    // Shared dialogs open: while any is up the keyboard belongs to it, so
    // single-key and editing shortcuts must not reach the document behind.
    property int openDialogCount: 0
    component Dialog: C.Popup {
        id: dlg
        property string title: ""
        default property alias content: body.data
        // Where the keyboard was before opening, handed back on close.
        property Item focusBeforeOpen: null
        modal: true
        // Take the keyboard on open, so Escape, Delete, arrows and tool
        // letters cannot reach the canvas behind a modal dialog.
        focus: true
        onAboutToShow: focusBeforeOpen = win.activeFocusItem
        onVisibleChanged: win.openDialogCount = Math.max(0, win.openDialogCount + (visible ? 1 : -1))
        onClosed: {
            const back = focusBeforeOpen
            focusBeforeOpen = null
            // Another dialog opened from this one keeps the keyboard.
            if (win.openDialogCount === 0 && back && back.visible && back.enabled)
                back.forceActiveFocus(Qt.PopupFocusReason)
        }
        anchors.centerIn: parent
        width: 400; padding: Theme.s4
        background: Rectangle { color: Theme.panelRaised; border.width: Theme.hairline; border.color: Theme.borderStrong; radius: Theme.rMenu }
        Column {
            width: parent.width
            spacing: Theme.s3
            Text { text: dlg.title; font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; font.weight: Theme.wHeading; color: Theme.textPrimary }
            Column { id: body; width: parent.width; spacing: Theme.s2 }
        }
    }
    // Asked when a save dialog finished the name itself (added or changed
    // the suffix) and that file is already there.
    Dialog {
        id: overwriteDialog
        objectName: "overwriteFileDialog"
        property var picker: null
        // A picker still waiting for its answer is turned down before another takes the prompt.
        function ask(dialog) {
            const waiting = picker
            picker = dialog
            if (waiting && waiting !== dialog) waiting.declineOverwrite()
            open()
        }
        title: qsTr("Replace file?")
        onClosed: { const p = picker; picker = null; if (p && p.pendingOverwritePath !== "") p.declineOverwrite() }
        Connections {
            target: overwriteDialog.picker
            function onPendingOverwriteFileChanged() { if (overwriteDialog.picker && overwriteDialog.picker.pendingOverwritePath === "") overwriteDialog.close() }
        }
        Text { text: qsTr("%1 already exists. Replace it?").arg(overwriteDialog.picker ? overwriteDialog.picker.pendingOverwritePath : ""); textFormat: Text.PlainText; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary; width: parent.width; wrapMode: Text.WrapAnywhere }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Keep the existing file and go back without saving."); objectName: "overwriteCancel"; text: qsTr("Cancel"); showLabel: true; onClicked: overwriteDialog.close() }
            ToolButton { tip: qsTr("Write over the existing file with this one."); objectName: "overwriteReplace"; text: qsTr("Replace"); showLabel: true; onClicked: { if (overwriteDialog.picker) overwriteDialog.picker.confirmOverwrite(); overwriteDialog.close() } }
        }
    }
    Dialog {
        id: newDialog
        objectName: "newDocumentDialog"
        title: qsTr("New document")
        // The same list `omavector new --preset` reads, plus Custom.
        property var presets: backend.documentPresets.concat([{name: qsTr("Custom"), width: 0, height: 0, unit: ""}])
        property int preset: 0
        property string unit: "px"
        property int fromTemplate: 0   // 0 = blank, else the template at index - 1
        ComboField { tip: qsTr("Start from a blank artboard or from one of your saved templates."); objectName: "newFromTemplate"; width: parent.width; caption: qsTr("Start from"); model: [qsTr("Blank document")].concat(backend.templates.map(t => t.name)); currentIndex: newDialog.fromTemplate; onActivated: i => newDialog.fromTemplate = i }
        ComboField { tip: qsTr("The unit the rulers, fields and this size use."); visible: newDialog.fromTemplate === 0; width: parent.width; caption: qsTr("Units"); model: ["px", "pt", "pc", "mm", "cm", "in"]; currentIndex: model.indexOf(newDialog.unit); onActivated: i => newDialog.unit = model[i] }
        ComboField { tip: qsTr("A ready-made page size; choose Custom to type your own."); width: parent.width; caption: qsTr("Preset"); model: newDialog.presets.map(p => p.name); currentIndex: newDialog.preset; onActivated: i => { newDialog.preset = i; const p = newDialog.presets[i]; if (p.width > 0) { newW.pixels = p.width; newH.pixels = p.height; newDialog.unit = p.unit } } }
        Row {
            spacing: Theme.s2
            UnitField { tip: qsTr("Width of the first artboard."); id: newW; objectName: "newWidth"; width: 150; unit: newDialog.unit; label: qsTr("Width");   minimumPixels: 1; maximumPixels: 100000; pixels: 1920 }
            UnitField { tip: qsTr("Height of the first artboard."); id: newH; objectName: "newHeight"; width: 150; unit: newDialog.unit; label: qsTr("Height");   minimumPixels: 1; maximumPixels: 100000; pixels: 1080 }
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without a new document."); text: qsTr("Cancel"); showLabel: true; onClicked: newDialog.close() }
            ToolButton { tip: qsTr("Create the document with this artboard and start drawing."); objectName: "createDocument"; text: qsTr("Create"); showLabel: true; onClicked: { newW.finishEditing(); newH.finishEditing(); if (newDialog.fromTemplate > 0) { const t = backend.templates[newDialog.fromTemplate - 1]; newDialog.close(); if (t) backend.newDocumentFromTemplate(t.name); return } const action = {kind: "new", width: newW.pixels, height: newH.pixels, unit: newDialog.unit}; newDialog.close(); win.requestDocumentAction(action) } }
        }
    }
    Dialog {
        id: artboardGeometryDialog
        objectName: "artboardGeometryDialog"
        title: qsTr("Artboard position and size")
        property string sourceId: ""
        function edit(id) {
            const board = backend.artboards.find(a => a.id === id)
            if (!board) return
            sourceId = id; boardX.pixels = board.x; boardY.pixels = board.y
            boardW.pixels = board.width; boardH.pixels = board.height
            boardBleed.pixels = board.bleed || 0; boardMargin.pixels = board.margin || 0; open()
        }
        Text { width: parent.width; text: qsTr("Resize the canvas, or move it together with its artwork."); wrapMode: Text.WordWrap; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl }
        Grid {
            columns: 2; spacing: Theme.s2
            UnitField { tip: qsTr("Left edge of the artboard in document space."); id: boardX; objectName: "boardX"; width: 150; label: "X"; axis: "x" }
            UnitField { tip: qsTr("Top edge of the artboard in document space."); id: boardY; objectName: "boardY"; width: 150; label: "Y"; axis: "y" }
            UnitField { tip: qsTr("Width of the artboard."); id: boardW; objectName: "boardWidth"; width: 150; label: qsTr("Width"); minimumPixels: 1 }
            UnitField { tip: qsTr("Height of the artboard."); id: boardH; objectName: "boardHeight"; width: 150; label: qsTr("Height"); minimumPixels: 1 }
            UnitField { tip: qsTr("Extra area outside the trim that printers can cut into; PDF and EPS can include it."); id: boardBleed; objectName: "boardBleed"; width: 150; label: qsTr("Bleed"); minimumPixels: 0 }
            UnitField { tip: qsTr("Safe margin drawn inside the artboard as a guide; nothing is clipped."); id: boardMargin; objectName: "boardMargin"; width: 150; label: qsTr("Margin"); minimumPixels: 0 }
        }
        Text { width: parent.width; text: qsTr("Bleed grows the PDF page outside the board on every side (unless the export sets its own); the margin is the safe area drawn inside. Both show on the canvas."); wrapMode: Text.WordWrap; color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        Toggle { tip: qsTr("Keep the artwork on this artboard in place relative to it when the artboard moves."); id: boardMoveArtwork; label: qsTr("Move artwork with artboard"); checked: true }
        Text { width: parent.width; text: qsTr("Whole groups move once, with the artboard they overlap most. Hidden and locked artwork is included."); wrapMode: Text.WordWrap; color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        Row {
            anchors.right: parent.right; spacing: Theme.s2
            ToolButton { tip: qsTr("Close without changing the artboard."); text: qsTr("Cancel"); showLabel: true; onClicked: artboardGeometryDialog.close() }
            ToolButton { tip: qsTr("Apply this position, size, bleed and margin to the artboard."); objectName: "applyArtboardGeometry"; text: qsTr("Apply"); showLabel: true; onClicked: {
                const index = backend.artboards.findIndex(a => a.id === artboardGeometryDialog.sourceId)
                backend.setArtboardBleed(index, boardBleed.pixels, boardMargin.pixels)
                if (backend.setArtboardGeometry(index, boardX.pixels, boardY.pixels, boardW.pixels, boardH.pixels, boardMoveArtwork.checked)) { artboardGeometryDialog.close(); win.canvas.fitArtboard(index) }
            } }
        }
    }
    Dialog {
        id: arrangeArtboardsDialog
        objectName: "arrangeArtboardsDialog"
        title: qsTr("Arrange artboards")
        ComboField { tip: qsTr("Arrange in a grid, a row or a column."); id: boardLayout; objectName: "artboardLayout"; width: parent.width; caption: qsTr("Layout"); model: [qsTr("Row"), qsTr("Column"), qsTr("Grid")] }
        ValueField { tip: qsTr("How many artboards per row of the grid."); id: boardColumns; objectName: "artboardColumns"; visible: boardLayout.currentIndex === 2; width: 160; label: qsTr("Columns"); showLabel: true; decimals: 0; from: 1; to: Math.max(1, backend.artboards.length); value: 2 }
        UnitField { tip: qsTr("Gap between arranged artboards."); id: boardSpacing; objectName: "artboardSpacing"; width: 200; label: qsTr("Spacing"); minimumPixels: 0; pixels: 40 }
        Toggle { tip: qsTr("Move each artboard’s artwork along with it."); id: arrangeArtwork; label: qsTr("Move artwork with artboards"); checked: true }
        Text { width: parent.width; text: qsTr("Starts at the first artboard. Whole groups move once, with the artboard they overlap most. Hidden and locked artwork is included."); wrapMode: Text.WordWrap; color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        Row {
            anchors.right: parent.right; spacing: Theme.s2
            ToolButton { tip: qsTr("Close without moving anything."); text: qsTr("Cancel"); showLabel: true; onClicked: arrangeArtboardsDialog.close() }
            ToolButton { tip: qsTr("Lay the artboards out with these settings."); objectName: "applyArtboardArrangement"; text: qsTr("Arrange"); showLabel: true; onClicked: {
                const columns = boardLayout.currentIndex === 0 ? backend.artboards.length : boardLayout.currentIndex === 1 ? 1 : Math.min(backend.artboards.length, Math.round(boardColumns.value))
                if (backend.arrangeArtboards(columns, boardSpacing.pixels, arrangeArtwork.checked)) { arrangeArtboardsDialog.close(); win.canvas.fitAll() }
            } }
        }
    }
    Dialog {
        id: unitsDialog
        objectName: "unitsDialog"
        title: qsTr("Document units and origin")
        property var settings: ({})
        property var unitKeys: ["px", "pt", "pc", "mm", "cm", "in", "custom"]
        onOpened: {
            settings = backend.documentUnits; unitsChoice.currentIndex = unitKeys.indexOf(settings.unit)
            unitsDecimals.value = settings.decimals; customScale.value = settings.customScale; customName.text = settings.customName
            originChoice.currentIndex = Math.max(0, backend.artboards.findIndex(a => a.id === settings.originArtboard) + 1)
            originX.pixels = settings.originX; originY.pixels = settings.originY; unitsError.visible = false
        }
        ComboField { tip: qsTr("The unit shown throughout the document: pixels, points, millimetres and more."); id: unitsChoice; objectName: "documentUnitChoice"; width: parent.width; caption: qsTr("Units"); model: ["px", "pt", "pc", "mm", "cm", "in", qsTr("Custom")] }
        ValueField { tip: qsTr("Digits after the decimal point in every field."); id: unitsDecimals; objectName: "unitDecimals"; width: 200; label: qsTr("Decimal places"); showLabel: true; decimals: 0; from: 0; to: 6 }
        Row {
            visible: unitsChoice.currentIndex === 6; spacing: Theme.s2
            C.TextField { id: customName; objectName: "customUnitName"; width: 90; placeholderText: qsTr("Unit label"); color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; background: Rectangle { color: Theme.controlBg } hoverEnabled: true; Tooltip { visible: parent.hovered && !parent.activeFocus; detail: qsTr("The label shown after numbers in this unit.") } }
            ValueField { tip: qsTr("For a custom unit: how many pixels make one unit."); id: customScale; objectName: "customUnitScale"; width: 220; label: qsTr("Pixels per unit"); showLabel: true; decimals: 6; from: .000001; to: 1000000 }
        }
        ComboField { tip: qsTr("Where 0,0 sits: the document, a chosen artboard or an offset."); id: originChoice; objectName: "unitOriginBoard"; width: parent.width; caption: qsTr("Origin"); model: [qsTr("Document")].concat(backend.artboards.map(a => a.name)) }
        Row {
            spacing: Theme.s2
            UnitField { tip: qsTr("Horizontal shift of the origin."); id: originX; objectName: "unitOriginX"; width: 150; label: qsTr("Offset X"); unit: unitsChoice.currentIndex === 6 ? "px" : unitsDialog.unitKeys[unitsChoice.currentIndex] || "px" }
            UnitField { tip: qsTr("Vertical shift of the origin."); id: originY; objectName: "unitOriginY"; width: 150; label: qsTr("Offset Y"); unit: unitsChoice.currentIndex === 6 ? "px" : unitsDialog.unitKeys[unitsChoice.currentIndex] || "px" }
        }
        Text { width: parent.width; text: qsTr("Changes measurement and ruler labels. Artwork keeps its size. You can type a different unit, such as 25 mm, into dimension fields."); wrapMode: Text.WordWrap; color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        Text { id: unitsError; visible: false; width: parent.width; text: qsTr("Use a unique letter-only unit label and valid scale, precision and origin values."); wrapMode: Text.WordWrap; color: Theme.danger; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
        Row {
            anchors.right: parent.right; spacing: Theme.s2
            ToolButton { tip: qsTr("Close without changing units."); text: qsTr("Cancel"); showLabel: true; onClicked: unitsDialog.close() }
            ToolButton { tip: qsTr("Use these units and origin for the whole document."); objectName: "applyDocumentUnits"; text: qsTr("Apply"); showLabel: true; onClicked: {
                const board = backend.artboards[originChoice.currentIndex - 1]
                if (backend.setDocumentUnits({unit: unitsDialog.unitKeys[unitsChoice.currentIndex], decimals: unitsDecimals.value, customName: customName.text.trim(), customScale: customScale.value,
                    originArtboard: board ? board.id : "", originX: originX.pixels, originY: originY.pixels})) unitsDialog.close()
                else unitsError.visible = true
            } }
        }
    }
    Connections {
        target: backend
        function onActiveDocumentChanged() { artboardGeometryDialog.close(); arrangeArtboardsDialog.close(); unitsDialog.close() }
    }
    Dialog {
        id: discardDialog
        objectName: "unsavedDocumentDialog"
        width: backend.sessionEnabled && win.documentAction && win.documentAction.kind === "quit" ? 570 : 400
        focus: true
        closePolicy: backend.saving ? C.Popup.NoAutoClose : C.Popup.CloseOnEscape
        onClosed: if (!saveDialog.forPendingAction) { win.documentAction = null; if (!win.quitReviewSubmitted) backend.cancelApplicationQuit() }
        title: qsTr("Unsaved changes")
        Text { text: qsTr("Save changes to %1 before continuing?").arg(backend.title); textFormat: Text.PlainText; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary; width: parent.width; wrapMode: Text.WordWrap }
        Text { visible: win.documentError !== ""; text: win.documentError; textFormat: Text.PlainText; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.danger; width: parent.width; wrapMode: Text.WordWrap }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Go back without closing."); enabled: !backend.saving; objectName: "documentCancel"; text: qsTr("Cancel"); showLabel: true; onClicked: { backend.cancelApplicationQuit(); win.documentAction = null; discardDialog.close() } }
            ToolButton { tip: qsTr("Close and throw away the unsaved changes."); enabled: !backend.saving; objectName: "documentDiscard"; text: qsTr("Discard"); showLabel: true; onClicked: win.performDocumentAction("discard") }
            ToolButton { tip: qsTr("Close now but keep the changes for the next time the app opens."); enabled: !backend.saving; objectName: "documentKeepSession"; visible: backend.sessionEnabled && !!win.documentAction && win.documentAction.kind === "quit"; text: qsTr("Keep for next time"); showLabel: true; onClicked: win.performDocumentAction("keep") }
            ToolButton { tip: qsTr("Save the document, then close it."); enabled: !backend.saving; objectName: "documentSave"; text: backend.saving ? qsTr("Saving…") : qsTr("Save"); showLabel: true; onClicked: win.savePendingDocument() }
        }
    }
    Dialog {
        id: saveWarningDialog
        objectName: "saveWarningDialog"
        property string message: ""
        title: qsTr("Saved, but too large to reopen")
        Text { text: saveWarningDialog.message; textFormat: Text.PlainText; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.warning; width: 420; wrapMode: Text.WordWrap }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close this message. The file was saved."); text: qsTr("OK"); showLabel: true; onClicked: saveWarningDialog.close() }
        }
    }
    // Errors from menu commands, saving, opening and exporting must not be
    // missed: the status bar line alone is too quiet for them. A close or quit
    // in progress shows them in the unsaved-changes dialog, and dialogs that
    // print backend errors themselves keep them; repeats while this dialog
    // is open are listed once.
    function showError(message) {
        if (!message || win.documentAction || discardDialog.visible || filesDialog.visible || packageDialog.visible || recolorArtworkDialog.visible) return
        if (!errorDialog.visible) errorDialog.messages = [message]
        else if (errorDialog.messages.indexOf(message) < 0) errorDialog.messages = errorDialog.messages.concat([message]).slice(-5)
        errorDialog.open()
    }
    Dialog {
        id: errorDialog
        objectName: "errorDialog"
        property var messages: []
        readonly property string message: messages.join("\n\n")
        title: qsTr("That did not work")
        Text { text: errorDialog.message; textFormat: Text.PlainText; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.danger; width: 420; wrapMode: Text.WordWrap }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { objectName: "errorDialogClose"; tip: qsTr("Close this message."); text: qsTr("OK"); showLabel: true; onClicked: errorDialog.close() }
        }
    }
    Dialog {
        id: aboutDialog
        objectName: "aboutDialog"
        title: qsTr("About %1").arg(Theme.appName)
        Text { objectName: "aboutVersion"; width: parent.width; text: qsTr("%1 %2").arg(Theme.appName).arg(backend.version); textFormat: Text.PlainText; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Vector illustration for Linux"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Licence: GPL-3.0-or-later"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Copyright © Gavin Nugent"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { objectName: "aboutClose"; tip: qsTr("Close this window."); text: qsTr("OK"); showLabel: true; onClicked: aboutDialog.close() }
        }
    }
    Dialog {
        id: guideDialog
        title: qsTr("New guide")
        Row {
            spacing: Theme.s2
            ComboField { tip: qsTr("Whether the guide runs across (horizontal) or down (vertical)."); id: guideAxis; width: 150; caption: qsTr("Axis"); model: [qsTr("Horizontal"), qsTr("Vertical")]; currentIndex: 0 }
            UnitField { tip: qsTr("Where along the ruler the guide sits."); id: guidePos; width: 150; label: qsTr("Position"); axis: guideAxis.currentIndex === 0 ? "y" : "x"; minimumPixels: -100000; maximumPixels: 100000; pixels: 0 }
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without adding a guide."); text: qsTr("Cancel"); showLabel: true; onClicked: guideDialog.close() }
            ToolButton { tip: qsTr("Add the guide at this position; drag it later or lock all guides from the View menu."); text: qsTr("Add"); showLabel: true; onClicked: { backend.addGuide(guideAxis.currentIndex === 0, guidePos.pixels); guideDialog.close() } }
        }
    }
    Dialog {
        id: artboardDialog
        title: qsTr("New artboard")
        Row {
            spacing: Theme.s2
            UnitField { tip: qsTr("Width of the new artboard."); id: abW; width: 150; label: qsTr("Width");   minimumPixels: 1; maximumPixels: 100000; pixels: 1080 }
            UnitField { tip: qsTr("Height of the new artboard."); id: abH; width: 150; label: qsTr("Height");   minimumPixels: 1; maximumPixels: 100000; pixels: 1080 }
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without adding an artboard."); text: qsTr("Cancel"); showLabel: true; onClicked: artboardDialog.close() }
            ToolButton { tip: qsTr("Add an artboard of this size beside the others."); text: qsTr("Add"); showLabel: true; onClicked: { backend.addArtboard(abW.pixels, abH.pixels); artboardDialog.close(); win.canvas.fitAll() } }
        }
    }
    Dialog {
        id: redefineDialog
        title: qsTr("Redefine symbol from the selection")
        Text { width: 320; wrapMode: Text.WordWrap; text: qsTr("The selected artwork becomes the symbol's new content and every instance follows."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        ComboField { tip: qsTr("Which symbol the selection will replace."); id: redefineWhich; width: 320; caption: qsTr("Symbol"); model: backend.documentSymbols.map(s => s.name); currentIndex: 0 }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Keep the symbol as it is."); text: qsTr("Cancel"); showLabel: true; onClicked: redefineDialog.close() }
            ToolButton { tip: qsTr("Replace the symbol’s artwork with the selection; every instance updates."); text: qsTr("Redefine"); showLabel: true; enabled: backend.symbolCount > 0; onClicked: { const s = backend.documentSymbols[redefineWhich.currentIndex]; if (s) backend.redefineSymbol(s.id); redefineDialog.close() } }
        }
    }
    ColorSettingsDialog { id: colorSettingsDialog; objectName: "colorSettingsDialog" }
    ShortcutsEditorDialog { id: shortcutsEditorDialog; objectName: "shortcutsEditorDialog" }
    VariablesDialog { id: variablesDialog; objectName: "variablesDialog" }
    TransformEachDialog { id: transformEachDialog; objectName: "transformEachDialog" }
    AssetExportDialog { id: assetExportDialog; objectName: "assetExportDialog" }
    RecolorArtworkDialog { id: recolorArtworkDialog; objectName: "recolorArtworkDialog" }
    Solid3DDialog { id: solid3DDialog }
    UserGuide { id: userGuide; visible: false }
    // F1 answers in this window and its detached panels only: another document
    // window registers the same key, and two live copies would cancel out.
    // The item with the keyboard, in this window or in one of its detached panels.
    readonly property var keyFocusItem: {
        if (active) return activeFocusItem
        for (const key of detachedPanels) { const w = panelWindows[key]; if (w && w.active) return w.activeFocusItem }
        return null
    }
    readonly property bool ownWindowActive: active || detachedPanels.some(key => !!panelWindows[key] && panelWindows[key].active)
    Shortcut { sequence: "F1"; context: Qt.ApplicationShortcut; enabled: win.ownWindowActive; onActivated: win.openGuide(win.workspace === "Illustrate" || win.workspace === "Typography" ? "tool-" + backend.tool : "") }
    FilesDialog { id: filesDialog; objectName: "filesDialog"; shell: win }
    PackageDialog { id: packageDialog; objectName: "packageDialog"; shell: win }
    Connections { target: backend; function onExternalSaveConflict() { if (backend.scriptRunning) return; win.documentAction = null; discardDialog.close(); filesDialog.open() } }
    DocumentFontsDialog { id: documentFontsDialog; objectName: "documentFontsDialog" }
    ScriptLibraryDialog {
        onDraftChanged: win.draftStateChanged(); id: scriptDialog; onQuitReady: win.close() }
    MacroDialog {
        onDraftChanged: win.draftStateChanged()
        id: macroDialog
        onFinishEditsRequested: win.finishDocumentEdits()
        onQuitReady: win.close()
        onReviewSource: (source, name) => { scriptDialog.open(); scriptDialog.request({imported: {source: source, name: name}}) }
    }
    C.Popup {
        id: checkpointProgress; objectName: "checkpointProgress"
        anchors.centerIn: parent; width: 440; height: 150
        modal: true; focus: true; closePolicy: C.Popup.NoAutoClose; z: 1000; padding: Theme.s4
        background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }
        contentItem: Column {
            spacing: Theme.s3
            Text { text: qsTr("Keeping your session…"); color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle }
            Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Preparing your open documents for the next launch."); color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl }
            C.ProgressBar { width: parent.width; indeterminate: true; Accessible.name: qsTr("Saving session") }
        }
    }
    C.Popup {
        id: nativeProgressPopup; objectName: "nativeProgressPopup"
        anchors.centerIn: parent; width: 440; height: 180
        modal: true; focus: true; closePolicy: C.Popup.NoAutoClose; z: 1000; padding: Theme.s4
        background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }
        contentItem: Column {
            spacing: Theme.s3
            Text { text: backend.restoringSession ? qsTr("Restoring session") : backend.opening ? qsTr("Opening artwork") : qsTr("Processing artwork"); color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle }
            Text { objectName: "nativeProgressText"; width: parent.width; wrapMode: Text.WordWrap; text: backend.nativeProgress.message || ""; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl }
            C.ProgressBar { width: parent.width; indeterminate: true }
            ToolButton { tip: qsTr("Stop and keep the document as it is."); objectName: "nativeCancel"; visible: !backend.restoringSession; text: qsTr("Cancel"); showLabel: true; onClicked: backend.cancelNativeJob() }
        }
        Shortcut { sequence: "Escape"; context: Qt.WindowShortcut; enabled: nativeProgressPopup.visible && !backend.restoringSession; onActivated: backend.cancelNativeJob() }
    }
    Connections { target: backend; function onNativeChanged() { if (backend.nativeRunning) nativeProgressPopup.open(); else nativeProgressPopup.close() } }
    C.Popup {
        id: scriptProgress; objectName: "scriptProgress"
        anchors.centerIn: parent; width: 420; height: 160
        modal: true; focus: true; closePolicy: C.Popup.NoAutoClose; z: 1000; padding: Theme.s4
        background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }
        contentItem: Column {
            spacing: Theme.s3
            Text { text: qsTr("Running script…"); color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle }
            Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Stops after 10 seconds or 10,000 commands. Completed edits can be undone."); color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl }
            ToolButton { tip: qsTr("Interrupt the running script; changes it already made stay and can be undone."); objectName: "scriptCancel"; text: qsTr("Stop script"); onClicked: backend.cancelScript() }
        }
    }
    Connections {
        target: backend
        function onScriptRunningChanged() { if (backend.scriptRunning) scriptProgress.open(); else scriptProgress.close() }
    }
    Dialog {
        id: brushDialog
        objectName: "brushDialog"
        title: brushDialog.forTool ? qsTr("Paint with a brush") : qsTr("Apply a brush")
        property bool forTool: false
        property var variation: ({})
        function openForTool() {
            forTool = true
            const b = backend.currentBrush
            if (b.kind) {
                brushKind.currentIndex = ["scatter", "art", "pattern"].indexOf(b.kind)
                brushSymbol.currentIndex = backend.documentSymbols.findIndex(s => s.id === b.symbol)
                brushSize.value = b.size * 100; brushSpacing.value = b.spacing * 100; brushRotation.value = b.rotation
                brushAlong.checked = b.along; brushFlip.checked = b.flip
                brushColorize.currentIndex = Math.max(0, ["", "tints", "hue"].indexOf(b.colorize))
                variation = Object.assign({}, b)
            }
            open()
        }
        onClosed: forTool = false
        Text { width: 360; wrapMode: Text.WordWrap; text: brushDialog.forTool ? qsTr("The Paintbrush tool paints this symbol along every stroke you draw until Object ▸ Brush ▸ Paint Plain Strokes.") : qsTr("A symbol rides the selected paths in place of their stroke: scattered as copies, stretched over the length (art) or repeated end to end (pattern). It stays live — Properties ▸ Brush tunes it, Expand bakes it."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        Row {
            spacing: Theme.s2
            ComboField { tip: qsTr("Plain paints a stroke; Scatter sprinkles copies of a symbol; Art stretches one copy along the path; Pattern tiles copies."); id: brushKind; objectName: "brushKind"; width: 176; caption: qsTr("Kind"); model: [qsTr("Scatter"), qsTr("Art"), qsTr("Pattern")]; currentIndex: 0 }
            ComboField { tip: qsTr("The symbol the brush paints with."); id: brushSymbol; objectName: "brushSymbol"; width: 176; caption: qsTr("Symbol"); model: backend.documentSymbols.map(s => s.name); currentIndex: 0 }
        }
        Row {
            spacing: Theme.s2
            ValueField { tip: qsTr("Size of each copy as a percentage of the symbol."); id: brushSize; objectName: "dialogBrushSize"; width: 116; label: qsTr("Size"); suffix: " %"; decimals: 0; step: 5; from: 1; to: 1000; value: 100 }
            ValueField { tip: qsTr("Gap between copies along the path."); id: brushSpacing; objectName: "dialogBrushSpacing"; visible: brushKind.currentIndex === 0; width: 116; label: qsTr("Spacing"); suffix: " %"; decimals: 0; step: 5; from: 5; to: 1000; value: 100 }
            ValueField { tip: qsTr("Angle of each copy."); id: brushRotation; visible: brushKind.currentIndex === 0; width: 112; label: qsTr("Rotation"); suffix: "°"; decimals: 0; step: 5; from: -360; to: 360; value: 0 }
        }
        Row {
            spacing: Theme.s4
            Toggle { tip: qsTr("Rotate each copy to follow the direction of the path."); id: brushAlong; visible: brushKind.currentIndex === 0; label: qsTr("Turn with the path"); checked: true }
            Toggle { tip: qsTr("Mirror the copies to the other side of the path."); id: brushFlip; label: qsTr("Flip across the path"); checked: false }
        }
        Row {
            spacing: Theme.s2
            ComboField { tip: qsTr("How the stroke colour tints the artwork: not at all, as tints, or by shifting its hue."); id: brushColorize; objectName: "brushColorize"; width: 176; caption: qsTr("Colourise"); model: [qsTr("Artwork colours"), qsTr("Tints of the stroke"), qsTr("Stroke hue")]; currentIndex: 0 }
            Text { anchors.verticalCenter: parent.verticalCenter; width: 176; wrapMode: Text.WordWrap; text: qsTr("Tints: black becomes the path's stroke colour, white stays. Hue: the stroke's hue at the artwork's lightness."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        }
        BrushVariationControls {
            objectName: "dialogBrushVariation"
            width: 360
            visible: brushKind.currentIndex === 0
            settings: brushDialog.variation
            onEdited: (key, value) => { const next = Object.assign({}, brushDialog.variation); next[key] = value; brushDialog.variation = next }
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without changing the brush."); text: qsTr("Cancel"); showLabel: true; onClicked: brushDialog.close() }
            ToolButton { tip: qsTr("Open the saved brush presets in the Assets workspace."); text: qsTr("Presets…"); showLabel: true; onClicked: { brushDialog.close(); win.assetCategory = "brushes"; win.workspace = "Assets" } }
            ToolButton { tip: qsTr("Use this brush: paint with it, or apply it to the selected paths."); objectName: "brushApply"; text: brushDialog.forTool ? qsTr("Paint") : qsTr("Apply"); showLabel: true; enabled: backend.symbolCount > 0 && brushSymbol.currentIndex >= 0; onClicked: {
                const s = backend.documentSymbols[brushSymbol.currentIndex]; if (!s) return
                const kind = ["scatter", "art", "pattern"][brushKind.currentIndex]
                const settings = Object.assign({}, brushDialog.variation, { kind: kind, symbol: s.id, size: brushSize.value / 100, spacing: brushSpacing.value / 100, rotation: brushRotation.value, along: brushAlong.checked, flip: brushFlip.checked, colorize: ["", "tints", "hue"][brushColorize.currentIndex] })
                if (brushDialog.forTool) { backend.currentBrush = settings; backend.tool = "brush"; win.workspace = "Illustrate" }
                else backend.applyBrushSettings(settings)
                brushDialog.close() } }
        }
    }
    Dialog {
        id: transformDialog
        property string kind: "rotate"
        function openKind(k) { kind = k; open() }
        Connections { target: backend; function onTransformDialogRequested(k) { transformDialog.openKind(k) } }
        title: kind === "rotate" ? qsTr("Rotate") : kind === "scale" ? qsTr("Scale") : kind === "reflect" ? qsTr("Reflect") : qsTr("Shear")
        Row {
            spacing: Theme.s2
            ValueField { tip: qsTr("The amount to transform by."); id: tfA; objectName: "transformA"; width: 150; label: transformDialog.kind === "rotate" ? qsTr("Angle") : transformDialog.kind === "scale" ? qsTr("Width") : transformDialog.kind === "reflect" ? qsTr("Axis") : qsTr("Horizontal"); suffix: transformDialog.kind === "scale" ? " %" : "°"; decimals: 1; step: transformDialog.kind === "scale" ? 10 : 15; from: transformDialog.kind === "scale" ? 1 : -360; to: transformDialog.kind === "scale" ? 1000 : 360; value: transformDialog.kind === "scale" ? 100 : transformDialog.kind === "reflect" ? 90 : 0 }
            ValueField { tip: qsTr("The vertical amount; type the same value as the first field to keep proportions."); id: tfB; width: 150; visible: transformDialog.kind === "scale" || transformDialog.kind === "shear"; label: transformDialog.kind === "scale" ? qsTr("Height") : qsTr("Vertical"); suffix: transformDialog.kind === "scale" ? " %" : "°"; decimals: 1; step: transformDialog.kind === "scale" ? 10 : 15; from: transformDialog.kind === "scale" ? 1 : -89; to: transformDialog.kind === "scale" ? 1000 : 89; value: transformDialog.kind === "scale" ? 100 : 0 }
        }
        Text { width: 320; wrapMode: Text.WordWrap; text: transformDialog.kind === "reflect" ? qsTr("The axis angle: 90 flips left–right, 0 flips top–bottom, 45 mirrors across a diagonal.") : transformDialog.kind === "scale" ? (backend.hasTransformPivot ? qsTr("Percent of the current size, about the reference point.") : qsTr("Percent of the current size, about the selection's centre.")) : (backend.hasTransformPivot ? qsTr("About the reference point set with the Rotate, Scale, Shear or Reflect tool.") : qsTr("About the selection's centre.")); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without transforming."); text: qsTr("Cancel"); showLabel: true; onClicked: transformDialog.close() }
            ToolButton { tip: qsTr("Transform a copy and leave the original where it is."); text: qsTr("Copy"); showLabel: true; onClicked: { backend.transformSelection(transformDialog.kind, tfA.value, tfB.value, true); transformDialog.close() } }
            ToolButton { objectName: "transformOk"; tip: qsTr("Apply the transform to the selection."); text: qsTr("OK"); showLabel: true; onClicked: { backend.transformSelection(transformDialog.kind, tfA.value, tfB.value, false); transformDialog.close() } }
        }
    }
    Dialog {
        id: blendDialog
        title: qsTr("Blend")
        Text { width: 320; wrapMode: Text.WordWrap; text: qsTr("Shapes in between the two selected ones, colour and stroke blending as they go, grouped above the first."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        ValueField { tip: qsTr("How many in-between shapes the blend draws."); id: blendSteps; width: 150; label: qsTr("Steps"); decimals: 0; step: 1; from: 1; to: 200; value: 5 }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without blending."); text: qsTr("Cancel"); showLabel: true; onClicked: blendDialog.close() }
            ToolButton { tip: qsTr("Create a live editable blend between the selected shapes with this many intermediate steps."); text: qsTr("Make"); showLabel: true; enabled: backend.selectedCount >= 2; onClicked: { backend.makeLiveBlend(blendSteps.value); blendDialog.close() } }
        }
    }
    Dialog {
        id: patternDialog
        title: qsTr("Generate pattern")
        Text { width: 320; wrapMode: Text.WordWrap; text: qsTr("The selection becomes one tile that repeats in every direction. It lands in the Patterns tab and in Assets, ready for any fill or stroke."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        Rectangle {
            width: 320; height: Theme.hControl; radius: Theme.rControl
            color: Theme.controlBg; border.width: Theme.hairline; border.color: patternName.activeFocus ? Theme.accent : Theme.border
            TextInput { id: patternName; objectName: "patternName"; anchors.fill: parent; anchors.leftMargin: Theme.s2; verticalAlignment: TextInput.AlignVCenter; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                HoverHandler { id: patternNameHover } Tooltip { visible: patternNameHover.hovered && !parent.activeFocus; detail: qsTr("Name for the new pattern swatch.") }
                Text { visible: patternName.text === "" && !patternName.activeFocus; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Name"); font: patternName.font; color: Theme.textMuted } }
        }
        Row {
            spacing: Theme.s2
            ValueField { tip: qsTr("Space between tiles when the pattern repeats."); id: patternSpacing; width: 160; label: qsTr("Spacing"); suffix: " px"; decimals: 1; step: 2; from: 0; to: 1000; value: 8 }
            Toggle { tip: qsTr("Remove the original artwork once it has become a pattern."); id: patternRemove; anchors.verticalCenter: parent.verticalCenter; label: qsTr("Remove the source"); checked: false }
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without making a pattern."); text: qsTr("Cancel"); showLabel: true; onClicked: patternDialog.close() }
            ToolButton { tip: qsTr("Turn the selection into a repeating pattern swatch you can fill with."); text: qsTr("Make Pattern"); showLabel: true; enabled: backend.selectedCount > 0; onClicked: { backend.makePatternFromSelection(patternSpacing.value, patternName.text, patternRemove.checked); win.swatchTab = 3; patternDialog.close() } }
        }
    }
    Dialog {
        id: vectorizeDialog
        title: qsTr("Vectorize image")
        width: 460
        property bool mono: false
        property int tracePreset: 0
        // The settings as the tracer takes them; every change previews after a pause.
        function traceOptions() { return {mono: vectorizeDialog.mono, colors: traceColors.value, threshold: traceThreshold.value, detail: [256, 512, 1024][traceDetail.currentIndex], smoothing: traceSmoothing.value, speckle: traceSpeckle.value, stacked: traceStacked.checked, ignoreWhite: traceIgnoreWhite.checked, centerline: traceCenterline.checked, removeSource: traceRemove.checked} }
        function applyPreset(idx) {
            tracePreset = idx
            if (idx === 1) { mono = false; traceColors.value = 3; traceDetail.currentIndex = 1; traceSmoothing.value = 1.5; traceSpeckle.value = 6; traceIgnoreWhite.checked = false; traceCenterline.checked = false }
            else if (idx === 2) { mono = false; traceColors.value = 6; traceDetail.currentIndex = 1; traceSmoothing.value = 1.2; traceSpeckle.value = 4; traceIgnoreWhite.checked = false; traceCenterline.checked = false }
            else if (idx === 3) { mono = false; traceColors.value = 16; traceDetail.currentIndex = 2; traceSmoothing.value = 1.0; traceSpeckle.value = 2; traceIgnoreWhite.checked = false; traceCenterline.checked = false }
            else if (idx === 4) { mono = false; traceColors.value = 32; traceDetail.currentIndex = 2; traceSmoothing.value = 0.6; traceSpeckle.value = 1; traceIgnoreWhite.checked = false; traceCenterline.checked = false }
            else if (idx === 5) { mono = true; traceThreshold.value = 128; traceDetail.currentIndex = 1; traceSmoothing.value = 1.5; traceSpeckle.value = 6; traceIgnoreWhite.checked = true; traceCenterline.checked = false }
            else if (idx === 6) { mono = true; traceThreshold.value = 140; traceDetail.currentIndex = 2; traceSmoothing.value = 1.0; traceSpeckle.value = 2; traceIgnoreWhite.checked = true; traceCenterline.checked = true }
            else if (idx === 7) { mono = true; traceThreshold.value = 160; traceDetail.currentIndex = 2; traceSmoothing.value = 0.5; traceSpeckle.value = 1; traceIgnoreWhite.checked = true; traceCenterline.checked = true }
            schedule()
        }
        function schedule() { if (visible) previewTimer.restart() }
        Timer { id: previewTimer; interval: 300; onTriggered: if (vectorizeDialog.visible && backend.selectionIsImage) backend.previewTrace(vectorizeDialog.traceOptions()) }
        onOpened: previewTimer.restart()
        onClosed: backend.clearTracePreview()
        onMonoChanged: schedule()
        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("The selected image is traced into colour shapes, grouped above it. The image stays until you remove it. The canvas shows the result as you set it."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        ComboField {
            objectName: "tracePresetCombo"
            width: parent.width
            caption: qsTr("Preset")
            tip: qsTr("Choose a tracing preset.")
            model: [qsTr("Custom"), qsTr("3 Colours"), qsTr("6 Colours"), qsTr("16 Colours"), qsTr("High Fidelity Photo"), qsTr("Silhouettes"), qsTr("Line Art"), qsTr("Technical Drawing")]
            currentIndex: vectorizeDialog.tracePreset
            onActivated: i => vectorizeDialog.applyPreset(i)
        }
        SegmentedControl { tips: [qsTr("Shapes in the colours the image has."), qsTr("One ink where the image is darker than the threshold.")]; tip: qsTr("Trace into colour shapes, or into a single ink at the threshold below."); labels: [qsTr("Colour"), qsTr("Monochrome")]; currentIndex: vectorizeDialog.mono ? 1 : 0; onActivated: i => vectorizeDialog.mono = i === 1 }
        Row {
            spacing: Theme.s2
            ValueField { tip: qsTr("How many colours the trace reduces the image to."); visible: !vectorizeDialog.mono; id: traceColors; objectName: "traceColors"; width: 170; label: qsTr("Colours"); decimals: 0; step: 1; from: 2; to: 32; value: 8; onValueChanged: vectorizeDialog.schedule() }
            SliderField { tip: qsTr("For monochrome: the brightness that separates ink from paper."); visible: vectorizeDialog.mono; id: traceThreshold; objectName: "traceThreshold"; width: 260; label: qsTr("Threshold"); labelWidth: 70; from: 1; to: 254; decimals: 0; value: 128; onValueChanged: vectorizeDialog.schedule() }
            ComboField { tip: qsTr("How closely the paths follow the pixels: more detail means more anchors."); id: traceDetail; width: 180; caption: qsTr("Detail"); model: [qsTr("Low — 256 px"), qsTr("Medium — 512 px"), qsTr("High — 1024 px")]; currentIndex: 1; onCurrentIndexChanged: vectorizeDialog.schedule() }
        }
        SliderField { tip: qsTr("How much the traced curves are smoothed."); id: traceSmoothing; objectName: "traceSmoothing"; width: parent.width; label: qsTr("Smoothing"); labelWidth: 70; from: 0; to: 5; decimals: 1; suffix: " px"; value: 1.5; onValueChanged: vectorizeDialog.schedule() }
        SliderField { tip: qsTr("Specks smaller than this are dropped."); id: traceSpeckle; objectName: "traceSpeckle"; width: parent.width; label: qsTr("Speckle"); labelWidth: 70; from: 0; to: 100; decimals: 0; suffix: " px²"; value: 4; onValueChanged: vectorizeDialog.schedule() }
        Row { spacing: Theme.s3; Toggle { id: traceStacked; tip: qsTr("Shapes overlap in layers so no gaps show between colours; off cuts them out like a jigsaw."); label: qsTr("Stacked (no gaps)"); checked: true; onCheckedChanged: vectorizeDialog.schedule() } Toggle { id: traceRemove; tip: qsTr("Delete the original image once the shapes are made."); label: qsTr("Remove the image afterwards"); checked: false } }
        Row { spacing: Theme.s3; Toggle { id: traceIgnoreWhite; objectName: "traceIgnoreWhite"; tip: qsTr("Drop white background shapes so traced artwork sits transparently."); label: qsTr("Ignore white"); checked: false; onCheckedChanged: vectorizeDialog.schedule() } Toggle { id: traceCenterline; objectName: "traceCenterline"; tip: qsTr("Thin dark strokes down to hairline shapes for sketches and technical line art. The result is filled outlines, not open stroked paths."); label: qsTr("Thin lines (Line Art)"); checked: false; onCheckedChanged: vectorizeDialog.schedule() } }
        Row {
            spacing: Theme.s3
            Toggle { tip: qsTr("Preview the trace on the canvas before applying it."); objectName: "tracePreviewToggle"; label: qsTr("Show the traced result"); checked: backend.tracePreviewVisible; onToggled: backend.tracePreviewVisible = checked }
            Text { anchors.verticalCenter: parent.verticalCenter; objectName: "tracePreviewStatus"; text: backend.tracePreviewBusy ? qsTr("Previewing…") : backend.tracePreviewCount > 0 ? qsTr("%1 shape(s)").arg(backend.tracePreviewCount) : ""; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close and keep the image as it is."); text: qsTr("Cancel"); showLabel: true; onClicked: vectorizeDialog.close() }
            ToolButton { tip: qsTr("Replace the image with the traced vector shapes."); objectName: "traceApply"; text: qsTr("Apply"); showLabel: true; enabled: backend.selectionIsImage; onClicked: { backend.clearTracePreview(); backend.startNativeJob("trace", vectorizeDialog.traceOptions()); vectorizeDialog.close() } }
        }
    }
    Dialog {
        id: outlinesDialog
        objectName: "outlinesDialog"
        title: qsTr("Create outlines")
        Text { width: 360; wrapMode: Text.WordWrap; text: qsTr("The text becomes ordinary paths: it will print and open anywhere without the font, but it can no longer be edited or spell-checked as text. Keeping a copy leaves the editable text hidden behind the outlines, ready to show again."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
        Toggle { tip: qsTr("Keep the original text as a hidden layer so it can still be edited later."); id: outlinesKeep; objectName: "outlinesKeep"; label: qsTr("Keep an editable copy (hidden)"); checked: true }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close and keep the text live."); text: qsTr("Cancel"); showLabel: true; onClicked: outlinesDialog.close() }
            ToolButton { tip: qsTr("Convert the text to paths; the letters stop being editable text."); objectName: "outlinesApply"; text: qsTr("Create Outlines"); showLabel: true; enabled: backend.selectionIsText; onClicked: { backend.createOutlines(outlinesKeep.checked); outlinesDialog.close() } }
        }
    }
    Dialog {
        id: rasterizeDialog
        title: qsTr("Rasterize")
        Text { width: 320; wrapMode: Text.WordWrap; text: qsTr("Each selected object becomes an embedded image, effects and all. This is the one-way door: keep a vector copy if you may want it back."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        Row {
            spacing: Theme.s2
            ComboField { tip: qsTr("Pixels per inch of the raster copy."); id: rasterScale; width: 170; caption: qsTr("Resolution"); model: [qsTr("1× — screen"), qsTr("2× — retina"), qsTr("3×"), qsTr("4× — print-ish")]; currentIndex: 1 }
            Toggle { tip: qsTr("Keep the background transparent instead of white."); id: rasterTransparent; anchors.verticalCenter: parent.verticalCenter; label: qsTr("Transparent"); checked: true }
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without rasterizing."); text: qsTr("Cancel"); showLabel: true; onClicked: rasterizeDialog.close() }
            ToolButton { tip: qsTr("Replace the selection with a pixel image at this resolution."); text: qsTr("Rasterize"); showLabel: true; onClicked: { backend.rasterizeSelection([1, 2, 3, 4][rasterScale.currentIndex], rasterTransparent.checked); rasterizeDialog.close() } }
        }
    }
    Dialog {
        id: preferencesDialog
        objectName: "preferencesDialog"
        title: qsTr("Preferences")
        width: Math.min(460, win.width - Theme.s4 * 2)
        component PreferenceCaption: Text {
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
            color: Theme.textSecondary
        }
        Grid {
            id: preferenceNumbers
            width: parent.width; columns: 2
            columnSpacing: Theme.s2; rowSpacing: Theme.s2
            readonly property real fieldWidth: (width - columnSpacing) / 2
            Column {
                width: preferenceNumbers.fieldWidth; spacing: Theme.s1
                PreferenceCaption { text: prefAutosaveNumber.label }
                ValueField { tip: qsTr("Minutes between automatic recovery saves."); id: prefAutosaveNumber; objectName: "prefAutosave"; width: parent.width; label: qsTr("Autosave every"); suffix: qsTr(" min"); decimals: 0; step: 1; from: 1; to: 60; value: backend.autosaveMinutes; onEdited: v => backend.autosaveMinutes = v }
            }
            Column {
                width: preferenceNumbers.fieldWidth; spacing: Theme.s1
                PreferenceCaption { text: prefNudgeNumber.label }
                ValueField { tip: qsTr("How far the arrow keys move a selection; Shift moves ten times that."); id: prefNudgeNumber; objectName: "prefNudge"; width: parent.width; label: qsTr("Arrow nudge"); suffix: " px"; decimals: 1; step: 0.5; from: 0.1; to: 100; value: backend.nudgeStep; onEdited: v => backend.nudgeStep = v }
            }
            Column {
                width: preferenceNumbers.fieldWidth; spacing: Theme.s1
                PreferenceCaption { text: prefSimilarNumber.label }
                ValueField { tip: qsTr("How different colours can be and still count as the same for Select ▸ Same ▸ Similar."); id: prefSimilarNumber; objectName: "prefSimilar"; width: parent.width; label: qsTr("Similar colour"); suffix: qsTr(" RGB"); decimals: 0; step: 5; from: 0; to: 255; value: backend.magicTolerance; onEdited: v => backend.magicTolerance = v }
            }
            Column {
                width: preferenceNumbers.fieldWidth; spacing: Theme.s1
                PreferenceCaption { text: prefGridNumber.label }
                ValueField { tip: qsTr("Default spacing of the document grid for new documents."); id: prefGridNumber; objectName: "prefGridSize"; width: parent.width; label: qsTr("Grid size"); suffix: " px"; decimals: 1; step: 1; from: 1; to: 1000; value: backend.gridSize; onEdited: v => backend.gridSize = v }
            }
            Column {
                width: preferenceNumbers.fieldWidth; spacing: Theme.s1
                PreferenceCaption { text: prefPencilNumber.label }
                ValueField { tip: qsTr("How much the Pencil and Smooth tools relax a drawn line."); id: prefPencilNumber; objectName: "prefPencilSmoothing"; width: parent.width; label: qsTr("Pencil smoothing"); suffix: " px"; decimals: 1; step: 0.5; from: 0; to: 20; value: backend.pencilSmoothing; onEdited: v => backend.pencilSmoothing = v }
            }
            Column {
                width: preferenceNumbers.fieldWidth; spacing: Theme.s1
                PreferenceCaption { text: prefBrushNumber.label }
                ValueField { tip: qsTr("Default width of the Paintbrush."); id: prefBrushNumber; objectName: "prefBrushWidth"; width: parent.width; label: qsTr("Brush width"); suffix: " px"; decimals: 1; step: 1; from: 0.5; to: 400; value: backend.brushWidth; onEdited: v => backend.brushWidth = v }
            }
        }
        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Similar colour sets the RGB distance used by Select ▸ Same ▸ Similar."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        Row {
            width: parent.width; spacing: Theme.s2
            ComboField { tip: qsTr("Default grid pattern for new documents: rectangular, isometric or polar."); width: preferenceNumbers.fieldWidth; anchors.bottom: parent.bottom; caption: qsTr("Grid kind"); model: [qsTr("Rectangular"), qsTr("Isometric"), qsTr("Polar")]; currentIndex: ["rect", "iso", "polar"].indexOf(backend.gridKind); onActivated: i => backend.gridKind = ["rect", "iso", "polar"][i] }
            Column {
                visible: backend.gridKind === "iso"; width: preferenceNumbers.fieldWidth; spacing: Theme.s1
                PreferenceCaption { text: prefAngleNumber.label }
                ValueField { tip: qsTr("Slant of the isometric grid lines."); id: prefAngleNumber; objectName: "prefGridAngle"; width: parent.width; label: qsTr("Isometric angle"); suffix: "°"; decimals: 1; step: 5; from: 5; to: 85; value: backend.gridAngle; onEdited: v => backend.gridAngle = v }
            }
            Column {
                visible: backend.gridKind === "polar"; width: preferenceNumbers.fieldWidth; spacing: Theme.s1
                PreferenceCaption { text: prefSpokesNumber.label }
                ValueField { tip: qsTr("How many spokes a polar grid draws."); id: prefSpokesNumber; objectName: "prefGridSpokes"; width: parent.width; label: qsTr("Polar spokes"); decimals: 0; step: 1; from: 2; to: 90; value: backend.gridDivisions; onEdited: v => backend.gridDivisions = v }
            }
        }
        Row {
            width: parent.width; spacing: Theme.s2
            ComboField { tip: qsTr("Which engine draws the canvas: Skia is faster; Qt is the reference and fallback."); objectName: "prefRenderer"; width: preferenceNumbers.fieldWidth; caption: qsTr("Viewport renderer"); model: backend.hasSkia ? [qsTr("Skia"), qsTr("Qt")] : [qsTr("Qt")]; currentIndex: backend.hasSkia ? ["skia", "qt"].indexOf(backend.renderEngine) : 0; onActivated: i => backend.renderEngine = backend.hasSkia ? ["skia", "qt"][i] : "qt" }
            Text { width: preferenceNumbers.fieldWidth; wrapMode: Text.WordWrap; text: win.canvas ? win.canvas.renderingStatus : ""; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        }
        Toggle { tip: qsTr("Store placed images inside the file, or keep only their paths."); label: qsTr("Embed placed images in the file (off = link by path)"); checked: backend.embedImages; onToggled: backend.embedImages = checked }
        Column {
            width: parent.width; spacing: Theme.s1
            PreferenceCaption { text: qsTr("Interface rendering — next launch") }
            ComboField { tip: qsTr("Draw the interface with Vulkan when a probe passes, or always on the CPU."); objectName: "prefInterface"; width: parent.width; Accessible.name: qsTr("Interface rendering"); model: [qsTr("Automatic — prefer Vulkan"), qsTr("Software (CPU)")]; currentIndex: graphics.preference === "software" ? 1 : 0; onActivated: i => graphics.preference = i === 1 ? "software" : "auto" }
        }
        Text { objectName: "interfaceStatus"; width: parent.width; wrapMode: Text.WordWrap; text: graphics.status; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        ComboField { tip: qsTr("How much room the controls take: compact fits the most on screen, comfortable gives larger targets and more space."); objectName: "prefDensity"; width: parent.width; caption: qsTr("Interface density"); Accessible.name: qsTr("Interface density"); model: [qsTr("Compact"), qsTr("Normal"), qsTr("Comfortable")]; currentIndex: Math.max(0, ["compact", "normal", "comfortable"].indexOf(win.interfaceDensity)); onActivated: i => win.interfaceDensity = ["compact", "normal", "comfortable"][i] }
        Toggle { tip: qsTr("New documents start with smart guides on."); label: qsTr("Smart guides on by default"); checked: backend.smartGuides; onToggled: backend.smartGuides = checked }
        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Settings are remembered. Interface rendering changes at the next launch; other settings apply now."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Put every preference back to its default."); text: qsTr("Reset"); showLabel: true; onClicked: { backend.resetPreferences(); graphics.preference = "auto"; win.interfaceDensity = "compact" } }
            ToolButton { tip: qsTr("Close; preferences are already saved."); text: qsTr("Done"); showLabel: true; onClicked: preferencesDialog.close() }
        }
    }
    Dialog {
        id: offsetDialog
        title: qsTr("Offset path")
        Text { width: 320; wrapMode: Text.WordWrap; text: qsTr("A copy of the selection, grown (or shrunk with a negative offset) by this much, placed above it."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        Row {
            spacing: Theme.s2
            ValueField { tip: qsTr("Distance to offset the path outward (positive) or inward (negative)."); id: offsetAmount; objectName: "offsetAmount"; width: 150; label: qsTr("Offset"); suffix: " px"; decimals: 1; step: 1; from: -1000; to: 1000; value: 10 }
            Toggle { tip: qsTr("Round the corners of the offset path instead of mitring them."); id: offsetRound; anchors.verticalCenter: parent.verticalCenter; label: qsTr("Round joins"); checked: true }
        }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close without offsetting."); text: qsTr("Cancel"); showLabel: true; onClicked: offsetDialog.close() }
            ToolButton { tip: qsTr("Make an offset copy of the selected path."); text: qsTr("Offset"); showLabel: true; onClicked: { backend.offsetPath(offsetAmount.value, offsetRound.checked); offsetDialog.close() } }
        }
    }
    Dialog {
        id: simplifyDialog
        title: qsTr("Simplify path")
        Text { width: 320; wrapMode: Text.WordWrap; text: qsTr("Refits the selected paths with fewer anchors. Tolerance is how far the new curve may stray from the old one."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        SliderField { tip: qsTr("How far a point may move when it is removed; higher removes more anchors."); id: simplifyTolerance; width: 320; label: qsTr("Tolerance"); labelWidth: 80; from: 0.1; to: 20; decimals: 1; suffix: " px"; value: 2 }
        Row {
            anchors.right: parent.right
            spacing: Theme.s2
            ToolButton { tip: qsTr("Close and keep every anchor."); text: qsTr("Cancel"); showLabel: true; onClicked: simplifyDialog.close() }
            ToolButton { tip: qsTr("Remove anchors that do not change the shape within the tolerance."); objectName: "simplifyApply"; text: qsTr("Simplify"); showLabel: true; onClicked: { backend.startNativeJob("simplify", {tolerance: simplifyTolerance.value}); simplifyDialog.close() } }
        }
    }
    Connections { target: backend; function onDocumentAboutToChange() { win.finishDocumentEdits() } function onError(m) { backend.setStatus(m); win.documentError = m; win.showError(m) }
        function onWarning(m) { backend.setStatus(m); saveWarningDialog.message = m; saveWarningDialog.open() } }

    // ── layout ──────────────────────────────────────────────────────────
    Column {
        enabled: !(backend.applicationQuitPending && win.quitReviewSubmitted)
        anchors.fill: parent
        spacing: 0
        AppTitleBar {
            id: titleBar
            width: parent.width
            target: win
            shell: win
            canvas: win.canvas
            workspace: win.workspace
            visible: !win.canvasOnly
            height: visible ? implicitHeight : 0
        }
        Rectangle {
            id: sessionBanner
            objectName: "sessionBanner"
            width: parent.width; visible: backend.sessionNotice !== "" && !win.canvasOnly
            height: visible ? Math.max(sessionMessage.implicitHeight + Theme.s2 * 2, Theme.hContextBar) : 0
            color: Theme.panelRaised
            Text { id: sessionMessage; anchors.left: parent.left; anchors.leftMargin: Theme.s4; anchors.right: sessionActions.left; anchors.rightMargin: Theme.s3; anchors.verticalCenter: parent.verticalCenter; text: backend.sessionNotice; textFormat: Text.PlainText; wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.warning }
            Row {
                id: sessionActions; anchors.right: parent.right; anchors.rightMargin: Theme.s2; anchors.verticalCenter: parent.verticalCenter; spacing: Theme.s2
                ToolButton { tip: qsTr("Open the Files dialog to compare, keep or reload the changed documents."); visible: backend.externalIssueCount > 0; text: qsTr("Review files"); showLabel: true; onClicked: win.openFiles() }
                ToolButton { tip: qsTr("Hide this notice; Files in the status bar keeps the list."); text: qsTr("Dismiss"); showLabel: true; onClicked: backend.dismissSessionNotice() }
            }
        }
        DocumentTabs {
            id: otherDocumentTabs; shell: win; width: parent.width
            visible: !win.canvasOnly && (win.workspace === "Assets" || win.workspace === "Export")
            height: visible ? Theme.hDocTabs : 0
        }
        Item {
            width: parent.width
            height: parent.height - titleBar.height - statusBar.height - sessionBanner.height - otherDocumentTabs.height
            IllustrateWorkspace { id: illustrate; anchors.fill: parent; shell: win; visible: win.workspace === "Illustrate" }
            TypographyWorkspace { id: typography; anchors.fill: parent; shell: win; visible: win.workspace === "Typography" }
            AssetsWorkspace { id: assets; objectName: "assetsWorkspace"; anchors.fill: parent; shell: win; visible: win.workspace === "Assets" }
            ExportWorkspace { id: exportWorkspace; anchors.fill: parent; shell: win; visible: win.workspace === "Export" }
        }
        StatusBar {
            id: statusBar
            width: parent.width
            shell: win
            canvas: win.canvas
            visible: !win.canvasOnly
            height: visible ? implicitHeight : 0
        }
    }

    // ── shortcut sheet ──────────────────────────────────────────────────
    C.Popup {
        id: shortcutSheet
        objectName: "shortcutSheet"
        parent: C.Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(760, win.width - 48)
        height: Math.min(sheet.implicitHeight + padding * 2, win.height - 64)
        padding: Theme.s5
        modal: true; focus: true
        visible: win.shortcutsVisible
        onClosed: win.shortcutsVisible = false
        closePolicy: C.Popup.CloseOnEscape | C.Popup.CloseOnPressOutside
        Shortcut { sequence: "Escape"; context: Qt.ApplicationShortcut; enabled: win.active && shortcutSheet.visible; onActivated: win.shortcutsVisible = false }
        background: Rectangle { color: Theme.panelRaised; border.width: Theme.hairline; border.color: Theme.borderStrong; radius: Theme.rMenu }
        contentItem: Flickable {
            objectName: "shortcutSheetScroll"
            contentWidth: width; contentHeight: sheet.implicitHeight
            clip: true; boundsBehavior: Flickable.StopAtBounds
            C.ScrollBar.vertical: C.ScrollBar {}
            Column {
                id: sheet
                width: parent.width - 12
                spacing: Theme.s1
                Row {
                    width: parent.width
                    spacing: Theme.s2
                    Text { width: parent.width - 210; text: qsTr("Keyboard"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; font.weight: Theme.wHeading; color: Theme.textPrimary; bottomPadding: Theme.s2 }
                    ToolButton { text: qsTr("Customise…"); tip: qsTr("Open the Keyboard Shortcuts editor to change the keys."); showLabel: true; onClicked: { win.shortcutsVisible = false; shortcutsEditorDialog.open() } }
                    ToolButton { text: qsTr("Close"); tip: qsTr("Close the keyboard reference."); showLabel: true; onClicked: win.shortcutsVisible = false }
                }
                Repeater {
                    model: [
                        ["+ / - / Shift+C", qsTr("Add Anchor Point / Delete Anchor Point / Anchor Point (click for a corner, drag for handles)")],
                        ["C / Y", qsTr("Scissors / Magic Wand (Shift adds matches, Alt removes)")],
                        ["Grid arrow keys", qsTr("Up/Down: horizontal dividers or rings; Left/Right: vertical dividers or spokes")],
                        ["Alt+Shift+C / Shift+T", qsTr("Calligraphy / Touch Type")],
                        ["V / A", qsTr("Selection / Direct Selection")], ["P", qsTr("Pen — click anchors, drag curves, Enter finishes, Esc cancels, Backspace removes the last")],
                        ["M / L / \\", qsTr("Rectangle / Ellipse / Line (Shift constrains, Alt from centre)")], ["T", qsTr("Type — click places point text, drag draws an area text frame; Enter = new line, Esc finishes")],
                        ["Alt+Shift+T", qsTr("Switch the selected text between point and area text")],
                        ["Polygon / Star", qsTr("Drag from the centre; Up / Down change the count while dragging; Shift keeps it upright")], ["N", qsTr("Pencil — draw freehand; end near the start to close")],
                        ["H / Z / Space", qsTr("Hand / Zoom / hold Space to pan")], ["Shift+O", qsTr("Artboard tool — drag on the pasteboard")],
                        ["G", qsTr("Gradient — drag across a shape, drag the handles, double-click the line to add a stop")],
                        ["Shift+M", qsTr("Shape Builder — select overlapping shapes, drag across the regions to merge them, Alt to erase")],
                        ["Shift+~ / B / Alt+Shift+K / I", qsTr("Curvature (click points, Alt for a corner) / Paintbrush / Knife (drag cuts, click splits) / Eyedropper (Alt+click paints)")],
                        ["K / Shift+L / U / Shift+E", qsTr("Live Paint / Live Paint Selection / Gradient Mesh / Eraser")],
                        ["Shift+P / Shift+V", qsTr("Perspective Grid / Perspective Selection")],
                        ["Shift+R / Alt+Shift+J / Shift+N", qsTr("Liquify (7 modes) / Join / Shaper")],
                        ["W / Shift+S / Shift+K / J", qsTr("Blend / Symbol Sprayer (7 modes) / Slice / Graph")],
                        ["Shift+D", qsTr("Cycle Drawing Mode — Draw Normal / Draw Behind / Draw Inside")],
                        ["Shift+W", qsTr("Width — drag on a stroke to set its width there; Alt+click removes a point")],
                        ["Q / Alt+Shift+U", qsTr("Lasso — loop around objects to select them / Measure — drag between two points")],
                        ["E", qsTr("Free Transform — handles scale, outside a corner rotates; Ctrl+side handle shears, Ctrl+corner distorts; Perspective and Distort modes in the options bar")],
                        ["Ctrl+J / Alt+Ctrl+J", qsTr("Join two open paths or close one / average the selected anchors")],
                        ["Ctrl + wheel", qsTr("Zoom at pointer")], ["Ctrl+0 / Ctrl+1", qsTr("Fit artboard / actual size")],
                        ["Ctrl+Shift+1–4", qsTr("Illustrate / Typography / Assets / Export workspaces")],
                        ["Shift+click", qsTr("Add to selection")], ["Alt+drag", qsTr("Duplicate while moving")],
                        ["Arrows", qsTr("Nudge 1 px (Shift: 10 px)")], ["Ctrl+G / Shift+Ctrl+G", qsTr("Group / Ungroup")],
                        ["Ctrl+] / Ctrl+[", qsTr("Bring forward / send backward (Shift: to front / back)")], ["Ctrl+D", qsTr("Transform Again — repeat the last move, scale, rotation or shear; copies repeat as copies")],
                        ["X / Shift+X / D", qsTr("Active fill or stroke / swap fill and stroke / default colours")],
                        ["< / > / /", qsTr("Solid colour / gradient / none, for the active fill or stroke")],
                        ["[ / ]", qsTr("Decrease / increase brush or eraser width")],
                        ["Ctrl+F / Ctrl+B / Ctrl+Shift+V", qsTr("Paste vector artwork in front / behind / in place")],
                        ["Ctrl+Alt+Shift+V", qsTr("Paste on All Artboards")],
                        ["Intertwine / Distort / Dim", qsTr("With V selected: click magenta Intertwine zone to weave, Shift+drag to add, Alt+click to remove; drag Free Distort corners or Dimension handles live")],
                        ["Ctrl+K / Ctrl+Alt+E", qsTr("Preferences / Export")],
                        ["F7 / Shift+F6 / Shift+F7 / Shift+F8", qsTr("Layers / Appearance / Align / Transform panels")], ["Ctrl+Y", qsTr("Outline view")], ["Ctrl+Alt+Y", qsTr("Pixel Preview")],
                        ["Ruler drag / dbl-click", qsTr("Pull out a guide / drop one there (drag a guide off the canvas to delete it)")],
                        ["Ctrl+; / Alt+Ctrl+;", qsTr("Show / lock guides")], ["Ctrl+5 / Ctrl+U", qsTr("Guides from selection / Smart Guides")],
                        ["Ctrl+7 / Alt+Ctrl+7", qsTr("Make / release clipping mask — the top object clips the ones below")],
                        ["Shift+Ctrl+7", qsTr("Make opacity mask — the top object's lightness becomes the transparency")],
                        ["F8 / double-click", qsTr("Make a symbol from the selection / edit the selected instance's source")],
                        ["Alt+Shift+F8 / Esc", qsTr("Break the link to a symbol / leave symbol editing (changes apply to every instance)")],
                        ["Tab", qsTr("Canvas only — Tab or Esc brings the bars and panels back")], ["Ctrl+W", qsTr("Close the document")],
                        ["Alt+Ctrl+] / [ / \\", qsTr("Rotate the view 15° clockwise / anticlockwise / straighten it")],
                        ["Shift+Ctrl+. / ,", qsTr("Selected text larger / smaller")], ["Ctrl+/ / Alt+Ctrl+/", qsTr("Add a new fill / stroke to the selection")], ["?", qsTr("This sheet")], ["F1", qsTr("User Guide, opened on the tool in hand")]
                    ]
                    Row {
                        required property var modelData
                        spacing: Theme.s3
                        Text { width: 220; wrapMode: Text.WordWrap; text: modelData[0]; font.family: Theme.monoFamily; font.pixelSize: Theme.fsControl; color: Theme.accent }
                        Text { width: sheet.width - 220 - Theme.s3; wrapMode: Text.WordWrap; text: modelData[1]; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
                    }
                }
            }
        }
    }

    // ── shortcuts ───────────────────────────────────────────────────────
    // Application context keeps shortcuts working in modal Qt Quick popups;
    // the active-window check prevents other windows registering the same key.
    // Single keys only fire when no text field owns the keyboard.
    readonly property bool windowShortcutsEnabled: ownWindowActive && !shortcutSheet.visible && !packageDialog.visible && !recolorArtworkDialog.visible && !shortcutsEditorDialog.visible && !variablesDialog.visible && !transformEachDialog.visible && !assetExportDialog.visible && !(backend.applicationQuitPending && quitReviewSubmitted)
    readonly property bool typing: titleBar.navigationOpen || documentBusy || openDialogCount > 0 || macroDialog.visible || documentFontsDialog.visible || recolorArtworkDialog.visible || solid3DDialog.visible || scriptDialog.visible || shortcutsEditorDialog.visible || variablesDialog.visible || transformEachDialog.visible || assetExportDialog.visible || (keyFocusItem && (keyFocusItem.hasOwnProperty("cursorPosition") || keyFocusItem.objectName === "tabRuler"))
    Shortcut { sequence: "Ctrl+Shift+N"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy; onActivated: win.openTemplateDocument() }
    Shortcut { sequence: "Ctrl+Alt+S"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy; onActivated: win.saveDocumentCopy() }
    Shortcut { sequence: "Ctrl+Shift+K"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy; onActivated: colorSettingsDialog.open() }
    Shortcut { sequence: "Ctrl+Alt+Shift+P"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy; onActivated: win.openPackage() }
    Shortcut { sequence: "Ctrl+F"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy && !win.typing; onActivated: backend.paste("front") }
    Shortcut { sequence: "Ctrl+B"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy && !win.typing; onActivated: backend.paste("back") }
    Shortcut { sequence: "Ctrl+Shift+V"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy && !win.typing; onActivated: backend.paste("place") }
    Shortcut { sequence: "Ctrl+Alt+Shift+V"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy && !win.typing; onActivated: backend.pasteOnAllArtboards() }
    Shortcut { sequence: "Shift+D"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy && !win.typing; onActivated: backend.cycleDrawMode() }
    Shortcut { sequence: "F2"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy && !win.typing; onActivated: backend.cut() }
    Shortcut { sequence: "F3"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy && !win.typing; onActivated: backend.copy() }
    Shortcut { sequence: "F4"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy && !win.typing; onActivated: backend.paste() }
    Shortcut { sequence: "F7"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy; onActivated: win.showShortcutPanel("layers", 1, false) }
    Shortcut { sequence: "Shift+F6"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy; onActivated: win.showShortcutPanel("appearance", 2, false) }
    Shortcut { sequence: "Shift+F7"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy; onActivated: win.showShortcutPanel("align", 1, true) }
    Shortcut { sequence: "Shift+F8"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy; onActivated: win.showShortcutPanel("transform", 2, true) }
    Shortcut { sequence: "Ctrl+Shift+F9"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy; onActivated: win.showShortcutPanel("pathfinder", 0, true) }
    Shortcut { sequence: "Ctrl+N"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.documentBusy); onActivated: scriptDialog.visible ? scriptDialog.request({}) : newDialog.open() }
    Shortcut { sequence: "Ctrl+O"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.documentBusy); onActivated: scriptDialog.visible ? scriptDialog.openFile() : openDialog.open() }
    Shortcut { sequence: "Ctrl+S"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!backend.scriptRunning && !saveDialog.visible && !(backend.applicationQuitPending && quitReviewSubmitted)); onActivated: win.documentAction ? win.savePendingDocument() : scriptDialog.visible ? scriptDialog.save(false) : win.save() }
    Shortcut { sequence: "Shift+Ctrl+S"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.documentBusy); onActivated: scriptDialog.visible ? scriptDialog.save(true) : saveDialog.open() }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+Alt+E"; context: Qt.ApplicationShortcut; onActivated: win.workspace = "Export" }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+Q"; context: Qt.ApplicationShortcut; onActivated: { if (backend.windowManagementEnabled) backend.quitApplication(); else win.close() } }
    Shortcut { sequence: "Ctrl+Z"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.undo() }
    Shortcut { sequence: "Shift+Ctrl+Z"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.redo() }
    Shortcut { sequence: "Ctrl+Y"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.outlineMode = !backend.outlineMode }
    Shortcut { sequence: "Ctrl+Alt+Y"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.pixelPreview = !backend.pixelPreview }
    Shortcut { sequence: "Ctrl+X"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.cut() }
    Shortcut { sequence: "Ctrl+C"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.copy() }
    Shortcut { sequence: "Ctrl+V"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.paste() }
    Shortcut { sequence: "Ctrl+D"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.repeatTransform() }
    Shortcut { sequence: "Ctrl+A"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: { if (backend.tool === "node" && win.canvas.anchorNodeId !== "") win.canvas.selectAllAnchors(); else backend.selectAll() } }
    Shortcut { sequence: "Shift+Ctrl+A"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.clearSelection() }
    Shortcut { sequence: "Ctrl+G"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.groupSelection() }
    Shortcut { sequence: "Shift+Ctrl+G"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.ungroupSelection() }
    Shortcut { sequence: "Shift+Ctrl+]"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.arrange("front") }
    Shortcut { sequence: "Ctrl+]"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.arrange("forward") }
    Shortcut { sequence: "Ctrl+["; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.arrange("backward") }
    Shortcut { sequence: "Shift+Ctrl+["; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.arrange("back") }
    Shortcut { sequence: "Ctrl+2"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.lockSelection() }
    Shortcut { sequence: "Alt+Ctrl+2"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.unlockAll() }
    Shortcut { sequence: "Ctrl+3"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.hideSelection() }
    Shortcut { sequence: "Alt+Ctrl+3"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.showAll() }
    Shortcut { sequence: "Shift+Ctrl+O"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.convertToPath() }
    Shortcut { sequence: "Ctrl+W"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.documentBusy && !titleBar.navigationOpen && win.openDialogCount === 0 && !macroDialog.visible && !documentFontsDialog.visible && !solid3DDialog.visible && !scriptDialog.visible; onActivated: win.closeDocument() }
    Shortcut { sequence: "Shift+Ctrl+."; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.selectionIsText); onActivated: backend.selectionFontSize = backend.selectionFontSize + 2 }
    Shortcut { sequence: "Shift+Ctrl+,"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.selectionIsText); onActivated: backend.selectionFontSize = Math.max(1, backend.selectionFontSize - 2) }
    Shortcut { sequence: "Ctrl+/"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.selectedCount > 0); onActivated: { backend.addFill(); win.rightTab = 2 } }
    Shortcut { sequence: "Alt+Ctrl+/"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.selectedCount > 0); onActivated: { backend.addStroke(); win.rightTab = 2 } }
    Shortcut { sequence: "Alt+Ctrl+]"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: win.canvas.rotateView(15) }
    Shortcut { sequence: "Alt+Ctrl+["; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: win.canvas.rotateView(-15) }
    Shortcut { sequence: "Alt+Ctrl+\\"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: win.canvas.resetRotation() }
    Shortcut { enabled: win.windowShortcutsEnabled && !win.documentBusy; sequence: "Shift+Ctrl+P"; context: Qt.ApplicationShortcut; onActivated: placeDialog.open() }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+K"; context: Qt.ApplicationShortcut; onActivated: preferencesDialog.open() }
    Shortcut { sequence: "Ctrl+J"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.selectionIsPath); onActivated: backend.joinPaths() }
    Shortcut { sequence: "Alt+Ctrl+J"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && win.canvas && win.canvas.selectedAnchors > 1); onActivated: win.canvas.averageAnchors("both") }
    Shortcut { enabled: win.windowShortcutsEnabled; sequences: ["Ctrl++", "Ctrl+="]; context: Qt.ApplicationShortcut; onActivated: win.canvas.zoomIn() }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+-"; context: Qt.ApplicationShortcut; onActivated: win.canvas.zoomOut() }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+0"; context: Qt.ApplicationShortcut; onActivated: win.canvas.fitArtboard(-1) }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Alt+Ctrl+0"; context: Qt.ApplicationShortcut; onActivated: win.canvas.fitAll() }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+1"; context: Qt.ApplicationShortcut; onActivated: win.canvas.zoom100() }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+R"; context: Qt.ApplicationShortcut; onActivated: win.rulersVisible = !win.rulersVisible }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+'"; context: Qt.ApplicationShortcut; onActivated: backend.showGrid = !backend.showGrid }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Shift+Ctrl+'"; context: Qt.ApplicationShortcut; onActivated: backend.snapToGrid = !backend.snapToGrid }
    Shortcut { sequence: "Ctrl+;"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.guidesVisible = !backend.guidesVisible }
    Shortcut { sequence: "Alt+Ctrl+;"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.guidesLocked = !backend.guidesLocked }
    Shortcut { sequence: "Ctrl+5"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.selectedCount > 0); onActivated: backend.guidesFromSelection() }
    Shortcut { sequence: "Ctrl+U"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing); onActivated: backend.smartGuides = !backend.smartGuides }
    Shortcut { sequence: "Ctrl+7"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.canMakeClip); onActivated: backend.makeClippingMask() }
    Shortcut { sequence: "Alt+Ctrl+7"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.selectionClipped); onActivated: backend.releaseClippingMask() }
    Shortcut { sequence: "Shift+Ctrl+7"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.canMakeClip); onActivated: backend.makeOpacityMask() }
    Shortcut { sequence: "Alt+Shift+Ctrl+7"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.selectionMasked); onActivated: backend.releaseOpacityMask() }
    Shortcut { sequence: "F8"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.selectedCount > 0); onActivated: backend.makeSymbol() }
    Shortcut { sequence: "Alt+Shift+F8"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && backend.selectionIsSymbol); onActivated: backend.breakSymbolLink() }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+Shift+1"; context: Qt.ApplicationShortcut; onActivated: win.workspace = "Illustrate" }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+Shift+2"; context: Qt.ApplicationShortcut; onActivated: win.workspace = "Typography" }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+Shift+3"; context: Qt.ApplicationShortcut; onActivated: win.workspace = "Assets" }
    Shortcut { enabled: win.windowShortcutsEnabled; sequence: "Ctrl+Shift+4"; context: Qt.ApplicationShortcut; onActivated: win.workspace = "Export" }
    Shortcut { context: Qt.ApplicationShortcut; sequences: ["Ctrl+Tab", "Ctrl+F6"]; enabled: win.windowShortcutsEnabled && (!win.documentBusy); onActivated: win.cycleDocument(1) }
    Shortcut { context: Qt.ApplicationShortcut; sequences: ["Ctrl+Shift+Tab", "Ctrl+Shift+F6"]; enabled: win.windowShortcutsEnabled && (!win.documentBusy); onActivated: win.cycleDocument(-1) }
    // Tab enters Canvas Only from the Illustrate canvas; once it is on, Tab and
    // Esc leave it from any workspace, wherever the keyboard is. Esc first
    // serves a path being drawn, a drag or an isolated edit.
    Shortcut { sequence: "Tab"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.typing && (win.canvasOnly || (win.workspace === "Illustrate" && win.activeFocusItem === win.canvas)); onActivated: win.toggleCanvasOnly() }
    Shortcut { sequence: "Escape"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && !win.typing && win.canvasOnly && !(win.canvas && (win.canvas.penActive || win.canvas.interacting)) && backend.editingSymbol === "" && backend.editingPattern === "" && backend.editingClip === "" && backend.isolatedGroup === ""; onActivated: win.canvasOnly = false }
    Shortcut { sequence: "Alt+Shift+T"; context: Qt.ApplicationShortcut; enabled: win.windowShortcutsEnabled && (!win.typing && (win.workspace === "Illustrate" || win.workspace === "Typography") && backend.selectionIsText); onActivated: backend.setSelectionTextKind(backend.selectionTextKind === "area" ? "point" : "area") }
    Repeater {
        model: ToolShortcuts.bindings
        Item {
            id: toolShortcut
            required property var modelData
            Shortcut {
                // Qt can report the US tilde key as Shift+` or Shift+~.
                readonly property string effectiveSeq: {
                    const _ = backend.customShortcuts
                    return backend.shortcutFor("tool." + toolShortcut.modelData.tool, toolShortcut.modelData.sequence)
                }
                sequences: effectiveSeq === "None" ? [] : effectiveSeq === "Shift+~" ? ["Shift+~", "Shift+`"] : [effectiveSeq]
                context: Qt.ApplicationShortcut
                enabled: win.windowShortcutsEnabled && !win.typing && (win.workspace === "Illustrate" || win.workspace === "Typography")
                onActivated: backend.tool = toolShortcut.modelData.tool
                // One key press can match two spellings of the same key (Shift+~ and Shift+`).
                onActivatedAmbiguously: backend.tool = toolShortcut.modelData.tool
            }
        }
    }
    Repeater {
        model: [
                ["X", () => win.togglePaintTarget()],
                ["/", () => backend.setPaintNone(win.activePaintTarget, true)],
                ["<", () => backend.setPaintKind(win.activePaintTarget, "color")],
                [">", () => backend.setPaintKind(win.activePaintTarget, "linear")],
                ["[", () => win.resizeActiveBrush(-1)], ["]", () => win.resizeActiveBrush(1)],
                ["Shift+X", () => backend.swapFillStroke()], ["D", () => backend.resetColors()],
                ["?", () => win.shortcutsVisible = !win.shortcutsVisible]]
        Item {
            id: holder
            required property var modelData
            Shortcut {
                sequence: holder.modelData[0]
                context: Qt.ApplicationShortcut
                enabled: win.windowShortcutsEnabled && !win.typing && (win.workspace === "Illustrate" || win.workspace === "Typography")
                onActivated: holder.modelData[1]()
            }
        }
    }

    // The floating panels stack from here so none hides another.
    readonly property real floatingPanelTop: Theme.hTitleBar + Theme.hContextBar + Theme.s3
    // Floating Glyphs panel (accessible from Type > Glyphs… in any workspace)
    Rectangle {
        id: floatingGlyphsPanel
        objectName: "floatingGlyphsPanel"
        visible: backend.showGlyphsPanel
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.rightMargin: Theme.s3
        anchors.topMargin: win.floatingPanelTop
        width: 300
        height: 360
        radius: Theme.rPanel
        color: Theme.panelBg
        border.width: Theme.hairline
        border.color: Theme.border
        z: 40
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onWheel: wheel => wheel.accepted = true }
        Column {
            anchors.fill: parent
            spacing: 0
            Rectangle {
                width: parent.width; height: 28
                color: Theme.panelRaised
                Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
                Row {
                    anchors.fill: parent
                    anchors.leftMargin: Theme.s2; anchors.rightMargin: Theme.s1
                    Text {
                        width: parent.width - 24
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("Glyphs")
                        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Font.DemiBold
                        color: Theme.textPrimary
                    }
                    IconButton {
                        objectName: "floatingGlyphsClose"
                        anchors.verticalCenter: parent.verticalCenter
                        implicitWidth: 20; implicitHeight: 20
                        iconName: "x"; text: qsTr("Close Glyphs")
                        tip: qsTr("Close the floating Glyphs panel.")
                        onClicked: backend.showGlyphsPanel = false
                    }
                }
            }
            GlyphsPanel {
                width: parent.width
                height: parent.height - 28
                onInsertCallback: g => {
                    if (!win.textEditor || !win.textEditor.insertGlyph(g))
                        backend.insertGlyphAt(g)
                }
            }
        }
    }

    // Floating Colour Guide panel (View > Colour Guide)
    Rectangle {
        id: floatingColorGuidePanel
        objectName: "floatingColorGuidePanel"
        visible: backend.showColorGuide
        anchors.right: parent.right
        anchors.top: parent.top
        // Under the Glyphs panel when it is showing and there is room, else beside it.
        readonly property bool hasAbove: floatingGlyphsPanel.visible
        readonly property bool fitsBelow: hasAbove && floatingGlyphsPanel.y + floatingGlyphsPanel.height + Theme.s2 + height <= parent.height - Theme.s3
        anchors.rightMargin: hasAbove && !fitsBelow ? Theme.s3 + floatingGlyphsPanel.width + Theme.s2 : Theme.s3
        anchors.topMargin: fitsBelow ? floatingGlyphsPanel.y + floatingGlyphsPanel.height + Theme.s2 : win.floatingPanelTop
        width: 280
        height: 310
        radius: Theme.rPanel
        color: Theme.panelBg
        border.width: Theme.hairline
        border.color: Theme.border
        z: 41
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onWheel: wheel => wheel.accepted = true }
        Column {
            anchors.fill: parent
            Rectangle {
                width: parent.width
                height: 28
                color: Theme.panelRaised
                radius: Theme.rPanel
                Row {
                    anchors.fill: parent
                    anchors.leftMargin: Theme.s2
                    anchors.rightMargin: Theme.s1
                    Text {
                        width: parent.width - 24
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("Colour Guide")
                        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Font.DemiBold
                        color: Theme.textPrimary
                    }
                    IconButton {
                        objectName: "floatingColorGuideClose"
                        anchors.verticalCenter: parent.verticalCenter
                        implicitWidth: 20; implicitHeight: 20
                        iconName: "x"; text: qsTr("Close Colour Guide")
                        tip: qsTr("Close the floating Colour Guide panel.")
                        onClicked: backend.showColorGuide = false
                    }
                }
            }
            ColorGuidePanel {
                width: parent.width
                height: parent.height - 28
            }
        }
    }

    // Floating Separations Preview panel (View > Separations Preview)
    Rectangle {
        id: floatingSeparationsPanel
        objectName: "floatingSeparationsPanel"
        visible: backend.showSeparationsPreview
        anchors.right: parent.right
        anchors.top: parent.top
        // Under the last floating panel showing when there is room, else in the next column.
        readonly property Item above: floatingColorGuidePanel.visible ? floatingColorGuidePanel : floatingGlyphsPanel.visible ? floatingGlyphsPanel : null
        readonly property bool fitsBelow: above !== null && above.y + above.height + Theme.s2 + height <= parent.height - Theme.s3
        readonly property real columnLeft: above === null ? parent.width : floatingGlyphsPanel.visible ? Math.min(above.x, floatingGlyphsPanel.x) : above.x
        anchors.rightMargin: above === null ? Theme.s3 : fitsBelow ? parent.width - above.x - above.width : parent.width - columnLeft + Theme.s2
        anchors.topMargin: fitsBelow ? above.y + above.height + Theme.s2 : win.floatingPanelTop
        width: 280
        height: 325
        radius: Theme.rPanel
        color: Theme.panelBg
        border.width: Theme.hairline
        border.color: Theme.border
        z: 42
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onWheel: wheel => wheel.accepted = true }
        Column {
            anchors.fill: parent
            Rectangle {
                width: parent.width
                height: 28
                color: Theme.panelRaised
                radius: Theme.rPanel
                Row {
                    anchors.fill: parent
                    anchors.leftMargin: Theme.s2
                    anchors.rightMargin: Theme.s1
                    Text {
                        width: parent.width - 24
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("Separations Preview")
                        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Font.DemiBold
                        color: Theme.textPrimary
                    }
                    IconButton {
                        objectName: "floatingSeparationsClose"
                        anchors.verticalCenter: parent.verticalCenter
                        implicitWidth: 20; implicitHeight: 20
                        iconName: "x"; text: qsTr("Close Separations Preview")
                        tip: qsTr("Close the Separations Preview panel and restore full-colour view.")
                        onClicked: backend.showSeparationsPreview = false
                    }
                }
            }
            SeparationsPanel {
                width: parent.width
                height: parent.height - 28
            }
        }
    }
    // ── right-click menu for text boxes and number fields ───────────────
    TextMenu { id: textMenu; objectName: "textMenu" }
    function showTextMenu(item, x, y) { textMenu.show(item, x, y) }
}
