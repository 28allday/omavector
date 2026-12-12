pragma ComponentBehavior: Bound
import QtQuick
import OmaVector.Ui

// The strip under the title bar in Typography: the essentials of the
// selected text in one row — family, weight, size, leading, tracking,
// alignment, case, and the variable axes the font actually has.
Rectangle {
    id: root
    objectName: "typeOptionsBar"
    property var shell: null
    property var workspace: null
    // One text object or several; the fields show the first one and changes go to all.
    readonly property bool hasText: backend.selectionAllText === undefined ? backend.selectionIsText : backend.selectionAllText
    readonly property var axes: backend.fontAxes(backend.selectionFontFamily)
    implicitHeight: Theme.hContextBar
    color: Theme.panelBg
    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }

    ScrollStrip {
        objectName: "typeOptionsStrip"
        label: qsTr("Typography options")
        anchors.fill: parent
        contentWidth: row.implicitWidth
        Row {
            id: row
            height: parent.height
            spacing: Theme.s2
            leftPadding: Theme.s3
            Text { anchors.verticalCenter: parent.verticalCenter; width: 72; text: root.hasText ? qsTr("Type") : backend.toolLabel; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary; elide: Text.ElideRight }
            ToolButton { tip: qsTr("Every font the document uses, with missing faces and replacements."); objectName: "documentFontsButton"; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Fonts…"); showLabel: true; onClicked: root.shell.openDocumentFonts() }
            Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }

            ComboField { tip: qsTr("The font family of the selected text."); Accessible.name: qsTr("Font family");
                anchors.verticalCenter: parent.verticalCenter
                width: 190
                enabled: root.hasText
                model: backend.fontFamilies()
                currentIndex: model.indexOf(backend.selectionFontFamily)
                displayText: backend.selectionFontFamily
                onActivated: i => backend.selectionFontFamily = model[i]
            }
            ComboField { tip: qsTr("The weight or style within the family."); Accessible.name: qsTr("Font weight");
                anchors.verticalCenter: parent.verticalCenter
                width: 96
                enabled: root.hasText
                model: ["100", "200", "300", "400", "500", "600", "700", "800", "900"]
                currentIndex: Math.max(0, model.indexOf(String(Math.round(backend.selectionFontWeight / 100) * 100)))
                onActivated: i => backend.selectionFontWeight = parseInt(model[i])
            }
            IconButton { tip: qsTr("Italic on or off."); anchors.verticalCenter: parent.verticalCenter; iconName: "type"; text: qsTr("Italic"); enabled: root.hasText; checked: backend.selectionItalic; onClicked: backend.selectionItalic = !backend.selectionItalic }
            ValueField { tip: qsTr("Font size in pixels."); anchors.verticalCenter: parent.verticalCenter; width: 116; enabled: root.hasText; showLabel: true; label: qsTr("Size"); suffix: " px"; decimals: 1; step: 1; from: 1; to: 2000; value: backend.selectionFontSize; onEdited: v => backend.selectionFontSize = v }
            ValueField { tip: qsTr("Leading: the distance from one baseline to the next."); anchors.verticalCenter: parent.verticalCenter; width: 116; enabled: root.hasText; showLabel: true; label: qsTr("Lead"); suffix: " px"; decimals: 1; step: 1; from: 0; to: 4000; value: backend.selectionLeading > 0 ? backend.selectionLeading : backend.selectionAutoLeading; onEdited: v => backend.selectionLeading = v }
            ValueField { tip: qsTr("Tracking: extra space between every letter."); anchors.verticalCenter: parent.verticalCenter; width: 116; enabled: root.hasText; showLabel: true; label: qsTr("Track"); decimals: 2; step: 0.5; from: -100; to: 500; value: backend.selectionTracking; onEdited: v => backend.selectionTracking = v }
            Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }

            Repeater {
                model: [["align-start-vertical", "left", qsTr("Align left"), qsTr("Lines start at the left edge.")], ["align-center-vertical", "center", qsTr("Align centre"), qsTr("Lines are centred.")], ["align-end-vertical", "right", qsTr("Align right"), qsTr("Lines end at the right edge.")], ["align-horizontal-justify-center", "justify", qsTr("Justify (area text)"), qsTr("Lines stretch to both edges of the frame.")]]
                IconButton { required property var modelData; tip: modelData[3]; anchors.verticalCenter: parent.verticalCenter; iconName: modelData[0]; text: modelData[2]; enabled: root.hasText && (modelData[1] !== "justify" || backend.selectionTextKind === "area"); checked: backend.selectionTextAlign === modelData[1]; onClicked: backend.selectionTextAlign = modelData[1] }
            }
            Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }
            ToolButton { tip: qsTr("Set the selected text in capitals."); anchors.verticalCenter: parent.verticalCenter; text: "TT"; showLabel: true; enabled: root.hasText; checkable: true; checked: backend.selectionCase === "uppercase"; onClicked: backend.selectionCase = backend.selectionCase === "uppercase" ? "" : "uppercase" }
            ToolButton { tip: qsTr("Underline the selected text."); anchors.verticalCenter: parent.verticalCenter; text: "U"; showLabel: true; enabled: root.hasText; checkable: true; checked: backend.selectionDecoration.indexOf("underline") >= 0; onClicked: backend.selectionDecoration = backend.selectionDecoration.indexOf("underline") >= 0 ? "" : "underline" }
            ToolButton { tip: qsTr("Open the OpenType panel: ligatures, small caps, figures and other font features."); anchors.verticalCenter: parent.verticalCenter; text: qsTr("OpenType"); showLabel: true; enabled: root.hasText; checkable: true; checked: root.workspace && root.workspace.panelTab === 2; onClicked: root.workspace.panelTab = root.workspace.panelTab === 2 ? 0 : 2 }
            Rectangle { visible: root.axes.length > 0; width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }

            // Variable axes straight from the font's fvar table.
            Repeater {
                model: root.axes.slice(0, 3)
                Row {
                    id: axisRow
                    required property var modelData
                    readonly property real current: backend.selectionAxes[modelData.tag] !== undefined ? backend.selectionAxes[modelData.tag] : (modelData.tag === "wght" ? backend.selectionFontWeight : modelData.def)
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Theme.s1
                    Text { anchors.verticalCenter: parent.verticalCenter; text: axisRow.modelData.tag; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                    SliderField { tip: qsTr("A variable-font axis; drag to change it."); anchors.verticalCenter: parent.verticalCenter; width: 150; labelWidth: 0; enabled: root.hasText; from: axisRow.modelData.min; to: axisRow.modelData.max; value: axisRow.current; decimals: 0; onEditingFinished: v => backend.setSelectionAxis(axisRow.modelData.tag, v) }
                }
            }
            Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }
            ToolButton { tip: qsTr("The kind of text object: a point, an area frame or text on a path."); anchors.verticalCenter: parent.verticalCenter; text: backend.selectionTextKind === "area" ? qsTr("Area") : backend.selectionTextKind === "path" ? qsTr("On Path") : qsTr("Point"); showLabel: true; enabled: root.hasText && backend.selectionTextKind !== "path"; shortcut: "Alt+Shift+T"; onClicked: backend.setSelectionTextKind(backend.selectionTextKind === "area" ? "point" : "area") }
            IconButton { tip: qsTr("Flow the selected text along the selected path."); anchors.verticalCenter: parent.verticalCenter; iconName: "spline"; text: qsTr("Text on Path — select one text and one path"); enabled: backend.canTextOnPath; onClicked: backend.textOnPath() }
            IconButton { tip: qsTr("Open the outline pane to see the letterforms as paths."); objectName: "optionsOutlinePane"; anchors.verticalCenter: parent.verticalCenter; iconName: "scan-line"; text: qsTr("Outline pane"); checked: root.workspace && root.workspace.outlineVisible; onClicked: root.workspace.outlineVisible = !root.workspace.outlineVisible }
        }
    }
}
