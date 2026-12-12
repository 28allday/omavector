pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import OmaVector.Illustrate

// Glyphs: what the selected font has, by block, searchable;
// a click appends the glyph to the selected text. Recently used glyphs
// stay at the top.
Item {
    id: root
    property var workspace: null
    property var onInsertCallback: null
    property string section: "Basic Latin"
    property string filter: ""
    property string customFamily: ""
    property string hoveredGlyph: ""
    property var recent: []
    readonly property var allFamilies: backend.fontFamilies()
    readonly property string family: root.customFamily !== "" ? root.customFamily : (backend.selectionIsText ? backend.selectionFontFamily : Theme.fontFamily)
    readonly property var glyphs: backend.glyphs(root.family, root.section, root.filter)
    readonly property var alternates: backend.glyphAlternates(root.family, root.hoveredGlyph !== "" ? root.hoveredGlyph : (root.recent.length > 0 ? root.recent[0] : "f"))

    function insert(g) {
        if (root.onInsertCallback) root.onInsertCallback(g)
        else backend.insertGlyphAt(g)
        const r = root.recent.filter(x => x !== g); r.unshift(g)
        root.recent = r.slice(0, 16)
    }

    Column {
        anchors.fill: parent
        spacing: 0
        Rectangle {
            width: parent.width; height: Theme.hContextBar * 2
            color: Theme.panelBg
            Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
            Column {
                anchors.fill: parent
                anchors.leftMargin: Theme.s2; anchors.rightMargin: Theme.s2
                anchors.topMargin: 3
                spacing: 3
                Row {
                    width: parent.width
                    spacing: Theme.s2
                    ComboField {
                        objectName: "glyphFontFamily"
                        tip: qsTr("Font family to browse in the Glyphs panel; follows the selected text by default.")
                        anchors.verticalCenter: parent.verticalCenter
                        width: Math.max(120, parent.width - 78)
                        model: [qsTr("Selected Font")].concat(root.allFamilies)
                        currentIndex: root.customFamily === "" ? 0 : Math.max(0, model.indexOf(root.customFamily))
                        onActivated: i => root.customFamily = i <= 0 ? "" : model[i]
                    }
                    ToolButton {
                        objectName: "glyphResetFont"
                        tip: qsTr("Reset the Glyphs panel font to follow the selected text object.")
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("Auto"); showLabel: true
                        enabled: root.customFamily !== ""
                        onClicked: root.customFamily = ""
                    }
                }
                Row {
                    width: parent.width
                    spacing: Theme.s2
                    ComboField { objectName: "glyphSection"; tip: qsTr("Which block of the font to show."); anchors.verticalCenter: parent.verticalCenter; width: 144; model: backend.glyphSections(); currentIndex: Math.max(0, model.indexOf(root.section)); onActivated: i => root.section = model[i] }
                    SearchField { objectName: "glyphSearch"; tip: qsTr("Search every block by character name, character or code point, such as arrow, alpha or U+00E9."); anchors.verticalCenter: parent.verticalCenter; width: Math.max(80, parent.width - 152); placeholder: qsTr("Name or U+…"); onTextChanged: root.filter = text }
                }
            }
        }
        Text {
            x: Theme.s2; topPadding: Theme.s1
            width: parent.width - Theme.s2 * 2
            elide: Text.ElideRight
            text: root.hoveredGlyph !== "" ? backend.glyphName(root.hoveredGlyph) : qsTr("%1 · %2 glyphs").arg(root.family).arg(root.glyphs.length)
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted
        }
        Row {
            visible: root.alternates.length > 0
            width: parent.width - Theme.s2 * 2
            x: Theme.s2
            spacing: 2
            topPadding: 2
            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Alt:"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted; rightPadding: 2 }
            Repeater {
                model: root.alternates.slice(0, 8)
                Rectangle {
                    required property string modelData
                    width: 24; height: 24; radius: Theme.rControl
                    color: altHover.hovered ? Theme.hovered(Theme.panelRaised) : Theme.controlBg
                    border.width: Theme.hairline; border.color: altHover.hovered ? Theme.accent : Theme.border
                    Text { anchors.centerIn: parent; text: parent.modelData; font.family: root.family; font.pixelSize: 14; color: Theme.textPrimary }
                    HoverHandler { id: altHover; onHoveredChanged: if (hovered) root.hoveredGlyph = parent.modelData }
                    TapHandler { onTapped: root.insert(parent.modelData) }
                    Tooltip { visible: altHover.hovered; detail: backend.glyphName(parent.modelData) }
                }
            }
        }
        Flow {
            visible: root.recent.length > 0
            width: parent.width - Theme.s2 * 2
            x: Theme.s2
            spacing: 2
            topPadding: Theme.s1
            Repeater {
                model: root.recent
                Rectangle {
                    required property string modelData
                    width: 28; height: 28; radius: Theme.rControl
                    color: recentHover.hovered ? Theme.hovered(Theme.panelRaised) : Theme.controlBg
                    border.width: Theme.hairline; border.color: Theme.accent
                    Text { anchors.centerIn: parent; text: parent.modelData; font.family: root.family; font.pixelSize: 16; color: Theme.textPrimary }
                    HoverHandler { id: recentHover; onHoveredChanged: if (hovered) root.hoveredGlyph = parent.modelData }
                    TapHandler { onTapped: root.insert(parent.modelData) }
                    Tooltip { visible: recentHover.hovered; detail: qsTr("A glyph you used recently; click inserts it again.") }
                }
            }
        }
        Rectangle { visible: root.recent.length > 0 || root.alternates.length > 0; width: parent.width; height: Theme.hairline; color: Theme.border }
        GridView {
            id: grid
            objectName: "glyphGrid"
            width: parent.width
            height: Math.max(60, parent.height - Theme.hContextBar * 2 - 24 - (root.alternates.length > 0 ? 28 : 0) - (root.recent.length > 0 ? 38 : 0))
            clip: true
            cellWidth: 36; cellHeight: 40
            model: root.glyphs
            C.ScrollBar.vertical: ScrollBar {}
            delegate: Item {
                id: cell
                required property string modelData
                width: grid.cellWidth; height: grid.cellHeight
                Rectangle {
                    anchors.fill: parent; anchors.margins: 1
                    radius: Theme.rControl
                    color: cellHover.hovered ? Theme.hovered(Theme.panelRaised) : "transparent"
                    border.width: Theme.hairline; border.color: cellHover.hovered ? Theme.accent : Theme.border
                    Text { anchors.centerIn: parent; anchors.verticalCenterOffset: -3; text: cell.modelData; font.family: root.family; font.pixelSize: 18; color: Theme.textPrimary }
                    Text { anchors.bottom: parent.bottom; anchors.bottomMargin: 1; anchors.horizontalCenter: parent.horizontalCenter; text: cell.modelData.codePointAt(0).toString(16).toUpperCase().padStart(4, "0"); font.family: Theme.monoFamily; font.pixelSize: 7; color: Theme.textMuted }
                }
                HoverHandler { id: cellHover; onHoveredChanged: if (hovered) root.hoveredGlyph = cell.modelData }
                TapHandler { onTapped: root.insert(cell.modelData) }
                Tooltip { text: backend.selectionIsText ? qsTr("Insert %1").arg(backend.glyphName(cell.modelData)) : qsTr("Select a text object first"); visible: cellHover.hovered }
            }
        }
    }
}
