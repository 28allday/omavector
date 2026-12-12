#include "color/colorpipeline.h"
#include "brushes.h"
#include <atomic>
#include "effects.h"
#include "geometry.h"
#include "renderer.h"
#include "readbudget.h"
#include "textlayout.h"
#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QBuffer>
#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <algorithm>
#include <cmath>

namespace {

struct Flat { QPainterPath path; Paint paint; qreal opacity; QString blend; QString name; };

// The symbol's content as styled shapes in symbol space: fills and stroke
// outlines, extras included, transforms flattened, instances followed.
void flatten(const Node *n, const Document &doc, const QTransform &t, qreal opacity, int depth, QList<Flat> &out) {
    if (!n || !n->visible || depth > 6) return;
    const QTransform local = QTransform(n->transform) * t;
    if (n->type == NodeType::Use) {
        const Node *target = doc.useTarget(n);
        if (!target) return;
        const QTransform inner = doc.useTransform(n) * local;
        if (!n->symbolRef.isEmpty()) for (const auto &c : target->children) flatten(c.get(), doc, inner, opacity * n->style.opacity, depth + 1, out);
        else flatten(target, doc, inner, opacity * n->style.opacity, depth + 1, out);
        return;
    }
    if (n->isContainer() && !n->isCompound()) {
        for (const auto &c : n->children) flatten(c.get(), doc, local, opacity * n->style.opacity, depth, out);
        return;
    }
    if (n->type == NodeType::Image) return;   // pixels cannot bend
    const QPainterPath path = n->paintPath();
    if (path.isEmpty()) return;
    const Style &st = n->style;
    const qreal op = opacity * st.opacity;
    auto fill = [&](const Paint &p, const QString &blend, const QList<Effect> &fx) {
        if (p.kind == Paint::None || n->type == NodeType::Line) return;
        out << Flat{local.map(Effects::pathWithEffects(path, fx)), p, op, blend, n->displayName()};
    };
    auto stroke = [&](const StrokeStyle &s, const QString &blend, const QList<Effect> &fx) {
        if (s.paint.kind == Paint::None || s.width <= 0) return;
        const QPainterPath geom = s.variable() ? Geometry::variableStrokeOutline(Effects::pathWithEffects(path, fx), s) : Geometry::strokeOutline(Effects::pathWithEffects(path, fx), s);
        out << Flat{local.map(geom), s.paint, op, blend, n->displayName() + QStringLiteral(" stroke")};
    };
    if (st.strokeBelow) { stroke(st.stroke, QString(), st.strokeEffects); fill(st.fill, QString(), st.fillEffects); }
    else { fill(st.fill, QString(), st.fillEffects); stroke(st.stroke, QString(), st.strokeEffects); }
    for (const AppearanceItem &it : st.extras) {
        if (!it.enabled) continue;
        if (it.kind == AppearanceItem::Fill) fill(it.paint, it.blend, it.effects);
        else stroke(it.stroke, it.blend, it.effects);
    }
}

// A frame along the path: point and unit tangent at arc length s.
struct Frame { QPointF p, tan; };
Frame frameAt(const QPainterPath &path, qreal length, qreal s) {
    const qreal t = length > 0 ? std::clamp<qreal>(path.percentAtLength(std::clamp<qreal>(s, 0, length)), 0, 1) : 0;
    Frame f;
    f.p = path.pointAtPercent(t);
    const qreal a = path.angleAtPercent(t) * M_PI / 180;   // counter-clockwise, y up
    f.tan = QPointF(std::cos(a), -std::sin(a));
    return f;
}

thread_local QHash<QString, QList<BrushPiece>> g_cache;
thread_local QHash<QString, QRectF> g_boundsCache;
thread_local qsizetype g_sampleBytes = 0;
thread_local quint64 g_cacheEpoch = 0;

QString hashPathFast(const QPainterPath &path) {
    thread_local QCryptographicHash md5(QCryptographicHash::Md5);
    md5.reset();
    const int n = path.elementCount();
    const int rule = int(path.fillRule());
    md5.addData(QByteArrayView(reinterpret_cast<const char *>(&n), sizeof(n)));
    md5.addData(QByteArrayView(reinterpret_cast<const char *>(&rule), sizeof(rule)));
    struct QuantElem { qint64 type; qint64 x; qint64 y; };
    static_assert(sizeof(QuantElem) == 3 * sizeof(qint64));
    std::vector<QuantElem> buf;
    buf.reserve(size_t(n));
    for (int i = 0; i < n; ++i) {
        const auto e = path.elementAt(i);
        buf.push_back({qint64(e.type), qint64(std::llround(e.x * 1000.0)), qint64(std::llround(e.y * 1000.0))});
    }
    if (!buf.empty())
        md5.addData(QByteArrayView(reinterpret_cast<const char *>(buf.data()), qsizetype(buf.size() * sizeof(QuantElem))));
    return QString::fromLatin1(md5.result().toHex());
}

// A fixed integer mixer, independent of the platform's random library or
// paint order. Separate channels keep size/rotation/scatter edits from
// reshuffling the other settings. Return a sample in [-1, 1].
qreal variation(quint32 seed, quint32 copy, quint32 channel) {
    quint32 v = seed + (copy + 1) * 0x9e3779b9u + channel * 0x85ebca6bu;
    v ^= v >> 16; v *= 0x7feb352du;
    v ^= v >> 15; v *= 0x846ca68bu;
    v ^= v >> 16;
    return qreal(v) / 4294967295.0 * 2 - 1;
}

// Colourisation of one colour from the stroke colour (alpha kept).
QColor colorized(const QColor &c, const QColor &key, const QString &mode) {
    if (!c.isValid() || !key.isValid()) return c;
    const qreal a = c.alphaF();
    QColor out = c;
    if (mode == QLatin1String("tints")) {
        // Black → the key, white → white, greys → tints in between.
        const qreal l = c.lightnessF();
        out = QColor::fromRgbF(key.redF() + (1 - key.redF()) * l, key.greenF() + (1 - key.greenF()) * l, key.blueF() + (1 - key.blueF()) * l);
    } else if (mode == QLatin1String("hue")) {
        out = QColor::fromHslF(std::max<float>(key.hslHueF(), 0.0f), key.hslSaturationF(), c.lightnessF());
    }
    out.setAlphaF(a);
    return out;
}
Paint colorizedPaint(const Paint &p, const QColor &key, const QString &mode) {
    if (mode.isEmpty()) return p;
    Paint q = p;
    if (q.kind == Paint::Color) q.color = colorized(q.color, key, mode);
    else if (q.isGradient()) for (GradientStop &s : q.stops) s.color = colorized(s.color, key, mode);
    else if(q.isMesh())q.mesh.mapColors([&](const QColor &c,int){return colorized(c,key,mode);});
    else if (q.isFreeform()) for (auto &p : q.freeform.points) p.color=colorized(p.color,key,mode);
    return q;
}

bool needsHierarchy(const Node *n) {
    if (!n || !n->visible) return false;
    const Style &s = n->style;
    if (n->brush.isValid()) return true;   // a brush inside the brush: its pieces are artwork, not one outline
    if (n->type == NodeType::Use || n->type == NodeType::Image || (n->type == NodeType::Text && (n->text.hasRuns() || n->text.kind == TextData::OnPath)) || !n->clipRef.isEmpty() || !n->maskRef.isEmpty()
        || s.opacity < 1 || !s.blend.isEmpty() || !s.effects.isEmpty() || Effects::anyRaster(s.fillEffects) || Effects::anyRaster(s.strokeEffects)) return true;
    auto complexPaint = [](const Paint &p) { return p.isGradientPaint() || p.isPattern(); };
    if (complexPaint(s.fill) || complexPaint(s.stroke.paint)) return true;
    for (const AppearanceItem &it : s.extras) if (it.enabled && (!it.blend.isEmpty() || Effects::anyRaster(it.effects) || complexPaint(it.activePaint()))) return true;
    for (const auto &c : n->children) if (needsHierarchy(c.get())) return true;
    return false;
}

// True when artwork holds a brush of its own, directly, through an instance
// or inside a pattern it paints with. Such a brush's pieces are built at the
// device scale, so pieces that include them depend on it too.
bool containsBrush(const Node *n, const Document &doc, int depth = 0) {
    if (!n || depth > 6) return false;
    if (n->brush.isValid()) return true;
    auto patternHasBrush = [&](const Paint &paint) {
        if (!paint.isPattern()) return false;
        const auto it = doc.patterns.constFind(paint.ref);
        return it != doc.patterns.cend() && it->content && containsBrush(it->content.get(), doc, depth + 1);
    };
    if (patternHasBrush(n->style.fill) || patternHasBrush(n->style.stroke.paint)) return true;
    for (const AppearanceItem &it : n->style.extras) if (patternHasBrush(it.paint) || patternHasBrush(it.stroke.paint)) return true;
    if (n->type == NodeType::Use) if (const Node *target = doc.useTarget(n); target && containsBrush(target, doc, depth + 1)) return true;
    for (const auto &c : n->children) if (containsBrush(c.get(), doc, depth)) return true;
    return false;
}

// The symbols of the brushes being built, outermost first. A brush inside a
// brush's artwork is built through the same door, so a symbol that leads back
// to itself is seen here and painted as its plain path instead.
thread_local QStringList g_building;

// Derived definitions live with the cached pieces, never in the source document.
// Unique ids/revisions also keep GPU tile recordings distinct across stroke colours.
struct BrushSources {
    QMap<QString, ClipDef> clips;
    QMap<QString, PatternDef> patterns;
    QHash<QString, QString> colouredPatterns, images;
};

QString sourceId(const Document &doc) {
    static std::atomic<quint64> serial{0};
    QString id;
    do { id = QStringLiteral("brush-source-%1").arg(++serial); } while (doc.patterns.contains(id) || doc.clips.contains(id));
    return id;
}

void remapSources(Node *n, const QMap<QString, QString> &patterns, const QMap<QString, QString> &clips) {
    if (!n) return;
    auto paint = [&](Paint &p) { if (p.isPattern() && patterns.contains(p.ref)) p.ref = patterns.value(p.ref); };
    paint(n->style.fill); paint(n->style.stroke.paint);
    for (auto &row : n->style.extras) { paint(row.paint); paint(row.stroke.paint); }
    if (clips.contains(n->clipRef)) n->clipRef = clips.value(n->clipRef);
    if (clips.contains(n->maskRef)) n->maskRef = clips.value(n->maskRef);
    for (const auto &child : n->children) remapSources(child.get(), patterns, clips);
}

// Bent clips reuse local names for different tiles. Reserve every new name
// before following cross-references, including patterns used inside masks.
std::unique_ptr<Node> importPiece(const BrushPiece &piece, const Document &doc, BrushSources &sources) {
    auto copy = piece.artwork->clone(); copy->owner = &doc;
    QMap<QString, QString> patterns, clips;
    for (auto it = piece.patterns.cbegin(); it != piece.patterns.cend(); ++it) patterns.insert(it.key(), sourceId(doc));
    for (auto it = piece.clips.cbegin(); it != piece.clips.cend(); ++it) clips.insert(it.key(), sourceId(doc));
    for (auto it = piece.patterns.cbegin(); it != piece.patterns.cend(); ++it) {
        auto def = it->deepCopy(); remapSources(def.content.get(), patterns, clips); sources.patterns.insert(patterns.value(it.key()), def);
    }
    for (auto it = piece.clips.cbegin(); it != piece.clips.cend(); ++it) {
        auto def = it->deepCopy(); remapSources(def.content.get(), patterns, clips); sources.clips.insert(clips.value(it.key()), def);
    }
    remapSources(copy.get(), patterns, clips);
    return copy;
}

// Copy instances as groups, baking their part overrides and tint. This
// keeps the stamp self-contained for expansion without losing its stack.
std::unique_ptr<Node> sourceArtwork(const Node *n, const Document &doc, const QColor &key, const QString &mode, int depth = 0,
                                    QColor tint = {}, qreal tintAmount = 0, const QMap<QString, NodeProps::PartOverride> *overrides = nullptr, qreal deviceScale = 1,
                                    BrushSources *sources = nullptr) {
    if (!n || depth > 6) return nullptr;
    auto out = std::make_unique<Node>(n->type); out->setProps(n->props()); out->owner = &doc;
    if (n->type == NodeType::Text && n->text.kind == TextData::OnPath) out->detachedTextPath = n->textPathGeometry();
    if (n->type == NodeType::Use) {
        out->type = NodeType::Group; out->symbolRef.clear(); out->href.clear(); out->overrides.clear(); out->tint = {}; out->tintAmount = 0;
        out->transform = doc.useTransform(n) * n->transform;
        if (tintAmount <= 0 && n->tint.isValid()) { tint = n->tint; tintAmount = n->tintAmount; }
        if (!n->overrides.isEmpty()) overrides = &n->overrides;
        const Node *target = doc.useTarget(n);
        if (target) {
            if (!n->symbolRef.isEmpty()) { for (const auto &c : target->children) if (auto copy = sourceArtwork(c.get(), doc, key, mode, depth + 1, tint, tintAmount, overrides, deviceScale, sources)) out->appendChild(std::move(copy)); }
            else if (auto copy = sourceArtwork(target, doc, key, mode, depth + 1, tint, tintAmount, overrides, deviceScale, sources)) out->appendChild(std::move(copy));
        }
    } else for (const auto &c : n->children) if (auto copy = sourceArtwork(c.get(), doc, key, mode, depth, tint, tintAmount, overrides, deviceScale, sources)) out->appendChild(std::move(copy));
    if (overrides && overrides->contains(n->id)) {
        const auto &o = overrides->value(n->id);
        if (o.fill) out->style.fill = *o.fill;
        if (o.stroke) { out->style.stroke.paint = *o.stroke; if (out->style.stroke.width <= 0 && o.stroke->kind != Paint::None) out->style.stroke.width = 1; }
    }
    auto color = [&](const QColor &c) {
        QColor result = c;
        if (tintAmount > 0 && tint.isValid() && c.isValid()) {
            const QColor t = QColor::fromHslF(std::max<float>(tint.hslHueF(), 0), tint.hslSaturationF(), c.lightnessF(), c.alphaF());
            const qreal a = std::clamp<qreal>(tintAmount, 0, 1);
            result = QColor::fromRgbF(c.redF() * (1 - a) + t.redF() * a, c.greenF() * (1 - a) + t.greenF() * a, c.blueF() * (1 - a) + t.blueF() * a, c.alphaF());
        }
        return mode.isEmpty() ? result : colorized(result, key, mode);
    };
    const bool recolour = !mode.isEmpty() || (tintAmount > 0 && tint.isValid());
    const QString colourKey = key.name(QColor::HexArgb) + QLatin1Char('|') + mode + QLatin1Char('|') + tint.name(QColor::HexArgb) + QLatin1Char('|') + QString::number(tintAmount, 'g', 17);
    auto paint = [&](Paint &p) {
        if (p.kind == Paint::Color) p.color = color(p.color);
        else if (p.isGradient()) for (auto &stop : p.stops) stop.color = color(stop.color);
        else if(p.isMesh())p.mesh.mapColors([&](const QColor &c,int){return color(c);});
        else if (p.isFreeform()) for (auto &point : p.freeform.points) point.color=color(point.color);
        else if (p.isPattern() && recolour && sources) {
            const QString cacheKey = p.ref + QLatin1Char('|') + colourKey;
            if (sources->colouredPatterns.contains(cacheKey)) p.ref = sources->colouredPatterns.value(cacheKey);
            else {
                const auto &definitions = sources->patterns.contains(p.ref) ? sources->patterns : doc.patterns;
                const auto it = definitions.constFind(p.ref);
                if (it != definitions.cend() && it->content) {
                    auto def = it->deepCopy();
                    const QString id = sourceId(doc);
                    sources->colouredPatterns.insert(cacheKey, id); // reserve before recursive tiles
                    def.content = sourceArtwork(def.content.get(), doc, key, mode, depth + 1, tint, tintAmount, overrides, deviceScale, sources);
                    sources->patterns.insert(id, def); p.ref = id;
                }
            }
        }
        // An expanded, colourised stamp must not reconnect to its original global colour.
        if (!mode.isEmpty() || tintAmount > 0) p.global.clear();
    };
    paint(out->style.fill); paint(out->style.stroke.paint);
    for (auto &it : out->style.extras) { paint(it.paint); paint(it.stroke.paint); }
    if (recolour) for (auto &run : out->text.runs) if (run.props.contains(QStringLiteral("fill"))) {
        const QColor c(run.props.value(QStringLiteral("fill")).toString());
        if (c.isValid()) run.props[QStringLiteral("fill")] = color(c).name(QColor::HexArgb);
    }
    if (out->type == NodeType::Image && recolour && sources) {
        const QString imageKey = out->href + QLatin1Char('|') + colourKey;
        if (sources->images.contains(imageKey)) out->href = sources->images.value(imageKey);
        else {
            // One CPU preparation per distinct source/colour, then ordinary
            // cached image drawing on the GPU. Work in encoded document RGB,
            // matching vector colourization; preserve alpha and embed its ICC.
            QImage decoded = SceneRenderer::imageFor(out->href, doc.resourceBaseDir());
            if (!decoded.isNull()) {
                // As with bent source samples, cap derived pixels rather than
                // letting a photographic stamp allocate unbounded float buffers.
                // The full-resolution original href remains in the document.
                const qreal scale = std::min({1., 4096. / decoded.width(), 4096. / decoded.height(),
                    std::sqrt((4. * 1024 * 1024) / (qreal(decoded.width()) * decoded.height()))});
                if (scale < 1) decoded = decoded.scaled(std::max(1, int(decoded.width() * scale)), std::max(1, int(decoded.height() * scale)), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
                const qint64 pixels = qint64(decoded.width()) * decoded.height();
                ReadBudget::Memory memory(pixels * 32, "a brush stamp");
                QImage image = OmaColor::importImage(decoded, doc.colorProfile);
                for (int y = 0; y < image.height(); ++y) {
                    ReadBudget::checkpoint();
                    auto *row = reinterpret_cast<float *>(image.scanLine(y));
                    for (int x = 0; x < image.width(); ++x, row += 4) {
                        const QColor c = color(QColor::fromRgbF(std::clamp(row[0], 0.f, 1.f), std::clamp(row[1], 0.f, 1.f), std::clamp(row[2], 0.f, 1.f)));
                        row[0] = c.redF(); row[1] = c.greenF(); row[2] = c.blueF();
                    }
                }
                image.setColorSpace(OmaColor::iccSpace(doc.colorProfile));
                QByteArray png; QBuffer buffer(&png); buffer.open(QIODevice::WriteOnly);
                if (!image.convertToFormat(QImage::Format_RGBA64).save(&buffer, "PNG")) throw std::runtime_error("Cannot encode colourized brush image.");
                out->href = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
                sources->images.insert(imageKey, out->href);
            }
        }
    }
    // A brush inside the artwork paints as it does on the page: its pieces stand in
    // for the stroke, under the path's own opacity, blend, clip and mask. One that
    // leads back to a symbol already being built, or sits too deep, keeps its plain
    // path, so a cyclic source cannot recurse indefinitely.
    const BrushSpec nested = out->brush;
    out->brush = {};
    if (nested.isValid() && !n->isContainer() && Brushes::kindValid(nested.kind) && g_building.size() < 4 && !g_building.contains(nested.symbol)) {
        const QList<BrushPiece> pieces = Brushes::pieces(n, doc, deviceScale);
        const bool portable = sources || std::all_of(pieces.cbegin(), pieces.cend(), [](const BrushPiece &p) { return p.clips.isEmpty() && p.patterns.isEmpty(); });
        if (!pieces.isEmpty() && portable) {
            auto group = std::make_unique<Node>(NodeType::Group); group->owner = &doc;
            group->name = out->name; group->transform = out->transform; group->clipRef = out->clipRef; group->maskRef = out->maskRef;
            group->style.opacity = out->style.opacity; group->style.blend = out->style.blend;
            out->transform = {}; out->clipRef.clear(); out->maskRef.clear(); out->style.opacity = 1; out->style.blend.clear();
            out->style.stroke.paint = Paint::none();
            group->appendChild(std::move(out));
            for (const BrushPiece &piece : pieces) {
                if (piece.artwork) {
                    auto imported = sources ? importPiece(piece, doc, *sources) : piece.artwork->clone();
                    auto copy = sourceArtwork(imported.get(), doc, key, mode, depth+1, tint, tintAmount, nullptr, deviceScale, sources);
                    if (!copy) continue;
                    group->appendChild(std::move(copy)); continue;
                }
                if (piece.path.isEmpty()) continue;
                auto shape = std::make_unique<Node>(NodeType::Path); shape->owner = &doc;
                shape->path = PathData::fromPainterPath(piece.path); shape->style.fill = piece.paint; shape->style.stroke.paint = Paint::none();
                paint(shape->style.fill);
                shape->style.opacity = piece.opacity; shape->style.blend = piece.blend; shape->style.fillRule = piece.path.fillRule(); shape->name = piece.name;
                group->appendChild(std::move(shape));
            }
            return group;
        }
    }
    return out;
}

bool rasterIn(const Node *n, const Document &doc, QSet<const Node *> &visited, const BrushSources &sources) {
    if (!n || !n->visible) return false;
    if (visited.contains(n)) return false;
    visited.insert(n);
    const Style &s = n->style;
    if (Effects::anyRaster(s.effects) || Effects::anyRaster(s.fillEffects) || Effects::anyRaster(s.strokeEffects)) return true;
    for (const auto &it : s.extras) if (it.enabled && Effects::anyRaster(it.effects)) return true;
    auto paint = [&](const Paint &p) {
        const auto &patterns = sources.patterns.contains(p.ref) ? sources.patterns : doc.patterns;
        const auto it = patterns.constFind(p.ref);
        return p.isPattern() && it != patterns.cend() && rasterIn(it->content.get(), doc, visited, sources);
    };
    if (paint(s.fill) || paint(s.stroke.paint)) return true;
    for (const auto &it : s.extras) if (it.enabled && paint(it.activePaint())) return true;
    for (const auto &ref : {n->clipRef, n->maskRef}) {
        const auto &clips = sources.clips.contains(ref) ? sources.clips : doc.clips;
        const auto it = clips.constFind(ref);
        if (it != clips.cend() && it->isMask && rasterIn(it->content.get(), doc, visited, sources)) return true;
    }
    if (n->type == NodeType::Use && rasterIn(doc.useTarget(n), doc, visited, sources)) return true;
    for (const auto &c : n->children) if (rasterIn(c.get(), doc, visited, sources)) return true;
    return false;
}

// Nonlinear deformation cannot keep a paint server or an image as an SVG
// affine transform. Sample just that object (or clipped/masked group),
// retaining its enclosing vector groups and their compositing order.
bool rasterBend(const Node *n) {
    const Style &s = n->style;
    if (n->type == NodeType::Image || !n->maskRef.isEmpty() || Effects::anyRaster(s.effects)) return true;
    if (n->isContainer() && !n->isCompound()) return false;
    auto painted = [](const Paint &p) { return p.isGradientPaint() || p.isPattern(); };
    if (painted(s.fill) || painted(s.stroke.paint) || Effects::anyRaster(s.fillEffects) || Effects::anyRaster(s.strokeEffects)) return true;
    for (const auto &it : s.extras) if (it.enabled && (painted(it.activePaint()) || Effects::anyRaster(it.effects))) return true;
    return false;
}

// Bake a hierarchical stamp without changing the coordinate systems its
// paints and coverage used before its strokes and effects became paths.
class StampExpansion {
public:
    const Document &doc;
    const std::function<QString(const QString &)> &nextId;
    Brushes::Expansion result;
    QMap<QString, QString> clipIds, patternIds;
    bool bending = false;
    QMap<QString, QString> activeClips, activePatterns;
    BrushSources sources;

    StampExpansion(const Document &document, const std::function<QString(const QString &)> &ids, bool bend = false)
        : doc(document), nextId(ids), bending(bend) { sources.patterns = doc.patterns; sources.clips = doc.clips; }

    QString key(const QString &ref, const QRectF &box) const {
        return ref + QStringLiteral("|%1,%2,%3,%4").arg(box.x(), 0, 'g', 17).arg(box.y(), 0, 'g', 17)
            .arg(box.width(), 0, 'g', 17).arg(box.height(), 0, 'g', 17);
    }
    void freshIds(Node *n) const {
        if (!n) return;
        n->id = nextId(QStringLiteral("brush-node"));
        for (const auto &c : n->children) freshIds(c.get());
    }
    QString coverage(const QString &ref, const QRectF &box) {
        const auto it = sources.clips.constFind(ref);
        if (it == sources.clips.cend() || !it->content || (bending && !it->objectBounds && (!it->isMask || !it->regionObjectBounds))) return ref;
        if (activeClips.contains(ref)) return activeClips.value(ref);
        const QString cacheKey = key(ref, box);
        if (clipIds.contains(cacheKey)) return clipIds.value(cacheKey);
        const QString id = nextId(QStringLiteral("brush-clip"));
        clipIds.insert(cacheKey, id); // Reserve before following recursive masks/paints.
        activeClips.insert(ref, id);
        ClipDef copy = *it;
        if (!it->isMask) {
            // SVG clips use fill geometry, ignoring paint/stroke/effect styles.
            copy.content = std::make_shared<Node>(NodeType::Group);
            auto path = std::make_unique<Node>(NodeType::Path);
            const QPainterPath geometry = it->unitedPath();
            path->path = PathData::fromPainterPath(geometry); path->style.fillRule = geometry.fillRule();
            path->extraAttrs.insert(QStringLiteral("clip-rule"), geometry.fillRule() == Qt::OddEvenFill ? QStringLiteral("evenodd") : QStringLiteral("nonzero"));
            copy.content->appendChild(std::move(path));
        } else copy.content = sourceArtwork(it->content.get(), doc, {}, QString());
        if (copy.objectBounds) copy.content->transform *= QTransform(box.width(), 0, 0, box.height(), box.x(), box.y());
        // Def writers serialize the children, not the synthetic content root.
        for (const auto &c : copy.content->children) c->transform *= copy.content->transform;
        copy.content->transform = {};
        copy.objectBounds = false;
        if (copy.isMask) { copy.region = it->regionRect(box); copy.regionObjectBounds = false; copy.hasRegion = true; }
        if (!bending && copy.isMask) copy.content = node(copy.content.get());
        freshIds(copy.content.get());
        result.clips.insert(id, copy);
        activeClips.remove(ref);
        return id;
    }
    Paint paintIn(const Paint &paint, const QRectF &box) {
        Paint p = paint;
        if (p.isGradient() && p.objectBounds) {
            p.gradientTransform *= QTransform(std::max<qreal>(box.width(), 1e-6), 0, 0, std::max<qreal>(box.height(), 1e-6), box.x(), box.y());
            p.objectBounds = false; p.ref.clear();
        } else if (p.isPattern()) {
            if (activePatterns.contains(p.ref)) { p.ref = activePatterns.value(p.ref); return p; }
            const auto it = sources.patterns.constFind(p.ref);
            if (it != sources.patterns.cend() && it->content && (!bending || it->objectBounds || it->contentObjectBounds)) {
                const QString cacheKey = key(p.ref, box);
                if (!patternIds.contains(cacheKey)) {
                    const QString id = nextId(QStringLiteral("brush-pattern"));
                    patternIds.insert(cacheKey, id);
                    activePatterns.insert(p.ref, id);
                    PatternDef copy = it->deepCopy();
                    copy.content = sourceArtwork(it->content.get(), doc, {}, QString());
                    copy.content->transform *= it->contentTransform(box);
                    for (const auto &c : copy.content->children) c->transform *= copy.content->transform;
                    copy.content->transform = {};
                    copy.tile = it->tileRect(box); copy.viewBox = {};
                    copy.objectBounds = false; copy.contentObjectBounds = false;
                    if (!bending) copy.content = node(copy.content.get());
                    freshIds(copy.content.get());
                    result.patterns.insert(id, copy);
                    activePatterns.remove(p.ref);
                }
                p.ref = patternIds.value(cacheKey);
            }
        }
        return p;
    }
    std::unique_ptr<Node> node(const Node *n) {
        if (!n || !n->visible) return nullptr;
        if (bending && (n->type == NodeType::Image || !n->maskRef.isEmpty() || Effects::anyRaster(n->style.effects))) return n->clone();
        const bool container = n->isContainer() && !n->isCompound();
        // Basic leaves already are portable. Keep their native geometry,
        // including images; image path/copy effects are not painted live.
        if (!bending && (n->type == NodeType::Image || (!container && !n->isCompound() && !(n->type == NodeType::Text && n->text.kind == TextData::OnPath) && !n->style.hasStack() && !n->style.stroke.variable()))) {
            auto copy = n->clone();
            const QRectF box = n->localPath().controlPointRect();
            copy->clipRef = coverage(n->clipRef, box); copy->maskRef = coverage(n->maskRef, box);
            copy->style.fill = paintIn(n->style.fill, n->paintPath().boundingRect()); copy->style.stroke.paint = paintIn(n->style.stroke.paint, n->paintPath().boundingRect());
            if (n->type == NodeType::Image) { copy->style.effects.clear(); copy->style.fillEffects.clear(); copy->style.strokeEffects.clear(); copy->style.extras.clear(); }
            return copy;
        }
        const Style &st = n->style;
        auto g = std::make_unique<Node>(NodeType::Group);
        g->name = n->displayName(); g->transform = n->transform;
        g->style.opacity = st.opacity; g->style.blend = st.blend;
        const QRectF coverageBox = n->localPath().controlPointRect();
        g->clipRef = coverage(n->clipRef, coverageBox); g->maskRef = coverage(n->maskRef, coverageBox);
        const QPainterPath path = container ? QPainterPath() : n->paintPath();
        const QRectF box = container ? SceneRenderer::visualLocalBounds(n) : path.boundingRect();
        const auto copies = Effects::copyTransforms(st.effects, box);
        for (const QTransform &t : copies) {
            if (container) {
                for (const auto &c : n->children) if (auto child = node(c.get())) {
                    child->transform *= t; g->appendChild(std::move(child));
                }
                continue;
            }
            auto add = [&](const QPainterPath &geom, const Paint &paint, const QString &blend, const QList<Effect> &fx) {
                if (geom.isEmpty() || paint.kind == Paint::None) return;
                auto child = std::make_unique<Node>(NodeType::Path);
                child->path = PathData::fromPainterPath(geom); child->transform = t;
                child->style.fill = paintIn(paint, path.boundingRect()); child->style.stroke.paint = Paint::none();
                child->style.fillRule = geom.fillRule(); child->style.blend = blend;
                // Keep each row separate until it has been sampled, so its
                // blend still sees the preceding rows and the backdrop.
                if (bending) for (const Effect &e : fx) if (Effects::isRaster(e.type)) child->style.effects << e;
                g->appendChild(std::move(child));
            };
            auto fill = [&](const Paint &paint, const QString &blend, const QList<Effect> &fx) {
                if (n->type == NodeType::Line || paint.kind == Paint::None) return;
                if (n->type == NodeType::Text && n->text.hasRuns() && &paint == &st.fill) {
                    for (const TextPiece &tp : n->textLayout().pieces) {
                        Paint p = TextLayout::runPaint(paint,tp.color,tp.pdfSource);
                        if (tp.color.isValid()) p.opacity*=tp.color.alphaF();
                        add(Effects::pathWithEffects(Effects::pathWithEffects(tp.path, st.effects), fx), p, blend, fx);
                    }
                } else add(Effects::pathWithEffects(path, fx), paint, blend, fx);
            };
            auto stroke = [&](const StrokeStyle &s, const QString &blend, const QList<Effect> &fx) {
                if (s.paint.kind == Paint::None || s.width <= 0) return;
                const QPainterPath route = Effects::pathWithEffects(path, fx);
                add(s.variable() ? Geometry::variableStrokeOutline(route, s) : Geometry::strokeOutline(route, s), s.paint, blend, fx);
            };
            if (st.strokeBelow) { stroke(st.stroke, {}, st.strokeEffects); fill(st.fill, {}, st.fillEffects); }
            else { fill(st.fill, {}, st.fillEffects); stroke(st.stroke, {}, st.strokeEffects); }
            for (const auto &it : st.extras) if (it.enabled) {
                if (it.kind == AppearanceItem::Fill) fill(it.paint, it.blend, it.effects);
                else stroke(it.stroke, it.blend, it.effects);
            }
        }
        return g;
    }
};

// Prepare in symbol coordinates once, then reuse these samples for every
// pattern tile. Both source and output rasters are bounded; ordinary solid
// artwork remains resolution-independent paths throughout.
class BentArtwork {
    const Document &doc;
    qreal sourceScale, outputScale;
    QMap<QString, QImage> images;
    QMap<QString, PatternDef> patterns;
    QMap<QString, ClipDef> clips;
    QMap<QString, QPainterPath> vectorClips;

    static qreal resolution(const QRectF &box, qreal wanted, int pixels) {
        return std::min({wanted, 4096 / std::max<qreal>(1, box.width()), 4096 / std::max<qreal>(1, box.height()),
            std::sqrt(pixels / std::max<qreal>(1, box.width() * box.height()))});
    }
    void prepare(Node *n, const QTransform &parent = {}) {
        const QTransform t = n->transform * parent;
        QString clipId;
        const auto clip = clips.constFind(n->clipRef);
        if (clip != clips.cend() && !clip->isMask && clip->content) {
            QTransform space = t;
            if (clip->objectBounds) {
                const QRectF box = n->localPath().controlPointRect();
                space = QTransform(box.width(), 0, 0, box.height(), box.x(), box.y()) * t;
            }
            do { clipId = QStringLiteral("brush-bent-coverage-%1").arg(vectorClips.size() + ++clipSerial); } while (clips.contains(clipId));
            vectorClips.insert(clipId, space.map(clip->unitedPath()));
        }
        if (rasterBend(n)) {
            const QRectF bounds = t.mapRect(SceneRenderer::visualLocalBounds(n));
            if (!bounds.isValid()) { n->visible = false; return; }
            const qreal scale = resolution(bounds, sourceScale, 4 * 1024 * 1024);
            const QRect pixels = QTransform::fromScale(scale, scale).mapRect(bounds).adjusted(-2, -2, 2, 2).toAlignedRect();
            QImage img(pixels.size(), OmaColor::PaintFormat); img.fill(Qt::transparent);
            auto sample = n->clone(); sample->owner = &doc; sample->transform = t;
            if (!clipId.isEmpty()) sample->clipRef.clear();
            sample->style.opacity = 1; sample->style.blend.clear();
            RenderOptions opt; opt.doc = &doc; opt.clips = &clips; opt.patterns = &patterns;
            if (doc.rootAttrs.value("omavector:svg-compositing") == QLatin1String("sRGB")) {
                opt.colorData = true; opt.svgRendering = true; opt.pdfRendering = true;
                opt.pdfComponentSpace = "rgb:0";
            }
            opt.baseDir = doc.resourceBaseDir();
            { QPainter p(&img); p.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
                p.setTransform(QTransform(scale, 0, 0, scale, -pixels.x(), -pixels.y()));
                SceneRenderer::renderNode(p, sample.get(), opt); }
            NodeProps props; props.type = NodeType::Image; props.name = n->displayName(); props.aspect = QStringLiteral("none");
            props.rect = QRectF(pixels.x() / scale, pixels.y() / scale, pixels.width() / scale, pixels.height() / scale);
            props.style.fill = Paint::none(); props.style.stroke.paint = Paint::none();
            props.style.opacity = n->style.opacity; props.style.blend = n->style.blend;
            props.href = QString::number(images.size()); images.insert(props.href, img);
            n->setProps(props); n->children.clear();
        } else {
            if (n->type == NodeType::Path) n->path = PathData::fromPainterPath(t.map(n->path.toPainterPath()));
            n->transform = {};
            for (const auto &c : n->children) prepare(c.get(), t);
        }
        if (!clipId.isEmpty()) n->clipRef = clipId;
    }

    struct Vertex { QPointF p, uv; };
    static qreal cross(const QPointF &a, const QPointF &b) { return a.x() * b.y() - a.y() * b.x(); }
    static bool topLeft(const QPointF &a, const QPointF &b) { return b.y() < a.y() || (b.y() == a.y() && b.x() > a.x()); }
    static void triangle(QImage &out, const QImage &src, Vertex a, Vertex b, Vertex c) {
        qreal area = cross(b.p - a.p, c.p - a.p);
        if (std::abs(area) < 1e-9) return;
        if (area < 0) { std::swap(b, c); area = -area; }
        const QRect bounds = QPolygonF({a.p, b.p, c.p}).boundingRect().toAlignedRect().intersected(out.rect());
        const bool ab = topLeft(a.p, b.p), bc = topLeft(b.p, c.p), ca = topLeft(c.p, a.p);
        auto inside = [](qreal v, bool edge) { return v > 1e-9 || (std::abs(v) <= 1e-9 && edge); };
        for (int y = bounds.top(); y <= bounds.bottom(); ++y) {
            auto row = reinterpret_cast<float *>(out.scanLine(y));
            for (int x = bounds.left(); x <= bounds.right(); ++x) {
                const QPointF p(x + .5, y + .5);
                const qreal e0 = cross(b.p - p, c.p - p), e1 = cross(c.p - p, a.p - p), e2 = cross(a.p - p, b.p - p);
                if (!inside(e0, bc) || !inside(e1, ca) || !inside(e2, ab)) continue;
                const QPointF uv = (a.uv * e0 + b.uv * e1 + c.uv * e2) / area - QPointF(.5, .5);
                const qreal sx = std::clamp<qreal>(uv.x(), 0, src.width() - 1), sy = std::clamp<qreal>(uv.y(), 0, src.height() - 1);
                const int ix = int(sx), iy = int(sy);
                const float *r0 = reinterpret_cast<const float *>(src.constScanLine(iy)), *r1 = reinterpret_cast<const float *>(src.constScanLine(std::min(iy + 1, src.height() - 1)));
                const float *samples[] = {r0 + 4*ix, r0 + 4*std::min(ix + 1, src.width() - 1), r1 + 4*ix, r1 + 4*std::min(ix + 1, src.width() - 1)};
                const qreal fx = sx - ix, fy = sy - iy, weights[] = {(1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy};
                float channels[4] = {};
                for (int ch = 0; ch < 4; ++ch) for (int i = 0; i < 4; ++i) channels[ch] += samples[i][ch] * weights[i];
                // Half-open triangle edges avoid seams/double alpha.
                for (int ch = 0; ch < 4; ++ch) row[4*x+ch] = channels[ch] + row[4*x+ch] * (1 - channels[3]);
            }
        }
    }
    void warp(Node *n, const std::function<QPointF(const QPointF &)> &map, qreal alongScale, int pixelBudget) const {
        if (!n->visible) return;
        if (n->type == NodeType::Image) {
            const QImage src = images.value(n->href);
            if (src.isNull()) { n->visible = false; return; }
            const QRectF box = n->rect;
            const int strips = int(std::clamp(std::ceil(box.width() * alongScale * outputScale), 8., 4096.));
            QPolygonF corners; corners.reserve((strips + 1) * 2);
            for (int i = 0; i <= strips; ++i) {
                const qreal x = box.left() + box.width() * i / strips;
                corners << map(QPointF(x, box.top())) << map(QPointF(x, box.bottom()));
            }
            const QRectF bounds = corners.boundingRect();
            if (!bounds.isValid()) { n->visible = false; return; }
            const qreal scale = resolution(bounds, outputScale, pixelBudget);
            const QRect pixels = QTransform::fromScale(scale, scale).mapRect(bounds).adjusted(-1, -1, 1, 1).toAlignedRect();
            QImage out(pixels.size(), OmaColor::PaintFormat); out.fill(Qt::transparent);
            auto vertex = [&](int col, int side) { return Vertex{corners[col * 2 + side] * scale - pixels.topLeft(), QPointF(qreal(src.width()) * col / strips, side * src.height())}; };
            for (int i = 0; i < strips; ++i) {
                const Vertex a = vertex(i, 0), b = vertex(i + 1, 0), c = vertex(i + 1, 1), d = vertex(i, 1);
                triangle(out, src, a, b, c); triangle(out, src, a, c, d);
            }
            out.setColorSpace(OmaColor::iccSpace(doc.rootAttrs.value("omavector:svg-compositing") == QLatin1String("sRGB")
                ? QStringLiteral("sRGB") : OmaColor::linearSpace(doc.colorProfile)));
            QByteArray png; { QBuffer buffer(&png); buffer.open(QIODevice::WriteOnly); out.convertToFormat(QImage::Format_RGBA64).save(&buffer, "PNG"); }
            n->href = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
            n->rect = QRectF(pixels.x() / scale, pixels.y() / scale, pixels.width() / scale, pixels.height() / scale);
        } else {
            if (n->type == NodeType::Path) n->path = PathData::fromPainterPath(Effects::mapPath(n->path.toPainterPath(), map));
            for (const auto &c : n->children) warp(c.get(), map, alongScale, pixelBudget);
        }
    }
public:
    int clipSerial = 0;
    std::unique_ptr<Node> tree;
    BentArtwork(const Node *source, const Document &document, qreal stretch, qreal size, qreal scale, const BrushSources &nested)
        : doc(document), sourceScale(scale * std::max({qreal(1), stretch, size})), outputScale(scale) {
        int id = 0;
        const std::function<QString(const QString &)> nextId = [&](const QString &prefix) {
            QString key; do { key = prefix + QStringLiteral("-bent-%1").arg(++id); } while (doc.patterns.contains(key) || doc.clips.contains(key)); return key;
        };
        StampExpansion expansion{doc, nextId, true};
        expansion.sources.patterns.insert(nested.patterns); expansion.sources.clips.insert(nested.clips);
        tree = expansion.node(source);
        patterns = expansion.sources.patterns; patterns.insert(expansion.result.patterns);
        clips = expansion.sources.clips; clips.insert(expansion.result.clips);
        if (tree) { tree->owner = &doc; prepare(tree.get()); }
    }
    std::unique_ptr<Node> tile(const std::function<QPointF(const QPointF &)> &map, qreal stretch, int tiles, QMap<QString, ClipDef> &coverage) const {
        if (!tree) return nullptr;
        auto out = tree->clone(); out->owner = &doc;
        const int pixels = std::max(1024, int(16 * 1024 * 1024 / std::max<qsizetype>(1, tiles * images.size())));
        warp(out.get(), map, stretch, pixels);
        for (auto it = vectorClips.cbegin(); it != vectorClips.cend(); ++it) {
            ClipDef clip; clip.content = std::make_shared<Node>(NodeType::Group);
            auto path = std::make_unique<Node>(NodeType::Path);
            path->path = PathData::fromPainterPath(Effects::mapPath(it.value(), map));
            path->style.fillRule = it.value().fillRule();
            path->extraAttrs.insert(QStringLiteral("clip-rule"), it.value().fillRule() == Qt::OddEvenFill ? QStringLiteral("evenodd") : QStringLiteral("nonzero"));
            clip.content->appendChild(std::move(path)); coverage.insert(it.key(), clip);
        }
        return out;
    }
};

} // namespace

Brushes::Artwork Brushes::copyArtwork(const Document &source, const QString &symbol, const std::function<QString(const QString &)> &nextId) {
    Artwork out;
    QMap<QString, QString> symbolIds, patternIds, clipIds, nodeIds;
    std::function<QString(const QString &)> copySymbol, copyPattern, copyClip;
    std::function<void(Node *)> rewrite;
    auto paint = [&](Paint &p) {
        if (p.kind == Paint::Pattern) p.ref = copyPattern(p.ref);
        else if (p.isGradient()) p.ref.clear(); // Stops are resolved; the writer assigns a free gradient id.
        p.global.clear(); // A library carries the saved colour, independent of local global-colour names.
    };
    rewrite = [&](Node *root) {
        if (!root) return;
        std::vector<Node *> all{root}; root->collect(all);
        for (Node *n : all) {
            const QString id = nextId(QStringLiteral("brush-node"));
            if (!n->id.isEmpty()) nodeIds.insert(n->id, id);
            n->id = id;
        }
        // Assign siblings' ids before following dependencies, including
        // forward text-path references within this symbol.
        for (Node *n : all) {
            if (n->type == NodeType::Text && n->text.kind == TextData::OnPath && !n->text.pathRef.isEmpty() && !nodeIds.contains(n->text.pathRef)) {
                const QString pathId = nextId(QStringLiteral("brush-text-path"));
                nodeIds.insert(n->text.pathRef, pathId);
                if (const Node *target = source.findReferencedNode(n->text.pathRef)) {
                    // External text baselines must travel with the preset,
                    // including their ancestors' coordinate transforms.
                    SymbolDef dependency; dependency.content = std::make_shared<Node>(NodeType::Group);
                    auto path = std::make_unique<Node>(NodeType::Path); path->id = pathId;
                    path->path = PathData::fromPainterPath(target->worldTransform().map(target->localPath()));
                    path->style.fill = Paint::none(); path->style.stroke.paint = Paint::none();
                    dependency.content->appendChild(std::move(path));
                    out.symbols.insert(nextId(QStringLiteral("brush-baseline")), dependency);
                }
            }
            if (n->type == NodeType::Use && !n->symbolRef.isEmpty()) n->symbolRef = copySymbol(n->symbolRef);
            else if (n->type == NodeType::Use && n->href.startsWith(QLatin1Char('#'))) { n->symbolRef = copySymbol(n->href.mid(1)); n->href.clear(); }
            if (n->brush.isValid() && !n->brush.symbol.isEmpty()) n->brush.symbol = copySymbol(n->brush.symbol);
            if (!n->clipRef.isEmpty()) n->clipRef = copyClip(n->clipRef);
            if (!n->maskRef.isEmpty()) n->maskRef = copyClip(n->maskRef);
            paint(n->style.fill); paint(n->style.stroke.paint);
            for (AppearanceItem &item : n->style.extras) { paint(item.paint); paint(item.stroke.paint); }
            for (auto &o : n->overrides) { if (o.fill) paint(*o.fill); if (o.stroke) paint(*o.stroke); }
        }
    };
    copySymbol = [&](const QString &ref) -> QString {
        if (symbolIds.contains(ref)) return symbolIds.value(ref);
        const auto it = source.symbols.constFind(ref);
        const Node *element = it == source.symbols.cend() ? source.find(ref) : nullptr;
        if ((it == source.symbols.cend() && !element) || (it != source.symbols.cend() && !it->content)) return {};
        const QString id = nextId(QStringLiteral("brush-symbol"));
        symbolIds.insert(ref, id); // Reserve before recursion, including cyclic definitions.
        SymbolDef copy;
        if (element) { copy.content = std::make_shared<Node>(NodeType::Group); copy.content->appendChild(element->clone()); }
        else copy = it->deepCopy();
        rewrite(copy.content.get());
        out.symbols.insert(id, copy);
        return id;
    };
    copyPattern = [&](const QString &ref) -> QString {
        if (patternIds.contains(ref)) return patternIds.value(ref);
        const QString id = nextId(QStringLiteral("brush-pattern"));
        patternIds.insert(ref, id);
        const auto it = source.patterns.constFind(ref);
        if (it != source.patterns.cend()) { PatternDef copy = it->deepCopy(); rewrite(copy.content.get()); out.patterns.insert(id, copy); }
        return id; // Missing dependencies cannot accidentally resolve to unrelated local paint.
    };
    copyClip = [&](const QString &ref) -> QString {
        if (clipIds.contains(ref)) return clipIds.value(ref);
        const QString id = nextId(QStringLiteral("brush-clip"));
        clipIds.insert(ref, id);
        const auto it = source.clips.constFind(ref);
        if (it != source.clips.cend()) { ClipDef copy = it->deepCopy(); rewrite(copy.content.get()); out.clips.insert(id, copy); }
        return id;
    };
    out.symbol = copySymbol(symbol);
    // Text-path and instance-part references can point forward to another
    // copied node, so resolve them once the whole dependency graph exists.
    auto references = [&](Node *root) {
        if (!root) return;
        std::vector<Node *> all{root}; root->collect(all);
        for (Node *n : all) {
            if (n->href.startsWith(QLatin1Char('#')) && nodeIds.contains(n->href.mid(1))) n->href = QLatin1Char('#') + nodeIds.value(n->href.mid(1));
            if (nodeIds.contains(n->text.pathRef)) n->text.pathRef = nodeIds.value(n->text.pathRef);
            QMap<QString, NodeProps::PartOverride> overrides;
            for (auto it = n->overrides.cbegin(); it != n->overrides.cend(); ++it) overrides.insert(nodeIds.value(it.key(), it.key()), it.value());
            n->overrides = overrides;
        }
    };
    for (const auto &d : out.symbols) references(d.content.get());
    for (const auto &d : out.patterns) references(d.content.get());
    for (const auto &d : out.clips) references(d.content.get());
    return out;
}

QString Brushes::presetSignature(const Document &doc, const BrushSpec &brush) {
    if (!brush.isValid()) return {};
    const bool procedural = brush.kind == QLatin1String("bristle");
    int counter = 0;
    Artwork art;
    if (!procedural) {
        art = copyArtwork(doc, brush.symbol, [&](const QString &prefix) { return prefix + QString::number(++counter); });
        if (art.symbol.isEmpty()) return {};
    }
    Document canonical;
    canonical.initBlank(QSizeF(320, 100));
    canonical.symbols = art.symbols; canonical.patterns = art.patterns; canonical.clips = art.clips;
    auto path = std::make_unique<Node>(NodeType::Path);
    path->id = QStringLiteral("brush-preview");
    path->path = PathData::parse(QStringLiteral("M 30 50 C 100 10 220 90 290 50"));
    path->style.fill = Paint::none(); path->style.stroke.paint = Paint::solid(Qt::black);
    path->brush = brush; path->brush.symbol = procedural ? QString() : art.symbol;
    canonical.activeLayer()->appendChild(std::move(path));
    canonical.claimDefs();
    return canonical.toSvg();
}

bool Brushes::kindValid(const QString &kind) { return kind == QLatin1String("scatter") || kind == QLatin1String("art") || kind == QLatin1String("pattern") || kind == QLatin1String("bristle"); }
namespace { std::atomic<quint64> g_cacheGeneration{1}; }
quint64 Brushes::cacheGeneration() { return g_cacheGeneration; }
void Brushes::clearCache() { g_cache.clear(); g_boundsCache.clear(); g_sampleBytes = 0; g_cacheEpoch = ++g_cacheGeneration; }

namespace { thread_local Brushes::Work g_work; }
Brushes::Work Brushes::work() { return g_work; }
void Brushes::resetWork() { g_work = {}; }

namespace {
QList<BrushPiece> piecesImpl(const Node *n, const Document &doc, qreal deviceScale, QString *keyOut) {
    const auto epoch = g_cacheGeneration.load();
    if (epoch != g_cacheEpoch) { g_cache.clear(); g_boundsCache.clear(); g_sampleBytes=0; g_cacheEpoch=epoch; }
    if (!n || !n->brush.isValid() || !Brushes::kindValid(n->brush.kind)) return {};
    if (n->brush.kind == QLatin1String("bristle")) {
        const QPainterPath route = Effects::pathWithEffects(n->localPath(), n->style.effects);
        const qreal totalLen = route.length();
        if (totalLen < 1e-3) return {};
        QColor strokeCol = n->style.stroke.paint.kind != Paint::None ? n->style.stroke.paint.representative()
                         : (n->style.fill.kind != Paint::None ? n->style.fill.representative() : QColor(Qt::black));
        if (!strokeCol.isValid()) strokeCol = QColor(Qt::black);
        const QString key = QStringLiteral("bristle|") + n->brush.toString() + QLatin1Char('|')
            + strokeCol.name(QColor::HexArgb) + QLatin1Char('|') + hashPathFast(route);
        if (keyOut) *keyOut = key;
        const bool outermost = g_building.isEmpty();
        if (auto c = g_cache.constFind(key); outermost && c != g_cache.constEnd()) { ++g_work.hits; return c.value(); }
        QElapsedTimer expansionTimer; expansionTimer.start();
        struct Record {
            QElapsedTimer &timer;
            ~Record() { ++g_work.expansions; g_work.milliseconds += timer.nsecsElapsed() / 1e6; }
        } record{expansionTimer};
        if (g_cache.size() >= 64) Brushes::clearCache();
        const int count = std::clamp(int(std::lround(n->brush.spacing)), 3, 25);
        const qreal brushW = std::clamp<qreal>(n->brush.size, 1.5, 200.0);
        const qreal thickFrac = std::clamp<qreal>(n->brush.rotation > 0 ? n->brush.rotation / 100.0 : 0.45, 0.1, 1.0);
        const int samples = std::clamp(int(std::ceil(totalLen / 4.0)), 8, 240);
        // Sample the route spine and taper once; every bristle offsets from it.
        struct SpineSample { QPointF pt; QPointF norm; qreal t; qreal taperPow; };
        std::vector<SpineSample> spine(size_t(samples) + 1);
        for (int k = 0; k <= samples; ++k) {
            const qreal t = qreal(k) / qreal(samples);
            const QPointF pt = route.pointAtPercent(t);
            const qreal ang = qDegreesToRadians(-route.angleAtPercent(t));
            const QPointF norm(-std::sin(ang), std::cos(ang));
            const qreal taper = std::sin(std::clamp<qreal>(t, 0.0, 1.0) * M_PI);
            spine[size_t(k)] = {pt, norm, t, std::pow(taper, 0.35)};
        }
        QList<BrushPiece> out;
        out.reserve(count);
        std::vector<QPointF> leftPts(size_t(samples) + 1), rightPts(size_t(samples) + 1);
        uint32_t st = n->brush.seed * 2654435761u + 0x9E3779B9u;
        auto rnd = [&]() { st ^= st << 13; st ^= st >> 17; st ^= st << 5; return (st % 20001) / 10000.0 - 1.0; };
        for (int b = 0; b < count; ++b) {
            const qreal frac = count == 1 ? 0.0 : (qreal(b) / qreal(count - 1) - 0.5);
            const qreal baseOff = frac * brushW * 0.85 + rnd() * brushW * 0.06;
            const qreal strandW = std::max<qreal>(0.6, (brushW / qreal(count)) * thickFrac * (0.75 + 0.35 * (rnd() * 0.5 + 0.5)));
            const qreal op = std::clamp<qreal>(0.55 + 0.4 * (rnd() * 0.5 + 0.5), 0.3, 1.0);
            const qreal phase = rnd() * M_PI;
            for (int k = 0; k <= samples; ++k) {
                const SpineSample &s = spine[size_t(k)];
                const qreal wave = std::sin(s.t * 10.0 + phase) * brushW * 0.03;
                const QPointF center = s.pt + s.norm * (baseOff + wave);
                const qreal hw = strandW * 0.5 * s.taperPow;
                leftPts[size_t(k)] = center + s.norm * hw;
                rightPts[size_t(k)] = center - s.norm * hw;
            }
            QPainterPath ribbon;
            ribbon.moveTo(leftPts[0]);
            for (size_t k = 1; k < leftPts.size(); ++k) ribbon.lineTo(leftPts[k]);
            for (int k = samples; k >= 0; --k) ribbon.lineTo(rightPts[size_t(k)]);
            ribbon.closeSubpath();
            ribbon.setFillRule(Qt::WindingFill);
            BrushPiece piece;
            piece.path = ribbon;
            piece.paint = Paint::solid(strokeCol);
            piece.opacity = op;
            piece.name = QStringLiteral("Bristle %1").arg(b + 1);
            out << piece;
        }
        if (outermost) g_cache.insert(key, out);
        return out;
    }
    auto it = doc.symbols.constFind(n->brush.symbol);
    if (it == doc.symbols.constEnd() || !it->content) return {};
    const SymbolDef &def = it.value();
    // Like a regular stroke, row path effects reshape its route before
    // the stroke is painted. Raster effects run on the assembled artwork
    // in the renderer. Hashing this route keeps edits and undo cache-safe.
    const QPainterPath base = Effects::pathWithEffects(n->paintPath(), n->style.strokeEffects);
    const qreal length = base.length();
    if (base.isEmpty() || length <= 1e-6) return {};
    const QColor strokeKey = n->style.stroke.paint.kind == Paint::None ? QColor() : n->style.stroke.paint.representative();
    // Two samples per device pixel; powers of two avoid rebuilding for
    // every small zoom change. Source/output memory and dimension caps still apply.
    const qreal quality = 2 * std::pow(2., std::ceil(std::log2(std::clamp(std::isfinite(deviceScale) ? deviceScale : 1., .125, 64.))));
    // Nested source edits also invalidate flattened pieces and cached bounds.
    QString dependencies = QString::number(quintptr(&doc)) + QLatin1Char(':') + doc.filePath + QLatin1Char(':') + doc.colorProfile;
    for (const auto &d : doc.symbols) dependencies += QLatin1Char(':') + QString::number(d.revision);
    for (const auto &d : doc.patterns) dependencies += QLatin1Char(':') + QString::number(d.revision);
    const QString key = n->brush.toString() + QLatin1Char('|') + (n->brush.colorize.isEmpty() || !strokeKey.isValid() ? QString() : strokeKey.name(QColor::HexArgb)) + QLatin1Char('|') + dependencies + QLatin1Char('|')
        + hashPathFast(base)
        // Scatter copies are scale-free unless the stamp holds a brush of its own.
        + QLatin1Char('|') + QString::number(n->brush.kind == QLatin1String("scatter") && !(needsHierarchy(def.content.get()) && containsBrush(def.content.get(), doc)) ? 0 : quality);
    if (keyOut) *keyOut = key;
    const bool outermost = g_building.isEmpty();   // inside another brush, the symbols being built decide what a cycle keeps
    if (auto c = g_cache.constFind(key); outermost && c != g_cache.constEnd()) { ++g_work.hits; return c.value(); }
    QElapsedTimer expansionTimer; expansionTimer.start();
    struct Record {
        QElapsedTimer &timer;
        ~Record() { ++g_work.expansions; g_work.milliseconds += timer.nsecsElapsed() / 1e6; }
    } record{expansionTimer};
    if (g_cache.size() >= 64) Brushes::clearCache();

    const BrushSpec &b = n->brush;
    const QString mode = strokeKey.isValid() ? b.colorize : QString();
    const bool hierarchy = needsHierarchy(def.content.get());
    // Built under this brush's symbol: see g_building.
    g_building.append(b.symbol);
    struct Built { ~Built() { g_building.removeLast(); } } built;
    BrushSources sources;
    const auto source = hierarchy ? sourceArtwork(def.content.get(), doc, strokeKey, mode, 0, {}, 0, nullptr, deviceScale, &sources) : nullptr;
    QList<Flat> flat;
    if (!hierarchy) flatten(def.content.get(), doc, QTransform(), 1.0, 0, flat);
    const QRectF box = def.bounds();
    QList<BrushPiece> out;
    if ((!source && flat.isEmpty()) || box.width() <= 1e-6) { if (outermost) g_cache.insert(key, out); return out; }
    const qreal size = std::clamp<qreal>(b.size, 0.01, 100);
    const QPointF centre = box.center();
    auto push = [&](const QPainterPath &path, const Flat &f) {
        BrushPiece p; p.path = path; p.paint = colorizedPaint(f.paint, strokeKey, mode); p.opacity = f.opacity; p.blend = f.blend; p.name = f.name;
        out << p;
    };
    if (b.kind == QLatin1String("scatter")) {
        const qreal step = std::max<qreal>(0.5, box.width() * size * std::max<qreal>(b.spacing, 0.05));
        const bool single = b.spacingVariation == 0 && length + step * 1e-6 < step;
        qreal distance = single ? length / 2 : 0;
        for (int i = 0; i < 1000 && distance <= length + step * 1e-6; ++i) {
            const qreal s = std::min(length, distance);
            const Frame fr = frameAt(base, length, s);
            const qreal copySize = std::max<qreal>(0.01, size * (1 + b.sizeVariation * variation(b.seed, i, 0)));
            const qreal across = box.height() * size * b.scatter * variation(b.seed, i, 1);
            const QPointF pos = fr.p + QPointF(-fr.tan.y(), fr.tan.x()) * across;
            QTransform t;
            t.translate(pos.x(), pos.y());
            t.rotate((b.along ? std::atan2(fr.tan.y(), fr.tan.x()) * 180 / M_PI : 0) + b.rotation + b.rotationVariation * variation(b.seed, i, 2));
            t.scale(copySize, b.flip ? -copySize : copySize);
            t.translate(-centre.x(), -centre.y());
            if (source) {
                BrushPiece piece; piece.artwork = source->clone(); piece.artwork->owner = &doc;
                piece.artwork->transform = source->transform * t;
                piece.clips = sources.clips; piece.patterns = sources.patterns;
                piece.name = def.name();
                out << piece;
            } else for (const Flat &f : flat) push(t.map(f.path), f);
            if (single) break;
            // Fixed spacing retains the original multiplication exactly;
            // variable spacing still advances and respects the 1000 cap.
            distance = b.spacingVariation == 0 ? (i + 1) * step
                : distance + std::max<qreal>(0.5, step * (1 + b.spacingVariation * variation(b.seed, i, 3)));
        }
    } else {
        // Art: one copy over the whole length; pattern: tiles end to end,
        // each stretched a little so a whole number fits.
        const bool pattern = b.kind == QLatin1String("pattern");
        const qreal tileW = box.width() * size;
        const int tiles = pattern ? std::clamp(int(std::lround(length / std::max<qreal>(tileW, 0.5))), 1, 400) : 1;
        const qreal span = length / tiles;
        const auto bent = source ? std::make_unique<BentArtwork>(source.get(), doc, span / box.width(), size, quality, sources) : nullptr;
        for (int k = 0; k < tiles; ++k) {
            auto map = [&](const QPointF &p) {
                qreal u = (p.x() - box.left()) / box.width();
                if (!bent) u = std::clamp<qreal>(u, 0, 1);
                const qreal distance = (k + u) * span;
                Frame fr = frameAt(base, length, distance);
                // Source strokes, copies and shadows can extend beyond the
                // symbol's geometry. Continue the endpoint tangent there.
                if (bent) fr.p += fr.tan * (distance - std::clamp<qreal>(distance, 0, length));
                qreal off = (p.y() - centre.y()) * size;
                if (b.flip) off = -off;
                // Artwork y (down) goes across the path: the normal on its right-hand side.
                return fr.p + QPointF(-fr.tan.y(), fr.tan.x()) * off;
            };
            if (bent) { BrushPiece piece; piece.artwork = bent->tile(map, span / box.width(), tiles, piece.clips); piece.name = def.name(); out << piece; }
            else for (const Flat &f : flat) push(Effects::mapPath(f.path, map), f);
        }
    }
    qsizetype sampleBytes = 0;
    QSet<const Node *> counted;
    QSet<const QChar *> countedPixels;
    auto countImages = [&](Node *root) {
        if (!root || counted.contains(root)) return;
        counted.insert(root);
        std::vector<Node *> nodes{root}; root->collect(nodes);
        for (const Node *node : nodes) if (node->type == NodeType::Image && !countedPixels.contains(node->href.constData())) {
            // Cloned scatter stamps implicitly share their PNG QString. Count
            // that allocation once, so repeating one photo can reuse the cache.
            countedPixels.insert(node->href.constData());
            sampleBytes += node->href.size() * qsizetype(sizeof(QChar));
        }
    };
    for (const BrushPiece &piece : out) {
        countImages(piece.artwork.get());
        for (const auto &pattern : piece.patterns) countImages(pattern.content.get());
        for (const auto &clip : piece.clips) countImages(clip.content.get());
    }
    // Zoom buckets must not retain an unbounded collection of PNG samples.
    constexpr qsizetype sampleBudget = 64 * 1024 * 1024;
    if (g_sampleBytes + sampleBytes > sampleBudget) Brushes::clearCache();
    if (outermost && sampleBytes <= sampleBudget) { g_cache.insert(key, out); g_sampleBytes += sampleBytes; }
    return out;
}
} // namespace

QList<BrushPiece> Brushes::pieces(const Node *n, const Document &doc, qreal deviceScale) {
    return piecesImpl(n, doc, deviceScale, nullptr);
}

QRectF Brushes::bounds(const Node *n, const Document &doc) {
    QString key;
    const QList<BrushPiece> list = piecesImpl(n, doc, 1, &key);
    if (!key.isEmpty()) {
        if (auto it = g_boundsCache.constFind(key); it != g_boundsCache.cend()) return it.value();
    }
    QRectF r;
    for (const BrushPiece &p : list) {
        const QRectF b = p.artwork ? p.artwork->transform.mapRect(SceneRenderer::visualLocalBounds(p.artwork.get())) : p.path.controlPointRect();
        if (!b.isValid()) continue;
        r = r.isValid() ? r.united(b) : b;
    }
    if (!key.isEmpty() && g_building.isEmpty()) g_boundsCache.insert(key, r);
    return r;
}

bool Brushes::hasRasterArtwork(const Node *n, const Document &doc) {
    QSet<const Node *> visited;
    for (const BrushPiece &p : pieces(n, doc)) {
        BrushSources sources; sources.patterns = p.patterns; sources.clips = p.clips;
        if (p.artwork && rasterIn(p.artwork.get(), doc, visited, sources)) return true;
    }
    return false;
}

Brushes::Expansion Brushes::expand(const Node *n, const Document &doc, const std::function<QString(const QString &)> &nextId) {
    StampExpansion expansion{doc, nextId};
    const QTransform world = n ? n->worldTransform() : QTransform();
    const qreal scale = std::max({1., std::hypot(world.m11(), world.m12()), std::hypot(world.m21(), world.m22())});
    for (const BrushPiece &p : pieces(n, doc, 2 * scale)) {
        if (p.artwork) {
            auto source = importPiece(p, doc, expansion.sources);
            if (auto copy = expansion.node(source.get())) expansion.result.nodes.push_back(std::move(copy));
            continue;
        }
        if (p.path.isEmpty()) continue;
        auto c = std::make_unique<Node>(NodeType::Path);
        c->path = PathData::fromPainterPath(p.path);
        c->style.fill = p.paint;
        c->style.stroke.paint = Paint::none();
        c->style.opacity = p.opacity;
        c->style.blend = p.blend;
        c->style.fillRule = p.path.fillRule();
        c->name = p.name.isEmpty() ? QStringLiteral("Brush Piece") : p.name;
        expansion.result.nodes.push_back(std::move(c));
    }
    return std::move(expansion.result);
}
