import QtQuick
import OmaVector.Ui
import OmaVector.Canvas

// One symbol in the Symbols tab: the definition drawn to fit, its name and
// instance count. Click places an instance in the middle of the view,
// Shift+click selects every instance, double-click edits the source.
Item {
    id: root

    property string symbolId: ""
    property string name: ""
    property int instances: 0
    property int size: Theme.szSwatch

    signal place()
    signal selectInstances()
    signal edit()

    implicitWidth: Math.max(root.size * 2, label.implicitWidth + Theme.s2 * 2)
    implicitHeight: root.size + label.implicitHeight + Theme.s1
    width: implicitWidth
    height: implicitHeight

    SymbolPreview {
        id: preview
        width: parent.width; height: root.size
        controller: backend
        symbolId: root.symbolId
        radius: Theme.rControl
        padding: 3
    }
    Rectangle {
        width: parent.width; height: root.size
        color: "transparent"
        radius: Theme.rControl
        border.width: hover.hovered || backend.editingSymbol === root.symbolId ? 2 : Theme.hairline
        border.color: hover.hovered || backend.editingSymbol === root.symbolId ? Theme.accent : Theme.border
    }
    Rectangle {
        visible: root.instances > 0
        anchors.right: preview.right; anchors.top: preview.top; anchors.margins: 2
        width: count.implicitWidth + 6; height: 12; radius: 6
        color: Theme.accent
        Text { id: count; anchors.centerIn: parent; text: root.instances; font.family: Theme.fontFamily; font.pixelSize: 9; font.weight: Theme.wHeading; color: Theme.accentText }
    }
    Text {
        id: label
        anchors.top: preview.bottom; anchors.topMargin: Theme.s1
        width: parent.width
        horizontalAlignment: Text.AlignHCenter
        text: root.name
        elide: Text.ElideRight
        font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel
        color: backend.editingSymbol === root.symbolId ? Theme.accent : Theme.textSecondary
    }
    HoverHandler { id: hover }
    TapHandler { acceptedModifiers: Qt.NoModifier; onTapped: root.place(); onDoubleTapped: root.edit() }
    TapHandler { acceptedModifiers: Qt.ShiftModifier; onTapped: root.selectInstances() }
    Tooltip { text: qsTr("%1 — click to place, Shift+click selects its %2 instance(s), double-click edits the source").arg(root.name).arg(root.instances); visible: hover.hovered }
}
