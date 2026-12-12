import QtQuick
import QtQuick.Controls.Basic as C

// The right-click menu of any text box or number field. The window shows it
// for the field under the pointer; the field keeps the keyboard and its
// selection while the menu is open.
ContextMenu {
    id: root
    property Item target: null
    readonly property bool editable: target !== null && target.readOnly === false
    readonly property bool hasSelection: target !== null && target.selectedText !== undefined && target.selectedText.length > 0
    focus: false
    gutter: false
    implicitWidth: 180
    function show(item, x, y) {
        target = item
        if (!item.activeFocus) item.forceActiveFocus()
        popup(x, y)
    }
    onClosed: target = null
    MenuAction { text: qsTr("Cut"); shortcut: "Ctrl+X"; enabled: root.editable && root.hasSelection; onTriggered: root.target.cut() }
    MenuAction { text: qsTr("Copy"); shortcut: "Ctrl+C"; enabled: root.hasSelection; onTriggered: root.target.copy() }
    MenuAction { text: qsTr("Paste"); shortcut: "Ctrl+V"; enabled: root.editable && root.target.canPaste; onTriggered: root.target.paste() }
    C.MenuSeparator { padding: Theme.s1; contentItem: Rectangle { implicitHeight: Theme.hairline; color: Theme.border } }
    MenuAction { text: qsTr("Select All"); shortcut: "Ctrl+A"; enabled: root.target !== null; onTriggered: root.target.selectAll() }
}
