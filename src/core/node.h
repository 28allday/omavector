// The typed object tree. A Node is one SVG element the editor understands
// (or an opaque one it preserves). Every value field lives in NodeProps so
// an undo step can snapshot a node without its children.
#pragma once
#include "mesh.h"
#include "freeform.h"
#include "pathdata.h"
#include "paragraphstyle.h"
#include "characterstyle.h"
#include "embeddedfont.h"
#include <QBrush>
#include <QColor>
#include <QFont>
#include <QList>
#include <QMap>
#include <QPainterPath>
#include <QRectF>
#include <QString>
#include <QTransform>
#include <QVariantMap>
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <vector>

enum class NodeType { Layer, Group, Rect, Ellipse, Path, Line, Text, Image, Use, Unknown };

class Document;
struct LivePaintCache;
struct LiveBlendCache;
struct TextLayoutResult;

// A named authored stop keeps its ink recipe independently of the gradient's
// interpolation. Preview RGB alone cannot retain a spot plate or ICC values.
// Immutable sharing keeps sampled ramps and undo copies inexpensive.
struct GradientInk {
    QString name, space;
    std::array<double, 4> base{};
    int channels = 0;
    double tint = 1;
    bool spot = false;
    QColor preview; // current opaque preview; stop alpha is independent
    bool validFor(const QColor &) const;
    QString data() const;
    static std::shared_ptr<const GradientInk> fromData(const QString &, const QColor &);
    qsizetype bytes() const { return sizeof(GradientInk) + 2 * (name.size() + space.size()); }
    bool operator==(const GradientInk &o) const {
        return name == o.name && space == o.space && base == o.base && channels == o.channels
            && tint == o.tint && spot == o.spot && preview == o.preview;
    }
};

struct GradientStop {
    qreal offset = 0;         // 0..1
    QColor color = Qt::black; // alpha carries stop-opacity
    std::shared_ptr<const GradientInk> ink;
    GradientStop() = default;
    GradientStop(qreal position, const QColor &value) : offset(position), color(value) {}
    bool hasInk() const { return ink && ink->validFor(color); }
    qsizetype bytes() const { return sizeof(GradientStop) + (ink ? ink->bytes() : 0); }
    bool operator==(const GradientStop &o) const {
        return offset == o.offset && color == o.color
            && (ink == o.ink || (ink && o.ink && *ink == *o.ink));
    }
    bool operator!=(const GradientStop &o) const { return !(*this == o); }
};

// A fill or stroke paint. Gradients are typed: the geometry
// lives in the paint, in the object's unit box by default (SVG
// objectBoundingBox) or in user space; `ref` remembers the id it was read
// under so a save reuses it. Other url() paints stay References, verbatim.
struct Paint {
    enum Kind { None, Color, Reference, Linear, Radial, Pattern, Mesh, Freeform };
    enum Spread { Pad, Reflect, Repeat };
    Kind kind = None;
    QColor color = Qt::black;
    qreal opacity = 1.0;
    QString ref;              // Reference: "url(#id)" verbatim; gradients: the bare id (may be empty)
    qreal inkTint = 1;        // named ink coverage, independent of opacity
    int overprintMode = 1;    // PDF OPM: 0 paints zero CMYK components; 1 preserves them
    bool overprint = false;  // preserve underlying plates when this paint prints
    // Evaluated source tint from an imported PDF. Editing the ink or tint
    // invalidates this snapshot; undo can restore it with the original paint.
    QColor inkPreview, inkPreviewBase;
    qreal inkPreviewTint = 1;
    bool hasInkPreview() const { return kind == Color && !global.isEmpty() && inkPreview.isValid() && color == inkPreviewBase && inkTint == inkPreviewTint; }
    void setInkPreview(const QColor &preview) { inkPreview = preview; inkPreviewBase = color; inkPreviewTint = inkTint; }
    QColor inkColor() const;
    QString pdfSource; // bounded source-component snapshot for PDF blending
    QString printData() const;
    void readPrintData(const QString &data);
    QString global;           // Color: the name of the document global colour this paint follows (empty = its own)
    QList<GradientStop> stops;
    // Empty follows the document's working space. SVG paints retain their
    // own inherited interpolation space independently of the painted object.
    QString interpolation;
    QList<GradientStop> sampledStops() const;
    QPointF g1 = QPointF(0, 0), g2 = QPointF(1, 0);   // linear start/end; radial centre/focal
    qreal radius = 0.5;
    bool objectBounds = true;
    QTransform gradientTransform;
    Spread spread = Pad;
    // Pattern: this paint's own transform, applied after the def's
    // patternTransform in the painted object's local space (the Gradient
    // tool moves, scales and rotates the tiling per object). Saved as a
    // derived <pattern href="#ref"> so any SVG viewer follows it.
    QTransform patternTransform;
    // Mesh: the gradient mesh itself, in the object's local space through
    // gradientTransform (always userSpaceOnUse). Saved as an SVG 2
    // <meshgradient>, the form Inkscape reads and writes.
    MeshGradient mesh;
    FreeformGradient freeform;
    bool isGradient() const { return kind == Linear || kind == Radial; }
    bool isPattern() const { return kind == Pattern; }
    bool isMesh() const { return kind == Mesh; }
    bool isFreeform() const { return kind == Freeform; }
    bool isGradientPaint() const { return isGradient() || isMesh() || isFreeform(); }
    bool sameGradient(const Paint &o) const {
        if (isFreeform() || o.isFreeform()) return kind==o.kind && freeform==o.freeform && objectBounds==o.objectBounds && gradientTransform==o.gradientTransform;
        if (kind == Mesh || o.kind == Mesh) return kind == o.kind && mesh == o.mesh && gradientTransform == o.gradientTransform;
        return kind == o.kind && stops == o.stops && interpolation == o.interpolation && g1 == o.g1 && g2 == o.g2 && radius == o.radius && objectBounds == o.objectBounds && gradientTransform == o.gradientTransform && spread == o.spread;
    }
    bool operator==(const Paint &o) const { return pdfSource == o.pdfSource && kind == o.kind && color == o.color && opacity == o.opacity && ref == o.ref && global == o.global && inkTint == o.inkTint && overprint == o.overprint && overprintMode == o.overprintMode && inkColor() == o.inkColor() && (!isGradientPaint() || sameGradient(o)) && (!isPattern() || patternTransform == o.patternTransform); }
    bool operator!=(const Paint &o) const { return !(*this == o); }
    static Paint solid(const QColor &c) { Paint p; p.kind = Color; p.color = c; return p; }
    static Paint none() { return Paint(); }
    static Paint linear(const QColor &a, const QColor &b);
    QString toSvg() const;
    static Paint fromSvg(const QString &s);
    // Rendering: the brush in the painted object's local space (bbox = the
    // fill geometry's bounds, used for objectBounds gradients).
    QBrush brush(const QRectF &bbox) const;
    QColor representative() const;    // solid colour for swatches: the colour, or the first stop
    // Gradient geometry between unit box and local space.
    QPointF toLocal(const QPointF &g, const QRectF &bbox) const;
    QPointF fromLocal(const QPointF &local, const QRectF &bbox) const;
};

