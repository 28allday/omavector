import QtQuick
import OmaVector.Ui

Column {
    id: root
    padding: Theme.s2
    spacing: Theme.s1
    property int alignMode: 0 // 0 = Selection, 1 = Key Object, 2 = Artboard
    Text { text: qsTr("Align Objects"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
    Row {
        spacing: Theme.s1
        Repeater {
            model: [["align-start-horizontal", "left", qsTr("Left"), qsTr("Line the left edges up.")], ["align-center-horizontal", "hcenter", qsTr("Horizontal centre"), qsTr("Line the centres up left to right.")], ["align-end-horizontal", "right", qsTr("Right"), qsTr("Line the right edges up.")],
                    ["align-start-vertical", "top", qsTr("Top"), qsTr("Line the top edges up.")], ["align-center-vertical", "vcenter", qsTr("Vertical centre"), qsTr("Line the centres up top to bottom.")], ["align-end-vertical", "bottom", qsTr("Bottom"), qsTr("Line the bottom edges up.")]]
            IconButton {
                required property var modelData
                tip: modelData[3]; flat: false; iconName: modelData[0]; text: modelData[2]
                enabled: backend.selectedCount > 0
                onClicked: {
                    if (root.alignMode === 1 && backend.selectedCount > 1) backend.alignToKey(modelData[1])
                    else backend.align(modelData[1], root.alignMode === 2 || backend.selectedCount === 1)
                }
            }
        }
    }
    Text { topPadding: Theme.s1; text: qsTr("Distribute & Spacing"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
    Row {
        spacing: Theme.s1
        IconButton { tip: qsTr("Space the objects evenly across; needs three or more."); flat: false; iconName: "align-horizontal-distribute-center"; text: qsTr("Horizontal centres"); enabled: backend.selectedCount > 2; onClicked: backend.distribute("h") }
        IconButton { tip: qsTr("Space the objects evenly down; needs three or more."); flat: false; iconName: "align-vertical-distribute-center"; text: qsTr("Vertical centres"); enabled: backend.selectedCount > 2; onClicked: backend.distribute("v") }
        ValueField { id: distGap; objectName: "alignSpacingGap"; width: 84; label: qsTr("Gap"); suffix: " px"; decimals: 1; step: 2; from: -500; to: 5000; value: 16; tip: qsTr("Exact gap in pixels for horizontal or vertical spacing distribution.") }
        ToolButton { objectName: "distGapH"; text: qsTr("H"); showLabel: true; enabled: backend.selectedCount >= 2; tip: qsTr("Distribute selected objects horizontally with the exact pixel gap."); onClicked: { distGap.finishEditing(); backend.distributeSpacing("h", distGap.value) } }
        ToolButton { objectName: "distGapV"; text: qsTr("V"); showLabel: true; enabled: backend.selectedCount >= 2; tip: qsTr("Distribute selected objects vertically with the exact pixel gap."); onClicked: { distGap.finishEditing(); backend.distributeSpacing("v", distGap.value) } }
    }
    Row {
        spacing: Theme.s1
        SegmentedControl {
            objectName: "alignModeControl"
            tips: [qsTr("Line objects up against each other."), qsTr("Anchor alignment and spacing to a fixed Key Object."), qsTr("Line objects up against the artboard.")]
            tip: qsTr("Align to the selection, a Key Object, or the artboard.")
            anchors.verticalCenter: parent.verticalCenter
            labels: [qsTr("Selection"), qsTr("Key"), qsTr("Artboard")]
            currentIndex: root.alignMode
            onActivated: i => {
                root.alignMode = i
                if (i === 1 && backend.keyObjectId === "" && backend.selectedCount > 0) backend.setSelectionAsKeyObject()
                else if (i !== 1 && backend.keyObjectId !== "") backend.clearKeyObject()
            }
        }
        ToolButton {
            objectName: "alignSetKeyButton"
            visible: root.alignMode === 1
            text: backend.keyObjectId !== "" ? qsTr("Key Set") : qsTr("Set Key")
            showLabel: true
            checked: backend.keyObjectId !== ""
            enabled: backend.selectedCount > 0
            tip: qsTr("Lock the primary selected object as the immovable Key Object.")
            onClicked: backend.setSelectionAsKeyObject()
        }
    }
}
