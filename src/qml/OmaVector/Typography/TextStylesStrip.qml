pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import OmaVector.Illustrate

// The strip under the Typography canvas: text styles (document-saved plus
// the five built-in presets) and the document's colours. Click a style to
// apply it; save the selection's settings as a new one; delete your own.
Rectangle {
    id: root
    property var shell: null
    color: Theme.panelBg
    Rectangle { anchors.top: parent.top; width: parent.width; height: Theme.hairline; color: Theme.border }

    Row {
        anchors.fill: parent
        anchors.margins: Theme.s2
        spacing: Theme.s3
        Column {
            width: parent.width * 0.62
            height: parent.height
            spacing: Theme.s1
            Row {
                spacing: Theme.s2
                Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Text styles"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Theme.wHeading; color: Theme.textSecondary }
                Rectangle {
                    width: 150; height: Theme.hControl - 4; radius: Theme.rControl
                    color: Theme.controlBg; border.width: Theme.hairline; border.color: newName.activeFocus ? Theme.accent : Theme.border
                    TextInput {
                        HoverHandler { id: styleNameHover } Tooltip { visible: styleNameHover.hovered && !parent.activeFocus; detail: qsTr("Type a name and press Enter to save the selection’s formatting as a text style.") }
                        id: newName
                        objectName: "newStyleName"
                        anchors.fill: parent; anchors.leftMargin: Theme.s2
                        verticalAlignment: TextInput.AlignVCenter
                        enabled: backend.selectionIsText
                        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                        color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                        onAccepted: { if (text.trim() !== "") { backend.saveTextStyle(text.trim()); text = "" }; focus = false }
                        Text { visible: newName.text === "" && !newName.activeFocus; anchors.verticalCenter: parent.verticalCenter; text: backend.selectionIsText ? qsTr("Save selection as… ⏎") : qsTr("Select text to save a style"); font: newName.font; color: Theme.textMuted }
                    }
                }
            }
            Flickable {
                width: parent.width
                height: parent.height - Theme.hControl
                contentWidth: styleRow.implicitWidth
                clip: true
                Row {
                    id: styleRow
                    spacing: Theme.s2
                    Repeater {
                        model: backend.documentTextStyles
                        Rectangle {
                            id: chip
                            required property var modelData
                            width: Math.max(72, chipLabel.implicitWidth + Theme.s3 * 2); height: 68
                            radius: Theme.rPanel
                            color: chipHover.hovered ? Theme.hovered(Theme.panelRaised) : Theme.panelRaised
                            border.width: Theme.hairline; border.color: chipHover.hovered ? Theme.accent : Theme.border
                            opacity: backend.selectionIsText ? 1 : 0.6
                            Text {
                                anchors.horizontalCenter: parent.horizontalCenter; anchors.top: parent.top; anchors.topMargin: Theme.s1
                                text: chip.modelData.case === "uppercase" ? "AA" : "Aa"
                                font.family: chip.modelData.family; font.pixelSize: Math.max(12, Math.min(30, chip.modelData.size * 0.5)); font.weight: chip.modelData.weight; font.italic: chip.modelData.italic
                                color: Theme.textPrimary
                            }
                            Text { id: chipLabel; anchors.horizontalCenter: parent.horizontalCenter; anchors.bottom: parent.bottom; anchors.bottomMargin: Theme.s1; text: chip.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            IconButton { tip: qsTr("Delete this text style; text keeps its formatting."); visible: !chip.modelData.preset && chipHover.hovered; anchors.right: parent.right; anchors.top: parent.top; implicitWidth: 16; implicitHeight: 16; iconName: "x"; text: qsTr("Delete style"); onClicked: backend.deleteTextStyle(chip.modelData.name) }
                            HoverHandler { id: chipHover }
                            TapHandler { onTapped: backend.applyTextStyle(chip.modelData.name) }
                            Tooltip { text: qsTr("%1 · %2 %3 · %4 px%5").arg(chip.modelData.name).arg(chip.modelData.family).arg(chip.modelData.weight).arg(chip.modelData.size).arg(chip.modelData.preset ? qsTr(" (built in — saving one with this name replaces it)") : ""); visible: chipHover.hovered }
                        }
                    }
                }
            }
        }
        Rectangle { width: Theme.hairline; height: parent.height; color: Theme.border }
        Column {
            width: parent.width * 0.38 - Theme.s3 * 2 - Theme.hairline
            height: parent.height
            spacing: Theme.s1
            Text { text: qsTr("Document colours — click fill, Shift+click stroke"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; font.weight: Theme.wHeading; color: Theme.textSecondary; height: Theme.hControl - 4; verticalAlignment: Text.AlignVCenter }
            GridView {
                objectName: "typographyColorPalette"
                width: parent.width
                height: Math.max(0, parent.height - Theme.hControl - Theme.s1)
                cellWidth: Theme.szSwatch + Theme.s1; cellHeight: Theme.szSwatch + Theme.s1
                clip: true; reuseItems: true; cacheBuffer: cellHeight * 2
                model: root.visible ? backend.documentColors : []
                C.ScrollBar.vertical: ScrollBar {}
                delegate: SwatchButton { objectName: "document-color-chip"; tip: qsTr("Click to fill the selection with it, Shift+click to stroke."); required property var modelData; swatch: modelData; size: Theme.szSwatch; label: modelData; onClicked: backend.fill = modelData; TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: backend.stroke = parent.swatch } }
            }
        }
    }
}
