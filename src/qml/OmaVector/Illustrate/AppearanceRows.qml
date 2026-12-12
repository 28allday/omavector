import QtQuick
import OmaVector.Ui

// Fill, stroke, width, opacity, cap/join, blend — shared by the Properties
// and Appearance panels.
Column {
    id: root
    spacing: Theme.s1
    ColorPopup { id: fillPopup; target: "fill"; parent: fillWell; y: fillWell.height + Theme.s1 }
    ColorPopup { id: strokePopup; target: "stroke"; parent: strokeWell; y: strokeWell.height + Theme.s1 }
    Row {
        spacing: Theme.s2
        SwatchButton { tip: qsTr("Fill colour of the selection; click to edit."); id: fillWell; anchors.verticalCenter: parent.verticalCenter; swatch: backend.fill; none: backend.fillNone; stops: backend.fillPreviewStops; patternId: backend.fillPattern; size: Theme.hControl; label: qsTr("Fill"); onClicked: fillPopup.open() }
        Text { anchors.verticalCenter: parent.verticalCenter; width: 52; text: qsTr("Fill"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        Text { anchors.verticalCenter: parent.verticalCenter; text: backend.fillNone ? qsTr("None") : backend.fillKind === "linear" ? qsTr("Linear gradient") : backend.fillKind === "radial" ? qsTr("Radial gradient") : backend.fillKind === "pattern" ? qsTr("Pattern") : backend.fillKind === "reference" ? qsTr("Not drawn") : ("#" + Qt.rgba(backend.fill.r, backend.fill.g, backend.fill.b, 1).toString().substr(1, 6).toUpperCase()); font.family: Theme.monoFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
    }
    Row {
        spacing: Theme.s2
        SwatchButton { tip: qsTr("Stroke colour of the selection; click to edit."); id: strokeWell; anchors.verticalCenter: parent.verticalCenter; swatch: backend.stroke; none: backend.strokeNone; stops: backend.strokePreviewStops; patternId: backend.strokePattern; size: Theme.hControl; label: qsTr("Stroke"); onClicked: strokePopup.open() }
        Text { anchors.verticalCenter: parent.verticalCenter; width: 52; text: qsTr("Stroke"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        ValueField { tip: qsTr("Width of the stroke."); anchors.verticalCenter: parent.verticalCenter; width: 84; value: backend.strokeWidth; from: 0; to: 1000; step: 0.5; decimals: 1; suffix: " px"; onEdited: v => backend.strokeWidth = v }
        SegmentedControl { tips: [qsTr("Ends stop at the point."), qsTr("Rounded ends."), qsTr("Square ends that reach past the point.")]; tip: qsTr("How the ends of an open stroke are drawn.");
            anchors.verticalCenter: parent.verticalCenter
            icons: ["square", "circle", "diamond"]
            names: [qsTr("Butt cap"), qsTr("Round cap"), qsTr("Square cap")]
            currentIndex: backend.strokeCap
            onActivated: i => backend.strokeCap = i
        }
    }
    Row {
        spacing: Theme.s2
        Text { anchors.verticalCenter: parent.verticalCenter; width: Theme.hControl + Theme.s2 + 52; text: qsTr("Join / dash"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        SegmentedControl { tips: [qsTr("Sharp corners."), qsTr("Rounded corners."), qsTr("Cut-off corners.")]; tip: qsTr("How the corners of a stroke are drawn.");
            anchors.verticalCenter: parent.verticalCenter
            icons: ["triangle", "circle", "hexagon"]
            names: [qsTr("Miter join"), qsTr("Round join"), qsTr("Bevel join")]
            currentIndex: backend.strokeJoin
            onActivated: i => backend.strokeJoin = i
        }
        Toggle { tip: qsTr("Dash the stroke. It starts with dashes three times the stroke width and gaps twice the width; set your own lengths below."); anchors.verticalCenter: parent.verticalCenter; label: qsTr("Dashed"); checked: backend.dashed; onToggled: backend.dashed = checked }
    }
    Row {
        visible: backend.dashed
        spacing: Theme.s2
        Text { anchors.verticalCenter: parent.verticalCenter; width: Theme.hControl + Theme.s2 + 52; text: qsTr("Dash / gap"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        ValueField { tip: qsTr("Length of each dash."); objectName: "dashLength"; anchors.verticalCenter: parent.verticalCenter; width: 74; label: qsTr("Dash length"); value: backend.dashLength; from: 0.01; to: 10000; step: 1; decimals: 2; suffix: " px"; onEdited: v => backend.dashLength = v }
        ValueField { tip: qsTr("Length of the gap between dashes."); objectName: "dashGap"; anchors.verticalCenter: parent.verticalCenter; width: 74; label: qsTr("Gap length"); value: backend.dashGap; from: 0.01; to: 10000; step: 1; decimals: 2; suffix: " px"; onEdited: v => backend.dashGap = v }
    }
    // Arrowheads: a marker at each end of an open stroke, in the stroke's paint.
    Row {
        visible: !backend.strokeNone
        spacing: Theme.s2
        readonly property var presets: backend.markerPresets()
        readonly property var keys: [""].concat(presets.map(p => p.id))
        Text { anchors.verticalCenter: parent.verticalCenter; width: Theme.hControl + Theme.s2 + 52; text: qsTr("Arrowheads"); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textSecondary }
        ComboField { tip: qsTr("Arrowhead or marker at the start of the path."); anchors.verticalCenter: parent.verticalCenter; width: 94; caption: qsTr("Start"); model: [qsTr("None")].concat(parent.presets.map(p => p.name)); currentIndex: Math.max(0, parent.keys.indexOf(backend.markerStart)); onActivated: i => backend.markerStart = parent.keys[i] }
        ComboField { tip: qsTr("Arrowhead or marker at the end of the path."); anchors.verticalCenter: parent.verticalCenter; width: 94; caption: qsTr("End"); model: [qsTr("None")].concat(parent.presets.map(p => p.name)); currentIndex: Math.max(0, parent.keys.indexOf(backend.markerEnd)); onActivated: i => backend.markerEnd = parent.keys[i] }
        ValueField { tip: qsTr("Size of the markers relative to the stroke width."); anchors.verticalCenter: parent.verticalCenter; width: 58; value: backend.markerScale * 100; from: 10; to: 1000; step: 10; decimals: 0; suffix: " %"; onEdited: v => backend.markerScale = v / 100 }
    }
    SliderField { tip: qsTr("Opacity of the whole object."); width: root.width; label: qsTr("Opacity"); labelWidth: Theme.hControl + Theme.s2 + 52; from: 0; to: 100; decimals: 0; suffix: "%"; value: Math.round(backend.opacity * 100); onEditingFinished: v => backend.opacity = v / 100 }
    ComboField { tip: qsTr("How the object blends with what is below it.");
        width: root.width
        caption: qsTr("Blend")
        model: ["normal", "multiply", "screen", "overlay", "darken", "lighten", "color-dodge", "color-burn", "hard-light", "soft-light", "difference", "exclusion"]
        currentIndex: Math.max(0, model.indexOf(backend.blend))
        onActivated: i => backend.blend = model[i]
    }
}
