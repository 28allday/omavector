import QtQuick
import QtQuick.Controls.Basic

// Tooltip in the chrome palette; a 450 ms delay. `shortcut`
// renders after the text in muted tabular type.
ToolTip {
    id: t
    property string shortcut: ""
    property string detail: ""
    delay: Theme.tooltipDelay
    padding: Theme.s2
    contentItem: Column {
        spacing: Theme.s1
        Row {
            spacing: Theme.s2
            visible: t.text !== ""
            Text {
                text: t.text
                textFormat: Text.PlainText
                color: Theme.textPrimary
                font.family: Theme.fontFamily
                font.pixelSize: Theme.fsLabel
            }
            Text {
                visible: t.shortcut !== ""
                text: t.shortcut
                color: Theme.textMuted
                font.family: Theme.monoFamily
                font.pixelSize: Theme.fsLabel
            }
        }
        Text {
            visible: t.detail !== ""
            text: t.detail
            width: Math.min(implicitWidth, 300)
            wrapMode: Text.WordWrap
            textFormat: Text.PlainText
            color: t.text !== "" ? Theme.textSecondary : Theme.textPrimary
            font.family: Theme.fontFamily
            font.pixelSize: Theme.fsLabel
        }
    }
    background: Rectangle {
        color: Theme.panelRaised
        border.width: Theme.hairline
        border.color: Theme.borderStrong
        radius: Theme.rMenu
    }
}
