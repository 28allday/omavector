// Additional Illustrator-style canvas tools:
//   Liquify (Warp / Twirl / Pucker / Bloat / Scallop / Crystallize / Wrinkle),
//   Join, Shaper, Blend, Symbol Sprayer, Slice, Live Paint Selection,
//   Perspective Selection, and Graph.
#include "canvasitem.h"
#include "backend.h"
#include "overlaypainter.h"
#include "core/commands.h"
#include "core/effects.h"
#include "core/geometry.h"
#include "core/liveobjects.h"
#include "core/livepaint.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineF>
#include <QPainterPathStroker>
#include <QScopeGuard>
#include <QtMath>
#include <algorithm>
#include <cmath>

namespace {
constexpr qreal kSliceHitTol = 7.0;
constexpr qreal kToolHitTol = 7.0;

QRectF resizedSliceRect(const QRectF &before, int handle, const QPointF &cur, bool keepRatio) {
    qreal l = before.left(), r = before.right(), t = before.top(), b = before.bottom();
    if (handle == 0 || handle == 6 || handle == 7) l = cur.x();
    if (handle == 2 || handle == 3 || handle == 4) r = cur.x();
    if (handle == 0 || handle == 1 || handle == 2) t = cur.y();
    if (handle == 4 || handle == 5 || handle == 6) b = cur.y();
    if (r < l) std::swap(l, r);
    if (b < t) std::swap(t, b);
    QRectF out(QPointF(l, t), QPointF(r, b));
    if (keepRatio && before.width() > 1e-3 && before.height() > 1e-3 && handle % 2 == 0) {
        const qreal ratio = before.width() / before.height();
        qreal w = out.width(), h = out.height();
        if (w / std::max<qreal>(1e-3, h) > ratio) h = w / ratio;
        else w = h * ratio;
        if (handle == 0) out = QRectF(before.right() - w, before.bottom() - h, w, h);
        else if (handle == 2) out = QRectF(before.left(), before.bottom() - h, w, h);
        else if (handle == 4) out = QRectF(before.left(), before.top(), w, h);
        else out = QRectF(before.right() - w, before.top(), w, h);
    }
    if (out.width() < 4) out.setWidth(4);
    if (out.height() < 4) out.setHeight(4);
    return out;
}

// Subdivide long segments touching the brush radius so shapes with few initial
// anchors deform smoothly under Liquify without unbounded anchor growth.
void subdivideNear(PathData &pd, const QTransform &world, const QPointF &centerDoc, qreal radius) {
    const qreal maxSeg = std::max<qreal>(4.0, radius * 0.16);
    for (SubPath &sp : pd.subs) {
        if (sp.anchors.size() < 2) continue;
        for (int pass = 0; pass < 3 && sp.anchors.size() < 420; ++pass) {
            bool splitAny = false;
            const int segCount = sp.closed ? sp.anchors.size() : sp.anchors.size() - 1;
            for (int i = segCount - 1; i >= 0 && sp.anchors.size() < 420; --i) {
                const int j = (i + 1) % sp.anchors.size();
                const Anchor &a = sp.anchors[i], &b = sp.anchors[j];
                const QPointF wa = world.map(a.p), wb = world.map(b.p);
                const QPointF c[4] = {a.p, a.out, b.in, b.p};
                const QPointF wm = world.map(PathData::cubicAt(c, 0.5));
                const qreal segLen = QLineF(wa, wm).length() + QLineF(wm, wb).length();
                if (segLen <= maxSeg) continue;
                const qreal dMin = std::min({QLineF(wa, centerDoc).length(),
                                             QLineF(wb, centerDoc).length(),
                                             QLineF(wm, centerDoc).length()});
                if (dMin > radius * 1.15) continue;
                // Split cubic at t = 0.5 using de Casteljau.
                const QPointF p01 = (c[0] + c[1]) * 0.5;
                const QPointF p12 = (c[1] + c[2]) * 0.5;
                const QPointF p23 = (c[2] + c[3]) * 0.5;
                const QPointF p012 = (p01 + p12) * 0.5;
                const QPointF p123 = (p12 + p23) * 0.5;
                const QPointF mid = (p012 + p123) * 0.5;
                sp.anchors[i].out = p01;
                sp.anchors[j].in = p23;
                Anchor ins;
                ins.p = mid; ins.in = p012; ins.out = p123;
                ins.type = Anchor::Smooth;
                sp.anchors.insert(i + 1, ins);
                splitAny = true;
            }
            if (!splitAny) break;
        }
    }
}

QPointF liquifyDisplace(const QString &mode, const QPointF &pt, const QPointF &center,
                        const QPointF &delta, qreal radius, qreal intensity, bool reverse) {
    const QPointF v = pt - center;
    const qreal dist = std::hypot(v.x(), v.y());
    if (dist >= radius || radius <= 1e-6) return pt;
    const qreal falloff = 0.5 * (1.0 + std::cos(M_PI * dist / radius));
    const qreal w = falloff * std::clamp<qreal>(intensity, 0.05, 1.0);
    const qreal sign = reverse ? -1.0 : 1.0;

    if (mode == QLatin1String("warp")) {
        return pt + delta * w;
    }
    if (mode == QLatin1String("twirl")) {
        const qreal angle = sign * w * 0.35;
        const qreal c = std::cos(angle), s = std::sin(angle);
        return center + QPointF(v.x() * c - v.y() * s, v.x() * s + v.y() * c);
    }
    if (mode == QLatin1String("pucker")) {
        return pt - v * (w * 0.24 * sign);
    }
    if (mode == QLatin1String("bloat")) {
        return pt + v * (w * 0.24 * sign);
    }
    if (mode == QLatin1String("scallop")) {
        const qreal ang = std::atan2(v.y(), v.x());
        const qreal ridge = 0.5 + 0.5 * std::sin(ang * 7.0);
        return pt - v * (w * 0.28 * ridge * sign);
    }
    if (mode == QLatin1String("crystallize")) {
        const qreal ang = std::atan2(v.y(), v.x());
        const qreal spike = 0.5 + 0.5 * std::cos(ang * 8.0);
        return pt + v * (w * 0.32 * spike * sign);
    }
    if (mode == QLatin1String("wrinkle")) {
        QPointF dir = delta;
        const qreal dl = std::hypot(dir.x(), dir.y());
        QPointF perp = dl > 1e-3 ? QPointF(-dir.y() / dl, dir.x() / dl) : QPointF(0, 1);
        const qreal phase = (pt.x() * 0.37 + pt.y() * 0.29);
        const qreal amp = std::sin(phase) * std::max<qreal>(2.0, radius * 0.08) * w * sign;
        return pt + perp * amp;
    }
    return pt + delta * w;
}

bool ensureEditablePath(Node *n) {
    if (!n || !n->effectivelyVisible() || n->effectivelyLocked()) return false;
    if (n->type == NodeType::Path) return !n->path.isEmpty();
    if (n->type == NodeType::Rect || n->type == NodeType::Ellipse || n->type == NodeType::Line) {
        const QPainterPath lp = n->localPath();
        if (lp.isEmpty()) return false;
        const bool wasLine = n->type == NodeType::Line;
        n->type = NodeType::Path;
        n->path = PathData::fromPainterPath(lp, {!wasLine});
        n->extraAttrs.remove(QStringLiteral("omavector:shape"));
        return !n->path.isEmpty();
    }
    return false;
}

qreal distPointToPolyline(const QPointF &p, const QList<QPointF> &poly) {
    if (poly.isEmpty()) return 1e18;
    if (poly.size() == 1) return QLineF(p, poly.first()).length();
    qreal best = 1e18;
    for (int i = 0; i + 1 < poly.size(); ++i) {
        const QPointF a = poly[i], b = poly[i + 1];
        const QPointF ab = b - a;
        const qreal len2 = ab.x() * ab.x() + ab.y() * ab.y();
        const qreal t = len2 > 1e-9 ? std::clamp<qreal>(QPointF::dotProduct(p - a, ab) / len2, 0.0, 1.0) : 0.0;
        const QPointF proj = a + ab * t;
        best = std::min(best, QLineF(p, proj).length());
    }
    return best;
}

bool segmentIntersection(const QPointF &a, const QPointF &b, const QPointF &c, const QPointF &d, QPointF *out);

qreal distSegmentToPolyline(const QPointF &s0, const QPointF &s1, const QList<QPointF> &poly) {
    if (poly.isEmpty()) return 1e18;
    qreal best = std::min(distPointToPolyline(s0, poly), distPointToPolyline(s1, poly));
    const QList<QPointF> seg = {s0, s1};
    for (int i = 0; i < poly.size(); ++i) {
        best = std::min(best, distPointToPolyline(poly[i], seg));
        if (i + 1 < poly.size() && segmentIntersection(s0, s1, poly[i], poly[i + 1], nullptr))
            return 0.0;
    }
    return best;
}

bool segmentIntersection(const QPointF &a, const QPointF &b, const QPointF &c, const QPointF &d, QPointF *out) {
    const QPointF r = b - a, s = d - c;
    const qreal denom = r.x() * s.y() - r.y() * s.x();
    if (std::abs(denom) < 1e-9) return false;
    const QPointF qp = c - a;
    const qreal t = (qp.x() * s.y() - qp.y() * s.x()) / denom;
    const qreal u = (qp.x() * r.y() - qp.y() * r.x()) / denom;
    if (t < 0.0 || t > 1.0 || u < 0.0 || u > 1.0) return false;
    if (out) *out = a + r * t;
    return true;
}

// Douglas-Peucker simplification for Shaper gesture classification.
void dpSimplify(const QList<QPointF> &pts, int a, int b, qreal eps, QList<bool> &keep) {
    if (b <= a + 1) return;
    const QPointF pa = pts[a], pb = pts[b];
    const QPointF ab = pb - pa;
    const qreal len = std::hypot(ab.x(), ab.y());
    qreal maxD = -1; int idx = -1;
    for (int i = a + 1; i < b; ++i) {
        const qreal d = len > 1e-9
            ? std::abs(ab.x() * (pts[i].y() - pa.y()) - ab.y() * (pts[i].x() - pa.x())) / len
            : QLineF(pa, pts[i]).length();
        if (d > maxD) { maxD = d; idx = i; }
    }
    if (maxD > eps && idx > a && idx < b) {
        keep[idx] = true;
        dpSimplify(pts, a, idx, eps, keep);
        dpSimplify(pts, idx, b, eps, keep);
    }
}

QList<QPointF> simplifyPolyline(const QList<QPointF> &pts, qreal eps) {
    if (pts.size() <= 2) return pts;
    QList<bool> keep(pts.size(), false);
    keep.first() = keep.last() = true;
    dpSimplify(pts, 0, pts.size() - 1, eps, keep);
    QList<QPointF> out;
    for (int i = 0; i < pts.size(); ++i) if (keep[i]) out << pts[i];
    return out;
}

struct GraphRow {
    QString label;
    QList<qreal> values;
};

constexpr int kGraphMaxRows = 500;
constexpr int kGraphMaxSeries = 12;

QList<GraphRow> parseGraphData(const QString &raw, bool *truncated = nullptr) {
    QList<GraphRow> rows;
    if (truncated) *truncated = false;
    const QStringList lines = raw.split(QChar('\n'), Qt::SkipEmptyParts);
    for (const QString &line : lines) {
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty()) continue;
        if (rows.size() >= kGraphMaxRows) { if (truncated) *truncated = true; break; }
        const QStringList parts = trimmed.split(trimmed.contains(QChar('\t')) ? QChar('\t') : QChar(','), Qt::KeepEmptyParts);
        if (parts.isEmpty()) continue;
        GraphRow row;
        bool firstIsNum = false;
        const qreal v0 = parts[0].trimmed().toDouble(&firstIsNum);
        int start = 0;
        if (firstIsNum && parts.size() >= 1) {
            row.label = QString::number(rows.size() + 1);
            row.values << std::max<qreal>(0.0, v0);
            start = 1;
        } else {
            row.label = parts[0].trimmed();
            start = 1;
        }
        for (int i = start; i < parts.size(); ++i) {
            bool ok = false;
            const qreal v = parts[i].trimmed().toDouble(&ok);
            if (!ok || !std::isfinite(v)) continue;
            if (row.values.size() >= kGraphMaxSeries) { if (truncated) *truncated = true; break; }
            row.values << std::max<qreal>(0.0, v);
        }
        if (!row.values.isEmpty()) rows << row;
    }
    if (rows.isEmpty()) {
        rows = {{QStringLiteral("A"), {35, 22}}, {QStringLiteral("B"), {52, 38}},
                {QStringLiteral("C"), {44, 58}}, {QStringLiteral("D"), {70, 49}}};
    }
    return rows;
}

