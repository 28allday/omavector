#include "geometry.h"
#include <QtMath>
#include <limits>
#include "skiapath.h"
#include "textlayout.h"
#include <QPainterPathStroker>
#include <cmath>

QPainterPath Geometry::boolean(BoolOp op, const QPainterPath &back, const QPainterPath &front) {
    // Skia PathOps keeps the curves; the Qt clipper is the fallback.
    if (SkiaPath::available()) { bool ok = false; const QPainterPath r = SkiaPath::boolean(op, back, front, &ok); if (ok) return r; }
    QPainterPath a = back, b = front;
    QPainterPath r;
    switch (op) {
    case BoolOp::Unite: r = a.united(b); break;
    case BoolOp::MinusFront: r = a.subtracted(b); break;
    case BoolOp::Intersect: r = a.intersected(b); break;
    case BoolOp::Exclude: r = a.united(b).subtracted(a.intersected(b)); break;
    }
    return r.simplified();
}

bool Geometry::hasOpenLoops(const QPainterPath &path, const QList<bool> &closedContours) {
    if (closedContours.isEmpty()) return false;
    QPointF start; int contour = -1;
    for (int i = 0; i < path.elementCount(); ++i) {
        const auto e = path.elementAt(i);
        if (e.isMoveTo()) { start = e; ++contour; }
        else if ((i + 1 == path.elementCount() || path.elementAt(i + 1).isMoveTo())
                 && !closedContours.value(contour) && QLineF(start, QPointF(e)).length() < 1e-6) return true;
    }
    return false;
}

QPainterPath Geometry::strokeOutline(const QPainterPath &path, const StrokeStyle &stroke, const QList<bool> &closedContours) {
    // Qt splits a dash at the contour seam into separately capped pieces.
    // Skia joins it through the closing corner, as the canvas does.
    if ((!stroke.dash.isEmpty() || hasOpenLoops(path,closedContours)) && SkiaPath::available()) {
        bool ok=false; const auto outline=SkiaPath::strokeOutline(path,stroke,&ok,closedContours);
        if (ok) return outline;
    }
    // Qt's stroker joins any contour whose ends coincide as if it were
    // closed. Pull each open loop's end back along its last segment by a
    // ten-thousandth of the width, so the ends are capped as authored.
    QPainterPath source = path;
    if (hasOpenLoops(path, closedContours)) {
        const qreal pull = std::max<qreal>(stroke.width, 0.01) * 1e-4;
        QPointF start; int contour = -1;
        for (int i = 0; i < source.elementCount(); ++i) {
            const auto e = source.elementAt(i);
            if (e.isMoveTo()) { start = e; ++contour; continue; }
            if (!(i + 1 == source.elementCount() || source.elementAt(i + 1).isMoveTo())
                || closedContours.value(contour) || QLineF(start, QPointF(e)).length() >= 1e-6) continue;
            for (int j = i - 1; j >= 0; --j) {
                const QLineF back(QPointF(e), QPointF(source.elementAt(j)));
                if (back.length() > pull) { const QPointF end = back.pointAt(pull / back.length()); source.setElementPositionAt(i, end.x(), end.y()); break; }
                if (source.elementAt(j).isMoveTo()) break;
            }
        }
    }
    QPainterPathStroker s;
    s.setWidth(std::max<qreal>(stroke.width, 0.01));
    s.setCapStyle(stroke.cap);
    s.setJoinStyle(stroke.join);
    s.setMiterLimit(stroke.miter);
    if (!stroke.dash.isEmpty()) {
        QList<qreal> pat;
        for (qreal d : stroke.dash) pat << std::max<qreal>(d, 0.01) / s.width();
        if (pat.size() % 2) pat << pat;
        s.setDashPattern(pat);
        s.setDashOffset(stroke.dashOffset / s.width());
    }
    return s.createStroke(source);
}

