pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// Data-Driven Variables dialog (File ▸ Data Variables…):
// Define a CSV dataset, bind selected text/image/shape nodes to columns,
// preview any data row live (undoable), and batch export PNG or SVG variants.
C.Popup {
    id: root
    modal: true
    focus: true
    anchors.centerIn: parent
    width: Math.min(760, parent.width - 48)
    height: Math.min(620, parent.height - 48)
    padding: Theme.s4
    closePolicy: C.Popup.CloseOnEscape

    property int selectedColIndex: 0
    property int previewRow: 0
    property int exportFormatIndex: 0
    property string exportNote: ""

    readonly property var columns: backend.variableColumns
    readonly property int rowCount: backend.variableRowCount

    onOpened: {
        csvEditor.text = backend.variablesCsv
        previewRow = Math.max(0, backend.activeVariableRow)
        exportNote = ""
    }

    SystemFileDialog {
        id: exportFolderDialog
        fileMode: SystemFileDialog.SelectFolder
        title: qsTr("Choose folder for batch variable export")
        onAccepted: {
            const fmt = root.exportFormatIndex === 1 ? "svg" : "png"
            const res = backend.batchExportVariables(selectedFolder, fmt)
            if (res.error) root.exportNote = res.error
            else root.exportNote = qsTr("Exported %1 %2 file(s).").arg(res.exported).arg(fmt.toUpperCase())
        }
        onFailed: message => root.exportNote = message
    }

    background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }

    contentItem: ColumnLayout {
        spacing: Theme.s2
        Text {
            text: qsTr("Data-Driven Variables")
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; font.weight: Theme.wHeading
            color: Theme.textPrimary
        }
        Text {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: qsTr("Paste or edit CSV data (first line = column names). Bind selected Text objects (replaces text), Images (replaces path), or Shapes/Groups (toggles visibility with true/false), then preview rows or batch export.")
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
        }

        Row {
            Layout.fillWidth: true
            spacing: Theme.s2
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("CSV Dataset (%1 columns · %2 rows)").arg(root.columns.length).arg(root.rowCount)
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary
            }
            ToolButton {
                objectName: "variablesLoadSample"
                text: qsTr("Load Sample CSV")
                showLabel: true
                tip: qsTr("Fill the CSV editor with an example 3-row dataset.")
                onClicked: {
                    const sample = "Title,Subtitle,BadgeVisible\nLaunch Edition,October Release,true\nPro Studio,Vector + GPU,true\nMinimal Pack,Clean Export,false"
                    csvEditor.text = sample
                    backend.variablesCsv = sample
                    root.previewRow = 0
                }
            }
            ToolButton {
                objectName: "variablesSaveCsv"
                text: qsTr("Update Dataset")
                showLabel: true
                tip: qsTr("Store the edited CSV table inside the document.")
                onClicked: backend.variablesCsv = csvEditor.text
            }
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 150
            color: Theme.panelBg
            border.color: csvEditor.activeFocus ? Theme.accent : Theme.border
            radius: Theme.rControl
            Flickable {
                anchors.fill: parent
                anchors.margins: 4
                contentWidth: width
                contentHeight: Math.max(height, csvEditor.implicitHeight)
                clip: true
                C.ScrollBar.vertical: ScrollBar {}
                C.TextArea {
                    id: csvEditor
                    objectName: "variablesCsvEditor"
                    width: parent.width
                    wrapMode: TextEdit.NoWrap
                    selectByMouse: true
                    hoverEnabled: true
                    color: Theme.textPrimary
                    font.family: Theme.monoFamily; font.pixelSize: Theme.fsControl
                    Accessible.name: qsTr("Variables CSV data")
                    background: Item {}
                    onEditingFinished: backend.variablesCsv = text
                    Tooltip {
                        visible: csvEditor.hovered && !csvEditor.activeFocus
                        text: qsTr("CSV dataset")
                        detail: qsTr("Comma-separated values with column headers on the first line.")
                    }
                }
            }
        }

        Rectangle { Layout.fillWidth: true; implicitHeight: Theme.hairline; color: Theme.border }

        Row {
            Layout.fillWidth: true
            spacing: Theme.s2
            ComboField {
                objectName: "variablesBindColumn"
                width: 220
                caption: qsTr("Column")
                tip: qsTr("Choose a dataset column to bind to the currently selected object.")
                model: root.columns.length > 0 ? root.columns : [qsTr("(No columns)")]
                currentIndex: Math.min(root.selectedColIndex, Math.max(0, root.columns.length - 1))
                enabled: root.columns.length > 0
                onActivated: i => root.selectedColIndex = i
            }
            ToolButton {
                objectName: "variablesBindSelection"
                text: qsTr("Bind Selection")
                showLabel: true
                enabled: backend.selectedCount > 0 && root.columns.length > 0
                tip: qsTr("Bind the selected object(s) to the chosen CSV column.")
                onClicked: {
                    const col = root.columns[Math.min(root.selectedColIndex, root.columns.length - 1)]
                    if (col) backend.bindSelectionVariable(col)
                }
            }
            ToolButton {
                objectName: "variablesUnbindSelection"
                text: qsTr("Unbind")
                showLabel: true
                enabled: backend.selectionVariableBinding !== ""
                tip: qsTr("Remove the variable binding from the selected object(s).")
                onClicked: backend.unbindSelectionVariable()
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: backend.selectionVariableBinding ? qsTr("Bound to: %1").arg(backend.selectionVariableBinding) : qsTr("Selection unbound")
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted
            }
        }

        Row {
            Layout.fillWidth: true
            spacing: Theme.s2
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: root.rowCount > 0 ? qsTr("Row %1 of %2").arg(Math.min(root.previewRow + 1, root.rowCount)).arg(root.rowCount) : qsTr("No data rows")
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary
            }
            ToolButton {
                objectName: "variablesPrevRow"
                text: qsTr("Previous")
                showLabel: true
                enabled: root.rowCount > 0 && root.previewRow > 0
                tip: qsTr("Switch to and apply the previous data row.")
                onClicked: { root.previewRow = Math.max(0, root.previewRow - 1); backend.applyVariableRow(root.previewRow) }
            }
            ToolButton {
                objectName: "variablesNextRow"
                text: qsTr("Next")
                showLabel: true
                enabled: root.rowCount > 0 && root.previewRow + 1 < root.rowCount
                tip: qsTr("Switch to and apply the next data row.")
                onClicked: { root.previewRow = Math.min(root.rowCount - 1, root.previewRow + 1); backend.applyVariableRow(root.previewRow) }
            }
            ToolButton {
                objectName: "variablesApplyRow"
                text: qsTr("Apply Row")
                showLabel: true
                enabled: root.rowCount > 0
                tip: qsTr("Apply the current CSV row's values to all bound objects as one undo step.")
                onClicked: { backend.variablesCsv = csvEditor.text; backend.applyVariableRow(Math.min(root.previewRow, Math.max(0, root.rowCount - 1))) }
            }
        }

        Rectangle { Layout.fillWidth: true; implicitHeight: Theme.hairline; color: Theme.border }

        Row {
            Layout.fillWidth: true
            spacing: Theme.s2
            ComboField {
                objectName: "variablesExportFormat"
                width: 150
                caption: qsTr("Format")
                tip: qsTr("Choose the output format for batch exporting every data row.")
                model: ["PNG", "SVG"]
                currentIndex: root.exportFormatIndex
                onActivated: i => root.exportFormatIndex = i
            }
            ToolButton {
                objectName: "variablesBatchExport"
                text: qsTr("Batch Export All Rows…")
                showLabel: true
                enabled: root.rowCount > 0
                tip: qsTr("Export one numbered file per CSV row to a chosen folder without modifying your open document.")
                onClicked: { backend.variablesCsv = csvEditor.text; exportFolderDialog.open() }
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: root.exportNote
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
            }
        }

        Item { Layout.fillHeight: true }

        Row {
            Layout.alignment: Qt.AlignRight
            spacing: Theme.s2
            ToolButton {
                objectName: "variablesClose"
                text: qsTr("Close")
                showLabel: true
                checked: true
                tip: qsTr("Close the Data-Driven Variables dialog.")
                onClicked: { backend.variablesCsv = csvEditor.text; root.close() }
            }
        }
    }
}