std::unique_ptr<Node> buildGraphGroup(Document *doc, const QRectF &box, const QString &typeIn, const QString &dataIn, bool *truncated = nullptr) {
    const QString type = QStringList{QStringLiteral("column"), QStringLiteral("bar"), QStringLiteral("line"), QStringLiteral("pie"), QStringLiteral("area")}.contains(typeIn)
        ? typeIn : QStringLiteral("column");
    const QList<GraphRow> rows = parseGraphData(dataIn, truncated);
    int seriesCount = 0;
    qreal maxVal = 1.0;
    for (const GraphRow &r : rows) {
        seriesCount = std::max<int>(seriesCount, r.values.size());
        for (qreal v : r.values) maxVal = std::max(maxVal, v);
    }
    if (seriesCount <= 0) seriesCount = 1;
    // Nice ceiling so bars/lines don't slam against the top edge.
    const qreal scaleMax = maxVal <= 1e-6 ? 10.0 : maxVal * 1.1;

    static const QList<QColor> palette = {
        QColor(0x27, 0xA8, 0xE0), QColor(0xF5, 0x82, 0x31), QColor(0x3C, 0xB4, 0x4B),
        QColor(0x91, 0x1E, 0xB4), QColor(0xE6, 0x19, 0x4B), QColor(0x42, 0xD4, 0xF4)
    };

    auto g = std::make_unique<Node>(NodeType::Group);
    g->id = doc->nextId(QStringLiteral("graph"));
    g->name = QStringLiteral("Graph (%1)").arg(type);
    QJsonObject meta;
    meta[QStringLiteral("type")] = type;
    meta[QStringLiteral("x")] = box.x();
    meta[QStringLiteral("y")] = box.y();
    meta[QStringLiteral("w")] = box.width();
    meta[QStringLiteral("h")] = box.height();
    meta[QStringLiteral("data")] = dataIn;
    g->extraAttrs[QStringLiteral("omavector:graph")] = QString::fromUtf8(QJsonDocument(meta).toJson(QJsonDocument::Compact));

    const qreal padL = (type == QLatin1String("pie")) ? 12.0 : 38.0;
    const qreal padR = 14.0, padT = 16.0;
    const qreal padB = (type == QLatin1String("pie")) ? 12.0 : 28.0;
    const QRectF plot(box.x() + padL, box.y() + padT,
                      std::max<qreal>(24.0, box.width() - padL - padR),
                      std::max<qreal>(24.0, box.height() - padT - padB));

    auto makeLine = [&](const QPointF &a, const QPointF &b, const QColor &col, qreal w, const QString &name) {
        auto ln = std::make_unique<Node>(NodeType::Line);
        ln->id = doc->nextId(QStringLiteral("gline"));
        ln->name = name;
        ln->p1 = a; ln->p2 = b;
        ln->style.fill = Paint::none();
        ln->style.stroke.paint = Paint::solid(col);
        ln->style.stroke.width = w;
        return ln;
    };
    auto makeLabel = [&](const QPointF &pos, const QString &text, const QString &anchor, qreal size) {
        auto tn = std::make_unique<Node>(NodeType::Text);
        tn->id = doc->nextId(QStringLiteral("gtxt"));
        tn->name = text;
        tn->text.text = text;
        tn->text.pos = pos;
        tn->text.size = size;
        tn->text.anchor = anchor;
        tn->style.fill = Paint::solid(QColor(0x2B, 0x33, 0x40));
        tn->style.stroke.paint = Paint::none();
        return tn;
    };

    // Subtle card backdrop so the graph reads cleanly on any artboard.
    {
        auto bg = std::make_unique<Node>(NodeType::Rect);
        bg->id = doc->nextId(QStringLiteral("gbg"));
        bg->name = QStringLiteral("Background");
        bg->rect = box; bg->rx = bg->ry = 4;
        bg->style.fill = Paint::solid(QColor(0xFF, 0xFF, 0xFF));
        bg->style.stroke.paint = Paint::solid(QColor(0xD8, 0xDE, 0xE6));
        bg->style.stroke.width = 1;
        g->appendChild(std::move(bg));
    }

    if (type == QLatin1String("pie")) {
        qreal total = 0;
        for (const GraphRow &r : rows) total += r.values.first();
        if (total <= 1e-6) total = 1.0;
        const QPointF c = plot.center();
        const qreal rad = std::min(plot.width(), plot.height()) * 0.44;
        qreal startDeg = 90.0;
        for (int i = 0; i < rows.size(); ++i) {
            const qreal frac = rows[i].values.first() / total;
            const qreal sweep = -frac * 360.0;
            QPainterPath wedge;
            wedge.moveTo(c);
            wedge.arcTo(QRectF(c.x() - rad, c.y() - rad, rad * 2, rad * 2), startDeg, sweep);
            wedge.closeSubpath();
            auto wn = std::make_unique<Node>(NodeType::Path);
            wn->id = doc->nextId(QStringLiteral("gslice"));
            wn->name = rows[i].label;
            wn->path = PathData::fromPainterPath(wedge, {true});
            wn->style.fill = Paint::solid(palette[i % palette.size()]);
            wn->style.stroke.paint = Paint::solid(Qt::white);
            wn->style.stroke.width = 1.2;
            g->appendChild(std::move(wn));
            const qreal midRad = qDegreesToRadians(startDeg + sweep * 0.5);
            const QPointF lp(c.x() + std::cos(midRad) * rad * 0.65, c.y() - std::sin(midRad) * rad * 0.65 + 4);
            if (!rows[i].label.isEmpty() && frac >= 0.05) {
                auto lbl = makeLabel(lp, rows[i].label, QStringLiteral("middle"), 10);
                lbl->style.fill = Paint::solid(Qt::white);
                g->appendChild(std::move(lbl));
            }
            startDeg += sweep;
        }
        return g;
    }

    // Axes & 4 horizontal (or vertical for bar) gridlines.
    const bool horiz = (type == QLatin1String("bar"));
    for (int k = 1; k <= 4; ++k) {
        const qreal f = k / 4.0;
        if (!horiz) {
            const qreal y = plot.bottom() - f * plot.height();
            g->appendChild(makeLine({plot.left(), y}, {plot.right(), y}, QColor(0xE6, 0xEA, 0xF0), 0.75, QStringLiteral("Gridline")));
            g->appendChild(makeLabel({plot.left() - 5, y + 3.5}, QString::number(qRound(scaleMax * f)), QStringLiteral("end"), 9));
        } else {
            const qreal x = plot.left() + f * plot.width();
            g->appendChild(makeLine({x, plot.top()}, {x, plot.bottom()}, QColor(0xE6, 0xEA, 0xF0), 0.75, QStringLiteral("Gridline")));
            g->appendChild(makeLabel({x, plot.bottom() + 14}, QString::number(qRound(scaleMax * f)), QStringLiteral("middle"), 9));
        }
    }
    g->appendChild(makeLine(plot.topLeft(), plot.bottomLeft(), QColor(0x52, 0x5D, 0x6B), 1.2, QStringLiteral("Y Axis")));
    g->appendChild(makeLine(plot.bottomLeft(), plot.bottomRight(), QColor(0x52, 0x5D, 0x6B), 1.2, QStringLiteral("X Axis")));

    const int n = rows.size();
    if (type == QLatin1String("column")) {
        const qreal slotW = plot.width() / n;
        const qreal groupW = slotW * 0.72;
        const qreal barW = std::max<qreal>(2.0, groupW / seriesCount - 1.5);
        for (int i = 0; i < n; ++i) {
            const qreal gx = plot.left() + i * slotW + (slotW - groupW) * 0.5;
            for (int s = 0; s < rows[i].values.size(); ++s) {
                const qreal h = std::max<qreal>(1.0, (rows[i].values[s] / scaleMax) * plot.height());
                auto bn = std::make_unique<Node>(NodeType::Rect);
                bn->id = doc->nextId(QStringLiteral("gbar"));
                bn->name = QStringLiteral("%1 S%2").arg(rows[i].label).arg(s + 1);
                bn->rect = QRectF(gx + s * (groupW / seriesCount), plot.bottom() - h, barW, h);
                bn->style.fill = Paint::solid(palette[s % palette.size()]);
                bn->style.stroke.paint = Paint::none();
                g->appendChild(std::move(bn));
            }
            if (!rows[i].label.isEmpty())
                g->appendChild(makeLabel({plot.left() + (i + 0.5) * slotW, plot.bottom() + 14}, rows[i].label, QStringLiteral("middle"), 10));
        }
    } else if (type == QLatin1String("bar")) {
        const qreal slotH = plot.height() / n;
        const qreal groupH = slotH * 0.72;
        const qreal barH = std::max<qreal>(2.0, groupH / seriesCount - 1.5);
        for (int i = 0; i < n; ++i) {
            const qreal gy = plot.top() + i * slotH + (slotH - groupH) * 0.5;
            for (int s = 0; s < rows[i].values.size(); ++s) {
                const qreal w = std::max<qreal>(1.0, (rows[i].values[s] / scaleMax) * plot.width());
                auto bn = std::make_unique<Node>(NodeType::Rect);
                bn->id = doc->nextId(QStringLiteral("gbar"));
                bn->name = QStringLiteral("%1 S%2").arg(rows[i].label).arg(s + 1);
                bn->rect = QRectF(plot.left(), gy + s * (groupH / seriesCount), w, barH);
                bn->style.fill = Paint::solid(palette[s % palette.size()]);
                bn->style.stroke.paint = Paint::none();
                g->appendChild(std::move(bn));
            }
            if (!rows[i].label.isEmpty())
                g->appendChild(makeLabel({plot.left() - 6, plot.top() + (i + 0.5) * slotH + 3.5}, rows[i].label, QStringLiteral("end"), 10));
        }
    } else {
        // Line or Area chart.
        const bool isArea = (type == QLatin1String("area"));
        for (int s = 0; s < seriesCount; ++s) {
            QList<QPointF> pts;
            for (int i = 0; i < n; ++i) {
                const qreal val = s < rows[i].values.size() ? rows[i].values[s] : 0.0;
                const qreal x = n == 1 ? plot.center().x() : plot.left() + (qreal(i) / (n - 1)) * plot.width();
                const qreal y = plot.bottom() - (val / scaleMax) * plot.height();
                pts << QPointF(x, y);
            }
            if (isArea && pts.size() >= 2) {
                QPainterPath area;
                area.moveTo(pts.first().x(), plot.bottom());
                for (const QPointF &pt : pts) area.lineTo(pt);
                area.lineTo(pts.last().x(), plot.bottom());
                area.closeSubpath();
                auto an = std::make_unique<Node>(NodeType::Path);
                an->id = doc->nextId(QStringLiteral("garea"));
                an->name = QStringLiteral("Area %1").arg(s + 1);
                an->path = PathData::fromPainterPath(area, {true});
                QColor fill = palette[s % palette.size()]; fill.setAlpha(90);
                an->style.fill = Paint::solid(fill);
                an->style.stroke.paint = Paint::none();
                g->appendChild(std::move(an));
            }
            if (pts.size() >= 2) {
                QPainterPath line;
                line.moveTo(pts.first());
                for (int i = 1; i < pts.size(); ++i) line.lineTo(pts[i]);
                auto ln = std::make_unique<Node>(NodeType::Path);
                ln->id = doc->nextId(QStringLiteral("gseries"));
                ln->name = QStringLiteral("Series %1").arg(s + 1);
                ln->path = PathData::fromPainterPath(line, {false});
                ln->style.fill = Paint::none();
                ln->style.stroke.paint = Paint::solid(palette[s % palette.size()]);
                ln->style.stroke.width = 2.2;
                ln->style.stroke.join = Qt::RoundJoin;
                ln->style.stroke.cap = Qt::RoundCap;
                g->appendChild(std::move(ln));
            }
            for (const QPointF &pt : pts) {
                auto dot = std::make_unique<Node>(NodeType::Ellipse);
                dot->id = doc->nextId(QStringLiteral("gdot"));
                dot->name = QStringLiteral("Point");
                dot->rect = QRectF(pt.x() - 3.2, pt.y() - 3.2, 6.4, 6.4);
                dot->style.fill = Paint::solid(palette[s % palette.size()]);
                dot->style.stroke.paint = Paint::solid(Qt::white);
                dot->style.stroke.width = 1.0;
                g->appendChild(std::move(dot));
            }
        }
        for (int i = 0; i < n; ++i) {
            const qreal x = n == 1 ? plot.center().x() : plot.left() + (qreal(i) / (n - 1)) * plot.width();
            if (!rows[i].label.isEmpty())
                g->appendChild(makeLabel({x, plot.bottom() + 14}, rows[i].label, QStringLiteral("middle"), 10));
        }
    }
    return g;
}

Node *findSelectedGraphNode(Backend *b) {
    if (!b || b->selectedCount() != 1) return nullptr;
    Node *n = b->document()->find(b->selectedIds().first());
    if (n && n->extraAttrs.contains(QStringLiteral("omavector:graph"))) return n;
    return nullptr;
}

bool parseGraphMeta(const Node *n, QJsonObject *out) {
    if (!n || !n->extraAttrs.contains(QStringLiteral("omavector:graph"))) return false;
    const QJsonDocument jd = QJsonDocument::fromJson(n->extraAttrs.value(QStringLiteral("omavector:graph")).toUtf8());
    if (!jd.isObject()) return false;
    if (out) *out = jd.object();
    return true;
}

bool projectPathInPerspective(const PathData &src, const QTransform &world, const QTransform &invWorld,
                              const PerspectiveGrid &grid, const QPointF &duv, PathData *out) {
    PathData dst = src;
    for (SubPath &sp : dst.subs) {
        for (Anchor &a : sp.anchors) {
            const QPointF pts[3] = {a.p, a.in, a.out};
            QPointF mapped[3];
            for (int k = 0; k < 3; ++k) {
                QPointF uv, docOut;
                if (!grid.unproject(world.map(pts[k]), &uv, grid.plane)) return false;
                if (!grid.project(uv + duv, &docOut, grid.plane)) return false;
                mapped[k] = invWorld.map(docOut);
            }
            a.p = mapped[0]; a.in = mapped[1]; a.out = mapped[2];
        }
    }
    *out = std::move(dst);
    return true;
}

bool hitLivePaintAt(Document *doc, const QPointF &docPt, qreal edgeTol,
                    QString *groupId, QString *faceKey, QString *edgeKey) {
    std::vector<Node *> all;
    doc->root()->collect(all);
    for (auto it = all.rbegin(); it != all.rend(); ++it) {
        Node *g = *it;
        if (!g->isLivePaint() || !g->effectivelyVisible() || g->effectivelyLocked()) continue;
        const QTransform world = g->worldTransform();
        const auto &reg = LivePaint::regions(g);
        if (!reg.error.isEmpty()) continue;
        // Edges take priority when directly clicked within tolerance.
        QPainterPathStroker stroker;
        stroker.setWidth(std::max<qreal>(2.0, edgeTol * 2.0));
        stroker.setCapStyle(Qt::RoundCap);
        for (const auto &edge : reg.edges) {
            if (stroker.createStroke(world.map(edge.path)).contains(docPt)) {
                if (groupId) *groupId = g->id;
                if (edgeKey) *edgeKey = edge.key;
                if (faceKey) faceKey->clear();
                return true;
            }
        }
        for (const auto &face : reg.faces) {
            if (world.map(face.path).contains(docPt)) {
                if (groupId) *groupId = g->id;
                if (faceKey) *faceKey = face.key;
                if (edgeKey) edgeKey->clear();
                return true;
            }
        }
    }
    return false;
}
} // namespace

// ── Backend tool option accessors & operations ─────────────────────────────

void Backend::setLiquifyMode(const QString &m) {
    static const QStringList kModes = {
        QStringLiteral("warp"), QStringLiteral("twirl"), QStringLiteral("pucker"),
        QStringLiteral("bloat"), QStringLiteral("scallop"), QStringLiteral("crystallize"), QStringLiteral("wrinkle")
    };
    if (!kModes.contains(m) || m == m_liquifyMode) return;
    m_liquifyMode = m;
    emit viewChanged();
}

void Backend::setLiquifyRadius(qreal r) {
    r = std::clamp<qreal>(r, 4.0, 1000.0);
    if (r == m_liquifyRadius) return;
    m_liquifyRadius = r;
    emit viewChanged();
}

void Backend::setLiquifyIntensity(qreal v) {
    v = std::clamp<qreal>(v, 0.05, 1.0);
    if (v == m_liquifyIntensity) return;
    m_liquifyIntensity = v;
    emit viewChanged();
}

void Backend::setBlendSteps(int s) {
    s = std::clamp(s, 1, 200);
    if (s == m_blendSteps) return;
    m_blendSteps = s;
    emit viewChanged();
}

void Backend::setSymbolSprayMode(const QString &m) {
    static const QStringList kModes = {
        QStringLiteral("spray"), QStringLiteral("shift"), QStringLiteral("scrunch"),
        QStringLiteral("size"), QStringLiteral("spin"), QStringLiteral("stain"), QStringLiteral("screen")
    };
    if (!kModes.contains(m) || m == m_symbolSprayMode) return;
    m_symbolSprayMode = m;
    emit viewChanged();
}

void Backend::setSymbolSprayRadius(qreal r) {
    r = std::clamp<qreal>(r, 8.0, 1000.0);
    if (r == m_symbolSprayRadius) return;
    m_symbolSprayRadius = r;
    emit viewChanged();
}

void Backend::setSymbolSprayDensity(qreal d) {
    d = std::clamp<qreal>(d, 0.1, 1.0);
    if (d == m_symbolSprayDensity) return;
    m_symbolSprayDensity = d;
    emit viewChanged();
}

QString Backend::activeSymbolId() const {
    if (!m_activeSymbolId.isEmpty() && m_doc->symbols.contains(m_activeSymbolId))
        return m_activeSymbolId;
    if (!m_doc->symbols.isEmpty())
        return m_doc->symbols.firstKey();
    return {};
}

void Backend::setActiveSymbolId(const QString &id) {
    if (id == m_activeSymbolId) return;
    m_activeSymbolId = id;
    emit structureChanged();
}

int Backend::selectedSliceIndex() const {
    if (m_selectedSliceIndex >= 0 && m_selectedSliceIndex < m_doc->slices.size())
        return m_selectedSliceIndex;
    return -1;
}

void Backend::setSelectedSliceIndex(int i) {
    const int clamped = (i >= 0 && i < m_doc->slices.size()) ? i : -1;
    if (clamped == m_selectedSliceIndex) return;
    m_selectedSliceIndex = clamped;
    emit structureChanged();
    emit sceneChanged();
}

void Backend::deleteSelectedSlice() {
    const int idx = selectedSliceIndex();
    if (idx < 0) return;
    deleteSlice(idx);
    m_selectedSliceIndex = m_doc->slices.isEmpty() ? -1 : std::min(idx, int(m_doc->slices.size()) - 1);
    emit structureChanged();
    emit sceneChanged();
}

void Backend::clearLivePaintSelection() {
    if (m_lpSelectGroup.isEmpty() && m_lpSelectedFaces.isEmpty() && m_lpSelectedEdges.isEmpty()) return;
    m_lpSelectGroup.clear();
    m_lpSelectedFaces.clear();
    m_lpSelectedEdges.clear();
    emit selectionChanged();
    emit sceneChanged();
}

void Backend::toggleLivePaintFaceSelection(const QString &groupId, const QString &faceKey, bool additive) {
    if (groupId.isEmpty() || faceKey.isEmpty()) { clearLivePaintSelection(); return; }
    if (!additive || m_lpSelectGroup != groupId) {
        m_lpSelectGroup = groupId;
        m_lpSelectedFaces = {faceKey};
        m_lpSelectedEdges.clear();
    } else if (m_lpSelectedFaces.contains(faceKey)) {
        m_lpSelectedFaces.removeAll(faceKey);
    } else {
        m_lpSelectedFaces << faceKey;
    }
    setSelection({groupId});
    emit selectionChanged();
    emit sceneChanged();
    setStatus(tr("Live Paint Selection: %1 face(s), %2 edge(s) selected").arg(m_lpSelectedFaces.size()).arg(m_lpSelectedEdges.size()));
}

void Backend::toggleLivePaintEdgeSelection(const QString &groupId, const QString &edgeKey, bool additive) {
    if (groupId.isEmpty() || edgeKey.isEmpty()) { clearLivePaintSelection(); return; }
    if (!additive || m_lpSelectGroup != groupId) {
        m_lpSelectGroup = groupId;
        m_lpSelectedFaces.clear();
        m_lpSelectedEdges = {edgeKey};
    } else if (m_lpSelectedEdges.contains(edgeKey)) {
        m_lpSelectedEdges.removeAll(edgeKey);
    } else {
        m_lpSelectedEdges << edgeKey;
    }
    setSelection({groupId});
    emit selectionChanged();
    emit sceneChanged();
    setStatus(tr("Live Paint Selection: %1 face(s), %2 edge(s) selected").arg(m_lpSelectedFaces.size()).arg(m_lpSelectedEdges.size()));
}

