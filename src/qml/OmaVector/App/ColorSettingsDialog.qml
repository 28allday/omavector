pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

C.Popup {
    id: root
    modal: true; focus: true; anchors.centerIn: parent
    width: Math.min(560, parent.width - 48); height: content.implicitHeight + padding * 2
    padding: Theme.s4
    property string space: "sRGB"
    property var info: ({})
    readonly property bool isolated: backend.editingSymbol !== "" || backend.editingPattern !== "" || backend.editingClip !== ""
    onOpened: { info = backend.colorSettings; space = backend.colorProfile }
    background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }
    contentItem: Column {
        id: content; spacing: Theme.s3
        Text { text: qsTr("Colour Settings"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; color: Theme.textPrimary }
        Text { width: parent.width; text: qsTr("Oma Design v2 · OpenColorIO %1").arg(root.info.version || ""); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
        Text { visible: root.info.error !== undefined && root.info.error !== ""; width: parent.width; text: root.info.error || ""; wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.warning }
        Text { visible: root.info.config === "oma-design-v1"; width: parent.width; text: qsTr("Moving from v1 to v2 changes blending and gradients to linear light. They may look brighter. Your editable colour numbers stay the same, and you can undo this change."); wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.warning }
        Text { visible: root.isolated; width: parent.width; text: qsTr("Finish editing the symbol, pattern or mask before changing document colour settings."); wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.warning }
        ComboField { tip: qsTr("The RGB space your colour numbers mean: sRGB, Display P3 or Adobe RGB. Numbers stay; appearance can change."); objectName: "colorWorkingSpace"; width: parent.width; caption: qsTr("Working space"); model: backend.colorProfiles; currentIndex: model.indexOf(root.space); onActivated: i => root.space = model[i] }
        Text { width: parent.width; text: qsTr("Assigning a working space keeps your RGB and hex numbers. It changes what those numbers mean and may change the artwork’s appearance. Undo restores the previous setting."); wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
        Text { width: parent.width; text: qsTr("Images use their embedded ICC profiles; untagged images use sRGB. Compositing uses linear RGB. The accelerated canvas uses 16-bit floating-point surfaces; CPU rendering and image processing use 32-bit floating point. The canvas shows a managed sRGB preview. Soft proofing changes the preview only."); wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
        Text { width: parent.width; text: qsTr("PNG, JPEG and WebP export let you choose an output space. PDF carries the document’s linear RGB profile. The configuration version is saved with the document."); wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
        ComboField { tip: qsTr("The CMYK ICC profile behind the CMYK tab, the CMYK soft proof and CMYK PDF output.");
            objectName: "printProfile"; width: parent.width; caption: qsTr("Press profile — CMYK fields, soft proof and CMYK PDF")
            model: [qsTr("Automatic — %1").arg(backend.printProfiles.length ? backend.printProfiles[0].name : qsTr("built-in formula"))].concat(backend.printProfiles.map(p => p.name))
            currentIndex: { const i = backend.printProfiles.findIndex(p => p.path === backend.printProfile); return i < 0 ? 0 : i + 1 }
            onActivated: i => backend.printProfile = i === 0 ? "" : backend.printProfiles[i - 1].path
        }
        ComboField { tip: qsTr("How colours that the press cannot print are brought into CMYK. Relative colorimetric keeps printable colours exact; perceptual squeezes the whole range to keep smooth gradations.");
            objectName: "printIntent"; width: parent.width; caption: qsTr("Rendering intent — into CMYK")
            model: backend.printIntents
            currentIndex: backend.printIntent
            onActivated: i => backend.printIntent = i
        }
        Text { width: parent.width; text: qsTr("CMYK ICC profiles are read from ~/.local/share/color/icc, /usr/share/color/icc and Ghostscript's folder. The press profile and rendering intent are preferences, applied at once, not part of the document. The gamut warning always measures what the press can hold."); wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        Row {
            anchors.right: parent.right; spacing: Theme.s2
            ToolButton { tip: qsTr("Close without changing colour settings."); objectName: "colorSettingsClose"; text: qsTr("Cancel"); showLabel: true; onClicked: root.close() }
            ToolButton { tip: qsTr("Apply the working space to the document; undo restores the previous one."); objectName: "colorSettingsApply"; text: root.info.error ? qsTr("Use Oma Design v2") : qsTr("Apply"); showLabel: true; enabled: !root.isolated && backend.colorProfiles.indexOf(root.space) >= 0; onClicked: if (backend.applyColorSettings(root.space)) root.close() }
        }
    }
}
