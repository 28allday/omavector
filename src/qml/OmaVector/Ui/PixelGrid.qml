import QtQuick
import QtQuick.Window

// Align the item geometry, keeping input, overlays and rendered pixels in one
// coordinate system. Ancestors can move during layout without moving the item
// locally, so recheck after window animations and layout changes settle.
QtObject {
    id: grid
    property Item viewport: null
    property rect region: Qt.rect(0, 0, 0, 0)
    property rect aligned: region
    readonly property real ratio: viewport ? Math.max(1, viewport.Screen.devicePixelRatio) : 1

    function align() {
        if (!viewport || !viewport.Window.window) { aligned = region; return }
        const a = viewport.mapToItem(null, region.x, region.y)
        const b = viewport.mapToItem(null, region.x + region.width, region.y + region.height)
        // Rotated or scaled hosts need their own sampling transform.
        if (Math.abs(b.x - a.x - region.width) > 0.000001 || Math.abs(b.y - a.y - region.height) > 0.000001) {
            aligned = region
            return
        }
        const left = Math.ceil(a.x * ratio - 0.0000001) / ratio
        const top = Math.ceil(a.y * ratio - 0.0000001) / ratio
        const right = Math.floor(b.x * ratio + 0.0000001) / ratio
        const bottom = Math.floor(b.y * ratio + 0.0000001) / ratio
        aligned = Qt.rect(region.x + left - a.x, region.y + top - a.y,
                          Math.max(0, right - left), Math.max(0, bottom - top))
    }
    onViewportChanged: align()
    onRegionChanged: align()
    onRatioChanged: align()
    Component.onCompleted: align()
    property Connections windowUpdates: Connections {
        target: grid.viewport ? grid.viewport.Window.window : null
        function onAfterAnimating() { grid.align() }
        function onScreenChanged() { grid.align() }
    }
}