static void assignLivePaintSelections(Document *doc, Node *g, const QStringList &faces, const QStringList &edges,
                                      bool doFill, const Paint &fillPaint,
                                      bool doStroke, const StrokeStyle &strokeStyle,
                                      const QString &label) {
    if (!g || !g->isLivePaint() || g->effectivelyLocked() || !g->effectivelyVisible()) return;
    const auto &reg = LivePaint::regions(g);
    if (!reg.error.isEmpty()) return;
    int order = 0;
    for (const auto &c : g->children) order = std::max(order, c->livePaintOrder);
    auto *st = doc->undoStack();
    st->beginMacro(label);
    const auto finish = qScopeGuard([&] { st->endMacro(); });

    if (doFill) {
        for (const QString &key : faces) {
            const LivePaint::Face *target = nullptr;
            for (const auto &f : reg.faces) if (f.key == key) { target = &f; break; }
            if (!target) continue;
            Node *existing = nullptr;
            for (const auto &c : g->children) if (c->livePaintFace == key) { existing = c.get(); break; }
            if (existing) {
                NodeProps before = existing->props(), after = before;
                after.style.fill = fillPaint;
                after.style.extras.clear();
                after.livePaintOrder = ++order;
                st->push(new SetPropsCommand(doc, existing->id, before, after, label));
            } else {
                auto n = std::make_unique<Node>(NodeType::Path);
                n->id = doc->nextId(QStringLiteral("region"));
                n->name = QStringLiteral("Painted Region");
                n->livePaintFace = key;
                n->livePaintOrder = ++order;
                n->style.fill = fillPaint;
                n->path = PathData::fromPainterPath(target->path);
                st->push(new InsertNodeCommand(doc, g->id, 0, std::move(n), label));
            }
        }
    }
    if (doStroke) {
        for (const QString &key : edges) {
            const LivePaint::PaintEdge *target = nullptr;
            for (const auto &e : reg.edges) if (e.key == key) { target = &e; break; }
            if (!target) continue;
            Node *existing = nullptr;
            for (const auto &c : g->children) if (c->livePaintFace == key) { existing = c.get(); break; }
            if (existing) {
                NodeProps before = existing->props(), after = before;
                after.style.fill = Paint::none();
                after.style.stroke = strokeStyle;
                after.livePaintOrder = ++order;
                st->push(new SetPropsCommand(doc, existing->id, before, after, label));
            } else {
                auto n = std::make_unique<Node>(NodeType::Path);
                n->id = doc->nextId(QStringLiteral("edge"));
                n->name = QStringLiteral("Painted Edge");
                n->livePaintFace = key;
                n->livePaintOrder = ++order;
                n->path = PathData::fromPainterPath(target->path);
                n->style.fill = Paint::none();
                n->style.stroke = strokeStyle;
                st->push(new InsertNodeCommand(doc, g->id, -1, std::move(n), label));
            }
        }
    }
}

void Backend::applyFillToLivePaintSelection() {
    Node *g = m_doc->find(m_lpSelectGroup);
    if (!g || m_lpSelectedFaces.isEmpty()) { setStatus(tr("Select one or more Live Paint faces first")); return; }
    assignLivePaintSelections(m_doc, g, m_lpSelectedFaces, {}, true, m_default.fill, false, {}, tr("Fill Live Paint Selection"));
    emit sceneChanged();
    setStatus(tr("Applied default fill to %1 Live Paint face(s)").arg(m_lpSelectedFaces.size()));
}

void Backend::applyStrokeToLivePaintSelection() {
    Node *g = m_doc->find(m_lpSelectGroup);
    if (!g || m_lpSelectedEdges.isEmpty()) { setStatus(tr("Select one or more Live Paint edges first")); return; }
    assignLivePaintSelections(m_doc, g, {}, m_lpSelectedEdges, false, {}, true, m_default.stroke, tr("Stroke Live Paint Selection"));
    emit sceneChanged();
    setStatus(tr("Applied default stroke to %1 Live Paint edge(s)").arg(m_lpSelectedEdges.size()));
}

void Backend::clearLivePaintSelectionPaint() {
    Node *g = m_doc->find(m_lpSelectGroup);
    if (!g || (m_lpSelectedFaces.isEmpty() && m_lpSelectedEdges.isEmpty())) return;
    StrokeStyle noStroke = m_default.stroke;
    noStroke.paint = Paint::none();
    assignLivePaintSelections(m_doc, g, m_lpSelectedFaces, m_lpSelectedEdges,
                              !m_lpSelectedFaces.isEmpty(), Paint::none(),
                              !m_lpSelectedEdges.isEmpty(), noStroke,
                              tr("Clear Live Paint Selection"));
    emit sceneChanged();
    setStatus(tr("Cleared paint from selected Live Paint regions"));
}

QString Backend::graphType() const {
    if (Node *g = findSelectedGraphNode(const_cast<Backend *>(this))) {
        QJsonObject meta;
        if (parseGraphMeta(g, &meta)) return meta.value(QStringLiteral("type")).toString(m_graphType);
    }
    return m_graphType;
}

void Backend::setGraphType(const QString &t) {
    static const QStringList kTypes = {
        QStringLiteral("column"), QStringLiteral("bar"), QStringLiteral("line"), QStringLiteral("pie"), QStringLiteral("area")
    };
    if (!kTypes.contains(t)) return;
    m_graphType = t;
    if (selectionIsGraph()) updateSelectedGraph(t, graphData());
    emit viewChanged();
}

QString Backend::graphData() const {
    if (Node *g = findSelectedGraphNode(const_cast<Backend *>(this))) {
        QJsonObject meta;
        if (parseGraphMeta(g, &meta)) return meta.value(QStringLiteral("data")).toString(m_graphData);
    }
    return m_graphData;
}

void Backend::setGraphData(const QString &d) {
    if (d.trimmed().isEmpty()) return;
    m_graphData = d;
    if (selectionIsGraph()) updateSelectedGraph(graphType(), d);
    emit viewChanged();
}

bool Backend::selectionIsGraph() const {
    return findSelectedGraphNode(const_cast<Backend *>(this)) != nullptr;
}

QString Backend::createGraph(qreal x, qreal y, qreal w, qreal h, const QString &type, const QString &data) {
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h)) return {};
    const QRectF box(x, y, std::max<qreal>(40.0, w), std::max<qreal>(40.0, h));
    const QString useType = type.isEmpty() ? m_graphType : type;
    const QString useData = data.isEmpty() ? m_graphData : data;
    bool truncated = false;
    auto g = buildGraphGroup(m_doc, box, useType, useData, &truncated);
    Node *layer = m_doc->activeLayer();
    if (!layer) return {};
    auto *ins = new InsertNodeCommand(m_doc, layer->id, -1, std::move(g), tr("Create Graph"));
    const QString gid = ins->nodeId();
    m_doc->undoStack()->push(ins);
    setSelection({gid});
    emit viewChanged();
    setStatus(truncated ? tr("Created %1 graph from the first %2 rows and %3 series").arg(useType).arg(kGraphMaxRows).arg(kGraphMaxSeries)
                        : tr("Created %1 graph").arg(useType));
    return gid;
}

bool Backend::updateSelectedGraph(const QString &type, const QString &data) {
    Node *g = findSelectedGraphNode(this);
    if (!g) return false;
    QJsonObject meta;
    if (!parseGraphMeta(g, &meta)) return false;
    const QRectF box(meta.value(QStringLiteral("x")).toDouble(0),
                     meta.value(QStringLiteral("y")).toDouble(0),
                     std::max<qreal>(40.0, meta.value(QStringLiteral("w")).toDouble(320)),
                     std::max<qreal>(40.0, meta.value(QStringLiteral("h")).toDouble(220)));
    bool truncated = false;
    auto replacement = buildGraphGroup(m_doc, box, type, data, &truncated);
    replacement->id = g->id;
    replacement->transform = g->transform;
    m_doc->undoStack()->push(new ReplaceNodeCommand(m_doc, g->id, std::move(replacement), tr("Update Graph")));
    emit viewChanged();
    emit sceneChanged();
    setStatus(truncated ? tr("Updated graph from the first %1 rows and %2 series").arg(kGraphMaxRows).arg(kGraphMaxSeries)
                        : tr("Updated graph"));
    return true;
}

// ── VectorCanvas interactions for these tools ──────────────────────────────

int VectorCanvas::sliceHandleAt(const QPointF &v, int *sliceIndex) const {
    if (!m_backend) return -1;
    const auto &slices = m_backend->document()->slices;
    const int sel = m_backend->selectedSliceIndex();
    if (sel >= 0 && sel < slices.size()) {
        for (int h = 0; h < 8; ++h) {
            if (handleRect(h, slices[sel].rect).adjusted(-3, -3, 3, 3).contains(v)) {
                if (sliceIndex) *sliceIndex = sel;
                return h;
            }
        }
    }
    return -1;
}

bool VectorCanvas::extraToolPress(const QString &tool, const QPointF &v, const QPointF &doc, Qt::KeyboardModifiers mods) {
    const qreal tol = kToolHitTol / m_zoom;

    // Liquify (Warp / Twirl / Pucker / Bloat / Scallop / Crystallize / Wrinkle)
    if (tool == QLatin1String("liquify")) {
        std::vector<Node *> targets;
        const auto collectEditable = [&](Node *n, auto &self) -> void {
            if (!n || !n->effectivelyVisible() || n->effectivelyLocked()) return;
            if (n->type == NodeType::Group || n->type == NodeType::Layer) {
                for (const auto &c : n->children) self(c.get(), self);
            } else if (n->type == NodeType::Path || n->type == NodeType::Rect || n->type == NodeType::Ellipse || n->type == NodeType::Line) {
                targets.push_back(n);
            }
        };
        for (Node *n : m_backend->selectedNodes()) collectEditable(n, collectEditable);
        if (targets.empty()) {
            const qreal R = std::max<qreal>(4.0, m_backend->liquifyRadius());
            const QString hit = m_backend->hitTest(doc, std::max(tol * 2, R));
            if (!hit.isEmpty()) {
                m_backend->selectIds({hit});
                for (Node *n : m_backend->selectedNodes()) collectEditable(n, collectEditable);
            }
        }
        if (targets.empty()) {
            m_backend->setStatus(tr("Liquify: select a path or shape, or press on one to distort it"));
            return true;
        }
        m_liquifyBefore.clear();
        for (Node *n : targets) m_liquifyBefore[n->id] = n->props();
        m_liquifyPrevDoc = doc;
        setMode(Mode::Liquify);
        // Apply an immediate pulse on press for radial modes (twirl/pucker/bloat/scallop/crystallize).
        const QString mode = m_backend->liquifyMode();
        if (mode != QLatin1String("warp") && mode != QLatin1String("wrinkle")) {
            extraToolMove(v, doc, mods);
        }
        update();
        return true;
    }

    // Join tool (scrub across two open endpoints or crossing open tails)
    if (tool == QLatin1String("join")) {
        m_pencil.clear(); m_pencilPressure.clear(); m_pencilAngle.clear();
        m_pencil << doc;
        setMode(Mode::Join);
        update();
        return true;
    }

    // Shaper tool (freehand geometric shape recognition + scribble merge/erase)
    if (tool == QLatin1String("shaper")) {
        m_pencil.clear(); m_pencilPressure.clear(); m_pencilAngle.clear();
        m_pencil << doc;
        setMode(Mode::Shaper);
        update();
        return true;
    }

    // Blend tool (click shape A, then click shape B)
    if (tool == QLatin1String("blend")) {
        const QString id = m_backend->hitTest(doc, tol * 2);
        Node *hit = id.isEmpty() ? nullptr : m_backend->document()->find(id);
        if (!hit || !hit->hasOwnStyle() || hit->type == NodeType::Image || hit->type == NodeType::Text) {
            m_blendFirstId.clear();
            m_backend->setStatus(tr("Blend: click a vector shape, then click a second shape to blend between them"));
            update();
            return true;
        }
        if (m_blendFirstId.isEmpty() || m_blendFirstId == hit->id || !m_backend->document()->find(m_blendFirstId)) {
            m_blendFirstId = hit->id;
            m_backend->selectIds({hit->id});
            m_backend->setStatus(tr("Blend: first shape picked (%1) — click a second shape for %2 step(s)").arg(hit->displayName()).arg(m_backend->blendSteps()));
            update();
            return true;
        }
        const QString first = m_blendFirstId;
        const QString created = m_backend->makeLiveBlendNodes(first, hit->id, m_backend->blendSteps());
        m_blendFirstId = (mods & Qt::ShiftModifier) ? (created.isEmpty() ? hit->id : created) : QString();
        update();
        return true;
    }

    // Symbol Sprayer (spray / shift / scrunch / size / spin / stain / screen)
    if (tool == QLatin1String("symbolspray")) {
        const QString smode = m_backend->symbolSprayMode();
        m_sprayBefore.clear();
        m_sprayAddedIds.clear();
        m_sprayLastDoc = doc;
        if (smode == QLatin1String("spray")) {
            QString symId = m_backend->activeSymbolId();
            m_backend->document()->undoStack()->beginMacro(tr("Symbol Sprayer"));
            m_sprayMacroOpen = true;
            if (symId.isEmpty()) {
                // Auto-create a clean starter symbol inside the undo macro so Ctrl+Z restores cleanly.
                if (m_backend->selectedCount() > 0) {
                    symId = m_backend->makeSymbol(tr("Sprayed Symbol"));
                } else {
                    auto star = std::make_unique<Node>(NodeType::Path);
                    star->id = m_backend->document()->nextId(QStringLiteral("symstar"));
                    star->name = tr("Star");
                    star->path = PathData::star(QPointF(0, 0), 14, 6, 5, 0);
                    const Style defStyle = m_backend->defaultStyle();
                    star->style.fill = defStyle.fill.kind == Paint::None ? Paint::solid(QColor(0x27, 0xA8, 0xE0)) : defStyle.fill;
                    star->style.stroke = defStyle.stroke;
                    auto content = std::make_shared<Node>(NodeType::Group);
                    content->name = tr("Star");
                    content->appendChild(std::move(star));
                    SymbolDef def;
                    def.content = content;
                    const QString defId = m_backend->document()->nextId(QStringLiteral("symbol"));
                    QMap<QString, SymbolDef> next = m_backend->document()->symbols;
                    next.insert(defId, def);
                    m_backend->document()->undoStack()->push(new SetSymbolsCommand(m_backend->document(), next, tr("Symbol Sprayer")));
                    symId = defId;
                    m_backend->setActiveSymbolId(symId);
                }
            }
            if (symId.isEmpty()) {
                m_backend->document()->undoStack()->endMacro();
                m_sprayMacroOpen = false;
                m_backend->setStatus(tr("Symbol Sprayer: make or choose a symbol first"));
                return true;
            }
            const QString placed = m_backend->placeSymbolAt(symId, doc);
            if (!placed.isEmpty()) m_sprayAddedIds << placed;
            setMode(Mode::SymbolSpray);
            update();
            return true;
        }
        // Modifier modes operate on existing symbol instances (Use nodes).
        std::vector<Node *> all;
        m_backend->document()->root()->collect(all);
        for (Node *n : all) {
            if (n->isUse() && n->effectivelyVisible() && !n->effectivelyLocked())
                m_sprayBefore[n->id] = n->props();
        }
        if (m_sprayBefore.isEmpty()) {
            m_backend->setStatus(tr("Symbol Sprayer (%1): place or spray symbol instances first").arg(smode));
            return true;
        }
        setMode(Mode::SymbolSpray);
        extraToolMove(v, doc, mods);
        update();
        return true;
    }

    // Slice tool (draw, select, move, resize)
    if (tool == QLatin1String("slice")) {
        int si = -1;
        const int h = sliceHandleAt(v, &si);
        if (h >= 0 && si >= 0) {
            m_sliceIndex = si;
            m_sliceHandle = h;
            m_sliceBefore = m_backend->document()->slices[si].rect;
            setMode(Mode::SliceResize);
            update();
            return true;
        }
        const auto &slices = m_backend->document()->slices;
        for (int i = slices.size() - 1; i >= 0; --i) {
            if (slices[i].rect.contains(doc)) {
                m_backend->setSelectedSliceIndex(i);
                m_sliceIndex = i;
                m_sliceHandle = -1;
                m_sliceBefore = slices[i].rect;
                setMode(Mode::SliceMove);
                update();
                return true;
            }
        }
        m_backend->setSelectedSliceIndex(-1);
        m_drawP1 = m_drawP2 = snap(doc, true);
        m_drawRect = QRectF(m_drawP1, m_drawP1);
        setMode(Mode::SliceDraw);
        update();
        return true;
    }

    // Live Paint Selection tool (click / Shift+click faces and edges)
    if (tool == QLatin1String("livepaintselect")) {
        QString gid, fk, ek;
        if (hitLivePaintAt(m_backend->document(), doc, kSliceHitTol / m_zoom, &gid, &fk, &ek)) {
            const bool additive = mods & Qt::ShiftModifier;
            if (!ek.isEmpty()) m_backend->toggleLivePaintEdgeSelection(gid, ek, additive);
            else m_backend->toggleLivePaintFaceSelection(gid, fk, additive);
        } else {
            m_backend->clearLivePaintSelection();
            m_backend->setStatus(tr("Live Paint Selection: click a face or edge inside a Live Paint group (Shift adds)"));
        }
        update();
        return true;
    }

    // Perspective Selection tool (select & move artwork along the active perspective plane)
    if (tool == QLatin1String("perspectiveselect")) {
        const QString hit = m_backend->hitTest(doc, tol);
        const bool shift = mods & Qt::ShiftModifier;
        if (!hit.isEmpty()) {
            if (!m_backend->selectedIds().contains(hit)) m_backend->select(hit, shift);
        } else if (!shift) {
            m_backend->clearSelection();
            update();
            return true;
        }
        if (m_backend->selectedCount() == 0) return true;
        m_perspBefore.clear();
        m_perspCopied = false;
        m_perspGrid = m_backend->perspectiveGrid();
        const bool active = m_backend->perspectiveActive() && m_perspGrid.valid()
            && m_perspGrid.unproject(doc, &m_perspPressPlane, m_perspGrid.plane);
        if (!active) {
            // Fall back cleanly to ordinary 2D move if no perspective grid is active.
            m_pressBounds = m_backend->selectionBounds();
            setMode(Mode::Move);
            return true;
        }
        for (Node *n : m_backend->selectedNodes()) {
            if (n->effectivelyVisible() && !n->effectivelyLocked())
                m_perspBefore[n->id] = n->props();
        }
        setMode(Mode::PerspectiveMove);
        update();
        return true;
    }

    // Graph tool (drag box or click to insert editable vector chart)
    if (tool == QLatin1String("graph")) {
        m_drawP1 = m_drawP2 = snap(doc);
        m_drawRect = QRectF(m_drawP1, m_drawP1);
        setMode(Mode::GraphDraw);
        update();
        return true;
    }

    return false;
}

