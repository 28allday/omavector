pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import QtQuick.Controls.Basic as C
import OmaVector.Ui

C.Popup {
    id: root
    property var shell
    property string errorText: ""
    property bool confirmReload: false
    property string reloadVersion: ""
    readonly property var disk: backend.externalDocument
    readonly property bool busy: backend.nativeRunning || backend.scriptRunning || backend.exportRunning
    readonly property bool isolated: backend.editingSymbol !== "" || backend.editingPattern !== "" || backend.editingClip !== ""
    modal: true; focus: true; anchors.centerIn: parent
    width: Math.min(850, parent.width - 48); height: Math.min(620, parent.height - 48)
    padding: Theme.s4
    onOpened: { errorText = ""; confirmReload = false; backend.checkExternalFilesAsync() }
    background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }
    Connections {
        target: backend
        function onFileActionFinished(operation, success, cancelled) { if (operation === "compare" && success) root.close() }
        function onError(message) { if (root.visible) root.errorText = message }
        function onActiveDocumentChanged() { root.confirmReload = false; root.errorText = "" }
    }
    SystemFileDialog {
        id: replacement
        property string resourcePath: ""
        property string documentId: ""
        title: qsTr("Relink image — choose replacement")
        nameFilters: [qsTr("Images (*.png *.jpg *.jpeg *.webp *.gif *.bmp *.tif *.tiff *.svg)"), qsTr("All files (*)")]
        onAccepted: {
            if (documentId !== backend.activeDocumentId) { root.errorText = qsTr("The active document changed. Choose the resource again."); return }
            backend.startFileAction("relink", resourcePath, "", selectedFile)
        }
        onFailed: message => root.errorText = message
    }
    SystemFileDialog {
        id: unembedSave
        property string nodeId: ""
        // Proposes "<name>.<format>" for the image about to be written out.
        function choose(image) {
            const suffix = String(image.ext || image.format || "png").toLowerCase()
            const base = String(image.name || image.id || "").replace(/[\/\\\u0000-\u001f]/g, "-").replace(/\.(png|jpe?g|webp|svg|gif)$/i, "")
            nodeId = image.id
            defaultSuffix = suffix
            currentName = (base || qsTr("image")) + "." + suffix
            open()
        }
        fileMode: SystemFileDialog.SaveFile
        overwritePrompt: root.shell ? root.shell.overwriteDialog : null
        title: qsTr("Unembed image — save linked copy")
        nameFilters: [qsTr("Images (*.png *.jpg *.jpeg *.webp *.svg *.gif)"), qsTr("All files (*)")]
        onAccepted: {
            if (nodeId) backend.unembedImage(nodeId, selectedFile)
        }
        onFailed: message => root.errorText = message
    }
    contentItem: ColumnLayout {
        id: content
        spacing: Theme.s2
        Text { text: qsTr("Files & linked resources"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; color: Theme.textPrimary }
        ComboField { tip: qsTr("Which open document’s files to show.");
            objectName: "filesDocument"
            Layout.fillWidth: true; caption: qsTr("Document")
            model: backend.documents.map(d => d.title + (d.dirty ? "*" : "") + (d.external ? qsTr(" · changed on disk") : ""))
            currentIndex: backend.documents.findIndex(d => d.id === backend.activeDocumentId)
            enabled: !root.busy && !replacement.visible
            onActivated: index => { root.shell.finishDocumentEdits(); backend.activateDocument(backend.documents[index].id); backend.checkExternalFilesAsync() }
        }
        Text { Layout.fillWidth: true; text: root.disk.path || qsTr("This document has no file on disk."); textFormat: Text.PlainText; elide: Text.ElideMiddle; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        Text {
            objectName: "filesDiskStatus"
            Layout.fillWidth: true; wrapMode: Text.WordWrap
            text: root.disk.status === "changed" ? qsTr("The SVG changed outside OmaVector. Local artwork has been kept.") : root.disk.status === "missing" ? qsTr("The SVG was moved or deleted. Local artwork is still available.") : root.disk.status === "unreadable" ? qsTr("The SVG cannot currently be read.") : qsTr("No unreviewed changes to the SVG on disk.")
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: root.disk.status === "unchanged" ? Theme.textSecondary : Theme.warning
        }
        Text {
            Layout.fillWidth: true; wrapMode: Text.WordWrap; visible: !!root.disk.path
            text: qsTr("Compare opens a separate disk copy in a new tab. Keep local lets the next save replace the reviewed disk version.")
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
        }
        Row {
            spacing: Theme.s2
            ToolButton { tip: qsTr("Show the disk copy beside the open one before deciding."); objectName: "filesCompare"; text: qsTr("Compare disk copy"); showLabel: true; enabled: !root.busy && !!root.disk.path && root.disk.status !== "missing" && root.disk.status !== "unreadable"; onClicked: { backend.startFileAction("compare", backend.activeDocumentId, root.disk.version) } }
            ToolButton { tip: qsTr("Keep the open version and stop warning about the disk copy."); objectName: "filesKeepLocal"; text: qsTr("Keep local"); showLabel: true; enabled: !root.busy && !!root.disk.path && root.disk.status !== "unchanged" && root.disk.status !== "unreadable"; onClicked: backend.startFileAction("keep", backend.activeDocumentId, root.disk.version) }
            ToolButton { tip: qsTr("Replace the open document with the file on disk."); objectName: "filesReload"; text: qsTr("Reload from disk…"); showLabel: true; enabled: !root.busy && !!root.disk.path && root.disk.status !== "missing" && root.disk.status !== "unreadable"; onClicked: { root.reloadVersion = root.disk.version; root.confirmReload = true } }
        }
        Row {
            visible: root.confirmReload; spacing: Theme.s2
            Text { width: content.width - 255; wrapMode: Text.WordWrap; text: qsTr("Reload replaces this tab’s artwork and clears its undo history, including any unsaved edits."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.warning }
            ToolButton { tip: qsTr("Keep the open version."); text: qsTr("Cancel"); showLabel: true; onClicked: root.confirmReload = false }
            ToolButton { tip: qsTr("Load the disk copy; unsaved edits to this document are lost."); objectName: "filesConfirmReload"; text: qsTr("Replace local version"); showLabel: true; enabled: !root.busy; onClicked: { backend.startFileAction("reload", backend.activeDocumentId, root.reloadVersion); root.confirmReload = false } }
        }
        Rectangle { Layout.fillWidth: true; implicitHeight: Theme.hairline; color: Theme.border }
        Text { text: backend.linkedResources.length === 1 ? qsTr("Linked images · 1 file") : qsTr("Linked images · %1 files").arg(backend.linkedResources.length); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
        Text { Layout.fillWidth: true; wrapMode: Text.WordWrap; text: qsTr("Linked images follow the latest file contents. Refresh acknowledges an update; Relink and Embed update all uses in this document as one undo step."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        ListView {
            id: linkedResourcesView
            objectName: "linkedResourcesList"
            Layout.fillWidth: true; Layout.fillHeight: true; Layout.minimumHeight: 85
            clip: true; spacing: Theme.s2; model: backend.linkedResources
            C.ScrollBar.vertical: C.ScrollBar {}
            delegate: Rectangle {
                id: resource
                required property var modelData
                width: linkedResourcesView.width; height: 92; radius: Theme.rControl; color: Theme.controlBg
                Column {
                    anchors.fill: parent; anchors.margins: Theme.s2; spacing: 3
                    Text { width: parent.width; text: resource.modelData.name + " · " + resource.modelData.status + (resource.modelData.uses === 1 ? qsTr(" · 1 use") : qsTr(" · %1 uses").arg(resource.modelData.uses)); textFormat: Text.PlainText; elide: Text.ElideRight; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: resource.modelData.status === "current" ? Theme.textPrimary : Theme.warning }
                    Text { width: parent.width; text: resource.modelData.path; textFormat: Text.PlainText; elide: Text.ElideMiddle; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                    Row {
                        spacing: Theme.s2
                        ToolButton { tip: qsTr("Check all linked files again."); objectName: "resourceRefresh"; text: qsTr("Refresh"); showLabel: true; enabled: !root.busy && resource.modelData.local; onClicked: backend.startFileAction("refresh", resource.modelData.path) }
                        ToolButton { tip: qsTr("Point a missing image at its new location; images in the same folder relink together."); objectName: "resourceRelink"; text: qsTr("Relink…"); showLabel: true; enabled: !root.busy && !root.isolated; onClicked: { replacement.documentId = backend.activeDocumentId; replacement.resourcePath = resource.modelData.path; replacement.open() } }
                        ToolButton { tip: qsTr("Copy the image data into the document so the file no longer matters."); objectName: "resourceEmbed"; text: qsTr("Embed"); showLabel: true; enabled: !root.busy && !root.isolated && resource.modelData.local && resource.modelData.status !== "missing" && resource.modelData.status !== "unreadable"; onClicked: backend.startFileAction("embed", resource.modelData.path) }
                        ToolButton { tip: qsTr("Open the linked image file in its default external editor."); objectName: "resourceEditOriginal"; text: qsTr("Edit Original"); showLabel: true; enabled: !root.busy && resource.modelData.local && resource.modelData.status !== "missing"; onClicked: backend.editOriginalResource(resource.modelData.path) }
                        ToolButton { tip: qsTr("Open the folder containing this linked image."); objectName: "resourceReveal"; text: qsTr("Reveal"); showLabel: true; enabled: !root.busy && resource.modelData.local && resource.modelData.status !== "missing"; onClicked: backend.revealResourceFolder(resource.modelData.path) }
                    }
                }
            }
            Text { visible: linkedResourcesView.count === 0; anchors.centerIn: parent; text: qsTr("No linked images. Embedded images travel inside the SVG."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        }
        Rectangle { Layout.fillWidth: true; implicitHeight: Theme.hairline; color: Theme.border; visible: backend.embeddedImages.length > 0 }
        Text { visible: backend.embeddedImages.length > 0; text: backend.embeddedImages.length === 1 ? qsTr("Embedded images · 1 image") : qsTr("Embedded images · %1 images").arg(backend.embeddedImages.length); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
        ListView {
            id: embeddedImagesView
            objectName: "embeddedImagesList"
            visible: backend.embeddedImages.length > 0
            Layout.fillWidth: true; Layout.preferredHeight: Math.min(120, backend.embeddedImages.length * 46)
            clip: true; spacing: Theme.s1; model: backend.embeddedImages
            C.ScrollBar.vertical: C.ScrollBar {}
            delegate: Rectangle {
                id: embRow
                required property var modelData
                width: embeddedImagesView.width; height: 40; radius: Theme.rControl; color: Theme.controlBg
                Row {
                    anchors.fill: parent; anchors.margins: Theme.s2; spacing: Theme.s2
                    Text {
                        width: parent.width - 110
                        anchors.verticalCenter: parent.verticalCenter
                        elide: Text.ElideRight
                        text: embRow.modelData.name + " · " + embRow.modelData.format + " · " + Math.max(1, Math.round(embRow.modelData.bytes / 1024)) + " KB"
                        font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary
                    }
                    ToolButton {
                        objectName: "resourceUnembed"
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("Unembed…")
                        showLabel: true
                        enabled: !root.busy && !root.isolated
                        tip: qsTr("Extract this embedded image to a file on disk and link to it as one undo step.")
                        onClicked: unembedSave.choose(embRow.modelData)
                    }
                }
            }
        }
        Text { Layout.fillWidth: true; visible: root.errorText !== ""; text: root.errorText; textFormat: Text.PlainText; wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.danger }
        Row {
            Layout.alignment: Qt.AlignRight; spacing: Theme.s2
            ToolButton { tip: qsTr("Rescan every linked file for changes now."); objectName: "filesCheck"; text: backend.checkingExternalFiles ? qsTr("Checking files…") : qsTr("Check files now"); enabled: !root.busy && !backend.checkingExternalFiles; showLabel: true; onClicked: { root.errorText = ""; backend.checkExternalFilesAsync() } }
            ToolButton { tip: qsTr("Close the dialog."); objectName: "filesClose"; text: qsTr("Close"); showLabel: true; onClicked: root.close() }
        }
    }
}