struct StrokeStyle {
    Paint paint;
    qreal width = 1.0;
    Qt::PenCapStyle cap = Qt::FlatCap;
    Qt::PenJoinStyle join = Qt::MiterJoin;
    qreal miter = 4.0;
    QList<qreal> dash;        // in user units, empty = solid
    qreal dashOffset = 0;
    // Width profile: points (t along the path 0..1, width as a
    // factor of `width`), set with the Width tool. Empty = uniform.
    QList<QPointF> profile;
    bool variable() const { return !profile.isEmpty(); }
    qreal factorAt(qreal t) const;
    // Arrowheads: a marker preset at each end of every open
    // sub-path, drawn in the stroke's paint and scaled by its width. Empty =
    // none. Saved as SVG markers with omavector:marker-* beside them.
    QString markerStart, markerEnd;
    qreal markerScale = 1;
    bool hasMarkers() const { return !markerStart.isEmpty() || !markerEnd.isEmpty(); }
    bool operator==(const StrokeStyle &o) const {
        return paint == o.paint && width == o.width && cap == o.cap && join == o.join && miter == o.miter && dash == o.dash && dashOffset == o.dashOffset && profile == o.profile
            && markerStart == o.markerStart && markerEnd == o.markerEnd && markerScale == o.markerScale;
    }
    bool operator!=(const StrokeStyle &o) const { return !(*this == o); }
};

// A live effect. Path effects rewrite the outline before it is
// painted, raster effects work on the painted pixels, `transform` draws
// copies. Everything is parameters: nothing touches the source geometry
// until the appearance is expanded. The catalogue lives in core/effects.h.
struct Effect {
    QString type;             // blur | drop-shadow | inner-shadow | outer-glow | inner-glow | feather | recolor | offset | round-corners | transform
    bool enabled = true;
    QMap<QString, qreal> params;
    QColor color = QColor(0, 0, 0, 191);   // shadows and glows; alpha is the effect opacity
    qreal param(const QString &key, qreal fallback = 0) const { return params.value(key, fallback); }
    bool operator==(const Effect &o) const { return type == o.type && enabled == o.enabled && params == o.params && color == o.color; }
    bool operator!=(const Effect &o) const { return !(*this == o); }
};

// One extra fill or stroke above the base pair. The list that
// holds these is paint order, bottom first; each item carries its own
// paint (with opacity), stroke settings and blend mode.
struct AppearanceItem {
    enum Kind { Fill, Stroke };
    Kind kind = Fill;
    bool enabled = true;
    Paint paint;              // Fill
    StrokeStyle stroke;       // Stroke: its paint lives inside
    QString blend;            // CSS mix-blend-mode keyword, empty = normal
    QList<Effect> effects;    // this item's own effects (path and raster; never copies)
    const Paint &activePaint() const { return kind == Fill ? paint : stroke.paint; }
    Paint &activePaint() { return kind == Fill ? paint : stroke.paint; }
    bool operator==(const AppearanceItem &o) const { return kind == o.kind && enabled == o.enabled && paint == o.paint && stroke == o.stroke && blend == o.blend && effects == o.effects; }
    bool operator!=(const AppearanceItem &o) const { return !(*this == o); }
};


