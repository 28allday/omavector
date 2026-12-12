import QtQuick
import QtQuick.Window
import QtQuick.Controls.Basic as C

// Horizontal toolbar navigation without stealing numeric drag-scrubbing.
Item {
    id: root
    default property alias content: contentHost.data
    property alias contentWidth: viewport.contentWidth
    property alias contentX: viewport.contentX
    property string label: qsTr("Tool options")
    readonly property bool overflow: contentWidth > width + 1
    readonly property real maximumX: Math.max(0, contentWidth - viewport.width)
    readonly property real viewportWidth: viewport.width
    Accessible.role: Accessible.ToolBar
    Accessible.name: label

    function scrollTo(position) { viewport.contentX = Math.max(0, Math.min(maximumX, position)) }
    function page(direction) { scrollTo(contentX + direction * Math.max(120, viewport.width * .65)) }
    function navigationKey(event) {
        if (event.key === Qt.Key_Home) scrollTo(0)
        else if (event.key === Qt.Key_End) scrollTo(maximumX)
        else { event.accepted = false; return }
        event.accepted = true
    }
    function reveal(item) {
        if (!visible || !item) return
        let parent = item.parent
        while (parent && parent !== viewport.contentItem) parent = parent.parent
        if (!parent) return
        const left = item.mapToItem(viewport.contentItem, 0, 0).x
        const right = left + item.width
        if (left < contentX + Theme.s2) scrollTo(left - Theme.s2)
        else if (right > contentX + viewport.width - Theme.s2) scrollTo(right - viewport.width + Theme.s2)
    }
    function wheel(event, horizontal) {
        if (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)) { event.accepted = false; return }
        if (!horizontal && (event.pixelDelta.x !== 0 || event.angleDelta.x !== 0)) { event.accepted = false; return }
        const pixel = horizontal ? event.pixelDelta.x : event.pixelDelta.y
        const angle = horizontal ? event.angleDelta.x : event.angleDelta.y
        scrollTo(contentX - (pixel !== 0 ? pixel : angle / 120 * 72))
        event.accepted = true
    }
    onMaximumXChanged: scrollTo(contentX)
    Connections {
        target: root.Window.window
        function onActiveFocusItemChanged() { root.reveal(target.activeFocusItem) }
    }

    Flickable {
        id: viewport
        objectName: "optionsViewport"
        anchors.fill: parent
        anchors.rightMargin: root.overflow ? navigation.width + Theme.s2 : 0
        contentHeight: height
        interactive: false
        boundsBehavior: Flickable.StopAtBounds
        clip: true
        Item {
            id: contentHost
            width: root.contentWidth
            height: viewport.height
        }
        C.ScrollBar.horizontal: ScrollBar {
            objectName: "optionsScrollbar"
            policy: root.overflow ? C.ScrollBar.AlwaysOn : C.ScrollBar.AlwaysOff
            height: 8
        }
        WheelHandler {
            target: null; enabled: root.overflow
            orientation: Qt.Horizontal
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            onWheel: event => root.wheel(event, true)
        }
        WheelHandler {
            target: null; enabled: root.overflow
            orientation: Qt.Vertical
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            onWheel: event => root.wheel(event, false)
        }
    }
    Row {
        id: navigation
        objectName: "optionsNavigation"
        visible: root.overflow
        anchors.right: parent.right; anchors.rightMargin: Theme.s1
        anchors.verticalCenter: parent.verticalCenter
        spacing: Theme.s1
        IconButton {
            objectName: "previousOptions"
            iconName: "chevron-left"; text: qsTr("Previous options")
            tip: qsTr("The options bar is wider than the window; scroll it back.")
            enabled: root.contentX > .5
            focusPolicy: Qt.StrongFocus
            autoRepeat: true
            onClicked: root.page(-1)
            Keys.onLeftPressed: root.page(-1)
            Keys.onRightPressed: root.page(1)
            Keys.onPressed: event => root.navigationKey(event)
        }
        IconButton {
            objectName: "moreOptions"
            iconName: "chevron-right"; text: qsTr("More options")
            tip: qsTr("The options bar is wider than the window; scroll to the rest.")
            enabled: root.contentX < root.maximumX - .5
            focusPolicy: Qt.StrongFocus
            autoRepeat: true
            onClicked: root.page(1)
            Keys.onLeftPressed: root.page(-1)
            Keys.onRightPressed: root.page(1)
            Keys.onPressed: event => root.navigationKey(event)
        }
    }
}
