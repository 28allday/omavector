import QtQuick
import OmaVector.Ui

Rectangle {
    id: root
    objectName: "tabRuler"
    implicitHeight: Theme.s4 * 4
    color: Theme.controlBg
    radius: Theme.rControl
    border.color: activeFocus ? Theme.accent : Theme.border
    activeFocusOnTab: true
    Accessible.role: Accessible.Slider
    HoverHandler { id: rulerHover }
    Tooltip { visible: rulerHover.hovered && !root.dragging; detail: qsTr("Click on the ruler adds a tab stop; drag one to move it, drag it off the ruler to remove it.") }
    Accessible.name: qsTr("Tab stops ruler")
    Accessible.description: qsTr("Click to add a stop. Drag to move, drag outside to remove. Arrow keys move the selected stop; Delete removes it; Escape cancels a drag.")

    property var stops: backend.selectionTabs
    property int selectedStop: -1
    property bool dragging: false
    property int dragIndex: -1
    property real dragPosition: 0
    property bool outside: false
    property real dragExtent: 400
    readonly property real extent: dragging ? dragExtent : Math.max(100, backend.tabRulerWidth, ...stops.map(s => s.pos * 1.1))
    readonly property real inset: Theme.s3
    readonly property real trackWidth: Math.max(1, width - inset * 2)
    function xAt(pos) { return inset + pos / extent * trackWidth }
    function positionAt(x) { return Math.round(Math.max(0, Math.min(extent, (x - inset) / trackWidth * extent))) }
    function cancel() { dragging = false; outside = false; ruler.requestPaint() }
    function selectPosition(pos) { selectedStop = stops.findIndex(s => Math.abs(s.pos - pos) < 0.01) }
    onStopsChanged: ruler.requestPaint()
    onExtentChanged: ruler.requestPaint()
    onSelectedStopChanged: ruler.requestPaint()
    onVisibleChanged: if (!visible) cancel()
    Connections {
        target: backend
        function onTabContextChanged() { root.cancel(); root.selectedStop = -1 }
    }
    Keys.onPressed: event => {
        if (event.key === Qt.Key_Escape) { cancel(); event.accepted = true; return }
        if (event.matches(StandardKey.Undo)) { cancel(); backend.undo(); event.accepted = true; return }
        if (event.matches(StandardKey.Redo)) { cancel(); backend.redo(); event.accepted = true; return }
        if (dragging) return
        if (event.key === Qt.Key_Delete || event.key === Qt.Key_Backspace) {
            backend.removeTabStop(selectedStop); selectedStop = -1; event.accepted = true
        } else if (event.key === Qt.Key_Left || event.key === Qt.Key_Right) {
            if (selectedStop >= 0 && selectedStop < stops.length) {
                const pos = Math.max(0, stops[selectedStop].pos + (event.key === Qt.Key_Left ? -1 : 1) * (event.modifiers & Qt.ShiftModifier ? 10 : 1))
                backend.setTabStop(selectedStop, "pos", pos); selectPosition(pos)
            }
            event.accepted = true
        }
    }
    Canvas {
        id: ruler
        anchors.fill: parent
        onWidthChanged: requestPaint()
        onHeightChanged: requestPaint()
        onPaint: {
            const ctx = getContext("2d")
            ctx.clearRect(0, 0, width, height)
            const baseline = height / 2
            ctx.strokeStyle = Theme.rulerTick; ctx.fillStyle = Theme.rulerText
            ctx.lineWidth = Theme.hairline; ctx.font = Theme.fsLabel + "px " + Theme.fontFamily
            ctx.textAlign = "center"
            ctx.beginPath(); ctx.moveTo(root.inset, baseline); ctx.lineTo(width - root.inset, baseline); ctx.stroke()
            const rawStep = root.extent / Math.max(2, Math.floor(root.trackWidth / 60))
            const power = Math.pow(10, Math.floor(Math.log10(rawStep)))
            const step = [1, 2, 5, 10].find(n => n * power >= rawStep) * power
            for (let pos = 0; pos <= root.extent; pos += step / 5) {
                const major = Math.abs(pos / step - Math.round(pos / step)) < 0.001
                const x = root.xAt(pos)
                ctx.beginPath(); ctx.moveTo(x, baseline); ctx.lineTo(x, baseline - (major ? Theme.s2 : Theme.s1)); ctx.stroke()
                if (major) ctx.fillText(Math.round(pos).toString(), x, baseline - Theme.s3)
            }
            function marker(pos, align, selected, remove) {
                const x = root.xAt(pos), y = baseline + Theme.s1, arm = Theme.s1
                ctx.strokeStyle = remove ? Theme.danger : selected ? Theme.accent : Theme.textPrimary
                ctx.fillStyle = ctx.strokeStyle; ctx.lineWidth = Theme.selectionRing
                ctx.beginPath(); ctx.moveTo(x, y); ctx.lineTo(x, y + Theme.s2)
                ctx.moveTo(align === "left" ? x : x - arm, y + Theme.s2)
                ctx.lineTo(align === "right" ? x : x + arm, y + Theme.s2); ctx.stroke()
                if (align === "decimal") { ctx.beginPath(); ctx.arc(x + arm + 3, y + Theme.s2, 1.5, 0, Math.PI * 2); ctx.fill() }
            }
            for (let i = 0; i < root.stops.length; ++i)
                if (!root.dragging || i !== root.dragIndex) marker(root.stops[i].pos, root.stops[i].align, i === root.selectedStop, false)
            if (root.dragging) marker(root.dragPosition, root.dragIndex >= 0 ? root.stops[root.dragIndex].align : "left", true, root.outside)
        }
    }
    MouseArea {
        anchors.fill: parent
        preventStealing: true
        cursorShape: root.dragging ? Qt.ClosedHandCursor : Qt.PointingHandCursor
        onPressed: mouse => {
            root.forceActiveFocus()
            root.dragIndex = -1
            let distance = Theme.s3
            for (let i = 0; i < root.stops.length; ++i) {
                const d = Math.abs(mouse.x - root.xAt(root.stops[i].pos))
                if (d < distance) { distance = d; root.dragIndex = i }
            }
            root.dragExtent = root.extent
            root.dragPosition = root.dragIndex < 0 ? root.positionAt(mouse.x) : root.stops[root.dragIndex].pos
            root.selectedStop = root.dragIndex; root.outside = false; root.dragging = true
            ruler.requestPaint()
        }
        onPositionChanged: mouse => {
            if (!pressed || !root.dragging) return
            root.dragPosition = root.positionAt(mouse.x)
            root.outside = mouse.y < -Theme.s3 || mouse.y > height + Theme.s3 || mouse.x < -Theme.s3 || mouse.x > width + Theme.s3
            ruler.requestPaint()
        }
        onReleased: {
            if (!root.dragging) return
            const index = root.dragIndex, pos = root.dragPosition, remove = root.outside
            root.cancel()
            if (remove) backend.removeTabStop(index)
            else if (index < 0) backend.addTabStop(pos)
            else backend.setTabStop(index, "pos", pos)
            if (!remove) root.selectPosition(pos)
        }
        onCanceled: root.cancel()
    }
    Text {
        anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.margins: Theme.s1
        text: root.dragging ? root.outside ? qsTr("Remove") : qsTr("%1 px").arg(root.dragPosition) : "px"
        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
        color: root.outside ? Theme.danger : Theme.textMuted
    }
}
