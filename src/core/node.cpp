#include "node.h"
#include "characterbridge.h"
#include "liveobjects.h"
#include "livepaint.h"
#include "effects.h"
#include "document.h"
#include "textlayout.h"
#include "geometry.h"
#include <QGradient>
#include <QHash>
#include <QJsonArray>
#include <QPainterPathStroker>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QRawFont>
#include <QRegularExpression>

Paint Paint::linear(const QColor &a, const QColor &b) {
    Paint p; p.kind = Linear;
    p.stops = {{0, a}, {1, b}};
    p.g1 = QPointF(0, 0.5); p.g2 = QPointF(1, 0.5);
    return p;
}

QColor Paint::representative() const {
    if (kind == Color) return inkColor();
    if (isGradient() && !stops.isEmpty()) { QColor c = stops.first().color; c.setAlpha(255); return c; }
    if (isMesh()) return mesh.average();
    if (isFreeform() && freeform.isValid()) return freeform.points.first().color;
    return QColor(0x80, 0x80, 0x80);
}

QList<GradientStop> Paint::sampledStops() const {
    if (!isGradient() || stops.size() < 2 || interpolation.isEmpty()) return stops;
    auto ordered = stops;
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto &a, const auto &b) { return a.offset < b.offset; });
    const bool linear = interpolation == QLatin1String("linearRGB");
    const auto decode = [linear](qreal v) { return !linear ? v : v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
    const auto encode = [linear](qreal v) { return !linear ? v : v <= .0031308 ? v * 12.92 : 1.055 * std::pow(v, 1 / 2.4) - .055; };
    QList<GradientStop> result;
    const int samples = std::clamp(4096 / int(ordered.size()), 1, 256);
    for (int i = 0; i + 1 < ordered.size(); ++i) {
        const auto &a = ordered[i], &b = ordered[i + 1];
        const int count = b.offset > a.offset ? samples : 1;
        for (int j = 0; j < count; ++j) {
            const qreal t = qreal(j) / count, alpha = a.color.alphaF() * (1 - t) + b.color.alphaF() * t;
            const auto channel = [&](qreal x, qreal y) {
                return std::clamp(alpha > 0 ? encode((decode(x) * a.color.alphaF() * (1 - t) + decode(y) * b.color.alphaF() * t) / alpha) : qreal(0), qreal(0), qreal(1));
            };
            result.append({a.offset + (b.offset - a.offset) * t, QColor::fromRgbF(channel(a.color.redF(), b.color.redF()), channel(a.color.greenF(), b.color.greenF()), channel(a.color.blueF(), b.color.blueF()), alpha)});
        }
    }
    result.append(ordered.last());
    return result;
}

QPointF Paint::toLocal(const QPointF &g, const QRectF &bbox) const {
    const QPointF t = gradientTransform.map(g);
    if (!objectBounds) return t;
    return QPointF(bbox.x() + t.x() * bbox.width(), bbox.y() + t.y() * bbox.height());
}

QPointF Paint::fromLocal(const QPointF &local, const QRectF &bbox) const {
    QPointF u = local;
    if (objectBounds) u = QPointF(bbox.width() > 1e-9 ? (local.x() - bbox.x()) / bbox.width() : 0, bbox.height() > 1e-9 ? (local.y() - bbox.y()) / bbox.height() : 0);
    return gradientTransform.inverted().map(u);
}

QBrush Paint::brush(const QRectF &bbox) const {
    if (kind == Color) { QColor c = inkColor(); c.setAlphaF(opacity); return QBrush(c); }
    // Patterns are painted by the renderer, which knows the device scale;
    // anything else unresolved shows as the grey "not drawn" wash.
    if (!isGradient() || stops.isEmpty()) { QColor g(0x80, 0x80, 0x80); g.setAlphaF(kind == Reference || kind == Pattern || kind == Mesh ? 0.5 : opacity); return QBrush(g); }
    std::unique_ptr<QGradient> grad;
    // A bounding box with no height (a straight horizontal line) or no width
    // cannot scale the unit square: stretched to a sliver, the ramp runs across
    // the line and every pixel of the stroke pads flat. Project the gradient
    // onto the dimension the line has, so it varies along the line. The result
    // is an ordinary user-space gradient, which every renderer and PDF writer
    // places without a near-singular matrix.
    if (objectBounds) {
        const bool flatY = bbox.height() < 1e-6 && bbox.width() >= 1e-6, flatX = bbox.width() < 1e-6 && bbox.height() >= 1e-6;
        if (flatY || flatX) {
            const QTransform &t = gradientTransform;
            const qreal size = flatY ? bbox.width() : bbox.height(), origin = flatY ? bbox.x() : bbox.y();
            const qreal across = flatY ? bbox.center().y() : bbox.center().x();
            auto place = [&](const QPointF &unit) {
                const QPointF u = t.map(unit); const qreal along = origin + (flatY ? u.x() : u.y()) * size;
                return flatY ? QPointF(along, across) : QPointF(across, along);
            };
            const QPointF a = place(g1), b = place(g2);
            // Half the extent of the transformed unit circle along the line.
            const qreal reach = radius * size * (flatY ? std::hypot(t.m11(), t.m21()) : std::hypot(t.m12(), t.m22()));
            if (kind == Linear && QLineF(a, b).length() > 1e-9) grad = std::make_unique<QLinearGradient>(a, b);
            else if (kind == Radial && std::isfinite(reach) && reach > 1e-9) grad = std::make_unique<QRadialGradient>(a, reach, b);
        }
    }
    const bool projected = bool(grad);
    if (!grad && kind == Linear) grad = std::make_unique<QLinearGradient>(g1, g2);
    else if (!grad) grad = std::make_unique<QRadialGradient>(g1, radius, g2);
    for (const GradientStop &s : stops) {
        QColor c = s.color; c.setAlphaF(c.alphaF() * opacity);
        grad->setColorAt(std::clamp<qreal>(s.offset, 0, 1), c);
    }
    grad->setSpread(spread == Reflect ? QGradient::ReflectSpread : spread == Repeat ? QGradient::RepeatSpread : QGradient::PadSpread);
    QBrush b(*grad);
    if (projected) return b;
    QTransform t = gradientTransform;
    if (objectBounds) t = t * QTransform(std::max<qreal>(bbox.width(), 1e-6), 0, 0, std::max<qreal>(bbox.height(), 1e-6), bbox.x(), bbox.y());
    b.setTransform(t);
    return b;
}

QString Paint::toSvg() const {
    switch (kind) {
    case None: return QStringLiteral("none");
    case Reference: return ref;
    case Pattern: return QStringLiteral("url(#%1)").arg(ref);
    case Linear:
    case Radial: return QStringLiteral("url(#%1)").arg(ref.isEmpty() ? QStringLiteral("gradient") : ref);
    case Mesh: return QStringLiteral("url(#%1)").arg(ref.isEmpty() ? QStringLiteral("mesh") : ref);
    case Freeform: return QStringLiteral("url(#%1)").arg(ref.isEmpty() ? QStringLiteral("freeform") : ref);
    case Color: {
        const QColor c = inkColor();
        return QStringLiteral("#%1%2%3").arg(c.red(), 2, 16, QLatin1Char('0')).arg(c.green(), 2, 16, QLatin1Char('0')).arg(c.blue(), 2, 16, QLatin1Char('0')).toUpper();
    }
    }
    return QStringLiteral("none");
}

Paint Paint::fromSvg(const QString &in) {
    const QString s = in.trimmed();
    Paint p;
    if (s.isEmpty() || s == QLatin1String("none")) return p;
    if (s.startsWith(QLatin1String("url("))) { p.kind = Reference; p.ref = s; return p; }
    static const QRegularExpression rgb(QStringLiteral("^rgba?\\(\\s*([\\d.]+%?)\\s*[, ]\\s*([\\d.]+%?)\\s*[, ]\\s*([\\d.]+%?)(?:\\s*[,/]\\s*([\\d.]+%?))?\\s*\\)$"));
    const QRegularExpressionMatch m = rgb.match(s);
    if (m.hasMatch()) {
        auto chan = [](QString v) { return std::clamp(v.endsWith(QLatin1Char('%')) ? v.chopped(1).toDouble()/100 : v.toDouble()/255,0.,1.); };
        p.kind = Color;
        p.color = QColor::fromRgbF(chan(m.captured(1)), chan(m.captured(2)), chan(m.captured(3)));
        if (!m.captured(4).isEmpty()) {
            const QString a = m.captured(4);
            p.opacity = a.endsWith(QLatin1Char('%')) ? a.chopped(1).toDouble() / 100 : a.toDouble();
        }
        return p;
    }
    QColor c(s);
    if (s.startsWith(QLatin1Char('#')) && s.size() == 5) {   // #rgba
        c = QColor(QStringLiteral("#%1%1%2%2%3%3").arg(s[1]).arg(s[2]).arg(s[3]));
        p.opacity = QStringLiteral("%1%1").arg(s[4]).toInt(nullptr, 16) / 255.0;
    } else if (s.startsWith(QLatin1Char('#')) && s.size() == 9) {   // #rrggbbaa
        c = QColor(s.left(7));
        p.opacity = s.mid(7, 2).toInt(nullptr, 16) / 255.0;
    }
    if (c.isValid()) { p.kind = Color; p.color = c; c.setAlpha(255); p.color = c; return p; }
    if (s == QLatin1String("currentColor")) { p.kind = Color; p.color = Qt::black; return p; }
    return Paint();   // unparseable → none, but the raw attribute is kept by the reader
}

namespace {
QFont defaultCustomAxes(QFont font) {
    // Fontconfig may choose any equally weighted named instance for a
    // plain family request. Custom axes have no CSS weight/style mapping: use the font's declared default unless the
    // artwork explicitly selected a variation. Leave standard style axes to Qt.
    const QByteArray table = QRawFont::fromFont(font).fontTable("fvar");
    const auto u16 = [&](qsizetype at) { return at >= 0 && at + 2 <= table.size()
        ? int(uchar(table[at]) << 8 | uchar(table[at + 1])) : 0; };
    const int first = u16(4), count = u16(8), stride = u16(10);
    if (table.size() < 16 || count > 64 || stride < 20 || first + qint64(count) * stride > table.size()) return font;
    for (int i = 0; i < count; ++i) {
        const qsizetype at = first + i * stride;
        const QByteArray name = table.mid(at, 4);
        if (name == "wght" || name == "wdth" || name == "ital" || name == "slnt" || name == "opsz") continue;
        const auto tag = QFont::Tag::fromString(name);
        if (tag && !font.isVariableAxisSet(*tag))
            font.setVariableAxis(*tag, float(qint32(quint32(u16(at + 8)) << 16 | quint32(u16(at + 10)))) / 65536.f);
    }
    return font;
}
QFont variableWeight(QFont font) {
    const auto weight = QFont::Tag::fromString("wght").value();
    if (font.weight() < QFont::DemiBold || !font.isVariableAxisSet(weight)) return font;
    const QRawFont raw = QRawFont::fromFont(font);
    const QByteArray axes = raw.fontTable("fvar");
    const auto u16 = [&](int at) { return at >= 0 && at + 2 <= axes.size() ? (uchar(axes[at]) << 8) | uchar(axes[at + 1]) : 0; };
    const int start = u16(4), count = u16(8), stride = u16(10);
    if (stride < 20 || count > 64) return font;
    bool hasWeight = false;
    for (int i = 0; i < count; ++i) hasWeight |= axes.mid(start + i * stride, 4) == "wght";
    if (!hasWeight) return font;
    // The variation already supplies the weight. Asking Qt for a bold face
    // as well can synthesize another strike in its PDF writer, producing two
    // overlapping editable text objects. Keep the same variable face/axes.
    QFont plain = font; plain.setWeight(QFont::Normal);
    const QRawFont candidate = QRawFont::fromFont(plain);
    return candidate.familyName() == raw.familyName() && candidate.fontTable("fvar") == axes ? plain : font;
}
}

