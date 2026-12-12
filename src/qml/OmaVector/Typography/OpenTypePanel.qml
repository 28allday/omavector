pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as C
import OmaVector.Ui
import OmaVector.Illustrate

// OpenType features: every feature the selected font declares
// in its GSUB and GPOS tables, as a switch. Qt hands the settings to
// HarfBuzz, so what you switch on is what the glyphs do.
Item {
    id: root
    property var workspace: null
    // One text object or several; the fields show the first one and changes go to all.
    readonly property bool hasText: backend.selectionAllText === undefined ? backend.selectionIsText : backend.selectionAllText
    readonly property var features: backend.fontFeatures(backend.selectionFontFamily)
    // Features a shaper applies unless told otherwise: with no override they are on.
    readonly property var defaultOn: ["kern", "liga", "calt"]
    function featureOn(tag) {
        const v = (backend.selectionFeatures || {})[tag]
        return v !== undefined ? v !== 0 : defaultOn.indexOf(tag) >= 0
    }
    readonly property var common: ["liga", "dlig", "calt", "salt", "smcp", "c2sc", "case", "onum", "lnum", "tnum", "pnum", "frac", "ordn", "sups", "subs", "zero", "swsh", "titl"]

    EmptyState {
        anchors.fill: parent
        visible: !root.hasText
        iconName: "sparkles"; title: qsTr("No text selected")
        description: qsTr("OpenType features are switched on per text object.")
    }
    Flickable {
        anchors.fill: parent
        visible: root.hasText
        contentHeight: col.implicitHeight
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        C.ScrollBar.vertical: ScrollBar {}
        Column {
            id: col
            width: parent.width
            PanelSection {
                title: qsTr("Quick Stylistic & Alternates")
                Flow {
                    width: parent.width - Theme.s2 * 2
                    spacing: Theme.s1
                    Repeater {
                        model: [
                            { tag: "ss01", label: qsTr("SS01"), tip: qsTr("Stylistic Set 1 (ss01).") },
                            { tag: "ss02", label: qsTr("SS02"), tip: qsTr("Stylistic Set 2 (ss02).") },
                            { tag: "ss03", label: qsTr("SS03"), tip: qsTr("Stylistic Set 3 (ss03).") },
                            { tag: "ss04", label: qsTr("SS04"), tip: qsTr("Stylistic Set 4 (ss04).") },
                            { tag: "ss05", label: qsTr("SS05"), tip: qsTr("Stylistic Set 5 (ss05).") },
                            { tag: "swsh", label: qsTr("Swash"), tip: qsTr("Swash glyph alternates (swsh).") },
                            { tag: "titl", label: qsTr("Titling"), tip: qsTr("Titling alternates (titl).") },
                            { tag: "calt", label: qsTr("Ctx Alt"), tip: qsTr("Contextual alternates (calt).") },
                            { tag: "frac", label: qsTr("Fractions"), tip: qsTr("Diagonal fractions (frac).") },
                            { tag: "smcp", label: qsTr("Small Caps"), tip: qsTr("True small capitals (smcp).") }
                        ]
                        ToolButton {
                            id: quickFeat
                            required property var modelData
                            objectName: "openTypeQuick_" + modelData.tag
                            text: modelData.label
                            showLabel: true
                            tip: modelData.tip
                            checked: root.featureOn(modelData.tag)
                            onClicked: backend.setSelectionFeature(quickFeat.modelData.tag, !quickFeat.checked)
                        }
                    }
                }
                ToolButton {
                    objectName: "openTypeResetFeatures"
                    text: qsTr("Reset Features")
                    showLabel: true
                    tip: qsTr("Clear all OpenType feature overrides on the selected text.")
                    enabled: Object.keys(backend.selectionFeatures || {}).length > 0
                    onClicked: backend.resetSelectionFeatures()
                }
            }
            PanelSection {
                title: qsTr("%1 — %2 features").arg(backend.selectionFontFamily).arg(root.features.length)
                Text { visible: root.features.length === 0; width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("This font declares no OpenType features."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                Repeater {
                    model: root.features.filter(t => root.common.indexOf(t) >= 0 || t.indexOf("ss") === 0 || t.indexOf("cv") === 0)
                    Row {
                        id: featRow
                        required property string modelData
                        readonly property bool on: root.featureOn(modelData)
                        width: parent.width - Theme.s2 * 2
                        height: Theme.hRow
                        spacing: Theme.s2
                        Toggle { tip: qsTr("Switch this font feature on for the selected text."); anchors.verticalCenter: parent.verticalCenter; checked: featRow.on; onToggled: backend.setSelectionFeature(featRow.modelData, checked) }
                        Text { anchors.verticalCenter: parent.verticalCenter; width: parent.width - 26 - 44 - Theme.s2 * 2; elide: Text.ElideRight; text: backend.featureName(featRow.modelData); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                        Text { anchors.verticalCenter: parent.verticalCenter; width: 44; horizontalAlignment: Text.AlignRight; text: featRow.modelData; font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                    }
                }
            }
            PanelSection {
                title: qsTr("Always available")
                Text { width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: qsTr("Kerning, ligatures and contextual alternates are on by default when the font has them; switching one off here writes it into the file as font-feature-settings, which browsers honour too."); font.family: Theme.fontFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
                Repeater {
                    model: ["kern", "liga", "calt"].filter(t => root.features.indexOf(t) < 0)
                    Row {
                        id: baseRow
                        required property string modelData
                        readonly property bool off: backend.selectionFeatures[modelData] === 0
                        width: parent.width - Theme.s2 * 2
                        height: Theme.hRow
                        spacing: Theme.s2
                        Toggle { tip: qsTr("Switch this default feature of the font off for the selected text."); anchors.verticalCenter: parent.verticalCenter; checked: !baseRow.off; onToggled: backend.setSelectionFeature(baseRow.modelData, checked) }
                        Text { anchors.verticalCenter: parent.verticalCenter; text: backend.featureName(baseRow.modelData); font.family: Theme.fontFamily; font.pixelSize: Theme.fsControl; color: Theme.textPrimary }
                    }
                }
            }
            PanelSection {
                visible: root.features.filter(t => root.common.indexOf(t) < 0 && t.indexOf("ss") !== 0 && t.indexOf("cv") !== 0).length > 0
                title: qsTr("Other tags in this font")
                Text { width: parent.width - Theme.s2 * 2; wrapMode: Text.WordWrap; text: root.features.filter(t => root.common.indexOf(t) < 0 && t.indexOf("ss") !== 0 && t.indexOf("cv") !== 0).join("  "); font.family: Theme.monoFamily; font.pixelSize: Theme.fsLabel; color: Theme.textMuted }
            }
        }
    }
}
