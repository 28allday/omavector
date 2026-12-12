import QtQuick
import OmaVector.Ui

// Illustrate: options bar | tool dock | document (canvas + swatch strip) |
// right dock. Dock geometry persists through the shell.
Item {
    id: root
    property var shell: null
    property alias canvas: docArea.canvas
    property alias textEditor: docArea.textEditor

    Column {
        anchors.fill: parent
        spacing: 0
        ContextOptionsBar { id: options; width: parent.width; shell: root.shell; canvas: docArea.canvas; visible: !root.shell.canvasOnly && backend.tool !== "brush" }
        BrushOptionsBar { id: brushOptions; width: parent.width; shell: root.shell; visible: !root.shell.canvasOnly && backend.tool === "brush" }
        Item {
            width: parent.width
            height: parent.height - (options.visible ? options.height : 0) - (brushOptions.visible ? brushOptions.height : 0)
            ToolDock {
                id: tools
                shell: root.shell; canvas: docArea.canvas
                visible: root.shell.toolDockVisible && !root.shell.canvasOnly
                anchors.left: parent.left; anchors.top: parent.top; anchors.bottom: parent.bottom
                width: visible ? implicitWidth : 0
            }
            Column {
                anchors.left: tools.right
                anchors.right: rightSplit.visible ? rightSplit.left : parent.right
                anchors.top: parent.top; anchors.bottom: parent.bottom
                spacing: 0
                DocumentArea {
                    id: docArea
                    shell: root.shell
                    width: parent.width
                    height: parent.height - (swatches.visible ? swatches.height + bottomSplit.height : 0)
                }
                SplitterHandle {
                    id: bottomSplit
                    visible: swatches.visible
                    vertical: true
                    width: parent.width; height: visible ? Theme.wSplitter : 0
                    pressed: bottomDrag.active; hovered: bottomHover.hovered
                    HoverHandler { id: bottomHover; cursorShape: Qt.SplitVCursor }
                    Tooltip { visible: bottomHover.hovered && !bottomDrag.active; detail: qsTr("Drag to resize the swatch strip.") }
                    DragHandler {
                        id: bottomDrag
                        target: null
                        xAxis.enabled: false; yAxis.enabled: true
                        property real startH: 0
                        onActiveChanged: if (active) startH = root.shell.swatchStripHeight
                        onTranslationChanged: root.shell.swatchStripHeight = Math.max(Theme.hSwatchStripMin, Math.min(Theme.hSwatchStripMax, startH - translation.y))
                    }
                }
                SwatchStrip {
                    id: swatches
                    shell: root.shell
                    visible: root.shell.swatchesVisible && !root.shell.canvasOnly
                    width: parent.width
                    height: Math.max(Theme.hSwatchStripMin, root.shell.swatchStripHeight)
                }
            }
            SplitterHandle {
                id: rightSplit
                visible: rightDock.visible
                anchors.right: rightDock.left; anchors.top: parent.top; anchors.bottom: parent.bottom
                width: Theme.wSplitter
                pressed: rightDrag.active; hovered: rightHover.hovered
                HoverHandler { id: rightHover; cursorShape: Qt.SplitHCursor }
                Tooltip { visible: rightHover.hovered && !rightDrag.active; detail: qsTr("Drag to resize the panels.") }
                DragHandler {
                    id: rightDrag
                    target: null
                    xAxis.enabled: true; yAxis.enabled: false
                    property real startW: 0
                    onActiveChanged: if (active) startW = root.shell.rightDockWidth
                    onTranslationChanged: root.shell.rightDockWidth = Math.max(Theme.wRightDockMin, Math.min(Theme.wRightDockMax, startW - translation.x))
                }
            }
            RightDock {
                id: rightDock
                shell: root.shell; canvas: docArea.canvas
                visible: root.shell.rightDockVisible && !root.shell.canvasOnly
                anchors.right: parent.right; anchors.top: parent.top; anchors.bottom: parent.bottom
                width: visible ? root.shell.rightDockWidth : 0
            }
        }
    }
}
