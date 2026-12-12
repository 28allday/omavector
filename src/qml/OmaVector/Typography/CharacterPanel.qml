pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import OmaVector.Illustrate

// Character controls: family, style, size, leading, kerning,
// tracking, scale, baseline shift, language, and the font's variable axes.
Item {
    id: root
    property var workspace: null
    // One text object or several; the fields show the first one and changes go to all.
    readonly property bool hasText: backend.selectionAllText === undefined ? backend.selectionIsText : backend.selectionAllText
    readonly property var axes: backend.fontAxes(backend.selectionFontFamily)

    EmptyState {
        anchors.fill: parent
        visible: !root.hasText
        iconName: "type"; title: qsTr("No text selected")
        description: qsTr("Select a text object, or press T and click (point text) or drag (area text) on the canvas.")
    }
    Flickable {
        anchors.fill: parent
        visible: root.hasText
        contentHeight: col.implicitHeight
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        C.ScrollBar.vertical: ScrollBar {}
        Column {
            id: col
            width: parent.width
            PanelSection {
                title: qsTr("Characters")
                visible: backend.editRangeLength > 0 || backend.selectionHasRuns
                Row {
                    spacing: Theme.s2
                    Icon { anchors.verticalCenter: parent.verticalCenter; name: "text-cursor-input"; size: 14; color: backend.editRangeLength > 0 ? Theme.accent : Theme.textMuted }
                    Text { anchors.verticalCenter: parent.verticalCenter; width: 200; wrapMode: Text.WordWrap; text: backend.editRangeLength > 0 ? qsTr("Font, size, weight, italic, colour, tracking, glyph scale, baseline and decoration now apply to the %1 selected character(s).").arg(backend.editRangeLength) : qsTr("This text has mixed formatting. Select characters in the inline editor to format a range; Ctrl+B, Ctrl+I and Ctrl+U work there too."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                }
                Row {
                    spacing: Theme.s1
                    ToolButton { tip: qsTr("Format the whole text object rather than just the selected characters."); visible: backend.editRangeLength > 0; text: qsTr("Whole text"); showLabel: true; onClicked: backend.clearEditRange() }
                    ToolButton { tip: qsTr("Strip all formatting from the selection back to the text’s defaults."); visible: backend.selectionHasRuns; text: qsTr("Plain text"); showLabel: true; onClicked: backend.clearAllRuns() }
                }
            }
            PanelSection {
                title: qsTr("Font")
                ComboField { tip: qsTr("The font family of the selected text."); width: parent.width - Theme.s2 * 2; caption: qsTr("Family"); model: backend.fontFamilies(); currentIndex: model.indexOf(backend.selectionFontFamily); displayText: backend.selectionFontFamily; onActivated: i => backend.selectionFontFamily = model[i] }
                Row {
                    width: parent.width - Theme.s2 * 2
                    spacing: Theme.s2
                    ComboField { tip: qsTr("The weight or style within the family."); width: (parent.width - Theme.s2) / 2; caption: qsTr("Weight"); model: ["100", "200", "300", "400", "500", "600", "700", "800", "900"]; currentIndex: Math.max(0, model.indexOf(String(Math.round(backend.selectionFontWeight / 100) * 100))); onActivated: i => backend.selectionFontWeight = parseInt(model[i]) }
                    Column {
                        width: (parent.width - Theme.s2) / 2
                        spacing: 2
                        Text { text: qsTr("Style"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                        Row {
                            spacing: Theme.s1
                            ToolButton { tip: qsTr("Italic on or off."); text: qsTr("Italic"); showLabel: true; checkable: true; checked: backend.selectionItalic; onClicked: backend.selectionItalic = !backend.selectionItalic }
                            ToolButton { tip: qsTr("Underline the selected text."); text: "U"; showLabel: true; checkable: true; checked: backend.selectionDecoration.indexOf("underline") >= 0; onClicked: backend.selectionDecoration = backend.selectionDecoration.indexOf("underline") >= 0 ? backend.selectionDecoration.replace("underline", "").trim() : (backend.selectionDecoration + " underline").trim() }
                            ToolButton { tip: qsTr("Strike through the selected text."); text: "S"; showLabel: true; checkable: true; checked: backend.selectionDecoration.indexOf("line-through") >= 0; onClicked: backend.selectionDecoration = backend.selectionDecoration.indexOf("line-through") >= 0 ? backend.selectionDecoration.replace("line-through", "").trim() : (backend.selectionDecoration + " line-through").trim() }
                        }
                    }
                }
                Text { width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; visible: backend.fontStyles(backend.selectionFontFamily).length > 0; text: qsTr("Styles in this family: %1").arg(backend.fontStyles(backend.selectionFontFamily).join(", ")); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            }
            PanelSection {
                title: qsTr("Size and spacing")
                Grid {
                    columns: 2; columnSpacing: Theme.s2; rowSpacing: Theme.s1
                    ValueField { tip: qsTr("Font size in pixels."); width: 118; label: qsTr("Size"); suffix: " px"; decimals: 1; step: 1; from: 1; to: 2000; value: backend.selectionFontSize; onEdited: v => backend.selectionFontSize = v }
                    ValueField { tip: qsTr("Leading: the distance from one baseline to the next."); width: 118; label: qsTr("Leading"); suffix: " px"; decimals: 1; step: 1; from: 0; to: 4000; value: backend.selectionLeading > 0 ? backend.selectionLeading : backend.selectionAutoLeading; onEdited: v => backend.selectionLeading = v }
                    ValueField { tip: qsTr("Tracking: extra space between every letter, in thousandths of an em."); width: 118; label: qsTr("Tracking"); decimals: 2; step: 0.5; from: -100; to: 500; value: backend.selectionTracking; onEdited: v => backend.selectionTracking = v }
                    ValueField { tip: qsTr("Extra space between words."); width: 118; label: qsTr("Word"); decimals: 2; step: 0.5; from: -100; to: 500; value: backend.selectionWordSpacing; onEdited: v => backend.selectionWordSpacing = v }
                    ValueField { tip: qsTr("Scale character widths in point text, for the selected characters or the whole story."); width: 118; label: qsTr("Glyph X"); showLabel: true; enabled: backend.selectionTextKind === "point"; mixed: backend.selectionCharacterScaleXMixed; suffix: "%"; decimals: 3; step: 5; from: 0.001; to: 10000; value: backend.selectionCharacterScaleX; onEdited: v => backend.selectionCharacterScaleX = v }
                    ValueField { tip: qsTr("Scale character heights in point text while retaining paragraph spacing."); width: 118; label: qsTr("Glyph Y"); showLabel: true; enabled: backend.selectionTextKind === "point"; mixed: backend.selectionCharacterScaleYMixed; suffix: "%"; decimals: 3; step: 5; from: 0.001; to: 10000; value: backend.selectionCharacterScaleY; onEdited: v => backend.selectionCharacterScaleY = v }
                    ValueField { tip: qsTr("Raise or lower the selection from the baseline."); width: 118; label: qsTr("Baseline"); suffix: " px"; decimals: 1; step: 1; from: -1000; to: 1000; value: backend.selectionBaselineShift; onEdited: v => backend.selectionBaselineShift = v }
                    Row {
                        spacing: Theme.s1
                        height: Theme.hControl
                        Toggle { tip: qsTr("Use the font’s kerning pairs to tighten letter fits."); anchors.verticalCenter: parent.verticalCenter; label: qsTr("Kerning"); checked: backend.selectionFeatures["kern"] === undefined || backend.selectionFeatures["kern"] !== 0; onToggled: backend.setSelectionFeature("kern", checked) }
                    }
                }
                Row {
                    spacing: Theme.s1
                    Text { anchors.verticalCenter: parent.verticalCenter; text: backend.selectionLeadingMixed ? qsTr("Mixed leading") : qsTr("Current leading = %1 px").arg(backend.selectionAutoLeading.toFixed(2)); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                    Toggle { tip: qsTr("Calculate leading from character size and the paragraph's automatic leading percentage. The manual value is retained."); label: qsTr("Auto"); checked: backend.selectionLeadingAutomatic; onToggled: backend.selectionLeadingAutomatic = checked }
                }
            }
            PanelSection {
                title: qsTr("Whole-text layout scale")
                Row {
                    spacing: Theme.s2
                    ValueField { tip: qsTr("Scale the completed text layout horizontally, including its spacing."); width: 118; label: qsTr("Layout X"); showLabel: true; suffix: "%"; decimals: 0; step: 5; from: 1; to: 1000; value: backend.selectionScaleX; onEdited: v => backend.selectionScaleX = v }
                    ValueField { tip: qsTr("Scale the completed text layout vertically, including baseline and paragraph spacing."); width: 118; label: qsTr("Layout Y"); showLabel: true; suffix: "%"; decimals: 0; step: 5; from: 1; to: 1000; value: backend.selectionScaleY; onEdited: v => backend.selectionScaleY = v }
                }
            }
            PanelSection {
                title: qsTr("Case and language")
                SegmentedControl { tips: [qsTr("As typed."), qsTr("ALL CAPITALS."), qsTr("all lower case."), qsTr("Each Word Capitalised.")]; tip: qsTr("Show the text as typed, all capitals, all lower case, or with each word capitalised.");
                    labels: [qsTr("Aa"), qsTr("AA"), qsTr("aa"), qsTr("Aa Bb")]
                    currentIndex: ["", "uppercase", "lowercase", "capitalize"].indexOf(backend.selectionCase)
                    onActivated: i => backend.selectionCase = ["", "uppercase", "lowercase", "capitalize"][i]
                }
                Row {
                    width: parent.width - Theme.s2 * 2
                    spacing: Theme.s2
                    Text { anchors.verticalCenter: parent.verticalCenter; width: 64; text: qsTr("Language"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                    Rectangle {
                        width: parent.width - 64 - Theme.s2; height: Theme.hControl; radius: Theme.rControl
                        color: Theme.controlBg; border.width: Theme.hairline; border.color: langInput.activeFocus ? Theme.accent : Theme.border
                        TextInput {
                            HoverHandler { id: langHover } Tooltip { visible: langHover.hovered && !parent.activeFocus; detail: qsTr("Language tag for the text, such as en or de; it picks the hyphenation and OpenType locale.") }
                            id: langInput
                            anchors.fill: parent; anchors.leftMargin: Theme.s2
                            verticalAlignment: TextInput.AlignVCenter
                            text: backend.selectionLanguage
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                            color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                            onEditingFinished: { if (text !== backend.selectionLanguage) backend.selectionLanguage = text; focus = false }
                            Text { visible: langInput.text === "" && !langInput.activeFocus; anchors.verticalCenter: parent.verticalCenter; text: qsTr("en-GB"); font: langInput.font; color: Theme.textMuted }
                        }
                    }
                }
                Toggle { tip: qsTr("Run the text vertically, columns from right to left."); label: qsTr("Vertical (point text: columns right to left)"); checked: backend.selectionVertical; onToggled: backend.selectionVertical = checked }
            }
            PanelSection {
                title: qsTr("Variable axes")
                trailing: IconButton { iconName: "rotate-ccw"; text: qsTr("Reset axes"); tip: qsTr("Put every variable-font axis of the selected text back to the font's default."); enabled: Object.keys(backend.selectionAxes).length > 0; onClicked: backend.clearSelectionAxes() }
                Text { visible: root.axes.length === 0; width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("“%1” is not a variable font. Inter Variable, for instance, has weight and optical size.").arg(backend.selectionFontFamily); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                Repeater {
                    model: root.axes
                    Column {
                        id: axisRow
                        required property var modelData
                        readonly property real current: backend.selectionAxes[modelData.tag] !== undefined ? backend.selectionAxes[modelData.tag] : (modelData.tag === "wght" ? backend.selectionFontWeight : modelData.def)
                        width: parent.width - Theme.s2 * 2
                        spacing: 2
                        Row {
                            width: parent.width
                            Text { width: parent.width - 60; text: axisRow.modelData.name; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            Text { width: 60; horizontalAlignment: Text.AlignRight; text: axisRow.modelData.tag; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                        }
                        SliderField { tip: qsTr("A variable-font axis; drag to change it."); width: parent.width; labelWidth: 0; from: axisRow.modelData.min; to: axisRow.modelData.max; value: axisRow.current; decimals: axisRow.modelData.max - axisRow.modelData.min > 20 ? 0 : 1; onEditingFinished: v => backend.setSelectionAxis(axisRow.modelData.tag, v) }
                    }
                }
            }
        }
    }
}
