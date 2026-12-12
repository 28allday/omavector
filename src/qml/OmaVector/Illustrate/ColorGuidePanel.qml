pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// Colour Guide (Harmony Rules + Tints & Shades matrix): generates colour
// harmonies from a base colour, lets you click to apply fill (Shift+click
// for stroke), and saves the harmony set to document Global Colours.
Item {
    id: root
    // Set once when the panel opens and then only by "Use Fill": applying a
    // harmony colour as the fill must not move the base under the user.
    property color baseColor: "#3B82F6"
    Component.onCompleted: if (backend.fill && backend.fill.a > 0) baseColor = backend.fill
    property int ruleIndex: 0
    readonly property var rules: [
        { id: "complementary", label: qsTr("Complementary") },
        { id: "analogous", label: qsTr("Analogous") },
        { id: "triadic", label: qsTr("Triadic") },
        { id: "split-complementary", label: qsTr("Split Complementary") },
        { id: "tetradic", label: qsTr("Tetradic") },
        { id: "monochromatic", label: qsTr("Monochromatic") }
    ]
    readonly property var harmony: backend.colorHarmony(root.baseColor, root.rules[root.ruleIndex].id, 3)

    Column {
        anchors.fill: parent
        anchors.margins: Theme.s2
        spacing: Theme.s2

        Row {
            width: parent.width
            spacing: Theme.s2
            SwatchButton {
                objectName: "colorGuideBaseSwatch"
                swatch: root.baseColor
                size: 26
                label: qsTr("Base colour %1").arg(root.harmony.base || "")
                tip: qsTr("Current harmony base colour. Click to apply it as the fill colour.")
                onClicked: backend.fill = root.baseColor
            }
            Column {
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - 26 - 92 - Theme.s2 * 2
                spacing: 1
                Text {
                    text: qsTr("Base Colour")
                    font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
                }
                Text {
                    text: root.harmony.base || "#3B82F6"
                    font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary
                }
            }
            ToolButton {
                objectName: "colorGuidePickFill"
                width: 92
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("Use Fill")
                showLabel: true
                tip: qsTr("Set the Colour Guide base colour from the active fill colour.")
                onClicked: if (backend.fill && backend.fill.a > 0) root.baseColor = backend.fill
            }
        }

        ComboField {
            objectName: "colorGuideRule"
            width: parent.width
            caption: qsTr("Rule")
            tip: qsTr("Choose a colour harmony rule to generate related hues, tints and shades.")
            model: root.rules.map(r => r.label)
            currentIndex: root.ruleIndex
            onActivated: i => root.ruleIndex = i
        }

        Row {
            width: parent.width
            Text {
                width: parent.width * 0.42
                text: qsTr("Tints")
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted
            }
            Text {
                width: parent.width * 0.16
                horizontalAlignment: Text.AlignHCenter
                text: qsTr("Base")
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
            }
            Text {
                width: parent.width * 0.42
                horizontalAlignment: Text.AlignRight
                text: qsTr("Shades")
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted
            }
        }

        Flickable {
            width: parent.width
            height: parent.height - 132
            contentHeight: matrixCol.implicitHeight
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            C.ScrollBar.vertical: ScrollBar {}
            Column {
                id: matrixCol
                width: parent.width
                spacing: Theme.s1
                Repeater {
                    model: root.harmony.matrix || []
                    Row {
                        id: harmonyRow
                        required property var modelData
                        required property int index
                        width: matrixCol.width
                        spacing: 3
                        readonly property var allColors: (modelData.tints || []).concat([modelData.base]).concat(modelData.shades || [])
                        readonly property int cellSize: Math.max(20, Math.floor((width - 3 * (allColors.length - 1)) / Math.max(1, allColors.length)))
                        Repeater {
                            model: harmonyRow.allColors
                            SwatchButton {
                                id: chip
                                required property string modelData
                                required property int index
                                objectName: "colorGuideChip_" + harmonyRow.index + "_" + index
                                swatch: modelData
                                size: harmonyRow.cellSize
                                label: modelData + qsTr(" — click fill, Shift+click stroke")
                                tip: qsTr("Click to apply %1 as fill; Shift+click to apply as stroke.").arg(modelData)
                                onClicked: backend.fill = modelData
                                TapHandler {
                                    acceptedModifiers: Qt.ShiftModifier
                                    onTapped: backend.stroke = chip.modelData
                                }
                            }
                        }
                    }
                }
            }
        }

        Row {
            width: parent.width
            spacing: Theme.s2
            ToolButton {
                objectName: "colorGuideSaveSwatches"
                text: qsTr("Save to Swatches")
                showLabel: true
                tip: qsTr("Add all base harmony colours to the document's Global Colours.")
                onClicked: backend.saveColorsToSwatches(root.harmony.colors || [], root.rules[root.ruleIndex].label)
            }
        }
    }
}
