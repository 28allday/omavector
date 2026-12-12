import QtQuick
import QtQuick.Window
import OmaVector.Ui

// A dock panel in a window of its own: the same panel component
// the dock shows, with the shell and canvas it needs. Closing the window
// puts the panel back in the dock.
Window {
    id: root
    property string panel: ""
    property var shell: null
    property var canvas: null
    objectName: "panelWindow:" + panel
    title: ({properties: qsTr("Properties"), layers: qsTr("Layers"), appearance: qsTr("Appearance"), history: qsTr("History"),
             pathfinder: qsTr("Pathfinder"), align: qsTr("Align"), transform: qsTr("Transform"), artboards: qsTr("Artboards")})[panel] || panel
    width: 380; height: panel === "pathfinder" || panel === "align" || panel === "transform" ? 200 : 520
    minimumWidth: 300; minimumHeight: 160
    color: Theme.panelBg
    onClosing: if (shell) shell.attachPanel(panel)
    Loader {
        anchors.fill: parent
        // Keys the panel does not use (Delete, Escape, the arrows) act on the artwork, as in the dock.
        focus: true
        Keys.forwardTo: root.canvas ? [root.canvas] : []
        sourceComponent: root.panel === "properties" ? propertiesC : root.panel === "layers" ? layersC : root.panel === "appearance" ? appearanceC : root.panel === "history" ? historyC
                       : root.panel === "pathfinder" ? pathfinderC : root.panel === "align" ? alignC : root.panel === "transform" ? transformC : root.panel === "artboards" ? artboardsC : null
    }
    Component { id: propertiesC; PropertiesPanel { shell: root.shell; canvas: root.canvas } }
    Component { id: layersC; ObjectsPanel { shell: root.shell } }
    Component { id: appearanceC; AppearancePanel { shell: root.shell } }
    Component { id: historyC; HistoryPanel {} }
    Component { id: pathfinderC; PathfinderPanel {} }
    Component { id: alignC; AlignPanel {} }
    Component { id: transformC; TransformPanel {} }
    Component { id: artboardsC; ArtboardsPanel { shell: root.shell; canvas: root.canvas } }
    TextMenu { id: textMenu }
    function showTextMenu(item, x, y) { textMenu.show(item, x, y) }
}
