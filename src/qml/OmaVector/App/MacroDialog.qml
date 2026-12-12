pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

C.Popup {
    id: root
    objectName: "macroDialog"
    anchors.centerIn: parent
    width: Math.min(650, parent.width - 48); height: Math.min(540, parent.height - 48)
    modal: true; focus: true; padding: Theme.s4
    property var recorder: backend.macros
    property string message: ""
    property bool quitting: false
    property alias draftName: macroName.text
    signal draftChanged()
    signal quitReady()
    signal finishEditsRequested()
    signal reviewSource(string source, string name)
    function requestQuit() { recorder.stop(); if (!recorder.dirty) { Qt.callLater(quitReady); return } quitting = true; open() }
    onClosed: { if (quitting && recorder.dirty) backend.cancelApplicationQuit(); quitting = false }
    background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }
    contentItem: Column {
        spacing: Theme.s3
        Text { id: heading; text: qsTr("Record a Macro"); color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; font.weight: Theme.wHeading }
        Text {
            id: intro
            width: parent.width; wrapMode: Text.WordWrap; color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
            text: qsTr("Select your starting objects, then Record and edit on the canvas. Stop to save the actions in your script library. Replay uses the same number of selected objects and creates one undo step.")
        }
        Text {
            id: coverage
            width: parent.width; wrapMode: Text.WordWrap; color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
            text: qsTr("Records drawing, transforms, appearance, whole-object text formatting, grouping and path commands. Changing documents, Undo, or unsupported edits stops recording and keeps earlier steps.")
        }
        Row {
            id: recordingControls
            spacing: Theme.s2
            ToolButton { tip: qsTr("Start recording your edits as commands."); objectName: "macroRecord"; text: qsTr("Record"); enabled: !root.recorder.dirty && !backend.scriptRunning; onClicked: { root.finishEditsRequested(); if (root.recorder.start()) { root.message = ""; root.close() } } }
            ToolButton { tip: qsTr("Stop recording and review the script."); objectName: "macroStop"; text: qsTr("Stop"); enabled: root.recorder.recording; onClicked: { root.finishEditsRequested(); root.recorder.stop() } }
            Text { anchors.verticalCenter: parent.verticalCenter; text: root.recorder.recording ? qsTr("Recording · %1 steps").arg(root.recorder.count) : qsTr("%1 steps · %2 starting objects").arg(root.recorder.count).arg(root.recorder.inputCount); color: root.recorder.recording ? Theme.warning : Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl }
        }
        Rectangle {
            width: parent.width; height: Math.max(60, root.availableHeight - heading.height - intro.height - coverage.height - recordingControls.height - macroName.height - feedback.height - footer.height - parent.spacing * 7)
            color: Theme.panelBg; border.color: Theme.border; radius: Theme.rControl
            ListView {
                id: steps; objectName: "macroSteps"; anchors.fill: parent; anchors.margins: Theme.s2; clip: true
                model: root.recorder.steps
                C.ScrollBar.vertical: C.ScrollBar {}
                delegate: Text {
                    required property var modelData; required property int index
                    width: steps.width; height: Theme.hRow; elide: Text.ElideRight; textFormat: Text.PlainText
                    text: (index + 1) + ". " + modelData.label
                    color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                }
                Text { visible: steps.count === 0; anchors.centerIn: parent; text: qsTr("Your recorded actions appear here"); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl }
            }
        }
        C.TextField {
            hoverEnabled: true; Tooltip { visible: parent.hovered && !parent.activeFocus; detail: qsTr("Name the macro is saved under in the script library.") }
            id: macroName; objectName: "macroName"; onTextChanged: root.draftChanged(); width: parent.width; height: Theme.hControl; maximumLength: 100
            placeholderText: qsTr("Macro name"); selectByMouse: true
            color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
            background: Rectangle { color: Theme.controlBg; border.color: Theme.border; radius: Theme.rControl }
            Accessible.name: qsTr("Macro name")
        }
        Text {
            id: feedback; objectName: "macroFeedback"
            width: parent.width; height: Theme.hRow * 2; wrapMode: Text.WordWrap; textFormat: Text.PlainText
            text: (root.quitting ? qsTr("Save or discard this recording before quitting.") + "\n" : "") + (root.recorder.error || root.message)
            color: root.quitting || root.recorder.error ? Theme.warning : Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
        }
        Row {
            id: footer
            spacing: Theme.s2
            ToolButton { tip: qsTr("Save the recorded macro as a script in the library.");
                objectName: "macroSave"; text: root.quitting ? qsTr("Save and quit") : qsTr("Save to library")
                enabled: !root.recorder.recording && root.recorder.count > 0 && macroName.text.trim() !== ""
                onClicked: {
                    const r = root.recorder.save(macroName.text)
                    root.message = r.ok ? qsTr("Saved. Run it from Window › Run Script or the script library.") : r.error
                    if (r.ok && root.quitting) { root.close(); root.quitReady() }
                }
            }
            ToolButton { tip: qsTr("Open the recorded commands in the script editor."); objectName: "macroReview"; text: qsTr("Review code"); enabled: !root.recorder.recording && root.recorder.count > 0 && !root.quitting; onClicked: { root.reviewSource(root.recorder.source, macroName.text || qsTr("Recorded macro")); root.close() } }
            ToolButton { tip: qsTr("Throw the recording away."); objectName: "macroDiscard"; text: root.quitting ? qsTr("Discard and quit") : qsTr("Discard"); enabled: root.recorder.dirty; onClicked: { root.recorder.discard(); root.message = ""; if (root.quitting) { root.close(); root.quitReady() } } }
            ToolButton { tip: qsTr("Close and keep the recording for later."); objectName: "macroClose"; text: root.quitting ? qsTr("Keep editing") : qsTr("Close"); onClicked: root.close() }
        }
    }
}
