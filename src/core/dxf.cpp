#include "dxf.h"
#include "vectorimport.h"
#include "document.h"
#include "node.h"
#include "liveobjects.h"
#include "textlayout.h"
#include "readbudget.h"
#include <QHash>
#include <QMap>
#include <QPainterPath>
#include <QRegularExpression>
#include <QSet>
#include <QTransform>
#include <algorithm>
#include <cmath>
#include <functional>
#include <stdexcept>
#include <vector>

namespace {

// ── shared: AutoCAD colour index ─────────────────────────────────────────

QColor aciColor(int index) {
    if (index <= 0 || index > 255) return Qt::black;
    switch (index) {
    case 1: return QColor(255, 0, 0); case 2: return QColor(255, 255, 0); case 3: return QColor(0, 255, 0); case 4: return QColor(0, 255, 255);
    case 5: return QColor(0, 0, 255); case 6: return QColor(255, 0, 255); case 7: return QColor(0, 0, 0); case 8: return QColor(65, 65, 65); case 9: return QColor(128, 128, 128);
    default: break;
    }
    if (index >= 250) { static const int g[] = {51, 91, 132, 173, 214, 255}; const int v = g[index - 250]; return QColor(v, v, v); }
    const int hueIndex = (index - 10) / 10, shade = (index - 10) % 10;
    static const int values[] = {255, 255, 165, 165, 127, 127, 76, 76, 38, 38};
    return QColor::fromHsvF(hueIndex * 15 / 360.0, shade % 2 ? 0.5 : 1.0, values[shade] / 255.0);
}
int nearestAci(const QColor &c) {
    int best = 7; double bestD = 1e9;
    for (int i = 1; i <= 255; ++i) {
        const QColor a = aciColor(i);
        const double d = std::pow(a.redF() - c.redF(), 2) + std::pow(a.greenF() - c.greenF(), 2) + std::pow(a.blueF() - c.blueF(), 2);
        if (d < bestD) { bestD = d; best = i; }
    }
    return best;
}

// ── reading ──────────────────────────────────────────────────────────────

struct Pair { int code; QString value; };
struct Entity { QString type; std::vector<Pair> pairs; std::vector<Entity> vertices; /* POLYLINE */
    QString first(int code, const QString &dflt = {}) const { for (const Pair &p : pairs) if (p.code == code) return p.value; return dflt; }
    double num(int code, double dflt = 0) const { const QString v = first(code); return v.isEmpty() ? dflt : v.toDouble(); }
    bool has(int code) const { for (const Pair &p : pairs) if (p.code == code) return true; return false; }
    std::vector<double> all(int code) const { std::vector<double> v; for (const Pair &p : pairs) if (p.code == code) v.push_back(p.value.toDouble()); return v; }
};
struct Layer { QString name; QColor color = Qt::black; bool off = false; };
struct Block { QString name; QPointF base; std::vector<Entity> entities; };

QString mtextPlain(QString s) {
    // Formatting codes out, paragraphs to newlines, the common symbols.
    static const QRegularExpression code(QStringLiteral("\\\\[fFHhWwQqAaCcTtLlOoKkpX][^;]*;"));
    s.replace(QLatin1String("\\P"), QLatin1String("\n")).replace(QLatin1String("\\~"), QLatin1String(" "));
    s.remove(code);
    s.remove(QLatin1String("\\L")).remove(QLatin1String("\\l")).remove(QLatin1String("\\O")).remove(QLatin1String("\\o")).remove(QLatin1String("\\K")).remove(QLatin1String("\\k"));
    s.remove(QLatin1Char('{')).remove(QLatin1Char('}'));
    s.replace(QLatin1String("%%d"), QStringLiteral("°")).replace(QLatin1String("%%p"), QStringLiteral("±")).replace(QLatin1String("%%c"), QStringLiteral("⌀")).replace(QLatin1String("%%D"), QStringLiteral("°")).replace(QLatin1String("%%P"), QStringLiteral("±")).replace(QLatin1String("%%C"), QStringLiteral("⌀"));
    s.remove(QLatin1String("%%u")).remove(QLatin1String("%%U")).remove(QLatin1String("%%o")).remove(QLatin1String("%%O"));
    s.replace(QLatin1String("\\\\"), QLatin1String("\\"));
    return s;
}

// A count read from the file as a double, without the undefined out-of-range cast.
int boundedInt(double v, int lo, int hi) { return std::isfinite(v) ? int(std::clamp(v, double(lo), double(hi))) : lo; }

// Circular arc through cubic segments (angles in degrees, counter-clockwise).
void addArc(QPainterPath &p, const QPointF &c, double rx, double ry, double a1, double a2, const QTransform &t = QTransform()) {
    // A counter-clockwise sweep of at most one full turn, whatever the file says.
    double total = a2 - a1;
    if (!std::isfinite(a1) || !std::isfinite(a2) || !std::isfinite(total)) return;
    if (total < 0) { total = std::fmod(total, 360.0); if (total < 0) total += 360; }
    total = std::min(total, 360.0);
    a1 = std::fmod(a1, 360.0);
    const int segs = std::max(1, int(std::ceil(total / 90.0)));
    const double step = total / segs;
    auto pt = [&](double deg) { return t.map(QPointF(c.x() + rx * std::cos(deg * M_PI / 180), c.y() + ry * std::sin(deg * M_PI / 180))); };
    if (p.elementCount() == 0) p.moveTo(pt(a1)); else p.lineTo(pt(a1));
    for (int s = 0; s < segs; ++s) {
        const double t0 = (a1 + step * s) * M_PI / 180, t1 = (a1 + step * (s + 1)) * M_PI / 180;
        const double k = 4.0 / 3.0 * std::tan((t1 - t0) / 4);
        const QPointF p0(c.x() + rx * std::cos(t0), c.y() + ry * std::sin(t0)), p3(c.x() + rx * std::cos(t1), c.y() + ry * std::sin(t1));
        const QPointF p1(p0.x() - k * rx * std::sin(t0), p0.y() + k * ry * std::cos(t0)), p2(p3.x() + k * rx * std::sin(t1), p3.y() - k * ry * std::cos(t1));
        p.cubicTo(t.map(p1), t.map(p2), t.map(p3));
    }
}
// A polyline vertex list with bulges (tan of a quarter of the arc angle).
QPainterPath polylinePath(const std::vector<QPointF> &pts, const std::vector<double> &bulges, bool closed) {
    QPainterPath p;
    if (pts.empty()) return p;
    p.moveTo(pts[0]);
    const size_t n = pts.size();
    for (size_t i = 0; i + (closed ? 0 : 1) < n; ++i) {
        const QPointF a = pts[i], b = pts[(i + 1) % n];
        const double bulge = i < bulges.size() ? bulges[i] : 0;
        if (std::abs(bulge) < 1e-9 || a == b) { p.lineTo(b); continue; }
        const double theta = 4 * std::atan(bulge);
        const double chord = std::hypot(b.x() - a.x(), b.y() - a.y());
        const double r = chord / (2 * std::sin(std::abs(theta) / 2));
        const QPointF mid((a.x() + b.x()) / 2, (a.y() + b.y()) / 2);
        const double d = std::sqrt(std::max(0.0, r * r - chord * chord / 4)) * (bulge < 0 ? -1 : 1);
        const QPointF perp(-(b.y() - a.y()) / chord, (b.x() - a.x()) / chord);
        const QPointF centre = mid + QPointF(perp.x() * d, perp.y() * d) * (std::abs(theta) > M_PI ? -1 : 1);
        double a1 = std::atan2(a.y() - centre.y(), a.x() - centre.x()) * 180 / M_PI, a2 = std::atan2(b.y() - centre.y(), b.x() - centre.x()) * 180 / M_PI;
        if (bulge > 0) { QPainterPath arc; addArc(arc, centre, r, r, a1, a2); p.connectPath(arc); }
        else { QPainterPath arc; addArc(arc, centre, r, r, a2, a1); p.connectPath(arc.toReversed()); }
    }
    if (closed) p.closeSubpath();
    return p;
}
// A B-spline (non-rational, any degree) as cubic Béziers by knot insertion,
// or sampled when the degree is not 3.
QPainterPath splinePath(int degree, std::vector<double> knots, std::vector<QPointF> ctrl, const std::vector<QPointF> &fit, bool closed) {
    QPainterPath p;
    if (ctrl.empty() && fit.size() >= 2) {
        // Fit points only: a Catmull-Rom curve through them.
        p.moveTo(fit[0]);
        for (size_t i = 0; i + 1 < fit.size(); ++i) {
            const QPointF p0 = i ? fit[i - 1] : fit[i], p1 = fit[i], p2 = fit[i + 1], p3 = i + 2 < fit.size() ? fit[i + 2] : fit[i + 1];
            p.cubicTo(p1 + (p2 - p0) / 6, p2 - (p3 - p1) / 6, p2);
        }
        if (closed) p.closeSubpath();
        return p;
    }
    // Degree and knots come from the file: anything unusable draws the control polygon.
    const bool finiteKnots = std::all_of(knots.begin(), knots.end(), [](double k) { return std::isfinite(k); });
    if (degree < 1 || degree > 32 || !finiteKnots || ctrl.size() < size_t(degree) + 1 || knots.size() < ctrl.size() + size_t(degree) + 1) { for (size_t i = 0; i < ctrl.size(); ++i) { if (i) p.lineTo(ctrl[i]); else p.moveTo(ctrl[i]); } return p; }
    knots.resize(ctrl.size() + size_t(degree) + 1);   // surplus knots have no control points
    // Knot insertion copies the polygon per knot; long splines are sampled instead.
    if (degree == 3 && ctrl.size() <= 4096) {
        // Insert every interior knot until it has multiplicity 3: the control points are then Bézier points.
        const size_t n = ctrl.size(); Q_UNUSED(n);
        for (size_t k = size_t(degree) + 1; k + size_t(degree) + 1 <= knots.size();) {
            ImportBudget::checkpoint();
            const double u = knots[k];
            size_t mult = 0; for (size_t j = k; j < knots.size() && knots[j] == u; ++j) ++mult;
            if (mult >= size_t(degree)) { k += mult; continue; }
            // Boehm's knot insertion at u (span index = k - 1)
            const size_t span = k - 1;
            std::vector<QPointF> next;
            for (size_t i = 0; i < ctrl.size() + 1; ++i) {
                if (i <= span - size_t(degree)) next.push_back(ctrl[i]);
                else if (i > span) next.push_back(ctrl[i - 1]);
                else { const double a = (u - knots[i]) / (knots[i + size_t(degree)] - knots[i]); next.push_back(ctrl[i - 1] * (1 - a) + ctrl[i] * a); }
            }
            ctrl = next; knots.insert(knots.begin() + long(k), u);
        }
        p.moveTo(ctrl[0]);
        for (size_t i = 0; i + 3 < ctrl.size(); i += 3) p.cubicTo(ctrl[i + 1], ctrl[i + 2], ctrl[i + 3]);
        if (closed) p.closeSubpath();
        return p;
    }
    // Other degrees: de Boor sampling.
    const double u0 = knots[size_t(degree)], u1 = knots[ctrl.size()];
    const int samples = int(ctrl.size()) * 8;
    size_t k = size_t(degree);
    for (int s = 0; s <= samples; ++s) {
        if (s % 1024 == 0) ImportBudget::checkpoint();
        const double u = u0 + (u1 - u0) * s / samples;
        while (k + 1 < ctrl.size() && u >= knots[k + 1]) ++k;   // u only grows, so the span does too
        std::vector<QPointF> d(ctrl.begin() + long(k - size_t(degree)), ctrl.begin() + long(k) + 1);
        for (int r = 1; r <= degree; ++r) for (int j = degree; j >= r; --j) { const size_t i = k - size_t(degree) + size_t(j); const double den = knots[i + size_t(degree) - size_t(r) + 1] - knots[i]; const double a = den == 0 ? 0 : (u - knots[i]) / den; d[size_t(j)] = d[size_t(j - 1)] * (1 - a) + d[size_t(j)] * a; }
        if (s == 0) p.moveTo(d[size_t(degree)]); else p.lineTo(d[size_t(degree)]);
    }
    if (closed) p.closeSubpath();
    return p;
}

class DxfReader {
public:
    explicit DxfReader(SvgBuilder &b, ImportReport *report) : m_b(b), m_report(report) {}
    bool read(const QByteArray &data, QString *error) {
        std::vector<Pair> pairs;
        ImportBudget::charge(ImportBudget::Decoded, qint64(data.size()) * 3);   // lines, then pairs
        const QList<QByteArray> lines = data.split('\n');
        ImportBudget::charge(ImportBudget::Decoded, qint64(lines.size()) * qint64(sizeof(QByteArray) + sizeof(Pair)));
        for (int i = 0; i + 1 < lines.size(); i += 2) {
            if (i % 4096 == 0) ImportBudget::checkpoint();
            bool ok = false; const int code = lines[i].trimmed().toInt(&ok);
            if (!ok) { if (error) *error = QStringLiteral("Not a DXF file: bad group code on line %1").arg(i + 1); return false; }
            QByteArray v = lines[i + 1]; if (v.endsWith('\r')) v.chop(1);
            pairs.push_back({code, QString::fromUtf8(v)});
        }
        QString section; size_t i = 0;
        while (i < pairs.size()) {
            if (i % 4096 == 0) ImportBudget::checkpoint();
            const Pair &p = pairs[i];
            if (p.code == 0 && p.value == QLatin1String("SECTION")) { section = i + 1 < pairs.size() ? pairs[i + 1].value : QString(); i += 2; continue; }
            if (p.code == 0 && p.value == QLatin1String("ENDSEC")) { section.clear(); ++i; continue; }
            if (p.code == 0 && p.value == QLatin1String("EOF")) break;
            if (section == QLatin1String("HEADER")) { if (p.code == 9) { const QString var = p.value; ++i; while (i < pairs.size() && pairs[i].code != 9 && pairs[i].code != 0) { header(var, pairs[i]); ++i; } continue; } ++i; continue; }
            if (p.code == 0 && (section == QLatin1String("TABLES") || section == QLatin1String("BLOCKS") || section == QLatin1String("ENTITIES"))) { Entity e = readEntity(pairs, i); handle(section, e); continue; }
            ++i;
        }
        emitAll();
        if (m_b.isEmpty()) { if (error) *error = QStringLiteral("The DXF has no drawable entities"); return false; }
        return true;
    }
    QRectF bounds() const { return m_bounds; }
    double unitScale() const { return m_scale; }

private:
    SvgBuilder &m_b;
    ImportReport *m_report; double m_scale = 72.0 / 25.4; bool m_unitsSet = false;
    QRectF m_bounds; QRectF m_extents;
    QMap<QString, Layer> m_layers; QStringList m_layerOrder;
    QHash<QString, Block> m_blocks; Block *m_currentBlock = nullptr;
    QHash<QString, QString> m_styleFonts;
    std::vector<Entity> m_entities;
    struct Item { QString layer, importLocation; QPainterPath path; bool fill = false, stroke = false; QColor color; double width = 0; double fillOpacity = 1; QString text; QPointF origin; double size = 0, rotation = 0; QString family; };
    std::vector<Item> m_items;
    static constexpr qint64 kMaxInstances = 100000;
    qint64 m_instances = 0;   // block instances drawn, across every level of nesting

