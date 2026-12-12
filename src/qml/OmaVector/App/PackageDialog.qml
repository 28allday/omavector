pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import QtQuick.Controls.Basic as C
import OmaVector.Ui

C.Popup {
    id: root
    property var shell
    property url parentFolder: ""
    property var report: ({ready: false, errors: [], warnings: []})
    property string documentId: ""
    property string errorText: ""
    property string result: ""
    property bool started: false
    readonly property bool changedDocument: documentId !== backend.activeDocumentId
    readonly property bool busy: backend.nativeRunning || backend.packageRunning || backend.scriptRunning || backend.exportRunning
    closePolicy: backend.packageRunning ? C.Popup.NoAutoClose : C.Popup.CloseOnEscape | C.Popup.CloseOnPressOutside
    Shortcut { sequence: "Escape"; enabled: root.visible && backend.packageRunning; context: Qt.WindowShortcut; onActivated: backend.cancelPackage() }
    modal: true; focus: true; anchors.centerIn: parent
    width: Math.min(800, parent.width - 48); height: Math.min(580, parent.height - 48)
    padding: Theme.s4
    function refresh() {
        errorText = ""; result = ""; documentId = backend.activeDocumentId
        report = {ready: false, errors: [], warnings: []}
        started = backend.requestPackageReport()
    }
    onOpened: {
        packageName.text = backend.title.replace(/\.svgz?$/i, "").replace(/[<>:"/\\|?*\u0000-\u001f]/g, "-") + " package"
        refresh()
    }
    background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }
    Connections {
        target: backend
        function onError(message) { if (root.visible) root.errorText = message }
        function onPackageFinished(path, cancelled) { if (root.visible) root.result = path }
        function onPackageReportReady(value) { if (root.visible) { root.report = value; root.started = false } }
    }
    SystemFileDialog {
        id: folder
        objectName: "packageFolderPicker"
        fileMode: SystemFileDialog.SelectFolder
        title: qsTr("Choose where to create the package folder")
        onAccepted: root.parentFolder = selectedFolder
        onFailed: message => root.errorText = message
    }
    contentItem: ColumnLayout {
        spacing: Theme.s3
        Text { text: qsTr("Package for sharing"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; color: Theme.textPrimary }
        Text {
            Layout.fillWidth: true; wrapMode: Text.WordWrap
            text: qsTr("Create an editable SVG with its linked images, preview, colour information and font report in a new folder. Your current artwork, including unsaved edits, stays open.")
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary
        }
        Text { text: qsTr("Package folder name"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        C.TextField {
            hoverEnabled: true; Tooltip { visible: parent.hovered && !parent.activeFocus; detail: qsTr("Name of the folder the package is written into.") }
            id: packageName
            objectName: "packageName"
            Layout.fillWidth: true; enabled: !root.busy && !root.result
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary
            selectByMouse: true; padding: Theme.s2
            background: Rectangle { color: Theme.controlBg; border.color: packageName.activeFocus ? Theme.accent : Theme.border; radius: Theme.rControl }
        }
        RowLayout {
            Layout.fillWidth: true; spacing: Theme.s2
            Text { Layout.fillWidth: true; text: root.parentFolder.toString().length > 0 ? folder.localPathFromUrl(root.parentFolder) : qsTr("Choose the parent folder"); textFormat: Text.PlainText; elide: Text.ElideMiddle; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            ToolButton { tip: qsTr("Where the package folder is created."); objectName: "packageChooseFolder"; text: qsTr("Choose folder…"); showLabel: true; enabled: !root.busy && !root.result; onClicked: folder.open() }
        }
        Rectangle { Layout.fillWidth: true; implicitHeight: Theme.hairline; color: Theme.border }
        C.ScrollView {
            Layout.fillWidth: true; Layout.fillHeight: true
            clip: true; contentWidth: availableWidth
            Column {
                width: parent.width; spacing: Theme.s2
                Text {
                    width: parent.width; wrapMode: Text.WordWrap
                    text: (root.report.images === 1 ? qsTr("1 linked image file") : qsTr("%1 linked image files").arg(root.report.images || 0)) + qsTr(" · %1 MiB to copy").arg(((root.report.bytes || 0) / 1048576).toFixed(1))
                    font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary
                }
                Repeater {
                    model: root.report.errors || []
                    Text { required property string modelData; width: parent.width; text: modelData; textFormat: Text.PlainText; wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.danger }
                }
                Repeater {
                    model: root.report.warnings || []
                    Text { required property string modelData; width: parent.width; text: modelData; textFormat: Text.PlainText; wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.warning }
                }
                Text { width: parent.width; visible: root.changedDocument; wrapMode: Text.WordWrap; text: qsTr("The active document changed. Check again to package the current document."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.warning }
                Text { objectName: "packageError"; width: parent.width; visible: !!root.errorText; wrapMode: Text.WordWrap; text: root.errorText; textFormat: Text.PlainText; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.danger }
                Text { objectName: "packageResult"; width: parent.width; visible: !!root.result; wrapMode: Text.WrapAnywhere; text: qsTr("Package created: %1\nOpen document.svg from this folder. Keep the assets folder beside it.").arg(root.result); textFormat: Text.PlainText; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.success }
            }
        }
        C.ProgressBar {
            objectName: "packageProgress"
            Layout.fillWidth: true; visible: root.started && backend.packageRunning
            from: 0; to: 100; value: backend.packageProgress
            palette.dark: Theme.accent; palette.midlight: Theme.controlBg
        }
        Text {
            objectName: "packagePhase"
            Layout.fillWidth: true; visible: root.started; wrapMode: Text.WordWrap
            text: backend.packageMessage; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
        }
        Row {
            Layout.alignment: Qt.AlignRight; spacing: Theme.s2
            ToolButton { tip: qsTr("Run the checks again after fixing something."); objectName: "packageCheck"; text: qsTr("Check again"); showLabel: true; enabled: !root.busy; onClicked: root.refresh() }
            ToolButton { tip: qsTr("Write a folder with the editable SVG, copied images, fonts list and a preview.");
                objectName: "packageCreate"
                text: qsTr("Create package"); showLabel: true
                enabled: !root.busy && !root.changedDocument && root.report.ready && root.parentFolder.toString().length > 0 && packageName.text.trim().length > 0 && !root.result
                onClicked: { root.errorText = ""; root.result = ""; root.started = backend.startPackageDocument(root.parentFolder, packageName.text) }
            }
            ToolButton { tip: qsTr("Close, or stop a package that is being written."); objectName: "packageClose"; text: backend.packageRunning ? qsTr("Cancel package") : qsTr("Close"); showLabel: true; onClicked: backend.packageRunning ? backend.cancelPackage() : root.close() }
        }
    }
}
