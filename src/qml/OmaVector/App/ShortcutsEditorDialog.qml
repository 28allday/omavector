pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import "ToolShortcuts.js" as ToolShortcuts

// Customizable Keyboard Shortcuts dialog (Edit ▸ Keyboard Shortcuts…).
// Lets users search, rebind tool shortcuts, inspect conflicts, and reset
// individual or all bindings back to defaults (persisted in QSettings).
C.Popup {
    id: root
    modal: true
    focus: true
    anchors.centerIn: parent
    width: Math.min(640, parent.width - 48)
    height: Math.min(540, parent.height - 48)
    padding: Theme.s4
    closePolicy: C.Popup.CloseOnEscape

    property string filterText: ""
    property string conflictNote: ""

    // Stored for a tool whose key was taken away; it names no key, so nothing fires.
    readonly property string noneSeq: "None"
    readonly property var toolLabels: ({
        select: qsTr("Selection"),
        node: qsTr("Direct Selection"),
        magicwand: qsTr("Magic Wand"),
        lasso: qsTr("Lasso"),
        pen: qsTr("Pen"),
        curvature: qsTr("Curvature"),
        addanchor: qsTr("Add Anchor Point"),
        deleteanchor: qsTr("Delete Anchor Point"),
        anchorconvert: qsTr("Anchor Point"),
        text: qsTr("Type"),
        touchtype: qsTr("Touch Type"),
        line: qsTr("Line"),
        rect: qsTr("Rectangle"),
        ellipse: qsTr("Ellipse"),
        brush: qsTr("Paintbrush"),
        pencil: qsTr("Pencil"),
        blob: qsTr("Blob Brush"),
        rotate: qsTr("Rotate"),
        reflect: qsTr("Reflect"),
        scale: qsTr("Scale"),
        width: qsTr("Width"),
        freetransform: qsTr("Free Transform"),
        shapebuilder: qsTr("Shape Builder"),
        perspective: qsTr("Perspective Grid"),
        mesh: qsTr("Gradient Mesh"),
        gradient: qsTr("Gradient"),
        eyedropper: qsTr("Eyedropper"),
        livepaint: qsTr("Live Paint"),
        eraser: qsTr("Eraser"),
        scissors: qsTr("Scissors"),
        hand: qsTr("Hand"),
        zoom: qsTr("Zoom"),
        artboard: qsTr("Artboard"),
        calligraphy: qsTr("Calligraphy"),
        smooth: qsTr("Smooth"),
        reshape: qsTr("Reshape"),
        knife: qsTr("Knife"),
        measure: qsTr("Measure"),
        shear: qsTr("Shear"),
        envelope: qsTr("Envelope"),
        puppet: qsTr("Puppet Warp"),
        liquify: qsTr("Liquify"),
        join: qsTr("Join"),
        shaper: qsTr("Shaper"),
        blend: qsTr("Blend"),
        symbolspray: qsTr("Symbol Sprayer"),
        slice: qsTr("Slice"),
        livepaintselect: qsTr("Live Paint Selection"),
        perspectiveselect: qsTr("Perspective Selection"),
        graph: qsTr("Graph")
    })
    // Every key the application binds itself (the Shortcut items in Main.qml,
    // the menu bar and the canvas). A tool may not take one of these: both
    // would stop working. Keep in step with Main.qml.
    readonly property var builtIn: [
        ["Ctrl+N", qsTr("New")],
        ["Ctrl+Shift+N", qsTr("New from Template")],
        ["Ctrl+O", qsTr("Open")],
        ["Ctrl+W", qsTr("Close")],
        ["Ctrl+S", qsTr("Save")],
        ["Ctrl+Alt+S", qsTr("Save a Copy")],
        ["Shift+Ctrl+S", qsTr("Save As")],
        ["Ctrl+Alt+E", qsTr("Export")],
        ["Shift+Ctrl+P", qsTr("Place Image")],
        ["Ctrl+Shift+K", qsTr("Colour Settings")],
        ["Ctrl+Alt+Shift+P", qsTr("Package for sharing")],
        ["Ctrl+Q", qsTr("Quit")],
        ["Ctrl+Z", qsTr("Undo")],
        ["Shift+Ctrl+Z", qsTr("Redo")],
        ["Ctrl+X", qsTr("Cut")],
        ["Ctrl+C", qsTr("Copy")],
        ["Ctrl+V", qsTr("Paste")],
        ["F2", qsTr("Cut")],
        ["F3", qsTr("Copy")],
        ["F4", qsTr("Paste")],
        ["Ctrl+F", qsTr("Paste in Front")],
        ["Ctrl+B", qsTr("Paste Behind")],
        ["Ctrl+Shift+V", qsTr("Paste in Place")],
        ["Ctrl+Alt+Shift+V", qsTr("Paste on All Artboards")],
        ["Ctrl+K", qsTr("Preferences")],
        ["Ctrl+A", qsTr("Select All")],
        ["Shift+Ctrl+A", qsTr("Deselect")],
        ["Ctrl+D", qsTr("Transform Again")],
        ["Ctrl+G", qsTr("Group")],
        ["Shift+Ctrl+G", qsTr("Ungroup")],
        ["Shift+Ctrl+]", qsTr("Bring to Front")],
        ["Ctrl+]", qsTr("Bring Forward")],
        ["Ctrl+[", qsTr("Send Backward")],
        ["Shift+Ctrl+[", qsTr("Send to Back")],
        ["Ctrl+2", qsTr("Lock")],
        ["Alt+Ctrl+2", qsTr("Unlock All")],
        ["Ctrl+3", qsTr("Hide")],
        ["Alt+Ctrl+3", qsTr("Show All")],
        ["Shift+Ctrl+O", qsTr("Convert to Path")],
        ["Shift+Ctrl+.", qsTr("Larger Type")],
        ["Shift+Ctrl+,", qsTr("Smaller Type")],
        ["Ctrl+/", qsTr("Add New Fill")],
        ["Alt+Ctrl+/", qsTr("Add New Stroke")],
        ["Alt+Ctrl+]", qsTr("Rotate View Clockwise")],
        ["Alt+Ctrl+[", qsTr("Rotate View Anticlockwise")],
        ["Alt+Ctrl+\\", qsTr("Reset View Rotation")],
        ["Ctrl+J", qsTr("Join")],
        ["Alt+Ctrl+J", qsTr("Average")],
        ["Ctrl+7", qsTr("Make Clipping Mask")],
        ["Alt+Ctrl+7", qsTr("Release Clipping Mask")],
        ["Shift+Ctrl+7", qsTr("Make Opacity Mask")],
        ["Alt+Shift+Ctrl+7", qsTr("Release Opacity Mask")],
        ["F8", qsTr("Make Symbol")],
        ["Alt+Shift+F8", qsTr("Break Link to Symbol")],
        ["Alt+Shift+T", qsTr("Point or Area Type")],
        ["Ctrl++", qsTr("Zoom In")],
        ["Ctrl+=", qsTr("Zoom In")],
        ["Ctrl+-", qsTr("Zoom Out")],
        ["Ctrl+0", qsTr("Fit Artboard")],
        ["Alt+Ctrl+0", qsTr("Fit All")],
        ["Ctrl+1", qsTr("Actual Size")],
        ["Ctrl+Y", qsTr("Outline view")],
        ["Ctrl+Alt+Y", qsTr("Pixel Preview")],
        ["Ctrl+R", qsTr("Rulers")],
        ["Ctrl+'", qsTr("Grid")],
        ["Shift+Ctrl+'", qsTr("Snap to Grid")],
        ["Ctrl+;", qsTr("Show Guides")],
        ["Alt+Ctrl+;", qsTr("Lock Guides")],
        ["Ctrl+5", qsTr("Guides from Selection")],
        ["Ctrl+U", qsTr("Smart Guides")],
        ["F7", qsTr("the Layers panel")],
        ["Shift+F6", qsTr("the Appearance panel")],
        ["Shift+F7", qsTr("the Align panel")],
        ["Shift+F8", qsTr("the Transform panel")],
        ["Ctrl+Shift+F9", qsTr("the Pathfinder panel")],
        ["Ctrl+Shift+1", qsTr("the Illustrate workspace")],
        ["Ctrl+Shift+2", qsTr("the Typography workspace")],
        ["Ctrl+Shift+3", qsTr("the Assets workspace")],
        ["Ctrl+Shift+4", qsTr("the Export workspace")],
        ["Ctrl+Tab", qsTr("Next Document")],
        ["Ctrl+F6", qsTr("Next Document")],
        ["Ctrl+Shift+Tab", qsTr("Previous Document")],
        ["Ctrl+Shift+F6", qsTr("Previous Document")],
        ["Tab", qsTr("Canvas Only")],
        ["F1", qsTr("the User Guide")],
        ["F10", qsTr("the menu bar")],
        ["Alt+M", qsTr("the menu bar")],
        ["Escape", qsTr("Cancel")],
        ["Shift+D", qsTr("Drawing Modes")],
        ["X", qsTr("Fill or Stroke focus")],
        ["Shift+X", qsTr("Swap Fill and Stroke")],
        ["D", qsTr("Default Colours")],
        ["/", qsTr("No Paint")],
        ["<", qsTr("Solid Colour")],
        [">", qsTr("Gradient")],
        ["[", qsTr("Smaller Brush")],
        ["]", qsTr("Larger Brush")],
        ["?", qsTr("the shortcut sheet")],
        ["Shift+/", qsTr("the shortcut sheet")],
        ["Space", qsTr("the temporary Hand")],
        ["Return", qsTr("Finish Path")],
        ["Enter", qsTr("Finish Path")],
        ["Backspace", qsTr("Delete Last Point")],
        ["Delete", qsTr("Delete")],
        ["Left", qsTr("Nudge")],
        ["Right", qsTr("Nudge")],
        ["Up", qsTr("Nudge")],
        ["Down", qsTr("Nudge")]
    ]
    readonly property var namedKeys: ({
        esc: "Esc", escape: "Esc", tab: "Tab", backspace: "Backspace", "return": "Return", enter: "Enter", space: "Space",
        ins: "Ins", insert: "Ins", del: "Del", "delete": "Del", home: "Home", end: "End",
        pgup: "PgUp", pageup: "PgUp", pgdown: "PgDown", pagedown: "PgDown", left: "Left", right: "Right", up: "Up", down: "Down"
    })
    // Symbols a US keyboard reaches with Shift: "Shift+/" and "?" are one key press.
    readonly property var shiftedKeys: ({ "`": "~", "1": "!", "2": "@", "3": "#", "4": "$", "5": "%", "6": "^", "7": "&", "8": "*", "9": "(", "0": ")", "-": "_", "=": "+", "[": "{", "]": "}", "\\": "|", ";": ":", "'": "\"", ",": "<", ".": ">", "/": "?" })

    // One key with optional modifiers, or null when the text is not that.
    function parseSequence(text) {
        let t = String(text).trim()
        const p = { ctrl: false, shift: false, alt: false, meta: false, key: "" }
        // Modifiers come off the front, so the key left over may itself be "+".
        for (;;) {
            const m = /^(ctrl|control|shift|alt|meta)\s*\+\s*(?=.)/i.exec(t)
            if (!m) break
            const name = m[1].toLowerCase() === "control" ? "ctrl" : m[1].toLowerCase()
            if (p[name]) return null
            p[name] = true
            t = t.slice(m[0].length)
        }
        if (t.length === 1 && t !== " ") p.key = t.toUpperCase().length === 1 ? t.toUpperCase() : t
        else if (/^f([1-9]|1[0-9]|2[0-4])$/i.test(t)) p.key = t.toUpperCase()
        else p.key = namedKeys[t.toLowerCase()] || ""
        return p.key === "" ? null : p
    }
    function spellSequence(p) {
        return (p.ctrl ? "Ctrl+" : "") + (p.shift ? "Shift+" : "") + (p.alt ? "Alt+" : "") + (p.meta ? "Meta+" : "") + p.key
    }
    // The spelling two sequences share when they are the same key press.
    function pressOf(p) {
        const q = { ctrl: p.ctrl, shift: p.shift, alt: p.alt, meta: p.meta, key: p.key }
        if (q.shift && shiftedKeys[q.key] !== undefined) { q.key = shiftedKeys[q.key]; q.shift = false }
        else if (q.shift && Object.values(shiftedKeys).indexOf(q.key) >= 0) q.shift = false
        return spellSequence(q)
    }
    // Why a tool cannot have this sequence, or "" when it can.
    function refusal(itemId, text) {
        const p = parseSequence(text)
        if (!p) return qsTr("“%1” is not a key sequence, so nothing was changed. Use one key, alone or with Ctrl, Shift or Alt: for example V, Shift+M or Alt+Shift+P.").arg(text)
        const want = pressOf(p)
        for (const row of builtIn) {
            const q = parseSequence(row[0])
            if (q && pressOf(q) === want) return qsTr("“%1” already belongs to %2, so it was not assigned.").arg(spellSequence(p)).arg(row[1])
        }
        for (const it of allItems) {
            if (it.id === itemId) continue
            const q = parseSequence(backend.shortcutFor(it.id, it.defaultSeq))
            if (q && pressOf(q) === want) return qsTr("“%1” already belongs to the %2, so it was not assigned.").arg(spellSequence(p)).arg(it.label)
        }
        return ""
    }

    readonly property var allItems: ToolShortcuts.bindings.map(b => ({
        id: "tool." + b.tool,
        label: qsTr("%1 Tool").arg(toolLabels[b.tool] || (b.tool.charAt(0).toUpperCase() + b.tool.slice(1))),
        defaultSeq: b.sequence
    }))
    readonly property var filteredItems: {
        const q = filterText.trim().toLowerCase()
        if (!q) return allItems
        return allItems.filter(it => it.label.toLowerCase().indexOf(q) >= 0 || it.id.toLowerCase().indexOf(q) >= 0 || it.defaultSeq.toLowerCase().indexOf(q) >= 0)
    }

    onOpened: { filterText = ""; conflictNote = "" }
    background: Rectangle { color: Theme.panelRaised; border.color: Theme.borderStrong; radius: Theme.rMenu }

    contentItem: ColumnLayout {
        spacing: Theme.s2
        Text {
            text: qsTr("Keyboard Shortcuts")
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; font.weight: Theme.wHeading
            color: Theme.textPrimary
        }
        Text {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: qsTr("Customise tool shortcuts. Enter one key, alone or with Ctrl, Shift or Alt (for example V, Shift+M or Alt+Shift+P) and press Enter; clear the field to leave a tool without a key. A key that a command or another tool already uses is refused. Changes apply immediately and persist across sessions.")
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
        }
        SearchField {
            id: searchField
            objectName: "shortcutsSearch"
            Layout.fillWidth: true
            placeholder: qsTr("Filter tools or shortcuts…")
            tip: qsTr("Filter the shortcut list by tool name or key sequence.")
            text: root.filterText
            onAccepted: v => root.filterText = v
            onCleared: root.filterText = ""
        }
        Text {
            Layout.fillWidth: true
            visible: root.conflictNote !== ""
            text: root.conflictNote
            wrapMode: Text.WordWrap
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.warning
        }
        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            color: Theme.panelBg
            border.color: Theme.border
            radius: Theme.rControl
            ListView {
                id: shortcutList
                objectName: "shortcutsList"
                anchors.fill: parent
                anchors.margins: 2
                clip: true
                model: root.filteredItems
                boundsBehavior: Flickable.StopAtBounds
                C.ScrollBar.vertical: ScrollBar {}
                delegate: Rectangle {
                    id: rowItem
                    required property var modelData
                    required property int index
                    readonly property string currentSeq: {
                        const _ = backend.customShortcuts
                        return backend.shortcutFor(modelData.id, modelData.defaultSeq)
                    }
                    readonly property bool isCustom: currentSeq !== modelData.defaultSeq
                    readonly property string shownSeq: currentSeq === root.noneSeq ? "" : currentSeq
                    width: shortcutList.width - 6
                    height: 36
                    color: index % 2 === 0 ? "transparent" : Theme.controlBg
                    Row {
                        anchors.fill: parent
                        anchors.leftMargin: Theme.s2
                        anchors.rightMargin: Theme.s2
                        spacing: Theme.s2
                        Text {
                            width: parent.width - 210
                            anchors.verticalCenter: parent.verticalCenter
                            elide: Text.ElideRight
                            text: rowItem.modelData.label + (rowItem.isCustom ? qsTr(" (custom)") : "")
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                            color: rowItem.isCustom ? Theme.accent : Theme.textPrimary
                        }
                        C.TextField {
                            id: seqInput
                            objectName: "shortcutInput_" + rowItem.modelData.id
                            width: 118
                            height: 26
                            anchors.verticalCenter: parent.verticalCenter
                            text: rowItem.shownSeq
                            placeholderText: qsTr("None")
                            placeholderTextColor: Theme.textMuted
                            selectByMouse: true
                            hoverEnabled: true
                            color: Theme.textPrimary
                            font.family: Theme.monoFamily; font.pixelSize: Theme.fsControl
                            Accessible.name: qsTr("Shortcut for %1").arg(rowItem.modelData.label)
                            background: Rectangle {
                                color: Theme.panelRaised
                                border.color: seqInput.activeFocus ? Theme.accent : Theme.border
                                radius: Theme.rControl
                            }
                            onEditingFinished: {
                                const val = text.trim()
                                if (val === rowItem.shownSeq) return
                                if (val === "" || val.toLowerCase() === "none") {
                                    root.conflictNote = ""
                                    backend.setCustomShortcut(rowItem.modelData.id, root.noneSeq)
                                } else {
                                    root.conflictNote = root.refusal(rowItem.modelData.id, val)
                                    if (root.conflictNote === "") {
                                        const seq = root.spellSequence(root.parseSequence(val))
                                        const std = root.parseSequence(rowItem.modelData.defaultSeq)
                                        backend.setCustomShortcut(rowItem.modelData.id, std && root.spellSequence(std) === seq ? "" : seq)
                                    }
                                }
                                text = Qt.binding(() => rowItem.shownSeq)
                            }
                            Tooltip {
                                visible: seqInput.hovered && !seqInput.activeFocus
                                text: qsTr("Shortcut for %1").arg(rowItem.modelData.label)
                                detail: qsTr("Default: %1. Type a key sequence and press Enter, or clear the field for no key.").arg(rowItem.modelData.defaultSeq)
                            }
                        }
                        ToolButton {
                            objectName: "shortcutReset_" + rowItem.modelData.id
                            width: 68
                            anchors.verticalCenter: parent.verticalCenter
                            text: qsTr("Reset")
                            showLabel: true
                            enabled: rowItem.isCustom
                            tip: qsTr("Restore the default shortcut (%1) for %2.").arg(rowItem.modelData.defaultSeq, rowItem.modelData.label)
                            onClicked: {
                                // The default may have been given to another tool in the meantime.
                                root.conflictNote = root.refusal(rowItem.modelData.id, rowItem.modelData.defaultSeq)
                                if (root.conflictNote === "") backend.setCustomShortcut(rowItem.modelData.id, "")
                            }
                        }
                    }
                }
            }
        }
        Row {
            Layout.alignment: Qt.AlignRight
            spacing: Theme.s2
            ToolButton {
                objectName: "shortcutsResetAll"
                text: qsTr("Reset All Defaults")
                showLabel: true
                enabled: Object.keys(backend.customShortcuts || {}).length > 0
                tip: qsTr("Clear all custom keyboard shortcuts and restore OmaVector defaults.")
                onClicked: { root.conflictNote = ""; backend.resetCustomShortcuts() }
            }
            ToolButton {
                objectName: "shortcutsClose"
                text: qsTr("Done")
                showLabel: true
                checked: true
                tip: qsTr("Close the Keyboard Shortcuts editor.")
                onClicked: root.close()
            }
        }
    }
}