bool VectorCanvas::extraToolMove(const QPointF &v, const QPointF &cur, Qt::KeyboardModifiers mods) {
    Q_UNUSED(v);
    switch (m_mode) {
    case Mode::Liquify: {
        const QPointF delta = cur - m_liquifyPrevDoc;
        m_liquifyPrevDoc = cur;
        const qreal R = std::max<qreal>(4.0, m_backend->liquifyRadius());
        const qreal intensity = m_backend->liquifyIntensity();
        const QString mode = m_backend->liquifyMode();
        const bool reverse = mods & Qt::AltModifier;
        for (auto it = m_liquifyBefore.cbegin(); it != m_liquifyBefore.cend(); ++it) {
            Node *n = m_backend->document()->find(it.key());
            if (!n) continue;
            const bool isPath = n->type == NodeType::Path;
            if (!isPath && n->type != NodeType::Rect && n->type != NodeType::Ellipse && n->type != NodeType::Line) continue;
            const QTransform world = n->worldTransform(), inv = world.inverted();
            // Work on a copy so a shape the brush never reaches keeps its type and anchors.
            PathData pd = isPath ? n->path : PathData::fromPainterPath(n->localPath(), {n->type != NodeType::Line});
            subdivideNear(pd, world, cur, R);
            bool touched = false;
            for (SubPath &sp : pd.subs) {
                for (Anchor &a : sp.anchors) {
                    const QPointF wp = world.map(a.p);
                    if (QLineF(wp, cur).length() >= R) continue;
                    const QPointF np = liquifyDisplace(mode, wp, cur, delta, R, intensity, reverse);
                    const QPointF wi = world.map(a.in);
                    const QPointF wo = world.map(a.out);
                    const QPointF ni = liquifyDisplace(mode, wi, cur, delta, R, intensity, reverse);
                    const QPointF no = liquifyDisplace(mode, wo, cur, delta, R, intensity, reverse);
                    a.p = inv.map(np);
                    a.in = inv.map(ni);
                    a.out = inv.map(no);
                    touched = true;
                }
            }
            if (!touched || (!isPath && !ensureEditablePath(n))) continue;
            n->path = pd;
        }
        clearOutlineDrawing();
        update();
        return true;
    }
    case Mode::Join:
    case Mode::Shaper: {
        if (m_pencil.isEmpty() || QLineF(m_pencil.last(), cur).length() >= 2.0 / std::max<qreal>(0.25, m_zoom))
            m_pencil << cur;
        update();
        return true;
    }
    case Mode::SymbolSpray: {
        const QString smode = m_backend->symbolSprayMode();
        const qreal R = std::max<qreal>(8.0, m_backend->symbolSprayRadius());
        if (smode == QLatin1String("spray")) {
            const qreal spacing = std::max<qreal>(8.0, R * (1.15 - 0.8 * m_backend->symbolSprayDensity()));
            if (QLineF(m_sprayLastDoc, cur).length() >= spacing) {
                const QString symId = m_backend->activeSymbolId();
                if (!symId.isEmpty()) {
                    ++m_spraySerial;
                    const qreal angle = std::fmod(m_spraySerial * 2.3999632297, 2.0 * M_PI);
                    const qreal rad = R * 0.45 * std::fmod(m_spraySerial * 0.6180339887, 1.0);
                    const QPointF at = cur + QPointF(std::cos(angle) * rad, std::sin(angle) * rad);
                    const QString placed = m_backend->placeSymbolAt(symId, at);
                    if (!placed.isEmpty()) m_sprayAddedIds << placed;
                }
                m_sprayLastDoc = cur;
            }
            update();
            return true;
        }
        const QPointF delta = cur - m_sprayLastDoc;
        m_sprayLastDoc = cur;
        const bool reverse = mods & Qt::AltModifier;
        const qreal sign = reverse ? -1.0 : 1.0;
        for (auto it = m_sprayBefore.cbegin(); it != m_sprayBefore.cend(); ++it) {
            Node *n = m_backend->document()->find(it.key());
            if (!n || !n->isUse()) continue;
            const QRectF wb = n->worldBounds();
            const QPointF c = wb.isValid() ? wb.center() : n->worldTransform().map(QPointF(0, 0));
            const qreal dist = QLineF(c, cur).length();
            if (dist >= R) continue;
            const qreal w = 0.5 * (1.0 + std::cos(M_PI * dist / R));
            const QTransform pInv = n->parent ? n->parent->worldTransform().inverted() : QTransform();
            const QPointF lc = pInv.map(c);
            if (smode == QLatin1String("shift")) {
                const QPointF ld = pInv.map(c + delta * w) - lc;
                n->transform = n->transform * QTransform::fromTranslate(ld.x(), ld.y());
            } else if (smode == QLatin1String("scrunch")) {
                const QPointF pull = (cur - c) * (0.12 * w * sign);
                const QPointF ld = pInv.map(c + pull) - lc;
                n->transform = n->transform * QTransform::fromTranslate(ld.x(), ld.y());
            } else if (smode == QLatin1String("size")) {
                const qreal f = std::clamp<qreal>(1.0 + 0.08 * w * sign, 0.85, 1.15);
                QTransform t; t.translate(lc.x(), lc.y()); t.scale(f, f); t.translate(-lc.x(), -lc.y());
                n->transform = n->transform * t;
            } else if (smode == QLatin1String("spin")) {
                const qreal deg = 8.0 * w * sign;
                QTransform t; t.translate(lc.x(), lc.y()); t.rotate(deg); t.translate(-lc.x(), -lc.y());
                n->transform = n->transform * t;
            } else if (smode == QLatin1String("stain")) {
                const Style defStyle = m_backend->defaultStyle();
                if (defStyle.fill.kind == Paint::Color) {
                    n->tint = defStyle.fill.color;
                    n->tintAmount = std::clamp<qreal>(n->tintAmount + 0.2 * w * sign, 0.0, 1.0);
                }
            } else if (smode == QLatin1String("screen")) {
                n->style.opacity = std::clamp<qreal>(n->style.opacity - 0.06 * w * sign, 0.05, 1.0);
            }
        }
        update();
        return true;
    }
    case Mode::SliceDraw: {
        QPointF p2 = snap(cur, true);
        if (mods & Qt::ShiftModifier) {
            const qreal d = std::max(std::abs(p2.x() - m_drawP1.x()), std::abs(p2.y() - m_drawP1.y()));
            p2 = QPointF(m_drawP1.x() + (p2.x() >= m_drawP1.x() ? d : -d),
                         m_drawP1.y() + (p2.y() >= m_drawP1.y() ? d : -d));
        }
        m_drawP2 = p2;
        m_drawRect = QRectF(m_drawP1, m_drawP2).normalized();
        update();
        return true;
    }
    case Mode::SliceMove: {
        if (m_sliceIndex < 0 || m_sliceIndex >= m_backend->document()->slices.size()) return true;
        QPointF d = cur - m_pressDoc;
        if (mods & Qt::ShiftModifier) {
            if (std::abs(d.x()) >= std::abs(d.y())) d.setY(0);
            else d.setX(0);
        }
        QRectF r = m_sliceBefore;
        r.moveTopLeft(snap(m_sliceBefore.topLeft() + d, true));
        m_backend->document()->slices[m_sliceIndex].rect = r;
        update();
        return true;
    }
    case Mode::SliceResize: {
        if (m_sliceIndex < 0 || m_sliceIndex >= m_backend->document()->slices.size()) return true;
        m_backend->document()->slices[m_sliceIndex].rect = resizedSliceRect(m_sliceBefore, m_sliceHandle, snap(cur, true), mods & Qt::ShiftModifier);
        update();
        return true;
    }
    case Mode::PerspectiveMove: {
        if (!m_dragStarted) return true;
        QPointF curPlane;
        if (!m_perspGrid.unproject(cur, &curPlane, m_perspGrid.plane)) return true;
        QPointF duv = curPlane - m_perspPressPlane;
        if (mods & Qt::ShiftModifier) {
            if (std::abs(duv.x()) >= std::abs(duv.y())) duv.setY(0);
            else duv.setX(0);
        }
        if ((mods & Qt::AltModifier) && !m_perspCopied) {
            // Alt+drag duplicates before projecting so originals stay in place.
            for (auto it = m_perspBefore.cbegin(); it != m_perspBefore.cend(); ++it)
                if (Node *n = m_backend->document()->find(it.key())) n->setProps(it.value());
            // The copy and the move that follows are one undo step.
            const QStringList originals = m_backend->selectedIds();
            m_backend->document()->undoStack()->beginMacro(tr("Perspective Move Copy"));
            m_perspMacroOpen = true;
            m_backend->duplicateSelection();
            if (m_backend->selectedIds() == originals) { m_backend->document()->undoStack()->endMacro(); m_perspMacroOpen = false; }
            m_perspBefore.clear();
            for (Node *n : m_backend->selectedNodes())
                if (n->effectivelyVisible() && !n->effectivelyLocked()) m_perspBefore[n->id] = n->props();
            m_perspCopied = true;
        }
        for (auto it = m_perspBefore.cbegin(); it != m_perspBefore.cend(); ++it) {
            Node *n = m_backend->document()->find(it.key());
            if (!n) continue;
            n->setProps(it.value());
            if (ensureEditablePath(n)) {
                PathData projected;
                if (projectPathInPerspective(n->path, n->worldTransform(), n->worldTransform().inverted(), m_perspGrid, duv, &projected)) {
                    n->path = projected;
                    continue;
                }
            }
            // Fallback for non-path items (images/text/groups): translate by projected centre delta.
            QPointF cUv, cAfter;
            const QPointF c = n->worldBounds().center();
            if (m_perspGrid.unproject(c, &cUv, m_perspGrid.plane) && m_perspGrid.project(cUv + duv, &cAfter, m_perspGrid.plane)) {
                const QTransform pInv = n->parent ? n->parent->worldTransform().inverted() : QTransform();
                const QPointF ld = pInv.map(cAfter) - pInv.map(c);
                n->transform = it.value().transform * QTransform::fromTranslate(ld.x(), ld.y());
            }
        }
        clearOutlineDrawing();
        update();
        return true;
    }
    case Mode::GraphDraw: {
        QPointF p2 = snap(cur);
        if (mods & Qt::ShiftModifier) {
            const qreal d = std::max(std::abs(p2.x() - m_drawP1.x()), std::abs(p2.y() - m_drawP1.y()));
            p2 = QPointF(m_drawP1.x() + (p2.x() >= m_drawP1.x() ? d : -d),
                         m_drawP1.y() + (p2.y() >= m_drawP1.y() ? d : -d));
        }
        m_drawP2 = p2;
        m_drawRect = QRectF(m_drawP1, m_drawP2).normalized();
        update();
        return true;
    }
    case Mode::LiveCornerDrag: {
        Node *n = m_backend->document()->find(m_liveCornerNode);
        if (!n || !m_dragStarted) return true;
        const QTransform inv = n->worldTransform().inverted();
        const QPointF delta = inv.map(cur) - inv.map(m_pressDoc);
        const qreal proj = QPointF::dotProduct(delta, m_liveCornerBisector);
        const qreal sinHalf = std::max<qreal>(0.05, std::sin(m_liveCornerHalfAngle));
        qreal r = std::clamp<qreal>(m_liveCornerStartR + proj * sinHalf, 0.0, m_liveCornerMaxR);
        if (mods & Qt::ShiftModifier) r = std::round(r / 2.0) * 2.0;
        r = std::clamp<qreal>(r, 0.0, m_liveCornerMaxR);

        if (n->type == NodeType::Rect) {
            const qreal maxR = std::min(n->rect.width(), n->rect.height()) * 0.5;
            r = std::clamp<qreal>(r, 0.0, maxR);
            if (m_liveCornerSingle && m_liveCornerIdx >= 0 && m_liveCornerIdx < 4) {
                if (!n->hasCustomCorners()) {
                    const qreal u = n->rx > 0 ? n->rx : n->ry;
                    n->cornerRadii = {u, u, u, u};
                }
                n->cornerRadii[size_t(m_liveCornerIdx)] = r;
                n->rx = n->ry = 0;
            } else {
                if (n->cornerStyle.isEmpty()) {
                    n->rx = n->ry = r;
                    n->cornerRadii = {0, 0, 0, 0};
                } else {
                    n->cornerRadii = {r, r, r, r};
                    n->rx = n->ry = 0;
                }
            }
        } else if (n->type == NodeType::Path) {
            if (m_liveCornerSingle) {
                if (m_liveCornerSub >= 0 && m_liveCornerSub < n->path.subs.size()
                    && m_liveCornerIdx >= 0 && m_liveCornerIdx < n->path.subs[m_liveCornerSub].anchors.size()) {
                    n->path.subs[m_liveCornerSub].anchors[m_liveCornerIdx].cornerRadius = r;
                }
            } else {
                const auto handles = LiveCorners::handlesFor(n);
                for (const LiveCornerHandle &h : handles)
                    n->path.subs[h.sub].anchors[h.idx].cornerRadius = std::clamp<qreal>(r, 0.0, h.maxRadius);
            }
        }
        const QString styleName = n->type == NodeType::Rect
            ? (n->cornerStyle.isEmpty() ? tr("Round") : n->cornerStyle == QLatin1String("inverted") ? tr("Inverted") : tr("Chamfer"))
            : (m_liveCornerSub >= 0 && m_liveCornerSub < n->path.subs.size() && m_liveCornerIdx >= 0 && m_liveCornerIdx < n->path.subs[m_liveCornerSub].anchors.size()
               ? (n->path.subs[m_liveCornerSub].anchors[m_liveCornerIdx].cornerStyle.isEmpty() ? tr("Round")
                  : n->path.subs[m_liveCornerSub].anchors[m_liveCornerIdx].cornerStyle == QLatin1String("inverted") ? tr("Inverted") : tr("Chamfer"))
               : tr("Round"));
        m_liveCornerLabel = QStringLiteral("R %1 · %2").arg(QString::number(r, 'f', 1), styleName);
        update();
        return true;
    }
    case Mode::MirrorAxisDrag: {
        Node *g = m_backend->document()->find(m_mirrorAxisNode);
        if (!g || !g->isRepeat()) return true;
        const QPointF curLocal = g->worldTransform().inverted().map(cur);
        if (m_mirrorAxisRotate) {
            const QPointF ax = LiveRepeat::mirrorAxisPoint(g, LiveRepeat::sourceBounds(g));
            qreal ang = qRadiansToDegrees(std::atan2(curLocal.y() - ax.y(), curLocal.x() - ax.x()));
            if (mods & Qt::ShiftModifier) ang = std::round(ang / 15.0) * 15.0;
            g->repeat.axisAngle = ang;
        } else {
            g->repeat.hasAxis = true;
            g->repeat.axisX = curLocal.x();
            g->repeat.axisY = curLocal.y();
        }
        update();
        return true;
    }
    case Mode::IntertwineZoneDrag: {
        Node *g = m_backend->document()->find(m_intertwineNode);
        if (!g || !g->isIntertwine()) return true;
        const QPointF curLocal = g->worldTransform().inverted().map(cur);
        if (QLineF(v, m_pressView).length() > 3.0) m_intertwineMoved = true;
        if (m_intertwineHandle == 5) {
            m_intertwineNewRect = QRectF(m_intertwineAnchor, curLocal).normalized();
            update();
            return true;
        }
        if (m_intertwineZone < 0 || m_intertwineZone >= g->intertwine.zones.size()) return true;
        QRectF r = m_intertwineOrigRect;
        if (m_intertwineHandle == 4) {
            r.translate(curLocal - m_intertwineAnchor);
        } else {
            qreal l = r.left(), t = r.top(), ri = r.right(), b = r.bottom();
            if (m_intertwineHandle == 0 || m_intertwineHandle == 3) l = curLocal.x();
            if (m_intertwineHandle == 1 || m_intertwineHandle == 2) ri = curLocal.x();
            if (m_intertwineHandle == 0 || m_intertwineHandle == 1) t = curLocal.y();
            if (m_intertwineHandle == 2 || m_intertwineHandle == 3) b = curLocal.y();
            r = QRectF(QPointF(std::min(l, ri), std::min(t, b)), QPointF(std::max(l, ri), std::max(t, b)));
            if (r.width() < 2.0) r.setWidth(2.0);
            if (r.height() < 2.0) r.setHeight(2.0);
        }
        g->intertwine.zones[m_intertwineZone].region = r;
        update();
        return true;
    }
    case Mode::DimensionHandleDrag: {
        Node *g = m_backend->document()->find(m_dimNode);
        if (!g || m_dimParams.isEmpty() || !m_dragStarted) return true;
        const QPointF curLocal = g->worldTransform().inverted().map(cur);
        QList<qreal> next = m_dimParams;
        if (m_dimKind == QLatin1String("linear") && next.size() >= 5) {
            if (m_dimHandle == 0) {
                QPointF p = curLocal;
                if (mods & Qt::ShiftModifier) {
                    const QPointF p2(next[2], next[3]);
                    if (std::abs(p.x() - p2.x()) >= std::abs(p.y() - p2.y())) p.setY(p2.y());
                    else p.setX(p2.x());
                }
                next[0] = p.x(); next[1] = p.y();
            } else if (m_dimHandle == 1) {
                QPointF p = curLocal;
                if (mods & Qt::ShiftModifier) {
                    const QPointF p1(next[0], next[1]);
                    if (std::abs(p.x() - p1.x()) >= std::abs(p.y() - p1.y())) p.setY(p1.y());
                    else p.setX(p1.x());
                }
                next[2] = p.x(); next[3] = p.y();
            } else if (m_dimHandle == 2) {
                const QPointF p1(next[0], next[1]), p2(next[2], next[3]);
                const QPointF d = p2 - p1;
                const qreal len = std::hypot(d.x(), d.y());
                if (len > 1e-3) {
                    const QPointF n(-d.y() / len, d.x() / len);
                    next[4] = QPointF::dotProduct(curLocal - (p1 + p2) * 0.5, n);
                }
            }
        } else if (m_dimKind == QLatin1String("radial") && next.size() >= 4) {
            if (m_dimHandle == 0) {
                next[0] = curLocal.x(); next[1] = curLocal.y();
            } else if (m_dimHandle == 1) {
                const QPointF c(next[0], next[1]);
                const QPointF d = curLocal - c;
                next[2] = std::max<qreal>(2.0, std::hypot(d.x(), d.y()));
                qreal ang = qRadiansToDegrees(std::atan2(d.y(), d.x()));
                if (mods & Qt::ShiftModifier) ang = std::round(ang / 15.0) * 15.0;
                next[3] = ang;
            }
        } else if (m_dimKind == QLatin1String("angular") && next.size() >= 7) {
            if (m_dimHandle == 0) { next[0] = curLocal.x(); next[1] = curLocal.y(); }
            else if (m_dimHandle == 1) {
                next[2] = curLocal.x(); next[3] = curLocal.y();
                next[6] = std::max<qreal>(12.0, std::hypot(curLocal.x() - next[0], curLocal.y() - next[1]) - 10.0);
            } else if (m_dimHandle == 2) {
                next[4] = curLocal.x(); next[5] = curLocal.y();
                next[6] = std::max<qreal>(12.0, std::hypot(curLocal.x() - next[0], curLocal.y() - next[1]) - 10.0);
            }
        }
        if (m_backend->rebuildDimensionGroup(g, m_dimKind, next)) {
            m_dimParams = next;
            m_dimLabel = g->name;
            m_backend->document()->notifyStructureChanged();
            update();
        }
        return true;
    }
    case Mode::FreeDistortDrag: {
        Node *n = m_backend->document()->find(m_freeDistortNode);
        if (!n || m_freeDistortEffectIndex < 0 || m_freeDistortEffectIndex >= n->style.effects.size()) return true;
        const QPointF curLocal = n->worldTransform().inverted().map(cur);
        const QRectF box = m_freeDistortBaseBox;
        if (box.width() < 1e-6 || box.height() < 1e-6) return true;
        static const char *const kKeys[4][2] = {{"tlX", "tlY"}, {"trX", "trY"}, {"brX", "brY"}, {"blX", "blY"}};
        const QPointF orig[4] = {box.topLeft(), box.topRight(), box.bottomRight(), box.bottomLeft()};
        const int ci = std::clamp(m_freeDistortCorner, 0, 3);
        qreal dxPct = (curLocal.x() - orig[ci].x()) * 100.0 / box.width();
        qreal dyPct = (curLocal.y() - orig[ci].y()) * 100.0 / box.height();
        if (mods & Qt::ShiftModifier) {
            if (std::abs(dxPct) >= std::abs(dyPct)) dyPct = 0.0;
            else dxPct = 0.0;
        }
        dxPct = std::clamp(dxPct, -100.0, 100.0);
        dyPct = std::clamp(dyPct, -100.0, 100.0);
        Effect &fx = n->style.effects[m_freeDistortEffectIndex];
        fx.params[QLatin1String(kKeys[ci][0])] = dxPct;
        fx.params[QLatin1String(kKeys[ci][1])] = dyPct;
        m_freeDistortLabel = QStringLiteral("%1 %2%, %3%")
            .arg(ci == 0 ? QStringLiteral("TL") : ci == 1 ? QStringLiteral("TR") : ci == 2 ? QStringLiteral("BR") : QStringLiteral("BL"))
            .arg(QString::number(dxPct, 'f', 1), QString::number(dyPct, 'f', 1));
        update();
        return true;
    }
    default:
        return false;
    }
}