    void header(const QString &var, const Pair &p) {
        if (var == QLatin1String("$INSUNITS") && p.code == 70) { m_unitsSet = p.value.toInt() != 0; static const QHash<int, double> ptPerUnit = {{1, 72.0}, {2, 864.0}, {3, 72.0 * 63360}, {4, 72.0 / 25.4}, {5, 72.0 / 2.54}, {6, 72.0 / 0.0254}, {8, 72.0 / 25400.0}, {9, 72.0 / 25.4 / 1000}, {10, 72.0 * 36}, {0, 72.0 / 25.4}}; m_scale = ptPerUnit.value(p.value.toInt(), 72.0 / 25.4); }
        if (var == QLatin1String("$EXTMIN")) { if (p.code == 10) m_extents.setLeft(p.value.toDouble()); if (p.code == 20) m_extents.setTop(p.value.toDouble()); }
        if (var == QLatin1String("$EXTMAX")) { if (p.code == 10) m_extents.setRight(p.value.toDouble()); if (p.code == 20) m_extents.setBottom(p.value.toDouble()); }
    }
    Entity readEntity(const std::vector<Pair> &pairs, size_t &i) {
        Entity e; e.type = pairs[i].value; ++i;
        while (i < pairs.size() && pairs[i].code != 0) { e.pairs.push_back(pairs[i]); ++i; }
        if (e.type == QLatin1String("POLYLINE")) {
            while (i < pairs.size() && pairs[i].code == 0 && pairs[i].value == QLatin1String("VERTEX")) e.vertices.push_back(readEntity(pairs, i));
            if (i < pairs.size() && pairs[i].code == 0 && pairs[i].value == QLatin1String("SEQEND")) readEntity(pairs, i);
        }
        return e;
    }
    void handle(const QString &section, const Entity &e) {
        if (section == QLatin1String("TABLES")) {
            if (e.type == QLatin1String("LAYER")) { Layer l; l.name = e.first(2, QStringLiteral("0")); const int aci = boundedInt(e.num(62, 7), -257, 257); l.off = aci < 0; l.color = e.has(420) ? QColor::fromRgb(uint(boundedInt(e.num(420), 0, 0xFFFFFF))) : aciColor(std::abs(aci)); if (!m_layers.contains(l.name)) m_layerOrder << l.name; m_layers.insert(l.name, l); }
            else if (e.type == QLatin1String("STYLE")) m_styleFonts.insert(e.first(2), e.first(3));
        } else if (section == QLatin1String("BLOCKS")) {
            if (e.type == QLatin1String("BLOCK")) { Block b; b.name = e.first(2); b.base = QPointF(e.num(10), e.num(20)); m_blocks.insert(b.name, b); m_currentBlock = &m_blocks[b.name]; }
            else if (e.type == QLatin1String("ENDBLK")) m_currentBlock = nullptr;
            else if (m_currentBlock) m_currentBlock->entities.push_back(e);
        } else if (section == QLatin1String("ENTITIES")) m_entities.push_back(e);
    }
    QColor entityColor(const Entity &e, const QString &layer, const QColor &blockColor) const {
        if (e.has(420)) return QColor::fromRgb(uint(boundedInt(e.num(420), 0, 0xFFFFFF)));
        const int aci = boundedInt(e.num(62, 256), -257, 257);
        if (aci == 0) return blockColor.isValid() ? blockColor : Qt::black;   // ByBlock
        if (aci == 256 || aci < 0) return m_layers.contains(layer) ? m_layers.value(layer).color : Qt::black;
        return aciColor(aci);
    }
    double lineWidthPt(const Entity &e) const { const int lw = int(e.num(370, -1)); return lw > 0 ? lw / 100.0 * 72.0 / 25.4 : 0.25 * 72.0 / 25.4; }
    QString fontFor(const QString &style) const {
        QString f = m_styleFonts.value(style);
        f = f.section(QLatin1Char('.'), 0, 0);
        if (f.isEmpty() || f.compare(QLatin1String("txt"), Qt::CaseInsensitive) == 0 || f.compare(QLatin1String("simplex"), Qt::CaseInsensitive) == 0 || f.compare(QLatin1String("romans"), Qt::CaseInsensitive) == 0) return QStringLiteral("Helvetica");
        QString out; for (int i = 0; i < f.size(); ++i) { if (i && f[i].isUpper() && f[i - 1].isLower()) out += QLatin1Char(' '); out += f[i]; }
        return out;
    }