struct Style {
    Paint fill = Paint::solid(Qt::black);
    Qt::FillRule fillRule = Qt::WindingFill;
    StrokeStyle stroke;
    qreal opacity = 1.0;
    QString blend;            // CSS mix-blend-mode keyword, empty = normal
    // The appearance stack. The base fill and stroke above are
    // what plain SVG sees; `strokeBelow` is SVG paint-order (the base stroke
    // under the base fill); `extras` paint above the base pair, bottom
    // first; `effects` apply in order to the whole object.
    bool strokeBelow = false;
    QList<AppearanceItem> extras;
    QList<Effect> effects;
    // Effects that belong to one row of the stack rather than the object:
    // the base fill's, the base stroke's, and each extra's own list. A
    // target names a row: "fill" | "stroke" | "extra:N".
    QList<Effect> fillEffects, strokeEffects;
    const QList<Effect> *itemEffects(const QString &target) const {
        if (target == QLatin1String("fill")) return &fillEffects;
        if (target == QLatin1String("stroke")) return &strokeEffects;
        if (target.startsWith(QLatin1String("extra:"))) { bool ok = false; const int i = target.mid(6).toInt(&ok); if (ok && i >= 0 && i < extras.size()) return &extras[i].effects; }
        return nullptr;
    }
    QList<Effect> *itemEffects(const QString &target) { return const_cast<QList<Effect> *>(static_cast<const Style *>(this)->itemEffects(target)); }
    bool hasItemEffects() const { if (!fillEffects.isEmpty() || !strokeEffects.isEmpty()) return true; for (const AppearanceItem &it : extras) if (!it.effects.isEmpty()) return true; return false; }
    bool hasStack() const { return !extras.isEmpty() || !effects.isEmpty() || hasItemEffects(); }
    bool hasEffects() const { for (const Effect &e : effects) if (e.enabled) return true; return false; }
    // The widest stroke that paints, base or extra (0 when none).
    qreal maxStrokeWidth() const {
        qreal w = stroke.paint.kind != Paint::None ? stroke.width : 0;
        for (const AppearanceItem &it : extras) if (it.enabled && it.kind == AppearanceItem::Stroke && it.stroke.paint.kind != Paint::None) w = std::max(w, it.stroke.width);
        return w;
    }
    bool operator==(const Style &o) const {
        return fill == o.fill && fillRule == o.fillRule && stroke == o.stroke && opacity == o.opacity && blend == o.blend
            && strokeBelow == o.strokeBelow && extras == o.extras && effects == o.effects && fillEffects == o.fillEffects && strokeEffects == o.strokeEffects;
    }
    bool operator!=(const Style &o) const { return !(*this == o); }
};

// A run of characters formatted differently from the story's base.
// `props` may carry family, size, weight,
// italic, fill, tracking, baselineShift, decoration; anything absent
// falls back to the TextData it lives in. Runs never overlap.
struct TextRun {
    int start = 0, length = 0;
    QVariantMap props;
    bool operator==(const TextRun &o) const { return start == o.start && length == o.length && props == o.props; }
};

// The text story: Unicode text plus everything that shapes
// and lays it out. Point text hangs off `pos`, area text wraps into `box`,
// text on a path follows the node named by `pathRef`. Shaping happens at
// layout time (core/textlayout.h), never when the story is edited.
struct TabStop {
    qreal pos = 0;                             // px from the line's left edge
    QString align = QStringLiteral("left");    // left | center | right | decimal
    QString leader;                            // characters repeated across the gap before the stop ("" = none)
    bool operator==(const TabStop &o) const { return pos == o.pos && align == o.align && leader == o.leader; }
    bool operator!=(const TabStop &o) const { return !(*this == o); }
    QString toString() const;
    static TabStop fromString(const QString &s);
};

