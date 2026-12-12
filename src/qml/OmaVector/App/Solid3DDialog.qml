pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

C.Popup {
    id: root
    objectName: "solid3DDialog"
    width: Math.min(380, parent.width - 32)
    height: Math.min(740, parent.height - 96)
    x: parent.width - width - 12
    y: 80
    padding: Theme.s3
    focus: true
    closePolicy: C.Popup.CloseOnEscape
    readonly property var settings: backend.solid3DSettings
    background: Rectangle { color: Theme.panelBg; border.width: 1; border.color: Theme.border; radius: Theme.rPanel }
    contentItem: C.ScrollView {
        clip: true
        contentWidth: availableWidth
        Column {
            width: parent.width
            spacing: Theme.s2
            Row {
                width: parent.width
                Text { text: qsTr("3D & Materials"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsHeading; color: Theme.textPrimary; anchors.verticalCenter: parent.verticalCenter }
                IconButton { iconName: "x"; text: qsTr("Close"); tip: qsTr("Close the 3D controls. Every completed edit can be undone."); onClicked: root.close() }
            }
            Text { width: parent.width; wrapMode: Text.WordWrap; text: backend.selectionHasSolid3D ? qsTr("The vector source is kept inside this object. Each completed edit is undoable.") : qsTr("Select a 3D object, or make one from Object > 3D & Materials."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            Column {
                width: parent.width; spacing: Theme.s2; enabled: backend.selectionHasSolid3D && backend.canMakeSolid3D
                ComboField { width: parent.width; objectName: "solid3DMode"; model: [qsTr("Extrude"), qsTr("Revolve"), qsTr("Inflate")]; currentIndex: root.settings.mode; tip: qsTr("Extrude gives a shape depth; Revolve spins its profile around the left edge; Inflate rounds its front and back."); onActivated: i => backend.setSolid3DSetting("mode", i) }
                SliderField { width: parent.width; label: qsTr("Depth"); from: 0.1; to: 500; decimals: 1; value: root.settings.depth; enabled: root.settings.mode !== 1; tip: qsTr("Extrusion depth or the thickness of the inflated surface, in document units."); onEditingFinished: v => backend.setSolid3DSetting("depth", v) }
                SliderField { width: parent.width; visible: root.settings.mode === 1; label: qsTr("Sweep"); from: 1; to: 360; suffix: "°"; value: root.settings.revolve; tip: qsTr("How far the profile revolves around its vertical axis. Partial sweeps have closed end faces."); onEditingFinished: v => backend.setSolid3DSetting("revolve", v) }
                Text { text: qsTr("Rotation"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
                Repeater {
                    model: [{key: "rotateX", label: "X"}, {key: "rotateY", label: "Y"}, {key: "rotateZ", label: "Z"}]
                    delegate: SliderField {
                        required property var modelData
                        width: parent.width; objectName: "solid3D_" + modelData.key; label: modelData.label
                        from: -180; to: 180; suffix: "°"; value: root.settings[modelData.key]
                        tip: qsTr("Rotate the object around this 3D axis."); onEditingFinished: v => backend.setSolid3DSetting(modelData.key, v)
                    }
                }
                Text { text: qsTr("Material"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
                Row {
                    spacing: Theme.s1
                    Repeater {
                        model: [qsTr("Matte"), qsTr("Plastic"), qsTr("Metal"), qsTr("Clay")]
                        delegate: ToolButton { required property int index; required property string modelData; text: modelData; tip: qsTr("Apply this material's roughness, metallic response and surface texture."); onClicked: backend.setSolid3DMaterial(index) }
                    }
                }
                Row {
                    spacing: Theme.s1
                    ToolButton { objectName: "solid3DGlass"; text: qsTr("Glass"); showLabel: true; tip: qsTr("High-gloss specular glass material preset."); onClicked: backend.setSolid3DExtraMaterial(0) }
                    ToolButton { objectName: "solid3DBrushed"; text: qsTr("Brushed Metal"); showLabel: true; tip: qsTr("Anisotropic banded brushed metal preset."); onClicked: backend.setSolid3DExtraMaterial(1) }
                }
                ComboField {
                    objectName: "solid3DMapArt"
                    width: parent.width
                    caption: qsTr("Map Art")
                    tip: qsTr("Project a document symbol onto this 3D object's lit surface.")
                    readonly property var symIds: [""].concat((backend.documentSymbols || []).map(s => s.id))
                    model: [qsTr("None")].concat((backend.documentSymbols || []).map(s => s.name))
                    currentIndex: Math.max(0, symIds.indexOf(backend.selectionSolid3DMapSymbol))
                    onActivated: i => backend.setSolid3DMapSymbol(symIds[i] || "")
                }
                SliderField { width: parent.width; label: qsTr("Roughness"); from: 5; to: 100; suffix: "%"; value: root.settings.roughness * 100; tip: qsTr("Low roughness makes a tight highlight; high roughness makes a matte surface."); onEditingFinished: v => backend.setSolid3DSetting("roughness", v / 100) }
                SliderField { width: parent.width; label: qsTr("Metallic"); from: 0; to: 100; suffix: "%"; value: root.settings.metallic * 100; tip: qsTr("Mix between a diffuse surface and a coloured metallic highlight."); onEditingFinished: v => backend.setSolid3DSetting("metallic", v / 100) }
                ComboField { width: parent.width; model: [qsTr("Plain surface"), qsTr("Fine grain"), qsTr("Bands")]; currentIndex: root.settings.texture; tip: qsTr("Add a procedural surface texture to the material."); onActivated: i => backend.setSolid3DSetting("texture", i) }
                Text { text: qsTr("Lighting"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
                Row {
                    spacing: Theme.s1
                    ToolButton { objectName: "solid3DLightStudio"; text: qsTr("Studio"); showLabel: true; tip: qsTr("Balanced 3/4 studio key and fill lighting."); onClicked: backend.setSolid3DLightingPreset(0) }
                    ToolButton { objectName: "solid3DLightDramatic"; text: qsTr("Dramatic"); showLabel: true; tip: qsTr("Low raking rim light with deep shadow contrast."); onClicked: backend.setSolid3DLightingPreset(1) }
                    ToolButton { objectName: "solid3DLightSoft"; text: qsTr("Soft Top"); showLabel: true; tip: qsTr("Soft overhead diffused lighting."); onClicked: backend.setSolid3DLightingPreset(2) }
                }
                SliderField { width: parent.width; label: qsTr("Direction"); from: -180; to: 180; suffix: "°"; value: root.settings.lightAzimuth; tip: qsTr("Move the light around the object."); onEditingFinished: v => backend.setSolid3DSetting("lightAzimuth", v) }
                SliderField { width: parent.width; label: qsTr("Elevation"); from: 0; to: 90; suffix: "°"; value: root.settings.lightElevation; tip: qsTr("Raise the light above the object."); onEditingFinished: v => backend.setSolid3DSetting("lightElevation", v) }
                SliderField { width: parent.width; label: qsTr("Intensity"); from: 0; to: 200; suffix: "%"; value: root.settings.intensity * 100; tip: qsTr("Brightness of the directional light."); onEditingFinished: v => backend.setSolid3DSetting("intensity", v / 100) }
                SliderField { width: parent.width; label: qsTr("Ambient"); from: 0; to: 100; suffix: "%"; value: root.settings.ambient * 100; tip: qsTr("Soft light on surfaces facing away from the directional light."); onEditingFinished: v => backend.setSolid3DSetting("ambient", v / 100) }
                Row {
                    spacing: Theme.s2
                    ToolButton { text: qsTr("Release"); tip: qsTr("Restore the original vector artwork and remove the 3D rendering."); onClicked: { backend.releaseSolid3D(); root.close() } }
                    ToolButton { text: qsTr("Expand"); tip: qsTr("Keep the rendered image and remove its editable 3D source and settings."); onClicked: { backend.expandSolid3D(); root.close() } }
                }
            }
        }
    }
}