bool VectorCanvas::extraToolRelease(Mode m, const QPointF &v, const QPointF &cur, Qt::KeyboardModifiers mods) {
    Q_UNUSED(v);
    Q_UNUSED(cur);
    switch (m) {
    case Mode::Liquify: {
        QList<SetManyPropsCommand::Change> changes;
        for (auto it = m_liquifyBefore.cbegin(); it != m_liquifyBefore.cend(); ++it) {
            if (Node *n = m_backend->document()->find(it.key())) {
                const NodeProps after = n->props();
                if (after == it.value()) continue;
                n->setProps(it.value());
                changes << SetManyPropsCommand::Change{it.key(), it.value(), after};
            }
        }
        m_liquifyBefore.clear();
        clearOutlineDrawing();
        if (!changes.isEmpty()) {
            m_backend->document()->undoStack()->push(new SetManyPropsCommand(m_backend->document(), changes, tr("Liquify")));
            m_backend->setStatus(tr("Liquified %1 path(s)").arg(changes.size()));
        }
        update();
        return true;
    }
    case Mode::Join: {
        const QList<QPointF> scrub = m_pencil;
        m_pencil.clear();
        const qreal reach = 12.0 / std::max<qreal>(0.01, m_zoom);
        struct EndRef { Node *node; int sub; bool atEnd; QPointF worldPt; QPointF prevPt; };
        QList<EndRef> ends;
        std::vector<Node *> all;
        m_backend->document()->root()->collect(all);
        for (Node *n : all) {
            if (!n->effectivelyVisible() || n->effectivelyLocked()) continue;
            if (n->type != NodeType::Path && n->type != NodeType::Line) continue;
            PathData pd = n->type == NodeType::Line
                ? PathData::fromPainterPath(n->localPath(), {false}) : n->path;
            const QTransform w = n->worldTransform();
            for (int s = 0; s < pd.subs.size(); ++s) {
                const SubPath &sp = pd.subs[s];
                if (sp.closed || sp.anchors.size() < 2) continue;
                const QPointF p0 = w.map(sp.anchors.first().p);
                const QPointF p1 = w.map(sp.anchors[1].p);
                const QPointF q0 = w.map(sp.anchors.last().p);
                const QPointF q1 = w.map(sp.anchors[sp.anchors.size() - 2].p);
                if (distSegmentToPolyline(p0, p1, scrub) <= reach)
                    ends << EndRef{n, s, false, p0, p1};
                if (distSegmentToPolyline(q0, q1, scrub) <= reach)
                    ends << EndRef{n, s, true, q0, q1};
            }
        }
        if (ends.size() < 2) {
            m_backend->setStatus(tr("Join: scrub across two open path endpoints or crossing open tails"));
            update();
            return true;
        }
        // Pick closest pair of distinct endpoints (preferring crossing tails if found).
        int bestA = -1, bestB = -1;
        qreal bestScore = 1e18;
        bool hasCrossing = false;
        QPointF crossPt;
        for (int i = 0; i < ends.size(); ++i) {
            for (int j = i + 1; j < ends.size(); ++j) {
                if (ends[i].node == ends[j].node && ends[i].sub == ends[j].sub && ends[i].atEnd == ends[j].atEnd) continue;
                QPointF ix;
                if (segmentIntersection(ends[i].prevPt, ends[i].worldPt, ends[j].prevPt, ends[j].worldPt, &ix)) {
                    const qreal d = distPointToPolyline(ix, scrub) * 4.0
                        + QLineF(ix, ends[i].worldPt).length() + QLineF(ix, ends[j].worldPt).length();
                    if (!hasCrossing || d < bestScore) {
                        hasCrossing = true; bestScore = d; bestA = i; bestB = j; crossPt = ix;
                    }
                } else if (!hasCrossing) {
                    const qreal d = QLineF(ends[i].worldPt, ends[j].worldPt).length();
                    if (d < bestScore) { bestScore = d; bestA = i; bestB = j; }
                }
            }
        }
        if (bestA < 0 || bestB < 0) { update(); return true; }
        const EndRef &ea = ends[bestA], &eb = ends[bestB];
        auto *st = m_backend->document()->undoStack();
        if (ea.node == eb.node && ea.sub == eb.sub) {
            // Close a single open subpath.
            const NodeProps before = ea.node->props();
            NodeProps after = before;
            if (after.type == NodeType::Line) { after.type = NodeType::Path; after.path = PathData::fromPainterPath(ea.node->localPath(), {false}); }
            SubPath &sp = after.path.subs[ea.sub];
            if (hasCrossing) {
                const QPointF loc = ea.node->worldTransform().inverted().map(crossPt);
                sp.anchors.first() = Anchor::at(loc);
                sp.anchors.last() = Anchor::at(loc);
            }
            sp.closed = true;
            m_backend->commitProps(ea.node->id, before, after, tr("Join Tool"));
            m_backend->selectIds({ea.node->id});
            m_backend->setStatus(tr("Closed open path"));
            update();
            return true;
        }
        // Merge two separate open paths into ea.node, removing eb.node.
        const NodeProps beforeA = ea.node->props();
        NodeProps afterA = beforeA;
        if (afterA.type == NodeType::Line) { afterA.type = NodeType::Path; afterA.path = PathData::fromPainterPath(ea.node->localPath(), {false}); }
        PathData pdB = eb.node->type == NodeType::Line ? PathData::fromPainterPath(eb.node->localPath(), {false}) : eb.node->path;
        // Transform eb's geometry into ea's local coordinate system.
        const QTransform bToA = eb.node->worldTransform() * ea.node->worldTransform().inverted();
        pdB.transform(bToA);

        SubPath spA = afterA.path.subs[ea.sub];
        SubPath spB = pdB.subs[eb.sub];
        auto reverseSub = [](SubPath &sp) {
            std::reverse(sp.anchors.begin(), sp.anchors.end());
            for (Anchor &a : sp.anchors) std::swap(a.in, a.out);
        };
        if (!ea.atEnd) reverseSub(spA);
        if (eb.atEnd) reverseSub(spB);

        if (hasCrossing) {
            const QPointF loc = ea.node->worldTransform().inverted().map(crossPt);
            spA.anchors.last() = Anchor::at(loc);
            spB.anchors.first() = Anchor::at(loc);
            for (int k = 1; k < spB.anchors.size(); ++k) spA.anchors.append(spB.anchors[k]);
        } else if (QLineF(spA.anchors.last().p, spB.anchors.first().p).length() < 1.5) {
            spA.anchors.last().out = spB.anchors.first().out;
            for (int k = 1; k < spB.anchors.size(); ++k) spA.anchors.append(spB.anchors[k]);
        } else {
            for (const Anchor &a : spB.anchors) spA.anchors.append(a);
        }
        afterA.path.subs[ea.sub] = spA;
        const bool sameNode = eb.node == ea.node;
        if (sameNode) afterA.path.subs.removeAt(eb.sub);   // the other subpaths are already in afterA
        else for (int s = 0; s < pdB.subs.size(); ++s) if (s != eb.sub) afterA.path.subs.append(pdB.subs[s]);

        st->beginMacro(tr("Join Tool"));
        st->push(new SetPropsCommand(m_backend->document(), ea.node->id, beforeA, afterA, tr("Join Tool")));
        if (!sameNode)
            st->push(new RemoveNodeCommand(m_backend->document(), eb.node->id, tr("Join Tool")));
        st->endMacro();
        m_backend->selectIds({ea.node->id});
        m_backend->setStatus(hasCrossing ? tr("Trimmed crossing tails and joined paths") : tr("Joined two open paths"));
        update();
        return true;
    }
    case Mode::Shaper: {
        const QList<QPointF> pts = m_pencil;
        m_pencil.clear();
        if (pts.size() < 2) { update(); return true; }
        qreal minX = pts.first().x(), maxX = minX, minY = pts.first().y(), maxY = minY;
        qreal totalLen = 0;
        for (int i = 1; i < pts.size(); ++i) {
            minX = std::min(minX, pts[i].x()); maxX = std::max(maxX, pts[i].x());
            minY = std::min(minY, pts[i].y()); maxY = std::max(maxY, pts[i].y());
            totalLen += QLineF(pts[i - 1], pts[i]).length();
        }
        const QRectF bbox(QPointF(minX, minY), QPointF(maxX, maxY));
        const qreal diag = std::hypot(bbox.width(), bbox.height());
        const qreal px = 1.0 / std::max<qreal>(0.01, m_zoom);   // one screen pixel in document units
        if (diag < 6.0 * px || totalLen < 8.0 * px) { update(); return true; }

        // 1. Scribble detection: >= 3 sharp reversals (>110 deg) overlapping shapes -> merge or subtract.
        int reversals = 0;
        QPointF prevDir;
        bool hasPrev = false;
        QPointF lastPt = pts.first();
        for (int i = 1; i < pts.size(); ++i) {
            const QPointF seg = pts[i] - lastPt;
            const qreal l = std::hypot(seg.x(), seg.y());
            if (l < 8.0 * px) continue;
            const QPointF dir = seg / l;
            if (hasPrev && QPointF::dotProduct(prevDir, dir) < -0.34) ++reversals;
            prevDir = dir; hasPrev = true; lastPt = pts[i];
        }
        if (reversals >= 3) {
            // Only top-level objects of the active layer that the scribble actually crosses or sits inside.
            const auto scribbleTouches = [&pts](const QPainterPath &wp) {
                for (const QPointF &pt : pts) if (wp.contains(pt)) return true;
                const QList<QPolygonF> polys = wp.toSubpathPolygons();
                for (const QPolygonF &poly : polys)
                    for (int k = 0; k + 1 < poly.size(); ++k)
                        for (int i = 0; i + 1 < pts.size(); ++i)
                            if (segmentIntersection(pts[i], pts[i + 1], poly[k], poly[k + 1], nullptr)) return true;
                return false;
            };
            std::vector<Node *> hitShapes;
            if (Node *layer = m_backend->document()->activeLayer()) {
                for (const auto &c : layer->children) {
                    Node *n = c.get();
                    if (!n->effectivelyVisible() || n->effectivelyLocked() || !n->hasOwnStyle()) continue;
                    if (n->type != NodeType::Rect && n->type != NodeType::Ellipse && n->type != NodeType::Path) continue;
                    if (n->worldBounds().intersects(bbox) && scribbleTouches(n->worldPath())) hitShapes.push_back(n);
                }
            }
            if (hitShapes.size() >= 2) {
                const bool subtract = mods & Qt::AltModifier;
                QPainterPath acc = hitShapes.front()->worldPath();
                for (size_t i = 1; i < hitShapes.size(); ++i) {
                    acc = Geometry::boolean(subtract ? Geometry::BoolOp::MinusFront : Geometry::BoolOp::Unite,
                                            acc, hitShapes[i]->worldPath());
                }
                if (!acc.isEmpty()) {
                    Node *base = hitShapes.front();
                    const QTransform pInv = base->parent ? base->parent->worldTransform().inverted() : QTransform();
                    auto merged = std::make_unique<Node>(NodeType::Path);
                    const QString opName = subtract ? tr("Shaper Subtract") : tr("Shaper Merge");
                    merged->id = m_backend->document()->nextId(QStringLiteral("shaper"));
                    merged->name = opName;
                    merged->path = PathData::fromPainterPath(pInv.map(acc));
                    merged->style = base->style;
                    auto *st = m_backend->document()->undoStack();
                    st->beginMacro(opName);
                    auto *ins = new InsertNodeCommand(m_backend->document(), base->parent->id, base->indexInParent(), std::move(merged), opName);
                    const QString nid = ins->nodeId();
                    st->push(ins);
                    for (Node *n : hitShapes) st->push(new RemoveNodeCommand(m_backend->document(), n->id, opName));
                    st->endMacro();
                    m_backend->selectIds({nid});
                    m_backend->setStatus(subtract ? tr("Shaper: subtracted overlapping shape") : tr("Shaper: merged %1 shapes").arg(hitShapes.size()));
                    update();
                    return true;
                }
            } else if (hitShapes.size() == 1) {
                const QString rmId = hitShapes.front()->id;
                m_backend->document()->undoStack()->push(new RemoveNodeCommand(m_backend->document(), rmId, tr("Shaper Erase")));
                m_backend->clearSelection();
                m_backend->setStatus(tr("Shaper: erased scribbled shape"));
                update();
                return true;
            }
        }

        // 2. Straight line detection.
        const qreal endDist = QLineF(pts.first(), pts.last()).length();
        qreal maxDev = 0;
        if (endDist > 1e-3) {
            const QPointF ab = pts.last() - pts.first();
            for (const QPointF &p : pts)
                maxDev = std::max(maxDev, std::abs(ab.x() * (p.y() - pts.first().y()) - ab.y() * (p.x() - pts.first().x())) / endDist);
        }
        if (endDist > totalLen * 0.72 && maxDev < endDist * 0.12) {
            auto ln = std::make_unique<Node>(NodeType::Line);
            ln->p1 = pts.first(); ln->p2 = pts.last();
            ln->style = m_backend->defaultStyle();
            if (ln->style.stroke.paint.kind == Paint::None) {
                ln->style.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13));
                ln->style.stroke.width = std::max<qreal>(1.0, ln->style.stroke.width);
            }
            m_backend->addShape(std::move(ln), tr("Shaper Line"));
            m_backend->setStatus(tr("Shaper: created line"));
            update();
            return true;
        }

        // 3. Closed geometric shape recognition (Ellipse/Circle, Triangle, Rectangle/Square, Polygon).
        QList<QPointF> closed = pts;
        if (QLineF(closed.first(), closed.last()).length() > 1.0) closed << closed.first();
        qreal area2 = 0, perim = 0;
        for (int i = 0; i + 1 < closed.size(); ++i) {
            area2 += closed[i].x() * closed[i + 1].y() - closed[i + 1].x() * closed[i].y();
            perim += QLineF(closed[i], closed[i + 1]).length();
        }
        const qreal polyArea = std::abs(area2) * 0.5;
        const qreal bboxArea = std::max<qreal>(1.0, bbox.width() * bbox.height());
        const qreal fillRatio = polyArea / bboxArea;
        const qreal circularity = perim > 1e-6 ? (4.0 * M_PI * polyArea) / (perim * perim) : 0.0;
        QList<QPointF> simp = simplifyPolyline(closed, diag * 0.075);
        if (simp.size() > 1 && QLineF(simp.first(), simp.last()).length() < diag * 0.15) simp.removeLast();

        const bool snapRegular = (mods & Qt::ShiftModifier) || (bbox.width() / std::max<qreal>(1.0, bbox.height()) >= 0.82 && bbox.width() / std::max<qreal>(1.0, bbox.height()) <= 1.22);
        QRectF fitted = bbox;
        if (snapRegular) {
            const qreal side = 0.5 * (bbox.width() + bbox.height());
            fitted = QRectF(bbox.center().x() - side * 0.5, bbox.center().y() - side * 0.5, side, side);
        }

        if (simp.size() == 3 || (fillRatio < 0.62 && simp.size() <= 4)) {
            auto tri = std::make_unique<Node>(NodeType::Path);
            tri->name = tr("Triangle");
            if (simp.size() == 3) {
                SubPath sp; sp.closed = true;
                for (const QPointF &p : simp) sp.anchors << Anchor::at(p);
                tri->path.subs << sp;
            } else {
                tri->path = PathData::polygon(fitted.center(), std::min(fitted.width(), fitted.height()) * 0.5, 3, 0);
            }
            tri->style = m_backend->defaultStyle();
            m_backend->addShape(std::move(tri), tr("Shaper Triangle"));
            m_backend->setStatus(tr("Shaper: created triangle"));
        } else if (circularity >= 0.80 && simp.size() >= 5) {
            auto el = std::make_unique<Node>(NodeType::Ellipse);
            el->rect = fitted;
            el->style = m_backend->defaultStyle();
            m_backend->addShape(std::move(el), tr("Shaper Ellipse"));
            m_backend->setStatus(snapRegular ? tr("Shaper: created circle") : tr("Shaper: created ellipse"));
        } else if (simp.size() == 4 || fillRatio >= 0.70) {
            auto rc = std::make_unique<Node>(NodeType::Rect);
            rc->rect = fitted;
            rc->style = m_backend->defaultStyle();
            m_backend->addShape(std::move(rc), tr("Shaper Rectangle"));
            m_backend->setStatus(snapRegular ? tr("Shaper: created square") : tr("Shaper: created rectangle"));
        } else {
            const int sides = std::clamp<int>(simp.size(), 5, 8);
            auto pg = std::make_unique<Node>(NodeType::Path);
            pg->name = tr("Polygon");
            pg->path = PathData::polygon(fitted.center(), std::min(fitted.width(), fitted.height()) * 0.5, sides, 0);
            pg->style = m_backend->defaultStyle();
            m_backend->addShape(std::move(pg), tr("Shaper Polygon"));
            m_backend->setStatus(tr("Shaper: created %1-sided polygon").arg(sides));
        }
        update();
        return true;
    }
    case Mode::SymbolSpray: {
        const QString smode = m_backend->symbolSprayMode();
        if (m_sprayMacroOpen) {
            m_backend->document()->undoStack()->endMacro();
            m_sprayMacroOpen = false;
            if (!m_sprayAddedIds.isEmpty()) {
                m_backend->selectIds(m_sprayAddedIds);
                m_backend->setStatus(tr("Sprayed %1 symbol instance(s)").arg(m_sprayAddedIds.size()));
            }
            m_sprayAddedIds.clear();
            update();
            return true;
        }
        QList<SetManyPropsCommand::Change> changes;
        for (auto it = m_sprayBefore.cbegin(); it != m_sprayBefore.cend(); ++it) {
            if (Node *n = m_backend->document()->find(it.key())) {
                const NodeProps after = n->props();
                if (after.transform != it.value().transform || after.style.opacity != it.value().style.opacity || after.tint != it.value().tint || after.tintAmount != it.value().tintAmount) {
                    n->setProps(it.value());
                    changes << SetManyPropsCommand::Change{it.key(), it.value(), after};
                }
            }
        }
        m_sprayBefore.clear();
        if (!changes.isEmpty()) {
            m_backend->document()->undoStack()->push(new SetManyPropsCommand(m_backend->document(), changes, tr("Symbol %1").arg(smode)));
            m_backend->setStatus(tr("Updated %1 symbol instance(s)").arg(changes.size()));
        }
        update();
        return true;
    }
    case Mode::SliceDraw: {
        const QRectF r = m_drawRect;
        m_drawRect = QRectF();
        if (r.width() >= 4 && r.height() >= 4) {
            m_backend->addSlice(r.x(), r.y(), r.width(), r.height());
            m_backend->setSelectedSliceIndex(m_backend->document()->slices.size() - 1);
            m_backend->setStatus(tr("Created slice (%1 × %2)").arg(qRound(r.width())).arg(qRound(r.height())));
        }
        update();
        return true;
    }
    case Mode::SliceMove:
    case Mode::SliceResize: {
        if (m_sliceIndex >= 0 && m_sliceIndex < m_backend->document()->slices.size()) {
            const QRectF after = m_backend->document()->slices[m_sliceIndex].rect;
            m_backend->document()->slices[m_sliceIndex].rect = m_sliceBefore;
            if (m_dragStarted && after != m_sliceBefore) {
                m_backend->setSliceRect(m_sliceIndex, after.x(), after.y(), after.width(), after.height());
            }
        }
        m_sliceIndex = -1; m_sliceHandle = -1;
        update();
        return true;
    }
    case Mode::PerspectiveMove: {
        QList<SetManyPropsCommand::Change> changes;
        for (auto it = m_perspBefore.cbegin(); it != m_perspBefore.cend(); ++it) {
            if (Node *n = m_backend->document()->find(it.key())) {
                const NodeProps after = n->props();
                n->setProps(it.value());
                if (m_dragStarted) changes << SetManyPropsCommand::Change{it.key(), it.value(), after};
            }
        }
        m_perspBefore.clear();
        m_perspCopied = false;
        clearOutlineDrawing();
        if (!changes.isEmpty()) {
            m_backend->document()->undoStack()->push(new SetManyPropsCommand(m_backend->document(), changes, tr("Perspective Move")));
            m_backend->setStatus(tr("Moved %1 object(s) in perspective").arg(changes.size()));
        }
        if (m_perspMacroOpen) { m_backend->document()->undoStack()->endMacro(); m_perspMacroOpen = false; }
        update();
        return true;
    }
    case Mode::GraphDraw: {
        QRectF r = m_drawRect;
        m_drawRect = QRectF();
        if (r.width() < 20 || r.height() < 20)
            r = QRectF(m_drawP1.x(), m_drawP1.y(), 320, 220);
        m_backend->createGraph(r.x(), r.y(), r.width(), r.height());
        update();
        return true;
    }
    case Mode::LiveCornerDrag: {
        Node *n = m_backend->document()->find(m_liveCornerNode);
        m_liveCornerLabel.clear();
        if (!n) { m_liveCornerNode.clear(); return true; }
        if (!m_dragStarted && (mods & Qt::AltModifier)) {
            // Alt+click cycles corner style: round -> inverted -> chamfer -> round.
            n->setProps(m_liveCornerBefore);
            if (m_liveCornerSingle && n->type == NodeType::Path
                && m_liveCornerSub >= 0 && m_liveCornerSub < n->path.subs.size()
                && m_liveCornerIdx >= 0 && m_liveCornerIdx < n->path.subs[m_liveCornerSub].anchors.size()) {
                NodeProps after = m_liveCornerBefore;
                auto &a = after.path.subs[m_liveCornerSub].anchors[m_liveCornerIdx];
                a.cornerStyle = LiveCorners::nextStyle(a.cornerStyle);
                m_backend->commitProps(n->id, m_liveCornerBefore, after, tr("Corner Style"));
            } else {
                m_backend->cycleSelectionCornerStyle();
            }
        } else {
            const NodeProps after = n->props();
            if (after != m_liveCornerBefore) {
                n->setProps(m_liveCornerBefore);
                m_backend->commitProps(n->id, m_liveCornerBefore, after, tr("Live Corner"));
            }
        }
        m_liveCornerNode.clear();
        update();
        return true;
    }
    case Mode::MirrorAxisDrag: {
        Node *g = m_backend->document()->find(m_mirrorAxisNode);
        if (g) {
            const NodeProps after = g->props();
            if (after != m_mirrorAxisBefore) {
                g->setProps(m_mirrorAxisBefore);
                m_backend->commitProps(g->id, m_mirrorAxisBefore, after, tr("Mirror Axis"));
            }
        }
        m_mirrorAxisNode.clear();
        update();
        return true;
    }
    case Mode::IntertwineZoneDrag: {
        Node *g = m_backend->document()->find(m_intertwineNode);
        if (g && g->isIntertwine()) {
            if (m_intertwineHandle == 5) {
                if (m_intertwineNewRect.width() >= 3.0 && m_intertwineNewRect.height() >= 3.0 && g->childCount() >= 2) {
                    QString targetId = g->child(0)->id;
                    for (int i = 0; i < g->childCount() - 1; ++i) {
                        const Node *c = g->child(i);
                        if (c->visible && c->transform.mapRect(c->localBounds()).intersects(m_intertwineNewRect)) {
                            targetId = c->id;
                            break;
                        }
                    }
                    NodeProps after = m_intertwineBefore;
                    after.intertwine.zones.append({m_intertwineNewRect, targetId});
                    g->setProps(m_intertwineBefore);
                    m_backend->commitProps(g->id, m_intertwineBefore, after, tr("Add Intertwine Zone"));
                    m_backend->setStatus(tr("Added Intertwine weave zone (%1 total)").arg(after.intertwine.zones.size()));
                }
            } else if (!m_intertwineMoved && m_intertwineHandle == 4 && m_intertwineZone >= 0
                       && m_intertwineZone < g->intertwine.zones.size() && g->childCount() >= 2) {
                g->setProps(m_intertwineBefore);
                m_backend->swapIntertwineZone(m_intertwineZone);
            } else {
                const NodeProps after = g->props();
                if (after != m_intertwineBefore) {
                    g->setProps(m_intertwineBefore);
                    m_backend->commitProps(g->id, m_intertwineBefore, after, tr("Edit Intertwine Zone"));
                }
            }
        }
        m_intertwineNode.clear();
        m_intertwineZone = -1;
        m_intertwineHandle = -1;
        m_intertwineNewRect = {};
        m_intertwineMoved = false;
        update();
        return true;
    }
    case Mode::DimensionHandleDrag: {
        Node *g = m_backend->document()->find(m_dimNode);
        if (g && m_dimBefore && m_dragStarted) {
            auto afterNode = g->clone();
            g->name = m_dimBefore->name;
            g->extraAttrs = m_dimBefore->extraAttrs;
            g->children.clear();
            for (const auto &c : m_dimBefore->children) g->appendChild(c->clone());
            m_backend->document()->notifyStructureChanged();   // the Layers model holds the replaced children
            if (afterNode->extraAttrs.value(QStringLiteral("omavector:dim-params"))
                != m_dimBefore->extraAttrs.value(QStringLiteral("omavector:dim-params"))) {
                m_backend->document()->undoStack()->push(
                    new ReplaceNodeCommand(m_backend->document(), g->id, std::move(afterNode), tr("Edit Dimension")));
            }
        }
        m_dimBefore.reset();
        m_dimNode.clear();
        m_dimKind.clear();
        m_dimParams.clear();
        m_dimHandle = -1;
        m_dimLabel.clear();
        update();
        return true;
    }
    case Mode::FreeDistortDrag: {
        Node *n = m_backend->document()->find(m_freeDistortNode);
        if (n) {
            const NodeProps after = n->props();
            if (after != m_freeDistortBefore) {
                n->setProps(m_freeDistortBefore);
                m_backend->commitProps(n->id, m_freeDistortBefore, after, tr("Free Distort"));
            }
        }
        m_freeDistortNode.clear();
        m_freeDistortEffectIndex = -1;
        m_freeDistortCorner = -1;
        m_freeDistortLabel.clear();
        update();
        return true;
    }
    default:
        return false;
    }
}

