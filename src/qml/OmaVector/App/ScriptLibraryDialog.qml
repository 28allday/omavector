pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

C.Popup {
    id: root
    objectName: "scriptDialog"
    modal: true; focus: true
    anchors.centerIn: parent
    width: Math.min(1040, parent.width - Theme.s5 * 2)
    height: Math.min(640, parent.height - Theme.s5 * 2)
    padding: Theme.s4
    property var library: backend.scriptLibrary
    property string selectedId: ""
    property string savedName: ""
    property string savedSource: ""
    property var lastResult: null
    property string resultName: ""
    property string message: ""
    property bool messageError: false
    property var pending: null
    signal quitReady()
    signal draftChanged()
    function checkpointDraft() {
        return dirty ? {version: 1, id: selectedId, name: scriptName.text, source: scriptSource.text,
                        savedName: savedName, savedSource: savedSource, cursor: scriptSource.cursorPosition} : ({})
    }
    function restoreDraft(state) {
        if (!state || Object.keys(state).length === 0) return true
        if (state.version !== 1 || typeof state.name !== "string" || typeof state.source !== "string"
            || typeof state.savedName !== "string" || typeof state.savedSource !== "string" || state.name.length > 100) return false
        selectedId = typeof state.id === "string" ? state.id : ""
        scriptName.text = state.name; scriptSource.text = state.source
        savedName = state.savedName; savedSource = state.savedSource
        scriptSource.cursorPosition = Math.max(0, Math.min(scriptSource.length, Number(state.cursor) || 0))
        pending = null; lastResult = null; messageError = false
        message = qsTr("Unsaved script restored. Review it before running or saving.")
        return true
    }
    readonly property bool example: selectedId.startsWith("example:")
    readonly property bool dirty: scriptName.text !== savedName || scriptSource.text !== savedSource
    onDirtyChanged: draftChanged()
    readonly property var matches: library.entries.filter(s => (s.name + " " + (s.description || "")).toLowerCase().indexOf(search.text.toLowerCase()) >= 0)
    function report(r, success) { messageError = !r.ok; message = r.ok ? success : r.error; return r.ok }
    function load(id, imported) {
        const item = imported || library.entries.find(s => s.id === id)
        if (id && !item) { report({ok: false, error: qsTr("This script is no longer available.")}, ""); return false }
        selectedId = id; scriptName.text = item ? item.name : ""; scriptSource.text = item ? item.source : ""
        savedName = imported ? "" : scriptName.text; savedSource = imported ? "" : scriptSource.text
        lastResult = null; message = ""; return true
    }
    function request(action) { if (dirty) pending = action; else perform(action) }
    function perform(action) {
        pending = null
        if (action.quit) { load(""); root.close(); quitReady(); return }
        if (!load(action.id || "", action.imported)) return
        if (action.run) { resultName = scriptName.text; lastResult = backend.runSavedScript(action.id) }
    }
    function save(copy) {
        let name = scriptName.text
        if (copy && !example && name === savedName) name += qsTr(" copy")
        const r = library.save(copy || example ? "" : selectedId, name, scriptSource.text)
        if (!report(r, qsTr("Saved to your script library."))) return false
        selectedId = r.id; scriptName.text = name.trim(); savedName = scriptName.text; savedSource = scriptSource.text
        return true
    }
    function runEditor() {
        resultName = scriptName.text.trim() || qsTr("Untitled script")
        lastResult = backend.runScript(scriptSource.text, resultName)
    }
    function runSaved(id) { root.open(); request({id: id, run: true}) }
    function openFile() { importFile.open() }
    function requestQuit() { root.open(); pending = {quit: true} }
    onOpened: library.refresh()
    onClosed: if (pending && pending.quit) { backend.cancelApplicationQuit(); pending = null }
    Component.onCompleted: load("example:selection-report")
    background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; border.width: Theme.hairline; radius: Theme.rMenu }
    SystemFileDialog {
        id: importFile
        title: qsTr("Load script for editing")
        nameFilters: [qsTr("JavaScript (*.js)"), qsTr("All files (*)")]
        onAccepted: { const r = root.library.readFile(selectedFile); if (r.ok) root.request({imported: r}); else root.report(r, "") }
    }
    contentItem: Column {
        spacing: Theme.s2
        Text { text: qsTr("Script Library"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; font.weight: Theme.wHeading; color: Theme.textPrimary }
        Text { text: qsTr("Keep reusable scripts here. Run applies the editor's code to the current document in one undo step."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
        Row {
            width: parent.width; height: root.availableHeight - 112 - (root.pending ? 76 : 0); spacing: Theme.s3
            Column {
                id: browser
                width: 230; height: parent.height; spacing: Theme.s2
                SearchField { tip: qsTr("Filter the script list by name."); id: search; objectName: "scriptSearch"; width: parent.width; placeholder: qsTr("Find scripts…") }
                Rectangle {
                    width: parent.width; height: parent.height - search.height - actions.height - Theme.s2 * 2
                    color: Theme.panelBg; border.color: Theme.border; radius: Theme.rControl
                    ListView {
                        id: scriptList; objectName: "scriptList"
                        anchors.fill: parent; anchors.margins: Theme.s1; clip: true
                        model: root.matches
                        C.ScrollBar.vertical: C.ScrollBar {}
                        delegate: C.ItemDelegate {
                            id: entry
                            required property var modelData
                            objectName: "scriptEntry-" + modelData.id
                            width: scriptList.width; height: Theme.hRow * 2
                            highlighted: root.selectedId === modelData.id
                            onClicked: root.request({id: modelData.id})
                            background: Rectangle { color: entry.highlighted ? Theme.controlBg : entry.hovered ? Theme.panelRaised : "transparent"; radius: Theme.rControl }
                            contentItem: Column {
                                Text { width: parent.width; text: entry.modelData.name; textFormat: Text.PlainText; elide: Text.ElideRight; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                                Text { text: entry.modelData.builtin ? qsTr("Example") : qsTr("Saved script"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                            }
                            Accessible.name: modelData.name
                        }
                        Text { anchors.centerIn: parent; visible: scriptList.count === 0; text: qsTr("No matching scripts"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textMuted }
                    }
                }
                Row {
                    id: actions; spacing: Theme.s1
                    ToolButton { tip: qsTr("Start a new script in the editor."); objectName: "scriptNew"; text: qsTr("New"); onClicked: root.request({}) }
                    ToolButton { tip: qsTr("Load a script file from disk into the library."); objectName: "scriptImport"; text: qsTr("Load file…"); onClicked: importFile.open() }
                    ToolButton { tip: qsTr("Rescan the script folders."); text: qsTr("Refresh"); onClicked: root.library.refresh() }
                }
            }
            Column {
                width: parent.width - browser.width - Theme.s3; height: parent.height; spacing: Theme.s2
                C.TextField {
                    hoverEnabled: true; Tooltip { visible: parent.hovered && !parent.activeFocus; detail: qsTr("Name the script is saved under.") }
                    id: scriptName; objectName: "scriptName"; onTextChanged: root.draftChanged(); width: parent.width; height: Theme.hControl
                    placeholderText: qsTr("Script name"); selectByMouse: true; maximumLength: 100
                    color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                    background: Rectangle { color: Theme.controlBg; border.color: scriptName.activeFocus ? Theme.accent : Theme.border; radius: Theme.rControl }
                    Accessible.name: qsTr("Script name")
                }
                Text { id: state; text: root.dirty ? qsTr("Unsaved edits") : root.example ? qsTr("Example · save a copy to customise") : root.selectedId ? qsTr("Saved in your library") : qsTr("New script"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: root.dirty ? Theme.warning : Theme.textMuted }
                Rectangle {
                    width: parent.width; height: parent.height - scriptName.height - state.height - output.height - Theme.s2 * 3
                    color: Theme.controlBg; border.color: scriptSource.activeFocus ? Theme.accent : Theme.border; radius: Theme.rControl
                    Flickable {
                        id: editor; anchors.fill: parent; anchors.margins: Theme.s2; clip: true
                        contentWidth: Math.max(width, scriptSource.contentWidth); contentHeight: Math.max(height, scriptSource.contentHeight)
                        C.ScrollBar.vertical: C.ScrollBar {}
                        C.ScrollBar.horizontal: C.ScrollBar {}
                        TextEdit {
                            id: scriptSource; objectName: "scriptSource"; onTextChanged: root.draftChanged(); width: Math.max(editor.width, contentWidth)
                            font.family: "monospace"; font.pixelSize: Theme.fsControl
                            color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                            textFormat: TextEdit.PlainText; selectByMouse: true; wrapMode: TextEdit.NoWrap
                            Accessible.name: qsTr("JavaScript source")
                            Keys.onPressed: event => {
                                if (event.key === Qt.Key_Tab) { insert(cursorPosition, "  "); event.accepted = true }
                                else if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter) && event.modifiers & Qt.ControlModifier) { root.runEditor(); event.accepted = true }
                            }
                            onCursorRectangleChanged: {
                                if (cursorRectangle.y < editor.contentY) editor.contentY = cursorRectangle.y
                                else if (cursorRectangle.y + cursorRectangle.height > editor.contentY + editor.height) editor.contentY = cursorRectangle.y + cursorRectangle.height - editor.height
                            }
                        }
                    }
                }
                Rectangle {
                    id: output; width: parent.width; height: 100; color: Theme.panelBg; border.color: Theme.border; radius: Theme.rControl
                    Flickable {
                        anchors.fill: parent; anchors.margins: Theme.s2; clip: true; contentHeight: resultText.height
                        C.ScrollBar.vertical: C.ScrollBar {}
                        TextEdit {
                            id: resultText; objectName: "scriptOutput"; width: parent.width; readOnly: true; selectByMouse: true; wrapMode: TextEdit.WrapAnywhere; textFormat: TextEdit.PlainText
                            font.family: "monospace"; font.pixelSize: Theme.fsLabel
                            color: !root.lastResult || root.lastResult.ok ? Theme.textSecondary : Theme.danger
                            text: {
                                const r = root.lastResult
                                if (!r) return qsTr("Output appears here. Ctrl+Enter runs the editor.")
                                const lines = [root.resultName || qsTr("Script result")]
                                if (r.output && r.output.length) lines.push(r.output.join("\n"))
                                if (!r.ok) { lines.push(qsTr("Line %1: %2").arg(r.line || 0).arg(r.error)); lines.push(qsTr("Changes made before the error can be undone.")) }
                                else if (r.value) lines.push(r.value)
                                else if (!r.output || !r.output.length) lines.push(qsTr("Ran (no output)"))
                                return lines.join("\n")
                            }
                        }
                    }
                }
            }
        }
        Column {
            visible: root.pending !== null; width: parent.width; height: visible ? 68 : 0; spacing: Theme.s1
            Text { text: root.pending && root.pending.quit ? qsTr("Save your script edits before quitting?") : qsTr("Save your edits before switching scripts?"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.warning }
            Row {
                spacing: Theme.s2
                ToolButton { tip: qsTr("Save the edited script and carry on."); objectName: "scriptSaveContinue"; text: qsTr("Save and continue"); onClicked: { const action = root.pending; if (root.save(false)) root.perform(action) } }
                ToolButton { tip: qsTr("Throw away the edits."); objectName: "scriptDiscard"; text: qsTr("Discard edits"); onClicked: root.perform(root.pending) }
                ToolButton { tip: qsTr("Go back to the editor."); objectName: "scriptKeepEditing"; text: qsTr("Keep editing"); onClicked: { if (root.pending && root.pending.quit) backend.cancelApplicationQuit(); root.pending = null } }
            }
        }
        Text { width: parent.width; height: Theme.hRow; text: root.library.error || root.message; textFormat: Text.PlainText; elide: Text.ElideRight; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: root.library.error || root.messageError ? Theme.danger : Theme.textSecondary }
        Row {
            width: parent.width; spacing: Theme.s2
            ToolButton { tip: qsTr("Put the deleted script back."); objectName: "scriptRestore"; text: qsTr("Undo Delete"); enabled: root.library.canRestore && !root.dirty; onClicked: { const r = root.library.restoreDeleted(); if (root.report(r, qsTr("Restored script."))) root.load(r.id) } }
            Item { width: Math.max(0, parent.width - 610); height: 1 }
            ToolButton { tip: qsTr("Delete this script from the library (undo is offered afterwards)."); objectName: "scriptDelete"; text: qsTr("Delete"); enabled: root.selectedId !== "" && !root.example && !root.dirty && !root.pending; onClicked: { if (root.report(root.library.remove(root.selectedId), qsTr("Deleted. Undo Delete restores the script."))) { root.load(""); root.message = qsTr("Deleted. Undo Delete restores the script.") } } }
            ToolButton { tip: qsTr("Save the script under a new name."); objectName: "scriptSaveCopy"; text: qsTr("Save copy"); enabled: scriptSource.text.trim() !== "" && !root.pending; onClicked: root.save(true) }
            ToolButton { tip: qsTr("Save the script to the library."); objectName: "scriptSave"; text: root.example ? qsTr("Save example") : qsTr("Save"); enabled: scriptSource.text.trim() !== "" && !root.pending; onClicked: root.save(false) }
            ToolButton { tip: qsTr("Run the script on the current document; it can be undone as one step."); objectName: "scriptRun"; text: qsTr("Run"); enabled: scriptSource.text.trim() !== "" && !root.pending; onClicked: root.runEditor() }
            ToolButton { tip: qsTr("Close the library."); objectName: "scriptClose"; text: qsTr("Close"); onClicked: root.close() }
        }
    }
}