QFont TextData::font() const {
    const auto embedded=embeddedFonts.value(EmbeddedFont::key(family,weight,italic));
    QFont f(embedded?embedded->family():family);
    f.setPixelSize(std::max<qreal>(1, size));
    // Artwork is drawn at any magnification and exported as outlines: the
    // font's design outlines and advances, not ones fitted to a pixel grid by
    // whatever hinting this desktop happens to be set to.
    f.setHintingPreference(QFont::PreferNoHinting);
    f.setWeight(QFont::Weight(std::clamp(weight, 1, 1000)));
    f.setItalic(italic);
    if (letterSpacing != 0) f.setLetterSpacing(QFont::AbsoluteSpacing, letterSpacing);
    if (wordSpacing != 0) f.setWordSpacing(wordSpacing);
    // Qt hands these to HarfBuzz; a font that lacks a feature or axis ignores it.
    for (auto it = features.cbegin(); it != features.cend(); ++it) {
        const QByteArray tag = it.key().toLatin1();
        if (tag.size() == 4) f.setFeature(QFont::Tag::fromString(tag).value_or(QFont::Tag()), quint32(std::max(0, it.value())));
    }
    for (auto it = axes.cbegin(); it != axes.cend(); ++it) {
        const QByteArray tag = it.key().toLatin1();
        if (tag.size() == 4) f.setVariableAxis(QFont::Tag::fromString(tag).value_or(QFont::Tag()), float(it.value()));
    }
    // A variable font needs its weight on the wght axis to actually change
    // weight; a static font ignores the axis, so this is always safe.
    if (!axes.contains(QStringLiteral("wght")) && weight != 400) f.setVariableAxis(QFont::Tag::fromString("wght").value_or(QFont::Tag()), float(weight));
    return variableWeight(defaultCustomAxes(f));
}

QFont TextData::fontFor(const QVariantMap &props) const {
    QFont f = font();
    f.setWeight(QFont::Weight(std::clamp(weight, 1, 1000)));
    if (props.contains(QStringLiteral("family"))) {
        // Inferred defaults belong to the previous face, not to a mixed run.
        for (const auto tag : f.variableAxisTags())
            if (tag != QFont::Tag::fromString("wght").value() && !axes.contains(QString::fromLatin1(tag.toString()))) f.unsetVariableAxis(tag);
        f.setFamily(props.value(QStringLiteral("family")).toString());
    }
    if (props.contains(QStringLiteral("size"))) f.setPixelSize(std::max<qreal>(1, props.value(QStringLiteral("size")).toDouble()));
    if (props.contains(QStringLiteral("weight"))) {
        const int w = std::clamp(props.value(QStringLiteral("weight")).toInt(), 1, 1000);
        f.setWeight(QFont::Weight(w));
        if (!axes.contains(QStringLiteral("wght"))) f.setVariableAxis(QFont::Tag::fromString("wght").value_or(QFont::Tag()), float(w));
    }
    if (props.contains(QStringLiteral("italic"))) f.setItalic(props.value(QStringLiteral("italic")).toBool());
    const QString requested=props.value(QStringLiteral("family"),family).toString();
    const auto embedded=embeddedFonts.value(EmbeddedFont::key(requested,f.weight(),f.italic()));
    f.setFamily(embedded?embedded->family():requested);
    if (props.contains(QStringLiteral("tracking"))) f.setLetterSpacing(QFont::AbsoluteSpacing, props.value(QStringLiteral("tracking")).toDouble());
    const auto overrides=props.value(QStringLiteral("features")).toMap();
    for(auto it=overrides.cbegin();it!=overrides.cend();++it)
        if(const auto tag=QFont::Tag::fromString(it.key().toLatin1()))f.setFeature(*tag,quint32(std::max(0,it.value().toInt())));
    return variableWeight(defaultCustomAxes(f));
}

QMap<QString,int> TextData::featuresFor(const QVariantMap &props) const {
    auto result=features;
    const auto overrides=props.value(QStringLiteral("features")).toMap();
    for(auto it=overrides.cbegin();it!=overrides.cend();++it)result.insert(it.key(),it.value().toInt());
    return result;
}

QVariantMap TextData::propsAt(int index) const {
    for (const TextRun &r : runs) if (index >= r.start && index < r.start + r.length) return r.props;
    return {};
}

bool TextParagraphStyle::operator==(const TextParagraphStyle &o) const {
    return align == o.align && indentLeft == o.indentLeft && indentRight == o.indentRight
        && indentFirst == o.indentFirst && spaceBefore == o.spaceBefore && spaceAfter == o.spaceAfter
        && autoLeadingPercent == o.autoLeadingPercent && leadingType == o.leadingType;
}

bool TextParagraphOverride::operator==(const TextParagraphOverride &o) const {
    return align == o.align && indentLeft == o.indentLeft && indentRight == o.indentRight
        && indentFirst == o.indentFirst && spaceBefore == o.spaceBefore && spaceAfter == o.spaceAfter
        && autoLeadingPercent == o.autoLeadingPercent && leadingType == o.leadingType;
}

QVariantMap TextParagraphOverride::toMap() const {
    QVariantMap result;
#define PARAGRAPH_FIELD(field) if (field) result.insert(QStringLiteral(#field), *field)
    PARAGRAPH_FIELD(align);
    PARAGRAPH_FIELD(indentLeft); PARAGRAPH_FIELD(indentRight); PARAGRAPH_FIELD(indentFirst);
    PARAGRAPH_FIELD(spaceBefore); PARAGRAPH_FIELD(spaceAfter); PARAGRAPH_FIELD(autoLeadingPercent);
    PARAGRAPH_FIELD(leadingType);
#undef PARAGRAPH_FIELD
    return result;
}

std::optional<TextParagraphOverride> TextParagraphOverride::fromMap(const QVariantMap &map) {
    TextParagraphOverride result;
    for (auto it = map.cbegin(); it != map.cend(); ++it) {
        const auto &key = it.key(); const QVariant &value = it.value();
        if (key == QLatin1String("align")) {
            if (value.metaType().id() != QMetaType::QString
                || !QStringList{QStringLiteral("left"), QStringLiteral("center"), QStringLiteral("right"), QStringLiteral("justify")}.contains(value.toString())) return std::nullopt;
            result.align = value.toString();
            continue;
        }
        switch (value.metaType().id()) {
        case QMetaType::Int: case QMetaType::UInt: case QMetaType::LongLong: case QMetaType::ULongLong:
        case QMetaType::Float: case QMetaType::Double: break;
        default: return std::nullopt;
        }
        const double number = value.toDouble();
        if (!std::isfinite(number)) return std::nullopt;
        if (key == QLatin1String("leadingType")) {
            if (number != 0 && number != 1) return std::nullopt;
            result.leadingType = int(number);
        } else if (key == QLatin1String("autoLeadingPercent")) {
            if (number <= 0 || number > 10000) return std::nullopt;
            result.autoLeadingPercent = number;
        } else {
            if (std::abs(number) > 100000) return std::nullopt;
            if (key == QLatin1String("indentLeft")) result.indentLeft = number;
            else if (key == QLatin1String("indentRight")) result.indentRight = number;
            else if (key == QLatin1String("indentFirst")) result.indentFirst = number;
            else if (key == QLatin1String("spaceBefore")) result.spaceBefore = number;
            else if (key == QLatin1String("spaceAfter")) result.spaceAfter = number;
            else return std::nullopt;
        }
    }
    return result;
}

QVariantMap TextData::terminalCharacterProps() const {
    return terminalProps ? *terminalProps : propsAt(int(text.size()) - 1);
}

bool TextData::autoLeadingAt(int index) const {
    const auto props = index >= text.size() ? terminalCharacterProps() : propsAt(index);
    return props.contains(QStringLiteral("autoLeading")) ? props.value(QStringLiteral("autoLeading")).toBool()
        : autoLeading.value_or(lineHeight <= 0);
}

qreal TextData::storedLeadingAt(int index) const {
    const auto props = index >= text.size() ? terminalCharacterProps() : propsAt(index);
    return props.value(QStringLiteral("leading"), lineHeight).toDouble();
}

qreal TextData::effectiveLeadingAt(int index) const {
    if (!autoLeadingAt(index)) return storedLeadingAt(index);
    const auto props = index >= text.size() ? terminalCharacterProps() : propsAt(index);
    return props.value(QStringLiteral("size"), size).toDouble() * paragraphStyleAt(index).autoLeadingPercent / 100;
}

QPointF TextData::characterScaleAt(int index) const {
    const auto props = index >= text.size() ? terminalCharacterProps() : propsAt(index);
    return {props.value(QStringLiteral("characterScaleX"), characterScaleX).toDouble(),
            props.value(QStringLiteral("characterScaleY"), characterScaleY).toDouble()};
}

bool TextData::hasCharacterScaleFormatting() const {
    const auto hasScale = [](const QVariantMap &props) {
        return props.contains(QStringLiteral("characterScaleX")) || props.contains(QStringLiteral("characterScaleY"));
    };
    return characterScaleX != 100 || characterScaleY != 100
        || (terminalProps && hasScale(*terminalProps))
        || std::any_of(runs.cbegin(), runs.cend(), [&](const TextRun &run) { return hasScale(run.props); });
}

bool TextData::usesReferencePointLayout() const {
    // Unknown versions still reach the shared capability validator.
    return pointLayoutVersion != 0 || hasCharacterScaleFormatting();
}

bool TextData::validCharacterScale(const QVariant &value) {
    switch (value.metaType().id()) {
    case QMetaType::Int: case QMetaType::UInt: case QMetaType::LongLong: case QMetaType::ULongLong:
    case QMetaType::Float: case QMetaType::Double: break;
    default: return false;
    }
    const double number = value.toDouble();
    return std::isfinite(number) && number > 0 && number <= 10000;
}

bool TextData::validCharacterScaleProperties(const QVariantMap &props, bool allowRemoval) {
    for (const auto &key : {QStringLiteral("characterScaleX"), QStringLiteral("characterScaleY")}) {
        const auto it = props.constFind(key);
        if (it == props.cend()) continue;
        if (allowRemoval && (!it->isValid() || it->isNull())) continue;
        if (!validCharacterScale(*it)) return false;
    }
    return true;
}

bool TextData::hasValidCharacterScales() const {
    return validCharacterScale(characterScaleX) && validCharacterScale(characterScaleY)
        && (!terminalProps || validCharacterScaleProperties(*terminalProps))
        && std::all_of(runs.cbegin(), runs.cend(), [](const TextRun &run) { return validCharacterScaleProperties(run.props); });
}

