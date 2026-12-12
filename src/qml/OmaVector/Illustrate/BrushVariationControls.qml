import QtQuick
import OmaVector.Ui

Column {
    id: root
    property var settings: ({})
    property bool compact: false
    signal edited(string key, real value)
    spacing: Theme.s2

    Text { text: qsTr("Scatter variation"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary }
    Grid {
        width: parent.width
        columns: root.compact && root.width >= 640 ? 2 : 1
        columnSpacing: Theme.s4; rowSpacing: Theme.s2
        SliderField { tip: qsTr("Random variation in the size of each copy."); objectName: "brushSizeVariation"; width: (parent.width - (parent.columns - 1) * parent.columnSpacing) / parent.columns; label: qsTr("Size ±"); labelWidth: 96; from: 0; to: 100; decimals: 0; stepSize: 1; suffix: "%"; value: Math.round((root.settings.sizeVariation || 0) * 100); onEditingFinished: v => root.edited("sizeVariation", v / 100) }
        SliderField { tip: qsTr("Random variation in the spacing between copies."); objectName: "brushSpacingVariation"; width: (parent.width - (parent.columns - 1) * parent.columnSpacing) / parent.columns; label: qsTr("Spacing ±"); labelWidth: 96; from: 0; to: 100; decimals: 0; stepSize: 1; suffix: "%"; value: Math.round((root.settings.spacingVariation || 0) * 100); onEditingFinished: v => root.edited("spacingVariation", v / 100) }
        SliderField { tip: qsTr("Random spread across the path, either side of it."); objectName: "brushScatter"; width: (parent.width - (parent.columns - 1) * parent.columnSpacing) / parent.columns; label: qsTr("Across ±"); labelWidth: 96; from: 0; to: 500; decimals: 0; stepSize: 1; suffix: "%"; value: Math.round((root.settings.scatter || 0) * 100); onEditingFinished: v => root.edited("scatter", v / 100) }
        SliderField { tip: qsTr("Random variation in the rotation of each copy."); objectName: "brushRotationVariation"; width: (parent.width - (parent.columns - 1) * parent.columnSpacing) / parent.columns; label: qsTr("Rotation ±"); labelWidth: 96; from: 0; to: 180; decimals: 0; stepSize: 1; suffix: "°"; value: root.settings.rotationVariation || 0; onEditingFinished: v => root.edited("rotationVariation", v) }
    }
    Row {
        width: Math.min(parent.width, 420)
        spacing: Theme.s2
        Text { width: 40; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Seed"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        ValueField { tip: qsTr("The seed of the randomness; the same seed gives the same scatter.");
            id: seedField
            objectName: "brushSeed"
            width: parent.width - 40 - shuffle.width - Theme.s2 * 2
            label: qsTr("Scatter seed"); from: 0; to: 2147483647; step: 1; decimals: 0
            value: root.settings.seed === undefined ? 1 : root.settings.seed
            onEdited: v => {
                root.edited("seed", Math.round(v))
                value = Qt.binding(() => root.settings.seed === undefined ? 1 : root.settings.seed)
            }
        }
        ToolButton { tip: qsTr("Pick a new seed for a different scatter."); id: shuffle; objectName: "brushReshuffle"; text: qsTr("Reshuffle"); showLabel: true; onClicked: root.edited("seed", (Math.round(seedField.value) + 1) % 2147483648) }
    }
    Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Across is measured in brush artwork heights. The seed keeps this arrangement when you reopen the file."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
}
