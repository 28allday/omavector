pragma ComponentBehavior: Bound
import QtQuick
import OmaVector.Ui

// The four workspaces, centred in the title bar.
Row {
    id: root
    readonly property var workspaces: ["Illustrate", "Typography", "Assets", "Export"]
    property string current: "Illustrate"
    signal activated(string name)
    spacing: 0
    Repeater {
        model: root.workspaces
        delegate: TabButton {
            required property string modelData
            text: modelData
            tip: modelData === "Illustrate" ? qsTr("Draw and edit artwork: tools, panels, colour and the canvas.")
               : modelData === "Typography" ? qsTr("Set type: character, paragraph, OpenType and glyph panels beside the same canvas.")
               : modelData === "Assets" ? qsTr("Symbols, brushes, colours, patterns, styles, templates and libraries to reuse.")
               : qsTr("Export jobs, presets and the background queue.")
            height: root.height
            checked: root.current === modelData
            fontSize: Theme.fsControl
            onClicked: root.activated(modelData)
        }
    }
}