namespace {
bool validLeadingProps(const QVariantMap &props);
bool validTextRange(const QString &text, int start, int length);
}

bool TextData::applyRun(int start, int length, const QVariantMap &props) {
    if (!validLeadingProps(props) || !validCharacterScaleProperties(props, true)) return false;
    if (hasNamedCharacterStyles()) return CharacterStyles::formatLegacy(*this, start, length, props);
    if ((props.contains(QStringLiteral("characterScaleX")) || props.contains(QStringLiteral("characterScaleY")))
        && !validTextRange(text, start, length)) return false;
    start = std::max(0, start);
    length = std::min(length, int(text.size()) - start);
    if (length <= 0) return true;
    const bool referenceLayout = usesReferencePointLayout();
    const int end = start + length;
    // Cut the existing runs at the edges of the range, then merge the props in.
    QList<TextRun> next;
    for (const TextRun &r : runs) {
        const int re = r.start + r.length;
        if (re <= start || r.start >= end) { next << r; continue; }
        if (r.start < start) next << TextRun{r.start, start - r.start, r.props};
        TextRun mid{std::max(r.start, start), std::min(re, end) - std::max(r.start, start), r.props};
        for (auto it = props.cbegin(); it != props.cend(); ++it) { if (it.value().isValid() && !it.value().isNull()) mid.props.insert(it.key(), it.value()); else mid.props.remove(it.key()); }
        if (!mid.props.isEmpty()) next << mid;
        if (re > end) next << TextRun{end, re - end, r.props};
    }
    // Gaps inside the range that no run covered get a run of their own.
    QVariantMap clean;
    for (auto it = props.cbegin(); it != props.cend(); ++it) if (it.value().isValid() && !it.value().isNull()) clean.insert(it.key(), it.value());
    if (!clean.isEmpty()) {
        int cursor = start;
        QList<TextRun> filled;
        std::sort(next.begin(), next.end(), [](const TextRun &a, const TextRun &b) { return a.start < b.start; });
        for (const TextRun &r : next) {
            if (r.start >= end) break;
            if (r.start > cursor && r.start > start) filled << TextRun{cursor, r.start - cursor, clean};
            cursor = std::max(cursor, r.start + r.length);
        }
        if (cursor < end) filled << TextRun{cursor, end - cursor, clean};
        next += filled;
    }
    std::sort(next.begin(), next.end(), [](const TextRun &a, const TextRun &b) { return a.start < b.start; });
    // Neighbours with the same props join up.
    const QList<TextRun> beforeRuns = runs;
    runs.clear();
    for (const TextRun &r : next) {
        if (r.length <= 0) continue;
        if (!runs.isEmpty() && runs.last().start + runs.last().length == r.start && runs.last().props == r.props) runs.last().length += r.length;
        else runs << r;
    }
    for (const auto &run : runs) {
        if (run.start >= end || run.start + run.length <= start) continue;
        if (!autoLeadingAt(run.start) && storedLeadingAt(run.start) <= 0) { runs = beforeRuns; return false; }
    }
    if (pointLayoutVersion == 0 && runs != beforeRuns && (referenceLayout || hasCharacterScaleFormatting())) pointLayoutVersion = 1;
    return true;
}

bool TextData::clearRuns(int start, int length) {
    if (hasNamedCharacterStyles()) return CharacterStyles::clearLegacy(*this, start, length);
    const bool referenceLayout = usesReferencePointLayout();
    QList<TextRun> next;
    const int end = start + length;
    for (const TextRun &r : runs) {
        const int re = r.start + r.length;
        if (re <= start || r.start >= end) { next << r; continue; }
        if (r.start < start) next << TextRun{r.start, start - r.start, r.props};
        if (re > end) next << TextRun{end, re - end, r.props};
    }
    if (pointLayoutVersion == 0 && runs != next && referenceLayout) pointLayoutVersion = 1;
    runs = next;
    return true;
}

void TextData::shiftRuns(int at, int removed, int inserted) {
    const int delta = inserted - removed;
    QList<TextRun> next;
    for (TextRun r : runs) {
        const int re = r.start + r.length;
        if (re <= at) { next << r; continue; }                       // before the edit
        if (r.start >= at + removed) { r.start += delta; next << r; continue; }   // after it
        // Overlapping the replaced span: keep what survives on either side.
        const int keepBefore = std::max(0, at - r.start);
        const int keepAfter = std::max(0, re - (at + removed));
        const int len = keepBefore + keepAfter + (r.start <= at && re >= at + removed ? inserted : 0);
        if (len > 0) next << TextRun{std::min(r.start, at), len, r.props};
    }
    runs.clear();
    for (const TextRun &r : next) {
        if (!runs.isEmpty() && runs.last().start + runs.last().length == r.start && runs.last().props == r.props) runs.last().length += r.length;
        else runs << r;
    }
}

QList<int> TextData::paragraphStarts() const {
    QList<int> starts{0};
    for (int i = 0; i < text.size(); ++i) if (text[i] == QLatin1Char('\n')) starts << i + 1;
    return starts;
}
int TextData::paragraphStart(int index) const {
    index = std::clamp(index, 0, int(text.size()));
    return index > 0 ? text.lastIndexOf(QLatin1Char('\n'), index - 1) + 1 : 0;
}
QList<int> TextData::segmentStarts() const {
    QList<int> starts{0};
    for (int i = 0; i < text.size(); ++i) if (text[i] == QLatin1Char('\n') || text[i] == QChar(0x2028)) starts << i + 1;
    return starts;
}
int TextData::segmentStart(int index) const {
    index = std::clamp(index, 0, int(text.size()));
    return index > 0 ? std::max(text.lastIndexOf(QLatin1Char('\n'), index - 1), text.lastIndexOf(QChar(0x2028), index - 1)) + 1 : 0;
}
QList<TabStop> TextData::tabsAt(int index) const { return paragraphTabs.value(paragraphStart(index), tabs); }

TextParagraphStyle TextData::paragraphStyleAt(int index) const {
    TextParagraphStyle result;
    result.align = kind == Point ? (anchor == QLatin1String("middle") ? QStringLiteral("center")
        : anchor == QLatin1String("end") ? QStringLiteral("right") : QStringLiteral("left")) : align;
    result.indentLeft = indentLeft; result.indentRight = indentRight; result.indentFirst = indentFirst;
    result.spaceBefore = spaceBefore; result.spaceAfter = spaceAfter;
    result.autoLeadingPercent = autoLeadingPercent; result.leadingType = leadingType;
    const auto apply = [&](int start) {
        const auto binding = paragraphStyleBindings.constFind(start);
        if (binding != paragraphStyleBindings.cend()) { result = binding->effective().layout; return; }
        const auto it = paragraphStyles.constFind(start);
        if (it == paragraphStyles.cend()) return;
        const auto &style = it.value();
#define PARAGRAPH_FIELD(field) if (style.field) result.field = *style.field
        PARAGRAPH_FIELD(align);
        PARAGRAPH_FIELD(indentLeft); PARAGRAPH_FIELD(indentRight); PARAGRAPH_FIELD(indentFirst);
        PARAGRAPH_FIELD(spaceBefore); PARAGRAPH_FIELD(spaceAfter); PARAGRAPH_FIELD(autoLeadingPercent);
        PARAGRAPH_FIELD(leadingType);
#undef PARAGRAPH_FIELD
    };
    const int paragraph = paragraphStart(index), segment = segmentStart(index);
    apply(paragraph);
    if (segment != paragraph) apply(segment);
    return result;
}

namespace {
bool textBoundary(const QString &text, int index) {
    return index >= 0 && index <= text.size()
        && (index == 0 || index == text.size() || !text[index].isLowSurrogate() || !text[index - 1].isHighSurrogate());
}
bool validTextRange(const QString &text, int start, int length) {
    return start >= 0 && length >= 0 && start <= text.size() && length <= text.size() - start
        && textBoundary(text, start) && textBoundary(text, start + length);
}
bool validInsertedText(const QString &text) {
    for (int i = 0; i < text.size(); ++i) {
        if (text[i].isHighSurrogate()) { if (++i >= text.size() || !text[i].isLowSurrogate()) return false; }
        else if (text[i].isLowSurrogate()) return false;
    }
    return true;
}
QVariantMap mergedTextProps(QVariantMap target, const QVariantMap &changes) {
    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
        if (it.value().isValid() && !it.value().isNull()) target.insert(it.key(), it.value());
        else target.remove(it.key());
    }
    return target;
}
bool validLeadingProps(const QVariantMap &props) {
    const auto automatic = props.constFind(QStringLiteral("autoLeading"));
    if (automatic != props.cend() && automatic->isValid() && !automatic->isNull()
        && automatic->metaType().id() != QMetaType::Bool) return false;
    const auto leading = props.constFind(QStringLiteral("leading"));
    if (leading == props.cend() || !leading->isValid() || leading->isNull()) return true;
    switch (leading->metaType().id()) {
    case QMetaType::Int: case QMetaType::UInt: case QMetaType::LongLong: case QMetaType::ULongLong:
    case QMetaType::Float: case QMetaType::Double: break;
    default: return false;
    }
    const double value = leading->toDouble();
    return std::isfinite(value) && value >= 0 && value <= 100000;
}
bool validParagraphOverrides(const TextData &data) {
    const auto starts = data.segmentStarts();
    for (auto it = data.paragraphStyles.cbegin(); it != data.paragraphStyles.cend(); ++it)
        if (!std::binary_search(starts.cbegin(), starts.cend(), it.key()) || !TextParagraphOverride::fromMap(it.value().toMap())) return false;
    for (auto it = data.paragraphStyleBindings.cbegin(); it != data.paragraphStyleBindings.cend(); ++it)
        if (!std::binary_search(starts.cbegin(), starts.cend(), it.key()) || it->resourceId.isEmpty()
            || data.paragraphStyles.contains(it.key()) || (it->local && !ParagraphStyles::Properties::fromMap(it->local->toMap()))
            || !ParagraphStyles::Properties::fromMap(ParagraphStyles::complete(it->inherited).toMap())) return false;
    return true;
}
}

bool TextData::applyParagraphStyle(int start, int length, const TextParagraphOverride &style) {
    if (!validTextRange(text, start, length) || !TextParagraphOverride::fromMap(style.toMap())) return false;
    if (!validParagraphOverrides(*this)) return false;
    const auto fields = style.toMap();
    if (fields.isEmpty()) return true;
    const int first = paragraphStart(start), last = paragraphStart(length ? start + length - 1 : start);
    for (int paragraph : paragraphStarts()) {
        if (paragraph < first || paragraph > last) continue;
        if (!paragraphStyleBindings.contains(paragraph))
            paragraphStyles.insert(paragraph, *TextParagraphOverride::fromMap(mergedTextProps(paragraphStyles.value(paragraph).toMap(), fields)));
    }
    // Imported segment overrides are subordinate to edits of the logical
    // paragraph: a soft break does not limit an Adobe paragraph setter.
    for (auto it = paragraphStyles.begin(); it != paragraphStyles.end(); ++it) {
        const int paragraph = paragraphStart(it.key());
        if (paragraph >= first && paragraph <= last)
            it.value() = *TextParagraphOverride::fromMap(mergedTextProps(it.value().toMap(), fields));
    }
    for (auto it = paragraphStyleBindings.begin(); it != paragraphStyleBindings.end(); ++it) {
        const int paragraph = paragraphStart(it.key());
        if (paragraph < first || paragraph > last) continue;
        if (!it->local) it->local = ParagraphStyles::Properties();
        it->local->layout = *TextParagraphOverride::fromMap(mergedTextProps(it->local->layout.toMap(), fields));
    }
    return true;
}