QRectF Geometry::visualBounds(const Node *n) {
    QRectF b = n->worldBounds();
    if (n->isContainer()) {
        QRectF r;
        for (const auto &c : n->children) { if (!c->visible) continue; const QRectF cb = visualBounds(c.get()); r = r.isNull() ? cb : r.united(cb); }
        return r;
    }
    if (const qreal sw = n->style.maxStrokeWidth(); sw > 0) {
        // Grow by half the widest stroke scaled by the transform's largest
        // axis; an arrowhead reaches further, up to six stroke widths.
        const QTransform t = n->worldTransform();
        const qreal sx = std::hypot(t.m11(), t.m12()), sy = std::hypot(t.m21(), t.m22());
        qreal g = sw / 2 * std::max(sx, sy);
        if (n->style.stroke.hasMarkers()) g = std::max(g, n->style.stroke.width * std::max<qreal>(n->style.stroke.markerScale, 0.01) * 6 * std::max(sx, sy));
        b.adjust(-g, -g, g, g);
    }
    return b;
}

bool Geometry::hitTest(const Node *n, const QPointF &p, qreal tol) {
    // A compound shape is hit as the one shape it paints: a Minus Front
    // hole is empty, a subtracted part paints nothing.
    if (n->isContainer() && !n->isCompound()) {
        for (const auto &c : n->children) if (c->visible && hitTest(c.get(), p, tol)) return true;
        return false;
    }
    if (n->type == NodeType::Unknown) return false;
    // An area text frame is clickable even before it has any text.
    if (n->type == NodeType::Text && n->text.kind == TextData::Area && n->text.text.isEmpty()) return n->worldTransform().map(n->text.box).containsPoint(p, Qt::OddEvenFill);
    // Text is hit by its layout, not only by the ink of its letters: the
    // frame of area text, each line's box of point text, each character's
    // box of text on a path.
    if (n->type == NodeType::Text) {
        bool invertible = false;
        const QPointF local = n->worldTransform().inverted(&invertible).map(p);
        if (invertible && n->text.kind == TextData::Area) { if (n->text.box.contains(local)) return true; }
        else if (invertible) {
            const TextLayoutResult layout = n->textLayout();
            const TextData &t = n->text;
            if (t.kind == TextData::OnPath) { for (const TextGlyph &g : layout.glyphs) if (g.box.contains(local)) return true; }
            else {
                const qreal height = layout.ascent + layout.descent;
                QTransform scale;
                if (!t.vertical && (t.scaleX != 100 || t.scaleY != 100)) { scale.translate(t.pos.x(), t.pos.y()); scale.scale(t.scaleX / 100.0, t.scaleY / 100.0); scale.translate(-t.pos.x(), -t.pos.y()); }
                for (const TextLine &line : layout.lines) {
                    if (line.width <= 0) continue;
                    const QRectF box = t.vertical ? QRectF(line.origin.x() - height / 2, line.origin.y() - layout.ascent, height, line.width)
                                                  : QRectF(line.origin.x(), line.origin.y() - layout.ascent, line.width, height);
                    if (scale.mapRect(box).normalized().contains(local)) return true;
                }
            }
        }
    }
    const QPainterPath world = n->worldPath();
    if (world.isEmpty()) return false;
    const qreal sw = n->style.maxStrokeWidth();
    if (!world.controlPointRect().adjusted(-tol - sw, -tol - sw, tol + sw, tol + sw).contains(p)) return false;
    // A picture paints its whole box, whatever its pixels hold.
    if (n->type == NodeType::Image && world.contains(p)) return true;
    bool anyFill = n->style.fill.kind != Paint::None;
    for (const AppearanceItem &it : n->style.extras) if (it.enabled && it.kind == AppearanceItem::Fill && it.paint.kind != Paint::None) anyFill = true;
    if (anyFill && n->type != NodeType::Line && world.contains(p)) return true;
    // The widest stroke that paints, base or extra, is the one to hit.
    StrokeStyle s = n->style.stroke;
    s.width = sw;
    const QTransform t = n->worldTransform();
    const qreal scale = std::max(std::hypot(t.m11(), t.m12()), std::hypot(t.m21(), t.m22()));
    s.width = s.width * scale + tol * 2;
    s.dash.clear();
    return strokeOutline(world, s).contains(p);
}