void VectorCanvas::extraToolHover(const QPointF &v, const QPointF &doc) {
    Q_UNUSED(v);
    if (!m_backend) return;
    const QString tool = m_backend->tool();
    if (tool == QLatin1String("blend")) {
        const QString id = m_backend->hitTest(doc, kToolHitTol * 2 / m_zoom);
        if (id != m_blendHoverId) { m_blendHoverId = id; update(); }
    } else if (!m_blendHoverId.isEmpty()) {
        m_blendHoverId.clear();
    }
    if (tool == QLatin1String("livepaintselect")) {
        QString gid, fk, ek;
        hitLivePaintAt(m_backend->document(), doc, kSliceHitTol / m_zoom, &gid, &fk, &ek);
        if (gid != m_lpHoverGroup || fk != m_lpHoverFace || ek != m_lpHoverEdge) {
            m_lpHoverGroup = gid; m_lpHoverFace = fk; m_lpHoverEdge = ek;
            update();
        }
    } else if (!m_lpHoverGroup.isEmpty()) {
        m_lpHoverGroup.clear(); m_lpHoverFace.clear(); m_lpHoverEdge.clear();
    }
}

void VectorCanvas::extraToolCancel() {
    if (!m_backend) return;
    if (m_mode == Mode::Liquify) {
        for (auto it = m_liquifyBefore.cbegin(); it != m_liquifyBefore.cend(); ++it)
            if (Node *n = m_backend->document()->find(it.key())) n->setProps(it.value());
        m_liquifyBefore.clear();
        clearOutlineDrawing();
    }
    if (m_mode == Mode::SymbolSpray) {
        if (m_sprayMacroOpen) {
            m_backend->document()->undoStack()->endMacro();
            m_sprayMacroOpen = false;
            if (!m_sprayAddedIds.isEmpty()) { m_ownUndo = true; m_backend->undo(); m_ownUndo = false; }
            m_sprayAddedIds.clear();
        } else {
            for (auto it = m_sprayBefore.cbegin(); it != m_sprayBefore.cend(); ++it)
                if (Node *n = m_backend->document()->find(it.key())) n->setProps(it.value());
            m_sprayBefore.clear();
        }
    }
    if ((m_mode == Mode::SliceMove || m_mode == Mode::SliceResize) && m_sliceIndex >= 0 && m_sliceIndex < m_backend->document()->slices.size()) {
        m_backend->document()->slices[m_sliceIndex].rect = m_sliceBefore;
        m_sliceIndex = -1; m_sliceHandle = -1;
    }
    if (m_mode == Mode::PerspectiveMove) {
        for (auto it = m_perspBefore.cbegin(); it != m_perspBefore.cend(); ++it)
            if (Node *n = m_backend->document()->find(it.key())) n->setProps(it.value());
        m_perspBefore.clear(); m_perspCopied = false;
        if (m_perspMacroOpen) {
            // Undo is refused while a group is open: close it, then take the copies back out.
            m_backend->document()->undoStack()->endMacro();
            m_perspMacroOpen = false;
            m_ownUndo = true; m_backend->undo(); m_ownUndo = false;
        }
        clearOutlineDrawing();
    }
    if (m_mode == Mode::LiveCornerDrag) {
        if (Node *n = m_backend->document()->find(m_liveCornerNode)) n->setProps(m_liveCornerBefore);
        m_liveCornerNode.clear(); m_liveCornerLabel.clear();
    }
    if (m_mode == Mode::MirrorAxisDrag) {
        if (Node *g = m_backend->document()->find(m_mirrorAxisNode)) g->setProps(m_mirrorAxisBefore);
        m_mirrorAxisNode.clear();
    }
    if (m_mode == Mode::IntertwineZoneDrag) {
        if (Node *g = m_backend->document()->find(m_intertwineNode)) g->setProps(m_intertwineBefore);
        m_intertwineNode.clear(); m_intertwineZone = -1; m_intertwineHandle = -1; m_intertwineNewRect = {}; m_intertwineMoved = false;
    }
    if (m_mode == Mode::DimensionHandleDrag) {
        if (Node *g = m_backend->document()->find(m_dimNode); g && m_dimBefore) {
            g->name = m_dimBefore->name;
            g->extraAttrs = m_dimBefore->extraAttrs;
            g->children.clear();
            for (const auto &c : m_dimBefore->children) g->appendChild(c->clone());
            m_backend->document()->notifyStructureChanged();
        }
        m_dimBefore.reset(); m_dimNode.clear(); m_dimKind.clear(); m_dimParams.clear(); m_dimHandle = -1; m_dimLabel.clear();
    }
    if (m_mode == Mode::FreeDistortDrag) {
        if (Node *n = m_backend->document()->find(m_freeDistortNode)) n->setProps(m_freeDistortBefore);
        m_freeDistortNode.clear(); m_freeDistortEffectIndex = -1; m_freeDistortCorner = -1; m_freeDistortLabel.clear();
    }
    m_blendFirstId.clear();
}