bool TextData::clearParagraphStyles(int start, int length) {
    if (!validTextRange(text, start, length) || !validParagraphOverrides(*this)) return false;
    const int first = paragraphStart(start), last = paragraphStart(length ? start + length - 1 : start);
    for (auto it = paragraphStyles.begin(); it != paragraphStyles.end();) {
        const int paragraph = paragraphStart(it.key());
        if (paragraph >= first && paragraph <= last) it = paragraphStyles.erase(it);
        else ++it;
    }
    for (auto it = paragraphStyleBindings.begin(); it != paragraphStyleBindings.end(); ++it) {
        const int paragraph = paragraphStart(it.key());
        if (paragraph >= first && paragraph <= last) it->local.reset();
    }
    return true;
}

bool TextData::detachParagraphStyles(int start, int length) {
    if (!validTextRange(text, start, length) || !validParagraphOverrides(*this)) return false;
    const int first = paragraphStart(start), last = paragraphStart(length ? start + length - 1 : start);
    auto next = *this;
    for (auto it = next.paragraphStyleBindings.begin(); it != next.paragraphStyleBindings.end();) {
        const int paragraph = paragraphStart(it.key());
        if (paragraph < first || paragraph > last) { ++it; continue; }
        const auto effective = it->effective();
        // Legacy TextData has one hyphenation flag for the whole story.
        if (effective.hyphenate != hyphenate) return false;
        next.paragraphStyles.insert(it.key(), ParagraphStyles::complete(effective).layout);
        it = next.paragraphStyleBindings.erase(it);
    }
    *this = std::move(next); return true;
}

bool TextData::editText(int start, int removed, const QString &inserted,
                        const std::optional<QVariantMap> &insertionProps,
                        const std::optional<CharacterStyles::Properties> &insertionCharacterProperties,
                        const std::optional<CharacterStyles::Insertion> &insertionAssociation) {
    if (hasNamedCharacterStyles() || (insertionAssociation && insertionAssociation->association))
        return CharacterStyles::editText(*this, start, removed, inserted, insertionProps, insertionCharacterProperties, insertionAssociation);
    if (insertionCharacterProperties && !insertionCharacterProperties->toMap().isEmpty()) return false;
    if (!validTextRange(text, start, removed) || !validInsertedText(inserted)
        || inserted.size() > std::numeric_limits<int>::max() - (text.size() - removed)
        || !hasValidCharacterScales()
        || (insertionProps && (!validLeadingProps(*insertionProps) || !validCharacterScaleProperties(*insertionProps, true)))) return false;
    if (!validParagraphOverrides(*this)) return false;
    int previousEnd = 0;
    for (const auto &run : runs) {
        if (run.start < previousEnd || run.start < 0 || run.length <= 0 || run.start > text.size() || run.length > text.size() - run.start
            || !textBoundary(text, run.start) || !textBoundary(text, run.start + run.length)) return false;
        previousEnd = run.start + run.length;
    }
    const int end = start + removed, added = int(inserted.size()), delta = added - removed;
    // Explicit editor insertion properties win. Otherwise replacement uses
    // its first character; typing uses the left character except at the
    // beginning of a paragraph, and the terminal style at end of story.
    QVariantMap insertion = insertionProps ? mergedTextProps({}, *insertionProps)
        : start == text.size() ? terminalCharacterProps()
        : propsAt(removed || !start || text[start - 1] == QLatin1Char('\n') ? start : start - 1);
    const bool insertedAuto = insertion.value(QStringLiteral("autoLeading"), autoLeading.value_or(lineHeight <= 0)).toBool();
    if (!validLeadingProps(insertion) || !validCharacterScaleProperties(insertion)
        || (!insertedAuto && insertion.value(QStringLiteral("leading"), lineHeight).toDouble() <= 0)) return false;
    if (!removed && inserted.isEmpty()) return true;
    const bool referenceLayout = usesReferencePointLayout();
    QString nextText = text;
    nextText.replace(start, removed, inserted);
    QList<TextRun> nextRuns;
    for (const auto &run : runs) {
        const int runEnd = run.start + run.length;
        const int beforeEnd = std::min(runEnd, start), afterStart = std::max(run.start, end);
        if (run.start < beforeEnd) nextRuns << TextRun{run.start, beforeEnd - run.start, run.props};
        if (afterStart < runEnd) nextRuns << TextRun{afterStart + delta, runEnd - afterStart, run.props};
    }
    if (added && !insertion.isEmpty()) nextRuns << TextRun{start, added, insertion};
    std::sort(nextRuns.begin(), nextRuns.end(), [](const TextRun &a, const TextRun &b) { return a.start < b.start; });
    QList<TextRun> merged;
    for (const auto &run : nextRuns) {
        if (!merged.isEmpty() && merged.last().start + merged.last().length == run.start && merged.last().props == run.props)
            merged.last().length += run.length;
        else merged << run;
    }
    QMap<int, TextParagraphOverride> nextStyles;
    QMap<int, QList<TabStop>> nextTabs;
    QMap<int, ParagraphStyles::Binding> nextBindings;
    if (!paragraphStyles.isEmpty() || !paragraphTabs.isEmpty() || !paragraphStyleBindings.isEmpty()) {
        const auto oldParagraphs = paragraphStarts(), oldSegments = segmentStarts();
        const auto containing = [](const QList<int> &starts, int index) {
            return *(std::upper_bound(starts.cbegin(), starts.cend(), index) - 1);
        };
        for (int nextStart = 0; nextStart <= nextText.size();) {
            const int original = nextStart >= start + added ? nextStart - delta : std::min(nextStart, start);
            const int oldParagraph = containing(oldParagraphs, original), oldSegment = containing(oldSegments, original);
            const bool hard = !nextStart || nextText[nextStart - 1] == QLatin1Char('\n');
            if (hard && paragraphTabs.contains(oldParagraph)) nextTabs.insert(nextStart, paragraphTabs.value(oldParagraph));
            QVariantMap properties = paragraphStyles.value(oldParagraph).toMap();
            if (oldSegment != oldParagraph) properties = mergedTextProps(properties, paragraphStyles.value(oldSegment).toMap());
            if (!properties.isEmpty()) nextStyles.insert(nextStart, *TextParagraphOverride::fromMap(properties));
            auto bound = paragraphStyleBindings.constFind(oldSegment);
            const bool exactBinding = bound != paragraphStyleBindings.cend();
            if (bound == paragraphStyleBindings.cend()) bound = paragraphStyleBindings.constFind(oldParagraph);
            if (bound != paragraphStyleBindings.cend()) {
                auto binding = bound.value();
                if (!exactBinding && !properties.isEmpty()) {
                    if (!binding.local) binding.local = ParagraphStyles::Properties();
                    binding.local->layout = *TextParagraphOverride::fromMap(mergedTextProps(binding.local->layout.toMap(), properties));
                }
                nextBindings.insert(nextStart, binding); nextStyles.remove(nextStart);
            }
            int nextBreak = nextStart;
            while (nextBreak < nextText.size() && nextText[nextBreak] != QLatin1Char('\n') && nextText[nextBreak] != QChar(0x2028)) ++nextBreak;
            if (nextBreak == nextText.size()) break;
            nextStart = nextBreak + 1;
        }
    }
    auto nextTerminal = terminalProps;
    if (end == text.size() && insertionProps) nextTerminal = insertion;
    else if (nextText.isEmpty() && !nextTerminal) nextTerminal = insertion;
    const bool changed = text != nextText || runs != merged || terminalProps != nextTerminal
        || paragraphStyles != nextStyles || paragraphTabs != nextTabs || paragraphStyleBindings != nextBindings;
    terminalProps = std::move(nextTerminal);
    text = std::move(nextText); runs = std::move(merged);
    paragraphStyles = std::move(nextStyles); paragraphTabs = std::move(nextTabs);
    paragraphStyleBindings = std::move(nextBindings);
    if (pointLayoutVersion == 0 && changed && (referenceLayout || hasCharacterScaleFormatting())) pointLayoutVersion = 1;
    return true;
}

bool TextData::applyTextEdits(const QVariantList &edits) {
    if (edits.size() > 100000) return false;
    TextData result = *this;
    for (const QVariant &entry : edits) {
        if (entry.metaType().id() != QMetaType::QVariantMap) return false;
        const auto edit = entry.toMap();
        if (!edit.contains(QStringLiteral("start")) || !edit.contains(QStringLiteral("removed"))
            || edit.value(QStringLiteral("inserted")).metaType().id() != QMetaType::QString) return false;
        for (auto it = edit.cbegin(); it != edit.cend(); ++it)
            if (it.key() != QLatin1String("start") && it.key() != QLatin1String("removed")
                && it.key() != QLatin1String("inserted") && it.key() != QLatin1String("props")
                && it.key() != QLatin1String("characterProperties") && it.key() != QLatin1String("characterAssociation")) return false;
        int range[2]{};
        for (int i = 0; i < 2; ++i) {
            const QVariant v = edit.value(i ? QStringLiteral("removed") : QStringLiteral("start"));
            switch (v.metaType().id()) {
            case QMetaType::Int: case QMetaType::UInt: case QMetaType::LongLong: case QMetaType::ULongLong:
            case QMetaType::Float: case QMetaType::Double: break;
            default: return false;
            }
            const double number = v.toDouble();
            if (!std::isfinite(number) || number < 0 || number > std::numeric_limits<int>::max() || number != std::floor(number)) return false;
            range[i] = int(number);
        }
        std::optional<QVariantMap> props;
        if (edit.contains(QStringLiteral("props"))) {
            if (edit.value(QStringLiteral("props")).metaType().id() != QMetaType::QVariantMap) return false;
            props = edit.value(QStringLiteral("props")).toMap();
        }
        std::optional<CharacterStyles::Properties> characterProperties;
        if (edit.contains(QStringLiteral("characterProperties"))) {
            const auto value = edit.value(QStringLiteral("characterProperties"));
            if (value.metaType().id() != QMetaType::QVariantMap) return false;
            characterProperties = CharacterStyles::Properties::fromMap(value.toMap());
            if (!characterProperties) return false;
        }
        std::optional<CharacterStyles::Insertion> association;
        if (edit.contains(QStringLiteral("characterAssociation"))) {
            association = CharacterStyles::Insertion{};
            const auto value = edit.value(QStringLiteral("characterAssociation"));
            if (value.isValid() && !value.isNull()) {
                if (value.metaType().id() != QMetaType::QVariantMap) return false;
                CharacterStyles::Bindings decoded;
                const QJsonObject record{{"version", 1}, {"entries", QJsonArray{}}, {"terminal", QJsonObject::fromVariantMap(value.toMap())}};
                if (!CharacterStyles::readBindingData(QString(), decoded, record)) return false;
                association->association = decoded.terminal();
            }
        }
        if (!result.editText(range[0], range[1], edit.value(QStringLiteral("inserted")).toString(), props, characterProperties, association)) return false;
    }
    *this = std::move(result);
    return true;
}

