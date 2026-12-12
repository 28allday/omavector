import QtQuick
import OmaVector.Ui

// Shape modes and pathfinders, all real (QPainterPath Booleans and the
// region builder, one undo step each). Hovering a button previews the
// pieces on the canvas.
Column {
    id: panel
    padding: Theme.s2
    spacing: Theme.s1
    // Live: a shape mode makes a compound shape whose parts stay editable.
    property bool live: false
    Text { text: qsTr("Shape Modes"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
    Row {
        spacing: Theme.s1
        Repeater {
            model: [["combine", "unite", qsTr("Unite"), qsTr("Join the selected shapes into one; hover to preview.")], ["square-minus", "minusFront", qsTr("Minus Front"), qsTr("Cut the front shapes out of the back one.")], ["diff", "intersect", qsTr("Intersect"), qsTr("Keep only where every shape overlaps.")], ["diamond", "exclude", qsTr("Exclude"), qsTr("Keep everything except the overlaps.")]]
            IconButton {
                required property var modelData
                flat: false
                iconName: modelData[0]
                text: modelData[2]
                tip: modelData[3]
                enabled: backend.selectedCount > 1 || (backend.selectionIsCompound && backend.selectionCompoundOp !== modelData[1])
                checked: backend.selectionIsCompound && backend.selectionCompoundOp === modelData[1]
                onClicked: {
                    if (backend.selectionIsCompound && backend.selectedCount === 1) backend.setCompoundOp(modelData[1])
                    else if (panel.live) backend.makeCompound(modelData[1])
                    else backend.startNativeJob("pathfinder", {op: modelData[1]})
                }
                onHoveredChanged: { if (hovered && enabled && backend.selectedCount > 1) backend.previewPathfinderAsync(modelData[1]); else backend.clearPathfinderPreview() }
            }
        }
    }
    Row {
        spacing: Theme.s2
        Toggle { tip: qsTr("Keep the result as a compound shape whose parts stay editable, instead of a flat path."); label: qsTr("Live (compound shape)"); checked: panel.live; onToggled: panel.live = checked }
    }
    Row {
        visible: backend.selectionIsCompound
        spacing: Theme.s1
        ToolButton { tip: qsTr("Flatten the compound shape into one ordinary path."); text: qsTr("Expand"); showLabel: true; onClicked: backend.expandCompound() }
        ToolButton { tip: qsTr("Split the compound shape back into its original parts."); text: qsTr("Release"); showLabel: true; onClicked: backend.releaseCompound() }
        Text { anchors.verticalCenter: parent.verticalCenter; text: qsTr("parts stay editable with Direct Selection"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
    }
    Text { topPadding: Theme.s1; text: qsTr("Pathfinders"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
    Row {
        spacing: Theme.s1
        Repeater {
            model: [["columns-3", "divide", qsTr("Divide — every overlap becomes its own piece")], ["scissors", "trim", qsTr("Trim — hidden parts go, pieces keep their own fill")], ["group", "merge", qsTr("Merge — Trim, then same-coloured pieces unite")], ["crop", "crop", qsTr("Crop — the front shape cuts everything beneath it")], ["square-dashed", "outline", qsTr("Outline — the edges only, in each piece's fill colour")], ["square-minus", "minusBack", qsTr("Minus Back — the front shape minus everything behind")]]
            IconButton { required property var modelData; readonly property int dash: modelData[2].indexOf(" — "); flat: false; iconName: modelData[0]; text: dash > 0 ? modelData[2].slice(0, dash) : modelData[2]; tip: dash > 0 ? modelData[2].slice(dash + 3) : ""; enabled: backend.selectedCount > 1; onClicked: backend.startNativeJob("pathfinder", {op: modelData[1]}); onHoveredChanged: { if (hovered && enabled) backend.previewPathfinderAsync(modelData[1]); else backend.clearPathfinderPreview() } }
        }
    }
    Text { text: backend.selectedCount > 1 ? qsTr("Hover to preview; shape modes give one path, pathfinders a group of pieces") : qsTr("Select two or more shapes"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted; width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap }
}