QRectF Geometry::fitRect(const QSizeF &content, const QRectF &box, const QString &aspect) {
    const QStringList words = aspect.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const QString align = words.isEmpty() ? QStringLiteral("xMidYMid") : words.first();
    if (align == QLatin1String("none") || content.width() <= 0 || content.height() <= 0 || box.width() <= 0 || box.height() <= 0) return box;
    const bool slice = words.size() > 1 && words[1] == QLatin1String("slice");
    const qreal sx = box.width() / content.width(), sy = box.height() / content.height();
    const qreal s = slice ? std::max(sx, sy) : std::min(sx, sy);
    const qreal w = content.width() * s, h = content.height() * s;
    auto frac = [&](const QString &key) -> qreal { return align.contains(key + QLatin1String("Min")) ? 0 : align.contains(key + QLatin1String("Max")) ? 1 : 0.5; };
    return QRectF(box.x() + (box.width() - w) * frac(QStringLiteral("x")), box.y() + (box.height() - h) * frac(QStringLiteral("Y")), w, h);
}

qreal Geometry::nearestOnPath(const PathData &pd, const QPointF &p, int *subOut, int *idxOut, qreal *tOut) {
    qreal best = std::numeric_limits<qreal>::max();
    for (int s = 0; s < pd.subs.size(); ++s) {
        const int n = pd.subs[s].anchors.size();
        for (int i = 0; i < n; ++i) {
            QPointF c[4];
            if (!pd.segment(s, i, c)) continue;
            // Coarse sample then refine around the best sample.
            qreal bt = 0, bd = std::numeric_limits<qreal>::max();
            for (int k = 0; k <= 24; ++k) {
                const qreal t = k / 24.0;
                const qreal d = QLineF(PathData::cubicAt(c, t), p).length();
                if (d < bd) { bd = d; bt = t; }
            }
            qreal lo = std::max<qreal>(0, bt - 1.0 / 24), hi = std::min<qreal>(1, bt + 1.0 / 24);
            for (int it = 0; it < 20; ++it) {
                const qreal m1 = lo + (hi - lo) / 3, m2 = hi - (hi - lo) / 3;
                if (QLineF(PathData::cubicAt(c, m1), p).length() < QLineF(PathData::cubicAt(c, m2), p).length()) hi = m2; else lo = m1;
            }
            const qreal t = (lo + hi) / 2;
            const qreal d = QLineF(PathData::cubicAt(c, t), p).length();
            if (d < best) { best = d; if (subOut) *subOut = s; if (idxOut) *idxOut = i; if (tOut) *tOut = t; }
        }
    }
    return best;
}

QPainterPath Geometry::simplified(const QPainterPath &p) {
    if (SkiaPath::available()) { bool ok = false; const QPainterPath r = SkiaPath::simplify(p, &ok); if (ok) return r; }
    return p.simplified();
}