void VectorCanvas::centerOnDoc(qreal x, qreal y) {
    QTransform r;
    if (m_rotation != 0) r.rotate(m_rotation);
    r.scale(m_zoom, m_zoom);
    const QPointF mapped = r.map(QPointF(x, y));
    m_pan = QPointF(width() * 0.5 - mapped.x(), height() * 0.5 - mapped.y());
    emit viewChanged();
    update();
}

QRectF VectorCanvas::visibleDocRect() const {
    const QTransform inv = viewTransform().inverted();
    const QPolygonF poly = inv.map(QPolygonF(QRectF(0, 0, width(), height())));
    return poly.boundingRect();
}

namespace {
QPointF liveCornerWidgetViewPos(const VectorCanvas *canvas, const Node *node, const LiveCornerHandle &h) {
    const QTransform wt = node->worldTransform();
    const qreal zoom = std::max<qreal>(0.05, canvas->zoom());
    const qreal sinHalf = std::max<qreal>(0.15, std::sin(h.halfAngle));
    const qreal minInset = 14.0 / zoom;
    const qreal curInset = h.radius / sinHalf;
    const qreal maxInset = std::max(minInset, (h.maxRadius / sinHalf) * 0.92);
    const qreal dist = std::clamp<qreal>(std::max(minInset, curInset), 4.0 / zoom, maxInset);
    return canvas->docToView(wt.map(h.vertex + h.bisector * dist));
}

bool freeDistortCageFor(const Node *node, int *effectIdxOut, QRectF *baseBoxOut, std::array<QPointF, 4> *cornersOut) {
    if (!node || !node->isShape()) return false;
    int idx = -1;
    for (int i = int(node->style.effects.size()) - 1; i >= 0; --i) {
        if (node->style.effects[i].enabled && node->style.effects[i].type == QLatin1String("free-distort")) { idx = i; break; }
    }
    if (idx < 0) return false;
    QPainterPath pre = node->localPath();
    for (int i = 0; i < idx; ++i) {
        const Effect &e = node->style.effects[i];
        if (e.enabled && Effects::isPath(e.type)) pre = Effects::applyPath(pre, e);
    }
    const QRectF box = pre.controlPointRect();
    if (box.width() < 1e-6 || box.height() < 1e-6) return false;
    const Effect &fx = node->style.effects[idx];
    const qreal w = box.width(), h = box.height();
    if (effectIdxOut) *effectIdxOut = idx;
    if (baseBoxOut) *baseBoxOut = box;
    if (cornersOut) {
        (*cornersOut)[0] = box.topLeft() + QPointF(fx.param(QStringLiteral("tlX")) * w / 100.0, fx.param(QStringLiteral("tlY")) * h / 100.0);
        (*cornersOut)[1] = box.topRight() + QPointF(fx.param(QStringLiteral("trX")) * w / 100.0, fx.param(QStringLiteral("trY")) * h / 100.0);
        (*cornersOut)[2] = box.bottomRight() + QPointF(fx.param(QStringLiteral("brX")) * w / 100.0, fx.param(QStringLiteral("brY")) * h / 100.0);
        (*cornersOut)[3] = box.bottomLeft() + QPointF(fx.param(QStringLiteral("blX")) * w / 100.0, fx.param(QStringLiteral("blY")) * h / 100.0);
    }
    return true;
}

QList<QPointF> dimensionHandlesLocal(const QString &kind, const QList<qreal> &p) {
    if (kind == QLatin1String("linear") && p.size() >= 5) {
        const QPointF p1(p[0], p[1]), p2(p[2], p[3]);
        const QPointF d = p2 - p1;
        const qreal len = std::hypot(d.x(), d.y());
        const QPointF n = len > 1e-3 ? QPointF(-d.y() / len, d.x() / len) : QPointF(0, -1);
        return {p1, p2, (p1 + p2) * 0.5 + n * p[4]};
    }
    if (kind == QLatin1String("radial") && p.size() >= 4) {
        const QPointF c(p[0], p[1]);
        const qreal rad = qDegreesToRadians(p[3]);
        return {c, c + QPointF(std::cos(rad), std::sin(rad)) * p[2]};
    }
    if (kind == QLatin1String("angular") && p.size() >= 7) {
        const QPointF v(p[0], p[1]), p1(p[2], p[3]), p2(p[4], p[5]);
        const qreal a1 = std::atan2(p1.y() - v.y(), p1.x() - v.x());
        const qreal a2 = std::atan2(p2.y() - v.y(), p2.x() - v.x());
        const qreal r = std::max<qreal>(12.0, p[6]) + 10.0;
        return {v, v + QPointF(std::cos(a1), std::sin(a1)) * r, v + QPointF(std::cos(a2), std::sin(a2)) * r};
    }
    return {};
}
} // namespace

bool VectorCanvas::liveWidgetPress(const QString &tool, const QPointF &v, const QPointF &doc, Qt::KeyboardModifiers mods) {
    Q_UNUSED(doc);
    if (!m_backend) return false;
    if (tool != QLatin1String("select") && tool != QLatin1String("node")) return false;
    if (m_backend->selectedCount() != 1) return false;
    Node *n = m_backend->document()->find(m_backend->selectedIds().first());
    if (!n || n->effectivelyLocked()) return false;

    // Live Repeat mirror axis handles (center pivot + rotate handle)
    if (tool == QLatin1String("select") && n->isRepeat() && n->repeat.kind == QLatin1String("mirror")) {
        const QRectF sb = LiveRepeat::sourceBounds(n);
        const QPointF axLocal = LiveRepeat::mirrorAxisPoint(n, sb);
        const QTransform wt = n->worldTransform();
        const QPointF axView = docToView(wt.map(axLocal));
        const qreal rad = qDegreesToRadians(n->repeat.axisAngle);
        // The axis direction as it appears on screen, through the group's and the view's transform.
        const QLineF axisView(axView, docToView(wt.map(axLocal + QPointF(std::cos(rad), std::sin(rad)))));
        const QPointF dir = axisView.length() > 1e-9 ? (axisView.p2() - axView) / axisView.length() : QPointF(1, 0);
        const QPointF rotView = axView + dir * 54.0;
        if (QLineF(v, axView).length() <= 10.0) {
            m_mirrorAxisNode = n->id;
            m_mirrorAxisBefore = n->props();
            m_mirrorAxisRotate = false;
            setMode(Mode::MirrorAxisDrag);
            return true;
        }
        if (QLineF(v, rotView).length() <= 10.0) {
            m_mirrorAxisNode = n->id;
            m_mirrorAxisBefore = n->props();
            m_mirrorAxisRotate = true;
            setMode(Mode::MirrorAxisDrag);
            return true;
        }
    }

    // Interactive Intertwine weave zones (corner resize, click-to-swap, drag-to-move, Alt+click delete, Shift+drag add)
    if (tool == QLatin1String("select") && n->isIntertwine()) {
        const QTransform wt = n->worldTransform();
        const QPointF localDoc = wt.inverted().map(doc);
        for (int zi = int(n->intertwine.zones.size()) - 1; zi >= 0; --zi) {
            const QRectF r = n->intertwine.zones[zi].region;
            const QPointF corners[4] = {r.topLeft(), r.topRight(), r.bottomRight(), r.bottomLeft()};
            for (int ci = 0; ci < 4; ++ci) {
                if (QLineF(v, docToView(wt.map(corners[ci]))).length() <= 9.0) {
                    m_intertwineNode = n->id;
                    m_intertwineBefore = n->props();
                    m_intertwineZone = zi;
                    m_intertwineHandle = ci;
                    m_intertwineAnchor = localDoc;
                    m_intertwineOrigRect = r;
                    m_intertwineMoved = false;
                    setMode(Mode::IntertwineZoneDrag);
                    return true;
                }
            }
        }
        if (mods & Qt::ShiftModifier) {
            m_intertwineNode = n->id;
            m_intertwineBefore = n->props();
            m_intertwineZone = -1;
            m_intertwineHandle = 5;
            m_intertwineAnchor = localDoc;
            m_intertwineNewRect = QRectF(localDoc, localDoc);
            m_intertwineMoved = false;
            setMode(Mode::IntertwineZoneDrag);
            return true;
        }
        for (int zi = int(n->intertwine.zones.size()) - 1; zi >= 0; --zi) {
            const QRectF r = n->intertwine.zones[zi].region;
            if (r.contains(localDoc)) {
                if (mods & Qt::AltModifier) {
                    NodeProps before = n->props();
                    NodeProps after = before;
                    after.intertwine.zones.removeAt(zi);
                    m_backend->commitProps(n->id, before, after, tr("Remove Intertwine Zone"));
                    m_backend->setStatus(tr("Removed Intertwine weave zone"));
                    update();
                    return true;
                }
                m_intertwineNode = n->id;
                m_intertwineBefore = n->props();
                m_intertwineZone = zi;
                m_intertwineHandle = 4;
                m_intertwineAnchor = localDoc;
                m_intertwineOrigRect = r;
                m_intertwineMoved = false;
                setMode(Mode::IntertwineZoneDrag);
                return true;
            }
        }
    }

    // Interactive Dimension callout handles (linear endpoints + offset, radial center + tip, angular vertex + rays)
    if (tool == QLatin1String("select")) {
        QString dimKind;
        QList<qreal> dimParams;
        if (Backend::parseDimensionParams(n, &dimKind, &dimParams)) {
            const QTransform wt = n->worldTransform();
            const QList<QPointF> hs = dimensionHandlesLocal(dimKind, dimParams);
            for (int hi = 0; hi < hs.size(); ++hi) {
                if (QLineF(v, docToView(wt.map(hs[hi]))).length() <= 10.0) {
                    m_dimNode = n->id;
                    m_dimKind = dimKind;
                    m_dimParams = dimParams;
                    m_dimHandle = hi;
                    m_dimBefore = n->clone();
                    m_dimLabel = n->name;
                    setMode(Mode::DimensionHandleDrag);
                    return true;
                }
            }
        }
    }

    // Interactive Free Distort 4-corner cage handles
    if (tool == QLatin1String("select")) {
        int fxIdx = -1;
        QRectF baseBox;
        std::array<QPointF, 4> corners;
        if (freeDistortCageFor(n, &fxIdx, &baseBox, &corners)) {
            const QTransform wt = n->worldTransform();
            for (int ci = 0; ci < 4; ++ci) {
                if (QLineF(v, docToView(wt.map(corners[ci]))).length() <= 10.0) {
                    m_freeDistortNode = n->id;
                    m_freeDistortBefore = n->props();
                    m_freeDistortEffectIndex = fxIdx;
                    m_freeDistortCorner = ci;
                    m_freeDistortBaseBox = baseBox;
                    m_freeDistortLabel.clear();
                    setMode(Mode::FreeDistortDrag);
                    return true;
                }
            }
        }
    }

    // Live Corner bullseye widgets on single Rect or Path (bounded to <= 64 corners for performance).
    if (n->type == NodeType::Rect || n->type == NodeType::Path) {
        const auto handles = LiveCorners::handlesFor(n);
        if (!handles.isEmpty() && handles.size() <= 64) {
            for (const LiveCornerHandle &h : handles) {
                const QPointF hv = liveCornerWidgetViewPos(this, n, h);
                if (QLineF(v, hv).length() <= 9.0) {
                    m_liveCornerNode = n->id;
                    m_liveCornerBefore = n->props();
                    m_liveCornerSub = h.sub;
                    m_liveCornerIdx = h.idx;
                    m_liveCornerSingle = (tool == QLatin1String("node")) || bool(mods & Qt::AltModifier);
                    m_liveCornerVertex = h.vertex;
                    m_liveCornerBisector = h.bisector;
                    m_liveCornerHalfAngle = h.halfAngle;
                    m_liveCornerMaxR = h.maxRadius;
                    m_liveCornerStartR = h.radius;
                    m_liveCornerLabel.clear();
                    setMode(Mode::LiveCornerDrag);
                    return true;
                }
            }
        }
    }
    return false;
}

