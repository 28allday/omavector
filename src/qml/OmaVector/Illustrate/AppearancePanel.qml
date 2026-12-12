pragma ComponentBehavior: Bound
import QtQuick
import OmaVector.Ui

// The appearance stack, first-class and separate from the
// object tree: every fill and stroke as a row (extras above the base pair,
// top of the list = painted last), the live effects in order, object
// opacity and blend, and the graphic styles. Rows read the first selected
// object; edits apply to every selected object.
Item {
    id: root
    property var shell: null
    // paintInfo() is a call, so the rows re-read it on every change.
    property int rev: 0
    Connections { target: backend; function onAppearanceChanged() { root.rev++ } function onSelectionChanged() { root.rev++ } }
    readonly property var extras: (root.rev, backend.appearanceExtras)
    readonly property var effects: (root.rev, backend.appearanceEffects)
    // The one effect row open for editing: "<target>:<index>", "" for none.
    property string expandedEffect: ""

    // One paint row: the base fill/stroke or an extra. `target` is what the
    // colour popup edits; `index` is the extra's position (-1 = base).
    component PaintRow: Column {
        id: row
        required property string target
        required property string kind          // fill | stroke
        property int extraIndex: -1
        property bool itemEnabled: true
        property real width_: 1
        property bool dashed: false
        property string blend: "normal"
        readonly property bool base: extraIndex < 0
        readonly property var info: (root.rev, backend.paintInfo(target))
        // This row's own effects, listed under it.
        readonly property var fx: (root.rev, backend.itemEffects(target))
        width: parent ? parent.width : 300
        spacing: 0
        Rectangle {
        width: parent.width
        height: Theme.hEffectRow + Theme.s1
        color: hover.hovered ? Theme.hovered(Theme.panelBg) : "transparent"
        opacity: row.itemEnabled ? 1 : 0.5
        HoverHandler { id: hover }
        ColorPopup { id: popup; target: row.target; parent: well; y: well.height + Theme.s1 }
        ContextMenu {
            id: menu
            MenuAction { text: qsTr("Add Effect to this Row…"); onTriggered: { addEffectMenu.target = row.target; addEffectMenu.popup() } }
            MenuAction { text: qsTr("Duplicate"); visible: !row.base; onTriggered: backend.duplicateExtra(row.extraIndex) }
            MenuAction { text: qsTr("Move Up"); visible: !row.base; enabled: row.extraIndex < root.extras.length - 1; onTriggered: backend.moveExtra(row.extraIndex, 1) }
            MenuAction { text: qsTr("Move Down"); visible: !row.base; enabled: row.extraIndex > 0; onTriggered: backend.moveExtra(row.extraIndex, -1) }
            MenuAction { text: row.itemEnabled ? qsTr("Bypass") : qsTr("Enable"); visible: !row.base; onTriggered: backend.setExtraEnabled(row.extraIndex, !row.itemEnabled) }
            MenuAction { text: backend.strokeBelow ? qsTr("Stroke Above Fill") : qsTr("Stroke Below Fill"); visible: row.base; onTriggered: backend.strokeBelow = !backend.strokeBelow }
            MenuAction { text: qsTr("Dashed"); checkable: true; checked: row.dashed; visible: row.kind === "stroke"; onTriggered: { if (row.base) backend.dashed = !row.dashed; else backend.setExtraDashed(row.extraIndex, !row.dashed) } }
            MenuAction { text: qsTr("Uniform Width (drop the width profile)"); visible: row.base && row.kind === "stroke" && backend.selectionStrokeVariable; onTriggered: backend.clearStrokeProfile() }
            MenuAction { text: qsTr("Remove"); visible: !row.base; onTriggered: backend.removeExtra(row.extraIndex) }
        }
        Row {
            anchors.left: parent.left; anchors.leftMargin: Theme.s1
            anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s1
            IconButton { tip: qsTr("Switch this paint on or off without losing its colour.");
                anchors.verticalCenter: parent.verticalCenter
                implicitWidth: 20; implicitHeight: 20
                iconName: row.base ? (row.info.none ? "ban" : "circle-dot") : (row.itemEnabled ? "eye" : "eye-off")
                text: row.base ? (row.info.none ? qsTr("None — click to paint") : qsTr("Painted — click for none")) : (row.itemEnabled ? qsTr("Bypass") : qsTr("Enable"))
                iconColor: row.base ? (row.info.none ? Theme.textMuted : Theme.textSecondary) : (row.itemEnabled ? Theme.textSecondary : Theme.textMuted)
                onClicked: { if (row.base) backend.setPaintNone(row.target, !row.info.none); else backend.setExtraEnabled(row.extraIndex, !row.itemEnabled) }
            }
            SwatchButton { tip: qsTr("The colour of this fill or stroke; click to edit."); id: well; anchors.verticalCenter: parent.verticalCenter; swatch: row.info.color; none: row.info.none; stops: row.info.stops; patternId: row.info.patternId; size: Theme.hControl - 2; label: qsTr("Edit colour"); onClicked: popup.open() }
            Text {
                anchors.verticalCenter: parent.verticalCenter; width: 46
                text: row.kind === "fill" ? qsTr("Fill") : qsTr("Stroke")
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; font.weight: row.base ? Theme.wNormal : Theme.wHeading
                color: Theme.textPrimary
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter; width: row.kind === "stroke" ? 0 : 60
                visible: row.kind !== "stroke"
                text: row.info.none ? qsTr("None") : row.info.kind === "linear" ? qsTr("Linear") : row.info.kind === "radial" ? qsTr("Radial") : row.info.kind === "pattern" ? qsTr("Pattern") : row.info.kind === "reference" ? qsTr("Not drawn") : ("#" + Qt.rgba(row.info.color.r, row.info.color.g, row.info.color.b, 1).toString().substr(1, 6).toUpperCase())
                elide: Text.ElideRight
                font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
            }
            ValueField { tip: qsTr("Width of this stroke.");
                anchors.verticalCenter: parent.verticalCenter; width: 60
                visible: row.kind === "stroke"
                value: row.width_; from: 0; to: 1000; step: 0.5; decimals: 1; suffix: " px"
                onEdited: v => { if (row.base) backend.strokeWidth = v; else backend.setExtraStrokeWidth(row.extraIndex, v) }
            }
            ValueField { tip: qsTr("Opacity of this fill or stroke on its own.");
                anchors.verticalCenter: parent.verticalCenter; width: 58
                value: Math.round(row.info.opacity * 100); from: 0; to: 100; step: 5; decimals: 0; suffix: "%"
                label: ""
                onEdited: v => backend.setPaintOpacity(row.target, v / 100)
            }
            ComboField { tip: qsTr("How this paint blends with what is below it.");
                anchors.verticalCenter: parent.verticalCenter; width: 100
                visible: !row.base
                model: ["normal", "multiply", "screen", "overlay", "darken", "lighten", "color-dodge", "color-burn", "hard-light", "soft-light", "difference", "exclusion"]
                currentIndex: Math.max(0, model.indexOf(row.blend))
                onActivated: i => backend.setExtraBlend(row.extraIndex, model[i])
            }
        }
        Row {
            anchors.right: parent.right; anchors.rightMargin: Theme.s1; anchors.verticalCenter: parent.verticalCenter
            spacing: 0
            Text { visible: row.fx.length > 0; anchors.verticalCenter: parent.verticalCenter; text: "fx " + row.fx.length; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.accent; rightPadding: Theme.s1 }
            IconButton { tip: qsTr("Duplicate, move or remove this row."); implicitWidth: 20; implicitHeight: 20; iconName: "ellipsis-vertical"; text: qsTr("Row options"); onClicked: menu.popup() }
        }
        }
        // The row's effects, indented beneath it.
        Column {
            objectName: "itemEffects"
            width: parent.width
            visible: row.fx.length > 0
            leftPadding: Theme.s3
            spacing: 0
            Repeater { model: row.fx; delegate: EffectRow { target: row.target; listLength: row.fx.length; width: row.width - Theme.s3 } }
        }
    }

    // One live effect: a row, and its parameters when expanded.
    component EffectRow: Column {
        id: erow
        required property var modelData
        property string target: ""             // "" = the object's list, else a row of the stack
        // Length of the list this effect sits in: the object's, or its row's.
        property int listLength: root.effects.length
        readonly property int index: modelData.index
        readonly property string key: target + ":" + index
        readonly property bool expanded: root.expandedEffect === key
        width: parent ? parent.width : 300
        spacing: 0
        ContextMenu {
            id: emenu
            MenuAction { text: qsTr("Duplicate"); onTriggered: backend.duplicateEffect(erow.index, erow.target) }
            MenuAction { text: qsTr("Move Up"); enabled: erow.index > 0; onTriggered: backend.moveEffect(erow.index, -1, erow.target) }
            MenuAction { text: qsTr("Move Down"); enabled: erow.index < erow.listLength - 1; onTriggered: backend.moveEffect(erow.index, 1, erow.target) }
            MenuAction { text: erow.modelData.group === "path" && erow.target === "" ? qsTr("Expand into Geometry") : qsTr("Expand Appearance…"); onTriggered: backend.expandEffect(erow.index, erow.target) }
            MenuAction { text: qsTr("Remove"); onTriggered: backend.removeEffect(erow.index, erow.target) }
        }
        Rectangle {
            width: parent.width; height: Theme.hEffectRow + Theme.s1
            color: ehover.hovered ? Theme.hovered(Theme.panelBg) : "transparent"
            opacity: erow.modelData.enabled ? 1 : 0.5
            HoverHandler { id: ehover }
            TapHandler { onTapped: root.expandedEffect = erow.expanded ? "" : erow.key }
            Tooltip { visible: ehover.hovered; text: erow.modelData.label; detail: qsTr("Click opens or closes its settings; the eye skips it; the menu moves or removes it.") }
            Row {
                anchors.left: parent.left; anchors.leftMargin: Theme.s1
                anchors.verticalCenter: parent.verticalCenter
                spacing: Theme.s1
                IconButton { tip: qsTr("Skip this effect for now without deleting it."); anchors.verticalCenter: parent.verticalCenter; implicitWidth: 20; implicitHeight: 20; iconName: erow.modelData.enabled ? "eye" : "eye-off"; text: erow.modelData.enabled ? qsTr("Bypass") : qsTr("Enable"); iconColor: erow.modelData.enabled ? Theme.textSecondary : Theme.textMuted; onClicked: backend.setEffectEnabled(erow.index, !erow.modelData.enabled, erow.target) }
                Icon { anchors.verticalCenter: parent.verticalCenter; name: erow.modelData.group === "path" ? "spline" : erow.modelData.group === "copies" ? "copy" : "sparkles"; size: 14; color: Theme.accent }
                Text { anchors.verticalCenter: parent.verticalCenter; text: erow.modelData.label; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; font.weight: Theme.wHeading; color: Theme.textPrimary }
                Text { anchors.verticalCenter: parent.verticalCenter; text: erow.modelData.summary; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                Rectangle { anchors.verticalCenter: parent.verticalCenter; visible: erow.modelData.hasColor; width: 12; height: 12; radius: 2; color: erow.modelData.color; border.width: 1; border.color: Theme.border }
            }
            Row {
                anchors.right: parent.right; anchors.rightMargin: Theme.s1; anchors.verticalCenter: parent.verticalCenter
                spacing: 0
                Icon { anchors.verticalCenter: parent.verticalCenter; name: erow.expanded ? "chevron-up" : "chevron-down"; size: 14; color: Theme.textMuted }
                IconButton { tip: qsTr("Move or remove the effect."); implicitWidth: 20; implicitHeight: 20; iconName: "ellipsis-vertical"; text: qsTr("Effect options"); onClicked: emenu.popup() }
            }
        }
        Column {
            width: parent.width
            visible: erow.expanded
            leftPadding: Theme.s4; rightPadding: Theme.s2; bottomPadding: Theme.s2
            spacing: Theme.s1
            Repeater {
                model: erow.modelData.specs
                delegate: Item {
                    id: spec
                    required property var modelData
                    width: parent ? parent.width - Theme.s4 - Theme.s2 : 0
                    height: Theme.hControl
                    SliderField { tip: qsTr("Adjust the value, then release to apply the effect.");
                        anchors.fill: parent
                        visible: spec.modelData.key !== "round"
                        label: spec.modelData.label; labelWidth: 78
                        from: spec.modelData.min; to: spec.modelData.max; suffix: spec.modelData.suffix
                        decimals: spec.modelData.key === "copies" ? 0 : 1
                        value: erow.modelData.params[spec.modelData.key] !== undefined ? erow.modelData.params[spec.modelData.key] : 0
                        onEditingFinished: v => backend.setEffectParam(erow.index, spec.modelData.key, v, erow.target)
                    }
                    Toggle { tip: qsTr("Switch this option of the effect on or off.");
                        anchors.left: parent.left; anchors.verticalCenter: parent.verticalCenter
                        visible: spec.modelData.key === "round"
                        label: spec.modelData.label
                        checked: (erow.modelData.params[spec.modelData.key] || 0) > 0.5
                        onToggled: backend.setEffectParam(erow.index, spec.modelData.key, checked ? 1 : 0, erow.target)
                    }
                }
            }
            Row {
                visible: erow.modelData.hasColor
                width: parent.width - Theme.s4 - Theme.s2
                spacing: Theme.s2
                Text { anchors.verticalCenter: parent.verticalCenter; width: 78; text: qsTr("Colour"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                Rectangle { anchors.verticalCenter: parent.verticalCenter; width: Theme.hControl; height: Theme.hControl; radius: Theme.rControl; color: erow.modelData.color; border.width: Theme.hairline; border.color: Theme.borderStrong }
                Rectangle {
                    anchors.verticalCenter: parent.verticalCenter
                    width: 82; height: Theme.hControl; radius: Theme.rControl
                    color: Theme.controlBg; border.width: Theme.hairline; border.color: hexIn.activeFocus ? Theme.accent : Theme.border
                    TextInput {
                        id: hexIn
                        anchors.fill: parent; anchors.leftMargin: Theme.s2
                        verticalAlignment: TextInput.AlignVCenter
                        text: Qt.rgba(erow.modelData.color.r, erow.modelData.color.g, erow.modelData.color.b, 1).toString().substr(1, 6).toUpperCase()
                        font.family: Theme.monoFamily; font.pixelSize: Theme.fsControl
                        color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                        validator: RegularExpressionValidator { regularExpression: /[0-9a-fA-F]{6}/ }
                        onEditingFinished: { if (text.length === 6) backend.setEffectColor(erow.index, "#" + text, erow.target); focus = false }
                    }
                }
                Repeater {
                    model: ["#000000", "#FFFFFF", "#FF3DA6", "#27C2FF", "#FFE066"]
                    Rectangle { required property string modelData; anchors.verticalCenter: parent ? parent.verticalCenter : undefined; width: 14; height: 14; radius: 3; color: modelData; border.width: 1; border.color: Theme.border; TapHandler { onTapped: backend.setEffectColor(erow.index, parent.color, erow.target) } HoverHandler { id: quickHover } Tooltip { visible: quickHover.hovered; detail: qsTr("A quick colour for the effect.") } }
                }
            }
            SliderField { tip: qsTr("Opacity of the whole object.");
                visible: erow.modelData.hasColor
                width: parent.width - Theme.s4 - Theme.s2
                label: qsTr("Opacity"); labelWidth: 78; from: 0; to: 100; decimals: 0; suffix: "%"
                value: Math.round(erow.modelData.opacity * 100)
                onEditingFinished: v => backend.setEffectOpacity(erow.index, v / 100, erow.target)
            }
        }
    }

    EmptyState {
        anchors.fill: parent
        visible: backend.selectedCount === 0
        iconName: "layers"; title: qsTr("No appearance to show")
        description: qsTr("Select an object. New shapes take the fill and stroke shown in the options bar.")
    }
    ContextMenu {
        id: addEffectMenu
        // "" adds to the object; a row's ⋮ menu sets its target first.
        property string target: ""
        MenuAction { text: qsTr("Blur…"); onTriggered: backend.addEffect("blur", addEffectMenu.target) }
        MenuAction { text: qsTr("Drop Shadow…"); onTriggered: backend.addEffect("drop-shadow", addEffectMenu.target) }
        MenuAction { text: qsTr("Inner Shadow…"); onTriggered: backend.addEffect("inner-shadow", addEffectMenu.target) }
        MenuAction { text: qsTr("Outer Glow…"); onTriggered: backend.addEffect("outer-glow", addEffectMenu.target) }
        MenuAction { text: qsTr("Inner Glow…"); onTriggered: backend.addEffect("inner-glow", addEffectMenu.target) }
        MenuAction { text: qsTr("Feather…"); onTriggered: backend.addEffect("feather", addEffectMenu.target) }
        MenuAction { text: qsTr("Recolour…"); onTriggered: backend.addEffect("recolor", addEffectMenu.target) }
        MenuAction { text: qsTr("Offset Path…"); onTriggered: backend.addEffect("offset", addEffectMenu.target) }
        MenuAction { text: qsTr("Round Corners…"); onTriggered: backend.addEffect("round-corners", addEffectMenu.target) }
        MenuAction { text: qsTr("Zigzag…"); onTriggered: backend.addEffect("zigzag", addEffectMenu.target) }
        MenuAction { text: qsTr("Roughen…"); onTriggered: backend.addEffect("roughen", addEffectMenu.target) }
        MenuAction { text: qsTr("Warp: Arc…"); onTriggered: backend.addEffect("warp-arc", addEffectMenu.target) }
        MenuAction { text: qsTr("Warp: Flag…"); onTriggered: backend.addEffect("warp-flag", addEffectMenu.target) }
        MenuAction { text: qsTr("Warp: Twist…"); onTriggered: backend.addEffect("warp-twist", addEffectMenu.target) }
        MenuAction { text: qsTr("Transform Copies…"); visible: addEffectMenu.target === ""; onTriggered: backend.addEffect("transform", addEffectMenu.target) }
    }
    ContextMenu {
        id: moreMenu
        MenuAction { text: qsTr("Expand Appearance"); enabled: backend.selectionHasStack || backend.selectionHasBrush; onTriggered: backend.expandAppearance() }
        MenuAction { text: qsTr("Clear Appearance"); enabled: backend.selectionHasStack; onTriggered: backend.clearAppearance() }
        MenuAction { text: qsTr("Reduce to Basic Appearance"); onTriggered: backend.reduceToBasicAppearance() }
    }
    Flickable {
        anchors.fill: parent
        visible: backend.selectedCount > 0
        contentHeight: col.implicitHeight
        clip: true
        Column {
            id: col
            width: parent.width
            PanelSection {
                title: backend.selectionType || qsTr("Object")
                trailing: Row {
                    spacing: 0
                    IconButton { tip: qsTr("Add another fill on top of the existing paint."); implicitWidth: 22; implicitHeight: 22; iconName: "square"; text: qsTr("Add new fill"); onClicked: backend.addFill() }
                    IconButton { tip: qsTr("Add another stroke on top of the existing paint."); implicitWidth: 22; implicitHeight: 22; iconName: "circle-dashed"; text: qsTr("Add new stroke"); onClicked: backend.addStroke() }
                    IconButton { tip: qsTr("Add a live effect: offset, roughen, shadow, blur and more."); implicitWidth: 22; implicitHeight: 22; iconName: "sparkles"; text: qsTr("Add effect"); onClicked: { addEffectMenu.target = ""; addEffectMenu.popup() } }
                    IconButton { tip: qsTr("Expand the appearance into plain artwork, clear it back to defaults, or reduce it to one fill and stroke."); implicitWidth: 22; implicitHeight: 22; iconName: "ellipsis"; text: qsTr("Expand, clear, reduce"); onClicked: moreMenu.popup() }
                }
                // Extras, top of the stack first (painted last).
                Column {
                    id: extrasCol
                    objectName: "appearanceStack"
                    width: parent.width - Theme.s2 * 2
                    spacing: 0
                    Repeater {
                        model: root.extras.length
                        delegate: PaintRow {
                            required property int index
                            // The list can shrink before this delegate goes, so every read is guarded.
                            readonly property var item: index < root.extras.length ? root.extras[root.extras.length - 1 - index] : null
                            target: item ? "extra:" + item.index : "fill"
                            kind: item ? item.kind : "fill"
                            extraIndex: item ? item.index : -1
                            itemEnabled: item ? item.enabled : true
                            width_: item ? item.width : 1
                            dashed: item ? item.dashed : false
                            blend: item ? item.blend : "normal"
                        }
                    }
                    // The base pair, in paint order.
                    PaintRow { target: backend.strokeBelow ? "fill" : "stroke"; kind: backend.strokeBelow ? "fill" : "stroke"; width_: backend.strokeWidth; dashed: backend.dashed }
                    PaintRow { target: backend.strokeBelow ? "stroke" : "fill"; kind: backend.strokeBelow ? "stroke" : "fill"; width_: backend.strokeWidth; dashed: backend.dashed }
                }
                Row {
                    width: parent.width - Theme.s2 * 2
                    spacing: Theme.s2
                    SliderField { tip: qsTr("Opacity of the whole object."); anchors.verticalCenter: parent.verticalCenter; width: parent.width - 130; label: qsTr("Opacity"); labelWidth: 52; from: 0; to: 100; decimals: 0; suffix: "%"; value: Math.round(backend.opacity * 100); onEditingFinished: v => backend.opacity = v / 100 }
                    ComboField { tip: qsTr("How the whole object blends with what is below it.");
                        anchors.verticalCenter: parent.verticalCenter
                        width: 122
                        model: ["normal", "multiply", "screen", "overlay", "darken", "lighten", "color-dodge", "color-burn", "hard-light", "soft-light", "difference", "exclusion"]
                        currentIndex: Math.max(0, model.indexOf(backend.blend))
                        onActivated: i => backend.blend = model[i]
                    }
                }
            }
            PanelSection {
                title: qsTr("Effects") + (root.effects.length ? "  " + root.effects.length : "")
                trailing: IconButton { tip: qsTr("Choose an effect to add to the selection."); implicitWidth: 22; implicitHeight: 22; iconName: "plus"; text: qsTr("Add effect"); onClicked: { addEffectMenu.target = ""; addEffectMenu.popup() } }
                Column {
                    objectName: "effectsList"
                    width: parent.width - Theme.s2 * 2
                    spacing: 0
                    Repeater { model: root.effects; delegate: EffectRow {} }
                }
                Text { visible: root.effects.length === 0; width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("fx  —  none on the object. Add one with ✦ or from the Effect menu; a row's ⋮ menu puts an effect on that fill or stroke alone. Path effects reshape the outline; the rest work on pixels and stay live until expanded."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                Text { visible: root.effects.length > 0; width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("Raster effects render at 1 px per document unit at 100 % zoom; export scale applies. Click a row to edit it."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            }
            PanelSection {
                title: qsTr("Graphic styles")
                Row {
                    width: parent.width - Theme.s2 * 2
                    spacing: Theme.s2
                    Rectangle {
                        width: parent.width - saveBtn.width - Theme.s2; height: Theme.hControl; radius: Theme.rControl
                        color: Theme.controlBg; border.width: Theme.hairline; border.color: newStyle.activeFocus ? Theme.accent : Theme.border
                        TextInput {
                            id: newStyle
                            objectName: "newGraphicStyleName"
                            anchors.fill: parent; anchors.leftMargin: Theme.s2
                            verticalAlignment: TextInput.AlignVCenter
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                            color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                            onAccepted: { if (text.trim() !== "") { backend.saveGraphicStyle(text.trim()); text = "" }; focus = false }
                            Text { visible: newStyle.text === "" && !newStyle.activeFocus; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Save this appearance as…"); font: newStyle.font; color: Theme.textMuted }
                        }
                    }
                    ToolButton { tip: qsTr("Save this appearance as a graphic style to apply elsewhere."); id: saveBtn; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Save"); showLabel: true; enabled: newStyle.text.trim() !== ""; onClicked: { backend.saveGraphicStyle(newStyle.text.trim()); newStyle.text = "" } }
                }
                Flow {
                    objectName: "graphicStyles"
                    width: parent.width - Theme.s2 * 2
                    spacing: Theme.s1
                    Repeater {
                        model: backend.documentGraphicStyles
                        delegate: Rectangle {
                            id: chip
                            required property var modelData
                            width: chipRow.implicitWidth + Theme.s2 * 2; height: Theme.hControl
                            radius: Theme.rControl
                            color: chipHover.hovered ? Theme.controlHover : Theme.controlBg
                            border.width: Theme.hairline; border.color: Theme.border
                            HoverHandler { id: chipHover }
                            TapHandler { onTapped: backend.applyGraphicStyle(chip.modelData.name) }
                            Tooltip { visible: chipHover.hovered; text: chip.modelData.name; detail: qsTr("Click applies this whole appearance to the selection.") }
                            Row {
                                id: chipRow
                                anchors.centerIn: parent
                                spacing: Theme.s1
                                Rectangle { anchors.verticalCenter: parent.verticalCenter; width: 10; height: 10; radius: 2; color: chip.modelData.color; border.width: 1; border.color: Theme.border }
                                Text { anchors.verticalCenter: parent.verticalCenter; text: chip.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: chip.modelData.preset ? Theme.textSecondary : Theme.textPrimary }
                                IconButton { tip: qsTr("Delete this graphic style; objects keep their look."); anchors.verticalCenter: parent.verticalCenter; visible: !chip.modelData.preset; implicitWidth: 16; implicitHeight: 16; iconName: "x"; text: qsTr("Delete style"); onClicked: backend.deleteGraphicStyle(chip.modelData.name) }
                            }
                        }
                    }
                }
                Text { width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("Click a style to apply the whole appearance. Grey names are built in; yours are saved with the document."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            }
        }
    }
}