struct TextData {
    enum Kind { Point, Area, OnPath };
    QString text;             // '\n' separates paragraphs; U+2028 is a soft line break
    QString family = QStringLiteral("Inter");
    EmbeddedFont::Map embeddedFonts;
    qreal size = 24;
    int weight = 400;
    bool italic = false;
    QString anchor = QStringLiteral("start");   // point text: start | middle | end
    QPointF pos;              // baseline origin (point text; also the fallback origin)
    QMap<QString, QList<qreal>> svgPositions; // SVG character x/y/dx/dy/rotate lists
    qreal letterSpacing = 0;  // tracking, px
    Kind kind = Point;
    QRectF box;               // Area: the frame, local coordinates
    QString pathRef;          // OnPath: id of the path node the text follows
    qreal startOffset = 0;    // OnPath: where the text starts, 0..1 of the path length
    // OnPath: advances are measured along a line this far above the baseline,
    // so letters close up on the outside of a curve and open on the inside
    // (Illustrator's type-on-a-path Spacing). Straight stretches are unchanged.
    qreal pathSpacing = 0;
    qreal lineHeight = 0;     // leading, px; 0 = auto (1.2 x size)
    // Absence preserves the legacy lineHeight mode. An explicit mode keeps
    // the inactive manual value when automatic leading is selected.
    std::optional<bool> autoLeading;
    qreal autoLeadingPercent = 120;
    int leadingType = 1;
    // Area frame baseline: -1 = normal font ascent; Illustrator modes
    // 0=fixed, 1=ascender glyph, 2=cap height, 3=leading, 4=x height, 5=em.
    int firstBaselineMode = -1;
    qreal firstBaselineMin = 0;
    qreal wordSpacing = 0;
    qreal baselineShift = 0;  // px, positive lifts
    qreal scaleX = 100, scaleY = 100;   // legacy whole-layout scale, percent
    // Character shape/advance scale, independent of layout and node transforms.
    // Runs and terminalProps override each axis with the same-named percent key.
    qreal characterScaleX = 100, characterScaleY = 100;
    // Rendering choice, independent of character formatting. Once a story
    // uses reference-em metrics, removing its scale overrides keeps them.
    int pointLayoutVersion = 0; // 0 legacy, 1 reference-em point layout
    QString align = QStringLiteral("left");   // Area paragraphs: left | center | right | justify
    QString decoration;       // "" | underline | line-through | "underline line-through"
    QString transformCase;    // "" | uppercase | lowercase | capitalize
    QString language;         // BCP 47; selects the area-text hyphenation dictionary
    QMap<QString, int> features;      // OpenType features: tag → value ("liga" → 1, "ss01" → 1)
    QMap<QString, qreal> axes;        // variable-font axes: tag → value ("wght" → 700)
    // Paragraph (area text): indents from the frame's edges, the first
    // line's extra indent, space around paragraphs, soft hyphenation.
    qreal indentLeft = 0, indentRight = 0, indentFirst = 0;
    qreal spaceBefore = 0, spaceAfter = 0;
    bool hyphenate = false;
    // Tab stops: where a '\t' sends the next
    // stretch of text, relative to the line's left; empty = a stop every
    // four ems. Saved as omavector:tabs.
    QList<TabStop> tabs;
    // Overrides keyed by the first UTF-16 character of a paragraph. Missing
    // = story defaults; an explicitly empty list = the four-em default grid.
    QMap<int, QList<TabStop>> paragraphTabs;
    QMap<int, TextParagraphOverride> paragraphStyles;
    // Named association and authored local-property presence remain separate
    // from legacy paragraph overrides. Soft segments may retain distinct
    // native references; a trailing empty paragraph includes the final marker.
    QMap<int, ParagraphStyles::Binding> paragraphStyleBindings;
    CharacterStyles::Bindings characterStyleBindings;
    // Derived document context, never serialized. Shared value containers keep
    // detached edits and undo independent of Document lifetime and pointers.
    CharacterStyles::Resolver characterStyleResolver;
    QString characterStyleDefinitions;
    QString characterStyleColorProfile = QStringLiteral("sRGB");
    bool hasNamedCharacterStyles() const { return !characterStyleBindings.isEmpty(); }
    bool applyCharacterProperties(int start, int length, const CharacterStyles::Properties &, QString *error = nullptr);
    bool clearCharacterProperties(int start, int length, QString *error = nullptr);
    bool detachCharacterStyles(int start, int length, QString *error = nullptr);
    // The native virtual final paragraph character is not in text/runs.
    // Absence inherits the last real character; a present map (even empty)
    // contains overrides over the story's base character style.
    std::optional<QVariantMap> terminalProps;
    QList<int> paragraphStarts() const;
    int paragraphStart(int index) const;
    QList<int> segmentStarts() const;
    int segmentStart(int index) const;
    QList<TabStop> tabsAt(int index) const;
    TextParagraphStyle paragraphStyleAt(int index) const;
    QVariantMap terminalCharacterProps() const;
    bool autoLeadingAt(int index) const;
    qreal storedLeadingAt(int index) const;
    qreal effectiveLeadingAt(int index) const;
    QPointF characterScaleAt(int index) const; // UTF-16 index; text.size() is the terminal style
    bool hasCharacterScaleFormatting() const;
    bool usesReferencePointLayout() const;
    static bool validCharacterScale(const QVariant &value); // numeric, finite, (0, 10000] percent
    static bool validCharacterScaleProperties(const QVariantMap &props, bool allowRemoval = false);
    bool hasValidCharacterScales() const;
    // Ranges are UTF-16 and half-open. A zero-length paragraph range means
    // the caret's hard paragraph. Invalid input leaves the story unchanged.
    bool applyParagraphStyle(int start, int length, const TextParagraphOverride &style);
    bool clearParagraphStyles(int start, int length);
    bool detachParagraphStyles(int start, int length); // keep appearance; remove named association
    bool editText(int start, int removed, const QString &inserted,
                  const std::optional<QVariantMap> &insertionProps = std::nullopt,
                  const std::optional<CharacterStyles::Properties> &insertionCharacterProperties = std::nullopt,
                  const std::optional<CharacterStyles::Insertion> &insertionAssociation = std::nullopt);
    // Each edit has start/removed/inserted and optional props; indices refer
    // to the result of the preceding edit. The entire batch is atomic.
    bool applyTextEdits(const QVariantList &edits);
    void replaceText(const QString &next); // keep runs and paragraph overrides with edited text
    bool vertical = false;            // stacked top to bottom, columns right to left (point text, and area text in its frame)
    bool ignoreTextWrap = false;      // Area text: ignore nearby objects with textWrap enabled
    int columns = 1;                  // Area text: number of columns (1..12)
    qreal columnGutter = 16.0;        // Area text: horizontal gap between columns, px
    bool autoSize = false;            // Area text: grow height vertically instead of overflowing
    QString direction;                // "" = from the text | ltr | rtl: the base writing direction of every paragraph
    // Threaded frames: the story lives in the head; each continuation
    // frame names the frame before it and shows what did not fit there.
    QString linkNext, linkPrev;
    QList<TextRun> runs;              // mixed formatting, in story order
    QFont font() const;       // family/size/weight/italic + spacing + features + axes
    // The base font with a run's overrides on top.
    QFont fontFor(const QVariantMap &props) const;
    QMap<QString, int> featuresFor(const QVariantMap &props) const;
    QVariantMap propsAt(int index) const;                       // the run covering index, or empty
    bool applyRun(int start, int length, const QVariantMap &props);   // merge authored properties over the range
    bool clearRuns(int start, int length);
    void shiftRuns(int at, int removed, int inserted);          // after an edit of the story
    bool hasRuns() const { return !runs.isEmpty(); }
    bool isEmptyGeometry() const { return kind == Area ? box.isEmpty() : false; }
    // Everything above as one string, for "has anything changed" checks.
    QString signature() const;
    bool operator==(const TextData &o) const;
    bool operator!=(const TextData &o) const { return !(*this == o); }
};