void TextData::replaceText(const QString &next) {
    if (next == text) return;
    int prefix = 0; while (prefix < text.size() && prefix < next.size() && text[prefix] == next[prefix]) ++prefix;
    while (prefix > 0 && (!textBoundary(text, prefix) || !textBoundary(next, prefix))) --prefix;
    int suffix = 0; while (suffix < text.size() - prefix && suffix < next.size() - prefix && text[text.size() - 1 - suffix] == next[next.size() - 1 - suffix]) ++suffix;
    while (suffix > 0 && (!textBoundary(text, int(text.size()) - suffix) || !textBoundary(next, int(next.size()) - suffix))) --suffix;
    const int removed = text.size() - prefix - suffix, inserted = next.size() - prefix - suffix;
    const bool advanced = autoLeading.has_value() || autoLeadingPercent != 120 || leadingType != 1
        || terminalProps.has_value() || !paragraphStyles.isEmpty() || !paragraphStyleBindings.isEmpty() || hasNamedCharacterStyles() || usesReferencePointLayout()
        || std::any_of(runs.cbegin(), runs.cend(), [](const TextRun &run) { return run.props.contains(QStringLiteral("leading")) || run.props.contains(QStringLiteral("autoLeading")); });
    if (advanced) { editText(prefix, removed, next.mid(prefix, inserted)); return; }
    QMap<int, QList<TabStop>> shifted;
    if (!paragraphTabs.isEmpty()) {
        const QList<int> oldStarts = paragraphStarts();
        // The inline editor can commit changes in several paragraphs at once.
        // With unchanged paragraph structure, keep settings by paragraph
        // instead of treating everything between the edits as replaced.
        const bool sameParagraphCount = text.count(QLatin1Char('\n')) == next.count(QLatin1Char('\n'));
        int paragraph = 0;
        // New paragraphs inherit the paragraph being split. A join keeps the
        // first paragraph's settings; deleting an entire paragraph reveals
        // the following paragraph with its own settings.
        for (int start = 0; start >= 0;) {
            const int original = start >= prefix + inserted ? start - inserted + removed : std::min(start, prefix);
            const int oldStart = sameParagraphCount ? oldStarts[paragraph] : paragraphStart(original);
            if (paragraphTabs.contains(oldStart)) shifted.insert(start, paragraphTabs.value(oldStart));
            const int newline = next.indexOf(QLatin1Char('\n'), start);
            start = newline < 0 ? -1 : newline + 1;
            ++paragraph;
        }
    }
    shiftRuns(prefix, removed, inserted);
    paragraphTabs = shifted;
    text = next;
}

bool TextData::operator==(const TextData &o) const {
    // Keep exact values and shared-container fast paths. A formatted signature
    // loses numeric precision and allocates even for the default text on shapes.
    return text == o.text && family == o.family && embeddedFonts == o.embeddedFonts && size == o.size && weight == o.weight
        && italic == o.italic && anchor == o.anchor && pos == o.pos && svgPositions == o.svgPositions && letterSpacing == o.letterSpacing
        && kind == o.kind && box == o.box && pathRef == o.pathRef && startOffset == o.startOffset && pathSpacing == o.pathSpacing
        && lineHeight == o.lineHeight && autoLeading == o.autoLeading && autoLeadingPercent == o.autoLeadingPercent
        && leadingType == o.leadingType && terminalProps == o.terminalProps && paragraphStyles == o.paragraphStyles
        && paragraphStyleBindings == o.paragraphStyleBindings
        && characterStyleBindings == o.characterStyleBindings
        && wordSpacing == o.wordSpacing && baselineShift == o.baselineShift && scaleX == o.scaleX
        && characterScaleX == o.characterScaleX && characterScaleY == o.characterScaleY
        && pointLayoutVersion == o.pointLayoutVersion
        && firstBaselineMode == o.firstBaselineMode && firstBaselineMin == o.firstBaselineMin
        && scaleY == o.scaleY && align == o.align && decoration == o.decoration && transformCase == o.transformCase
        && language == o.language && features == o.features && axes == o.axes && indentLeft == o.indentLeft
        && indentRight == o.indentRight && indentFirst == o.indentFirst && spaceBefore == o.spaceBefore && spaceAfter == o.spaceAfter
        && hyphenate == o.hyphenate && tabs == o.tabs && paragraphTabs == o.paragraphTabs && vertical == o.vertical
        && ignoreTextWrap == o.ignoreTextWrap && columns == o.columns && columnGutter == o.columnGutter && autoSize == o.autoSize
        && direction == o.direction && linkNext == o.linkNext && linkPrev == o.linkPrev && runs == o.runs;
}

QString TextData::signature() const {
    QString s = QStringLiteral("%1|%2|%3|%4|%5|%6|%7,%8|%9|%10|").arg(text, family).arg(size).arg(weight).arg(italic).arg(anchor).arg(pos.x()).arg(pos.y()).arg(letterSpacing).arg(int(kind));
    for(auto it=embeddedFonts.cbegin();it!=embeddedFonts.cend();++it)if(*it)s+="|font:"+it.key()+':'+QString::fromLatin1((*it)->fingerprint().toHex());
    s += QStringLiteral("%1,%2,%3,%4|%5|%6|%7|%8|%9|%10,%11|%12|%13|%14|%15|").arg(box.x()).arg(box.y()).arg(box.width()).arg(box.height()).arg(pathRef).arg(startOffset).arg(lineHeight).arg(wordSpacing).arg(baselineShift).arg(scaleX).arg(scaleY).arg(align, decoration, transformCase, language);
    s += QStringLiteral("baseline:%1,%2|").arg(firstBaselineMode).arg(firstBaselineMin);
    if (pathSpacing != 0) s += QStringLiteral("path-spacing:%1|").arg(pathSpacing);
    for (auto it = features.cbegin(); it != features.cend(); ++it) s += it.key() + QLatin1Char('=') + QString::number(it.value()) + QLatin1Char(';');
    s += QLatin1Char('|');
    for (auto it = axes.cbegin(); it != axes.cend(); ++it) s += it.key() + QLatin1Char('=') + QString::number(it.value()) + QLatin1Char(';');
    s += QStringLiteral("|%1,%2,%3|%4,%5|%6|%7|%8|%9|%10").arg(indentLeft).arg(indentRight).arg(indentFirst).arg(spaceBefore).arg(spaceAfter).arg(hyphenate).arg(vertical).arg(linkNext, linkPrev, direction);
    if (ignoreTextWrap) s += QStringLiteral("|ignore-wrap");
    if (columns > 1) s += QStringLiteral("|cols:%1,%2").arg(columns).arg(columnGutter);
    if (autoSize) s += QStringLiteral("|auto-size");
    for (const TabStop &ts : tabs) s += QStringLiteral("|tab ") + ts.toString();
    for (auto it = paragraphTabs.cbegin(); it != paragraphTabs.cend(); ++it) {
        s += QStringLiteral("|paragraph-tabs %1{").arg(it.key());
        for (const TabStop &ts : it.value()) s += ts.toString() + QLatin1Char(';');
        s += QLatin1Char('}');
    }
    for (auto it=svgPositions.cbegin();it!=svgPositions.cend();++it) { s += "|svg:"+it.key(); for(qreal v:it.value())s += ","+QString::number(v,'g',17); }
    for (const TextRun &r : runs) { s += QStringLiteral("|%1+%2{").arg(r.start).arg(r.length); for (auto it = r.props.cbegin(); it != r.props.cend(); ++it) s += it.key() + QLatin1Char('=') + it.value().toString() + QLatin1Char(';'); s += QLatin1Char('}'); }
    // Keep default signatures byte-for-byte stable. JSON retains the full
    // double values and distinguishes an absent terminal style from {}.
    QVariantMap paragraphText;
    if (autoLeading) paragraphText.insert(QStringLiteral("autoLeading"), *autoLeading);
    if (autoLeadingPercent != 120) paragraphText.insert(QStringLiteral("autoLeadingPercent"), autoLeadingPercent);
    if (leadingType != 1) paragraphText.insert(QStringLiteral("leadingType"), leadingType);
    if (terminalProps) paragraphText.insert(QStringLiteral("terminalProps"), *terminalProps);
    if (!paragraphStyles.isEmpty()) {
        QVariantMap paragraphs;
        for (auto it = paragraphStyles.cbegin(); it != paragraphStyles.cend(); ++it) paragraphs.insert(QString::number(it.key()), it.value().toMap());
        paragraphText.insert(QStringLiteral("paragraphStyles"), paragraphs);
    }
    // A new leading property can differ below QVariant::toString precision.
    QVariantList runLeading;
    for (const auto &run : runs) if (run.props.contains(QStringLiteral("leading")) || run.props.contains(QStringLiteral("autoLeading")))
        runLeading << QVariantMap{{QStringLiteral("start"), run.start}, {QStringLiteral("length"), run.length}, {QStringLiteral("props"), run.props}};
    if (!runLeading.isEmpty()) paragraphText.insert(QStringLiteral("runLeading"), runLeading);
    if (!paragraphText.isEmpty()) {
        paragraphText.insert(QStringLiteral("lineHeight"), lineHeight);
        s += QStringLiteral("|paragraph-text:") + QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(paragraphText)).toJson(QJsonDocument::Compact));
    }
    // Character scale must invalidate preserved XML even below the legacy
    // QVariant::toString precision; leave all old default signatures intact.
    QVariantMap characterScale;
    if (characterScaleX != 100) characterScale.insert(QStringLiteral("characterScaleX"), characterScaleX);
    if (characterScaleY != 100) characterScale.insert(QStringLiteral("characterScaleY"), characterScaleY);
    QVariantList scaledRuns;
    for (const auto &run : runs)
        if (run.props.contains(QStringLiteral("characterScaleX")) || run.props.contains(QStringLiteral("characterScaleY")))
            scaledRuns << QVariantMap{{QStringLiteral("start"), run.start}, {QStringLiteral("length"), run.length}, {QStringLiteral("props"), run.props}};
    if (!scaledRuns.isEmpty()) characterScale.insert(QStringLiteral("runs"), scaledRuns);
    if (!characterScale.isEmpty())
        s += QStringLiteral("|character-scale:") + QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(characterScale)).toJson(QJsonDocument::Compact));
    if (pointLayoutVersion != 0) s += QStringLiteral("|point-layout:") + QString::number(pointLayoutVersion);
    // QVariantMap::toString is empty. Preserve the nested feature values
    // when deciding whether previously imported SVG markup is still valid.
    QVariantList runFeatures;
    for(const auto &run:runs)if(run.props.contains(QStringLiteral("features")))
        runFeatures << QVariantMap{{QStringLiteral("start"),run.start},{QStringLiteral("length"),run.length},{QStringLiteral("features"),run.props.value(QStringLiteral("features"))}};
    if(!runFeatures.isEmpty())s+=QStringLiteral("|run-features:")+QString::fromUtf8(QJsonDocument::fromVariant(runFeatures).toJson(QJsonDocument::Compact));
    if (!paragraphStyleBindings.isEmpty()) {
        auto data = ParagraphStyles::bindingData(*this); QJsonArray effective;
        for (auto it = paragraphStyleBindings.cbegin(); it != paragraphStyleBindings.cend(); ++it)
            effective.append(QJsonObject{{"start", it.key()}, {"properties", QJsonObject::fromVariantMap(ParagraphStyles::complete(it->effective()).toMap())}});
        data.insert("effective", effective);
        s += QStringLiteral("|paragraph-bindings:") + QString::fromUtf8(QJsonDocument(data).toJson(QJsonDocument::Compact));
    }
    if (hasNamedCharacterStyles())
        s += QStringLiteral("|character-bindings:") + QString::fromUtf8(QJsonDocument(CharacterStyles::bindingData(characterStyleBindings)).toJson(QJsonDocument::Compact));
    return s;
}