QStringList Geometry::markerPresets() { return {QStringLiteral("arrow"), QStringLiteral("triangle"), QStringLiteral("open"), QStringLiteral("circle"), QStringLiteral("square"), QStringLiteral("diamond"), QStringLiteral("bar")}; }
QString Geometry::markerPresetName(const QString &key) {
    if (key == QLatin1String("arrow")) return QStringLiteral("Arrow");
    if (key == QLatin1String("triangle")) return QStringLiteral("Triangle");
    if (key == QLatin1String("open")) return QStringLiteral("Open arrow");
    if (key == QLatin1String("circle")) return QStringLiteral("Circle");
    if (key == QLatin1String("square")) return QStringLiteral("Square");
    if (key == QLatin1String("diamond")) return QStringLiteral("Diamond");
    if (key == QLatin1String("bar")) return QStringLiteral("Bar");
    return QString();
}
QPainterPath Geometry::markerShape(const QString &key) {
    // The end of the line is the origin; the line arrives from -x.
    QPainterPath s;
    if (key == QLatin1String("arrow")) { s.moveTo(0, 0); s.lineTo(-5, -2.5); s.lineTo(-3.5, 0); s.lineTo(-5, 2.5); s.closeSubpath(); }
    else if (key == QLatin1String("triangle")) { s.moveTo(0, 0); s.lineTo(-5, -2.5); s.lineTo(-5, 2.5); s.closeSubpath(); }
    else if (key == QLatin1String("open")) {
        // A chevron with the stroke's own thickness, as a filled shape.
        s.moveTo(0, 0); s.lineTo(-5, -3.2); s.lineTo(-4.3, -4); s.lineTo(1.2, 0); s.lineTo(-4.3, 4); s.lineTo(-5, 3.2); s.closeSubpath();
    }
    else if (key == QLatin1String("circle")) s.addEllipse(QPointF(0, 0), 2, 2);
    else if (key == QLatin1String("square")) s.addRect(QRectF(-2, -2, 4, 4));
    else if (key == QLatin1String("diamond")) { s.moveTo(2.5, 0); s.lineTo(0, -2.5); s.lineTo(-2.5, 0); s.lineTo(0, 2.5); s.closeSubpath(); }
    else if (key == QLatin1String("bar")) s.addRect(QRectF(-0.5, -3, 1, 6));
    return s;
}
QPainterPath Geometry::markerPaths(const QPainterPath &path, const StrokeStyle &stroke) {
    QPainterPath out;
    if (!stroke.hasMarkers() || stroke.width <= 0) return out;
    const qreal unit = stroke.width * std::max<qreal>(stroke.markerScale, 0.01);
    // Walk the elements: each sub-path's first and last points, with the
    // direction the path leaves and arrives along (control points count).
    const int count = path.elementCount();
    int i = 0;
    auto place = [&](const QString &key, const QPointF &at, const QPointF &dir, bool reverse) {
        if (key.isEmpty()) return;
        const qreal len = std::hypot(dir.x(), dir.y());
        if (len <= 1e-9) return;
        qreal angle = std::atan2(dir.y(), dir.x()) * 180 / M_PI;
        if (reverse) angle += 180;
        QTransform t; t.translate(at.x(), at.y()); t.rotate(angle); t.scale(unit, unit);
        out.addPath(t.map(markerShape(key)));
    };
    while (i < count) {
        if (path.elementAt(i).type != QPainterPath::MoveToElement) { ++i; continue; }
        const QPointF start(path.elementAt(i).x, path.elementAt(i).y);
        int j = i + 1;
        while (j < count && path.elementAt(j).type != QPainterPath::MoveToElement) ++j;
        // i..j-1 is the sub-path.
        if (j - i >= 2) {
            const QPainterPath::Element &first = path.elementAt(i + 1);
            const QPointF firstCtrl(first.x, first.y);
            QPointF end(path.elementAt(j - 1).x, path.elementAt(j - 1).y);
            QPointF prev;
            if (path.elementAt(j - 1).type == QPainterPath::CurveToDataElement && j - 2 > i) prev = QPointF(path.elementAt(j - 2).x, path.elementAt(j - 2).y);
            else prev = QPointF(path.elementAt(j - 2).x, path.elementAt(j - 2).y);
            const bool closed = QLineF(end, start).length() < 1e-9;
            if (!closed) {
                place(stroke.markerStart, start, firstCtrl - start, true);
                place(stroke.markerEnd, end, end - prev, false);
            }
        }
        i = j;
    }
    out.setFillRule(Qt::WindingFill);
    return out.isEmpty() ? out : simplified(out);
}

QList<QPointF> Geometry::selfIntersections(const QPainterPath &p) {
    // Flattened segments, each tagged with its sub-path and index so the
    // neighbours that merely share an end can be left out.
    struct Seg { QPointF a, b; int sub, idx, count; QRectF box; };
    QList<Seg> segs;
    int sub = 0;
    for (const QPolygonF &poly : p.toSubpathPolygons()) {
        const int n = poly.size();
        if (n < 2) { ++sub; continue; }
        const bool closed = poly.first() == poly.last();
        const int count = closed ? n - 1 : n - 1;
        for (int i = 0; i < count; ++i) {
            const QPointF a = poly[i], b = poly[i + 1];
            if (a == b) continue;
            segs.append({a, b, sub, i, closed ? count : count + 1, QRectF(a, b).normalized().adjusted(-1e-6, -1e-6, 1e-6, 1e-6)});
        }
        ++sub;
    }
    QList<QPointF> out;
    for (int i = 0; i < segs.size(); ++i) {
        for (int j = i + 1; j < segs.size(); ++j) {
            const Seg &s = segs[i], &t = segs[j];
            if (s.sub == t.sub) {
                // Consecutive segments (and the closing pair) meet by design.
                const int d = std::abs(s.idx - t.idx);
                if (d == 1 || d == s.count - 1) continue;
            }
            if (!s.box.intersects(t.box)) continue;
            const QPointF r = s.b - s.a, q = t.b - t.a;
            const qreal den = r.x() * q.y() - r.y() * q.x();
            if (std::abs(den) < 1e-12) continue;   // parallel
            const QPointF w = t.a - s.a;
            const qreal u = (w.x() * q.y() - w.y() * q.x()) / den;
            const qreal v = (w.x() * r.y() - w.y() * r.x()) / den;
            const qreal eps = 1e-9;
            if (u <= eps || u >= 1 - eps || v <= eps || v >= 1 - eps) continue;   // strictly inside both
            out << s.a + r * u;
        }
    }
    return out;
}

