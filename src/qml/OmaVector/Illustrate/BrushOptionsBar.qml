import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// Paintbrush defaults are independent of the selection left by a stroke.
Rectangle {
    id: root
    objectName: "brushOptionsBar"
    property var shell: null
    property bool variationOpen: false
    property int revision: 0
    property string previewSource: ""
    readonly property var brush: backend.currentBrush
    readonly property bool plain: !brush.kind
    readonly property bool scatter: brush.kind === "scatter"
    readonly property bool bristle: brush.kind === "bristle"
    property var symbols: []
    property var presets: []
    readonly property bool available: plain || bristle || symbols.some(s => s.id === brush.symbol)
    readonly property string presetName: (revision, backend.currentBrushPreset())
    implicitHeight: content.implicitHeight + Theme.s2 * 2
    color: Theme.panelBg
    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: Theme.hairline; color: Theme.border }
    Connections {
        target: backend
        function onPrefsChanged() { root.revision++ }
        function onStructureChanged() { root.revision++; root.refreshChoices() }
        function onAppearanceChanged() { root.revision++ }
    }
    function refreshChoices() {
        if (!visible) return
        const choices = backend.brushToolChoices()
        // Keep ComboBox models stable while drawing and transforming artwork.
        if (JSON.stringify(symbols) !== JSON.stringify(choices.symbols)) symbols = choices.symbols
        if (JSON.stringify(presets) !== JSON.stringify(choices.presets)) presets = choices.presets
    }
    Component.onCompleted: { refreshChoices(); previewTimer.restart() }
    onVisibleChanged: { refreshChoices(); previewTimer.restart() }
    onRevisionChanged: if (visible) previewTimer.restart()
    Timer {
        id: previewTimer
        interval: 40
        onTriggered: root.previewSource = root.visible && !root.plain ? backend.currentBrushPreview() : ""
    }
    function set(key, value) { backend.setCurrentBrushParam(key, value) }
    function chooseSource(index) {
        const source = symbols[index]
        if (!source) return
        const nextKind = (!brush.kind || brush.kind === "bristle") ? "scatter" : brush.kind
        backend.currentBrush = Object.assign({}, brush, {kind: nextKind, symbol: source.id, size: brush.kind === "bristle" ? 1.0 : (brush.size || 1.0), spacing: brush.kind === "bristle" ? 1.0 : (brush.spacing || 1.0), rotation: brush.kind === "bristle" ? 0.0 : (brush.rotation || 0.0)})
    }
    function chooseKind(index) {
        if (index === 0) { backend.currentBrush = {}; return }
        if (index === 4) {
            backend.currentBrush = {
                kind: "bristle", symbol: "",
                size: bristle ? (brush.size || 14) : 14,
                spacing: bristle ? (brush.spacing || 9) : 9,
                rotation: bristle ? (brush.rotation || 52) : 52,
                seed: bristle ? (brush.seed || 2) : 2
            }
            return
        }
        const symbol = brush.symbol || (symbols.length ? symbols[0].id : "")
        if (symbol) backend.currentBrush = Object.assign({}, brush, {kind: ["", "scatter", "art", "pattern"][index], symbol: symbol, size: bristle ? 1.0 : (brush.size || 1.0), spacing: bristle ? 1.0 : (brush.spacing || 1.0), rotation: bristle ? 0.0 : (brush.rotation || 0.0)})
    }
    ColorPopup { id: inkPopup; objectName: "toolBrushColorPopup"; target: "brush"; parent: ink; y: ink.height + Theme.s1 }
    Column {
        id: content
        x: Theme.s3; y: Theme.s2; width: parent.width - Theme.s3 * 2
        spacing: Theme.s2
        Flow {
            width: parent.width; spacing: Theme.s2
            Text { height: Theme.hControl; verticalAlignment: Text.AlignVCenter; text: qsTr("Paintbrush"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
            ComboField { tip: qsTr("The brush preset to paint with, or a plain stroke.");
                objectName: "toolBrushPreset"; width: 190
                Accessible.name: qsTr("Brush preset")
                model: [qsTr("Plain stroke")].concat(root.presets.map(p => p.name + (p.available ? "" : qsTr(" · missing"))))
                currentIndex: root.plain ? 0 : root.presetName !== "" ? root.presets.findIndex(p => p.name === root.presetName) + 1 : -1
                displayText: root.plain ? qsTr("Plain stroke") : root.presetName || qsTr("Custom brush")
                onActivated: i => {
                    if (i === 0) backend.currentBrush = {}
                    else { const preset = root.presets[i - 1]; if (preset) backend.applyBrushPreset(preset.name, true) }
                    currentIndex = Qt.binding(() => root.plain ? 0 : root.presetName !== "" ? root.presets.findIndex(p => p.name === root.presetName) + 1 : -1)
                }
            }
            ComboField { tip: qsTr("The symbol the brush paints with.");
                objectName: "toolBrushSource"; visible: !root.bristle; width: 170
                Accessible.name: qsTr("Source symbol")
                model: root.symbols.map(s => s.name)
                enabled: root.symbols.length > 0
                currentIndex: root.symbols.findIndex(s => s.id === root.brush.symbol)
                displayText: root.plain ? qsTr("Choose source…") : !root.available ? qsTr("Source missing") : currentText
                onActivated: i => { root.chooseSource(i); currentIndex = Qt.binding(() => root.symbols.findIndex(s => s.id === root.brush.symbol)) }
            }
            ComboField { tip: qsTr("Plain paints a stroke; Scatter sprinkles copies of a symbol; Art stretches one copy; Pattern tiles copies; Bristle paints tapered multi-strand strokes.");
                objectName: "toolBrushKind"; width: 102
                Accessible.name: qsTr("Brush kind")
                model: [qsTr("Plain"), qsTr("Scatter"), qsTr("Art"), qsTr("Pattern"), qsTr("Bristle")]
                enabled: true
                currentIndex: Math.max(0, ["", "scatter", "art", "pattern", "bristle"].indexOf(root.brush.kind || ""))
                onActivated: i => { root.chooseKind(i); currentIndex = Qt.binding(() => Math.max(0, ["", "scatter", "art", "pattern", "bristle"].indexOf(root.brush.kind || ""))) }
            }
            Row {
                spacing: Theme.s1
                Text { height: Theme.hControl; verticalAlignment: Text.AlignVCenter; text: qsTr("Colour"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                SwatchButton { tip: qsTr("The colour new brush strokes take."); id: ink; objectName: "toolBrushColor"; swatch: backend.brushColor; size: Theme.hControl; label: qsTr("Colour for new brush strokes"); onClicked: inkPopup.open() }
            }
            ComboField { tip: qsTr("How the stroke colour tints the artwork: not at all, as tints, or by shifting its hue.");
                objectName: "toolBrushColorize"; visible: !root.plain && !root.bristle; width: 144
                Accessible.name: qsTr("Brush colourisation")
                model: [qsTr("Artwork colours"), qsTr("Tints of colour"), qsTr("Colour hue")]
                currentIndex: Math.max(0, ["", "tints", "hue"].indexOf(root.brush.colorize || ""))
                onActivated: i => { root.set("colorize", ["", "tints", "hue"][i]); currentIndex = Qt.binding(() => Math.max(0, ["", "tints", "hue"].indexOf(root.brush.colorize || ""))) }
            }
            ToolButton { tip: qsTr("Take the brush from the selected path and paint with it."); objectName: "toolBrushUseSelection"; text: qsTr("Use selected"); showLabel: true; enabled: backend.selectionHasBrush; onClicked: backend.useSelectedBrush() }
            ToolButton { tip: qsTr("Save this brush setup as a preset in the Assets workspace."); objectName: "toolBrushSave"; text: qsTr("Save preset…"); showLabel: true; enabled: !root.plain && root.available; onClicked: { saveName.text = root.presetName; savePopup.open() } }
            ToolButton { tip: qsTr("Open the brush libraries in the Assets workspace."); text: qsTr("Libraries…"); showLabel: true; onClicked: if (root.shell) { root.shell.assetCategory = "brushes"; root.shell.workspace = "Assets" } }
        }
        Flow {
            width: parent.width; spacing: Theme.s3
            Rectangle {
                visible: !root.plain; width: 156; height: 44; radius: Theme.rControl; color: "#f5f3ec"
                Image { objectName: "toolBrushPreview"; anchors.fill: parent; fillMode: Image.PreserveAspectFit; smooth: true; source: root.previewSource }
                Text { visible: !root.available; anchors.centerIn: parent; text: qsTr("Source missing"); color: "#53675f"; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
            }
            Column {
                spacing: Theme.s1
                Text { text: (root.plain || root.bristle) ? qsTr("Width") : qsTr("Size"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                ValueField { tip: qsTr("Width of the stroke, or size of each copy.");
                    objectName: "toolBrushSize"; width: 82; label: (root.plain || root.bristle) ? qsTr("Brush width") : qsTr("Brush size")
                    value: root.plain ? backend.brushWidth : root.bristle ? (root.brush.size || 14) : (root.brush.size || 1) * 100
                    from: root.plain ? .5 : root.bristle ? 2 : 1; to: root.plain ? 400 : root.bristle ? 200 : 1000; step: (root.plain || root.bristle) ? 1 : 5; decimals: 1; suffix: (root.plain || root.bristle) ? "px" : "%"
                    onEdited: v => { if (root.plain) backend.brushWidth = v; else if (root.bristle) root.set("size", v); else root.set("size", v / 100); value = Qt.binding(() => root.plain ? backend.brushWidth : root.bristle ? (root.brush.size || 14) : (root.brush.size || 1) * 100) }
                }
            }
            Column {
                visible: root.bristle; spacing: Theme.s1
                Text { text: qsTr("Bristles"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                ValueField { tip: qsTr("Number of bristle strands in each stroke."); objectName: "toolBrushBristles"; width: 68; label: qsTr("Bristle count"); value: root.brush.spacing || 9; from: 3; to: 25; step: 1; decimals: 0; onEdited: v => { root.set("spacing", Math.round(v)); value = Qt.binding(() => root.brush.spacing || 9) } }
            }
            Column {
                visible: root.bristle; spacing: Theme.s1
                Text { text: qsTr("Thickness"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                ValueField { tip: qsTr("How thick each bristle strand is relative to the brush width."); objectName: "toolBrushThickness"; width: 78; label: qsTr("Bristle thickness"); value: root.brush.rotation || 45; from: 10; to: 100; step: 5; decimals: 0; suffix: " %"; onEdited: v => { root.set("rotation", v); value = Qt.binding(() => root.brush.rotation || 45) } }
            }
            Column {
                visible: root.scatter; spacing: Theme.s1
                Text { text: qsTr("Spacing"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                ValueField { tip: qsTr("Gap between copies along the path."); objectName: "toolBrushSpacing"; width: 82; label: qsTr("Brush spacing"); value: (root.brush.spacing || 1) * 100; from: 5; to: 1000; step: 5; decimals: 1; suffix: "%"; onEdited: v => { root.set("spacing", v / 100); value = Qt.binding(() => (root.brush.spacing || 1) * 100) } }
            }
            Column {
                visible: root.scatter; spacing: Theme.s1
                Text { text: qsTr("Rotation"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                ValueField { tip: qsTr("Angle of each copy."); objectName: "toolBrushRotation"; width: 82; label: qsTr("Brush rotation"); value: root.brush.rotation || 0; from: -360; to: 360; step: 5; decimals: 1; suffix: "°"; onEdited: v => { root.set("rotation", v); value = Qt.binding(() => root.brush.rotation || 0) } }
            }
            Item { visible: root.scatter; width: alignedAlong.implicitWidth; height: 44
                Toggle { id: alignedAlong; tip: qsTr("Rotate each copy to follow the direction of the path."); objectName: "toolBrushAlong"; y: 18; label: qsTr("Follow path"); checkable: false; checked: !!root.brush.along; onClicked: root.set("along", !root.brush.along) }
            }
            Item { visible: !root.plain && !root.bristle; width: alignedFlip.implicitWidth; height: 44
                Toggle { id: alignedFlip; tip: qsTr("Mirror the copies to the other side of the path."); objectName: "toolBrushFlip"; y: 18; label: qsTr("Flip"); checkable: false; checked: !!root.brush.flip; onClicked: root.set("flip", !root.brush.flip) }
            }
            Item { visible: root.plain; width: alignedPressure.implicitWidth; height: 44
                Toggle { id: alignedPressure; tip: qsTr("Pen pressure drives the width on a tablet."); objectName: "toolBrushPressure"; y: 18; label: qsTr("Pressure"); checkable: false; checked: backend.pressureEnabled; onClicked: backend.pressureEnabled = !backend.pressureEnabled }
            }
            Column {
                Text { text: qsTr("Steady"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                ValueField { tip: qsTr("Steadies the pointer: higher smooths shaky hands but lags behind the pen."); objectName: "toolBrushSteady"; width: 62; value: backend.strokeStabilisation * 100; from: 0; to: 95; step: 5; decimals: 0; suffix: " %"; onEdited: v => backend.strokeStabilisation = v / 100 }
            }
            Item { visible: root.scatter; width: alignedVariationToggle.implicitWidth; height: 44
                ToolButton { id: alignedVariationToggle; tip: qsTr("Random variation in size, spacing, spread and rotation for scatter brushes."); objectName: "toolBrushVariationToggle"; y: 18; text: qsTr("Scatter variation"); showLabel: true; checked: root.variationOpen; onClicked: root.variationOpen = !root.variationOpen }
            }
            Text { height: 44; verticalAlignment: Text.AlignVCenter; text: root.available ? qsTr("Settings for new strokes") : qsTr("Choose an available source or preset"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: root.available ? Theme.textMuted : Theme.accent }
        }
        BrushVariationControls {
            objectName: "toolBrushVariation"
            visible: root.scatter && root.variationOpen
            width: Math.min(parent.width, 840); compact: true
            settings: root.brush
            onEdited: (key, value) => root.set(key, value)
        }
        Text { visible: root.symbols.length === 0 && !root.bristle; width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Built-in bristle presets are ready to paint with. Create a symbol from selected artwork for Scatter, Art or Pattern brushes."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
    }
    C.Popup {
        id: savePopup; objectName: "toolBrushSavePopup"
        x: Math.max(0, Math.min(root.width - width, root.width / 2)); y: root.height
        width: 320; padding: Theme.s3; modal: false; focus: true
        closePolicy: C.Popup.CloseOnEscape | C.Popup.CloseOnPressOutside
        background: Rectangle { color: Theme.panelRaised; radius: Theme.rMenu; border.width: Theme.hairline; border.color: Theme.borderStrong }
        function save() { if (backend.saveBrushPreset(saveName.text, true)) close() }
        onOpened: { saveName.forceActiveFocus(); saveName.selectAll() }
        contentItem: Column {
            spacing: Theme.s2
            Text { text: qsTr("Save Paintbrush preset"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
            C.TextField { id: saveName; objectName: "toolBrushSaveName"; width: parent.width; placeholderText: qsTr("Preset name"); color: Theme.textPrimary; font.family: Theme.fontFamily; selectByMouse: true; onAccepted: savePopup.save(); background: Rectangle { color: Theme.controlBg; radius: Theme.rControl; border.width: Theme.hairline; border.color: saveName.activeFocus ? Theme.accent : Theme.border } hoverEnabled: true; Tooltip { visible: parent.hovered && !parent.activeFocus; detail: qsTr("Name for the preset.") } }
            Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("An existing name updates that preset. Drawn strokes keep their settings."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            ToolButton { tip: qsTr("Save the preset under this name."); objectName: "toolBrushSaveConfirm"; text: qsTr("Save"); showLabel: true; enabled: saveName.text.trim() !== ""; onClicked: savePopup.save() }
        }
    }
}