qreal StrokeStyle::factorAt(qreal t) const {
    if (profile.isEmpty()) return 1;
    t = std::clamp<qreal>(t, 0, 1);
    if (t <= profile.first().x()) return profile.first().y();
    if (t >= profile.last().x()) return profile.last().y();
    for (int i = 1; i < profile.size(); ++i) {
        const QPointF &a = profile[i - 1], &b = profile[i];
        if (t <= b.x()) { const qreal span = b.x() - a.x(); const qreal u = span > 1e-9 ? (t - a.x()) / span : 1; return a.y() + (b.y() - a.y()) * u; }
    }
    return profile.last().y();
}

bool NodeProps::equals(const NodeProps &o, bool ignoreTransform) const {
    // Transform gestures retain implicitly shared path storage. Comparing
    // the shared storage avoids serializing every unchanged curve.
    // Any path mutation detaches the QList, retaining the existing comparison.
    const bool sharedPath = path.subs.size() == o.path.subs.size()
        && path.subs.constData() == o.path.subs.constData();
    const bool cornersSame = (!path.hasLiveCorners() && !o.path.hasLiveCorners())
        || path.cornersData() == o.path.cornersData();
    return id == o.id && type == o.type && name == o.name && visible == o.visible && locked == o.locked
        && (ignoreTransform || transform == o.transform) && style == o.style && rect == o.rect && rx == o.rx && ry == o.ry
        && cornerRadii == o.cornerRadii && cornerStyle == o.cornerStyle
        && arcStart == o.arcStart && arcEnd == o.arcEnd && arcKind == o.arcKind
        && p1 == o.p1 && p2 == o.p2 && (sharedPath || (path.toSvg(6) == o.path.toSvg(6) && cornersSame)) && text == o.text && href == o.href && aspect == o.aspect
        && symbolRef == o.symbolRef && tint == o.tint && tintAmount == o.tintAmount && overrides == o.overrides && compound == o.compound && brush == o.brush
        && repeat == o.repeat && blendSpec == o.blendSpec && intertwine == o.intertwine && textWrap == o.textWrap && textWrapOffset == o.textWrapOffset
        && isGuide == o.isGuide && variableBinding == o.variableBinding
        && clipRef == o.clipRef && maskRef == o.maskRef
        && livePaintGap == o.livePaintGap && livePaintSource == o.livePaintSource && livePaintFace == o.livePaintFace && livePaintOrder == o.livePaintOrder
        && tagName == o.tagName && extraAttrs == o.extraAttrs && innerXml == o.innerXml;
}

ClipDef ClipDef::deepCopy() const {
    ClipDef d = *this;
    d.content = content ? std::shared_ptr<Node>(content->clone().release()) : nullptr;
    return d;
}

Style Node::clipPaintPhase(const Style &style, bool stroke) {
    Style phase=style;
    if(stroke) {phase.fill=Paint::none();phase.fillEffects.clear();}
    else {phase.stroke.paint=Paint::none();phase.strokeEffects.clear();}
    phase.extras.removeIf([stroke](const AppearanceItem &row){return (row.kind==AppearanceItem::Stroke)!=stroke;});
    return phase;
}

const Node *Node::paintedClipMask() const {
    if(extraAttrs.value(QStringLiteral("omavector:ai-clip-order"))!=QLatin1String("fill-content-stroke")
        || !isContainer() || isCompound() || children.size()!=2)return nullptr;
    const Node *content=children[0].get(),*mask=children[1].get();
    const Document *doc=document();
    if(!doc || mask->type!=NodeType::Path || content->type!=NodeType::Group || !content->transform.isIdentity()
        || !mask->clipRef.isEmpty() || !mask->maskRef.isEmpty())return nullptr;
    const ClipDef *clip=doc->clipFor(content,false);
    if(!clip || clip->objectBounds || !clip->content || !clip->content->transform.isIdentity() || clip->content->children.size()!=1)return nullptr;
    const Node *use=clip->content->children.front().get();
    const Node *target=doc->useTarget(use);
    const bool temporaryCopy=doc->find(id)!=this && target && target->id==mask->id;
    if(use->type!=NodeType::Use || !use->symbolRef.isEmpty() || !use->visible || !use->transform.isIdentity()
        || !use->rect.topLeft().isNull() || (target!=mask && !temporaryCopy))return nullptr;
    return mask;
}

QPainterPath ClipDef::unitedPath() const {
    if (!content) return {};
    auto clipRule = [](const QMap<QString, QString> &attrs, QString inherited) {
        QString rule = attrs.value(QStringLiteral("clip-rule"), inherited);
        for (const QString &decl : attrs.value(QStringLiteral("style")).split(QLatin1Char(';'))) {
            const int colon = decl.indexOf(QLatin1Char(':'));
            if (decl.left(colon).trimmed() == QLatin1String("clip-rule")) rule = decl.mid(colon + 1).trimmed();
        }
        return rule == QLatin1String("inherit") ? inherited : rule;
    };
    // United rather than addPath: overlapping clip shapes must not cancel
    // out under the winding rule.
    std::function<QPainterPath(const Node *, const QString &)> walk = [&](const Node *g, const QString &inherited) {
        QPainterPath u;
        for (const auto &c : g->children) {
            if (!c->visible || c->type == NodeType::Unknown) continue;
            QString rule = clipRule(c->extraAttrs, inherited);
            // A native painted clip has one live boundary, including winding.
            // Derive it instead of mutating a second stored rule on every edit.
            if(c->type==NodeType::Use)if(const Document *doc=c->document())if(const Node *target=doc->useTarget(c.get()))
                if(target->parent && target->parent->paintedClipMask()==target)
                    rule=target->style.fillRule==Qt::OddEvenFill ? QStringLiteral("evenodd") : QStringLiteral("nonzero");
            QPainterPath cp = c->isContainer() ? walk(c.get(), rule) : c->localPath();
            if (!c->isContainer() && !rule.isEmpty()) cp.setFillRule(rule == QLatin1String("evenodd") ? Qt::OddEvenFill : Qt::WindingFill);
            if (cp.isEmpty()) continue;
            cp = c->transform.map(cp);
            u = u.isEmpty() ? cp : u.united(cp);
        }
        return u;
    };
    return content->transform.map(walk(content.get(), clipRule(extraAttrs, {})));
}

quint64 PatternDef::nextRevision() {
    static std::atomic<quint64> counter{0};   // GUI and render threads both copy defs
    return ++counter;
}

PatternDef PatternDef::deepCopy() const {
    PatternDef d = *this;
    d.revision = nextRevision();
    d.content = content ? std::shared_ptr<Node>(content->clone().release()) : nullptr;
    return d;
}

QRectF PatternDef::tileRect(const QRectF &bbox) const {
    if (!objectBounds) return tile;
    return QRectF(bbox.x() + tile.x() * bbox.width(), bbox.y() + tile.y() * bbox.height(),
                  tile.width() * bbox.width(), tile.height() * bbox.height());
}

QTransform PatternDef::contentTransform(const QRectF &bbox) const {
    const QRectF r = tileRect(bbox);
    // A viewBox maps onto the tile; otherwise patternContentUnits decides
    // whether the content is in the object's unit box or user space.
    if (viewBox.isValid() && viewBox.width() > 0 && viewBox.height() > 0)
        return QTransform::fromTranslate(-viewBox.x(), -viewBox.y()) * QTransform::fromScale(r.width() / viewBox.width(), r.height() / viewBox.height());
    if (contentObjectBounds) return QTransform::fromScale(bbox.width(), bbox.height());
    return QTransform();
}

SymbolDef SymbolDef::deepCopy() const {
    SymbolDef d = *this;
    d.revision = PatternDef::nextRevision();
    d.content = content ? std::shared_ptr<Node>(content->clone().release()) : nullptr;
    if (d.content) d.content->owner = content->owner;
    return d;
}

QRectF SymbolDef::bounds() const {
    if (!content) return {};
    return content->transform.map(content->localPath()).controlPointRect();
}

// A <use> nested inside a symbol that (through any chain) refers back to
// itself would recurse forever; the guard makes such a file render as far
// as it can and stop. The backend refuses to create cycles in the first place.
// Depth alone does not bound the work: acyclic fan-out (each level using the
// one below several times) is exponential in the depth, so every outermost
// resolution also gets a budget of total expansions.
namespace {
thread_local int s_useDepth = 0;
thread_local int s_useExpansions = 0;
constexpr int kUseMaxDepth = 24;
constexpr int kUseMaxExpansions = 100000;
}
UseDepthGuard::UseDepthGuard() {
    if (s_useDepth == 0) s_useExpansions = 0;
    ok = s_useDepth < kUseMaxDepth && s_useExpansions < kUseMaxExpansions;
    ++s_useDepth; ++s_useExpansions;
}
UseDepthGuard::~UseDepthGuard() { --s_useDepth; }

int Node::indexInParent() const {
    if (!parent) return -1;
    for (size_t i = 0; i < parent->children.size(); ++i) if (parent->children[i].get() == this) return int(i);
    return -1;
}

int Node::depth() const { int d = 0; for (const Node *n = parent; n; n = n->parent) ++d; return d; }

Node *Node::appendChild(std::unique_ptr<Node> n) { return insertChild(childCount(), std::move(n)); }

Node::~Node() {
    if (parent) noteStructureChanged();
    for (auto &c : children) if (c) c->parent = nullptr;
}

Node *Node::insertChild(int index, std::unique_ptr<Node> n) {
    n->parent = this;
    index = std::clamp(index, 0, childCount());
    Node *raw = n.get();
    children.insert(children.begin() + index, std::move(n));
    noteTextWrap();
    noteStructureChanged();
    return raw;
}

void Node::noteTextWrap() const { if (const Document *d = document()) d->textWrapMayHaveChanged(); }
void Node::noteStructureChanged() const {
    const Node *t = this;
    while (t->parent) t = t->parent;
    if (t->isDocumentRoot && t->owner) t->owner->invalidateIdIndex();
}

std::unique_ptr<Node> Node::takeChild(int index) {
    if (index < 0 || index >= childCount()) return nullptr;
    noteStructureChanged();
    std::unique_ptr<Node> n = std::move(children[index]);
    children.erase(children.begin() + index);
    n->parent = nullptr;
    return n;
}