qreal Geometry::area(const QPainterPath &p) {
    qreal total = 0;
    for (const QPolygonF &poly : p.toFillPolygons()) {
        qreal a = 0;
        for (int i = 0, n = poly.size(); i < n; ++i) {
            const QPointF &u = poly[i], &v = poly[(i + 1) % n];
            a += u.x() * v.y() - v.x() * u.y();
        }
        total += std::abs(a) / 2;
    }
    return total;
}

QPainterPath Geometry::closeGaps(const QPainterPath &p, qreal gap) {
    if (gap <= 0) return p;
    // Each subpath that ends near where another begins is joined to it, so
    // an outline drawn in separate strokes still encloses something.
    QList<QPolygonF> polys;
    for (const QPolygonF &poly : p.toSubpathPolygons()) if (poly.size() >= 2) polys << poly;
    if (polys.isEmpty()) return p;
    QPainterPath out;
    QList<bool> used(polys.size(), false);
    for (int i = 0; i < polys.size(); ++i) {
        if (used[i]) continue;
        QPolygonF chain = polys[i];
        used[i] = true;
        bool grew = true;
        while (grew) {
            grew = false;
            for (int j = 0; j < polys.size(); ++j) {
                if (used[j]) continue;
                const QPolygonF &c = polys[j];
                const QPointF end = chain.back();
                if (QLineF(end, c.front()).length() <= gap) { for (int k = 1; k < c.size(); ++k) chain << c[k]; used[j] = true; grew = true; }
                else if (QLineF(end, c.back()).length() <= gap) { for (int k = c.size() - 2; k >= 0; --k) chain << c[k]; used[j] = true; grew = true; }
            }
        }
        if (QLineF(chain.back(), chain.front()).length() <= gap) chain << chain.front();
        out.addPolygon(chain);
    }
    out.setFillRule(p.fillRule());
    return out;
}

QList<Geometry::Region> Geometry::buildRegions(const QList<QPainterPath> &paths, qreal minArea) {
    QList<Region> regions;
    QPainterPath covered;
    for (int i = 0; i < paths.size(); ++i) {
        const QPainterPath &s = paths[i];
        if (s.isEmpty()) continue;
        QList<Region> next;
        next.reserve(regions.size() * 2 + 1);
        for (const Region &r : std::as_const(regions)) {
            const QPainterPath in = boolean(BoolOp::Intersect, r.path, s);
            if (area(in) > minArea) { Region a; a.path = in; a.sources = r.sources; a.sources << i; next << a; }
            const QPainterPath out = boolean(BoolOp::MinusFront, r.path, s);
            if (area(out) > minArea) { Region b; b.path = out; b.sources = r.sources; next << b; }
        }
        const QPainterPath fresh = covered.isEmpty() ? s : boolean(BoolOp::MinusFront, s, covered);
        if (area(fresh) > minArea) { Region f; f.path = fresh; f.sources << i; next << f; }
        regions = next;
        covered = covered.isEmpty() ? s : boolean(BoolOp::Unite, covered, s);
    }
    return regions;
}