// How a symbol rides a path. "scatter" drops copies along it, "art"
// stretches one copy over its whole length, "pattern" repeats the copy end
// to end, each tile bent to the path.
struct BrushSpec {
    QString kind;           // "" = none | scatter | art | pattern
    QString symbol;         // symbol id in Document::symbols
    qreal size = 1;         // scale of the artwork
    qreal spacing = 1;      // scatter: step as a fraction of the artwork width
    qreal rotation = 0;     // scatter: degrees, on top of the path direction (or the page)
    bool along = true;      // scatter: turn with the path
    bool flip = false;      // art/pattern: mirror across the path; scatter: mirror the copy
    // Colourisation from the path's stroke colour: "" = the artwork's own
    // colours, "tints" = black becomes the stroke colour and white stays
    // (greys become tints), "hue" = the stroke's hue and saturation at the
    // artwork's own lightness.
    QString colorize;
    // Scatter-only ranges, sampled deterministically per copy. Fractions
    // are relative to the base size/spacing; scatter uses the art's height.
    qreal sizeVariation = 0, spacingVariation = 0, scatter = 0, rotationVariation = 0;
    quint32 seed = 1;
    void normalize();
    bool isValid() const { return !kind.isEmpty() && (kind == QLatin1String("bristle") || !symbol.isEmpty()); }
    QString toString() const;
    static BrushSpec fromString(const QString &s);
    bool operator==(const BrushSpec &o) const { return kind == o.kind && symbol == o.symbol && size == o.size && spacing == o.spacing && rotation == o.rotation && along == o.along && flip == o.flip && colorize == o.colorize && sizeVariation == o.sizeVariation && spacingVariation == o.spacingVariation && scatter == o.scatter && rotationVariation == o.rotationVariation && seed == o.seed; }
    bool operator!=(const BrushSpec &o) const { return !(*this == o); }
};

// Live Repeat object (Mirror, Radial, Grid). Saved as omavector:repeat on <g>.
struct RepeatSpec {
    QString kind;                 // "" = none, "mirror", "radial", "grid"
    bool hasAxis = false;
    qreal axisX = 0, axisY = 0;   // Mirror axis point or Radial center in group local space
    qreal axisAngle = 90.0;       // Mirror axis angle in degrees (90 = vertical)
    bool clipHalf = true;         // Mirror: clip source to its side of the mirror axis
    int instances = 8;            // Radial: number of copies
    qreal radius = 80.0;          // Radial: distance from center
    qreal startAngle = 0.0;       // Radial: start angle in degrees
    qreal endAngle = 360.0;       // Radial: end angle in degrees
    bool rotateInstances = true;  // Radial: rotate copies around center
    int rows = 3, cols = 3;       // Grid: row & column count
    qreal spacingX = 20.0;        // Grid: horizontal gap
    qreal spacingY = 20.0;        // Grid: vertical gap
    QString gridType;             // "" / "grid", "brick-row", "brick-col"
    QString flipRow;              // "", "h", "v"
    QString flipCol;              // "", "h", "v"
    bool isValid() const { return !kind.isEmpty(); }
    bool operator==(const RepeatSpec &o) const {
        return kind == o.kind && hasAxis == o.hasAxis && axisX == o.axisX && axisY == o.axisY
            && axisAngle == o.axisAngle && clipHalf == o.clipHalf
            && instances == o.instances && radius == o.radius && startAngle == o.startAngle && endAngle == o.endAngle
            && rotateInstances == o.rotateInstances && rows == o.rows && cols == o.cols
            && spacingX == o.spacingX && spacingY == o.spacingY
            && gridType == o.gridType && flipRow == o.flipRow && flipCol == o.flipCol;
    }
    bool operator!=(const RepeatSpec &o) const { return !(*this == o); }
};

