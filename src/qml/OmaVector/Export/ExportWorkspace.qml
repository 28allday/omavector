pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import OmaVector.Canvas

// Export: what to export, in which format, at what scale, to
// which folder under which name — with a live preview rendered by the
// engine that writes the file, validation before anything is written, and
// a queue that runs job after job. A job is a plain map the backend
// understands (backend.defaultExportJob()).
Item {
    id: root
    objectName: "exportWorkspace"
    property var shell: null
    property var job: backend.defaultExportJob()
    onJobChanged: backend.setDocumentUiState("export", root.job)
    Connections {
        target: backend
        function onArtboardOrderAboutToChange() { if (root.target === "artboard" && root.job.artboardId === undefined) root.set("artboardIndex", root.job.artboardIndex) }
        function onDocumentAboutToChange() { backend.setDocumentUiState("export", root.job) }
        function onActiveDocumentChanged() { root.job = backend.documentUiState("export") || backend.defaultExportJob() }
        function onExportFinished(files, failure, cancelled) { if (files.length) root.lastOutput = files[0] }
    }
    // Anything that changes the resolved name or the checks bumps this.
    property int rev: 0
    Connections { target: backend; function onSelectionChanged() { root.rev++ } function onStructureChanged() { root.rev++ } function onDocumentChanged() { root.rev++ } }
    readonly property string resolvedName: (root.rev, backend.expandExportName(root.job))
    readonly property var warnings: root.visible ? (root.rev, backend.validateExport(root.job)) : []
    readonly property int artboardIndex: (root.rev, backend.exportArtboardIndex(root.job))
    readonly property string target: job.target
    readonly property string format: job.format
    readonly property bool raster: format === "png" || format === "jpg" || format === "webp" || format === "tif" || format === "ora" || format === "psd"
    readonly property bool vector: format === "svg" || format === "svgz"
    readonly property var area: {
        root.rev
        if (target === "selection") return backend.selectionExportBounds
        const ab = backend.artboards[root.artboardIndex]
        if ((target === "artboard" || target === "artboards") && ab) return Qt.rect(ab.x, ab.y, ab.width, ab.height)
        if (target === "slices" && backend.slices.length > 0) { const s = backend.slices[0]; return Qt.rect(s.x, s.y, s.width, s.height) }
        return Qt.rect(0, 0, preview.docWidth, preview.docHeight)
    }
    function set(key, value) {
        const j = Object.assign({}, root.job); j[key] = value
        if (key === "artboardIndex" || (key === "target" && value === "artboard" && j.artboardId === undefined)) {
            const board = backend.artboards[j.artboardIndex]
            j.artboardId = board ? board.id : ""
        }
        root.job = j; root.rev++
    }
    // A number or name pattern still being typed goes into the job before
    // the job is exported, queued or saved as a preset.
    function commitPending() {
        Theme.commitPendingEdit(root)
        if (patternInput.text !== root.job.pattern) root.set("pattern", patternInput.text)
    }

    Rectangle { anchors.fill: parent; color: Theme.windowBg }

    SystemFileDialog {
        id: folderDialog
        fileMode: SystemFileDialog.SelectFolder
        title: qsTr("Export folder")
        currentFolder: root.job.folder ? folderDialog.urlFromLocalPath(root.job.folder) : ""
        onAccepted: root.set("folder", selectedPath)
    }

    Row {
        anchors.fill: parent
        spacing: 0
        // ── settings ────────────────────────────────────────────────────
        Rectangle {
            width: 380; height: parent.height
            color: Theme.panelBg
            Rectangle { anchors.right: parent.right; width: Theme.hairline; height: parent.height; color: Theme.border }
            Flickable {
                objectName: "exportSettingsScroll"
                anchors.fill: parent
                contentHeight: settings.implicitHeight
                clip: true
                C.ScrollBar.vertical: ScrollBar {}
                Column {
                    id: settings
                    width: parent.width
                    PanelSectionLite {
                        title: qsTr("Export what")
                        ComboField {
                            objectName: "exportTarget"
                            width: parent.width - Theme.s3 * 2
                            caption: qsTr("Target")
                            tip: qsTr("Export the whole document, one or every artboard, slices, or the selection.")
                            model: [qsTr("Document"), qsTr("Artboard"), qsTr("Every artboard"), qsTr("Slices"), qsTr("Selection")]
                            currentIndex: ["document", "artboard", "artboards", "slices", "selection"].indexOf(root.target)
                            onActivated: i => root.set("target", ["document", "artboard", "artboards", "slices", "selection"][i])
                        }
                        ComboField { tip: qsTr("Which artboard to export.");
                            visible: root.target === "artboard"
                            width: parent.width - Theme.s3 * 2
                            caption: qsTr("Artboard")
                            model: backend.artboards.map(a => a.name)
                            currentIndex: root.artboardIndex
                            onActivated: i => root.set("artboardIndex", i)
                        }
                        // Which artboards: all, or a ticked set carried by id so a reorder or rename keeps it.
                        Column {
                            visible: root.target === "artboards" && backend.artboards.length > 1
                            width: parent.width - Theme.s3 * 2
                            spacing: 2
                            readonly property var picked: root.job.artboardIds || []
                            Toggle { tip: qsTr("Export every artboard as its own file."); label: qsTr("All artboards"); checkable: false; checked: parent.picked.length === 0; onClicked: root.set("artboardIds", []) }
                            Repeater {
                                model: backend.artboards
                                delegate: Toggle {
                                    tip: qsTr("Include this artboard in the export.")
                                    required property var modelData
                                    readonly property var picked: root.job.artboardIds || []
                                    label: modelData.name
                                    checkable: false
                                    checked: picked.length === 0 || picked.indexOf(modelData.id) >= 0
                                    onClicked: {
                                        const all = backend.artboards.map(a => a.id)
                                        let next = picked.length === 0 ? all.slice() : picked.slice()
                                        if (next.indexOf(modelData.id) >= 0) next = next.filter(id => id !== modelData.id); else next.push(modelData.id)
                                        if (next.length === 0) return   // something must export
                                        root.set("artboardIds", next.length === all.length ? [] : all.filter(id => next.indexOf(id) >= 0))
                                    }
                                }
                            }
                        }
                        Text { visible: root.target === "artboards"; text: (root.format === "pdf" || root.format === "ai") ? qsTr("One PDF, a page per artboard.") : qsTr("One file per artboard — {artboard} goes into the name."); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; width: parent.width - Theme.s3 * 2; wrapMode: Text.WordWrap }
                        Text { visible: root.target === "slices"; text: backend.slices.length === 0 ? qsTr("No slices yet — Object ▸ Slices ▸ Make Slice from Selection.") : (root.format === "pdf" || root.format === "ai") ? qsTr("One PDF, a page per slice (%1).").arg(backend.slices.length) : qsTr("One file per slice (%1) — {slice} goes into the name.").arg(backend.slices.length); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; width: parent.width - Theme.s3 * 2; wrapMode: Text.WordWrap }
                    }
                    PanelSectionLite {
                        title: qsTr("Format")
                        ComboField {
                            objectName: "exportFormat"
                            width: parent.width - Theme.s3 * 2
                            caption: qsTr("Format")
                            tip: qsTr("Raster images, editable SVG, print-ready PDF, Illustrator-compatible AI, or interchange formats.")
                            model: ["PNG", "JPEG", "WebP", "TIFF", "ORA", "PSD", "SVG", "SVGZ", "PDF", "AI", "EPS", "DXF"]
                            currentIndex: ["png", "jpg", "webp", "tif", "ora", "psd", "svg", "svgz", "pdf", "ai", "eps", "dxf"].indexOf(root.format)
                            onActivated: i => root.set("format", ["png", "jpg", "webp", "tif", "ora", "psd", "svg", "svgz", "pdf", "ai", "eps", "dxf"][i])
                        }
                        Row {
                            visible: root.raster
                            spacing: Theme.s2
                            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Scale"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                            SegmentedControl { tips: [qsTr("One pixel per point."), qsTr("One and a half pixels per point."), qsTr("Two pixels per point, for high-density screens."), qsTr("Three pixels per point.")]; tip: qsTr("Pixel scale of the raster: 2× writes twice the pixels for high-density screens.");
                                labels: ["1×", "1.5×", "2×", "3×"]
                                currentIndex: [1, 1.5, 2, 3].indexOf(root.job.scale)
                                onActivated: i => root.set("scale", [1, 1.5, 2, 3][i])
                            }
                            ValueField { tip: qsTr("Pixel scale of the raster; any value."); anchors.verticalCenter: parent.verticalCenter; width: 80; value: root.job.scale; from: 0.05; to: 32; step: 0.5; decimals: 2; suffix: "×"; onEdited: v => root.set("scale", v) }
                        }
                        Row {
                            visible: root.raster
                            spacing: Theme.s2
                            Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("Size"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary; width: 36 }
                            ValueField { tip: qsTr("Width of the raster in pixels; changing it sets the scale."); anchors.verticalCenter: parent.verticalCenter; width: 96; value: Math.round(root.area.width * root.job.scale); from: 1; to: 32768; step: 10; decimals: 0; suffix: " px"; onEdited: v => { if (root.area.width > 0) root.set("scale", v / root.area.width) } }
                            Text { anchors.verticalCenter: parent.verticalCenter; text: "×"; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                            ValueField { tip: qsTr("Height of the raster in pixels; changing it sets the scale."); anchors.verticalCenter: parent.verticalCenter; width: 96; value: Math.round(root.area.height * root.job.scale); from: 1; to: 32768; step: 10; decimals: 0; suffix: " px"; onEdited: v => { if (root.area.height > 0) root.set("scale", v / root.area.height) } }
                        }
                        ComboField { tip: qsTr("The RGB space the raster is written in, with its ICC profile.");
                            objectName: "exportColorSpace"; visible: root.raster; width: parent.width - Theme.s3 * 2
                            caption: qsTr("Output colour")
                            model: [qsTr("Document space")].concat(backend.colorProfiles)
                            currentIndex: root.job.colorSpace ? backend.colorProfiles.indexOf(root.job.colorSpace) + 1 : 0
                            onActivated: i => root.set("colorSpace", i === 0 ? "" : backend.colorProfiles[i - 1])
                        }
                        Toggle { tip: qsTr("Keep the background transparent instead of filling it."); visible: root.format === "png" || root.format === "webp" || root.format === "tif" || root.format === "ora" || root.format === "psd"; label: qsTr("Transparent background"); checked: root.job.transparent; onToggled: root.set("transparent", checked) }
                        SliderField { tip: qsTr("Compression quality; lower means a smaller, softer file."); visible: root.format === "jpg" || root.format === "webp"; width: parent.width - Theme.s3 * 2; label: qsTr("Quality"); from: 1; to: 100; decimals: 0; value: root.job.quality; onEditingFinished: v => root.set("quality", v) }
                        Toggle { tip: qsTr("Convert every glyph to paths so the file needs no fonts."); visible: root.vector || root.format === "eps" || (root.format === "ai" && !!root.job.aiLegacy); label: qsTr("Text as outlines"); checked: root.job.outlineText; onToggled: root.set("outlineText", checked) }
                        ComboField { objectName: "aiColorModeOption"; visible: root.format === "ai" && !!root.job.aiLegacy; width: parent.width - Theme.s3 * 2; caption: qsTr("Colour mode"); tip: qsTr("The Illustrator 8 document's colour mode. Automatic makes a CMYK document when the artwork's colours came from CMYK inks."); model: [qsTr("Automatic"), qsTr("CMYK"), qsTr("RGB")]; currentIndex: Math.max(0, ["auto", "cmyk", "rgb"].indexOf(root.job.aiColorMode || "auto")); onActivated: i => root.set("aiColorMode", ["auto", "cmyk", "rgb"][i]) }
                        Toggle { objectName: "aiLegacyOption"; visible: root.format === "ai"; label: qsTr("Illustrator 8 format"); checked: !!root.job.aiLegacy; tip: qsTr("Write the Illustrator 8 file instead of a PDF-based one. Illustrator opens its layers, gradients, compound paths and plain text as editable objects and takes the named fonts from its own machine; transparency, effects and mixed-format text flatten to images."); onToggled: root.set("aiLegacy", checked) }
                        Toggle { tip: qsTr("Strip whitespace and precision from the SVG for a smaller file."); visible: root.vector; label: qsTr("Minify"); checked: root.job.minify; onToggled: root.set("minify", checked) }
                        Text { visible: root.vector; text: root.format === "svgz" ? qsTr("Gzip-compressed SVG. Artboards, symbols, effects and styles stay in the file.") : qsTr("Plain SVG with the OmaVector metadata: artboards, symbols, effects and styles all stay in the file."); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; width: parent.width - Theme.s3 * 2; wrapMode: Text.WordWrap }
                        Flow {
                            width: parent.width - Theme.s3 * 2
                            visible: (root.format === "pdf" || root.format === "ai") || root.format === "eps"
                            spacing: Theme.s2
                            ValueField { tip: qsTr("Resolution for anything that has to be rendered to pixels: images, transparency, raster effects."); width: 110; label: qsTr("Raster dpi"); value: root.job.pdfDpi; from: 36; to: 2400; step: 50; decimals: 0; onEdited: v => root.set("pdfDpi", v) }
                            ValueField { tip: qsTr("Extra area beyond the trim that a printer can cut into."); visible: (root.format === "pdf" || root.format === "ai"); width: 100; label: qsTr("Bleed"); value: root.job.bleed; from: 0; to: 100; step: 1; decimals: 1; suffix: " pt"; onEdited: v => root.set("bleed", v) }
                            Toggle { tip: qsTr("Draw crop marks outside the bleed."); visible: (root.format === "pdf" || root.format === "ai"); label: qsTr("Crop marks"); checked: root.job.cropMarks; onToggled: root.set("cropMarks", checked) }
                            Toggle { tip: qsTr("Keep text as text with the fonts subset into the PDF; off outlines every glyph."); visible: (root.format === "pdf" || root.format === "ai"); label: qsTr("Embed fonts"); checked: (root.job.pdfFonts || "embed") !== "outline"; onToggled: root.set("pdfFonts", checked ? "embed" : "outline") }
                            Toggle { objectName: "pdfPlateProofs"; visible: root.format === "pdf"; label: qsTr("Ink plate proofs"); checked: !!root.job.pdfPlates; tip: qsTr("Use Ghostscript to write separate TIFF proofs for the CMYK and named spot plates beside the PDF, at up to 600 dpi."); onToggled: root.set("pdfPlates", checked) }
                            Toggle { objectName: "pdfX4Option"; visible: root.format === "pdf"; label: qsTr("PDF/X-4"); checked: !!root.job.pdfX4; tip: qsTr("Write a press PDF with an embedded CMYK output profile, page boxes and internal PDF/X-4 checks. Named spots and overprint are retained; text is outlined."); onToggled: root.set("pdfX4", checked) }
                            Toggle { tip: qsTr("Write the PDF in press CMYK through the profile in Colour Settings, and name it as the output intent."); visible: (root.format === "pdf" || root.format === "ai"); label: qsTr("CMYK"); checked: root.job.pdfColor === "cmyk"; onToggled: root.set("pdfColor", checked ? "cmyk" : "rgb") }
                        }
                        Text { visible: (root.format === "pdf" || root.format === "ai"); text: qsTr("One document unit is one point. Fills, strokes and outlined text stay vector; raster effects are embedded at the dpi above. CMYK converts every colour through the press profile chosen in Colour Settings and names it as the output intent."); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; width: parent.width - Theme.s3 * 2; wrapMode: Text.WordWrap }
                        Text { visible: root.format === "ai" && !!root.job.aiLegacy; text: qsTr("Illustrator 8: one file per area. Layers, paths, gradients, plain-path patterns and supported text stay editable. Illustrator uses its installed fonts; path text becomes positioned characters. Simple transparency becomes opaque paths. Complex effects become images and may use a lower resolution for expensive artwork."); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; wrapMode: Text.WordWrap; width: parent.width - Theme.s3 * 2 }
                        Text { visible: root.format === "ai" && !root.job.aiLegacy; text: qsTr("Exports Illustrator-compatible artwork locally. Supported paths and text remain editable. Transparency and effects may become image regions; meshes are non-native artwork in Illustrator. Spot-ink exports outline text. Keep an SVG for all editing features."); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; wrapMode: Text.WordWrap; width: parent.width - Theme.s3 * 2 }
                        Text { visible: root.format === "ora" || root.format === "psd"; text: qsTr("A layered pixel file: each top-level layer becomes its own layer with its name, visibility and blend mode, plus the merged picture, at the scale above."); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; wrapMode: Text.WordWrap; width: parent.width - Theme.s3 * 2 }
                        Text { visible: root.format === "dxf"; text: qsTr("CAD interchange in millimetres, one file per area: paths as splines and polylines, fills as solid hatches, text as TEXT, a DXF layer per layer. Images are left out."); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; wrapMode: Text.WordWrap; width: parent.width - Theme.s3 * 2 }
                        Text { visible: root.format === "eps"; text: qsTr("PostScript Level 3, one file per area, one document unit per point. Fills, strokes, gradients, clips, outlined text and opaque images stay vector; transparency, blend modes, masks, patterns and raster effects are flattened to images at the dpi above."); color: Theme.textMuted; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; width: parent.width - Theme.s3 * 2; wrapMode: Text.WordWrap }
                    }
                    PanelSectionLite {
                        title: qsTr("Name and folder")
                        Row {
                            width: parent.width - Theme.s3 * 2
                            spacing: Theme.s2
                            Rectangle {
                                width: parent.width - chooseBtn.width - Theme.s2; height: Theme.hControl; radius: Theme.rControl
                                color: Theme.controlBg; border.width: Theme.hairline; border.color: Theme.border
                                Text { anchors.fill: parent; anchors.leftMargin: Theme.s2; anchors.rightMargin: Theme.s2; verticalAlignment: Text.AlignVCenter; elide: Text.ElideMiddle; text: root.job.folder; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary }
                            }
                            ToolButton { tip: qsTr("Choose the folder the files go to."); id: chooseBtn; anchors.verticalCenter: parent.verticalCenter; text: qsTr("Choose…"); showLabel: true; onClicked: folderDialog.open() }
                        }
                        Rectangle {
                            width: parent.width - Theme.s3 * 2; height: Theme.hControl; radius: Theme.rControl
                            color: Theme.controlBg; border.width: Theme.hairline; border.color: patternInput.activeFocus ? Theme.accent : Theme.border
                            TextInput {
                                HoverHandler { id: patternHover } Tooltip { visible: patternHover.hovered && !parent.activeFocus; detail: qsTr("The file name pattern; click a token below to add it, or type.") }
                                id: patternInput
                                objectName: "exportPattern"
                            Accessible.name: qsTr("Export filename pattern")
                                anchors.fill: parent; anchors.leftMargin: Theme.s2
                                verticalAlignment: TextInput.AlignVCenter
                                text: root.job.pattern
                                font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel
                                color: Theme.textPrimary; selectionColor: Theme.accent; selectedTextColor: Theme.accentText
                                onEditingFinished: root.set("pattern", text)
                            }
                        }
                        Flow {
                            width: parent.width - Theme.s3 * 2
                            spacing: Theme.s1
                            Repeater {
                                model: backend.exportTokens()
                                delegate: Rectangle {
                                    id: tok
                                    required property string modelData
                                    width: tokText.implicitWidth + Theme.s2 * 2; height: Theme.hControl - 4; radius: Theme.rControl
                                    color: tokHover.hovered ? Theme.controlHover : Theme.controlBg
                                    border.width: Theme.hairline; border.color: Theme.border
                                    HoverHandler { id: tokHover }
                                    TapHandler { onTapped: { patternInput.insert(patternInput.cursorPosition, tok.modelData); root.set("pattern", patternInput.text) } }
                                    Tooltip { visible: tokHover.hovered; detail: qsTr("Click to put this token into the name pattern.") }
                                    Text { id: tokText; anchors.centerIn: parent; text: tok.modelData; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
                                }
                            }
                        }
                        Text { objectName: "exportResolvedName"; width: parent.width - Theme.s3 * 2; elide: Text.ElideMiddle; text: root.resolvedName; font.family: Theme.monoFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                        Text {
                            width: parent.width - Theme.s3 * 2; wrapMode: Text.WordWrap
                            text: root.raster ? qsTr("%1 × %2 px").arg(Math.round(root.area.width * root.job.scale)).arg(Math.round(root.area.height * root.job.scale)) : (root.format === "pdf" || root.format === "ai") ? qsTr("%1 × %2 pt per page").arg(Math.round(root.area.width)).arg(Math.round(root.area.height)) : root.format === "eps" ? qsTr("%1 × %2 pt").arg(Math.round(root.area.width)).arg(Math.round(root.area.height)) : qsTr("Vector — no pixel size")
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
                        }
                    }
                    PanelSectionLite {
                        title: qsTr("Checks")
                        Column {
                            objectName: "exportValidation"
                            width: parent.width - Theme.s3 * 2
                            spacing: Theme.s1
                            Row { visible: root.warnings.length === 0; width: parent.width; spacing: Theme.s1; Icon { anchors.verticalCenter: parent.verticalCenter; name: "circle-check"; size: 14; color: Theme.success } Text { anchors.verticalCenter: parent.verticalCenter; width: parent.parent.width - 14 - Theme.s1; wrapMode: Text.WordWrap; text: qsTr("Fonts, effects, references, images, destination and disk all check out."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary } }
                            Repeater {
                                model: root.warnings
                                delegate: Row {
                                    required property string modelData
                                    width: parent.width
                                    spacing: Theme.s1
                                    Icon { name: "triangle-alert"; size: 14; color: Theme.warning }
                                    Text { width: parent.width - 14 - Theme.s1; wrapMode: Text.WordWrap; text: modelData; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary }
                                }
                            }
                        }
                        Row {
                            spacing: Theme.s2
                            Rectangle {
                                objectName: "exportNow"
                                width: 120; height: Theme.hControl + Theme.s2; radius: Theme.rControl
                                color: exportHover.hovered ? Theme.hovered(Theme.accent) : Theme.accent
                                enabled: !(root.target === "selection" && backend.selectedCount === 0) && !backend.exportRunning
                                opacity: enabled ? 1 : Theme.disabledOpacity
                                Text { anchors.centerIn: parent; text: qsTr("Export now"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; font.weight: Theme.wHeading; color: Theme.accentText }
                                HoverHandler { id: exportHover }
                                TapHandler { onTapped: { root.commitPending(); if (root.shell) root.shell.finishDocumentEdits(); backend.startExportJob(root.job) } }
                                Tooltip { visible: exportHover.hovered; detail: qsTr("Write this job now, in the background, to the folder above.") }
                            }
                            ToolButton { tip: qsTr("Add this job to the queue. Keep its source document open; Export All uses its latest artwork."); anchors.verticalCenter: parent.verticalCenter; text: qsTr("Add to Queue"); showLabel: true; enabled: !backend.exportRunning && !(root.target === "selection" && backend.selectedCount === 0); onClicked: { root.commitPending(); backend.addExportJob(root.job) } }
                            ToolButton { tip: qsTr("Show the exported files in the file manager."); anchors.verticalCenter: parent.verticalCenter; visible: root.lastOutput !== ""; text: qsTr("Reveal"); showLabel: true; onClicked: backend.revealExport(root.lastOutput) }
                        }
                        Row {
                            objectName: "exportResult"
                            visible: !backend.exportRunning && backend.exportProgress.phase === "complete"
                            width: parent.width - Theme.s3 * 2; spacing: Theme.s1
                            Icon { name: "circle-check"; size: 14; color: Theme.success }
                            Text { objectName: "exportResultText"; width: parent.width - 14 - Theme.s1; wrapMode: Text.Wrap; textFormat: Text.PlainText; text: (backend.exportProgress.message || "") + (root.lastOutput.indexOf("/") > 0 ? qsTr(" — in %1").arg(root.lastOutput.replace(/\/[^\/]*$/, "")) : ""); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary }
                        }
                    }
                    PanelSectionLite {
                        title: qsTr("Presets")
                        // A preset is one or more jobs' settings; Add queues them for this document.
                        Row {
                            spacing: Theme.s2
                            ComboField { tip: qsTr("Saved export settings to apply to a new job."); id: presetChoice; objectName: "exportPresetChoice"; width: 200; caption: qsTr("Preset"); model: backend.exportPresets.length ? backend.exportPresets.map(p => p.name + " (" + p.jobs.length + ")") : [qsTr("None saved")]; enabled: backend.exportPresets.length > 0 }
                            ToolButton { tip: qsTr("Queue every job in the preset at once."); text: qsTr("Add to Queue"); showLabel: true; enabled: backend.exportPresets.length > 0 && !backend.exportRunning; onClicked: backend.applyExportPreset(backend.exportPresets[presetChoice.currentIndex].name) }
                            ToolButton { tip: qsTr("Delete the preset."); text: qsTr("Delete"); showLabel: true; enabled: backend.exportPresets.length > 0; onClicked: backend.deleteExportPreset(backend.exportPresets[presetChoice.currentIndex].name) }
                        }
                        Row {
                            spacing: Theme.s2
                            SearchField { tip: qsTr("Name for the preset."); id: presetName; objectName: "exportPresetName"; width: 200; placeholder: qsTr("Preset name…"); live: false }
                            ToolButton { tip: qsTr("Save the current job’s settings as a preset."); text: qsTr("Save these settings"); showLabel: true; enabled: presetName.text.trim() !== ""; onClicked: { root.commitPending(); if (backend.saveExportPreset(presetName.text.trim(), [root.job])) presetName.text = "" } }
                            ToolButton { tip: qsTr("Save every job in the queue as one multi-format preset."); text: qsTr("Save the queue"); showLabel: true; enabled: presetName.text.trim() !== "" && backend.exportQueue.length > 0; onClicked: { if (backend.saveExportPreset(presetName.text.trim(), backend.exportQueue)) presetName.text = "" } }
                        }
                        Text { width: parent.width - Theme.s3 * 2; wrapMode: Text.WordWrap; text: qsTr("Save these settings keeps the panel as one job; Save the queue keeps every queued job, which is how a multi-format, multi-scale preset is made."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                    }
                    PanelSectionLite {
                        title: qsTr("Queue") + (backend.exportQueue.length ? "  " + backend.exportQueue.length : "")
                        Text {
                            objectName: "exportProgressText"
                            visible: backend.exportRunning || backend.exportProgress.phase === "failed" || backend.exportProgress.phase === "cancelled" || backend.exportProgress.phase === "complete"
                            width: parent.width - Theme.s3 * 2; wrapMode: Text.WordWrap
                            text: backend.exportProgress.message || ""
                            color: backend.exportProgress.phase === "failed" ? Theme.danger : backend.exportProgress.phase === "complete" ? Theme.success : Theme.textSecondary
                            font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl
                        }
                        C.ProgressBar {
                            objectName: "exportProgressBar"; visible: backend.exportRunning
                            width: parent.width - Theme.s3 * 2
                            indeterminate: (backend.exportProgress.total || 0) <= 1
                            from: 0; to: Math.max(1, backend.exportProgress.total || 0); value: backend.exportProgress.completed || 0
                        }
                        Column {
                            objectName: "exportQueue"
                            width: parent.width - Theme.s3 * 2
                            spacing: 0
                            Text { visible: backend.exportQueue.length === 0; text: qsTr("Nothing queued. Add to Queue collects jobs; Export All runs them one after another. Job settings are kept between sessions. Keep source documents open or restored; jobs use their latest artwork, linked images and available fonts."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted; width: parent.width; wrapMode: Text.WordWrap }
                            Repeater {
                                model: backend.exportQueue
                                delegate: Rectangle {
                                    id: jobRow
                                    required property int index
                                    required property var modelData
                                    readonly property string status: modelData.status
                                    width: parent.width; height: Theme.hEffectRow + Theme.s1
                                    color: jobHover.hovered ? Theme.hovered(Theme.panelBg) : "transparent"
                                    HoverHandler { id: jobHover }
                                    Tooltip { visible: jobHover.hovered; detail: qsTr("A queued export. The button at the end opens its menu: move it up or down, duplicate, retry, reveal or remove it.") }
                                    ContextMenu {
                                        id: jobMenu
                                        MenuAction { text: qsTr("Move Up"); enabled: jobRow.index > 0; onTriggered: backend.moveExportJob(jobRow.index, -1) }
                                        MenuAction { text: qsTr("Move Down"); enabled: jobRow.index < backend.exportQueue.length - 1; onTriggered: backend.moveExportJob(jobRow.index, 1) }
                                        MenuAction { text: qsTr("Duplicate"); onTriggered: backend.duplicateExportJob(jobRow.index) }
                                        MenuAction { text: qsTr("Retry"); enabled: jobRow.status !== "queued" && jobRow.status !== "rendering"; onTriggered: backend.retryExportJob(jobRow.index) }
                                        MenuAction { text: qsTr("Reveal"); enabled: jobRow.modelData.output !== ""; onTriggered: backend.revealExport(jobRow.modelData.output) }
                                        MenuAction { text: qsTr("Remove"); enabled: jobRow.status !== "rendering"; onTriggered: backend.removeExportJob(jobRow.index) }
                                    }
                                    Row {
                                        anchors.left: parent.left; anchors.right: jobMore.left; anchors.verticalCenter: parent.verticalCenter
                                        spacing: Theme.s2
                                        Icon {
                                            anchors.verticalCenter: parent.verticalCenter; size: 14
                                            name: jobRow.status === "complete" ? "circle-check" : jobRow.status === "warning" ? "triangle-alert" : jobRow.status === "failed" ? "circle-alert" : jobRow.status === "rendering" ? "loader" : jobRow.status === "cancelled" ? "ban" : "clock"
                                            color: jobRow.status === "complete" ? Theme.success : jobRow.status === "warning" ? Theme.warning : jobRow.status === "failed" ? Theme.danger : jobRow.status === "rendering" ? Theme.accent : Theme.textMuted
                                        }
                                        Text { anchors.verticalCenter: parent.verticalCenter; text: jobRow.modelData.name; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary; elide: Text.ElideMiddle; width: 150 }
                                        Text { anchors.verticalCenter: parent.verticalCenter; text: jobRow.modelData.format.toUpperCase() + (jobRow.modelData.target === "artboards" ? "  " + ((jobRow.modelData.artboardIds || []).length > 0 ? qsTr("%1 of %2 artboards").arg(backend.exportArtboardIndices(jobRow.modelData).length).arg(backend.artboards.length) : qsTr("every artboard")) : "") + (jobRow.modelData.message ? "  ·  " + jobRow.modelData.message : ""); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary; elide: Text.ElideRight; width: parent.width - 150 - 14 - Theme.s2 * 2 }
                                    }
                                    IconButton { tip: qsTr("Move, duplicate, retry, reveal or remove this job."); id: jobMore; anchors.right: parent.right; anchors.verticalCenter: parent.verticalCenter; implicitWidth: 20; implicitHeight: 20; iconName: "ellipsis-vertical"; text: qsTr("Job options"); onClicked: jobMenu.popup() }
                                }
                            }
                        }
                        Row {
                            spacing: Theme.s2
                            Rectangle {
                                width: 110; height: Theme.hControl + Theme.s2; radius: Theme.rControl
                                color: allHover.hovered ? Theme.hovered(Theme.accent) : Theme.accent
                                enabled: backend.exportQueue.length > 0 && !backend.exportRunning
                                opacity: enabled ? 1 : Theme.disabledOpacity
                                Text { anchors.centerIn: parent; text: qsTr("Export All"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; font.weight: Theme.wHeading; color: Theme.accentText }
                                HoverHandler { id: allHover }
                                TapHandler { onTapped: backend.runExportQueue() }
                                Tooltip { visible: allHover.hovered; detail: qsTr("Run every queued job in the background, one after another.") }
                            }
                            ToolButton { tip: qsTr("Stop the running job; what was already written stays."); objectName: "cancelExport"; anchors.verticalCenter: parent.verticalCenter; visible: backend.exportRunning; text: qsTr("Cancel"); showLabel: true; onClicked: backend.cancelExportQueue() }
                            ToolButton { tip: qsTr("Remove finished jobs from the list."); anchors.verticalCenter: parent.verticalCenter; visible: !backend.exportRunning && backend.exportQueue.length > 0; text: qsTr("Clear finished"); showLabel: true; onClicked: backend.clearExportQueue(true) }
                            ToolButton { tip: qsTr("Remove every job, running ones included."); anchors.verticalCenter: parent.verticalCenter; visible: !backend.exportRunning && backend.exportQueue.length > 0; text: qsTr("Clear all"); showLabel: true; onClicked: backend.clearExportQueue(false) }
                        }
                    }
                }
            }
        }
        // ── preview ─────────────────────────────────────────────────────
        Item {
            id: preview
            width: parent.width - 380; height: parent.height
            readonly property real docWidth: { let w = 0; for (const a of backend.artboards) w = Math.max(w, a.x + a.width); let x = 1e9; for (const a of backend.artboards) x = Math.min(x, a.x); return backend.artboards.length ? w - x : 0 }
            readonly property real docHeight: { let h = 0; for (const a of backend.artboards) h = Math.max(h, a.y + a.height); let y = 1e9; for (const a of backend.artboards) y = Math.min(y, a.y); return backend.artboards.length ? h - y : 0 }
            PixelGrid {
                id: previewGrid
                viewport: preview
                region: Qt.rect(Theme.s4, Theme.s4, preview.width - 2 * Theme.s4, preview.height - 2 * Theme.s4)
            }
            VectorCanvas {
                id: previewCanvas
                objectName: "exportPreviewCanvas"
                visible: root.target !== "artboard" || root.artboardIndex >= 0
                x: previewGrid.aligned.x; y: previewGrid.aligned.y
                width: previewGrid.aligned.width; height: previewGrid.aligned.height
                controller: backend
                pasteboardColor: Theme.windowBg
                accentColor: "transparent"
                labelColor: Theme.textSecondary
                fontFamily: Theme.fontFamily
                enabled: false
                onVisibleChanged: if (visible) Qt.callLater(refit)
                onWidthChanged: Qt.callLater(refit)
                onHeightChanged: Qt.callLater(refit)
                function refit() {
                    if (root.target === "selection" && backend.selectedCount > 0) fitSelection()
                    else if (root.target === "artboard") fitArtboard(root.artboardIndex)
                    else fitAll()
                }
                Connections {
                    target: root
                    function onJobChanged() { previewCanvas.refit() }
                    function onAreaChanged() { previewCanvas.refit() }
                }
            }
            Text { anchors.bottom: parent.bottom; anchors.right: parent.right; anchors.margins: Theme.s3; text: qsTr("Preview — rendered by the same engine that writes the file"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        }
    }
    property string lastOutput: ""
}
