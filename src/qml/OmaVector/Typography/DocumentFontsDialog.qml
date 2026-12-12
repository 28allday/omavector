pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

C.Popup {
    id: root
    modal: true
    focus: true
    anchors.centerIn: parent
    width: Math.min(1000, parent.width - 48)
    height: Math.min(650, parent.height - 32)
    padding: Theme.s4
    property var fonts: []
    property var installed: []
    property string family: ""
    property string replacement: ""
    property var preview: ({})
    property var diagnostics: ({})
    property string page: "diagnostics"
    property string resultMessage: ""
    property bool refreshing: false
    readonly property var selectedFont: fonts.find(f => f.family === family) || null
    readonly property bool isolated: backend.editingSymbol !== "" || backend.editingPattern !== "" || backend.editingClip !== ""
    readonly property var choices: installed.filter(f => f.toLowerCase().indexOf(search.text.toLowerCase()) >= 0)
    readonly property bool ready: preview.canReplace === true && preview.family === family && preview.replacement === replacement && choices.indexOf(replacement) >= 0 && !isolated

    function refresh() {
        refreshing = true
        installed = backend.fontFamilies()
        fonts = backend.documentFonts(true)
        if (!fonts.some(f => f.family === family)) family = fonts.length ? fonts[0].family : ""
        if (!replacement || installed.indexOf(replacement) < 0) {
            const fallback = selectedFont ? selectedFont.resolved : ""
            replacement = installed.indexOf(fallback) >= 0 && fallback !== family ? fallback
                : installed.indexOf("Inter") >= 0 && family !== "Inter" ? "Inter"
                : installed.find(f => f !== family) || ""
        }
        if (choices.indexOf(replacement) < 0) replacement = choices.length ? choices[0] : ""
        refreshing = false
        queuePreview()
        queueDiagnostics()
    }
    function queueDiagnostics() { diagnostics = ({}); if (visible) diagnosticsTimer.restart() }
    function queuePreview() { preview = ({}); if (visible) previewTimer.restart() }
    function applyReplacement() {
        if (!ready) return
        const from = family, to = replacement
        const count = backend.replaceDocumentFont(from, to)
        refresh()
        resultMessage = count > 0 ? qsTr("Replaced %1 with %2 in %3 text object(s) and saved style(s). Undo restores the original fonts.").arg(from).arg(to).arg(count) : qsTr("No fonts were changed.")
    }
    onFamilyChanged: { resultMessage = ""; queuePreview(); queueDiagnostics() }
    onReplacementChanged: queuePreview()
    onChoicesChanged: if (!refreshing && choices.indexOf(replacement) < 0) replacement = choices.length ? choices[0] : ""
    onOpened: { resultMessage = ""; search.text = ""; refresh() }
    onClosed: { previewTimer.stop(); diagnosticsTimer.stop(); refreshTimer.stop(); preview = ({}); diagnostics = ({}); }
    Timer { id: diagnosticsTimer; interval: 80; onTriggered: if (root.visible) root.diagnostics = root.family ? backend.documentFontDiagnostics(root.family) : ({}) }
    Timer { id: previewTimer; interval: 100; onTriggered: if (root.visible) root.preview = backend.fontReplacementPreview(root.family, root.replacement) }
    Timer { id: refreshTimer; interval: 60; onTriggered: if (root.visible) root.refresh() }
    Connections {
        target: backend
        function onStructureChanged() { if (root.visible) { root.preview = ({}); refreshTimer.restart() } }
        function onAppearanceChanged() { if (root.visible) refreshTimer.restart() }
        function onDocumentChanged() { if (root.visible) refreshTimer.restart() }
    }
    background: Rectangle { color: Theme.panelRaised; border.width: Theme.hairline; border.color: Theme.borderStrong; radius: Theme.rMenu }
    contentItem: Column {
        spacing: Theme.s3
        Row {
            width: parent.width; spacing: Theme.s2
            Text { width: parent.width - refreshButton.width - Theme.s2; text: qsTr("Document Fonts"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; font.weight: Theme.wHeading; color: Theme.textPrimary }
            ToolButton { tip: qsTr("Scan the document’s fonts again."); id: refreshButton; text: qsTr("Refresh"); showLabel: true; onClicked: root.refresh() }
        }
        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Inspect requested faces and character coverage, or replace a family throughout the document. Includes mixed text, hidden objects, definitions, saved styles and overflow."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textSecondary }
        Row {
            width: parent.width; height: root.height - 180; spacing: Theme.s3
            Rectangle {
                width: 280; height: parent.height; color: Theme.panelBg; border.color: Theme.border; radius: Theme.rControl
                ListView {
                    id: fontList; objectName: "documentFontsList"
                    anchors.fill: parent; anchors.margins: 1; clip: true
                    model: root.fonts
                    boundsBehavior: Flickable.StopAtBounds
                    C.ScrollBar.vertical: ScrollBar {}
                    delegate: C.ItemDelegate {
                        id: entry
                        required property var modelData
                        width: fontList.width; height: 72
                        highlighted: root.family === modelData.family
                        onClicked: root.family = modelData.family
                        background: Rectangle { color: entry.highlighted ? Theme.controlBg : "transparent" }
                        contentItem: Column {
                            spacing: 3
                            Text { width: parent.width; text: entry.modelData.family; textFormat: Text.PlainText; elide: Text.ElideRight; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                            Text { text: entry.modelData.missing ? qsTr("Missing family") : entry.modelData.missingOccurrences ? qsTr("Missing glyphs") : entry.modelData.faceProblems ? qsTr("Face substitution") : entry.modelData.fallbackOccurrences ? qsTr("Uses fallback glyphs") : entry.modelData.generic ? qsTr("Generic family") : qsTr("Family installed"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: entry.modelData.missing || entry.modelData.faceProblems || entry.modelData.missingOccurrences ? Theme.warning : Theme.textMuted }
                            Text { text: qsTr("%1 text object(s) · %2 saved style(s)").arg(entry.modelData.objects).arg(entry.modelData.styles); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                        }
                    }
                }
                Text { anchors.centerIn: parent; visible: root.fonts.length === 0; text: qsTr("No font references in this document."); width: parent.width - 32; wrapMode: Text.WordWrap; horizontalAlignment: Text.AlignHCenter; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textMuted }
            }
            Column {
                width: parent.width - 280 - Theme.s3; height: parent.height; spacing: Theme.s2
                Text { width: parent.width; text: root.family || qsTr("Choose a document font"); textFormat: Text.PlainText; elide: Text.ElideRight; font.family: Theme.fontFamily; font.pixelSize: Theme.fsTitle; color: Theme.textPrimary }
                Row {
                    id: pageTabs; spacing: Theme.s2
                    ToolButton { tip: qsTr("List the faces and glyphs this family resolves to."); objectName: "fontDiagnosticsTab"; text: qsTr("Faces & glyphs"); showLabel: true; checkable: true; checked: root.page === "diagnostics"; onClicked: root.page = "diagnostics" }
                    ToolButton { tip: qsTr("Swap this family for another everywhere in the document."); objectName: "fontReplacementTab"; text: qsTr("Replace family"); showLabel: true; checkable: true; checked: root.page === "replace"; onClicked: root.page = "replace" }
                }
                Flickable {
                    objectName: "fontDiagnosticsView"
                    visible: root.page === "diagnostics"
                    width: parent.width; height: parent.height - 64
                    contentWidth: width; contentHeight: diagnosticContent.implicitHeight
                    clip: true; boundsBehavior: Flickable.StopAtBounds
                    C.ScrollBar.vertical: ScrollBar {}
                    Column {
                        id: diagnosticContent; width: parent.width - 12; spacing: Theme.s2
                        Text { width: parent.width; wrapMode: Text.WordWrap; text: !root.family ? qsTr("Choose a family to inspect.") : root.diagnostics.faces === undefined ? qsTr("Checking faces and glyphs…") : qsTr("%1 face issue(s) · %2 fragment(s) with missing glyphs · %3 using fallback fonts").arg(root.diagnostics.faceProblems).arg(root.diagnostics.missingOccurrences).arg(root.diagnostics.fallbackOccurrences); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: root.diagnostics.faceProblems || root.diagnostics.missingOccurrences ? Theme.warning : Theme.textSecondary }
                        Repeater {
                            model: root.diagnostics.faces || []
                            Rectangle {
                                id: faceRow
                                required property var modelData
                                property bool showLocations: false
                                width: diagnosticContent.width; height: faceContent.implicitHeight + 20
                                color: Theme.panelBg; border.color: Theme.border; radius: Theme.rControl
                                Column {
                                    id: faceContent; x: 10; y: 10; width: parent.width - 20; spacing: 4
                                    Text { width: parent.width; text: faceRow.modelData.requested + (faceRow.modelData.axes ? " · " + faceRow.modelData.axes : ""); textFormat: Text.PlainText; wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                                    Text { width: parent.width; text: qsTr("Resolved: %1 %2 · weight %3").arg(faceRow.modelData.resolvedFamily).arg(faceRow.modelData.resolvedStyle).arg(faceRow.modelData.resolvedWeight); textFormat: Text.PlainText; wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                                    Text { width: parent.width; text: faceRow.modelData.problem ? faceRow.modelData.messages.join(" ") : faceRow.modelData.status === "embedded" ? qsTr("This font is stored with the document. Missing characters are listed below.") : faceRow.modelData.status === "generic" ? qsTr("Generic family resolved by this system.") : qsTr("Requested face is available."); textFormat: Text.PlainText; wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: faceRow.modelData.problem ? Theme.warning : Theme.textMuted }
                                    ToolButton { tip: qsTr("Show where this face is used."); text: qsTr("%1 object(s) · %2 saved style(s) · %3").arg(faceRow.modelData.objects).arg(faceRow.modelData.styles).arg(faceRow.showLocations ? qsTr("Hide locations") : qsTr("Show locations")); showLabel: true; onClicked: faceRow.showLocations = !faceRow.showLocations }
                                    Text { visible: faceRow.showLocations; width: parent.width; text: faceRow.modelData.locations.join("\n") + (faceRow.modelData.locationCount > 12 ? qsTr("\n…and %1 more locations").arg(faceRow.modelData.locationCount - 12) : ""); textFormat: Text.PlainText; wrapMode: Text.WrapAnywhere; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                }
                            }
                        }
                        Text { visible: (root.diagnostics.glyphs || []).length > 0; text: qsTr("Character coverage"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                        Repeater {
                            model: root.diagnostics.glyphs || []
                            Rectangle {
                                id: glyphRow
                                required property var modelData
                                width: diagnosticContent.width; height: glyphContent.implicitHeight + 20
                                color: Theme.panelBg; border.color: Theme.border; radius: Theme.rControl
                                Column {
                                    id: glyphContent; x: 10; y: 10; width: parent.width - 20; spacing: 4
                                    Text { width: parent.width; text: (glyphRow.modelData.kind === "missing" ? qsTr("Missing glyph: %1") : qsTr("Fallback: %1")).arg(glyphRow.modelData.text) + " · " + glyphRow.modelData.codepoints; textFormat: Text.PlainText; wrapMode: Text.WrapAnywhere; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: glyphRow.modelData.kind === "missing" ? Theme.warning : Theme.textPrimary }
                                    Text { width: parent.width; text: glyphRow.modelData.requested + " · " + (glyphRow.modelData.kind === "missing" ? qsTr("No complete glyph coverage; this text may show boxes.") : qsTr("Uses %1").arg(glyphRow.modelData.fallbackFonts.join(", "))); textFormat: Text.PlainText; wrapMode: Text.WordWrap; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                                    Text { width: parent.width; text: qsTr("%1 occurrence(s)").arg(glyphRow.modelData.occurrences) + "\n" + glyphRow.modelData.locations.join("\n") + (glyphRow.modelData.locationCount > 12 ? qsTr("\n…and %1 more locations").arg(glyphRow.modelData.locationCount - 12) : ""); textFormat: Text.PlainText; wrapMode: Text.WrapAnywhere; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                                }
                            }
                        }
                        Text { visible: root.diagnostics.truncated === true; width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Showing the first 200 distinct fragments. Counts include all checked text."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                        Text { width: parent.width; wrapMode: Text.WordWrap; text: qsTr("Fallback fonts can supply characters absent from the primary face. Check complex scripts and emoji visually; coverage does not verify their shaping or colour artwork."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                    }
                }
                Column {
                    visible: root.page === "replace"
                    width: parent.width; spacing: Theme.s2
                    Text { width: parent.width; wrapMode: Text.WordWrap; text: root.selectedFont && root.selectedFont.missing ? qsTr("Not installed. Default fallback: %1.").arg(root.selectedFont.resolved) : qsTr("Choose an installed replacement to compare the type sample."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: root.selectedFont && root.selectedFont.missing ? Theme.warning : Theme.textMuted }
                    SearchField { tip: qsTr("Filter the installed families.");
                        id: search; objectName: "replacementFontSearch"; width: parent.width; placeholder: qsTr("Search installed families…")
                    }
                    ComboField { tip: qsTr("The installed family to use instead."); objectName: "replacementFont"; width: parent.width; caption: qsTr("Replace with"); model: root.choices; currentIndex: model.indexOf(root.replacement); displayText: root.replacement || qsTr("No matching fonts"); onActivated: i => root.replacement = model[i] }
                    Row {
                        width: parent.width; spacing: Theme.s2
                        Repeater {
                            model: [qsTr("Current"), qsTr("Replacement")]
                            Column {
                                required property int index
                                required property string modelData
                                width: (parent.width - Theme.s2) / 2; spacing: Theme.s1
                                Text { text: modelData; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                                Rectangle {
                                    width: parent.width; height: Math.max(70, root.height - 540); color: Theme.panelBg; border.color: Theme.border
                                    Image { objectName: index === 0 ? "fontPreviewBefore" : "fontPreviewAfter"; anchors.fill: parent; anchors.margins: 1; source: (index === 0 ? root.preview.before : root.preview.after) || ""; fillMode: Image.PreserveAspectFit }
                                }
                            }
                        }
                    }
                    Text { width: parent.width; wrapMode: Text.WordWrap; text: root.preview.sample ? qsTr("Layout sample: %1. Both views use the same scale.").arg(root.preview.sample) : qsTr("Select a different replacement family to preview."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                    Text { width: parent.width; visible: root.preview.afterOverflow === true; wrapMode: Text.WordWrap; text: root.preview.threaded ? qsTr("This story continues in linked frames. Check the document after replacing.") : qsTr("Some text does not fit the area frame with this replacement."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.warning }
                }
            }
        }
        Text { width: parent.width; height: 38; wrapMode: Text.WordWrap; text: root.isolated ? qsTr("Finish editing the symbol, pattern or mask before replacing document fonts.") : root.resultMessage || (root.page === "diagnostics" ? qsTr("These checks do not change the document. Refresh after installing fonts; choose Replace family to compare an alternative.") : qsTr("Sizes, weights, italics, colours, spacing and other formatting are kept. Font metrics can change line breaks and overflow.")); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: root.isolated ? Theme.warning : Theme.textSecondary }
        Row {
            anchors.right: parent.right; spacing: Theme.s2
            ToolButton { tip: qsTr("Close the dialog."); objectName: "documentFontsClose"; text: qsTr("Close"); showLabel: true; onClicked: root.close() }
            ToolButton { tip: qsTr("Replace the family in every object and saved style."); objectName: "replaceDocumentFont"; text: qsTr("Replace throughout document"); showLabel: true; visible: root.page === "replace"; enabled: root.ready; onClicked: root.applyReplacement() }
        }
    }
}
