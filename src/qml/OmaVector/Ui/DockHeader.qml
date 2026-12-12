import QtQuick

// Header strip of a dock group: a row of TabButtons and an optional
// trailing action slot (the ≡ menu). currentIndex only shows the lit tab: a
// click emits activated(index) and the caller updates what it is bound to.
Rectangle {
    id: root
    property var tabs: []
    property var tips: []   // one explanation per tab
    property int currentIndex: 0
    property alias trailing: trailingSlot.data
    signal activated(int index)

    implicitHeight: Theme.hDockHeader
    color: Theme.panelBg

    Row {
        anchors.left: parent.left
        anchors.leftMargin: Theme.s1
        anchors.bottom: parent.bottom
        height: parent.height
        Repeater {
            model: root.tabs
            TabButton {
                required property int index
                required property var modelData
                text: modelData
                tip: index < root.tips.length ? root.tips[index] : ""
                uppercase: false
                height: root.height
                // Not self-toggling: a click must not break the checked binding.
                checkable: false
                checked: root.currentIndex === index
                onClicked: root.activated(index)
            }
        }
    }
    Item {
        id: trailingSlot
        anchors.right: parent.right
        anchors.rightMargin: Theme.s1
        anchors.verticalCenter: parent.verticalCenter
        width: childrenRect.width; height: parent.height
    }
    Rectangle {
        anchors.bottom: parent.bottom
        width: parent.width; height: Theme.hairline
        color: Theme.border
    }
}