QPainterPath Geometry::variableStrokeOutline(const QPainterPath &path, const StrokeStyle &stroke) {
    if (!stroke.variable() || path.isEmpty()) return strokeOutline(path, stroke);
    QPainterPath out;
    out.setFillRule(Qt::WindingFill);
    // Sub-paths one by one, each with its own 0..1 run of the profile.
    QList<QPainterPath> subs;
    QPainterPath cur;
    for (int i = 0; i < path.elementCount(); ++i) {
        const QPainterPath::Element e = path.elementAt(i);
        if (e.type == QPainterPath::MoveToElement) { if (!cur.isEmpty()) subs << cur; cur = QPainterPath(); cur.moveTo(e.x, e.y); }
        else if (e.type == QPainterPath::LineToElement) cur.lineTo(e.x, e.y);
        else if (e.type == QPainterPath::CurveToElement) { const auto c1 = path.elementAt(i + 1), c2 = path.elementAt(i + 2); cur.cubicTo(QPointF(e.x, e.y), QPointF(c1.x, c1.y), QPointF(c2.x, c2.y)); i += 2; }
    }
    if (!cur.isEmpty()) subs << cur;
    for (const QPainterPath &sp : subs) {
        const qreal len = sp.length();
        if (len <= 0) continue;
        const int n = std::max(24, int(len / 2));
        QList<QPointF> left, right;
        for (int i = 0; i <= n; ++i) {
            const qreal t = qreal(i) / n;
            const qreal pc = sp.percentAtLength(t * len);
            const QPointF p = sp.pointAtPercent(pc);
            const qreal a = qDegreesToRadians(sp.angleAtPercent(pc));
            const QPointF nrm(std::sin(a), std::cos(a));   // angleAtPercent is counter-clockwise in screen space
            const qreal h = std::max<qreal>(0.01, stroke.width * stroke.factorAt(t) / 2);
            left << p + nrm * h;
            right << p - nrm * h;
        }
        QPainterPath one;
        one.moveTo(left.first());
        for (int i = 1; i < left.size(); ++i) one.lineTo(left[i]);
        // Round-ish end: an arc through the end point's width.
        if (stroke.cap != Qt::FlatCap) {
            const QPointF c = (left.last() + right.last()) / 2; const qreal r = QLineF(left.last(), right.last()).length() / 2;
            const qreal a0 = std::atan2(left.last().y() - c.y(), left.last().x() - c.x());
            for (int k = 1; k < 8; ++k) { const qreal a = a0 - k * M_PI / 8; one.lineTo(c + QPointF(std::cos(a) * r, std::sin(a) * r)); }
        }
        for (int i = right.size() - 1; i >= 0; --i) one.lineTo(right[i]);
        if (stroke.cap != Qt::FlatCap) {
            const QPointF c = (left.first() + right.first()) / 2; const qreal r = QLineF(left.first(), right.first()).length() / 2;
            const qreal a0 = std::atan2(right.first().y() - c.y(), right.first().x() - c.x());
            for (int k = 1; k < 8; ++k) { const qreal a = a0 - k * M_PI / 8; one.lineTo(c + QPointF(std::cos(a) * r, std::sin(a) * r)); }
        }
        one.closeSubpath();
        out.addPath(one);
    }
    return simplified(out);
}

qreal Geometry::positionAlong(const QPainterPath &path, const QPointF &p, QPointF *nearest) {
    const qreal len = path.length();
    if (len <= 0) { if (nearest) *nearest = p; return 0; }
    qreal bestT = 0, bestD = std::numeric_limits<qreal>::max();
    QPointF bestP;
    const int n = std::max(64, int(len / 2));
    for (int i = 0; i <= n; ++i) {
        const qreal t = qreal(i) / n;
        const QPointF q = path.pointAtPercent(path.percentAtLength(t * len));
        const qreal d = QLineF(p, q).length();
        if (d < bestD) { bestD = d; bestT = t; bestP = q; }
    }
    // Refine between the neighbouring samples.
    for (int pass = 0; pass < 3; ++pass) {
        const qreal step = 1.0 / n / (pass + 1) / 2;
        for (const qreal t : {bestT - step, bestT + step}) {
            if (t < 0 || t > 1) continue;
            const QPointF q = path.pointAtPercent(path.percentAtLength(t * len));
            const qreal d = QLineF(p, q).length();
            if (d < bestD) { bestD = d; bestT = t; bestP = q; }
        }
    }
    if (nearest) *nearest = bestP;
    return bestT;
}
