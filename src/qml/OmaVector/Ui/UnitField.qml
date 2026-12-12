import QtQuick
import OmaVector.Controls 1.0

// Geometry stays in SVG pixels; only entry/display follows document units.
ValueField {
    id: root
    property alias pixels: raw.value
    property string unit: backend.documentUnit
    property string axis: ""
    property real minimumPixels: -999999
    property real maximumPixels: 999999
    readonly property real factor: (backend.unitScale, backend.unitFactor(unit))
    readonly property real origin: axis === "x" ? backend.unitOrigin.x : axis === "y" ? backend.unitOrigin.y : 0
    signal pixelEdited(real pixels)
    signal pixelEditingFinished(real pixels)
    showLabel: true
    suffix: unit === "custom" ? backend.unitLabel : unit
    decimals: backend.unitDecimals
    from: (minimumPixels - origin) / factor
    to: (maximumPixels - origin) / factor
    value: (pixels - origin) / factor
    parseInput: function(text) { return backend.parseUnitLength(text, unit) / factor }
    inputValidator: RegularExpressionValidator { regularExpression: /[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?\s*[A-Za-z]*/ }
    NumericValue { id: raw }
    onEdited: v => { raw.setValue(v * factor + origin); pixelEdited(pixels) }
    onEditingFinished: v => pixelEditingFinished(pixels)
}