// Live editable Path Blend group. Children are the key vector shapes;
// intermediate steps are generated live along a straight or custom spine.
struct BlendSpec {
    bool active = false;
    int steps = 8;
    QString spacing;              // "" / "steps", "distance", "smooth"
    qreal distance = 12.0;
    QString orientation;          // "" / "page", "path"
    bool reverseStack = false;
    bool reverseSpine = false;
    PathData spine;               // optional custom spine in group local coordinates
    bool operator==(const BlendSpec &o) const {
        return active == o.active && steps == o.steps && spacing == o.spacing && distance == o.distance
            && orientation == o.orientation && reverseStack == o.reverseStack && reverseSpine == o.reverseSpine
            && spine.toSvg(6) == o.spine.toSvg(6);
    }
    bool operator!=(const BlendSpec &o) const { return !(*this == o); }
};

struct IntertwineZone {
    QRectF region;
    QString frontChildId;
    bool operator==(const IntertwineZone &o) const { return region == o.region && frontChildId == o.frontChildId; }
    bool operator!=(const IntertwineZone &o) const { return !(*this == o); }
};

struct IntertwineSpec {
    bool active = false;
    QList<IntertwineZone> zones;
    bool operator==(const IntertwineSpec &o) const { return active == o.active && zones == o.zones; }
    bool operator!=(const IntertwineSpec &o) const { return !(*this == o); }
};

struct NodeProps {
    QString id;
    NodeType type = NodeType::Group;
    QString name;
    bool visible = true;
    bool locked = false;
    QTransform transform;
    Style style;
    QRectF rect;              // Rect, Ellipse (bounding box), Image
    qreal rx = 0, ry = 0;     // Rect corner radii
    // Rect: per-corner live radii [TL, TR, BR, BL] and corner style ("", "round", "inverted", "chamfer").
    std::array<qreal, 4> cornerRadii = {0, 0, 0, 0};
    QString cornerStyle;
    bool hasCustomCorners() const {
        if (type != NodeType::Rect) return false;
        if (cornerRadii[0] > 1e-6 || cornerRadii[1] > 1e-6 || cornerRadii[2] > 1e-6 || cornerRadii[3] > 1e-6) return true;
        return (rx > 1e-6 || ry > 1e-6) && !cornerStyle.isEmpty() && cornerStyle != QLatin1String("round");
    }
    // Ellipse: an arc of it, from arcStart to arcEnd in degrees
    // (0 = 3 o'clock, anticlockwise on screen), a full ellipse when they
    // are equal. arcKind: "slice" (pie, through the centre; the default
    // when empty), "chord" (closed straight across) or "arc" (open).
    // Saved as a <path> with omavector:cx/cy/rx/ry/arc-start/arc-end/arc-kind.
    qreal arcStart = 0, arcEnd = 0;
    QString arcKind;
    bool isArc() const { return type == NodeType::Ellipse && std::fmod(std::abs(arcEnd - arcStart), 360.0) > 1e-9; }
    QPointF p1, p2;           // Line
    PathData path;            // Path
    TextData text;            // Text
    QString href;             // Image; Use: the raw href when it is not a symbol (an in-tree clone)
    // Image: SVG preserveAspectRatio — "none" stretches, "<align> meet"
    // fits inside the box, "<align> slice" fills and crops; empty = the
    // SVG default (xMidYMid meet).
    QString aspect;
    QString symbolRef;        // Use: bare id of a SymbolDef in Document::symbols; x/y/width/height ride in `rect`
    // Use: an instance tint — the content's
    // colours take this hue and saturation at their own lightness, mixed in
    // by `tintAmount` (0 = none). Saved as omavector:tint / tint-amount.
    QColor tint;
    qreal tintAmount = 0;
    // Use: per-part overrides: a part of the symbol's content,
    // by its id, paints with this fill and/or stroke for this instance
    // only. Saved as omavector:overrides on the <use>.
    struct PartOverride {
        std::optional<Paint> fill, stroke;
        bool empty() const { return !fill && !stroke; }
        bool operator==(const PartOverride &o) const { return fill == o.fill && stroke == o.stroke; }
        bool operator!=(const PartOverride &o) const { return !(*this == o); }
    };
    QMap<QString, PartOverride> overrides;
    // Group: a live Boolean: "unite", "minusFront",
    // "intersect" or "exclude" of the children, painted with the group's
    // own style while the children stay editable. Saved as
    // omavector:compound on the <g>.
    QString compound;
    // Group: non-negative gap enables live faces. Children are either an
    // editable numbered boundary or a fill assignment with a topology key.
    qreal livePaintGap = -1;
    int livePaintSource = 0;
    QString livePaintFace;
    int livePaintOrder = 0;
    // A brush: a symbol painted
    // along this path in place of its stroke. Saved as omavector:brush.
    BrushSpec brush;
    RepeatSpec repeat;        // Group: live Mirror / Radial / Grid repeat
    BlendSpec blendSpec;      // Group: live editable path blend
    IntertwineSpec intertwine;// Group: live Intertwine weave zones
    bool textWrap = false;    // Text Wrap: area text flows around this object's outline
    qreal textWrapOffset = 6.0;
    bool isGuide = false;     // Path-Guide: renders as non-printing cyan guide wireframe and participates in guide snapping
    QString variableBinding;  // Data-Driven Variables: column name bound to this node (text / image href / visibility)
    QString clipRef;          // bare id of a ClipDef in Document::clips (clip-path), empty = none
    QString maskRef;          // bare id of a ClipDef in Document::clips (mask), empty = none
    QString tagName;          // Unknown: the element's qualified name
    QMap<QString, QString> extraAttrs;   // attributes the editor does not model — preserved
    QString innerXml;         // Unknown: verbatim children
    bool equals(const NodeProps &o, bool ignoreTransform = false) const;
    bool operator==(const NodeProps &o) const { return equals(o); }
    bool operator!=(const NodeProps &o) const { return !(*this == o); }
};