void VectorCanvas::drawExtraToolOverlays(OverlayPainter &p) {
    if (!m_backend) return;
    const QString tool = m_backend->tool();

    // Liquify & Symbol Sprayer brush circle
    if (tool == QLatin1String("liquify") || tool == QLatin1String("symbolspray")) {
        const qreal r = (tool == QLatin1String("liquify") ? m_backend->liquifyRadius() : m_backend->symbolSprayRadius()) * m_zoom;
        QPen pen(m_accent, 1.25, Qt::DashLine); pen.setCosmetic(true);
        p.setPen(pen); p.setBrush(Qt::NoBrush);
        p.drawEllipse(m_lastView, r, r);
        p.drawLine(m_lastView - QPointF(4, 0), m_lastView + QPointF(4, 0));
        p.drawLine(m_lastView - QPointF(0, 4), m_lastView + QPointF(0, 4));
    }

    // Join & Shaper active stroke trail
    if ((m_mode == Mode::Join || m_mode == Mode::Shaper) && m_pencil.size() > 1) {
        QPen pen(m_accent, 1.5, m_mode == Mode::Join ? Qt::DashLine : Qt::SolidLine);
        pen.setCosmetic(true);
        p.setPen(pen); p.setBrush(Qt::NoBrush);
        QPainterPath pp; pp.moveTo(m_pencil.first());
        for (int i = 1; i < m_pencil.size(); ++i) pp.lineTo(m_pencil[i]);
        p.drawPath(viewTransform().map(pp));
    }

    // Blend first-pick and hover outlines
    if (tool == QLatin1String("blend")) {
        const QTransform vt = viewTransform();
        if (!m_blendHoverId.isEmpty() && m_blendHoverId != m_blendFirstId) {
            if (Node *hn = m_backend->document()->find(m_blendHoverId)) {
                QPen pen(m_accent, 1.5, Qt::DashLine); pen.setCosmetic(true);
                p.setPen(pen); p.setBrush(Qt::NoBrush);
                p.drawPath(vt.map(hn->worldPath()));
            }
        }
        if (!m_blendFirstId.isEmpty()) {
            if (Node *fn = m_backend->document()->find(m_blendFirstId)) {
                QPen pen(m_accent, 2.0); pen.setCosmetic(true);
                p.setPen(pen); p.setBrush(Qt::NoBrush);
                p.drawPath(vt.map(fn->worldPath()));
                const QPointF c = docToView(fn->worldBounds().center());
                p.setPen(Qt::NoPen); p.setBrush(m_accent);
                p.drawEllipse(c, 9, 9);
                QFont f(m_fontFamily); f.setPixelSize(11); p.setFont(f);
                p.setPen(Qt::white);
                p.drawText(QRectF(c.x() - 9, c.y() - 9, 18, 18), Qt::AlignCenter, QStringLiteral("1"));
            }
        }
    }

    // Slice draw preview & Graph draw preview
    if ((m_mode == Mode::SliceDraw || m_mode == Mode::GraphDraw) && !m_drawRect.isNull()) {
        const QColor col = m_mode == Mode::SliceDraw ? QColor(0xF9, 0x73, 0x16) : m_accent;
        QPen pen(col, 1.5, Qt::DashLine); pen.setCosmetic(true);
        QColor wash = col; wash.setAlpha(28);
        p.setPen(pen); p.setBrush(wash);
        p.drawRect(viewQuad(m_drawRect).boundingRect());
    }

    // Live Paint Selection face & edge highlights
    if (tool == QLatin1String("livepaintselect")) {
        const QTransform vt = viewTransform();
        auto drawGroupItems = [&](const QString &gid, const QStringList &faces, const QStringList &edges, bool hover) {
            Node *g = m_backend->document()->find(gid);
            if (!g || !g->isLivePaint()) return;
            const QTransform w = g->worldTransform();
            const auto &reg = LivePaint::regions(g);
            QColor wash = m_accent; wash.setAlpha(hover ? 36 : 72);
            QPen fpen(m_accent, hover ? 1.25 : 2.0); fpen.setCosmetic(true);
            for (const QString &fk : faces) {
                for (const auto &f : reg.faces) if (f.key == fk) {
                    const QPainterPath vp = vt.map(w.map(f.path));
                    p.setPen(fpen); p.setBrush(wash);
                    p.drawPath(vp);
                    break;
                }
            }
            QPen epen(m_accent, hover ? 3.0 : 4.5); epen.setCosmetic(true); epen.setCapStyle(Qt::RoundCap);
            for (const QString &ek : edges) {
                for (const auto &e : reg.edges) if (e.key == ek) {
                    p.setPen(epen); p.setBrush(Qt::NoBrush);
                    p.drawPath(vt.map(w.map(e.path)));
                    break;
                }
            }
        };
        if (!m_lpHoverGroup.isEmpty())
            drawGroupItems(m_lpHoverGroup, m_lpHoverFace.isEmpty() ? QStringList{} : QStringList{m_lpHoverFace},
                           m_lpHoverEdge.isEmpty() ? QStringList{} : QStringList{m_lpHoverEdge}, true);
        if (!m_backend->livePaintSelectionGroup().isEmpty())
            drawGroupItems(m_backend->livePaintSelectionGroup(), m_backend->selectedLivePaintFaces(), m_backend->selectedLivePaintEdges(), false);
    }

    // Live Corners bullseye widgets on single selected Rect/Path
    if ((tool == QLatin1String("select") || tool == QLatin1String("node"))
        && m_backend->selectedCount() == 1
        && (m_mode == Mode::None || m_mode == Mode::LiveCornerDrag)) {
        if (Node *n = m_backend->document()->find(m_backend->selectedIds().first())) {
            if (!n->effectivelyLocked() && (n->type == NodeType::Rect || n->type == NodeType::Path)) {
                const auto handles = LiveCorners::handlesFor(n);
                if (!handles.isEmpty() && handles.size() <= 64) {
                    QPen ringPen(m_accent, 1.5); ringPen.setCosmetic(true);
                    for (const LiveCornerHandle &h : handles) {
                        const QPointF hv = liveCornerWidgetViewPos(this, n, h);
                        const bool active = m_mode == Mode::LiveCornerDrag
                            && (!m_liveCornerSingle || (h.sub == m_liveCornerSub && h.idx == m_liveCornerIdx));
                        p.setPen(ringPen);
                        p.setBrush(active ? m_accent : QColor(Qt::white));
                        p.drawEllipse(hv, active ? 5.5 : 4.5, active ? 5.5 : 4.5);
                        p.setPen(Qt::NoPen);
                        p.setBrush(active ? QColor(Qt::white) : m_accent);
                        p.drawEllipse(hv, 1.6, 1.6);
                    }
                    if (m_mode == Mode::LiveCornerDrag && !m_liveCornerLabel.isEmpty()) {
                        const QPointF tagPos = m_lastView + QPointF(14, -18);
                        QFont f(m_fontFamily); f.setPixelSize(11); p.setFont(f);
                        const QRectF box(tagPos.x(), tagPos.y(), 112, 22);
                        p.setPen(QPen(m_accent, 1.0)); p.setBrush(QColor(0x14, 0x18, 0x20, 230));
                        p.drawRoundedRect(box, 4, 4);
                        p.setPen(Qt::white);
                        p.drawText(box, Qt::AlignCenter, m_liveCornerLabel);
                    }
                }
            }
        }
    }

    // Live Repeat guides (Mirror axis line + handles; Radial ring guide)
    if (m_backend->selectedCount() == 1) {
        if (Node *g = m_backend->document()->find(m_backend->selectedIds().first())) {
            if (g->isRepeat()) {
                const QRectF sb = LiveRepeat::sourceBounds(g);
                const QTransform wt = g->worldTransform();
                if (g->repeat.kind == QLatin1String("mirror")) {
                    const QPointF axLocal = LiveRepeat::mirrorAxisPoint(g, sb);
                    const QPointF axView = docToView(wt.map(axLocal));
                    const qreal rad = qDegreesToRadians(g->repeat.axisAngle);
                    const QLineF axisView(axView, docToView(wt.map(axLocal + QPointF(std::cos(rad), std::sin(rad)))));
                    const QPointF dir = axisView.length() > 1e-9 ? (axisView.p2() - axView) / axisView.length() : QPointF(1, 0);
                    QPen axPen(m_accent, 1.5, Qt::DashLine); axPen.setCosmetic(true);
                    p.setPen(axPen); p.setBrush(Qt::NoBrush);
                    p.drawLine(axView - dir * 240.0, axView + dir * 240.0);
                    QPen hPen(m_accent, 1.5); hPen.setCosmetic(true);
                    p.setPen(hPen); p.setBrush(Qt::white);
                    p.drawEllipse(axView, 5.5, 5.5);
                    p.drawEllipse(axView + dir * 54.0, 4.5, 4.5);
                } else if (g->repeat.kind == QLatin1String("radial")) {
                    const QPointF srcC = sb.isValid() ? sb.center() : QPointF(0, 0);
                    const QPointF ringC = g->repeat.hasAxis ? QPointF(g->repeat.axisX, g->repeat.axisY)
                                                            : QPointF(srcC.x(), srcC.y() + g->repeat.radius);
                    const QPointF cv = docToView(wt.map(ringC));
                    const qreal rPx = g->repeat.radius * m_zoom;
                    QPen ringPen(m_accent, 1.25, Qt::DashLine); ringPen.setCosmetic(true);
                    p.setPen(ringPen); p.setBrush(Qt::NoBrush);
                    if (rPx > 2.0) p.drawEllipse(cv, rPx, rPx);
                    p.drawLine(cv - QPointF(5, 0), cv + QPointF(5, 0));
                    p.drawLine(cv - QPointF(0, 5), cv + QPointF(0, 5));
                }
            }
            // Live Blend spine preview
            if (g->isLiveBlend()) {
                const QTransform vt = viewTransform() * g->worldTransform();
                QPen spPen(m_accent, 1.5, Qt::DashLine); spPen.setCosmetic(true);
                p.setPen(spPen); p.setBrush(Qt::NoBrush);
                if (!g->blendSpec.spine.isEmpty()) {
                    p.drawPath(vt.map(g->blendSpec.spine.toPainterPath()));
                } else {
                    QPainterPath spine;
                    bool first = true;
                    for (const auto &c : g->children) {
                        if (!c->visible) continue;
                        const QPointF pt = c->transform.map(c->localBounds().center());
                        if (first) { spine.moveTo(pt); first = false; } else spine.lineTo(pt);
                    }
                    if (!spine.isEmpty()) p.drawPath(vt.map(spine));
                }
            }
        }
    }

    // Draw Inside target dashed corner brackets
    if (m_backend->drawMode() == QLatin1String("inside") && !m_backend->drawInsideTargetId().isEmpty()) {
        if (Node *t = m_backend->document()->find(m_backend->drawInsideTargetId())) {
            const QRectF vr = viewQuad(t->worldBounds()).boundingRect().adjusted(-6, -6, 6, 6);
            QPen brPen(m_accent, 2.0, Qt::DashLine); brPen.setCosmetic(true);
            p.setPen(brPen); p.setBrush(Qt::NoBrush);
            const qreal arm = std::min({18.0, vr.width() * 0.35, vr.height() * 0.35});
            p.drawLine(vr.topLeft(), vr.topLeft() + QPointF(arm, 0));
            p.drawLine(vr.topLeft(), vr.topLeft() + QPointF(0, arm));
            p.drawLine(vr.topRight(), vr.topRight() + QPointF(-arm, 0));
            p.drawLine(vr.topRight(), vr.topRight() + QPointF(0, arm));
            p.drawLine(vr.bottomLeft(), vr.bottomLeft() + QPointF(arm, 0));
            p.drawLine(vr.bottomLeft(), vr.bottomLeft() + QPointF(0, -arm));
            p.drawLine(vr.bottomRight(), vr.bottomRight() + QPointF(-arm, 0));
            p.drawLine(vr.bottomRight(), vr.bottomRight() + QPointF(0, -arm));
        }
    }

    // Text Wrap inflated boundary preview for selected wrap-enabled shapes
    if (m_backend->selectionHasTextWrap()) {
        QPen wrapPen(QColor(0x22, 0xD3, 0xEE, 200), 1.25, Qt::DashLine); wrapPen.setCosmetic(true);
        p.setPen(wrapPen); p.setBrush(Qt::NoBrush);
        for (const QString &id : m_backend->selectedIds()) {
            Node *wn = m_backend->document()->find(id);
            if (!wn || !wn->textWrap) continue;
            const qreal pad = std::max<qreal>(0.0, wn->textWrapOffset);
            const QRectF wr = wn->worldBounds().adjusted(-pad, -pad, pad, pad);
            p.drawPolygon(viewQuad(wr));
        }
    }

    // Interactive handles for Intertwine zones, Dimension callouts, and Free Distort cages
    if (tool == QLatin1String("select") && m_backend->selectedCount() == 1) {
        if (Node *n = m_backend->document()->find(m_backend->selectedIds().first()); n && !n->effectivelyLocked()) {
            const QTransform wt = n->worldTransform();
            if (n->isIntertwine()) {
                const QColor mag(0xEC, 0x48, 0x99);
                QPen hPen(mag, 1.5); hPen.setCosmetic(true);
                for (int zi = 0; zi < n->intertwine.zones.size(); ++zi) {
                    const QRectF r = n->intertwine.zones[zi].region;
                    const QPointF corners[4] = {r.topLeft(), r.topRight(), r.bottomRight(), r.bottomLeft()};
                    for (int ci = 0; ci < 4; ++ci) {
                        const QPointF cv = docToView(wt.map(corners[ci]));
                        const bool active = m_mode == Mode::IntertwineZoneDrag && m_intertwineZone == zi && m_intertwineHandle == ci;
                        p.setPen(hPen);
                        p.setBrush(active ? mag : QColor(Qt::white));
                        p.drawRect(QRectF(cv.x() - 4.0, cv.y() - 4.0, 8.0, 8.0));
                    }
                }
                if (m_mode == Mode::IntertwineZoneDrag && m_intertwineHandle == 5 && !m_intertwineNewRect.isNull()) {
                    QPen np(mag, 1.75, Qt::DashLine); np.setCosmetic(true);
                    p.setPen(np); p.setBrush(QColor(0xEC, 0x48, 0x99, 44));
                    p.drawPolygon((wt * viewTransform()).map(QPolygonF(m_intertwineNewRect)));
                }
            }
            QString dimKind;
            QList<qreal> dimParams;
            if (Backend::parseDimensionParams(n, &dimKind, &dimParams)) {
                const QList<QPointF> hs = dimensionHandlesLocal(dimKind, dimParams);
                const QColor col(0x38, 0xBD, 0xF8);
                QPen hPen(col, 1.5); hPen.setCosmetic(true);
                for (int hi = 0; hi < hs.size(); ++hi) {
                    const QPointF hv = docToView(wt.map(hs[hi]));
                    const bool active = m_mode == Mode::DimensionHandleDrag && m_dimHandle == hi;
                    p.setPen(hPen);
                    p.setBrush(active ? col : QColor(Qt::white));
                    p.drawEllipse(hv, active ? 5.5 : 4.5, active ? 5.5 : 4.5);
                }
                if (m_mode == Mode::DimensionHandleDrag && !m_dimLabel.isEmpty()) {
                    const QPointF tagPos = m_lastView + QPointF(14, -22);
                    QFont f(m_fontFamily); f.setPixelSize(11); p.setFont(f);
                    const qreal tw = QFontMetricsF(f).horizontalAdvance(m_dimLabel) + 18.0;
                    const QRectF box(tagPos.x(), tagPos.y(), std::max<qreal>(96.0, tw), 22);
                    p.setPen(QPen(col, 1.0)); p.setBrush(QColor(0x14, 0x18, 0x20, 230));
                    p.drawRoundedRect(box, 4, 4);
                    p.setPen(Qt::white); p.drawText(box, Qt::AlignCenter, m_dimLabel);
                }
            }
            int fxIdx = -1;
            QRectF baseBox;
            std::array<QPointF, 4> corners;
            if (freeDistortCageFor(n, &fxIdx, &baseBox, &corners)) {
                QPolygonF cage;
                for (int ci = 0; ci < 4; ++ci) cage << docToView(wt.map(corners[ci]));
                const QColor col(0x22, 0xD3, 0xEE);
                QPen cagePen(col, 1.4, Qt::DashLine); cagePen.setCosmetic(true);
                p.setPen(cagePen); p.setBrush(Qt::NoBrush);
                p.drawPolygon(cage);
                QPen hPen(col, 1.6); hPen.setCosmetic(true);
                for (int ci = 0; ci < 4; ++ci) {
                    const QPointF cv = cage[ci];
                    const bool active = m_mode == Mode::FreeDistortDrag && m_freeDistortCorner == ci;
                    QPolygonF diamond;
                    const qreal rad = active ? 6.0 : 5.0;
                    diamond << QPointF(cv.x(), cv.y() - rad) << QPointF(cv.x() + rad, cv.y())
                            << QPointF(cv.x(), cv.y() + rad) << QPointF(cv.x() - rad, cv.y());
                    p.setPen(hPen);
                    p.setBrush(active ? col : QColor(Qt::white));
                    p.drawPolygon(diamond);
                }
                if (m_mode == Mode::FreeDistortDrag && !m_freeDistortLabel.isEmpty()) {
                    const QPointF tagPos = m_lastView + QPointF(14, -22);
                    QFont f(m_fontFamily); f.setPixelSize(11); p.setFont(f);
                    const QRectF box(tagPos.x(), tagPos.y(), 124, 22);
                    p.setPen(QPen(col, 1.0)); p.setBrush(QColor(0x14, 0x18, 0x20, 230));
                    p.drawRoundedRect(box, 4, 4);
                    p.setPen(Qt::white); p.drawText(box, Qt::AlignCenter, m_freeDistortLabel);
                }
            }
        }
    }
}
