pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// Asset Export panel/dialog (File ▸ Asset Export…):
// Collect individual objects/groups and batch export across multiple scales and formats.
C.Popup {
    id: root
    modal: true
    focus: true
    anchors.centerIn: parent
    width: Math.min(640, parent.width - 48)
    height: Math.min(540, parent.height - 48)
    padding: Theme.s4
    closePolicy: C.Popup.CloseOnEscape

    property bool sc1x: true
    property bool sc2x: true
    property bool sc3x: false
    property bool fmtPng: true
    property bool fmtSvg: true
    property bool fmtWebp: false
    property bool fmtPdf: false
    property string exportNote: ""

    onOpened: exportNote = ""

    SystemFileDialog {
        id: assetFolderDialog
        fileMode: SystemFileDialog.SelectFolder
        title: qsTr("Choose folder for Asset Export")
        onAccepted: {
            let scales = []
            if (root.sc1x) scales.push(1.0)
            if (root.sc2x) scales.push(2.0)
            if (root.sc3x) scales.push(3.0)
            let formats = []
            if (root.fmtPng) formats.push("png")
            if (root.fmtSvg) formats.push("svg")
            if (root.fmtWebp) formats.push("webp")
            if (root.fmtPdf) formats.push("pdf")
            const r = backend.exportCollectedAssets(selectedFolder, scales, formats)
            let note = r.error ? r.error : qsTr("Exported %1 file(s).").arg(r.exported)
            if (!r.error && r.replaced > 0) note += " " + qsTr("%1 existing file(s) were replaced.").arg(r.replaced)
            if (!r.error && r.errors && r.errors.length > 0) note += " " + qsTr("%1 not written: %2").arg(r.errors.length).arg(r.errors[0])
            root.exportNote = note
        }
        onFailed: message => root.exportNote = message
    }

    background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }

    contentItem: ColumnLayout {
        spacing: Theme.s2
        Text {
            text: qsTr("Asset Export")
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; font.weight: Theme.wHeading
            color: Theme.textPrimary
        }
        Text {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: qsTr("Collect objects or groups from your document and batch-export them at multiple resolutions and formats in one step.")
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
        }
        Row {
            spacing: Theme.s2
            ToolButton {
                objectName: "assetExportAddSel"
                text: qsTr("Add Selection")
                showLabel: true
                enabled: backend.selectedCount > 0
                tip: qsTr("Add the currently selected object(s) to the Asset Export list.")
                onClicked: backend.addSelectionToAssets()
            }
            ToolButton {
                objectName: "assetExportClear"
                text: qsTr("Clear List")
                showLabel: true
                enabled: backend.exportAssets.length > 0
                tip: qsTr("Remove all items from the Asset Export list without deleting artwork.")
                onClicked: backend.clearExportAssets()
            }
        }
        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            color: Theme.panelBg
            border.color: Theme.border
            radius: Theme.rControl
            ListView {
                id: assetList
                objectName: "assetExportList"
                anchors.fill: parent
                anchors.margins: 4
                clip: true
                spacing: Theme.s1
                model: backend.exportAssets
                C.ScrollBar.vertical: ScrollBar {}
                delegate: Rectangle {
                    id: assetRow
                    required property var modelData
                    width: assetList.width - 8
                    height: 36
                    radius: Theme.rControl
                    color: Theme.controlBg
                    Row {
                        anchors.fill: parent
                        anchors.margins: Theme.s1
                        spacing: Theme.s2
                        C.TextField {
                            id: nameInput
                            objectName: "assetName_" + assetRow.modelData.id
                            width: parent.width - 170
                            height: 26
                            anchors.verticalCenter: parent.verticalCenter
                            text: assetRow.modelData.name
                            selectByMouse: true
                            hoverEnabled: true
                            color: Theme.textPrimary
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                            Accessible.name: qsTr("Asset name for %1").arg(assetRow.modelData.id)
                            background: Rectangle { color: Theme.panelRaised; border.color: nameInput.activeFocus ? Theme.accent : Theme.border; radius: Theme.rControl }
                            onEditingFinished: backend.renameExportAsset(assetRow.modelData.id, text)
                            Tooltip { visible: nameInput.hovered && !nameInput.activeFocus; text: qsTr("Export filename base"); detail: qsTr("Type a name for this exported asset and press Enter.") }
                        }
                        Text {
                            width: 82
                            anchors.verticalCenter: parent.verticalCenter
                            text: assetRow.modelData.exists ? (assetRow.modelData.width + "×" + assetRow.modelData.height) : qsTr("Missing")
                            font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel
                            color: assetRow.modelData.exists ? Theme.textMuted : Theme.warning
                        }
                        ToolButton {
                            objectName: "assetRemove_" + assetRow.modelData.id
                            anchors.verticalCenter: parent.verticalCenter
                            text: qsTr("Remove")
                            showLabel: true
                            tip: qsTr("Remove this item from the export tray.")
                            onClicked: backend.removeExportAsset(assetRow.modelData.id)
                        }
                    }
                }
                Text {
                    visible: assetList.count === 0
                    anchors.centerIn: parent
                    text: qsTr("No collected assets yet. Select artwork and click Add Selection.")
                    font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted
                }
            }
        }
        Row {
            spacing: Theme.s3
            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Scales:"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            Toggle { objectName: "assetScale1x"; label: "1x"; checked: root.sc1x; tip: qsTr("Export raster formats at 1x scale."); onToggled: root.sc1x = checked }
            Toggle { objectName: "assetScale2x"; label: "2x"; checked: root.sc2x; tip: qsTr("Export raster formats at 2x HiDPI scale."); onToggled: root.sc2x = checked }
            Toggle { objectName: "assetScale3x"; label: "3x"; checked: root.sc3x; tip: qsTr("Export raster formats at 3x scale."); onToggled: root.sc3x = checked }
        }
        Row {
            spacing: Theme.s3
            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Formats:"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
            Toggle { objectName: "assetFmtPng"; label: "PNG"; checked: root.fmtPng; tip: qsTr("Export transparent PNG files."); onToggled: root.fmtPng = checked }
            Toggle { objectName: "assetFmtSvg"; label: "SVG"; checked: root.fmtSvg; tip: qsTr("Export standalone SVG files."); onToggled: root.fmtSvg = checked }
            Toggle { objectName: "assetFmtWebp"; label: "WEBP"; checked: root.fmtWebp; tip: qsTr("Export WEBP files."); onToggled: root.fmtWebp = checked }
            Toggle { objectName: "assetFmtPdf"; label: "PDF"; checked: root.fmtPdf; tip: qsTr("Export vector PDF files."); onToggled: root.fmtPdf = checked }
        }
        Row {
            Layout.fillWidth: true
            spacing: Theme.s2
            Text {
                width: parent.width - 260
                anchors.verticalCenter: parent.verticalCenter
                elide: Text.ElideRight
                wrapMode: Text.WordWrap
                maximumLineCount: 2
                text: root.exportNote
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
            }
            ToolButton {
                objectName: "assetExportRun"
                text: qsTr("Export All Assets…")
                showLabel: true
                checked: true
                enabled: backend.exportAssets.length > 0
                tip: qsTr("Choose a destination folder and export all collected assets.")
                onClicked: assetFolderDialog.open()
            }
            ToolButton {
                objectName: "assetExportClose"
                text: qsTr("Close")
                showLabel: true
                tip: qsTr("Close the Asset Export panel.")
                onClicked: root.close()
            }
        }
    }
}
