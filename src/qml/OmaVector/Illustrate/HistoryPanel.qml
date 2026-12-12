pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui

// Every undo step; click one to jump there.
ListView {
    id: list
    clip: true
    model: history
    // Rows are made when they scroll in, never ahead of time: a row still being made
    // when the document changes is cancelled against a list that has already shrunk.
    cacheBuffer: 0
    boundsBehavior: Flickable.StopAtBounds
    C.ScrollBar.vertical: ScrollBar {}
    onCountChanged: positionViewAtIndex(history.currentIndex, ListView.Contain)
    Connections {
        target: history
        function onChanged() { list.positionViewAtIndex(history.currentIndex, ListView.Contain) }
    }
    delegate: Rectangle {
        id: row
        required property int index
        required property string text
        required property bool current
        required property bool future
        width: list.width; height: Theme.hRow + Theme.s1
        color: current ? Theme.selectionWash : hover.hovered ? Theme.hovered(Theme.panelBg) : "transparent"
        HoverHandler { id: hover }
        TapHandler { onTapped: history.jumpTo(row.index) }
        Tooltip { visible: hover.hovered; detail: qsTr("Click to go back to this step; the steps after it stay until you make a new edit.") }
        Row {
            anchors.left: parent.left; anchors.leftMargin: Theme.s2; anchors.verticalCenter: parent.verticalCenter
            spacing: Theme.s2
            Icon { anchors.verticalCenter: parent.verticalCenter; name: row.index === 0 ? "file" : "check"; size: 14; color: row.current ? Theme.accent : row.future ? Theme.textMuted : Theme.textSecondary }
            Text { anchors.verticalCenter: parent.verticalCenter; text: row.text; font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: row.current ? Theme.textPrimary : row.future ? Theme.textMuted : Theme.textSecondary }
        }
    }
}