std::unique_ptr<Node> Node::clone() const {
    auto n = std::make_unique<Node>();
    n->setProps(props());
    // A copied individual face has a portable baked outline when detached
    // from its group; whole-group clones resolve the live keys as usual.
    if (!livePaintFace.isEmpty()) n->path = PathData::fromPainterPath(localPath());
    n->detachedTextPath = detachedTextPath;
    for (const auto &c : children) n->appendChild(c->clone());
    return n;
}

Node *Node::find(const QString &wanted) {
    if (id == wanted) return this;
    for (const auto &c : children) if (Node *f = c->find(wanted)) return f;
    return nullptr;
}

namespace {
// Large selections benefit from a compact, pre-sized table. It borrows the
// request strings only for this call; no node address survives a tree edit.
template<class Pointer> std::vector<Pointer> findManyLarge(Pointer root, const QStringList &ids) {
    struct Entry { size_t hash = 0; qsizetype first = 0; };
    const size_t capacity = std::bit_ceil(size_t(ids.size()) * 2);
    const size_t mask = capacity - 1, seed = QHashSeed::globalSeed();
    std::vector<Entry> table(capacity);
    const auto bucketFor = [&](QStringView id, size_t hash) {
        size_t bucket = hash & mask;
        while (table[bucket].first) {
            const auto &entry = table[bucket];
            if (entry.hash == hash && QStringView(ids[entry.first - 1]) == id) break;
            bucket = (bucket + 1) & mask;
        }
        return bucket;
    };
    std::vector<Pointer> result(ids.size());
    std::vector<std::pair<qsizetype, qsizetype>> repeats;
    size_t remaining = 0;
    for (qsizetype i = 0; i < ids.size(); ++i) {
        const auto hash = qHash(QStringView(ids[i]), seed);
        auto &entry = table[bucketFor(ids[i], hash)];
        if (entry.first) repeats.emplace_back(i, entry.first - 1);
        else { entry = {hash, i + 1}; ++remaining; }
    }
    std::vector<Pointer> pending{root};
    while (!pending.empty() && remaining) {
        Pointer node = pending.back(); pending.pop_back();
        const auto first = table[bucketFor(node->id, qHash(QStringView(node->id), seed))].first;
        if (first) {
            auto &slot = result[first - 1];
            if (!slot) { slot = node; --remaining; }
        }
        for (auto it = node->children.rbegin(); it != node->children.rend(); ++it) pending.push_back(it->get());
    }
    for (const auto &[repeat, first] : repeats) result[repeat] = result[first];
    std::erase(result, nullptr);
    return result;
}
template<class Pointer> std::vector<Pointer> findManyNodes(Pointer root, const QStringList &ids) {
    // Keep small lookups on Qt's table and bound the temporary table to 32 MiB.
    if (ids.size() >= 65536 && ids.size() <= 1048576) return findManyLarge(root, ids);
    std::vector<Pointer> result;
    result.reserve(ids.size());
    if (ids.size() <= 4) {
        for (const auto &id : ids) if (auto *node = root->find(id)) result.push_back(node);
        return result;
    }
    // Borrow IDs only for this call. Write matches straight into request order
    // instead of hashing every ID again after the tree walk. Repeated requests
    // refer to the first slot; repeated node IDs still use the first DFS match.
    QHash<QStringView, qsizetype> requested;
    requested.reserve(ids.size());
    std::vector<std::pair<qsizetype, qsizetype>> repeats;
    result.resize(ids.size());
    for (qsizetype i = 0; i < ids.size(); ++i) {
        auto &slot = requested[QStringView(ids[i])]; // zero means newly inserted
        if (slot) repeats.emplace_back(i, slot - 1);
        else slot = i + 1;
    }
    auto remaining = requested.size();
    std::vector<Pointer> pending{root};
    while (!pending.empty() && remaining) {
        Pointer node = pending.back(); pending.pop_back();
        const auto match = requested.constFind(QStringView(node->id));
        if (match != requested.cend()) {
            auto &slot = result[match.value() - 1];
            if (!slot) { slot = node; --remaining; }
        }
        for (auto it = node->children.rbegin(); it != node->children.rend(); ++it) pending.push_back(it->get());
    }
    for (const auto &[repeat, first] : repeats) result[repeat] = result[first];
    std::erase(result, nullptr); // Missing IDs are omitted without reordering.
    return result;
}
}
std::vector<Node *> Node::findMany(const QStringList &ids) { return findManyNodes(this, ids); }
std::vector<const Node *> Node::findMany(const QStringList &ids) const { return findManyNodes(this, ids); }

void Node::collect(std::vector<Node *> &out) {
    for (const auto &c : children) { out.push_back(c.get()); c->collect(out); }
}

bool Node::isAncestorOf(const Node *n) const {
    for (const Node *p = n ? n->parent : nullptr; p; p = p->parent) if (p == this) return true;
    return false;
}

QPainterPath Node::compoundPath() const {
    const Geometry::BoolOp op = compound == QLatin1String("minusFront") ? Geometry::BoolOp::MinusFront : compound == QLatin1String("intersect") ? Geometry::BoolOp::Intersect : compound == QLatin1String("exclude") ? Geometry::BoolOp::Exclude : Geometry::BoolOp::Unite;
    // A child's painted outline in this group's space; a plain group inside is the union of its leaves.
    std::function<QPainterPath(const Node *)> shapeOf = [&](const Node *c) -> QPainterPath {
        QPainterPath pp;
        if (c->isCompound() || !c->isContainer()) pp = c->paintPath();
        else for (const auto &g : c->children) { if (!g->visible) continue; const QPainterPath gp = shapeOf(g.get()); pp = pp.isEmpty() ? gp : Geometry::boolean(Geometry::BoolOp::Unite, pp, gp); }
        return QTransform(c->transform).map(pp);
    };
    QPainterPath acc;
    bool first = true;
    for (const auto &c : children) {
        if (!c->visible) continue;
        const QPainterPath cp = shapeOf(c.get());
        if (first) { acc = cp; first = false; continue; }
        acc = Geometry::boolean(op, acc, cp);
    }
    return acc;
}

QPainterPath Node::localPath() const {
    QPainterPath pp;
    if (!livePaintFace.isEmpty()) return LivePaint::facePath(this);
    if (isCompound()) return compoundPath();
    switch (type) {
    case NodeType::Rect:
        if (hasCustomCorners()) {
            const qreal uni = rx > 0 ? rx : ry;
            const bool anyArr = cornerRadii[0] > 1e-6 || cornerRadii[1] > 1e-6 || cornerRadii[2] > 1e-6 || cornerRadii[3] > 1e-6;
            const std::array<qreal, 4> rads = anyArr ? cornerRadii : std::array<qreal, 4>{uni, uni, uni, uni};
            pp = LiveCorners::applyToRect(rect, rads, cornerStyle);
        } else if (rx > 0 || ry > 0) pp.addRoundedRect(rect, rx > 0 ? rx : ry, ry > 0 ? ry : rx);
        else pp.addRect(rect);
        break;
    case NodeType::Ellipse:
        if (!isArc()) { pp.addEllipse(rect); break; }
        else {
            qreal sweep = std::fmod(arcEnd - arcStart, 360.0);
            if (sweep <= 0) sweep += 360;
            const bool slice = arcKind.isEmpty() || arcKind == QLatin1String("slice");
            if (slice) { pp.moveTo(rect.center()); pp.arcTo(rect, arcStart, sweep); pp.closeSubpath(); }
            else { pp.arcMoveTo(rect, arcStart); pp.arcTo(rect, arcStart, sweep); if (arcKind == QLatin1String("chord")) pp.closeSubpath(); }
        }
        break;
    case NodeType::Image: pp.addRect(rect); break;
    case NodeType::Line: pp.moveTo(p1); pp.lineTo(p2); break;
    case NodeType::Path: pp = path.toPainterPath(); break;
    case NodeType::Text: {
        if (text.text.isEmpty() && text.linkPrev.isEmpty()) break;   // a continuation frame draws the head's story
        pp = textLayout().outline;
        break;
    }
    case NodeType::Use: {
        UseDepthGuard guard;
        if (!guard.ok) break;
        const Document *doc = document();
        const Node *target = doc ? doc->useTarget(this) : nullptr;
        if (!target) break;
        // A symbol's content group carries no transform of its own; a cloned
        // tree element renders with its transform, exactly as SVG says.
        pp = doc->useTransform(this).map(target->transform.map(target->localPath()));
        break;
    }
    case NodeType::Layer:
    case NodeType::Group:
        if (isLiveBlend()) {
            if (const auto gen = LiveBlend::generated(this)) {
                for (const auto &c : gen->children) {
                    if (!c->visible) continue;
                    QPainterPath cp = c->localPath();
                    if (!cp.isEmpty()) pp.addPath(c->transform.map(cp));
                }
            }
            break;
        }
        if (isRepeat()) {
            QPainterPath base;
            for (const auto &c : children) {
                if (!c->visible) continue;
                QPainterPath cp = c->localPath();
                if (!cp.isEmpty()) base.addPath(c->transform.map(cp));
            }
            const QList<QTransform> xforms = LiveRepeat::transforms(this);
            for (const QTransform &t : xforms) {
                if (!base.isEmpty()) pp.addPath(t.map(base));
            }
            break;
        }
        for (const auto &c : children) {
            if (!c->visible) continue;
            QPainterPath cp = c->localPath();
            if (!cp.isEmpty()) pp.addPath(c->transform.map(cp));
        }
        break;
    case NodeType::Unknown: break;
    }
    pp.setFillRule(style.fillRule);
    return pp;
}

// The path an OnPath story follows, in this node's local space.
QPainterPath Node::textPathGeometry() const {
    if (detachedTextPath) return *detachedTextPath;
    if (text.kind != TextData::OnPath || text.pathRef.isEmpty()) return {};
    const Document *doc = document();
    const Node *p = nullptr;
    // A baseline may be a sibling inside a symbol or a detached stamp.
    // Prefer that tree before consulting document-wide definitions.
    for (const Node *scope = parent; scope && !p; scope = scope->parent) p = scope->find(text.pathRef);
    if (!p && doc) p = doc->findReferencedNode(text.pathRef);
    if (!p && doc) return worldTransform().inverted().map(doc->definitionPath(text.pathRef));
    if (!p || p == this) return {};
    return (p->worldTransform() * worldTransform().inverted()).map(p->localPath());
}