class Node : public NodeProps {
public:
    Node() = default;
    explicit Node(NodeType t) { type = t; }
    ~Node();
    Node(const Node &) = delete;
    Node &operator=(const Node &) = delete;

    Node *parent = nullptr;
    std::vector<std::unique_ptr<Node>> children;
    // Set on the top node of a tree (the document root, or a def's content
    // group) so a <use> anywhere below can resolve its symbol.
    const Document *owner = nullptr;
    // True only on Document::m_root and Document::m_isolation while owned by a
    // live Document; definition trees and detached undo snapshots stay false.
    bool isDocumentRoot = false;
    // A detached brush stamp freezes a text path in the text's local space
    // before placement. Expansion outlines it; this transient value is not SVG data.
    std::optional<QPainterPath> detachedTextPath;
    mutable std::shared_ptr<LivePaintCache> livePaintCache;
    mutable std::shared_ptr<LiveBlendCache> liveBlendCache;
    bool isLivePaint() const { return type == NodeType::Group && livePaintGap >= 0; }
    bool isLivePaintFace() const { return !livePaintFace.isEmpty() && parent && parent->isLivePaint(); }
    bool isRepeat() const { return type == NodeType::Group && repeat.isValid(); }
    bool isLiveBlend() const { return type == NodeType::Group && blendSpec.active; }
    bool isIntertwine() const { return type == NodeType::Group && intertwine.active; }
    const Document *document() const { const Node *t = this; while (t->parent) t = t->parent; return t->owner; }

    NodeProps props() const { return static_cast<const NodeProps &>(*this); }
    void setProps(const NodeProps &p) { const bool wrapOn = p.textWrap && !textWrap; const bool idChanged = p.id != id; static_cast<NodeProps &>(*this) = p; if (wrapOn) noteTextWrap(); if (idChanged) noteStructureChanged(); }
    void noteTextWrap() const;   // tells the owning document its wrap objects may have changed
    void noteStructureChanged() const; // invalidates the owning document's node ID index

    bool isContainer() const { return type == NodeType::Layer || type == NodeType::Group; }
    bool isShape() const { return !isContainer() && type != NodeType::Unknown; }
    bool isUse() const { return type == NodeType::Use; }
    bool isCompound() const { return type == NodeType::Group && !compound.isEmpty(); }
    // Shapes whose own fill and stroke mean something (a <use> only inherits;
    // a compound shape paints its Boolean result with its own style).
    bool hasOwnStyle() const { return (isShape() && type != NodeType::Use) || isCompound(); }
    // The Boolean of the children in this group's space (compound shapes).
    QPainterPath compoundPath() const;
    int indexInParent() const;
    int depth() const;
    Node *child(int i) const { return i >= 0 && i < int(children.size()) ? children[i].get() : nullptr; }
    int childCount() const { return int(children.size()); }
    Node *appendChild(std::unique_ptr<Node> n);
    Node *insertChild(int index, std::unique_ptr<Node> n);
    std::unique_ptr<Node> takeChild(int index);
    std::unique_ptr<Node> clone() const;   // deep, same ids
    // Ordered lookup with one tree walk for a large selection. Missing IDs are
    // omitted; duplicates and first-match depth-first semantics match find().
    std::vector<Node *> findMany(const QStringList &ids);
    std::vector<const Node *> findMany(const QStringList &ids) const;
    Node *find(const QString &id);
    const Node *find(const QString &id) const { return const_cast<Node *>(this)->find(id); }
    void collect(std::vector<Node *> &out);   // preorder, self excluded
    bool isAncestorOf(const Node *n) const;

