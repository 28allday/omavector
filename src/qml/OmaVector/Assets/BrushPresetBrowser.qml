pragma ComponentBehavior: Bound
import QtQuick
import OmaVector.Ui

Column {
    id: root
    property var shell: null
    property string libraryName: ""
    property string filter: ""
    readonly property bool local: libraryName === ""
    readonly property var library: backend.libraries.find(l => l.name === root.libraryName) || null
    readonly property var presets: local ? backend.documentBrushPresets : library ? library.brushes : []
    readonly property var filtered: presets.filter(p => root.filter === "" || p.name.toLowerCase().includes(root.filter.toLowerCase()))
    spacing: Theme.s3

    function apply(name, paint) {
        const ok = root.local ? backend.applyBrushPreset(name, paint) : backend.applyLibraryBrush(root.libraryName, name, paint)
        if (ok && root.shell) root.shell.workspace = "Illustrate"
    }
    function save(fromTool) {
        if (backend.saveBrushPreset(presetName.text, fromTool)) presetName.text = ""
    }

    Text { width: parent.width; wrapMode: Text.WordWrap; text: root.local ? qsTr("Save a tuned brush, then apply it to paths or paint new strokes. Save this document's assets to a library to reuse them in another document.") : qsTr("Brushes — Apply or Paint brings the preset and its artwork into this document."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
    Flow {
        visible: root.local
        width: parent.width; spacing: Theme.s2
        Rectangle {
            width: 240; height: Theme.hControl; radius: Theme.rControl
            color: Theme.controlBg; border.width: Theme.hairline; border.color: presetName.activeFocus ? Theme.accent : Theme.border
            TextInput {
                HoverHandler { id: presetNameHover } Tooltip { visible: presetNameHover.hovered && !parent.activeFocus; detail: qsTr("Name for the preset the buttons above save.") }
                id: presetName
                objectName: "brushPresetName"
                anchors.fill: parent; anchors.leftMargin: Theme.s2; anchors.rightMargin: Theme.s2
                verticalAlignment: TextInput.AlignVCenter
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                onAccepted: { root.save(!backend.selectionHasBrush); focus = false }
                Text { visible: presetName.text === "" && !presetName.activeFocus; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Preset name…"); font: presetName.font; color: Theme.textMuted }
            }
        }
        ToolButton { tip: qsTr("Save the brush of the selected path as a preset."); objectName: "saveSelectionBrushPreset"; text: qsTr("Save selected brush"); showLabel: true; enabled: presetName.text.trim() !== "" && backend.selectionHasBrush; onClicked: root.save(false) }
        ToolButton { tip: qsTr("Save the Paintbrush’s current settings as a preset."); objectName: "saveToolBrushPreset"; text: qsTr("Save Paintbrush setup"); showLabel: true; enabled: presetName.text.trim() !== "" && !!backend.currentBrush.kind; onClicked: root.save(true) }
    }
    Text { visible: root.local; width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Saving an existing name updates that preset. Strokes already drawn keep their settings."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
    SearchField { tip: qsTr("Filter the presets by name."); width: Math.min(280, parent.width); visible: root.presets.length > 0; placeholder: qsTr("Filter brushes…"); onTextChanged: root.filter = text }
    Text { visible: root.filtered.length === 0; text: root.presets.length === 0 ? qsTr("No brush presets yet") : qsTr("No matching brushes"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textMuted }
    Flow {
        width: parent.width; spacing: Theme.s3
        Repeater {
            model: root.filtered
            Rectangle {
                id: card
                required property var modelData
                objectName: "brushPresetCard-" + modelData.name
                width: 264; height: cardColumn.implicitHeight + Theme.s2 * 2
                radius: Theme.rPanel; color: Theme.panelBg
                border.width: Theme.hairline; border.color: Theme.border
                Column {
                    id: cardColumn
                    x: Theme.s2; y: Theme.s2; width: parent.width - Theme.s2 * 2
                    spacing: Theme.s2
                    Rectangle {
                        width: parent.width; height: 80; radius: Theme.rControl; color: "#f5f3ec"
                        Image { anchors.fill: parent; source: card.modelData.thumb; fillMode: Image.PreserveAspectFit; smooth: true }
                        Text { anchors.centerIn: parent; visible: !card.modelData.available; text: qsTr("Source symbol missing"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: "#53675f" }
                    }
                    Rectangle {
                        width: parent.width; height: Theme.hControl; radius: Theme.rControl
                        color: root.local ? Theme.controlBg : "transparent"
                        TextInput {
                            HoverHandler { id: renameHover } Tooltip { visible: renameHover.hovered && !parent.activeFocus; detail: qsTr("Rename the preset.") }
                            objectName: "brushPresetRename"
                            anchors.fill: parent; anchors.leftMargin: Theme.s2; anchors.rightMargin: Theme.s2
                            verticalAlignment: TextInput.AlignVCenter; clip: true
                            readOnly: !root.local; text: card.modelData.name
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                            color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                            onEditingFinished: {
                                if (root.local) backend.renameBrushPreset(card.modelData.name, text)
                                text = Qt.binding(() => card.modelData.name)
                            }
                        }
                    }
                    Text { width: parent.width; elide: Text.ElideRight; text: card.modelData.kind === "bristle" ? qsTr("Bristle · %1 px · %2 strands").arg(Math.round(card.modelData.size)).arg(Math.round(card.modelData.spacing)) : (qsTr("%1 · %2%").arg(card.modelData.kind === "scatter" ? qsTr("Scatter") : card.modelData.kind === "art" ? qsTr("Art") : qsTr("Pattern")).arg(Math.round(card.modelData.size * 100)) + (card.modelData.kind === "scatter" ? qsTr(" · seed %1").arg(card.modelData.seed) : "")); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                    Row {
                        spacing: Theme.s1
                        ToolButton { tip: qsTr("Apply the preset to the selected paths."); objectName: "applyBrushPreset"; text: qsTr("Apply"); showLabel: true; enabled: card.modelData.available && backend.selectedCount > 0; onClicked: root.apply(card.modelData.name, false) }
                        ToolButton { tip: qsTr("Paint with the preset."); objectName: "paintBrushPreset"; text: qsTr("Paint"); showLabel: true; enabled: card.modelData.available; onClicked: root.apply(card.modelData.name, true) }
                        ToolButton { tip: qsTr("Delete the preset; paths that used it keep their brush."); objectName: "deleteBrushPreset"; visible: root.local; text: qsTr("Delete"); showLabel: true; onClicked: backend.deleteBrushPreset(card.modelData.name) }
                        ToolButton { tip: qsTr("Add presets from a library or file."); objectName: "importBrushPreset"; visible: !root.local; text: qsTr("Import"); showLabel: true; enabled: card.modelData.available; onClicked: backend.importLibraryBrush(root.libraryName, card.modelData.name) }
                    }
                }
            }
        }
    }
}
