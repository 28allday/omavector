pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// Separations Preview & Ink Limit panel (View ▸ Separations Preview):
// Toggle C/M/Y/K plates, inspect peak Total Area Coverage (TAC), and click
// anywhere on the preview to sample exact CMYK ink percentages.
Item {
    id: root
    property var sampled: ({c: 0, m: 0, y: 0, k: 0, total: 0})

    Column {
        anchors.fill: parent
        anchors.margins: Theme.s2
        spacing: Theme.s2

        Toggle {
            objectName: "sepOverprintToggle"
            label: qsTr("Overprint Preview")
            checked: backend.overprintPreview
            tip: qsTr("Simulate press overprinting and spot inks on the canvas.")
            onToggled: backend.overprintPreview = checked
        }

        Grid {
            width: parent.width
            columns: 2
            columnSpacing: Theme.s2
            rowSpacing: Theme.s1
            Toggle { objectName: "sepPlateC"; label: qsTr("Cyan (C)"); checked: backend.plateCyan; tip: qsTr("Show or hide the Cyan printing plate."); onToggled: backend.plateCyan = checked }
            Toggle { objectName: "sepPlateM"; label: qsTr("Magenta (M)"); checked: backend.plateMagenta; tip: qsTr("Show or hide the Magenta printing plate."); onToggled: backend.plateMagenta = checked }
            Toggle { objectName: "sepPlateY"; label: qsTr("Yellow (Y)"); checked: backend.plateYellow; tip: qsTr("Show or hide the Yellow printing plate."); onToggled: backend.plateYellow = checked }
            Toggle { objectName: "sepPlateK"; label: qsTr("Black (K)"); checked: backend.plateBlack; tip: qsTr("Show or hide the Black printing plate."); onToggled: backend.plateBlack = checked }
        }

        Toggle {
            objectName: "sepInkLimitToggle"
            label: qsTr("Ink Limit Warning (Peak %1%)").arg(backend.separationsPeakTac)
            checked: backend.inkLimitEnabled
            tip: qsTr("Highlight regions where total CMYK ink coverage exceeds the threshold below.")
            onToggled: backend.inkLimitEnabled = checked
        }

        SliderField {
            objectName: "sepInkLimitSlider"
            width: parent.width
            label: qsTr("Limit")
            labelWidth: 44
            from: 180; to: 380; decimals: 0; suffix: "%"
            enabled: backend.inkLimitEnabled
            value: backend.inkLimitPercent
            tip: qsTr("Maximum allowable Total Area Coverage (TAC) percentage before highlighting.")
            onEdited: v => backend.inkLimitPercent = Math.round(v)
        }

        Rectangle {
            width: parent.width
            height: 112
            radius: Theme.rControl
            color: "#ffffff"
            border.color: Theme.border
            clip: true
            Image {
                id: sepPreviewImg
                objectName: "sepPreviewImage"
                anchors.fill: parent
                anchors.margins: 4
                fillMode: Image.PreserveAspectFit
                cache: false
                source: backend.separationsPreviewUri
            }
            MouseArea {
                anchors.fill: parent
                onClicked: mouse => {
                    // The picture is the first artboard, fitted and centred inside the margins.
                    const pw = sepPreviewImg.paintedWidth, ph = sepPreviewImg.paintedHeight
                    if (pw <= 0 || ph <= 0) return
                    const fx = (mouse.x - sepPreviewImg.x - (sepPreviewImg.width - pw) / 2) / pw
                    const fy = (mouse.y - sepPreviewImg.y - (sepPreviewImg.height - ph) / 2) / ph
                    if (fx < 0 || fx > 1 || fy < 0 || fy > 1) return
                    const ab = backend.artboards && backend.artboards.length > 0 ? backend.artboards[0] : {x: 0, y: 0, width: 400, height: 300}
                    const dx = ab.x + fx * ab.width
                    const dy = ab.y + fy * ab.height
                    root.sampled = backend.sampleInkAt(dx, dy)
                }
            }
        }

        Row {
            width: parent.width
            spacing: Theme.s2
            Text {
                width: parent.width - 78
                anchors.verticalCenter: parent.verticalCenter
                text: qsTr("C:%1% M:%2% Y:%3% K:%4% · %5%").arg(root.sampled.c).arg(root.sampled.m).arg(root.sampled.y).arg(root.sampled.k).arg(root.sampled.total)
                font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel
                color: root.sampled.total > backend.inkLimitPercent ? Theme.danger : Theme.textSecondary
            }
            ToolButton {
                objectName: "sepRefresh"
                width: 72
                text: qsTr("Refresh")
                showLabel: true
                tip: qsTr("Re-render the CMYK plate preview from the current artwork.")
                onClicked: backend.refreshSeparationsPreview()
            }
        }
    }
}