    // Geometry in the node's own coordinates, before `transform`. This is
    // the SOURCE geometry; paintPath() is what actually gets painted once
    // the live path effects (offset, round corners) have had their say.
    // Validated native clipping group: one editable boundary paints in two phases.
    const Node *paintedClipMask() const;
    static Style clipPaintPhase(const Style &style, bool stroke);
    QPainterPath localPath() const;
    QPainterPath paintPath(QList<bool> *closedContours = nullptr, QStringList *contourNames = nullptr) const;
    // Text: the laid-out story (core/textlayout.h) and, for text on a path,
    // the path geometry it follows in this node's local space.
    struct TextLayoutResult textLayout() const;
    QPainterPath textPathGeometry() const;
    QRectF localBounds() const { return localPath().controlPointRect(); }
    QTransform worldTransform() const;      // local → document
    QPainterPath worldPath() const;         // painted outline (path effects applied), document space
    QRectF worldBounds() const;             // geometric, document space
    bool effectivelyVisible() const;
    bool effectivelyLocked() const;
    QString displayName() const;
};

// Scoped guard for nested <use> resolution; geometry and rendering share
// the one counter. `ok` is false once the nesting can only be a cycle, or
// once one outermost resolution has expanded too many uses in total.
struct UseDepthGuard {
    bool ok;
    UseDepthGuard();
    ~UseDepthGuard();
};

// A <clipPath> or <mask> definition. The content is a Group
// node owning the clip/mask children. The map holding these is snapshotted
// whole for undo, so a def is NEVER mutated in place — an edit replaces the
// entry with a fresh deepCopy(), which is why sharing `content` is safe.
struct ClipDef {
    bool isMask = false;
    bool alphaMask = false;               // SVG mask-type: alpha
    bool pdfLuminosity = false;           // PDF device luminosity coefficients
    qreal luminosityBackdrop = 0;         // PDF /BC outside the mask group's shape
    QList<qreal> maskTransfer;            // bounded, uniformly sampled PDF /TR
    bool objectBounds = false;            // clipPathUnits/maskContentUnits = objectBoundingBox
    // Masks only: the region the mask applies within (x/y/width/height),
    // in the unit box when regionObjectBounds (SVG default -10 %..120 %) or
    // in user space; outside it nothing shows.
    bool hasRegion = false;
    bool regionObjectBounds = true;       // maskUnits
    QRectF region = QRectF(-0.1, -0.1, 1.2, 1.2);
    QRectF regionRect(const QRectF &bbox) const { return regionObjectBounds ? QRectF(bbox.x() + region.x() * bbox.width(), bbox.y() + region.y() * bbox.height(), region.width() * bbox.width(), region.height() * bbox.height()) : region; }
    std::shared_ptr<Node> content;        // Group owning the children; never null once built
    QMap<QString, QString> extraAttrs;    // attributes of the element itself, preserved
    ClipDef deepCopy() const;
    // The clip region in content space: the union of the children's fill
    // areas (SVG ignores their paint and stroke).
    QPainterPath unitedPath() const;
};

// A <pattern> definition. Like ClipDef, the map holding these
// is snapshotted whole, so a def is never mutated in place.
struct PatternDef {
    std::shared_ptr<Node> content;        // Group owning the tile's children
    QRectF tile = QRectF(0, 0, 1, 1);     // x/y/width/height in the units below
    bool objectBounds = true;             // patternUnits, SVG default objectBoundingBox
    bool contentObjectBounds = false;     // patternContentUnits, SVG default userSpaceOnUse
    QTransform patternTransform;
    QRectF viewBox;                       // null = none
    QString tileType;                     // ""/"grid" | "brick-row" | "brick-col" | "hex-row" | "hex-col"
    qreal brickOffset = 0.5;              // fractional brick offset (0.25, 1/3, 0.5, 2/3, 0.75)
    QMap<QString, QString> extraAttrs;
    // Unique per def instance, so the renderer's tile cache cannot serve a
    // tile from a different document that happened to use the same id.
    quint64 revision = nextRevision();
    static quint64 nextRevision();
    PatternDef deepCopy() const;
    // The tile in the painted object's local space.
    QRectF tileRect(const QRectF &bbox) const;
    // Content space → local space, for the given tile.
    QTransform contentTransform(const QRectF &bbox) const;
};

// A <symbol> definition. The content Group owns the children;
// like the other defs the map is snapshotted whole for undo, so a def is
// never mutated in place — an edit replaces the entry with a deepCopy().
// The symbol's display name is the content group's `name` (<title>).
struct SymbolDef {
    std::shared_ptr<Node> content;        // Group owning the children; never null once built
    QRectF viewBox;                       // null = none; with a <use> width/height it scales the content
    QMap<QString, QString> extraAttrs;    // attributes of the element itself, preserved
    quint64 revision = PatternDef::nextRevision();
    SymbolDef deepCopy() const;
    QString name() const { return content ? content->name : QString(); }
    // The content's own bounds in symbol space (children's transforms applied).
    QRectF bounds() const;
};

QString nodeTypeName(NodeType t);
QString svgTagFor(NodeType t);
