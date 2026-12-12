pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// Object ▸ Transform ▸ Transform Each…
C.Popup {
    id: root
    modal: true
    focus: true
    anchors.centerIn: parent
    width: Math.min(440, parent.width - 48)
    padding: Theme.s4
    closePolicy: C.Popup.CloseOnEscape

    onOpened: {
        teScaleX.value = 100; teScaleY.value = 100
        teMoveX.value = 0; teMoveY.value = 0
        teAngle.value = 0
        teRefX.checked = false; teRefY.checked = false
        teRandom.checked = false; teSeed.value = 1
    }

    background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }

    contentItem: ColumnLayout {
        spacing: Theme.s2
        Text {
            text: qsTr("Transform Each")
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; font.weight: Theme.wHeading
            color: Theme.textPrimary
        }
        Text {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: qsTr("Scale, move, rotate or reflect every selected object independently around its own centre.")
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
        }
        Grid {
            columns: 2; columnSpacing: Theme.s2; rowSpacing: Theme.s2
            ValueField { id: teScaleX; objectName: "teScaleX"; width: 184; label: qsTr("Scale X"); suffix: "%"; from: 1; to: 1000; decimals: 1; value: 100; tip: qsTr("Horizontal scale percentage for each object.") }
            ValueField { id: teScaleY; objectName: "teScaleY"; width: 184; label: qsTr("Scale Y"); suffix: "%"; from: 1; to: 1000; decimals: 1; value: 100; tip: qsTr("Vertical scale percentage for each object.") }
            ValueField { id: teMoveX; objectName: "teMoveX"; width: 184; label: qsTr("Move X"); suffix: " px"; from: -5000; to: 5000; decimals: 1; value: 0; tip: qsTr("Horizontal offset for each object.") }
            ValueField { id: teMoveY; objectName: "teMoveY"; width: 184; label: qsTr("Move Y"); suffix: " px"; from: -5000; to: 5000; decimals: 1; value: 0; tip: qsTr("Vertical offset for each object.") }
            ValueField { id: teAngle; objectName: "teAngle"; width: 184; label: qsTr("Rotate"); suffix: "°"; from: -360; to: 360; decimals: 1; value: 0; tip: qsTr("Rotation angle around each object's own centre.") }
            ValueField { id: teSeed; objectName: "teSeed"; width: 184; label: qsTr("Seed"); from: 1; to: 9999; decimals: 0; value: 1; enabled: teRandom.checked; tip: qsTr("Deterministic seed for Random variation.") }
        }
        Row {
            spacing: Theme.s3
            Toggle { id: teRefX; objectName: "teRefX"; label: qsTr("Reflect X"); tip: qsTr("Flip each object horizontally around its own centre.") }
            Toggle { id: teRefY; objectName: "teRefY"; label: qsTr("Reflect Y"); tip: qsTr("Flip each object vertically around its own centre.") }
            Toggle { id: teRandom; objectName: "teRandom"; label: qsTr("Random"); tip: qsTr("Randomly vary each object between identity and the target values.") }
        }
        Row {
            Layout.alignment: Qt.AlignRight
            spacing: Theme.s2
            ToolButton { objectName: "teCancel"; text: qsTr("Cancel"); showLabel: true; tip: qsTr("Close without transforming."); onClicked: root.close() }
            ToolButton {
                objectName: "teApply"
                text: qsTr("Apply")
                showLabel: true
                checked: true
                enabled: backend.selectedCount > 0
                tip: qsTr("Transform each selected object in one undo step.")
                onClicked: {
                    teScaleX.finishEditing(); teScaleY.finishEditing(); teMoveX.finishEditing(); teMoveY.finishEditing(); teAngle.finishEditing(); teSeed.finishEditing()
                    backend.transformEach(teScaleX.value, teScaleY.value, teMoveX.value, teMoveY.value, teAngle.value, teRefX.checked, teRefY.checked, teRandom.checked, Math.round(teSeed.value))
                    root.close()
                }
            }
        }
    }
}
