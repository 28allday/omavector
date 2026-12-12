import QtQuick
import QtQuick.Controls as C
import OmaVector.Ui

// Properties | Layers | Appearance | History on top; Pathfinder | Align |
// Transform | Artboards below; Colour at the bottom.
Rectangle {
    id: root
    property var shell: null
    property var canvas: null
    readonly property var topKeys: ["properties", "layers", "appearance", "history"]
    readonly property var lowerKeys: ["pathfinder", "align", "transform", "artboards"]
    function detached(key) { return root.shell && root.shell.detachedPanels && root.shell.detachedPanels.indexOf(key) >= 0 }
    color: Theme.panelBg
    // What a detached panel leaves behind: a line saying where it went, and the way back.
    component DetachedNote: Item {
        property string key: ""
        property string label: ""
        anchors.fill: parent
        visible: root.detached(key)
        Text { anchors.centerIn: parent; width: parent.width - Theme.s3 * 2; horizontalAlignment: Text.AlignHCenter; wrapMode: Text.WordWrap; text: qsTr("%1 is in its own window. Click here to bring it back.").arg(label); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        TapHandler { onTapped: root.shell.attachPanel(key) }
    }
    Rectangle { anchors.left: parent.left; width: Theme.hairline; height: parent.height; color: Theme.border }

    Flickable {
        objectName: "rightDockScroll"
        anchors.fill: parent
        anchors.leftMargin: Theme.hairline
        clip: true
        contentHeight: panels.height
        boundsBehavior: Flickable.StopAtBounds
        C.ScrollBar.vertical: ScrollBar {}
        Column {
            id: panels
            width: parent.width
            // Expanded tool controls can leave less height than the fixed lower
            // panels need. Scroll the dock instead of making its top pane negative.
            height: Math.max(root.height, topTabs.height + 160 + lowerTabs.height + lowerBody.height + colorHeader.height + colorBody.height)
            spacing: 0
            DockHeader {
                id: topTabs
                width: parent.width
                tabs: [qsTr("Properties"), qsTr("Layers"), qsTr("Appearance"), qsTr("History")]
                tips: [qsTr("Size, position, shape and text settings of the selection."), qsTr("Every object in the document as a tree: reorder, lock, hide, rename."), qsTr("Fills, strokes, effects, opacity and blend of the selection, and graphic styles."), qsTr("Every change as a step; click one to go back to it.")]
                currentIndex: root.shell.rightTab
                onActivated: i => root.shell.rightTab = i
                trailing: IconButton { objectName: "detachTopPanel"; iconName: "maximize-2"; text: qsTr("Open this panel in its own window"); tip: qsTr("The panel leaves the dock and floats; closing its window puts it back."); onClicked: root.shell.detachPanel(root.topKeys[root.shell.rightTab]) }
            }
            Item {
                objectName: "rightDockTop"
                width: parent.width
                height: parent.height - topTabs.height - lowerTabs.height - lowerBody.height - colorHeader.height - colorBody.height
                PropertiesPanel { anchors.fill: parent; visible: root.shell.rightTab === 0 && !root.detached("properties"); shell: root.shell; canvas: root.canvas }
                ObjectsPanel { anchors.fill: parent; visible: root.shell.rightTab === 1 && !root.detached("layers"); shell: root.shell }
                AppearancePanel { anchors.fill: parent; visible: root.shell.rightTab === 2 && !root.detached("appearance"); shell: root.shell }
                HistoryPanel { anchors.fill: parent; visible: root.shell.rightTab === 3 && !root.detached("history") }
                DetachedNote { key: root.topKeys[root.shell.rightTab] || ""; label: topTabs.tabs[root.shell.rightTab] || "" }
            }
            DockHeader {
                id: lowerTabs
                width: parent.width
                tabs: [qsTr("Pathfinder"), qsTr("Align"), qsTr("Transform"), qsTr("Artboards")]
                tips: [qsTr("Combine, cut and split overlapping shapes."), qsTr("Line objects up and space them out."), qsTr("Position, size, angle and flips by number."), qsTr("Artboards, grids and export slices.")]
                currentIndex: root.shell.lowerTab
                onActivated: i => root.shell.lowerTab = i
                trailing: IconButton { objectName: "detachLowerPanel"; iconName: "maximize-2"; text: qsTr("Open this panel in its own window"); tip: qsTr("The panel leaves the dock and floats; closing its window puts it back."); onClicked: root.shell.detachPanel(root.lowerKeys[root.shell.lowerTab]) }
            }
            Item {
                id: lowerBody
                width: parent.width
                // Sized for compact; grows with the interface density.
                height: Math.round(132 * Theme.densityScale)
                PathfinderPanel { anchors.fill: parent; visible: root.shell.lowerTab === 0 && !root.detached("pathfinder") }
                AlignPanel { anchors.fill: parent; visible: root.shell.lowerTab === 1 && !root.detached("align") }
                TransformPanel { anchors.fill: parent; visible: root.shell.lowerTab === 2 && !root.detached("transform") }
                ArtboardsPanel { anchors.fill: parent; visible: root.shell.lowerTab === 3 && !root.detached("artboards"); shell: root.shell; canvas: root.canvas }
                DetachedNote { key: root.lowerKeys[root.shell.lowerTab] || ""; label: lowerTabs.tabs[root.shell.lowerTab] || "" }
            }
            DockHeader {
                id: colorHeader
                width: parent.width
                tabs: [qsTr("Colour")]
                tips: [qsTr("Edit the fill and stroke: sliders in HSL, RGB, CMYK or Lab, gradients and meshes.")]
                currentIndex: 0
            }
            Item {
                id: colorBody
                width: parent.width
                height: colorEditor.implicitHeight + Theme.s2 * 2
                ColorEditor { id: colorEditor; objectName: "mainColorEditor"; shell: root.shell; x: Theme.s2; y: Theme.s2; width: parent.width - Theme.s2 * 2; compact: false }
            }
        }
    }
}
