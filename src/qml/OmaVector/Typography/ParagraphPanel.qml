import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import OmaVector.Illustrate

// Paragraph controls: alignment, the kind of text object and
// its frame, and where text on a path starts.
Item {
    id: root
    property var workspace: null
    // One text object or several; the fields show the first one and changes go to all.
    readonly property bool hasText: backend.selectionAllText === undefined ? backend.selectionIsText : backend.selectionAllText
    // Paragraph scope, the frame's own geometry and tab stops belong to one story.
    readonly property bool single: backend.selectionIsText
    readonly property string kind: backend.selectionTextKind

    EmptyState {
        anchors.fill: parent
        visible: !root.hasText
        iconName: "align-start-vertical"; title: qsTr("No text selected")
        description: qsTr("Paragraph settings apply to the selected text objects.")
    }
    Flickable {
        objectName: "paragraphScroller"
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
                title: qsTr("Paragraph scope")
                visible: root.single
                SegmentedControl {
                    labels: [qsTr("All paragraphs"), qsTr("Selected paragraphs")]
                    tips: [qsTr("Changes below apply to every paragraph in the story."), qsTr("Changes below apply only to the paragraphs the text selection touches.")]
                    tip: qsTr("Whether the paragraph settings below change the whole story or only the selected paragraphs.")
                    currentIndex: backend.paragraphEditContext ? 1 : 0
                    onActivated: i => backend.paragraphEditContext = i === 1
                }
                Text { width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: backend.paragraphEditContext ? qsTr("Applies to the paragraphs touched by the text selection, or the paragraph at the caret. A soft line break stays in the same paragraph.") : qsTr("Applies each changed setting to every paragraph in the story. Other paragraph settings stay as they are."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                Text { visible: backend.selectionParagraphFormat.mixed.length > 0; width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("The selection contains mixed paragraph formatting."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                ToolButton { visible: backend.paragraphEditContext; text: qsTr("Use story defaults"); showLabel: true; tip: qsTr("Remove paragraph overrides from the selected paragraphs."); onClicked: backend.clearParagraphFormatting(backend.editRangeStart, backend.editRangeLength) }
            }
            PanelSection {
                title: qsTr("Alignment")
                SegmentedControl { tips: [qsTr("Lines start at the left edge."), qsTr("Lines are centred."), qsTr("Lines end at the right edge."), qsTr("Lines stretch to both edges.")]; tip: qsTr("How lines sit in the frame: left, centred, right or justified to both edges.");
                    icons: ["align-start-vertical", "align-center-vertical", "align-end-vertical", "align-horizontal-justify-center"]
                    names: [qsTr("Left"), qsTr("Centre"), qsTr("Right"), qsTr("Justify")]
                    currentIndex: ["left", "center", "right", "justify"].indexOf(backend.selectionTextAlign)
                    onActivated: i => backend.selectionTextAlign = ["left", "center", "right", "justify"][i]
                }
                Row {
                    spacing: Theme.s2
                    Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Direction"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                    SegmentedControl { tips: [qsTr("Direction from the characters themselves."), qsTr("Left to right."), qsTr("Right to left.")]; tip: qsTr("Reading direction: from the text itself, left to right, or right to left.");
                        anchors.verticalCenter: parent.verticalCenter
                        labels: [qsTr("From text"), qsTr("Left to right"), qsTr("Right to left")]
                        currentIndex: Math.max(0, ["", "ltr", "rtl"].indexOf(backend.selectionDirection))
                        onActivated: i => backend.selectionDirection = ["", "ltr", "rtl"][i]
                    }
                }
                Toggle { tip: qsTr("Run the text vertically, columns from right to left."); label: root.kind === "area" ? qsTr("Vertical (columns right to left in the frame)") : qsTr("Vertical (columns right to left)"); checked: backend.selectionVertical; onToggled: backend.selectionVertical = checked }
                Text { visible: root.kind !== "area" && backend.selectionTextAlign === "justify"; width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("Justification needs an area text frame."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.warning }
            }
            PanelSection {
                title: qsTr("Text object")
                // "On Path" shows only for text already on a path: getting there takes
                // a text and a path selected together (Type ▸ Text on Path).
                SegmentedControl {
                    objectName: "textObjectKind"
                    readonly property bool onPath: root.kind === "path"
                    tips: onPath ? [qsTr("Text that grows as you type from a point."), qsTr("Text that wraps inside a frame."), qsTr("Text that runs along a path.")] : [qsTr("Text that grows as you type from a point."), qsTr("Text that wraps inside a frame.")]
                    tip: qsTr("A point text grows as you type; an area fits a frame. To run text along a path, select the text and the path together and choose Text on Path.")
                    labels: onPath ? [qsTr("Point"), qsTr("Area"), qsTr("On Path")] : [qsTr("Point"), qsTr("Area")]
                    currentIndex: root.kind === "area" ? 1 : onPath ? 2 : 0
                    onActivated: i => { if (i === 0) { if (root.kind === "path") backend.releaseTextPath(); else backend.setSelectionTextKind("point") } else if (i === 1) { if (root.kind === "path") backend.releaseTextPath(); backend.setSelectionTextKind("area") } }
                }
                Text { width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: root.kind === "area" ? qsTr("Area text wraps inside its frame. Drag the frame's handles or set it below.") : root.kind === "path" ? qsTr("The text follows its path. Slide it with the start offset; Release puts it back as point text.") : qsTr("Point text grows from its anchor. Drag with the Type tool for an area frame, or select this text and a path and choose Text on Path."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                Grid {
                    visible: root.kind === "area"
                    columns: 2; columnSpacing: Theme.s2; rowSpacing: Theme.s1
                    ValueField { tip: qsTr("Left edge of the text frame."); width: 118; enabled: root.single; label: "X"; decimals: 1; step: 1; from: -100000; to: 100000; value: backend.selectionTextBox.x; onEdited: v => backend.setSelectionTextBox(v, backend.selectionTextBox.y, backend.selectionTextBox.width, backend.selectionTextBox.height) }
                    ValueField { tip: qsTr("Top edge of the text frame."); width: 118; enabled: root.single; label: "Y"; decimals: 1; step: 1; from: -100000; to: 100000; value: backend.selectionTextBox.y; onEdited: v => backend.setSelectionTextBox(backend.selectionTextBox.x, v, backend.selectionTextBox.width, backend.selectionTextBox.height) }
                    ValueField { tip: qsTr("Width of the text frame."); width: 118; enabled: root.single; label: "W"; decimals: 1; step: 1; from: 1; to: 100000; value: backend.selectionTextBox.width; onEdited: v => backend.setSelectionTextBox(backend.selectionTextBox.x, backend.selectionTextBox.y, v, backend.selectionTextBox.height) }
                    ValueField { tip: qsTr("Height of the text frame."); width: 118; enabled: root.single; label: "H"; decimals: 1; step: 1; from: 1; to: 100000; value: backend.selectionTextBox.height; onEdited: v => backend.setSelectionTextBox(backend.selectionTextBox.x, backend.selectionTextBox.y, backend.selectionTextBox.width, v) }
                    ValueField { objectName: "areaTextColumns"; tip: qsTr("Number of columns in this area text frame."); width: 118; label: qsTr("Cols"); decimals: 0; step: 1; from: 1; to: 12; value: backend.selectionTextColumns; onEdited: v => backend.selectionTextColumns = Math.round(v) }
                    ValueField { objectName: "areaTextGutter"; tip: qsTr("Horizontal gap between columns."); width: 118; label: qsTr("Gutter"); suffix: " px"; decimals: 1; step: 1; from: 0; to: 500; enabled: backend.selectionTextColumns > 1; value: backend.selectionTextColumnGutter; onEdited: v => backend.selectionTextColumnGutter = v }
                }
                Toggle {
                    objectName: "areaTextAutoSize"
                    visible: root.kind === "area"
                    label: qsTr("Auto-size height")
                    tip: qsTr("Expand the area text frame vertically instead of clipping overflowing lines.")
                    checked: backend.selectionTextAutoSize
                    onToggled: backend.selectionTextAutoSize = checked
                }
                Row {
                    visible: root.kind === "area" && root.single
                    spacing: Theme.s2
                    Icon { anchors.verticalCenter: parent.verticalCenter; name: backend.selectionTextOverflow ? "triangle-alert" : "circle-check"; size: Theme.szIcon; color: backend.selectionTextOverflow ? Theme.danger : Theme.success }
                    Text { anchors.verticalCenter: parent.verticalCenter; text: backend.selectionTextOverflow ? qsTr("The story does not fit — enlarge the frame or the text overflows") : qsTr("%1 line(s) fit the frame").arg(backend.selectionLineCount); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: backend.selectionTextOverflow ? Theme.danger : Theme.textMuted }
                }
                SliderField { tip: qsTr("Where along the path the text starts, as a percentage of its length."); visible: root.kind === "path"; width: parent.width - Theme.s2 * 2; label: qsTr("Start"); labelWidth: 48; from: 0; to: 100; suffix: "%"; decimals: 1; value: backend.selectionStartOffset * 100; onEditingFinished: v => backend.selectionStartOffset = v / 100 }
                Row {
                    visible: root.kind === "path"
                    spacing: Theme.s1
                    ToolButton { tip: qsTr("Take the text off the path and leave both as they were."); text: qsTr("Release from Path"); showLabel: true; onClicked: backend.releaseTextPath() }
                    Text { visible: backend.selectionTextOverflow; anchors.verticalCenter: parent.verticalCenter; text: qsTr("— the path is too short for all of it"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.warning }
                }
            }
            PanelSection {
                title: qsTr("Indents and spacing")
                visible: root.kind === "area" || root.kind === "point"
                Grid {
                    columns: 2; columnSpacing: Theme.s2; rowSpacing: Theme.s1
                    ValueField { tip: qsTr("Indent every line from the left edge."); objectName: "indentLeft"; width: 118; label: qsTr("Left"); suffix: " px"; decimals: 3; step: 1; from: -100000; to: 100000; value: backend.selectionIndentLeft; onEdited: v => backend.selectionIndentLeft = v }
                    ValueField { tip: qsTr("Indent every line from the right edge."); width: 118; label: qsTr("Right"); suffix: " px"; decimals: 3; step: 1; from: -100000; to: 100000; value: backend.selectionIndentRight; onEdited: v => backend.selectionIndentRight = v }
                    ValueField { tip: qsTr("Extra indent for the first line of each paragraph."); width: 118; label: qsTr("First"); suffix: " px"; decimals: 1; step: 1; from: -10000; to: 10000; value: backend.selectionIndentFirst; onEdited: v => backend.selectionIndentFirst = v }
                    Item { width: 118; height: 1 }
                    ValueField { tip: qsTr("Space above each paragraph."); width: 118; label: qsTr("Before"); suffix: " px"; decimals: 1; step: 1; from: 0; to: 10000; value: backend.selectionSpaceBefore; onEdited: v => backend.selectionSpaceBefore = v }
                    ValueField { tip: qsTr("Space below each paragraph."); width: 118; label: qsTr("After"); suffix: " px"; decimals: 1; step: 1; from: 0; to: 10000; value: backend.selectionSpaceAfter; onEdited: v => backend.selectionSpaceAfter = v }
                }
                Text { width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("A negative first-line indent hangs the first line."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                ValueField { tip: qsTr("Automatic leading as a percentage of each character's font size."); width: 160; label: qsTr("Auto leading"); suffix: "%"; decimals: 3; step: 1; from: 0.01; to: 10000; value: backend.selectionAutoLeadingPercent; onEdited: v => backend.selectionAutoLeadingPercent = v }
                SegmentedControl { labels: [qsTr("Top to top"), qsTr("Bottom to bottom")]; currentIndex: backend.selectionLeadingType; onActivated: i => backend.selectionLeadingType = i; tip: qsTr("The paragraph's method for measuring leading.") }
            }
            PanelSection {
                title: qsTr("Hyphenation")
                visible: root.kind === "area"
                Toggle { tip: qsTr("Break long words at line ends using the dictionary chosen below."); objectName: "hyphenationEnabled"; label: qsTr("Hyphenate long words"); checked: backend.selectionHyphenate; onToggled: backend.selectionHyphenate = checked }
                ComboField { tip: qsTr("The hyphenation dictionary and language.");
                    id: dictionaryPicker
                    objectName: "hyphenationLanguage"
                    width: parent.width - Theme.s2 * 2
                    property var entries: backend.hyphenationLanguages
                    model: entries.map(e => e.name)
                    currentIndex: entries.findIndex(e => e.language === backend.selectionLanguage.toLowerCase().replace(/_/g, "-"))
                    displayText: currentIndex >= 0 ? model[currentIndex] : backend.selectionLanguage || qsTr("English (United Kingdom) · default")
                    Accessible.name: qsTr("Hyphenation language")
                    onActivated: i => backend.selectionLanguage = entries[i].language
                }
                Text { objectName: "hyphenationStatus"; width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: backend.selectionHyphenationDictionary.message; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: backend.selectionHyphenationDictionary.available ? Theme.textMuted : Theme.warning }
                Text { width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("More languages use installed hyphenation dictionaries. Restart after installing a dictionary."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            }
            PanelSection {
                title: qsTr("Tabs")
                visible: root.single && (root.kind === "area" || root.kind === "point")
                SegmentedControl { tips: [qsTr("Tab stops every paragraph in the story uses unless it has its own."), qsTr("Tab stops for the selected paragraph only.")]; tip: qsTr("Set tab stops for the whole story, or for the selected paragraph only.");
                    id: tabScope
                    objectName: "tabScope"
                    labels: [qsTr("Story defaults"), qsTr("Paragraph")]
                    currentIndex: backend.tabParagraph < 0 ? 0 : 1
                    onActivated: i => backend.tabParagraph = i === 0 ? -1 : Math.max(0, backend.tabParagraphs.filter(p => p.start <= backend.editRangeStart).length - 1)
                }
                ComboField { tip: qsTr("Which paragraph’s tab stops to edit.");
                    objectName: "tabParagraphPicker"
                    width: parent.width - Theme.s2 * 2
                    visible: backend.tabParagraph >= 0
                    model: backend.tabParagraphs.map(p => p.name)
                    currentIndex: backend.tabParagraph
                    Accessible.name: qsTr("Paragraph for tab stops")
                    onActivated: i => backend.tabParagraph = i
                }
                Row {
                    visible: backend.tabParagraph >= 0
                    spacing: Theme.s2
                    Text { anchors.verticalCenter: parent.verticalCenter; text: backend.selectionTabOverride ? qsTr("Custom stops") : qsTr("Using story defaults"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                    ToolButton { tip: qsTr("Drop the paragraph’s own tab stops and use the story defaults."); objectName: "resetParagraphTabs"; text: qsTr("Use defaults"); showLabel: true; enabled: backend.selectionTabOverride; onClicked: backend.resetParagraphTabs() }
                }
                TabRuler { width: parent.width - Theme.s2 * 2 }
                Text { width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("Click to add, drag to move, or drag off to remove. Arrow keys move the selected stop; Escape cancels a drag."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                Text { width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: backend.selectionTabs.length === 0 ? qsTr("A Tab in the text jumps to the next stop: every four ems until you add stops here. A leader fills the gap before its stop.") : qsTr("Positions are from the line's left edge. A Tab jumps to the next stop past the pen."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                Repeater {
                    model: backend.selectionTabs
                    Row {
                        required property var modelData
                        required property int index
                        spacing: Theme.s1
                        ValueField { tip: qsTr("Position of the tab stop from the left edge."); width: 92; label: qsTr("At"); suffix: " px"; decimals: 1; step: 4; from: 0; to: 10000; value: parent.modelData.pos; onEdited: v => backend.setTabStop(parent.index, "pos", v) }
                        ComboField { tip: qsTr("How text lines up at the stop: its left, centre, right or decimal point."); width: 96; property var keys: ["left", "center", "right", "decimal"]; model: [qsTr("Left"), qsTr("Centre"), qsTr("Right"), qsTr("Decimal")]; currentIndex: Math.max(0, keys.indexOf(parent.modelData.align)); onActivated: i => backend.setTabStop(parent.index, "align", keys[i]) }
                        ComboField { tip: qsTr("What fills the gap before the stop: nothing, dots, dashes, a rule or middots."); width: 84; property var keys: ["", ".", "-", "_", "·"]; model: [qsTr("None"), qsTr("Dots"), qsTr("Dashes"), qsTr("Rule"), qsTr("Middots")]; currentIndex: Math.max(0, keys.indexOf(parent.modelData.leader)); onActivated: i => backend.setTabStop(parent.index, "leader", keys[i]) }
                        IconButton { tip: qsTr("Remove this tab stop."); iconName: "x"; text: qsTr("Remove stop"); anchors.verticalCenter: parent.verticalCenter; onClicked: backend.removeTabStop(parent.index) }
                    }
                }
                Row {
                    spacing: Theme.s1
                    ToolButton { tip: qsTr("Add a tab stop after the last one."); objectName: "addTabStop"; text: qsTr("Add Stop"); showLabel: true; onClicked: { const last = backend.selectionTabs.length ? backend.selectionTabs[backend.selectionTabs.length - 1].pos : 0; backend.addTabStop(last + Math.max(24, backend.selectionFontSize * 4)) } }
                    ToolButton { tip: qsTr("Remove every tab stop."); text: qsTr("Clear"); showLabel: true; enabled: backend.selectionTabs.length > 0; onClicked: backend.clearTabStops() }
                }
            }
            PanelSection {
                title: qsTr("Threaded frames")
                visible: root.kind === "area"
                Text { objectName: "threadInfo"; width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: backend.selectionLinked ? backend.selectionThreadInfo : qsTr("Select this frame and another area text, then Link: the story flows from the first into the next when it does not fit. Linking any frame of a thread with new frames adds them after its last frame."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: backend.selectionLinked ? Theme.textPrimary : Theme.textMuted }
                Row {
                    spacing: Theme.s1
                    ToolButton { tip: qsTr("Link the selected frames so text flows from one to the next."); text: qsTr("Link Frames"); showLabel: true; enabled: backend.canLinkTextFrames; onClicked: backend.linkTextFrames() }
                    ToolButton { tip: qsTr("Break the link; each frame keeps its own text."); text: qsTr("Unlink"); showLabel: true; enabled: backend.selectionLinked; onClicked: backend.unlinkTextFrames() }
                }
            }
        }
    }
}
