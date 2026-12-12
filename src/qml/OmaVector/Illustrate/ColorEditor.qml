import QtQuick
import OmaVector.Ui
import "../App/ToolShortcuts.js" as ToolShortcuts

// HSL / RGB editing of a paint: the fill, the stroke, or one
// item of the appearance stack ("extra:N"). Values commit when a slider is
// released or a field is entered so every change is one undo step.
Column {
    id: root
    property var shell: null
    property string target: shell && shell.activePaintTarget ? shell.activePaintTarget : "fill"      // fill | stroke | extra:N
    property bool compact: false
    readonly property bool isFill: target === "fill"
    readonly property bool isExtra: target.startsWith("extra:")
    readonly property bool isBrush: target === "brush"
    // paintInfo() is a call, so it is re-read whenever the appearance changes.
    property int rev: 0
    Connections { target: backend; function onAppearanceChanged() { root.rev++ } function onSelectionChanged() { root.rev++ } }
    readonly property var info: (root.rev, backend.paintInfo(root.target))
    readonly property color current: info.color
    readonly property bool none: info.none
    readonly property string kind: info.kind
    readonly property bool gradient: kind === "linear" || kind === "radial"
    readonly property bool mesh: kind === "mesh"
    readonly property string globalName: info.global || ""
    readonly property var inkChannels: info.inkChannels || []
    readonly property bool hasInks: inkChannels.length > 0
    property bool chooseInks: true
    readonly property bool editingInks: hasInks && chooseInks
    property int mode: 0                // 0 HSL, 1 RGB, 2 CMYK (press profile), 3 Lab
    width: parent ? parent.width : 300
    spacing: Theme.s1

    function selectPaintTarget(value) { if (shell) shell.activePaintTarget = value; else target = value }
    function returnCanvasFocus() { if (shell && shell.returnCanvasFocus) shell.returnCanvasFocus() }
    // "FF8800", "#FF8800" and the short form "F80" all mean the same colour.
    function parseHex(t) {
        let h = t.charAt(0) === "#" ? t.substr(1) : t
        if (h.length === 3) h = h[0] + h[0] + h[1] + h[1] + h[2] + h[2]
        return h.length === 6 ? "#" + h.toUpperCase() : ""
    }
    function shown(c) { return (backend.colorProfile, backend.displayColor(c)) }
    function apply(c) { backend.setPaintColor(root.target, c) }
    function hex(c) { return "#" + Qt.rgba(c.r, c.g, c.b, 1).toString().substr(1, 6).toUpperCase() }
    // Print numbers follow the working space and the press profile.
    function ink() { return (backend.printProfile, backend.colorProfile, backend.colorToCmyk(root.current)) }
    function withInk(ch, v) { const i = ink(); i[ch] = v; return backend.colorFromCmyk(i.c, i.m, i.y, i.k) }
    function lab() { return (backend.colorProfile, backend.colorToLab(root.current)) }
    function withLab(ch, v) { const l = lab(); l[ch] = v; return backend.colorFromLab(l.l, l.a, l.b) }

    Row {
        width: parent.width
        spacing: Theme.s2
        SegmentedControl { visible: !root.editingInks; tips: [qsTr("Hue, saturation and lightness."), qsTr("Red, green and blue, 0 to 255."), qsTr("Ink percentages through the press profile in Colour Settings."), qsTr("CIE L*a*b*: lightness, green–red, blue–yellow.")]; tip: qsTr("Choose how the colour is described: HSL, RGB, CMYK through the press profile, or Lab.");
            anchors.verticalCenter: parent.verticalCenter
            labels: ["HSL", "RGB", "CMYK", "Lab"]
            names: [qsTr("Hue, saturation, lightness"), qsTr("Red, green, blue"), qsTr("Cyan, magenta, yellow, black — through the press profile"), qsTr("CIE L*a*b* — lightness, green–red, blue–yellow")]
            currentIndex: root.mode
            onActivated: i => root.mode = i
        }
        SegmentedControl { tips: [qsTr("The sliders edit the fill."), qsTr("The sliders edit the stroke.")]; tip: qsTr("Whether the sliders edit the fill or the stroke of the selection.");
            anchors.verticalCenter: parent.verticalCenter
            visible: !root.isExtra && !root.isBrush
            labels: [qsTr("Fill"), qsTr("Stroke")]
            currentIndex: root.isFill ? 0 : 1
            onActivated: i => root.selectPaintTarget(i === 0 ? "fill" : "stroke")
        }
        Text { anchors.verticalCenter: parent.verticalCenter; visible: root.isExtra; text: qsTr("Stack item"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
    }
    Row {
        visible: !root.isBrush && !root.target.startsWith("global:") && !root.none
        width: parent.width; spacing: Theme.s2
        Toggle { objectName: "paintOverprint"; anchors.verticalCenter: parent.verticalCenter; label: qsTr("Overprint"); checked: !!root.info.overprint; tip: qsTr("Keep underlying ink plates when this fill or stroke prints to PDF. The normal canvas shows RGB colours."); onToggled: backend.setPaintOverprint(root.target, checked) }
        ValueField { objectName: "spotInkTint"; visible: !!root.info.global; anchors.verticalCenter: parent.verticalCenter; width: 120; label: qsTr("Tint"); showLabel: true; suffix: "%"; from: 0; to: 100; decimals: 1; value: (root.info.inkTint === undefined ? 1 : root.info.inkTint) * 100; tip: qsTr("Tint of this named colour. This is separate from transparency."); onEdited: v => backend.setPaintInkTint(root.target, v / 100) }
    }
    SegmentedControl {
        objectName: "inkColourMode"
        visible: root.hasInks
        labels: [qsTr("Inks"), qsTr("Colour")]
        currentIndex: root.chooseInks ? 0 : 1
        tips: [qsTr("Edit the amount of each named ink."), qsTr("Replace the ink mixture with a colour.")]
        tip: qsTr("Edit the named inks, or replace them with an ordinary colour.")
        onActivated: i => root.chooseInks = i === 0
    }
    // The paint kind and None share a row so the four colour models above fit a 1280-wide window.
    Row {
        visible: !root.isBrush
        width: parent.width
        spacing: Theme.s2
        ComboField { objectName: "paintKind"; width: 190; tip: qsTr("Choose solid, linear, radial, freeform colour points, or a gradient mesh.");
            anchors.verticalCenter: parent.verticalCenter
            model: [qsTr("Solid colour"), qsTr("Linear gradient"), qsTr("Radial gradient"), qsTr("Freeform gradient"), qsTr("Gradient mesh")]
            currentIndex: root.kind === "linear" ? 1 : root.kind === "radial" ? 2 : root.kind === "freeform" ? 3 : root.kind === "mesh" ? 4 : 0
            onActivated: i => { if (i === 4) backend.makeMesh(root.target, backend.meshRows, backend.meshCols); else backend.setPaintKind(root.target, ["color", "linear", "radial", "freeform"][i]) }
        }
        ToolButton { tip: qsTr("Paint nothing here: no fill, or no stroke."); anchors.verticalCenter: parent.verticalCenter; text: qsTr("None"); showLabel: true; checked: root.none; onClicked: backend.setPaintNone(root.target, !root.none) }
    }
    GradientEditor { objectName: "paintGradientEditor"; visible: root.gradient; target: root.target; width: root.width }
    FreeformEditor { visible: root.kind === "freeform"; target: root.target; width: root.width }
    Text { visible: root.mesh; width: root.width; wrapMode: Text.WordWrap; text: qsTr("Mesh point %1 of %2 (%3 × %4 patches) — the sliders colour it; the Mesh tool (U) picks points, moves them and adds lines").arg(root.info.meshCorner + 1).arg(root.info.meshCorners).arg(root.info.meshRows).arg(root.info.meshCols); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
    Text {
        visible: root.hasInks
        width: root.width; wrapMode: Text.WordWrap
        text: !root.editingInks ? qsTr("Changing the colour replaces the named ink mixture.")
            : root.gradient ? qsTr("Ink amounts for gradient stop %1").arg(root.info.inkSample + 1)
            : root.mesh ? qsTr("Ink amounts for mesh point %1").arg(root.info.inkSample + 1)
            : qsTr("Ink amounts")
        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
    }
    Repeater {
        model: root.editingInks ? root.inkChannels.length : 0
        SliderField {
            required property int index
            readonly property var ink: root.inkChannels[index] || {name: "", tint: 0}
            objectName: "inkChannel" + index
            width: root.width
            label: ink.name; labelWidth: Math.min(120, root.width * 0.35)
            from: 0; to: 100; decimals: 1; suffix: "%"
            value: ink.tint * 100
            tip: qsTr("Amount of %1 on its print plate. Transparency is controlled separately.").arg(ink.name)
            onEditingFinished: v => backend.setPaintInkChannel(root.target, ink.name, v / 100, root.info.inkSample)
        }
    }
    Row {
        visible: root.globalName !== "" && !root.target.startsWith("global:")
        width: parent.width
        spacing: Theme.s2
        Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Follows global colour \"%1\" — editing here unlinks it").arg(root.globalName); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary; width: parent.width - 70; wrapMode: Text.WordWrap }
        ToolButton { tip: qsTr("Stop following the global colour; this paint keeps its colour but no longer changes with it."); anchors.verticalCenter: parent.verticalCenter; text: qsTr("Unlink"); showLabel: true; onClicked: backend.unlinkGlobal(root.target) }
    }
    Repeater {
        model: root.editingInks ? [] : root.mode === 0
               ? [["H", 0, 360, "°", () => root.current.hslHue < 0 ? 0 : root.current.hslHue * 360, v => Qt.hsla(v / 360, root.current.hslSaturation, root.current.hslLightness, 1)],
                  ["S", 0, 100, "%", () => root.current.hslSaturation * 100, v => Qt.hsla(Math.max(0, root.current.hslHue), v / 100, root.current.hslLightness, 1)],
                  ["L", 0, 100, "%", () => root.current.hslLightness * 100, v => Qt.hsla(Math.max(0, root.current.hslHue), root.current.hslSaturation, v / 100, 1)]]
               : root.mode === 1
               ? [["R", 0, 255, "", () => root.current.r * 255, v => Qt.rgba(v / 255, root.current.g, root.current.b, 1)],
                  ["G", 0, 255, "", () => root.current.g * 255, v => Qt.rgba(root.current.r, v / 255, root.current.b, 1)],
                  ["B", 0, 255, "", () => root.current.b * 255, v => Qt.rgba(root.current.r, root.current.g, v / 255, 1)]]
               : root.mode === 2
               ? [["C", 0, 100, "%", () => root.ink().c, v => root.withInk("c", v)],
                  ["M", 0, 100, "%", () => root.ink().m, v => root.withInk("m", v)],
                  ["Y", 0, 100, "%", () => root.ink().y, v => root.withInk("y", v)],
                  ["K", 0, 100, "%", () => root.ink().k, v => root.withInk("k", v)]]
               : [["L", 0, 100, "", () => root.lab().l, v => root.withLab("l", v)],
                  ["a", -128, 127, "", () => root.lab().a, v => root.withLab("a", v)],
                  ["b", -128, 127, "", () => root.lab().b, v => root.withLab("b", v)]]
        SliderField {
            required property var modelData
            width: root.width
            label: modelData[0]; labelWidth: 20
            tip: ({H: qsTr("Hue: where on the colour wheel, in degrees."), S: qsTr("Saturation: grey at 0, vivid at 100."), L: qsTr("Lightness: black at 0, white at 100."),
                   R: qsTr("Red, 0 to 255."), G: qsTr("Green, 0 to 255."), B: qsTr("Blue, 0 to 255."),
                   C: qsTr("Cyan ink coverage through the press profile."), M: qsTr("Magenta ink coverage."), Y: qsTr("Yellow ink coverage."), K: qsTr("Black ink coverage."),
                   a: qsTr("Lab a: green at −128, red at +127."), b: qsTr("Lab b: blue at −128, yellow at +127.")})[modelData[0]] || (modelData[0] === "L" && root.mode === 3 ? qsTr("Lab lightness, 0 to 100.") : "")
            from: modelData[1]; to: modelData[2]; suffix: modelData[3]
            decimals: 0
            value: modelData[4]()
            onEditingFinished: v => root.apply(modelData[5](v))
        }
    }
    Text {
        visible: !root.editingInks && root.mode >= 2
        width: parent.width; wrapMode: Text.WordWrap
        readonly property bool outside: root.mode === 2 && (backend.printProfile, backend.colorProfile, backend.colorOutOfCmyk(root.current))
        text: root.mode === 3 ? qsTr("D50 Lab. Numbers round-trip through the working space; a and b run green–red and blue–yellow.")
            : outside ? qsTr("Outside what %1 can print — it comes out duller.").arg(backend.printProfileName)
            : qsTr("Press profile: %1 (Colour Settings)").arg(backend.printProfileName)
        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: outside ? Theme.warning : Theme.textMuted
    }
    // Hue strip: a spectrum the pointer can pick from.
    Rectangle {
        width: parent.width; height: 12; radius: Theme.rControl
        visible: !root.compact && !root.editingInks
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0.0; color: root.shown("#FF0000") } GradientStop { position: 0.17; color: root.shown("#FFFF00") }
            GradientStop { position: 0.33; color: root.shown("#00FF00") } GradientStop { position: 0.5; color: root.shown("#00FFFF") }
            GradientStop { position: 0.67; color: root.shown("#0000FF") } GradientStop { position: 0.83; color: root.shown("#FF00FF") }
            GradientStop { position: 1.0; color: root.shown("#FF0000") }
        }
        TapHandler { onTapped: e => root.apply(Qt.hsla(e.position.x / parent.width, Math.max(0.2, root.current.hslSaturation), Math.max(0.15, Math.min(0.85, root.current.hslLightness)), 1)) }
        HoverHandler { id: hueHover }
        Tooltip { visible: hueHover.hovered; detail: qsTr("Click a hue on the spectrum to set the colour.") }
    }
    Row {
        visible: !root.editingInks
        width: parent.width
        spacing: Theme.s2
        Text { anchors.verticalCenter: parent.verticalCenter; text: "#"; font.family: Theme.monoFamily; font.pixelSize: Theme.fsControl; color: Theme.textMuted }
        Rectangle {
            width: 90; height: Theme.hControl; radius: Theme.rControl
            color: Theme.controlBg; border.width: Theme.hairline; border.color: hexInput.activeFocus ? Theme.accent : Theme.border
            TextInput {
                HoverHandler { id: hexHover } Tooltip { visible: hexHover.hovered && !parent.activeFocus; detail: qsTr("Type a hex colour: FF8800, #FF8800 or the short form F80.") }
                id: hexInput
                Accessible.name: qsTr("Hex colour")
                Accessible.description: qsTr("Six hexadecimal digits, RRGGBB, with or without #, or the three-digit short form.")
                anchors.fill: parent; anchors.leftMargin: Theme.s2
                verticalAlignment: TextInput.AlignVCenter
                text: root.hex(root.current).substr(1)
                font.family: Theme.monoFamily; font.pixelSize: Theme.fsControl
                color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                validator: RegularExpressionValidator { regularExpression: /#?([0-9a-fA-F]{3}|[0-9a-fA-F]{6})/ }
                // Enter and Escape hand the keyboard back to the canvas; a click
                // elsewhere has already chosen where it goes.
                // Only a typed value is applied: leaving the field untouched changes nothing.
                property bool byKey: false
                property bool typed: false
                onTextEdited: typed = true
                onAccepted: byKey = true
                onEditingFinished: {
                    const viaKey = byKey, wasTyped = typed, c = root.parseHex(text)
                    byKey = false; typed = false
                    if (c !== "" && wasTyped) root.apply(c)
                    focus = false
                    text = root.hex(root.current).substr(1)
                    if (viaKey) root.returnCanvasFocus()
                }
                Keys.onEscapePressed: e => { typed = false; text = root.hex(root.current).substr(1); focus = false; root.returnCanvasFocus(); e.accepted = false }
                Connections { target: root; function onCurrentChanged() { if (!hexInput.activeFocus) hexInput.text = root.hex(root.current).substr(1) } }
            }
        }
        SwatchButton { tip: qsTr("The colour as it stands; a slash means none."); anchors.verticalCenter: parent.verticalCenter; swatch: root.current; none: root.none; size: Theme.hControl }
        IconButton { tip: qsTr("Exchange the fill and stroke colours (Shift+X)."); visible: !root.isBrush; anchors.verticalCenter: parent.verticalCenter; iconName: "arrow-left-right"; text: qsTr("Swap fill and stroke"); shortcut: "Shift+X"; onClicked: backend.swapFillStroke() }
        IconButton {
            objectName: "colorEditorEyedropper"
            readonly property string toolKey: (backend.customShortcuts, backend.shortcutFor("tool.eyedropper", ToolShortcuts.forTool("eyedropper")))
            tip: toolKey !== "" ? qsTr("Switch to the Eyedropper tool (%1), then click an object on the canvas to copy its look onto the selection.").arg(toolKey) : qsTr("Switch to the Eyedropper tool, then click an object on the canvas to copy its look onto the selection.")
            visible: !root.isBrush; anchors.verticalCenter: parent.verticalCenter; iconName: "pipette"; text: qsTr("Eyedropper"); shortcut: toolKey
            checked: backend.tool === "eyedropper"
            onClicked: backend.tool = "eyedropper"
        }
    }
}
