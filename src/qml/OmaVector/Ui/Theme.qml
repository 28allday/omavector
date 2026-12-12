pragma Singleton

import QtQuick
import OmaVector.Desktop

// The single source of every colour, dimension, radius, duration and type
// size in OmaVector. Nothing outside this file may contain a colour literal
// or a magic dimension. The palette is FIXED: an editing surface stays colour-stable whatever
// the desktop theme does. The one exception is the ACCENT, which follows the
// Omarchy theme: the chrome may belong to the desktop, the pasteboard around
// the artwork may not. Everything the drawing is read against stays put.
QtObject {
    id: theme

    // ── Identity ────────────────────────────────────────────────────────────
    readonly property string appName: "OmaVector"

    // ── Colour ──────────────────────────────────────────────────────────────
    readonly property color windowBg: "#0B0E13"
    readonly property color panelBg: "#111722"
    readonly property color panelRaised: "#171E2A"
    readonly property color controlBg: "#1B2431"
    readonly property color controlHover: "#222D3D"
    readonly property color border: "#293241"
    readonly property color borderStrong: "#3A4658"

    readonly property color textPrimary: "#E7EDF7"
    readonly property color textSecondary: "#A7B1C1"
    readonly property color textMuted: "#909BAE"

    // The desktop's accent when Omarchy is there, the Oma accent when it is
    // not (plain Arch, a container) — and the app must look finished
    // either way, so the fallback is a fixed blue.
    readonly property color accent: OmarchyTheme.accent
    readonly property color accentPressed: Qt.darker(accent, 1.35)
    readonly property color aiAccent: "#8B5CF6"
    readonly property color success: "#34D399"
    readonly property color warning: "#FBBF24"
    readonly property color danger: "#EF4444"

    // Compare linear-light contrast, including medium desktop accents.
    function luminance(c) {
        function channel(v) { return v <= 0.04045 ? v / 12.92 : Math.pow((v + 0.055) / 1.055, 2.4) }
        return 0.2126 * channel(c.r) + 0.7152 * channel(c.g) + 0.0722 * channel(c.b)
    }
    function contrastingText(c) { return luminance(c) > 0.1791287847 ? "#000000" : "#FFFFFF" }
    readonly property color accentText: contrastingText(accent)
    readonly property color aiAccentText: "#F5F3FF"

    // Derived interaction states. Every control derives from these rather
    // than inventing its own hover or pressed colour.
    function hovered(base) { return Qt.lighter(base, 1.06) }
    function pressedOn(base) { return Qt.darker(base, 1.08) }

    // A value typed into a field but not yet entered is taken before the
    // button pressed beside it acts: a click never moves focus off the field.
    function commitPendingEdit(item) {
        const w = item ? item.Window.window : null
        for (let f = w ? w.activeFocusItem : null; f; f = f.parent)
            if (typeof f.finishEditing === "function") { f.finishEditing(); return }
    }
    readonly property real disabledOpacity: 0.38
    readonly property color dropValid: accent
    readonly property color dropInvalid: danger

    // ── Canvas surfaces ─────────────────────────────────────────────────────
    // The pasteboard is the window ground: the document floats on the
    // darkest value in the system so its own pixels read true.
    readonly property color pasteboard: "#23262D"
    // Guides, grid and selection wash are chrome drawn OVER the artwork, not
    // part of it, so they take the accent with everything else — a cyan
    // marquee against a gold accent reads as two apps in one window.
    readonly property color guide: Qt.rgba(accent.r, accent.g, accent.b, 0.7)
    readonly property color gridLine: Qt.rgba(accent.r, accent.g, accent.b, 0.16)
    readonly property color rulerBg: panelBg
    readonly property color rulerTick: textMuted
    readonly property color rulerText: textSecondary
    // Translucent scrims laid over image content.
    readonly property color scrim: Qt.rgba(0, 0, 0, 0.55)
    readonly property color selectionFill: Qt.rgba(accent.r, accent.g, accent.b, 0.10)
    // The tint under a chosen row, card or rail item.
    readonly property color selectionWash: Qt.rgba(accent.r, accent.g, accent.b, 0.14)

    // ── Spacing ─────────────────────────────────────────────────────────────
    // The scale: 4, 8, 12, 16, 24. Named by step so call sites read
    // as intent rather than arithmetic.
    readonly property int s1: Math.round(4 * densityScale)
    readonly property int s2: Math.round(8 * densityScale)
    readonly property int s3: Math.round(12 * densityScale)
    readonly property int s4: Math.round(16 * densityScale)
    readonly property int s5: Math.round(24 * densityScale)

    // ── Radius ──────────────────────────────────────────────────────────────
    // Controls 3, menus and dialogs 4, major docks square.
    readonly property int rControl: 3
    readonly property int rMenu: 4
    readonly property int rPanel: 0

    // ── Lines ───────────────────────────────────────────────────────────────
    readonly property int hairline: 1
    readonly property int focusRing: 1
    readonly property int selectionRing: 2
    readonly property int activeUnderline: 2

    // ── Density ─────────────────────────────────────────────────────────────
    // compact (default) | normal | comfortable, set from Preferences by the
    // window. Scales spacing, bar and control heights only — never type size,
    // icons, dock widths or artwork previews. Every panel sizes itself from
    // the tokens below, so nothing else needs to know the density.
    property string density: "compact"
    readonly property real densityScale: density === "comfortable" ? 1.25
                                       : density === "normal" ? 1.12
                                       : 1.0

    // ── Type ────────────────────────────────────────────────────────────────
    // Inter when installed, Noto Sans otherwise.
    readonly property string fontFamily: {
        const families = Qt.fontFamilies()
        if (families.indexOf("Inter") >= 0) return "Inter"
        if (families.indexOf("Noto Sans") >= 0) return "Noto Sans"
        return "sans-serif"
    }
    // Numeric readouts want tabular digits so values do not jitter.
    readonly property string monoFamily: {
        const families = Qt.fontFamilies()
        if (families.indexOf("Inter") >= 0) return "Inter"
        if (families.indexOf("Noto Sans Mono") >= 0) return "Noto Sans Mono"
        return "monospace"
    }

    readonly property int fsBase: 12
    readonly property int fsLabel: 11
    readonly property int fsControl: 12
    readonly property int fsHeading: 12
    readonly property int fsTitle: 15
    readonly property int fsRuler: 9
    readonly property int wHeading: Font.DemiBold
    readonly property int wNormal: Font.Normal

    // ── Control metrics ─────────────────────────────────────────────────────
    readonly property int hTitleBar: Math.round(44 * densityScale)
    readonly property int hOptionsBar: Math.round(40 * densityScale)
    readonly property int hDocTabs: Math.round(32 * densityScale)
    readonly property int hStatusBar: Math.round(30 * densityScale)
    readonly property int hRuler: 18
    readonly property int hControl: Math.round(24 * densityScale)
    readonly property int hRow: Math.round(22 * densityScale)
    readonly property int hLayerRow: Math.round(48 * densityScale)
    readonly property int hEffectRow: Math.round(24 * densityScale)
    readonly property int hTab: Math.round(32 * densityScale)
    readonly property int hDockHeader: Math.round(32 * densityScale)
    readonly property int szIcon: 16
    readonly property int szIconHit: Math.round(24 * densityScale)
    readonly property int szToolCell: Math.round(38 * densityScale)
    readonly property int szThumb: 40
    readonly property int wToolDock: 200
    // Illustrate workspace docks: tool dock left, right
    // dock with Layers/Properties/Appearance, swatch strip along the bottom.
    readonly property int wRightDock: 360
    readonly property int wRightDockMin: 300
    readonly property int wRightDockMax: 480
    readonly property int hSwatchStrip: 120
    // Two swatch rows, their gaps and the header must always fit, whatever the density.
    readonly property int hSwatchStripMin: Math.max(96, hDockHeader + szSwatch * 2 + s2 * 3)
    readonly property int hSwatchStripMax: 220
    readonly property int hContextBar: Math.round(40 * densityScale)
    readonly property int hWorkspaceBar: Math.round(44 * densityScale)
    readonly property int szSwatch: 32
    readonly property int szMiniSwatch: 14
    readonly property int hObjectRow: Math.round(26 * densityScale)
    readonly property int wToolGrid: 96
    readonly property int wSplitter: 4
    readonly property int wScrollBar: 10
    readonly property int dragThreshold: 4

    // ── Motion ──────────────────────────────────────────────────────────────
    readonly property int dFast: 100
    readonly property int dNormal: 130
    readonly property int dSlow: 160
    readonly property int easing: Easing.OutCubic
    readonly property int tooltipDelay: 450
}