// Collect inflated outlines of visible wrap-enabled objects in `textNode`'s local space.
static QList<QPainterPath> wrapObstaclesFor(const Node *textNode) {
    QList<QPainterPath> out;
    if (!textNode || textNode->text.kind != TextData::Area || textNode->text.ignoreTextWrap) return out;
    const Document *doc = textNode->document();
    if (!doc || !doc->root() || !doc->hasTextWrapNodes()) return out;
    const QTransform textWorld = textNode->worldTransform();
    const QRectF textWorldBox = textWorld.mapRect(textNode->text.box);
    if (!textWorldBox.isValid() || textWorldBox.isEmpty()) return out;
    const QTransform invTextWorld = textWorld.inverted();
    // A wrap object that contains area text asks that text for its layout
    // while its outline is measured. That inner layout takes no obstacles,
    // so two such objects cannot wait on each other.
    static thread_local bool collecting = false;
    if (collecting) return out;
    collecting = true;
    struct Reset { ~Reset() { collecting = false; } } reset;

    std::function<void(const Node *)> walk = [&](const Node *n) {
        if (!n || !n->visible || n == textNode) return;
        if (n->textWrap && !n->isAncestorOf(textNode) && !textNode->isAncestorOf(n)) {
            const qreal pad = std::max<qreal>(0.0, n->textWrapOffset);
            const QRectF wb = n->worldBounds().adjusted(-pad, -pad, pad, pad);
            if (wb.intersects(textWorldBox)) {
                QPainterPath wp = n->worldPath();
                if (wp.isEmpty() && n->type == NodeType::Image) wp.addRect(n->worldTransform().mapRect(n->rect));
                if (!wp.isEmpty()) {
                    if (pad > 0.25) {
                        QPainterPathStroker stroker;
                        stroker.setWidth(pad * 2.0);
                        stroker.setJoinStyle(Qt::RoundJoin);
                        stroker.setCapStyle(Qt::RoundCap);
                        wp = wp.united(stroker.createStroke(wp));
                    }
                    out.append(invTextWorld.map(wp));
                }
            }
            return; // wrap group wraps as one obstacle
        }
        for (const auto &c : n->children) walk(c.get());
    };
    walk(doc->root());
    return out;
}

// A continuation frame lays out the head's story from where the frame
// before it stopped; the head's formatting travels with the story.
TextLayoutResult Node::textLayout() const {
    if (text.kind == TextData::OnPath) { const QPainterPath g = textPathGeometry(); return TextLayout::layout(text, &g); }
    if (text.kind == TextData::Area && !text.linkPrev.isEmpty()) {
        const Document *doc = document();
        const Node *head = this;
        int guard = 0;
        while (doc && !head->text.linkPrev.isEmpty() && guard++ < 64) { const Node *p = doc->find(head->text.linkPrev); if (!p || p->type != NodeType::Text) break; head = p; }
        if (head != this) {
            int start = 0;
            const Node *frame = head;
            guard = 0;
            while (frame && frame != this && guard++ < 64) {
                TextData td = head->text; td.box = frame->text.box; td.linkPrev.clear(); td.linkNext.clear();
                const auto obs = wrapObstaclesFor(frame);
                start = TextLayout::layout(td, nullptr, start, obs).consumed;
                frame = frame->text.linkNext.isEmpty() ? nullptr : doc->find(frame->text.linkNext);
            }
            TextData td = head->text; td.box = text.box; td.linkPrev.clear(); td.linkNext.clear();
            const auto obs = wrapObstaclesFor(this);
            TextLayoutResult r = TextLayout::layout(td, nullptr, start, obs);
            if (!text.linkNext.isEmpty()) r.overflow = false;   // what does not fit here goes on to the next frame
            return r;
        }
    }
    const auto obs = wrapObstaclesFor(this);
    TextLayoutResult r = TextLayout::layout(text, nullptr, 0, obs);
    if (text.kind == TextData::Area && !text.linkNext.isEmpty()) r.overflow = false;
    return r;
}

QTransform Node::worldTransform() const {
    QTransform t = transform;
    for (const Node *p = parent; p; p = p->parent) t = t * p->transform;
    return t;
}

QPainterPath Node::paintPath(QList<bool> *closedContours, QStringList *contourNames) const {
    if (closedContours) closedContours->clear();
    if (contourNames) contourNames->clear();
    QPainterPath source;
    if ((closedContours || contourNames) && type == NodeType::Path && !isCompound() && livePaintSource <= 0 && livePaintFace.isEmpty()) {
        source = path.toPainterPath(closedContours, contourNames);
        source.setFillRule(style.fillRule);
        // Reshaping effects produce their own topology. Do not attach the
        // original contour flags to their generated geometry.
        for (const auto &effect : style.effects)
            if (effect.enabled && Effects::isPath(effect.type)) {
                if (closedContours) closedContours->clear();
                if (contourNames) contourNames->clear();
                break;
            }
    } else source = livePaintSource > 0 ? LivePaint::boundaryPath(this) : localPath();
    return Effects::pathWithEffects(source, style.effects);
}

QPainterPath Node::worldPath() const { return worldTransform().map(paintPath()); }

QRectF Node::worldBounds() const { return worldPath().controlPointRect(); }

bool Node::effectivelyVisible() const {
    for (const Node *n = this; n; n = n->parent) if (!n->visible) return false;
    return true;
}

bool Node::effectivelyLocked() const {
    for (const Node *n = this; n; n = n->parent) if (n->locked) return true;
    return false;
}

QString Node::displayName() const {
    if (!name.isEmpty()) return name;
    if (type == NodeType::Text && !text.text.isEmpty()) return text.text.left(24);
    // An authored id ("sky", "logo-mark") is a name; a generated one is not.
    static const QRegularExpression generated(QStringLiteral("^(rect|ellipse|path|line|text|g|el|layer|image|artboard|use|symbol)\\d+$"));
    if (!id.isEmpty() && !generated.match(id).hasMatch()) return id;
    return nodeTypeName(type);
}

QString nodeTypeName(NodeType t) {
    switch (t) {
    case NodeType::Layer: return QStringLiteral("Layer");
    case NodeType::Group: return QStringLiteral("Group");
    case NodeType::Rect: return QStringLiteral("Rectangle");
    case NodeType::Ellipse: return QStringLiteral("Ellipse");
    case NodeType::Path: return QStringLiteral("Path");
    case NodeType::Line: return QStringLiteral("Line");
    case NodeType::Text: return QStringLiteral("Text");
    case NodeType::Image: return QStringLiteral("Image");
    case NodeType::Use: return QStringLiteral("Symbol");
    case NodeType::Unknown: return QStringLiteral("Element");
    }
    return QString();
}

QString svgTagFor(NodeType t) {
    switch (t) {
    case NodeType::Layer: case NodeType::Group: return QStringLiteral("g");
    case NodeType::Rect: return QStringLiteral("rect");
    case NodeType::Ellipse: return QStringLiteral("ellipse");
    case NodeType::Path: return QStringLiteral("path");
    case NodeType::Line: return QStringLiteral("line");
    case NodeType::Text: return QStringLiteral("text");
    case NodeType::Image: return QStringLiteral("image");
    case NodeType::Use: return QStringLiteral("use");
    case NodeType::Unknown: return QString();
    }
    return QString();
}

void BrushSpec::normalize() {
    auto bounded = [](qreal v, qreal lo, qreal hi, qreal fallback) { return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback; };
    size = bounded(size, 0.01, kind == QLatin1String("bristle") ? 200 : 100, 1);
    spacing = bounded(spacing, 0.05, 100, 1);
    if (!std::isfinite(rotation)) rotation = 0;
    sizeVariation = bounded(sizeVariation, 0, 1, 0);
    spacingVariation = bounded(spacingVariation, 0, 1, 0);
    scatter = bounded(scatter, 0, 5, 0);
    rotationVariation = bounded(rotationVariation, 0, 180, 0);
    seed = std::min(seed, quint32(0x7fffffff));
}

QString BrushSpec::toString() const {
    if (!isValid()) return QString();
    // Six significant digits can move the final stamp beyond an endpoint
    // on reopen. Retain placement precision without padding simple values.
    auto number = [](qreal value) { return QString::number(value, 'g', 15); };
    QString out = QStringLiteral("%1 %2 %3 %4 %5 %6 %7 %8").arg(kind, symbol.isEmpty() ? QStringLiteral("-") : symbol, number(size), number(spacing), number(rotation)).arg(along ? 1 : 0).arg(flip ? 1 : 0).arg(colorize.isEmpty() ? QStringLiteral("none") : colorize);
    // Keep the compact legacy form when variation is off.
    if (sizeVariation != 0 || spacingVariation != 0 || scatter != 0 || rotationVariation != 0 || seed != 1)
        out += QStringLiteral(" %1 %2 %3 %4 %5").arg(number(sizeVariation), number(spacingVariation), number(scatter), number(rotationVariation)).arg(seed);
    return out;
}
BrushSpec BrushSpec::fromString(const QString &in) {
    BrushSpec b;
    QStringList w = in.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (w.size() < 2) return b;
    const bool bristle = w[0] == QLatin1String("bristle");
    // A bristle brush may be stored with an empty symbol token, which
    // moves every later field one place to the left.
    if (bristle && w[1] != QLatin1String("-")) w.insert(1, QStringLiteral("-"));
    b.kind = w[0]; b.symbol = w[1] == QLatin1String("-") ? QString() : w[1];
    if (!bristle && b.kind != QLatin1String("scatter") && b.kind != QLatin1String("art") && b.kind != QLatin1String("pattern")) return BrushSpec();
    if (!bristle && b.symbol.isEmpty()) return BrushSpec();
    if (w.size() > 2) b.size = std::clamp(w[2].toDouble(), 0.01, bristle ? 200.0 : 100.0);
    if (w.size() > 3) b.spacing = std::clamp(w[3].toDouble(), 0.05, 100.0);
    if (w.size() > 4) b.rotation = w[4].toDouble();
    if (w.size() > 5) b.along = w[5] != QLatin1String("0");
    if (w.size() > 6) b.flip = w[6] == QLatin1String("1");
    if (w.size() > 7 && (w[7] == QLatin1String("tints") || w[7] == QLatin1String("hue"))) b.colorize = w[7];
    if (w.size() > 8) b.sizeVariation = w[8].toDouble();
    if (w.size() > 9) b.spacingVariation = w[9].toDouble();
    if (w.size() > 10) b.scatter = w[10].toDouble();
    if (w.size() > 11) b.rotationVariation = w[11].toDouble();
    if (w.size() > 12) { bool ok = false; const qint64 value = w[12].toLongLong(&ok); if (ok) b.seed = quint32(std::clamp<qint64>(value, 0, 0x7fffffff)); }
    b.normalize();
    return b;
}

// "pos align leader" — the leader as hex code points so any character survives the attribute.
QString TabStop::toString() const {
    QString lead;
    for (const QChar &ch : leader) lead += QString::number(ch.unicode(), 16) + QLatin1Char('.');
    if (lead.endsWith(QLatin1Char('.'))) lead.chop(1);
    return QStringLiteral("%1 %2 %3").arg(formatNumber(pos), align.isEmpty() ? QStringLiteral("left") : align, lead.isEmpty() ? QStringLiteral("-") : lead);
}
TabStop TabStop::fromString(const QString &in) {
    TabStop t;
    const QStringList w = in.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (w.isEmpty()) return t;
    t.pos = std::max<qreal>(0, w[0].toDouble());
    if (w.size() > 1 && (w[1] == QLatin1String("left") || w[1] == QLatin1String("center") || w[1] == QLatin1String("right") || w[1] == QLatin1String("decimal"))) t.align = w[1];
    if (w.size() > 2 && w[2] != QLatin1String("-")) for (const QString &cp : w[2].split(QLatin1Char('.'), Qt::SkipEmptyParts)) { bool ok = false; const uint u = cp.toUInt(&ok, 16); if (ok && u > 0) t.leader += QChar(u); }
    return t;
}
