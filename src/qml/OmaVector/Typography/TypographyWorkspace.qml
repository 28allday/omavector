import QtQuick
import OmaVector.Ui
import OmaVector.Illustrate

// Typography: the same document, seen through type. Options
// bar for the selected text, the tool dock and canvas, an outline pane
// that shows the selected text's glyph outlines large, and a right dock
// with Character / Paragraph / OpenType / Glyphs plus Layers. The strip
// along the bottom holds text styles and the document's swatches.
Item {
    id: root
    objectName: "typographyWorkspace"
    property var shell: null
    property alias canvas: docArea.canvas
    property alias textEditor: docArea.textEditor
    property int panelTab: 0        // Character | Paragraph | OpenType | Glyphs
    property bool outlineVisible: false
    readonly property bool outlineBesideCanvas: width - (tools.visible ? tools.width : 0) - (dock.visible ? dock.width : 0) - outline.width >= 640

    Rectangle { anchors.fill: parent; color: Theme.windowBg }

    Column {
        anchors.fill: parent
        spacing: 0
        TypeOptionsBar { id: options; width: parent.width; shell: root.shell; workspace: root; visible: !root.shell.canvasOnly }
        Item {
            width: parent.width
            height: parent.height - (options.visible ? options.height : 0)
            ToolDock {
                id: tools
                shell: root.shell; canvas: docArea.canvas
                visible: root.shell.toolDockVisible && !root.shell.canvasOnly
                anchors.left: parent.left; anchors.top: parent.top; anchors.bottom: parent.bottom
                width: visible ? implicitWidth : 0
            }
            Column {
                anchors.left: tools.right
                anchors.right: outline.visible && root.outlineBesideCanvas ? outline.left : (dock.visible ? dock.left : parent.right)
                anchors.top: parent.top; anchors.bottom: parent.bottom
                spacing: 0
                DocumentArea {
                    id: docArea
                    sessionViewKey: "typography"
                    shell: root.shell
                    width: parent.width
                    height: parent.height - (styles.visible ? styles.height : 0)
                }
                TextStylesStrip {
                    id: styles
                    shell: root.shell
                    visible: root.shell.swatchesVisible && !root.shell.canvasOnly
                    width: parent.width
                    height: 118
                }
            }
            OutlinePane {
                id: outline
                objectName: "typographyOutlinePane"
                z: 2
                visible: root.outlineVisible && !root.shell.canvasOnly && parent.width > 1100
                anchors.right: dock.visible ? dock.left : parent.right
                anchors.top: parent.top; anchors.bottom: parent.bottom
                width: visible ? Math.max(300, Math.min(420, parent.width * 0.26)) : 0
                workspace: root
            }
            Rectangle {
                id: dock
                visible: root.shell.rightDockVisible && !root.shell.canvasOnly
                anchors.right: parent.right; anchors.top: parent.top; anchors.bottom: parent.bottom
                width: visible ? root.shell.rightDockWidth : 0
                color: Theme.panelBg
                Rectangle { anchors.left: parent.left; width: Theme.hairline; height: parent.height; color: Theme.border }
                Column {
                    anchors.fill: parent
                    anchors.leftMargin: Theme.hairline
                    spacing: 0
                    DockHeader {
                        width: parent.width
                        tabs: [qsTr("Character"), qsTr("Paragraph"), qsTr("OpenType"), qsTr("Glyphs")]
                        tips: [qsTr("Font, size, leading, tracking, case and baseline of the selected text."), qsTr("Alignment, direction, indents, spacing, hyphenation, tabs and linked frames."), qsTr("Font features: ligatures, small caps, figures, alternates."), qsTr("Every glyph in the font; double-click to insert one.")]
                        currentIndex: root.panelTab
                        onActivated: i => root.panelTab = i
                    }
                    Item {
                        width: parent.width
                        height: Math.round(parent.height * 0.62) - Theme.hDockHeader
                        CharacterPanel { anchors.fill: parent; visible: root.panelTab === 0; workspace: root }
                        ParagraphPanel { anchors.fill: parent; visible: root.panelTab === 1; workspace: root }
                        OpenTypePanel { anchors.fill: parent; visible: root.panelTab === 2; workspace: root }
                        GlyphsPanel { anchors.fill: parent; visible: root.panelTab === 3; workspace: root }
                    }
                    Rectangle { width: parent.width; height: Theme.hairline; color: Theme.border }
                    DockHeader { width: parent.width; tabs: [qsTr("Layers")]; tips: [qsTr("Every object in the document as a tree.")]; currentIndex: 0 }
                    Item {
                        width: parent.width
                        height: parent.height - Math.round(parent.height * 0.62) - Theme.hDockHeader - Theme.hairline
                        ObjectsPanel { anchors.fill: parent; shell: root.shell }
                    }
                }
            }
        }
    }
}