    void convert(const Entity &e, const QTransform &t, const QString &inheritedLayer, const QColor &blockColor, int depth) {
        ImportBudget::charge(ImportBudget::Operations, 1);
        QString layer = e.first(8, QStringLiteral("0"));
        if (layer == QLatin1String("0") && !inheritedLayer.isEmpty()) layer = inheritedLayer;
        if (m_layers.contains(layer) && m_layers.value(layer).off) return;
        const QColor color = entityColor(e, layer, blockColor);
        Item it; it.layer = layer; it.color = color; it.width = lineWidthPt(e) / std::max(1e-9, std::sqrt(std::abs(t.determinant())) / m_scale);
        it.width = lineWidthPt(e);
        const QString type = e.type;
        auto pt = [&](int cx, int cy) { return t.map(QPointF(e.num(cx), e.num(cy))); };
        if (type == QLatin1String("LINE")) { it.path.moveTo(pt(10, 20)); it.path.lineTo(pt(11, 21)); it.stroke = true; }
        else if (type == QLatin1String("LWPOLYLINE")) {
            std::vector<QPointF> pts; std::vector<double> bulges;
            double bulge = 0; bool pending = false; double x = 0;
            for (const Pair &p : e.pairs) {
                if (p.code == 10) { if (pending) { bulges.push_back(bulge); } x = p.value.toDouble(); pending = true; bulge = 0; }
                else if (p.code == 20) pts.push_back(QPointF(x, p.value.toDouble()));
                else if (p.code == 42) bulge = p.value.toDouble();
            }
            if (pending) bulges.push_back(bulge);
            const bool closed = boundedInt(e.num(70), 0, 32767) & 1;
            it.path = t.map(polylinePath(pts, bulges, closed)); it.stroke = true;
        } else if (type == QLatin1String("POLYLINE")) {
            std::vector<QPointF> pts; std::vector<double> bulges;
            for (const Entity &v : e.vertices) { pts.push_back(QPointF(v.num(10), v.num(20))); bulges.push_back(v.num(42)); }
            it.path = t.map(polylinePath(pts, bulges, boundedInt(e.num(70), 0, 32767) & 1)); it.stroke = true;
        } else if (type == QLatin1String("CIRCLE")) { addArc(it.path, QPointF(e.num(10), e.num(20)), e.num(40), e.num(40), 0, 360, t); it.path.closeSubpath(); it.stroke = true; }
        else if (type == QLatin1String("ARC")) { addArc(it.path, QPointF(e.num(10), e.num(20)), e.num(40), e.num(40), e.num(50), e.num(51, 360), t); it.stroke = true; }
        else if (type == QLatin1String("ELLIPSE")) {
            const QPointF c(e.num(10), e.num(20)); const QPointF major(e.num(11), e.num(21)); const double ratio = e.num(40, 1);
            const double a = std::hypot(major.x(), major.y()), rot = std::atan2(major.y(), major.x()) * 180 / M_PI;
            QTransform et; et.translate(c.x(), c.y()); et.rotate(rot);
            const double s0 = e.num(41, 0) * 180 / M_PI, s1 = e.num(42, 2 * M_PI) * 180 / M_PI;
            addArc(it.path, QPointF(0, 0), a, a * ratio, s0, s1, et * t);
            if (std::abs((s1 - s0) - 360) < 1e-6) it.path.closeSubpath();
            it.stroke = true;
        } else if (type == QLatin1String("SPLINE")) {
            std::vector<QPointF> ctrl, fit; double x = 0; bool inFit = false;
            for (const Pair &p : e.pairs) { if (p.code == 10) { x = p.value.toDouble(); inFit = false; } else if (p.code == 20 && !inFit) ctrl.push_back(QPointF(x, p.value.toDouble())); else if (p.code == 11) { x = p.value.toDouble(); inFit = true; } else if (p.code == 21 && inFit) fit.push_back(QPointF(x, p.value.toDouble())); }
            it.path = t.map(splinePath(boundedInt(e.num(71, 3), -1, 64), e.all(40), ctrl, fit, boundedInt(e.num(70), 0, 32767) & 1)); it.stroke = true;
        } else if (type == QLatin1String("SOLID") || type == QLatin1String("3DFACE") || type == QLatin1String("TRACE")) {
            it.path.moveTo(pt(10, 20)); it.path.lineTo(pt(11, 21)); it.path.lineTo(pt(13, 23)); if (e.has(12)) it.path.lineTo(pt(12, 22)); it.path.closeSubpath(); it.fill = true;
        } else if (type == QLatin1String("HATCH")) {
            it.path = hatchPath(e, t); it.fill = true; it.fillOpacity = boundedInt(e.num(70), 0, 32767) & 1 ? 1.0 : 0.35;
            if (it.fillOpacity < 1) it.importLocation = "Layer " + layer + ", HATCH " + e.first(5);
            if (!it.importLocation.isEmpty() && m_report) m_report->add("dxf.pattern-hatch", "changed", 0, it.importLocation, "A pattern hatch was replaced with a solid fill at 35% opacity.");
        } else if (type == QLatin1String("LEADER")) {
            double x = 0; bool first = true; for (const Pair &p : e.pairs) { if (p.code == 10) x = p.value.toDouble(); else if (p.code == 20) { const QPointF q = t.map(QPointF(x, p.value.toDouble())); if (first) it.path.moveTo(q); else it.path.lineTo(q); first = false; } }
            it.stroke = true;
        } else if (type == QLatin1String("TEXT") || type == QLatin1String("ATTRIB") || type == QLatin1String("MTEXT")) {
            const bool mtext = type == QLatin1String("MTEXT");
            QString text = mtext ? mtextPlain(e.first(3) + e.first(1)) : e.first(1);
            text.replace(QLatin1String("%%d"), QStringLiteral("°")).replace(QLatin1String("%%p"), QStringLiteral("±")).replace(QLatin1String("%%c"), QStringLiteral("⌀"));
            const double height = e.num(40, 2.5);
            const double rotation = mtext && e.has(11) ? std::atan2(e.num(21), e.num(11)) * 180 / M_PI : e.num(50);
            QPointF origin(e.num(10), e.num(20));
            if (!mtext && (boundedInt(e.num(72), 0, 32767) != 0 || boundedInt(e.num(73), 0, 32767) != 0) && e.has(11)) origin = QPointF(e.num(11), e.num(21));
            const QStringList lineList = text.split(QLatin1Char('\n'));
            // MTEXT anchors its box at the attachment point; the first baseline sits one line down from the top.
            const double lineHeight = height * 5.0 / 3.0 * e.num(44, 1.0);
            int attach = mtext ? boundedInt(e.num(71, 1), 0, 32767) : 0;
            double firstShift = mtext ? -height : 0;
            if (mtext && attach >= 4 && attach <= 6) firstShift += (lineList.size() * lineHeight) / 2 - lineHeight / 2;
            if (mtext && attach >= 7) firstShift += (lineList.size() - 1) * lineHeight;
            if (!mtext) { const int valign = boundedInt(e.num(73), 0, 32767); if (valign == 3) firstShift = -height; else if (valign == 2) firstShift = -height / 2; }
            QTransform rt; rt.rotate(rotation);
            for (int k = 0; k < lineList.size(); ++k) {
                Item line = it;
                const QPointF o = origin + rt.map(QPointF(0, firstShift - k * lineHeight));
                line.text = lineList[k]; line.origin = t.map(o); line.size = height / 0.72; line.rotation = rotation; line.family = fontFor(e.first(7, QStringLiteral("STANDARD")));
                const double sc = std::sqrt(std::abs(t.determinant())); line.size *= sc;
                if (!line.text.trimmed().isEmpty()) { ImportBudget::charge(ImportBudget::Decoded, qint64(sizeof(Item)) + line.text.size() * 2); m_items.push_back(line); }
            }
            return;
        } else if (type == QLatin1String("INSERT") || type == QLatin1String("DIMENSION")) {
            const QString name = e.first(2);
            const auto found = m_blocks.constFind(name);
            if (found == m_blocks.constEnd() || depth > 8) return;
            const Block &blk = *found;
            QTransform bt;
            if (type == QLatin1String("INSERT")) {
                // Array counts come from the file: bound them, and every instance drawn, before the loop.
                const double colsIn = e.num(70, 1), rowsIn = e.num(71, 1);
                const qint64 cols = std::isfinite(colsIn) ? qint64(std::clamp(colsIn, 1.0, 1e6)) : 1, rows = std::isfinite(rowsIn) ? qint64(std::clamp(rowsIn, 1.0, 1e6)) : 1;
                if (cols * rows > kMaxInstances - m_instances) throw std::runtime_error("The DXF inserts more than 100,000 block instances.");
                m_instances += cols * rows;
                for (qint64 r = 0; r < rows; ++r) for (qint64 c = 0; c < cols; ++c) {
                    bt = QTransform();
                    bt.translate(e.num(10) + c * e.num(44), e.num(20) + r * e.num(45)); bt.rotate(e.num(50)); bt.scale(e.num(41, 1), e.num(42, 1)); bt.translate(-blk.base.x(), -blk.base.y());
                    for (const Entity &sub : blk.entities) convert(sub, bt * t, layer, color, depth + 1);
                }
            } else {
                if (m_instances >= kMaxInstances) throw std::runtime_error("The DXF inserts more than 100,000 block instances.");
                ++m_instances;
                for (const Entity &sub : blk.entities) convert(sub, t, layer, color, depth + 1);
            }
            return;
        } else return;   // POINT, VIEWPORT, IMAGE and the rest
        if (it.path.isEmpty()) return;
        ImportBudget::charge(ImportBudget::Decoded, qint64(it.path.elementCount()) * qint64(sizeof(QPainterPath::Element)) + qint64(sizeof(Item)));
        m_items.push_back(it);
    }
    QPainterPath hatchPath(const Entity &e, const QTransform &t) {
        QPainterPath all;
        const auto &ps = e.pairs;
        size_t i = 0;
        while (i < ps.size() && ps[i].code != 91) ++i;
        if (i >= ps.size()) return all;
        const int paths = ps[i].value.toInt(); ++i;
        for (int pth = 0; pth < paths && i < ps.size(); ++pth) {
            while (i < ps.size() && ps[i].code != 92) ++i;
            if (i >= ps.size()) break;
            const int flags = ps[i].value.toInt(); ++i;
            QPainterPath part;
            if (flags & 2) {
                // polyline boundary
                bool hasBulge = false, closed = true; int count = 0;
                while (i < ps.size() && ps[i].code != 10) { if (ps[i].code == 72) hasBulge = ps[i].value.toInt() != 0; if (ps[i].code == 73) closed = ps[i].value.toInt() != 0; if (ps[i].code == 93) count = ps[i].value.toInt(); ++i; }
                std::vector<QPointF> pts; std::vector<double> bulges; double x = 0;
                for (int k = 0; k < count && i < ps.size(); ) { if (ps[i].code == 10) x = ps[i].value.toDouble(); else if (ps[i].code == 20) { pts.push_back(QPointF(x, ps[i].value.toDouble())); if (!hasBulge) { bulges.push_back(0); ++k; } } else if (ps[i].code == 42) { bulges.push_back(ps[i].value.toDouble()); ++k; } else if (ps[i].code == 97 || ps[i].code == 92 || ps[i].code == 75) break; ++i; }
                part = polylinePath(pts, bulges, closed);
            } else {
                int edges = 0;
                while (i < ps.size() && ps[i].code != 93) ++i;
                if (i < ps.size()) { edges = ps[i].value.toInt(); ++i; }
                for (int ed = 0; ed < edges && i < ps.size(); ++ed) {
                    while (i < ps.size() && ps[i].code != 72) ++i;
                    if (i >= ps.size()) break;
                    const int etype = ps[i].value.toInt(); ++i;
                    Entity sub; while (i < ps.size() && ps[i].code != 72 && ps[i].code != 97 && ps[i].code != 92 && ps[i].code != 75) { sub.pairs.push_back(ps[i]); ++i; }
                    QPainterPath seg;
                    if (etype == 1) { seg.moveTo(sub.num(10), sub.num(20)); seg.lineTo(sub.num(11), sub.num(21)); }
                    else if (etype == 2) { const bool ccw = boundedInt(sub.num(73, 1), 0, 32767) != 0; double a1 = sub.num(50), a2 = sub.num(51); if (!ccw) { addArc(seg, QPointF(sub.num(10), sub.num(20)), sub.num(40), sub.num(40), 360 - a2, 360 - a1); QTransform m; m.translate(sub.num(10), sub.num(20)); m.scale(1, -1); m.translate(-sub.num(10), -sub.num(20)); seg = m.map(seg); } else addArc(seg, QPointF(sub.num(10), sub.num(20)), sub.num(40), sub.num(40), a1, a2); }
                    else if (etype == 3) { const QPointF c(sub.num(10), sub.num(20)); const QPointF major(sub.num(11), sub.num(21)); const double a = std::hypot(major.x(), major.y()), rot = std::atan2(major.y(), major.x()) * 180 / M_PI; QTransform et; et.translate(c.x(), c.y()); et.rotate(rot); addArc(seg, QPointF(0, 0), a, a * sub.num(40, 1), sub.num(50), sub.num(51, 360), et); }
                    else if (etype == 4) { std::vector<QPointF> ctrl, fit; double x = 0; bool inFit = false; for (const Pair &p : sub.pairs) { if (p.code == 10) { x = p.value.toDouble(); inFit = false; } else if (p.code == 20 && !inFit) ctrl.push_back(QPointF(x, p.value.toDouble())); else if (p.code == 11) { x = p.value.toDouble(); inFit = true; } else if (p.code == 21 && inFit) fit.push_back(QPointF(x, p.value.toDouble())); } seg = splinePath(boundedInt(sub.num(94, 3), -1, 64), sub.all(40), ctrl, fit, false); }
                    if (seg.isEmpty()) continue;
                    if (part.isEmpty()) part = seg;
                    else { // join: the edge may run backwards
                        const QPointF end = part.currentPosition();
                        const QPointF s0 = seg.elementAt(0), s1 = seg.currentPosition();
                        if (QLineF(end, s1).length() < QLineF(end, s0).length()) seg = seg.toReversed();
                        part.connectPath(seg);
                    }
                }
                if (!part.isEmpty()) part.closeSubpath();
            }
            all.addPath(t.map(part));
        }
        all.setFillRule(Qt::OddEvenFill);
        return all;
    }
    void emitAll() {
        QTransform scale = QTransform::fromScale(m_scale, m_scale);
        for (const Entity &e : m_entities) convert(e, scale, QString(), QColor(), 0);
        // Bounds from what was drawn (extents in the header are not always kept up to date).
        for (const Item &it : m_items) {
            QRectF r = it.text.isEmpty() ? it.path.controlPointRect().adjusted(-it.width, -it.width, it.width, it.width) : QRectF(it.origin.x(), it.origin.y() - it.size * 0.25, it.size * 0.6 * it.text.size(), it.size);
            m_bounds = m_bounds.isValid() ? m_bounds.united(r) : r;
        }
        // A drawing may not say what its units are, and nothing in it can: the same
        // numbers are a sign in millimetres or a page in points. Say what was assumed.
        QRectF drawn;   // the geometry alone: line widths are not drawing units
        for (const Item &it : m_items) if (it.text.isEmpty()) { const QRectF r = it.path.controlPointRect(); drawn = drawn.isValid() ? drawn.united(r) : r; }
        if (!drawn.isValid()) drawn = m_bounds;
        if (!m_unitsSet && m_report && m_bounds.isValid())
            m_report->add("dxf.units-assumed", "changed", 0, {}, QStringLiteral("The drawing does not state its units. Millimetres were assumed, which makes the artwork %1 × %2 mm. If it was drawn in points, scale it to 35.28%; if in inches, to 2540%.")
                .arg(QString::number(drawn.width() / m_scale, 'f', 1), QString::number(drawn.height() / m_scale, 'f', 1)));
        QStringList layers = m_layerOrder;
        for (const Item &it : m_items) if (!layers.contains(it.layer)) layers << it.layer;
        for (const QString &layer : layers) {
            bool any = false;
            for (const Item &it : m_items) if (it.layer == layer) { any = true; break; }
            if (!any) continue;
            m_b.beginGroup(layer);
            for (const Item &it : m_items) {
                if (it.layer != layer) continue;
                if (!it.text.isEmpty()) {
                    QTransform m; m.translate(it.origin.x(), it.origin.y()); m.rotate(it.rotation);
                    m_b.text(it.text, m, it.size, SvgBuilder::Font{it.family, 400, false}, SvgBuilder::colorName(it.color), 1);
                    continue;
                }
                if (it.fill) m_b.fillPath(it.path, QTransform(), SvgBuilder::colorName(it.color), it.path.fillRule() == Qt::OddEvenFill, it.fillOpacity, {}, it.importLocation.isEmpty() ? QString() : QStringLiteral(" omavector:dxf-hatch=\"%1\"").arg(it.importLocation.toHtmlEscaped()));
                if (it.stroke) { SvgBuilder::Stroke s; s.width = it.width; s.cap = 1; s.join = 1; m_b.strokePath(it.path, QTransform(), SvgBuilder::colorName(it.color), s, 1); }
            }
            m_b.endGroup();
        }
    }
};

// ── writing ──────────────────────────────────────────────────────────────

class DxfWriter {
public:
    DxfWriter(const Document &doc, const QRectF &area) : m_doc(doc), m_area(area) {}
    QByteArray write(int *skippedImages) {
        m_handle = 0x30;
        collectLayers();
        QByteArray out;
        out += header();
        out += "  0\nSECTION\n  2\nCLASSES\n  0\nENDSEC\n";
        out += tables();
        out += blocks();
        out += "  0\nSECTION\n  2\nENTITIES\n";
        for (const auto &layer : m_doc.root()->children) {
            if (!layer->visible) continue;
            m_currentLayer = layerName(layer.get());
            walk(layer.get(), layer->transform);
        }
        out += m_entities;
        out += "  0\nENDSEC\n";
        out += objects();
        out += "  0\nEOF\n";
        // $HANDSEED is written after the count is known.
        out.replace("HANDSEED_PLACEHOLDER", hex(m_handle + 1).toLatin1());
        if (skippedImages) *skippedImages = m_skippedImages;
        return out;
    }
private:
    const Document &m_doc; QRectF m_area;
    int m_handle = 0x30; int m_skippedImages = 0;
    QByteArray m_entities;
    QStringList m_layerNames; QHash<const Node *, QString> m_layerOf; QHash<QString, QColor> m_layerColor;
    QString m_currentLayer = QStringLiteral("0");
    const double k = 25.4 / 72.0;   // points → millimetres
    static QString hex(int v) { return QString::number(v, 16).toUpper(); }
    QString next() { return hex(++m_handle); }
    static QString fmt(double v) { QString s = QString::number(v, 'f', 4); if (s.contains('.')) { while (s.endsWith('0')) s.chop(1); if (s.endsWith('.')) s.chop(1); } return s == "-0" ? "0" : s; }
    QPointF map(const QPointF &p) const { return QPointF((p.x() - m_area.left()) * k, (m_area.bottom() - p.y()) * k); }
    static QString sanitize(QString n) { static const QRegularExpression bad(QStringLiteral("[<>/\\\\\":;?*|=`]")); n.remove(bad); n = n.trimmed(); return n.isEmpty() ? QStringLiteral("Layer") : n.left(200); }
    QString layerName(const Node *layer) { return m_layerOf.value(layer, QStringLiteral("0")); }
    void collectLayers() {
        QSet<QString> used;
        for (const auto &layer : m_doc.root()->children) {
            QString n = sanitize(layer->name.isEmpty() ? QStringLiteral("Layer") : layer->name); int i = 1; const QString base = n;
            while (used.contains(n) || n == QLatin1String("0")) n = base + QStringLiteral(" %1").arg(++i);
            used.insert(n); m_layerNames << n; m_layerOf.insert(layer.get(), n);
            // The layer colour: the first solid stroke or fill found inside.
            QColor c = Qt::black; std::vector<Node *> all; layer->collect(all);
            for (Node *x : all) { if (x->style.stroke.paint.kind == Paint::Color && x->style.stroke.width > 0) { c = x->style.stroke.paint.color; break; } if (x->style.fill.kind == Paint::Color) { c = x->style.fill.color; break; } }
            m_layerColor.insert(n, c);
        }
    }
    QByteArray header() const {
        const QPointF mn = map(m_area.bottomLeft()), mx = map(m_area.topRight());
        return QByteArray("  0\nSECTION\n  2\nHEADER\n  9\n$ACADVER\n  1\nAC1015\n  9\n$HANDSEED\n  5\nHANDSEED_PLACEHOLDER\n  9\n$INSUNITS\n 70\n4\n  9\n$MEASUREMENT\n 70\n1\n  9\n$LUNITS\n 70\n2\n  9\n$LWDISPLAY\n290\n1\n")
             + "  9\n$EXTMIN\n 10\n" + fmt(mn.x()).toLatin1() + "\n 20\n" + fmt(mn.y()).toLatin1() + "\n 30\n0\n  9\n$EXTMAX\n 10\n" + fmt(mx.x()).toLatin1() + "\n 20\n" + fmt(mx.y()).toLatin1() + "\n 30\n0\n  0\nENDSEC\n";
    }
    QByteArray tables() {
        QByteArray t = "  0\nSECTION\n  2\nTABLES\n";
        t += "  0\nTABLE\n  2\nVPORT\n  5\n8\n330\n0\n100\nAcDbSymbolTable\n 70\n1\n  0\nVPORT\n  5\n" + next().toLatin1() + "\n330\n8\n100\nAcDbSymbolTableRecord\n100\nAcDbViewportTableRecord\n  2\n*ACTIVE\n 70\n0\n 10\n0\n 20\n0\n 11\n1\n 21\n1\n 12\n" + fmt(m_area.width() * k / 2).toLatin1() + "\n 22\n" + fmt(m_area.height() * k / 2).toLatin1() + "\n 40\n" + fmt(m_area.height() * k).toLatin1() + "\n 41\n" + fmt(m_area.width() / std::max(1.0, m_area.height())).toLatin1() + "\n  0\nENDTAB\n";
        t += "  0\nTABLE\n  2\nLTYPE\n  5\n5\n330\n0\n100\nAcDbSymbolTable\n 70\n3\n";
        for (const char *name : {"ByBlock", "ByLayer", "Continuous"}) t += "  0\nLTYPE\n  5\n" + next().toLatin1() + "\n330\n5\n100\nAcDbSymbolTableRecord\n100\nAcDbLinetypeTableRecord\n  2\n" + QByteArray(name) + "\n 70\n0\n  3\n" + (QByteArray(name) == "Continuous" ? "Solid line" : "") + "\n 72\n65\n 73\n0\n 40\n0\n";
        t += "  0\nENDTAB\n";
        t += "  0\nTABLE\n  2\nLAYER\n  5\n2\n330\n0\n100\nAcDbSymbolTable\n 70\n" + QByteArray::number(m_layerNames.size() + 1) + "\n";
        t += "  0\nLAYER\n  5\n10\n330\n2\n100\nAcDbSymbolTableRecord\n100\nAcDbLayerTableRecord\n  2\n0\n 70\n0\n 62\n7\n  6\nContinuous\n370\n-3\n390\nF\n";
        for (const QString &n : m_layerNames) {
            const QColor c = m_layerColor.value(n);
            t += "  0\nLAYER\n  5\n" + next().toLatin1() + "\n330\n2\n100\nAcDbSymbolTableRecord\n100\nAcDbLayerTableRecord\n  2\n" + n.toUtf8() + "\n 70\n0\n 62\n" + QByteArray::number(nearestAci(c)) + "\n420\n" + QByteArray::number(int(c.rgb() & 0xFFFFFF)) + "\n  6\nContinuous\n370\n-3\n390\nF\n";
        }
        t += "  0\nENDTAB\n";
        t += "  0\nTABLE\n  2\nSTYLE\n  5\n3\n330\n0\n100\nAcDbSymbolTable\n 70\n1\n  0\nSTYLE\n  5\n" + next().toLatin1() + "\n330\n3\n100\nAcDbSymbolTableRecord\n100\nAcDbTextStyleTableRecord\n  2\nStandard\n 70\n0\n 40\n0\n 41\n1\n 50\n0\n 71\n0\n 42\n2.5\n  3\narial.ttf\n  4\n\n  0\nENDTAB\n";
        t += "  0\nTABLE\n  2\nVIEW\n  5\n6\n330\n0\n100\nAcDbSymbolTable\n 70\n0\n  0\nENDTAB\n";
        t += "  0\nTABLE\n  2\nUCS\n  5\n7\n330\n0\n100\nAcDbSymbolTable\n 70\n0\n  0\nENDTAB\n";
        t += "  0\nTABLE\n  2\nAPPID\n  5\n9\n330\n0\n100\nAcDbSymbolTable\n 70\n1\n  0\nAPPID\n  5\n12\n330\n9\n100\nAcDbSymbolTableRecord\n100\nAcDbRegAppTableRecord\n  2\nACAD\n 70\n0\n  0\nENDTAB\n";
        t += "  0\nTABLE\n  2\nDIMSTYLE\n  5\nA\n330\n0\n100\nAcDbSymbolTable\n 70\n0\n100\nAcDbDimStyleTable\n 71\n0\n  0\nENDTAB\n";
        t += "  0\nTABLE\n  2\nBLOCK_RECORD\n  5\n1\n330\n0\n100\nAcDbSymbolTable\n 70\n2\n";
        t += "  0\nBLOCK_RECORD\n  5\n1F\n330\n1\n100\nAcDbSymbolTableRecord\n100\nAcDbBlockTableRecord\n  2\n*Model_Space\n340\n22\n";
        t += "  0\nBLOCK_RECORD\n  5\n1B\n330\n1\n100\nAcDbSymbolTableRecord\n100\nAcDbBlockTableRecord\n  2\n*Paper_Space\n340\n1E\n";
        t += "  0\nENDTAB\n  0\nENDSEC\n";
        return t;
    }
    QByteArray blocks() const {
        return "  0\nSECTION\n  2\nBLOCKS\n"
               "  0\nBLOCK\n  5\n20\n330\n1F\n100\nAcDbEntity\n  8\n0\n100\nAcDbBlockBegin\n  2\n*Model_Space\n 70\n0\n 10\n0\n 20\n0\n 30\n0\n  3\n*Model_Space\n  1\n\n  0\nENDBLK\n  5\n21\n330\n1F\n100\nAcDbEntity\n  8\n0\n100\nAcDbBlockEnd\n"
               "  0\nBLOCK\n  5\n1C\n330\n1B\n100\nAcDbEntity\n 67\n1\n  8\n0\n100\nAcDbBlockBegin\n  2\n*Paper_Space\n 70\n0\n 10\n0\n 20\n0\n 30\n0\n  3\n*Paper_Space\n  1\n\n  0\nENDBLK\n  5\n1D\n330\n1B\n100\nAcDbEntity\n 67\n1\n  8\n0\n100\nAcDbBlockEnd\n"
               "  0\nENDSEC\n";
    }
    QByteArray objects() const {
        return "  0\nSECTION\n  2\nOBJECTS\n"
               "  0\nDICTIONARY\n  5\nC\n330\n0\n100\nAcDbDictionary\n281\n1\n  3\nACAD_GROUP\n350\nD\n  3\nACAD_LAYOUT\n350\n1A\n"
               "  0\nDICTIONARY\n  5\nD\n330\nC\n100\nAcDbDictionary\n281\n1\n"
               "  0\nDICTIONARY\n  5\n1A\n330\nC\n100\nAcDbDictionary\n281\n1\n  3\nLayout1\n350\n1E\n  3\nModel\n350\n22\n"
               "  0\nLAYOUT\n  5\n1E\n330\n1A\n100\nAcDbPlotSettings\n  1\n\n  2\nnone_device\n  4\n\n  6\n\n 40\n0\n 41\n0\n 42\n0\n 43\n0\n 44\n0\n 45\n0\n 46\n0\n 47\n0\n 48\n0\n 49\n0\n140\n0\n141\n0\n142\n1\n143\n1\n 70\n688\n 72\n0\n 73\n0\n 74\n5\n  7\n\n 75\n16\n147\n1\n148\n0\n149\n0\n100\nAcDbLayout\n  1\nLayout1\n 70\n1\n 71\n1\n 10\n0\n 20\n0\n 11\n12\n 21\n9\n 12\n0\n 22\n0\n 32\n0\n 14\n0\n 24\n0\n 34\n0\n 15\n0\n 25\n0\n 35\n0\n146\n0\n 13\n0\n 23\n0\n 33\n0\n 16\n1\n 26\n0\n 36\n0\n 17\n0\n 27\n1\n 37\n0\n 76\n0\n330\n1B\n"
               "  0\nLAYOUT\n  5\n22\n330\n1A\n100\nAcDbPlotSettings\n  1\n\n  2\nnone_device\n  4\n\n  6\n\n 40\n0\n 41\n0\n 42\n0\n 43\n0\n 44\n0\n 45\n0\n 46\n0\n 47\n0\n 48\n0\n 49\n0\n140\n0\n141\n0\n142\n1\n143\n1\n 70\n1712\n 72\n0\n 73\n0\n 74\n0\n  7\n\n 75\n0\n147\n1\n148\n0\n149\n0\n100\nAcDbLayout\n  1\nModel\n 70\n1\n 71\n0\n 10\n0\n 20\n0\n 11\n12\n 21\n9\n 12\n0\n 22\n0\n 32\n0\n 14\n0\n 24\n0\n 34\n0\n 15\n0\n 25\n0\n 35\n0\n146\n0\n 13\n0\n 23\n0\n 33\n0\n 16\n1\n 26\n0\n 36\n0\n 17\n0\n 27\n1\n 37\n0\n 76\n0\n330\n1F\n"
               "  0\nENDSEC\n";
    }
    QByteArray entityHead(const char *type, const char *subclass, const QColor &color, double widthPt) {
        static const int weights[] = {0, 5, 9, 13, 15, 18, 20, 25, 30, 35, 40, 50, 53, 60, 70, 80, 90, 100, 106, 120, 140, 158, 200, 211};
        int lw = -3;
        if (widthPt > 0) { const int target = int(std::lround(widthPt * k * 100)); lw = weights[0]; for (int w : weights) if (std::abs(w - target) < std::abs(lw - target)) lw = w; }
        QByteArray h = "  0\n" + QByteArray(type) + "\n  5\n" + next().toLatin1() + "\n330\n1F\n100\nAcDbEntity\n  8\n" + m_currentLayer.toUtf8() + "\n";
        if (color.isValid()) h += " 62\n" + QByteArray::number(nearestAci(color)) + "\n420\n" + QByteArray::number(int(color.rgb() & 0xFFFFFF)) + "\n";
        h += "370\n" + QByteArray::number(lw) + "\n100\n" + QByteArray(subclass) + "\n";
        return h;
    }
    void walk(const Node *n, const QTransform &t) {
        if (!n->visible || n->isGuide) return;
        if (n->type == NodeType::Layer || n->type == NodeType::Group) { for (const auto &c : n->children) walk(c.get(), c->transform * t); return; }
        if (n->type == NodeType::Use) { if (const Node *target = m_doc.useTarget(n)) { QTransform inner = QTransform::fromTranslate(n->rect.x(), n->rect.y()) * t; for (const auto &c : target->children) walk(c.get(), c->transform * inner); } return; }
        if (n->type == NodeType::Image) { ++m_skippedImages; return; }
        if (n->type == NodeType::Text) { text(n, t); return; }
        QPainterPath local;
        switch (n->type) {
        case NodeType::Rect: if (n->hasCustomCorners()) local = n->localPath(); else if (n->rx > 0 || n->ry > 0) local.addRoundedRect(n->rect, n->rx, n->ry); else local.addRect(n->rect); break;
        case NodeType::Ellipse: if (n->isArc()) local = n->path.toPainterPath(); if (local.isEmpty()) local.addEllipse(n->rect); break;
        case NodeType::Line: local.moveTo(n->p1); local.lineTo(n->p2); break;
        case NodeType::Path: local = n->path.toPainterPath(); break;
        default: return;
        }
        const QPainterPath world = t.map(local);
        const bool filled = n->style.fill.kind != Paint::None, stroked = n->style.stroke.paint.kind != Paint::None && n->style.stroke.width > 0;
        const QColor fillColor = n->style.fill.kind == Paint::Color ? n->style.fill.color : n->style.fill.representative();
        const QColor strokeColor = n->style.stroke.paint.kind == Paint::Color ? n->style.stroke.paint.color : n->style.stroke.paint.representative();
        const double width = n->style.stroke.width * std::sqrt(std::abs(t.determinant()));
        // A plain circle keeps its identity; everything else goes by subpath.
        if (n->type == NodeType::Ellipse && !n->isArc() && std::abs(n->rect.width() - n->rect.height()) < 1e-6 && t.isAffine() && std::abs(t.m11() - t.m22()) < 1e-6 && std::abs(t.m12()) < 1e-6 && std::abs(t.m21()) < 1e-6) {
            const QPointF c = map(t.map(n->rect.center())); const double r = n->rect.width() / 2 * std::abs(t.m11()) * k;
            if (filled) hatch(world, fillColor);
            m_entities += entityHead("CIRCLE", "AcDbCircle", stroked ? strokeColor : QColor(), stroked ? width : 0) + " 10\n" + fmt(c.x()).toLatin1() + "\n 20\n" + fmt(c.y()).toLatin1() + "\n 30\n0\n 40\n" + fmt(r).toLatin1() + "\n";
            return;
        }
        if (filled) hatch(world, fillColor);
        if (stroked || !filled) for (const QPainterPath &sub : subpaths(world)) outline(sub, stroked ? strokeColor : QColor(Qt::black), stroked ? width : 0);
    }
    static std::vector<QPainterPath> subpaths(const QPainterPath &p) {
        std::vector<QPainterPath> out; QPainterPath cur;
        for (int i = 0; i < p.elementCount(); ++i) {
            const auto e = p.elementAt(i);
            if (e.type == QPainterPath::MoveToElement) { if (!cur.isEmpty()) out.push_back(cur); cur = QPainterPath(); cur.moveTo(e.x, e.y); }
            else if (e.type == QPainterPath::LineToElement) cur.lineTo(e.x, e.y);
            else if (e.type == QPainterPath::CurveToElement) { cur.cubicTo(QPointF(e.x, e.y), QPointF(p.elementAt(i + 1).x, p.elementAt(i + 1).y), QPointF(p.elementAt(i + 2).x, p.elementAt(i + 2).y)); i += 2; }
        }
        if (!cur.isEmpty()) out.push_back(cur);
        return out;
    }
    static bool isClosed(const QPainterPath &sub) { return sub.elementCount() > 1 && QLineF(sub.elementAt(0), sub.currentPosition()).length() < 1e-6; }
    // One subpath as a LWPOLYLINE when it is all lines, else a cubic SPLINE.
    void outline(const QPainterPath &sub, const QColor &color, double widthPt) {
        bool curves = false; for (int i = 0; i < sub.elementCount(); ++i) if (sub.elementAt(i).type == QPainterPath::CurveToElement) curves = true;
        const bool closed = isClosed(sub);
        if (!curves) {
            QByteArray e = entityHead("LWPOLYLINE", "AcDbPolyline", color, widthPt);
            const int count = sub.elementCount() - (closed ? 1 : 0);
            e += " 90\n" + QByteArray::number(count) + "\n 70\n" + QByteArray::number(closed ? 1 : 0) + "\n 43\n0\n";
            for (int i = 0; i < count; ++i) { const QPointF q = map(sub.elementAt(i)); e += " 10\n" + fmt(q.x()).toLatin1() + "\n 20\n" + fmt(q.y()).toLatin1() + "\n"; }
            m_entities += e; return;
        }
        std::vector<QPointF> ctrl; std::vector<double> knots;
        ctrl.push_back(map(sub.elementAt(0)));
        int segs = 0;
        for (int i = 1; i < sub.elementCount(); ++i) {
            const auto e = sub.elementAt(i);
            if (e.type == QPainterPath::LineToElement) { const QPointF a = ctrl.back(), b = map(e); ctrl.push_back(a + (b - a) / 3); ctrl.push_back(a + (b - a) * 2 / 3); ctrl.push_back(b); ++segs; }
            else if (e.type == QPainterPath::CurveToElement) { ctrl.push_back(map(e)); ctrl.push_back(map(sub.elementAt(i + 1))); ctrl.push_back(map(sub.elementAt(i + 2))); i += 2; ++segs; }
        }
        for (int i = 0; i < 4; ++i) knots.push_back(0);
        for (int s = 1; s < segs; ++s) for (int i = 0; i < 3; ++i) knots.push_back(s);
        for (int i = 0; i < 4; ++i) knots.push_back(segs);
        QByteArray e = entityHead("SPLINE", "AcDbSpline", color, widthPt);
        e += "210\n0\n220\n0\n230\n1\n 70\n" + QByteArray::number(8 | (closed ? 1 : 0)) + "\n 71\n3\n 72\n" + QByteArray::number(int(knots.size())) + "\n 73\n" + QByteArray::number(int(ctrl.size())) + "\n 74\n0\n 42\n0.0000000001\n 43\n0.0000000001\n";
        for (double kv : knots) e += " 40\n" + fmt(kv).toLatin1() + "\n";
        for (const QPointF &c : ctrl) e += " 10\n" + fmt(c.x()).toLatin1() + "\n 20\n" + fmt(c.y()).toLatin1() + "\n 30\n0\n";
        m_entities += e;
    }
    // A solid HATCH bounded by the closed subpaths (lines and spline edges).
    void hatch(const QPainterPath &world, const QColor &color) {
        std::vector<QPainterPath> subs;
        for (const QPainterPath &s : subpaths(world)) if (s.elementCount() >= 3) subs.push_back(s);
        if (subs.empty()) return;
        QByteArray e = entityHead("HATCH", "AcDbHatch", color, 0);
        e += " 10\n0\n 20\n0\n 30\n0\n210\n0\n220\n0\n230\n1\n  2\nSOLID\n 70\n1\n 71\n0\n 91\n" + QByteArray::number(int(subs.size())) + "\n";
        for (const QPainterPath &sub : subs) {
            std::vector<QByteArray> edges;
            QPointF cur = map(sub.elementAt(0));
            for (int i = 1; i < sub.elementCount(); ++i) {
                const auto el = sub.elementAt(i);
                if (el.type == QPainterPath::LineToElement) { const QPointF b = map(el); edges.push_back(" 72\n1\n 10\n" + fmt(cur.x()).toLatin1() + "\n 20\n" + fmt(cur.y()).toLatin1() + "\n 11\n" + fmt(b.x()).toLatin1() + "\n 21\n" + fmt(b.y()).toLatin1() + "\n"); cur = b; }
                else if (el.type == QPainterPath::CurveToElement) {
                    const QPointF c1 = map(el), c2 = map(sub.elementAt(i + 1)), b = map(sub.elementAt(i + 2)); i += 2;
                    QByteArray s = " 72\n4\n 94\n3\n 73\n0\n 74\n0\n 95\n8\n 96\n4\n";
                    for (int kk = 0; kk < 8; ++kk) s += " 40\n" + QByteArray(kk < 4 ? "0" : "1") + "\n";
                    for (const QPointF &c : {cur, c1, c2, b}) s += " 10\n" + fmt(c.x()).toLatin1() + "\n 20\n" + fmt(c.y()).toLatin1() + "\n";
                    s += " 97\n0\n";
                    edges.push_back(s); cur = b;
                }
            }
            const QPointF start = map(sub.elementAt(0));
            if (QLineF(cur, start).length() > 1e-6) edges.push_back(" 72\n1\n 10\n" + fmt(cur.x()).toLatin1() + "\n 20\n" + fmt(cur.y()).toLatin1() + "\n 11\n" + fmt(start.x()).toLatin1() + "\n 21\n" + fmt(start.y()).toLatin1() + "\n");
            e += " 92\n1\n 93\n" + QByteArray::number(int(edges.size())) + "\n";
            for (const QByteArray &ed : edges) e += ed;
            e += " 97\n0\n";
        }
        e += " 75\n1\n 76\n1\n 98\n1\n 10\n0\n 20\n0\n";
        m_entities += e;
    }
    void text(const Node *n, const QTransform &t) {
        const TextLayoutResult &lay = n->textLayout();
        const QColor color = n->style.fill.kind == Paint::Color ? n->style.fill.color : n->style.fill.representative();
        const double scale = std::sqrt(std::abs(t.determinant()));
        const double angle = -std::atan2(t.m12(), t.m11()) * 180 / M_PI;   // SVG y-down → DXF y-up flips the sense
        for (const TextLine &line : lay.lines) {
            if (line.text.trimmed().isEmpty()) continue;
            const QPointF o = map(t.map(line.origin));
            QByteArray e = entityHead("TEXT", "AcDbText", color, 0);
            e += " 10\n" + fmt(o.x()).toLatin1() + "\n 20\n" + fmt(o.y()).toLatin1() + "\n 30\n0\n 40\n" + fmt(n->text.size * scale * 0.72 * k).toLatin1() + "\n  1\n" + line.text.toUtf8() + "\n 50\n" + fmt(angle).toLatin1() + "\n  7\nStandard\n100\nAcDbText\n";
            m_entities += e;
        }
    }
};
}

