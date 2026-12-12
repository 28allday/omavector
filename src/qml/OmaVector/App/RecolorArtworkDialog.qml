pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

C.Popup {
    id: root
    modal: true; focus: true; anchors.centerIn: parent
    width: Math.min(1120, parent.width - 32)
    height: Math.min(660, parent.height - 32)
    padding: Theme.s4
    closePolicy: C.Popup.CloseOnEscape
    property string token: ""
    property var rows: []
    property int current: 0
    property string before: ""
    property string after: ""
    property string message: ""
    property string notice: ""
    property bool linked: true
    property bool preserveNeutrals: true
    property bool original: false
    property bool ready: false
    property bool pending: false
    property bool changed: false
    property bool hexInvalid: false
    property int preset: 0
    property int harmonyRule: 0
    readonly property var harmonyRules: [
        { id: "", name: qsTr("Apply harmony rule…") },
        { id: "complementary", name: qsTr("Complementary") },
        { id: "analogous", name: qsTr("Analogous") },
        { id: "triadic", name: qsTr("Triadic") },
        { id: "split-complementary", name: qsTr("Split Complementary") },
        { id: "tetradic", name: qsTr("Tetradic") },
        { id: "monochromatic", name: qsTr("Monochromatic") }
    ]
    readonly property color currentColor: rows[current] ? rows[current].target : "#808080"
    readonly property bool editable: rows[current] !== undefined && !rows[current].locked
    readonly property var palettes: [
        {name: qsTr("Choose a palette…"), colors: []},
        {name: qsTr("Coastal"), colors: ["#123c4a", "#287d8e", "#64b6ac", "#e8d8b7", "#e79163"]},
        {name: qsTr("Earth"), colors: ["#352f28", "#6f7548", "#af754e", "#d6ae73", "#eee0c6"]},
        {name: qsTr("Bright"), colors: ["#5326b8", "#e43e70", "#f4b942", "#18a999", "#3d8fe8"]},
        {name: qsTr("Muted"), colors: ["#444b64", "#8d7996", "#be9195", "#91aaa2", "#d6cbb4"]},
        {name: qsTr("Document colours"), colors: root.visible ? backend.documentColors : []}
    ]

    function rgb(value) { return Qt.tint(value, "transparent") }
    function hex(value) {
        const c = rgb(value)
        return "#" + [c.r, c.g, c.b].map(v => Math.round(v * 255).toString(16).padStart(2, "0")).join("")
    }
    function neutral(row) {
        const c = rgb(row.color)
        return preserveNeutrals && (c.r === 0 && c.g === 0 && c.b === 0 || c.r === 1 && c.g === 1 && c.b === 1)
    }
    function mapping() {
        const out = {}
        for (const row of rows) out[row.color] = row.target
        return out
    }
    function queuePreview() {
        ready = false; pending = true
        previewTimer.restart(); wheel.requestPaint()
    }
    function refresh() {
        previewTimer.stop()
        if (token) backend.cancelRecolorArtwork(token)
        const info = backend.beginRecolorArtwork()
        token = info.token || ""; before = info.before || ""; after = before
        notice = info.notice || ""; message = info.error || ""
        rows = (info.colors || []).map(r => ({color: r.color, target: r.color, uses: r.uses, locked: false}))
        current = 0; original = false; changed = false; pending = false; ready = false; hexInvalid = false; preset = 0; harmonyRule = 0
        wheel.requestPaint()
    }
    function assign(value) {
        if (!editable) return
        hexInvalid = false; message = ""
        const target = rgb(value), old = currentColor
        const dh = (Math.max(0, target.hslHue) - Math.max(0, old.hslHue)) * 360
        const ds = target.hslSaturation - old.hslSaturation
        const dl = target.hslLightness - old.hslLightness
        rows = rows.map((r, i) => {
            if (r.locked || i !== current && (!linked || neutral(r))) return r
            const c = rgb(r.target)
            const next = i === current ? target : Qt.hsla(((Math.max(0, c.hslHue) * 360 + dh) % 360 + 360) % 360 / 360,
                Math.max(0, Math.min(1, c.hslSaturation + ds)), Math.max(0, Math.min(1, c.hslLightness + dl)), 1)
            return Object.assign({}, r, {target: hex(next)})
        })
        queuePreview()
    }
    function setHsl(channel, value) {
        const c = currentColor
        assign(Qt.hsla(channel === 0 ? value / 360 : Math.max(0, c.hslHue),
            channel === 1 ? value / 100 : c.hslSaturation, channel === 2 ? value / 100 : c.hslLightness, 1))
    }
    function applyPalette(index) {
        preset = index
        let colors = palettes[index].colors
        colors = colors.map(c => typeof c === "string" ? c : c.color || c).filter(c => c)
        if (!colors.length) { message = index === 5 ? qsTr("There are no document colours to use as a palette.") : ""; return }
        // Pair by lightness so highlights stay light and shadows stay dark.
        const ordered = colors.map(c => hex(c)).sort((a, b) => rgb(a).hslLightness - rgb(b).hslLightness)
        const targets = rows.map((r, i) => i).filter(i => !rows[i].locked && !neutral(rows[i]))
            .sort((a, b) => rgb(rows[a].target).hslLightness - rgb(rows[b].target).hslLightness)
        const next = rows.slice()
        targets.forEach((i, rank) => next[i] = Object.assign({}, rows[i], {target: ordered[Math.round(rank * (ordered.length - 1) / Math.max(1, targets.length - 1))]}))
        rows = next; message = ""; hexInvalid = false; queuePreview()
    }
    function shuffle() {
        const ids = rows.map((r, i) => i).filter(i => !rows[i].locked && !neutral(rows[i]))
        if (ids.length < 2) return
        const targets = ids.map(i => rows[i].target)
        // A rotation always makes a different assignment when colours differ.
        const offset = 1 + Math.floor(Math.random() * (ids.length - 1)), next = rows.slice()
        ids.forEach((i, k) => next[i] = Object.assign({}, rows[i], {target: targets[(k + offset) % ids.length]}))
        rows = next; hexInvalid = false; queuePreview()
    }
    function applyHarmonyRule(index) {
        harmonyRule = index
        if (index <= 0 || index >= harmonyRules.length) return
        const h = backend.colorHarmony(currentColor, harmonyRules[index].id, 2)
        const baseList = h.colors || []
        const mat = h.matrix || []
        let pool = baseList.slice()
        for (let i = 0; i < mat.length; ++i) {
            if (mat[i].tints && mat[i].tints.length) pool.push(mat[i].tints[mat[i].tints.length - 1])
            if (mat[i].shades && mat[i].shades.length) pool.push(mat[i].shades[0])
        }
        if (!pool.length) return
        const targets = rows.map((r, i) => i).filter(i => !rows[i].locked && !neutral(rows[i]))
        const next = rows.slice()
        targets.forEach((rowIdx, k) => {
            next[rowIdx] = Object.assign({}, rows[rowIdx], {target: pool[k % pool.length].toLowerCase()})
        })
        rows = next; message = ""; hexInvalid = false; queuePreview()
    }
    function reset() { rows = rows.map(r => Object.assign({}, r, {target: r.color})); preset = 0; harmonyRule = 0; message = ""; hexInvalid = false; queuePreview() }
    function apply() {
        if (!ready || !changed || pending || hexInvalid) return
        if (backend.applyRecolorArtwork(token, mapping())) close()
        else { ready = false; message = backend.statusMessage }
    }
    onOpened: { linked = true; preserveNeutrals = true; refresh() }
    onClosed: { previewTimer.stop(); backend.cancelRecolorArtwork(token); token = ""; rows = []; before = ""; after = "" }
    onCurrentChanged: { wheel.requestPaint(); if (hexInvalid) { hexInvalid = false; message = ""; queuePreview() } }
    Timer {
        id: previewTimer; interval: 100
        onTriggered: {
            if (!root.visible || !root.token) return
            const result = backend.previewRecolorArtwork(root.token, root.mapping())
            root.pending = false; root.message = result.error || ""; root.ready = !result.error
            root.changed = result.changed === true
            if (result.image) root.after = result.image
        }
    }
    Connections {
        target: backend
        function onDocumentAboutToChange() { if (root.visible) root.close() }
        function onSelectionChanged() { if (root.visible && root.token) root.queuePreview() }
        function onSymbolEditChanged() { if (root.visible) root.close() }
    }
    background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }
    contentItem: Item {
        Column {
            id: header; width: parent.width; spacing: Theme.s1
            Text { text: qsTr("Recolour Artwork"); color: Theme.textPrimary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; font.weight: Theme.wHeading }
            Text { width: parent.width; text: qsTr("Choose a colour to replace, move its harmony, or try a new palette."); color: Theme.textSecondary; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; wrapMode: Text.WordWrap }
        }
        Row {
            id: body; anchors.top: header.bottom; anchors.topMargin: Theme.s3; anchors.bottom: footer.top; anchors.bottomMargin: Theme.s3
            width: parent.width; spacing: Theme.s3
            Column {
                width: 240; height: parent.height; spacing: Theme.s2
                Text { text: qsTr("%1 colours · original → replacement").arg(root.rows.length); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
                Rectangle {
                    width: parent.width; height: parent.height - 24; color: Theme.panelBg; radius: Theme.rControl; border.color: Theme.border
                    ListView {
                        id: colorList; objectName: "recolorColors"; anchors.fill: parent; anchors.margins: 1; clip: true
                        model: root.rows; currentIndex: root.current; boundsBehavior: Flickable.StopAtBounds
                        C.ScrollBar.vertical: ScrollBar {}
                        delegate: C.ItemDelegate {
                            id: entry; required property var modelData; required property int index
                            objectName: "recolorRow" + index
                            width: colorList.width - 8; height: 48; hoverEnabled: true
                            onClicked: root.current = index
                            Accessible.name: qsTr("%1 to %2, %3 uses").arg(modelData.color).arg(modelData.target).arg(modelData.uses)
                            background: Rectangle { color: root.current === entry.index ? Theme.selectionWash : entry.hovered ? Theme.controlBg : "transparent" }
                            contentItem: Row {
                                spacing: 8
                                Rectangle { width: 25; height: 25; radius: 4; anchors.verticalCenter: parent.verticalCenter; color: backend.displayColor(entry.modelData.color); border.color: Theme.borderStrong }
                                Text { text: "→"; anchors.verticalCenter: parent.verticalCenter; color: Theme.textMuted }
                                Rectangle { width: 25; height: 25; radius: 4; anchors.verticalCenter: parent.verticalCenter; color: backend.displayColor(entry.modelData.target); border.color: Theme.borderStrong }
                                Text { width: 68; text: entry.modelData.target.toUpperCase(); anchors.verticalCenter: parent.verticalCenter; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary }
                                ToolButton {
                                    objectName: "recolorLock" + entry.index; iconName: entry.modelData.locked ? "lock" : "lock-open"
                                    text: entry.modelData.locked ? qsTr("Unlock colour") : qsTr("Lock colour"); checked: entry.modelData.locked
                                    tip: qsTr("Keep this replacement fixed while adjusting or shuffling the palette.")
                                    onClicked: { root.rows = root.rows.map((r, i) => i === entry.index ? Object.assign({}, r, {locked: !r.locked}) : r); wheel.requestPaint() }
                                }
                            }
                            Tooltip { visible: entry.hovered; text: qsTr("%1 colour reference(s)").arg(entry.modelData.uses); detail: qsTr("Choose this colour to edit its replacement. Transparency is preserved.") }
                        }
                    }
                }
            }
            Column {
                width: 248; height: parent.height; spacing: Theme.s2
                Canvas {
                    id: wheel; objectName: "recolorWheel"; width: 210; height: 210; anchors.horizontalCenter: parent.horizontalCenter
                    Accessible.role: Accessible.Graphic; Accessible.name: qsTr("Colour harmony wheel"); Accessible.description: qsTr("Drag a colour handle to change hue and saturation. The fields below provide keyboard controls.")
                    onPaint: {
                        const ctx = getContext("2d"), cx = width / 2, cy = height / 2, radius = width / 2 - 10
                        ctx.reset(); ctx.clearRect(0, 0, width, height)
                        for (let a = 0; a < 360; a += 2) {
                            ctx.fillStyle = Qt.hsla(a / 360, 1, .5, 1); ctx.beginPath(); ctx.moveTo(cx, cy)
                            ctx.arc(cx, cy, radius, (a - 1) * Math.PI / 180, (a + 2.5) * Math.PI / 180); ctx.closePath(); ctx.fill()
                        }
                        const wash = ctx.createRadialGradient(cx, cy, 0, cx, cy, radius)
                        wash.addColorStop(0, "#808080"); wash.addColorStop(1, "rgba(128,128,128,0)")
                        ctx.fillStyle = wash; ctx.beginPath(); ctx.arc(cx, cy, radius, 0, Math.PI * 2); ctx.fill()
                        root.rows.forEach((r, i) => {
                            const c = root.rgb(r.target), angle = Math.max(0, c.hslHue) * Math.PI * 2
                            const x = cx + Math.cos(angle) * c.hslSaturation * radius, y = cy + Math.sin(angle) * c.hslSaturation * radius
                            ctx.beginPath(); ctx.arc(x, y, i === root.current ? 7 : 4, 0, Math.PI * 2)
                            ctx.fillStyle = r.target; ctx.fill(); ctx.lineWidth = i === root.current ? 3 : 1.5
                            ctx.strokeStyle = r.locked ? "#222222" : "#ffffff"; ctx.stroke()
                        })
                    }
                    MouseArea {
                        anchors.fill: parent
                        function move(mx, my) {
                            if (!root.editable) return
                            const dx = mx - width / 2, dy = my - height / 2
                            root.assign(Qt.hsla(((Math.atan2(dy, dx) / (Math.PI * 2)) + 1) % 1,
                                Math.min(1, Math.sqrt(dx * dx + dy * dy) / (width / 2 - 10)), root.currentColor.hslLightness, 1))
                        }
                        onPressed: mouse => {
                            let best = -1, distance = 14 * 14
                            root.rows.forEach((r, i) => {
                                const c = root.rgb(r.target), a = Math.max(0, c.hslHue) * Math.PI * 2, radius = (width / 2 - 10) * c.hslSaturation
                                const dx = mouse.x - width / 2 - Math.cos(a) * radius, dy = mouse.y - height / 2 - Math.sin(a) * radius
                                if (dx * dx + dy * dy < distance) { distance = dx * dx + dy * dy; best = i }
                            })
                            if (best >= 0) root.current = best
                            else move(mouse.x, mouse.y)
                        }
                        onPositionChanged: mouse => { if (pressed) move(mouse.x, mouse.y) }
                    }
                    HoverHandler { id: wheelHover }
                    Tooltip { visible: wheelHover.hovered; text: qsTr("Colour harmony wheel"); detail: qsTr("Pick a handle, then drag around the wheel for hue or towards its centre for lower saturation. Linked colours move together.") }
                }
                C.TextField {
                    id: hexField; objectName: "recolorHex"; width: parent.width; enabled: root.editable
                    text: root.rows[root.current] ? root.rows[root.current].target.toUpperCase() : ""
                    placeholderText: "#336699"; selectByMouse: true; hoverEnabled: true
                    color: Theme.textPrimary; font.family: Theme.monoFamily; font.pixelSize: Theme.fsControl
                    background: Rectangle { color: Theme.controlBg; border.color: hexField.activeFocus ? Theme.accent : Theme.border; radius: Theme.rControl }
                    onTextEdited: {
                        root.hexInvalid = !/^#[0-9a-fA-F]{6}$/.test(text)
                        if (root.hexInvalid) {
                            previewTimer.stop(); root.pending = false; root.ready = false
                            root.message = qsTr("Use six hex digits, for example #336699."); return
                        }
                        root.assign(text)
                    }
                    Accessible.name: qsTr("Replacement hex colour")
                    Tooltip { visible: hexField.hovered && !hexField.activeFocus; text: qsTr("Replacement colour"); detail: qsTr("Enter # followed by six hex digits. Existing transparency stays unchanged.") }
                }
                SliderField { objectName: "recolorHue"; width: parent.width; labelWidth: 62; label: qsTr("Hue"); tip: qsTr("Rotate this colour around the wheel. Linked colours rotate by the same amount."); from: 0; to: 360; decimals: 0; suffix: "°"; value: Math.max(0, root.currentColor.hslHue) * 360; enabled: root.editable; onEdited: v => root.setHsl(0, v) }
                SliderField { objectName: "recolorSaturation"; width: parent.width; labelWidth: 62; label: qsTr("Saturation"); tip: qsTr("Change colour intensity. Linked colours receive the same adjustment."); from: 0; to: 100; decimals: 0; suffix: "%"; value: root.currentColor.hslSaturation * 100; enabled: root.editable; onEdited: v => root.setHsl(1, v) }
                SliderField { objectName: "recolorLightness"; width: parent.width; labelWidth: 62; label: qsTr("Lightness"); tip: qsTr("Lighten or darken the replacement. Linked colours receive the same adjustment."); from: 0; to: 100; decimals: 0; suffix: "%"; value: root.currentColor.hslLightness * 100; enabled: root.editable; onEdited: v => root.setHsl(2, v) }
                Toggle { objectName: "recolorLinked"; label: qsTr("Link colour harmony"); checked: root.linked; tip: qsTr("Adjust unlocked colours together, preserving their hue relationships."); onToggled: root.linked = checked }
                Toggle { objectName: "recolorNeutrals"; label: qsTr("Preserve black and white"); checked: root.preserveNeutrals; tip: qsTr("Keep original black and white out of group adjustments, presets and shuffle. You can still edit them individually."); onToggled: root.preserveNeutrals = checked }
            }
            Column {
                width: body.width - 488 - body.spacing * 2; height: parent.height; spacing: Theme.s2
                SegmentedControl {
                    objectName: "recolorCompare"; labels: [qsTr("Original"), qsTr("Recoloured")]; currentIndex: root.original ? 0 : 1
                    tip: qsTr("Compare the original selection with its replacement colours before applying.")
                    tips: [qsTr("See the original selection."), qsTr("See the replacement colours before applying them.")]
                    onActivated: i => root.original = i === 0
                }
                Rectangle {
                    width: parent.width; height: Math.max(110, parent.height - 178); color: "#eeeeee"; radius: Theme.rControl; clip: true
                    Image { objectName: "recolorPreview"; anchors.fill: parent; anchors.margins: 8; fillMode: Image.PreserveAspectFit; cache: false; source: root.original ? root.before : root.after }
                    Text { visible: root.pending; anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.margins: 8; text: qsTr("Updating…"); color: "#333333"; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel }
                }
                ComboField { objectName: "recolorHarmony"; width: parent.width; caption: qsTr("Harmony"); tip: qsTr("Generate replacement colours from the selected colour using a colour-wheel harmony rule."); model: root.harmonyRules.map(h => h.name); currentIndex: root.harmonyRule; enabled: root.rows.length > 0; onActivated: i => root.applyHarmonyRule(i) }
                ComboField { objectName: "recolorPreset"; width: parent.width; caption: qsTr("Palette"); tip: qsTr("Map unlocked colours to a palette, keeping dark colours dark and light colours light."); model: root.palettes.map(p => p.name); currentIndex: root.preset; onActivated: i => root.applyPalette(i) }
                Row {
                    spacing: Theme.s2
                    ToolButton { objectName: "recolorShuffle"; text: qsTr("Shuffle"); tip: qsTr("Reassign the current replacement colours among unlocked rows."); enabled: root.rows.length > 1; onClicked: root.shuffle() }
                    ToolButton { objectName: "recolorReset"; text: qsTr("Reset colours"); tip: qsTr("Restore every original colour, including locked rows."); enabled: root.rows.length > 0; onClicked: root.reset() }
                }
            }
        }
        Column {
            id: footer; width: parent.width; anchors.bottom: parent.bottom; spacing: Theme.s2
            Text {
                width: parent.width; wrapMode: Text.WordWrap; color: root.message ? Theme.warning : Theme.textMuted
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                text: root.message || root.notice || qsTr("Applies to this selection. Changed global colours become local; recoloured symbols and patterns get separate versions. Transparency is preserved.")
            }
            Row {
                anchors.right: parent.right; spacing: Theme.s2
                ToolButton { objectName: "recolorRefresh"; text: qsTr("Reload selection"); tip: qsTr("Discard these replacements and read the current selection again."); onClicked: root.refresh() }
                ToolButton { objectName: "recolorCancel"; text: qsTr("Cancel"); tip: qsTr("Close without changing the artwork or its undo history."); onClicked: root.close() }
                ToolButton { objectName: "recolorApply"; text: qsTr("Apply"); checked: true; tip: qsTr("Apply these replacements as one undo step."); enabled: root.ready && root.changed && !root.pending && !root.hexInvalid; onClicked: root.apply() }
            }
        }
    }
}
