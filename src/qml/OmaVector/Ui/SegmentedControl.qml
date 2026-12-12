pragma ComponentBehavior: Bound
import QtQuick

// Exclusive choice shown as one welded strip, such as the colour-model
// and fill/stroke switches. Segments may be icons or short labels; mixing the
// two inside one control is deliberately not supported, because the two align
// on different optical centres.
Rectangle {
    id: root

    // Either a list of icon names or a list of labels.
    property var icons: []
    property var labels: []
    // Shows which segment is lit. The control never assigns it: a tap only
    // emits activated(index), and the caller updates whatever currentIndex is
    // bound to, so the binding survives every tap.
    property int currentIndex: 0
    // Per-segment accessible names; required when using `icons`.
    property var names: []
    // Per-segment explanations, or one `tip` for the whole choice.
    property var tips: []
    property string tip: ""

    signal activated(int index)

    readonly property var model: icons.length ? icons : labels
    readonly property bool iconMode: icons.length > 0

    implicitWidth: row.implicitWidth + Theme.hairline * 2
    implicitHeight: Theme.hControl
    color: Theme.controlBg
    radius: Theme.rControl
    border.width: Theme.hairline
    border.color: Theme.border

    Row {
        id: row
        anchors.centerIn: parent
        spacing: 0

        Repeater {
            model: root.model

            delegate: Item {
                id: seg
                required property int index
                required property var modelData

                width: root.iconMode
                       ? Theme.szIconHit
                       : segLabel.implicitWidth + Theme.s3 * 2
                height: root.height - Theme.hairline * 2

                readonly property bool current: index === root.currentIndex

                Rectangle {
                    anchors.fill: parent
                    // Only the ends get the control's radius, so the strip
                    // reads as a single object rather than adjacent pills.
                    topLeftRadius: seg.index === 0 ? Theme.rControl : 0
                    bottomLeftRadius: seg.index === 0 ? Theme.rControl : 0
                    topRightRadius: seg.index === root.model.length - 1 ? Theme.rControl : 0
                    bottomRightRadius: seg.index === root.model.length - 1 ? Theme.rControl : 0
                    color: seg.current ? Theme.accent
                         : hover.hovered ? Theme.hovered(Theme.controlBg)
                         : "transparent"

                    Behavior on color {
                        ColorAnimation { duration: Theme.dFast; easing.type: Theme.easing }
                    }
                }

                // Separator between unlit segments only — a divider beside the
                // lit segment would cut into its fill.
                Rectangle {
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    width: Theme.hairline
                    height: parent.height - Theme.s1 * 2
                    color: Theme.border
                    visible: seg.index < root.model.length - 1
                             && !seg.current
                             && seg.index + 1 !== root.currentIndex
                }

                Icon {
                    anchors.centerIn: parent
                    visible: root.iconMode
                    name: root.iconMode ? seg.modelData : ""
                    size: Theme.szIcon
                    color: seg.current ? Theme.accentText : Theme.textSecondary
                }

                Text {
                    id: segLabel
                    anchors.centerIn: parent
                    visible: !root.iconMode
                    text: root.iconMode ? "" : seg.modelData
                    font.family: Theme.fontFamily
                    font.pixelSize: Theme.fsControl
                    color: seg.current ? Theme.accentText : Theme.textSecondary
                }

                HoverHandler { id: hover }
                Tooltip {
                    text: seg.index < root.names.length ? root.names[seg.index] : root.iconMode ? "" : String(seg.modelData)
                    detail: seg.index < root.tips.length ? root.tips[seg.index] : root.tip
                    visible: hover.hovered && (detail !== "" || (root.iconMode && text !== ""))
                }

                TapHandler {
                    onTapped: root.activated(seg.index)
                }

                Accessible.role: Accessible.RadioButton
                Accessible.name: seg.index < root.names.length ? root.names[seg.index]
                               : root.iconMode ? seg.modelData : String(seg.modelData)
                Accessible.checked: seg.current
                Accessible.onPressAction: root.activated(seg.index)
                Accessible.onToggleAction: root.activated(seg.index)
            }
        }
    }
}
