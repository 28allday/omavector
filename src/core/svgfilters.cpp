#include "svgfilters.h"
#include "document.h"
#include "node.h"
#include "svgio.h"
#include "readbudget.h"
#include "color/colorpipeline.h"
#include <QBuffer>
#include <QPainter>
#include <QCache>
#include <QDataStream>
#include <QRegularExpression>
#include <QSet>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>
#include <cmath>
#include <optional>
#include <stdexcept>
// Qt's convenience macros collide with GObject and Skia's SVG headers.
#undef signals
#undef slots
#undef foreach
#include <librsvg/rsvg.h>
#include <cairo.h>
#ifdef HAVE_SKIA
#include "include/core/SkCanvas.h"
#include "include/core/SkColorFilter.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPixmap.h"
#include "include/core/SkStream.h"
#include "include/core/SkSurface.h"
#include "include/core/SkShader.h"
#include "include/effects/SkImageFilters.h"
#include "modules/svg/include/SkSVGDOM.h"
#include "modules/svg/include/SkSVGFilter.h"
#include "modules/svg/include/SkSVGFe.h"
#include "modules/svg/include/SkSVGFilterContext.h"
#include "modules/svg/include/SkSVGRenderContext.h"
#endif

namespace {
struct Definition { QString xml; QMap<QString, QString> attrs; bool gpu = true; };
using Definitions = QMap<QString, Definition>;
QString escape(const QString &s) { return SvgIo::escapeXml(s, true); }
QString number(qreal v) { return QString::number(v, 'g', 16); }
QMap<QString, QString> attributes(const QXmlStreamAttributes &attrs) {
    QMap<QString, QString> out;
    for (const auto &a : attrs) out[a.qualifiedName().toString()] = a.value().toString();
    for (const auto &part : out.value("style").split(';')) {
        const int colon = part.indexOf(':');
        if (colon > 0) out[part.left(colon).trimmed()] = part.mid(colon+1).trimmed();
    }
    return out;
}
const Definitions &definitions(const Document &doc) {
    static thread_local QCache<QString, Definitions> cache(8192);
    const QString body = doc.defsXml + doc.preservedTopLevel.join(QString());
    const QString key = body + QChar(0x1f) + doc.rootAttrs.value("color-interpolation-filters")
        + QChar(0x1f) + doc.rootAttrs.value("style");
    if (auto *found = cache.object(key)) return *found;
    auto result = std::make_unique<Definitions>();
    QString head = "<defs xmlns='http://www.w3.org/2000/svg'";
    for (auto it = doc.namespaces.cbegin(); it != doc.namespaces.cend(); ++it)
        if (!it.key().isEmpty()) head += " xmlns:" + it.key() + "=\"" + escape(it.value()) + "\"";
    QXmlStreamReader reader(head + ">" + body + "</defs>");
    static const QSet<QString> supported{"filter", "feBlend", "feColorMatrix", "feComponentTransfer",
        "feFuncR", "feFuncG", "feFuncB", "feFuncA", "feComposite", "feDiffuseLighting", "feDistantLight",
        "fePointLight", "feSpotLight", "feDisplacementMap", "feFlood", "feGaussianBlur", "feMerge",
        "feMergeNode", "feMorphology", "feOffset", "feSpecularLighting", "feTurbulence",
        "feDropShadow", "feTile", "feConvolveMatrix"};
    const auto interpolation = [](QMap<QString, QString> attrs, const QString &parent) {
        for (const auto &part : attrs.value("style").split(';')) {
            const int colon = part.indexOf(':');
            if (colon > 0) attrs[part.left(colon).trimmed()] = part.mid(colon+1).trimmed();
        }
        const QString value = attrs.value("color-interpolation-filters");
        return value == "sRGB" || value == "linearRGB" ? value : value == "initial" ? QStringLiteral("linearRGB") : parent;
    };
    QStringList inherited{interpolation(doc.rootAttrs, QStringLiteral("linearRGB"))};
    while (!reader.atEnd()) {
        ReadBudget::checkpoint(); reader.readNext();
        if (reader.isEndElement()) { if (inherited.size() > 1) inherited.removeLast(); continue; }
        if (!reader.isStartElement()) continue;
        if (reader.name() != QLatin1String("filter")) {
            inherited.append(interpolation(attributes(reader.attributes()), inherited.last()));
            continue;
        }
        Definition def; def.attrs = attributes(reader.attributes());
        def.attrs["color-interpolation-filters"] = interpolation(def.attrs, inherited.last());
        QXmlStreamWriter writer(&def.xml);
        int depth = 0, count = 0;
        do {
            if (reader.isStartElement()) {
                if (++count > 512 || ++depth > 32) throw std::runtime_error("SVG filter exceeds the primitive budget");
                const auto attrs = attributes(reader.attributes());
                def.gpu &= supported.contains(reader.name().toString());
                for (const auto &key : {"in", "in2"})
                    if (attrs.value(key).startsWith("Background") || attrs.value(key).endsWith("Paint")) def.gpu = false;
                // Filters referring to another definition need the full document resolver.
                if (attrs.contains("href") || attrs.contains("xlink:href")) def.gpu = false;
                if (attrs.contains("kernelUnitLength")) def.gpu = false;
            }
            if (reader.isStartElement() && depth == 1) {
                writer.writeStartElement("filter"); writer.writeDefaultNamespace("http://www.w3.org/2000/svg");
                for (auto ns = doc.namespaces.cbegin(); ns != doc.namespaces.cend(); ++ns)
                    if (!ns.key().isEmpty()) writer.writeNamespace(ns.value(), ns.key());
                for (auto a = def.attrs.cbegin(); a != def.attrs.cend(); ++a)
                    if (a.key() != "style") writer.writeAttribute(a.key(), a.value());
            } else writer.writeCurrentToken(reader);
            if (reader.isEndElement()) --depth;
            if (!depth) break;
            reader.readNext();
        } while (!reader.atEnd());
        if (!def.attrs.value("id").isEmpty()) result->insert(def.attrs.value("id"), def);
    }
    // Keep at least this entry alive even when a unusually large defs block is encountered.
    const int cost = std::min(8192, std::max(1, int(body.size()/512)));
    auto *stored = result.release(); cache.insert(key, stored, cost); return *stored;
}
qreal length(const QString &s, qreal fallback, qreal extent, bool fraction) {
    if (s.isEmpty()) return fallback;
    static const QRegularExpression re("^\\s*([+-]?(?:[0-9]*\\.)?[0-9]+(?:[eE][+-]?[0-9]+)?)\\s*(%|px|pt|pc|in|cm|mm)?\\s*$");
    const auto m = re.match(s); if (!m.hasMatch()) return fallback;
    const qreal n = m.captured(1).toDouble(); const QString unit = m.captured(2);
    const qreal factor = unit == "%" ? extent/100 : fraction ? extent : unit == "pt" ? 96./72 : unit == "pc" ? 16 : unit == "in" ? 96 : unit == "cm" ? 96/2.54 : unit == "mm" ? 96/25.4 : 1;
    return std::isfinite(n*factor) ? n*factor : fallback;
}
// Adjustments for librsvg, which filters an image covering the padded layer
// rather than the object itself, and differs from Chrome and Skia:
// - an objectBoundingBox region would be measured from that image, so the
//   region resolved for the object is given in user space instead;
// - librsvg applies lighting-color as if it were already in the primitive's
//   colour space. Chrome and Skia convert it to linearRGB first, so it is
//   given the linear value wherever a lighting primitive works in linearRGB;
// - librsvg clips a primitive's input to the primitive's subregion, while
//   Chrome clips only its result. The subregion moves to a zero offset that
//   follows the primitive. Generators keep theirs: it is what they fill.
QString librsvgGraph(const SvgFilters::Request &r) {
    QXmlStreamReader reader(r.xml); QString xml; QXmlStreamWriter writer(&xml);
    static const QSet<QString> sampling{"feGaussianBlur", "feMorphology", "feConvolveMatrix", "feDiffuseLighting",
        "feSpecularLighting", "feDisplacementMap", "feOffset", "feDropShadow", "feComposite", "feBlend", "feMerge"};
    static const QStringList geometry{"x", "y", "width", "height"};
    struct Clip { QMap<QString, QString> attrs; };
    QList<std::optional<Clip>> clips; QStringList spaces; int serial = 0;
    const auto linear = [](qreal c) { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isStartDocument() || reader.isEndDocument()) continue;
        if (reader.isEndElement()) {
            writer.writeCurrentToken(reader);
            if (!spaces.isEmpty()) spaces.removeLast();
            if (!clips.isEmpty()) if (const auto clip = clips.takeLast()) {
                writer.writeEmptyElement("feOffset");
                for (auto a = clip->attrs.cbegin(); a != clip->attrs.cend(); ++a) writer.writeAttribute(a.key(), a.value());
            }
            continue;
        }
        if (!reader.isStartElement()) { writer.writeCurrentToken(reader); continue; }
        const auto attrs = attributes(reader.attributes());
        const QString own = attrs.value("color-interpolation-filters");
        spaces.append(own == "sRGB" || own == "linearRGB" ? own : spaces.isEmpty() ? QStringLiteral("linearRGB") : spaces.last());
        const QString name = reader.name().toString();
        QMap<QString, QString> replace; QSet<QString> drop; std::optional<Clip> clip;
        if (spaces.size() == 1 && name == "filter" && attrs.value("filterUnits") != "userSpaceOnUse" && r.region.isValid()) {
            replace = {{"filterUnits", "userSpaceOnUse"}, {"x", number(r.region.x())}, {"y", number(r.region.y())},
                       {"width", number(r.region.width())}, {"height", number(r.region.height())}};
        }
        if (spaces.size() == 2 && sampling.contains(name) && std::any_of(geometry.cbegin(), geometry.cend(), [&](const QString &k) { return attrs.contains(k); })) {
            Clip c; c.attrs = {{"dx", "0"}, {"dy", "0"}, {"color-interpolation-filters", spaces.last()}};
            const QString unclipped = "ov-unclipped-" + QString::number(serial++);
            c.attrs["in"] = unclipped; replace["result"] = unclipped;
            if (attrs.contains("result")) c.attrs["result"] = attrs.value("result");
            for (const auto &k : geometry) if (attrs.contains(k)) { c.attrs[k] = attrs.value(k); drop.insert(k); }
            clip = c;
        }
        const QColor color(attrs.value("lighting-color"));
        if ((name == "feDiffuseLighting" || name == "feSpecularLighting") && spaces.last() == "linearRGB" && color.isValid()) {
            const auto percent = [&](qreal c) { return QString::number(100 * linear(c), 'f', 6) + '%'; };
            replace["lighting-color"] = "rgb(" + percent(color.redF()) + "," + percent(color.greenF()) + "," + percent(color.blueF()) + ")";
        }
        clips.append(clip);
        writer.writeStartElement(reader.qualifiedName().toString());
        for (const auto &ns : reader.namespaceDeclarations())
            ns.prefix().isEmpty() ? writer.writeDefaultNamespace(ns.namespaceUri().toString()) : writer.writeNamespace(ns.namespaceUri().toString(), ns.prefix().toString());
        for (const auto &a : reader.attributes()) {
            const QString key = a.qualifiedName().toString();
            if (drop.contains(key) || replace.contains(key)) continue;
            if (key != "style" || replace.isEmpty()) { writer.writeAttribute(key, a.value().toString()); continue; }
            QStringList kept;   // a replaced property must not return through style
            for (const auto &part : a.value().toString().split(';'))
                if (const QString property = part.section(':', 0, 0).trimmed(); !property.isEmpty() && !replace.contains(property)) kept << part;
            if (!kept.isEmpty()) writer.writeAttribute(key, kept.join(';'));
        }
        for (auto a = replace.cbegin(); a != replace.cend(); ++a) writer.writeAttribute(a.key(), a.value());
    }
    if (reader.hasError()) throw std::runtime_error(("Cannot read SVG filter: " + reader.errorString()).toStdString());
    return xml;
}
QString wrapper(const SvgFilters::Request &r, bool librsvg = false) {
    return "<svg xmlns='http://www.w3.org/2000/svg' xmlns:xlink='http://www.w3.org/1999/xlink' width='" + number(r.viewport.width())
        + "' height='" + number(r.viewport.height()) + "'><defs>" + (librsvg ? librsvgGraph(r) : QString::fromUtf8(r.xml)) + "</defs>";
}
}
SvgFilters::Request SvgFilters::forNode(const Node *node) {
    const QString ref = node->extraAttrs.value("filter").trimmed();
    const Document *doc = node->document();
    if (!doc || ref.isEmpty() || ref == "none") return {};
    static const QRegularExpression iri("^url\\(\\s*['\"]?#([^'\"\\s)]+)['\"]?\\s*\\)$");
    const auto match = iri.match(ref); if (!match.hasMatch()) return {};
    const auto &defs = definitions(*doc); const auto it = defs.constFind(match.captured(1));
    if (it == defs.cend()) return {};
    Request r; r.bounds = node->localPath().boundingRect(); r.viewport = doc->artboardsBounds().size(); r.gpu = it->gpu;
    const bool box = it->attrs.value("filterUnits") != "userSpaceOnUse";
    const qreal w = box ? r.bounds.width() : r.viewport.width(), h = box ? r.bounds.height() : r.viewport.height();
    const qreal x = length(it->attrs.value("x"), -.1*w, w, box) + (box ? r.bounds.x() : 0);
    const qreal y = length(it->attrs.value("y"), -.1*h, h, box) + (box ? r.bounds.y() : 0);
    r.region = QRectF(x, y, length(it->attrs.value("width"), 1.2*w, w, box), length(it->attrs.value("height"), 1.2*h, h, box));
    // Use a private ID in the standalone graph; input XML stays untouched.
    QXmlStreamReader reader(it->xml); QString xml; QXmlStreamWriter writer(&xml); bool root = true;
    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isStartDocument() || reader.isEndDocument()) continue;
        if (reader.isStartElement() && root) {
            root = false; writer.writeStartElement("filter"); writer.writeDefaultNamespace("http://www.w3.org/2000/svg");
            for (const auto &ns : reader.namespaceDeclarations()) if (!ns.prefix().isEmpty()) writer.writeNamespace(ns.namespaceUri().toString(), ns.prefix().toString());
            for (const auto &a : reader.attributes()) if (a.name() != "id") writer.writeAttribute(a.qualifiedName().toString(), a.value().toString());
            writer.writeAttribute("id", "ov-filter");
            if (!it->attrs.contains("color-interpolation-filters")) writer.writeAttribute("color-interpolation-filters", doc->rootAttrs.value("color-interpolation-filters", "linearRGB"));
        } else writer.writeCurrentToken(reader);
    }
    if (reader.hasError()) throw std::runtime_error(("Cannot read SVG filter: " + reader.errorString()).toStdString());
    r.xml = xml.toUtf8(); return r;
}
#ifdef HAVE_SKIA
sk_sp<SkImageFilter> SvgFilters::compile(const Request &r, const QTransform &layer) {
    if (!r.active() || !r.gpu) return {};
    // Only feTile depends on the drawing matrix; other graphs share one entry.
    const bool tiles = r.xml.contains("feTile");
    QByteArray key = r.xml; QDataStream serial(&key, QIODevice::Append); serial << r.bounds << r.viewport;
    if (tiles) serial << layer;
    static thread_local QCache<QByteArray, sk_sp<SkImageFilter>> cache(64);
    if (auto *hit = cache.object(key)) return *hit;
    struct Primitive { QString tag, id; QMap<QString, QString> attrs; };
    QList<Primitive> primitives;
    QString normalized; QXmlStreamWriter writer(&normalized); QXmlStreamReader reader(r.xml);
    int depth = 0;
    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isStartElement()) {
            ++depth; QString tag = reader.name().toString();
            auto attrs = attributes(reader.attributes());
            if (depth == 2) {
                const QString id = "ov-primitive-" + QString::number(primitives.size());
                primitives.append({tag, id, attrs}); attrs["id"] = id;
                // These operations use the generic SVG input/region resolver,
                // then their native Skia filter below.
                if (tag == "feDropShadow" || tag == "feConvolveMatrix" || tag == "feTile") tag = "feOffset";
            }
            writer.writeStartElement(tag);
            if (depth == 1) writer.writeDefaultNamespace("http://www.w3.org/2000/svg");
            for (auto a = attrs.cbegin(); a != attrs.cend(); ++a) if (a.key() != "style") writer.writeAttribute(a.key(), a.value());
        } else if (reader.isEndElement()) { writer.writeEndElement(); --depth; }
    }
    Request parsed = r; parsed.xml = normalized.toUtf8();
    const QString target = "<rect id='ov-source' x='" + number(r.bounds.x()) + "' y='" + number(r.bounds.y())
        + "' width='" + number(r.bounds.width()) + "' height='" + number(r.bounds.height()) + "'/></svg>";
    const QByteArray xml = (wrapper(parsed) + target).toUtf8();
    SkMemoryStream stream(xml.constData(), size_t(xml.size()));
    const auto dom = SkSVGDOM::MakeFromStream(stream);
    if (!dom) throw std::runtime_error("Cannot parse SVG filter graph");
    const auto *filter = dom->findNodeById("ov-filter"), *source = dom->findNodeById("ov-source");
    if (!filter || !source || (*filter)->tag() != SkSVGTag::kFilter) throw std::runtime_error("Invalid SVG filter graph");
    SkCanvas canvas(1, 1); const SkSVGIDMapper ids;
    const sk_sp<SkFontMgr> fonts; const sk_sp<skresources::ResourceProvider> resources; const sk_sp<SkShapers::Factory> shaper;
    SkSVGLengthContext lengths(SkSize::Make(r.viewport.width(), r.viewport.height()), 96);
    const SkSVGPresentationContext presentation;
    SkSVGRenderContext outer(&canvas, fonts, resources, ids, lengths, presentation, {nullptr, nullptr}, shaper);
    SkSVGRenderContext context(outer, source->get());
    const auto *svgFilter = static_cast<const SkSVGFilter *>(filter->get());
    svgFilter->applyProperties(&context);
    const SkRect region = SkRect::MakeXYWH(r.region.x(), r.region.y(), r.region.width(), r.region.height());
    SkSVGFilterContext graph(region, svgFilter->getPrimitiveUnits());
    sk_sp<SkImageFilter> result;
    SkSVGColorspace space = SkSVGColorspace::kSRGB;
    for (const auto &primitive : primitives) {
        const auto *entry = dom->findNodeById(primitive.id.toUtf8().constData());
        if (!entry || !SkSVGFe::IsFilterEffect(*entry)) throw std::runtime_error("Cannot compile SVG filter primitive");
        const auto *fe = static_cast<const SkSVGFe *>(entry->get());
        SkSVGRenderContext local(context); fe->applyProperties(&local);
        space = fe->resolveColorspace(local, graph);
        const auto &a = primitive.attrs;
        SkRect subregion = fe->resolveFilterSubregion(local, graph);
        const auto units = local.transformForCurrentOBB(svgFilter->getPrimitiveUnits());
        auto value = [&](const char *key, qreal fallback) { bool ok = false; const qreal v = a.value(key).toDouble(&ok); return ok && std::isfinite(v) ? v : fallback; };
        auto pair = [&](const char *key, qreal fallback) {
            const auto parts = a.value(key).split(QRegularExpression("[\\s,]+"), Qt::SkipEmptyParts);
            return QPointF(parts.isEmpty() ? fallback : parts[0].toDouble(), parts.size() > 1 ? parts[1].toDouble() : parts.isEmpty() ? fallback : parts[0].toDouble());
        };
        auto color = [&](const char *key, const char *fallback, const char *opacity) {
            auto paint = Paint::fromSvg(a.value(key, fallback)); QColor c = paint.color;
            if (!c.isValid()) c = Qt::black;
            c.setAlphaF(std::clamp(c.alphaF() * paint.opacity * value(opacity, 1), qreal(0), qreal(1)));
            if (space == SkSVGColorspace::kLinearRGB) c = OmaColor::linearColor(c, "sRGB");
            return SkColor4f{float(c.redF()), float(c.greenF()), float(c.blueF()), float(c.alphaF())};
        };
        if (primitive.tag == "feFlood") {
            // Skia's SVG flood emits encoded RGB but labels it as the current
            // filter space. Supply the correct components explicitly.
            result = SkImageFilters::Shader(SkShaders::Color(color("flood-color", "black", "flood-opacity"), nullptr), subregion);
        } else if (primitive.tag == "feDropShadow") {
            const auto sigma = pair("stdDeviation", 2);
            result = SkImageFilters::DropShadow(value("dx", 2)*units.scale.x, value("dy", 2)*units.scale.y,
                std::max(0., sigma.x()*units.scale.x), std::max(0., sigma.y()*units.scale.y),
                color("flood-color", "black", "flood-opacity"), nullptr, graph.resolveInput(local, fe->getIn(), space), subregion);
        } else if (primitive.tag == "feTile") {
            // feTile's default output covers the whole filter region, while
            // its input subregion specifies the repeated cell.
            if (!a.contains("x")) subregion.fLeft = region.fLeft;
            if (!a.contains("y")) subregion.fTop = region.fTop;
            if (!a.contains("width")) subregion.fRight = subregion.fLeft + region.width();
            if (!a.contains("height")) subregion.fBottom = subregion.fTop + region.height();
            const SkRect cell = graph.filterPrimitiveSubregion(fe->getIn());
            auto input = graph.resolveInput(local, fe->getIn(), space);
            // Skia repeats whole layer pixels, so a cell spanning a fractional
            // number of them tiles with a rounded period and the copies drift.
            // Fit the cell to whole pixels of Skia's layer space, tile there
            // and scale back. That space is the drawing matrix when it only
            // scales and translates, otherwise just its scale factors.
            QTransform space = layer;
            if (layer.type() > QTransform::TxScale && layer.isAffine()) {
                SkSize scale;
                const SkMatrix ctm = SkMatrix::MakeAll(layer.m11(), layer.m21(), layer.dx(), layer.m12(), layer.m22(), layer.dy(), 0, 0, 1);
                space = ctm.decomposeScale(&scale, nullptr) ? QTransform::fromScale(scale.width(), scale.height()) : QTransform(0, 0, 0, 0, 0, 0);
            }
            const bool aligned = space.type() <= QTransform::TxScale && space.m11() > 0 && space.m22() > 0;
            SkMatrix fit = SkMatrix::I();
            if (aligned && !cell.isEmpty()) {
                const auto axis = [](qreal s, qreal o, qreal start, qreal size, SkScalar &k, SkScalar &b) {
                    const qreal width = std::max<qreal>(1, std::round(s * size)), left = std::round(s * start + o);
                    k = SkScalar(width / (s * size)); b = SkScalar((left - o) / s - k * start);
                };
                SkScalar kx, bx, ky, by;
                axis(space.m11(), space.dx(), cell.left(), cell.width(), kx, bx);
                axis(space.m22(), space.dy(), cell.top(), cell.height(), ky, by);
                fit = SkMatrix::MakeAll(kx, 0, bx, 0, ky, by, 0, 0, 1);
            }
            SkMatrix back;
            if (fit.isIdentity() || !fit.invert(&back)) {
                result = SkImageFilters::Tile(cell, subregion, std::move(input));
            } else {
                // The fitted cell lies on whole pixels; widen it by a sliver so
                // Skia's inward rounding keeps every one of them.
                SkRect fitted = fit.mapRect(cell);
                fitted.outset(SkScalar(1e-3 / space.m11()), SkScalar(1e-3 / space.m22()));
                const SkSamplingOptions linear(SkFilterMode::kLinear);
                auto tiled = SkImageFilters::Tile(fitted, fit.mapRect(subregion), SkImageFilters::MatrixTransform(fit, linear, std::move(input)));
                result = SkImageFilters::Crop(subregion, SkTileMode::kDecal, SkImageFilters::MatrixTransform(back, linear, std::move(tiled)));
            }
        } else if (primitive.tag == "feConvolveMatrix") {
            const auto order = pair("order", 3);
            const int w = int(order.x()), h = int(order.y());
            const auto values = a.value("kernelMatrix").split(QRegularExpression("[\\s,]+"), Qt::SkipEmptyParts);
            if (w < 1 || h < 1 || w > 25 || h > 25 || values.size() != w*h) throw std::runtime_error("SVG convolution needs a valid kernel of at most 25 by 25");
            std::vector<float> kernel; qreal sum = 0;
            for (auto it = values.crbegin(); it != values.crend(); ++it) { bool ok; const float v = it->toFloat(&ok); if (!ok || !std::isfinite(v)) throw std::runtime_error("Invalid SVG convolution kernel"); kernel.push_back(v); sum += v; }
            const qreal divisor = value("divisor", sum == 0 ? 1 : sum);
            if (divisor == 0) throw std::runtime_error("SVG convolution divisor cannot be zero");
            const int x = int(value("targetX", w/2)), y = int(value("targetY", h/2));
            if (x < 0 || y < 0 || x >= w || y >= h) throw std::runtime_error("SVG convolution target is outside the kernel");
            const auto edge = a.value("edgeMode", "duplicate");
            result = SkImageFilters::MatrixConvolution(SkISize::Make(w, h), kernel.data(), 1/divisor, value("bias", 0), SkIPoint::Make(w-1-x, h-1-y),
                edge == "none" ? SkTileMode::kDecal : edge == "wrap" ? SkTileMode::kRepeat : SkTileMode::kClamp,
                a.value("preserveAlpha") != "true", graph.resolveInput(local, fe->getIn(), space), subregion);
        } else {
            if (space == SkSVGColorspace::kLinearRGB && (primitive.tag == "feDiffuseLighting" || primitive.tag == "feSpecularLighting")) {
                QColor light = Paint::fromSvg(a.value("lighting-color", "white")).color;
                if (!light.isValid()) light = Qt::white;
                light = OmaColor::linearColor(light, "sRGB");
                (*entry)->setAttribute("lighting-color", light.name(QColor::HexRgb).toUtf8().constData());
            }
            result = fe->makeImageFilter(local, graph);
        }
        if (!subregion.intersect(region)) subregion = SkRect::MakeEmpty();
        result = subregion.isEmpty() ? SkImageFilters::Empty() : SkImageFilters::Crop(subregion, SkTileMode::kDecal, result);
        if (!fe->getResult().isEmpty()) graph.registerResult(fe->getResult(), result, subregion, space);
        graph.setPreviousResult(result, subregion, space);
    }
    if (space == SkSVGColorspace::kLinearRGB) result = SkImageFilters::ColorFilter(SkColorFilters::LinearToSRGBGamma(), result);
    result = SkImageFilters::Crop(region, SkTileMode::kDecal, result);
    cache.insert(key, new sk_sp<SkImageFilter>(result)); return result;
}
void SvgFilters::draw(SkCanvas *canvas, sk_sp<SkImage> image, const Request &r, const QTransform &matrix) {
    SkPaint paint; paint.setImageFilter(compile(r, matrix));
    canvas->save();
    canvas->setMatrix(SkMatrix::MakeAll(matrix.m11(), matrix.m21(), matrix.m31(), matrix.m12(), matrix.m22(), matrix.m32(), matrix.m13(), matrix.m23(), matrix.m33()));
    canvas->saveLayer(nullptr, &paint);
    canvas->resetMatrix();
    canvas->drawImage(image, 0, 0, SkSamplingOptions());
    canvas->restore(); canvas->restore();
}
#endif
QImage SvgFilters::apply(const QImage &source, const Request &r, const QTransform &matrix) {
    const qreal dpr = source.devicePixelRatio();
#ifdef HAVE_SKIA
    if (r.gpu) {
        QImage input = OmaColor::toPaintFormat(source), output(input.size(), input.format());
        if (output.isNull()) throw std::runtime_error("Cannot allocate SVG filter output");
        output.fill(Qt::transparent); output.setDevicePixelRatio(dpr);
        const auto info = SkImageInfo::Make(input.width(), input.height(), kRGBA_F32_SkColorType, kPremul_SkAlphaType);
        const auto image = SkImages::RasterFromPixmapCopy(SkPixmap(info, input.constBits(), input.bytesPerLine()));
        const auto surface = SkSurfaces::WrapPixels(info, output.bits(), output.bytesPerLine());
        if (!image || !surface) throw std::runtime_error("Cannot allocate SVG filter surface");
        draw(surface->getCanvas(), image, r, matrix); return output;
    }
#endif
    // librsvg filters along device axes: blur deviations and light directions
    // do not turn with rotated, skewed or mirrored content. Filter an
    // axis-aligned copy of the object's space at the same scale instead, and
    // draw the result back through the remaining transform.
    if (matrix.isAffine() && (std::abs(matrix.m12()) > 1e-9 || std::abs(matrix.m21()) > 1e-9 || matrix.m11() < 0 || matrix.m22() < 0)) {
        bool invertible; const QTransform toLocal = matrix.inverted(&invertible);
        if (!invertible) return source;
        const qreal sx = std::hypot(matrix.m11(), matrix.m12()), sy = std::hypot(matrix.m21(), matrix.m22());
        const QRectF local = toLocal.mapRect(QRectF(QPointF(), QSizeF(source.size())));
        const QSize size(std::max(1, int(std::ceil(local.width() * sx))), std::max(1, int(std::ceil(local.height() * sy))));
        if (qint64(size.width()) * size.height() > qint64(4) * std::max(1, source.width()) * std::max(1, source.height()) + 4096)
            throw std::runtime_error("SVG filter layer is too large to straighten");
        const QTransform localToAligned = QTransform::fromTranslate(-local.x(), -local.y()) * QTransform::fromScale(sx, sy);
        QImage aligned(size, QImage::Format_RGBA64_Premultiplied);
        if (aligned.isNull()) throw std::runtime_error("Cannot allocate SVG filter layer");
        aligned.fill(Qt::transparent);
        QImage input = source; input.setDevicePixelRatio(1);
        { QPainter p(&aligned); p.setRenderHint(QPainter::SmoothPixmapTransform); p.setTransform(toLocal * localToAligned); p.drawImage(QPointF(), input); }
        QImage filtered = apply(aligned, r, localToAligned); filtered.setDevicePixelRatio(1);
        QImage output(source.size(), QImage::Format_ARGB32_Premultiplied);
        if (output.isNull()) throw std::runtime_error("Cannot allocate SVG filter output");
        output.fill(Qt::transparent);
        { QPainter p(&output); p.setRenderHint(QPainter::SmoothPixmapTransform); p.setTransform(localToAligned.inverted() * matrix); p.drawImage(QPointF(), filtered); }
        output.setDevicePixelRatio(dpr); return output;
    }
    // Primitives outside Skia's SVG subset use librsvg for this bounded layer.
    // No external URLs are resolved: SourceGraphic is the renderer's own image.
    QImage input = source.convertToFormat(QImage::Format_RGBA64); QByteArray png; QBuffer buffer(&png); buffer.open(QIODevice::WriteOnly);
    if (!input.save(&buffer, "PNG")) throw std::runtime_error("Cannot encode SVG filter source");
    bool invertible; const QTransform inverse = matrix.inverted(&invertible);
    if (!invertible) return source;
    auto transform = [](const QTransform &m) { return "matrix(" + number(m.m11()) + " " + number(m.m12()) + " " + number(m.m21()) + " " + number(m.m22()) + " " + number(m.dx()) + " " + number(m.dy()) + ")"; };
    const QString body = "<g transform='" + transform(matrix) + "'><g filter='url(#ov-filter)'>"
        "<image x='0' y='0' width='" + number(source.width()) + "' height='" + number(source.height()) + "' transform='" + transform(inverse)
        + "' xlink:href='data:image/png;base64," + QString::fromLatin1(png.toBase64()) + "'/></g></g></svg>";
    // The root viewport controls percentage lengths. Render into its pixel region
    // without asking librsvg to rescale that viewport to the layer dimensions.
    const QByteArray xml = (wrapper(r, true) + body).toUtf8(); GError *error = nullptr;
    RsvgHandle *handle = rsvg_handle_new_from_data(reinterpret_cast<const guint8 *>(xml.constData()), xml.size(), &error);
    if (!handle) { const QString message = error ? QString::fromUtf8(error->message) : "Cannot parse SVG filter"; if (error) g_error_free(error); throw std::runtime_error(message.toStdString()); }
    QImage output(source.size(), QImage::Format_ARGB32_Premultiplied); output.fill(Qt::transparent); output.setDevicePixelRatio(dpr);
    cairo_surface_t *surface = cairo_image_surface_create_for_data(output.bits(), CAIRO_FORMAT_ARGB32, output.width(), output.height(), output.bytesPerLine());
    cairo_t *cr = cairo_create(surface); const RsvgRectangle viewport{0, 0, r.viewport.width(), r.viewport.height()};
    const bool ok = rsvg_handle_render_document(handle, cr, &viewport, &error);
    cairo_destroy(cr); cairo_surface_destroy(surface); g_object_unref(handle);
    if (!ok) { const QString message = error ? QString::fromUtf8(error->message) : "Cannot render SVG filter"; if (error) g_error_free(error); throw std::runtime_error(message.toStdString()); }
    return output;
}