bool DxfIO::looksLikeDxf(const QByteArray &head) {
    const QByteArray h = head.left(256).trimmed();
    return h.startsWith("0\r\nSECTION") || h.startsWith("0\nSECTION") || h.startsWith("999") || (h.startsWith("0") && head.contains("SECTION") && head.contains("HEADER")) || (h.startsWith("0") && head.contains("ENTITIES"));
}

QString DxfIO::toSvg(const QByteArray &dxf, QString *error, const QString &title, ImportReport *report) {
    if (report) *report = {title.isEmpty() ? QStringLiteral("DXF artwork") : title, "DXF", 1};
    ImportBudget budget;
    try {
        SvgBuilder b;
        DxfReader reader(b, report);
        if (!reader.read(dxf, error)) return {};
        QRectF box = reader.bounds();
        if (!box.isValid() || box.isEmpty()) box = QRectF(0, 0, 100, 100);
        box.adjust(-2, -2, 2, 2);
        QString svg = b.finish(box, title);
        ImportBudget::checkpoint();
        return svg;
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return {}; }
}

QByteArray DxfIO::fromDocument(const Document &doc, const QRectF &area, QString *error, int *skippedImages) {
    if (area.isEmpty()) { if (error) *error = QStringLiteral("Nothing to export"); return {}; }
    if (LiveObjects::needsExpansion(doc)) {
        if (const auto copy = LiveObjects::expandedCopy(doc)) return fromDocument(*copy, area, error, skippedImages);
    }
    DxfWriter w(doc, area);
    return w.write(skippedImages);
}
