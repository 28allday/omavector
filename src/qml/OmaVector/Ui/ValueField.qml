import QtQuick
import QtQuick.Controls as C
import OmaVector.Controls 1.0

// Numeric field with horizontal drag-scrubbing — the Transform panel's X, Y,
// W and H boxes. Dragging is how these are actually used while
// drawing; typing is the precise fallback, so both must work and neither may
// fight the other: a press that never travels becomes a text edit, a press
// that travels becomes a scrub.
Rectangle {
    id: root

    property alias value: numeric.value
    property real from: -999999
    property real to: 999999
    // Value change per pixel dragged. Fine drag (Shift) divides this by ten.
    property real step: 1.0
    property int decimals: 1
    property string suffix: ""
    property string label: ""
    property string tip: ""   // what the value does, in the tooltip
    property bool editable: true
    property bool showLabel: false
    property bool mixed: false
    property var parseInput: function(text) { return parseFloat(text) }
    // Any number may be typed: commit() brings one outside from..to to the
    // nearest limit, so the validator carries no range of its own.
    property var inputValidator: DoubleValidator {}
    // True while a drag-scrub is in progress. edited() then carries the value
    // reached since the press, not a step, so a caller applying relative
    // changes must apply only the difference from its previous edited().
    readonly property bool scrubbing: scrub.scrubbing

    signal edited(real value)
    // One completed number entry, key step or scrub. Consumers that defer
    // document mutations can preview edited() and commit only this signal.
    signal editingFinished(real value)

    implicitWidth: 72
    implicitHeight: Theme.hControl
    color: Theme.controlBg
    radius: Theme.rControl
    border.width: Theme.hairline
    border.color: input.activeFocus ? Theme.accent
                : scrub.scrubbing ? Theme.borderStrong
                : scrub.containsMouse ? Theme.borderStrong : Theme.border
    opacity: enabled ? 1.0 : Theme.disabledOpacity

    Accessible.role: Accessible.SpinBox
    Accessible.name: label || tip
    Accessible.description: display()
    Accessible.onIncreaseAction: root.commit(root.value + root.step)
    Accessible.onDecreaseAction: root.commit(root.value - root.step)

    function display() {
        return (showLabel && label ? label + " " : "") + (mixed ? qsTr("Mixed") : value.toFixed(decimals) + (suffix ? " " + suffix : ""))
    }

    function commit(v) {
        if (!Number.isFinite(v)) return
        const clamped = Math.max(from, Math.min(to, v))
        if (clamped !== value || mixed) {
            numeric.setValue(clamped)
            edited(clamped)
            if (!scrub.scrubbing) editingFinished(value)
        }
    }
    function finishEditing() { input.acceptEdit() }
    // Enter and Esc hand the keyboard back to the canvas, so its keys work
    // again at once. The window decides: a field in a dialog keeps it there.
    function releaseFocus() {
        input.focus = false
        const w = root.Window.window
        if (w && typeof w.returnCanvasFocus === "function") w.returnCanvasFocus(root)
    }

    NumericValue { id: numeric }
    onValueChanged: {
        if (input && input.activeFocus) {
            input.pendingEdit = false
            input.text = value.toFixed(decimals)
            input.selectAll()
        }
    }

    C.TextField {
        id: input
        Accessible.name: root.label || root.tip
        Accessible.description: root.tip
        property bool pendingEdit: false
        function acceptEdit() {
            // Do not round an untouched value, or replay a change on Enter + blur.
            const changed = pendingEdit
            pendingEdit = false
            if (changed && acceptableInput) root.commit(root.parseInput(text))
        }
        onTextEdited: pendingEdit = true
        anchors.fill: parent
        anchors.leftMargin: Theme.s2
        anchors.rightMargin: Theme.s2
        readOnly: !root.editable

        text: root.display()
        color: Theme.textPrimary
        font.family: Theme.monoFamily
        font.pixelSize: Theme.fsControl
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        selectionColor: Theme.accent
        selectedTextColor: Theme.accentText
        padding: 0
        background: null
        validator: root.inputValidator

        onActiveFocusChanged: {
            // Entering the field swaps the formatted display for a raw,
            // fully-selected number so the whole value is replaceable.
            if (activeFocus) {
                pendingEdit = false
                text = root.value.toFixed(root.decimals)
                selectAll()
            } else {
                acceptEdit()
                text = Qt.binding(() => root.display())
            }
        }
        onAccepted: {
            acceptEdit()
            root.releaseFocus()
        }
        Keys.onEscapePressed: { pendingEdit = false; root.releaseFocus() }
        Keys.onUpPressed: root.commit(root.value + root.step)
        Keys.onDownPressed: root.commit(root.value - root.step)
    }

    // Sits above the field and swallows the press only while the field is not
    // being typed into; once it has focus, this steps aside so selection,
    // caret placement and drag-select all behave normally.
    MouseArea {
        id: scrub
        anchors.fill: parent
        enabled: root.editable && !input.activeFocus
        hoverEnabled: true
        cursorShape: scrubbing ? Qt.SizeHorCursor
                   : containsMouse ? Qt.SizeHorCursor : Qt.ArrowCursor

        property bool scrubbing: false
        property real startX: 0
        property real startValue: 0
        property bool startMixed: false

        function finishScrub() {
            const changed = scrubbing && (root.value !== startValue || startMixed)
            scrubbing = false
            if (changed) root.editingFinished(root.value)
        }

        onPressed: function (mouse) {
            startX = mouse.x
            startValue = root.value
            startMixed = root.mixed
            scrubbing = false
        }
        onCanceled: finishScrub()

        onPositionChanged: function (mouse) {
            if (!pressed) return
            const dx = mouse.x - startX
            if (!scrubbing) {
                if (Math.abs(dx) < Theme.dragThreshold) return
                scrubbing = true
            }
            const fine = (mouse.modifiers & Qt.ShiftModifier) !== 0
            root.commit(startValue + dx * root.step * (fine ? 0.1 : 1.0))
        }

        onReleased: {
            // A press that never travelled is a request to type, not to scrub.
            if (!scrubbing)
                input.forceActiveFocus()
            finishScrub()
        }
    }

    HoverHandler { id: tipHover }
    Tooltip {
        text: root.label
        detail: root.tip
        visible: tipHover.hovered && !input.activeFocus && root.tip !== ""
    }
}
