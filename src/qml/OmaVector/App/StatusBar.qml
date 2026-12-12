import QtQuick
import OmaVector.Ui

// Zoom control left, document facts and the selection summary in the
// middle, then the latest message from the app (hints, refusals, what was
// just saved or exported), pointer position and save state right.
// Everything is live.
Rectangle {
    id: root
    property var shell: null
    property var canvas: null
    implicitHeight: Theme.hStatusBar
    color: Theme.panelBg
    Rectangle { width: parent.width; height: Theme.hairline; color: Theme.border }

    Row {
        id: facts
        anchors.left: parent.left
        anchors.leftMargin: Theme.s2
        anchors.verticalCenter: parent.verticalCenter
        spacing: Theme.s1
        ValueField { label: qsTr("Zoom level"); tip: qsTr("Zoom level; type a percentage or scrub.");
            id: zoomField
            width: 78
            value: root.canvas ? Math.round(root.canvas.zoom * 100) : 100
            from: 2; to: 25600; step: 10; decimals: 0; suffix: "%"
            onEdited: v => { if (root.canvas) root.canvas.zoomTo(v / 100) }
        }
        IconButton { tip: qsTr("Zoom out one step."); iconName: "minus"; text: qsTr("Zoom out"); shortcut: "Ctrl+−"; onClicked: root.canvas.zoomOut() }
        IconButton { tip: qsTr("Zoom in one step."); iconName: "plus"; text: qsTr("Zoom in"); shortcut: "Ctrl++"; onClicked: root.canvas.zoomIn() }
        ToolButton { tip: qsTr("Show the document at 100%: one document pixel per screen pixel."); text: "1:1"; showLabel: true; onClicked: root.canvas.zoom100() }
        IconButton { tip: qsTr("Fit the artboard in the window."); iconName: "maximize"; text: qsTr("Fit artboard"); shortcut: "Ctrl+0"; onClicked: root.canvas.fitArtboard(-1) }
        ToolButton { tip: qsTr("The canvas is rotated; click to straighten it (View ▸ Rotate View turns it)."); visible: root.canvas && Math.abs(root.canvas.viewRotation) > 0.001; text: qsTr("↻ %1°").arg(Math.round(root.canvas ? root.canvas.viewRotation : 0)); showLabel: true; checked: true; onClicked: root.canvas.resetRotation() }
        ToolButton { objectName: "outlineStatus"; tip: qsTr("Outline view is on: shapes show as wireframes. Click or press Ctrl+Y to show the artwork."); visible: backend.outlineMode; text: qsTr("Outline"); showLabel: true; checked: true; onClicked: backend.outlineMode = false }
        ToolButton { objectName: "pixelPreviewStatus"; tip: qsTr("Pixel Preview is on: the artwork shows as it rasterises at 100%. Click or press Ctrl+Alt+Y to turn it off."); visible: backend.pixelPreview; text: qsTr("Pixel Preview"); showLabel: true; checked: true; onClicked: backend.pixelPreview = false }
        IconButton { tip: qsTr("Drag the canvas around; Space does the same while any tool is active."); iconName: "hand"; text: qsTr("Hand tool"); shortcut: "H"; checked: backend.tool === "hand"; onClicked: backend.tool = backend.tool === "hand" ? "select" : "hand" }
        Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }
        Text { anchors.verticalCenter: parent.verticalCenter; leftPadding: Theme.s2; text: "SVG"; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        Text { anchors.verticalCenter: parent.verticalCenter; text: "•"; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
        Text { anchors.verticalCenter: parent.verticalCenter; text: (backend.colorError ? qsTr("Colour configuration unavailable") : backend.colorProfile + " · OCIO") + (backend.overprintPreview ? qsTr(" · overprint") : "") + (backend.proofMode !== "off" ? qsTr(" · proof %1").arg(backend.proofMode === "gray" ? qsTr("grey") : backend.proofMode === "cmyk" ? "CMYK" : "sRGB") : ""); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: backend.proofMode !== "off" || backend.overprintPreview ? Theme.warning : Theme.textSecondary }
        Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }
        Text { anchors.verticalCenter: parent.verticalCenter; leftPadding: Theme.s2; text: backend.toolLabel; font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textPrimary }
        Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }
        Text {
            anchors.verticalCenter: parent.verticalCenter
            leftPadding: Theme.s2
            text: {
                if (root.canvas && root.canvas.penActive) return qsTr("Pen: %1 anchors — click to add, drag for curves, Enter finishes, click the first anchor to close").arg(root.canvas.penAnchors)
                if (backend.tool === "node" && root.canvas && root.canvas.selectedAnchors > 0) return qsTr("%1 of %2 anchors selected (%3)").arg(root.canvas.selectedAnchors).arg(backend.anchorCount).arg(backend.selectionName)
                if (backend.selectedCount === 1) return qsTr("%1 (%2)").arg(backend.selectionName).arg(backend.selectionType)
                if (backend.selectedCount > 1) return qsTr("%1 objects selected").arg(backend.selectedCount)
                return qsTr("%1 objects").arg(backend.objectCount)
            }
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
            color: backend.selectedCount > 0 || (root.canvas && root.canvas.penActive) ? Theme.accent : Theme.textMuted
        }
        Text {
            anchors.verticalCenter: parent.verticalCenter
            leftPadding: Theme.s2
            visible: backend.referencePaints > 0
            text: qsTr("%1 gradient/pattern paints shown grey").arg(backend.referencePaints)
            font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.warning
        }
    }
    Text {
        id: statusMessage
        objectName: "statusMessage"
        anchors.left: facts.right; anchors.leftMargin: Theme.s3
        anchors.right: indicators.left; anchors.rightMargin: Theme.s3
        anchors.verticalCenter: parent.verticalCenter
        visible: text !== "" && width > 0
        text: backend.statusMessage.replace(/\s*\n\s*/g, " ")
        textFormat: Text.PlainText
        elide: Text.ElideRight; maximumLineCount: 1
        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
        HoverHandler { id: statusHover; onHoveredChanged: backend.setStatusHold(hovered) }
        Tooltip { visible: statusHover.hovered; detail: backend.statusMessage }
    }
    Row {
        id: indicators
        anchors.right: parent.right
        anchors.rightMargin: Theme.s3
        anchors.verticalCenter: parent.verticalCenter
        spacing: Theme.s3
        ToolButton { tip: qsTr("Record what you do as commands that can be replayed as a script; click to stop or review.");
            objectName: "macroRecordingStatus"
            visible: backend.macros.dirty || backend.macros.error !== ""
            text: backend.macros.recording ? qsTr("● Recording %1 · Stop").arg(backend.macros.count) : qsTr("Macro · Review")
            onClicked: { if (backend.macros.recording) { root.shell.finishDocumentEdits(); backend.macros.stop() } root.shell.macroDialog.open() }
        }
        ToolButton {
            objectName: "importReportStatus"
            visible: !!backend.importReport.source
            text: root.shell ? root.shell.importReportLabel : qsTr("Import report")
            tip: root.shell && root.shell.importNotesOnly
                ? qsTr("Review the saved-artwork conversions. Printable artwork may be used; native editing structure can differ.")
                : qsTr("Review changes or missing content detected in the last artwork import.")
            showLabel: true
            onClicked: root.shell.importReportDialog.open()
        }
        ToolButton { tip: qsTr("Placed or linked files changed on disk; open the Files dialog to compare, keep or reload."); objectName: "externalFilesStatus"; visible: backend.externalIssueCount > 0; text: qsTr("Files · %1 to review").arg(backend.externalIssueCount); showLabel: true; onClicked: root.shell.openFiles() }
        ToolButton {
            objectName: "drawModeStatus"
            visible: backend.drawMode !== "normal"
            tip: qsTr("Active drawing mode; click or press Shift+D to cycle Draw Normal, Behind and Inside.")
            text: backend.drawMode === "behind" ? qsTr("Draw Behind") : qsTr("Draw Inside")
            showLabel: true
            checked: true
            onClicked: backend.cycleDrawMode()
        }
        ToolButton {
            objectName: "navigatorToggleStatus"
            tip: qsTr("Show or hide the Navigator minimap for panning and zooming across the document.")
            text: qsTr("Navigator")
            showLabel: true
            checked: backend.showNavigator
            onClicked: backend.showNavigator = !backend.showNavigator
        }
        Text {
            objectName: "pointerCoordinates"
            text: root.canvas ? qsTr("X: %1  Y: %2 %3")
                .arg(((root.canvas.pointer.x - backend.unitOrigin.x) / backend.unitScale).toFixed(backend.unitDecimals))
                .arg(((root.canvas.pointer.y - backend.unitOrigin.y) / backend.unitScale).toFixed(backend.unitDecimals)).arg(backend.unitLabel) : ""
            font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary
        }
        Rectangle { width: Theme.hairline; height: Theme.hControl; color: Theme.border; anchors.verticalCenter: parent.verticalCenter }
        Row {
            spacing: Theme.s1
            anchors.verticalCenter: parent.verticalCenter
            Icon { anchors.verticalCenter: parent.verticalCenter; name: backend.dirty ? "circle-dot" : "circle-check"; size: 14; color: backend.dirty ? Theme.warning : Theme.success }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: backend.dirty ? qsTr("Unsaved changes") : (backend.filePath ? qsTr("Saved") : qsTr("Not saved yet"))
                font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
                color: backend.dirty ? Theme.warning : Theme.success
            }
        }
        Text { text: qsTr("v%1").arg(backend.version); font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
    }
}
