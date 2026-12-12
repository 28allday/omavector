#include "snapping.h"
#include <QLineF>
#include <QMap>
#include <algorithm>
#include <QtMath>
#include <cmath>

void Snapper::build(const Document &doc, const QSet<QString> &exclude, bool guides, bool objects, bool artboards) {
    clear();
    if (guides && doc.guidesVisible) {
        for (const Guide &g : doc.guides) {
            // Guides run forever; the extent is filled in when drawn.
            if (g.horizontal) m_ys.append({g.pos, -1e9, 1e9, FromGuide});
            else m_xs.append({g.pos, -1e9, 1e9, FromGuide});
        }
        // Path-guides: arbitrary visible vector shapes converted to guides.
        std::vector<Node *> allGuides;
        if (doc.root()) const_cast<Document &>(doc).root()->collect(allGuides);
        for (Node *n : allGuides) {
            if (!n->isGuide) continue;
            bool skip = false;
            for (const Node *p = n; p; p = p->parent) { if (!p->visible || exclude.contains(p->id)) { skip = true; break; } }
            if (skip) continue;
            const QRectF r = n->worldBounds();
            if (r.isValid() && std::isfinite(r.width()) && std::isfinite(r.height())) {
                for (qreal x : {r.left(), r.center().x(), r.right()}) m_xs.append({x, r.top(), r.bottom(), FromGuide});
                for (qreal y : {r.top(), r.center().y(), r.bottom()}) m_ys.append({y, r.left(), r.right(), FromGuide});
            }
            const QPainterPath wp = n->worldPath();
            if (wp.isEmpty()) continue;
            const int ec = wp.elementCount();
            for (int i = 0; i < ec; ++i) {
                const QPainterPath::Element e = wp.elementAt(i);
                if (e.type == QPainterPath::CurveToElement) continue;
                if (e.type == QPainterPath::CurveToDataElement && i + 1 < ec && wp.elementAt(i + 1).type == QPainterPath::CurveToDataElement) continue;
                m_points.append({QPointF(e), FromGuide});
            }
            for (const QPolygonF &poly : wp.toSubpathPolygons()) {
                if (poly.size() < 2) continue;
                m_polys.append(poly);
                const int stride = std::max(1, int(poly.size()) / 32);
                for (int i = 0; i < poly.size(); i += stride)
                    m_points.append({poly[i], FromGuide});
            }
        }
    }
    if (artboards) {
        for (const Artboard &ab : doc.artboards) {
            const QRectF r = ab.rect;
            for (qreal x : {r.left(), r.center().x(), r.right()}) m_xs.append({x, r.top(), r.bottom(), FromArtboard});
            for (qreal y : {r.top(), r.center().y(), r.bottom()}) m_ys.append({y, r.left(), r.right(), FromArtboard});
        }
    }
    if (objects) {
        std::vector<Node *> all;
        const_cast<Document &>(doc).root()->collect(all);
        QList<QPainterPath> outlines;
        for (Node *n : all) {
            if (n->type == NodeType::Layer || n->type == NodeType::Unknown || n->isGuide) continue;
            bool skip = false;
            for (const Node *p = n; p; p = p->parent) { if (!p->visible || exclude.contains(p->id)) { skip = true; break; } }
            if (skip) continue;
            const QRectF r = n->worldBounds();
            if (r.isNull() || !std::isfinite(r.width()) || !std::isfinite(r.height())) continue;
            for (qreal x : {r.left(), r.center().x(), r.right()}) m_xs.append({x, r.top(), r.bottom(), FromObject});
            for (qreal y : {r.top(), r.center().y(), r.bottom()}) m_ys.append({y, r.left(), r.right(), FromObject});
            if (n->isShape()) {
                m_rects.append(r);
                if (nodes || intersections || tangents) outlines.append(n->worldPath());
            }
        }
        collectPoints(outlines);
        if (tangents) {
            int segments = 0;
            for (const QPainterPath &path : outlines) {
                for (const QPolygonF &poly : path.toSubpathPolygons()) {
                    if (poly.size() < 2) continue;
                    m_polys.append(poly);
                    segments += poly.size();
                    if (segments > 20000) break;
                }
                if (segments > 20000) break;
            }
            if (segments > 20000) m_polys.clear();   // too busy to test at pointer speed
        }
    }
}

// Anchors: the end of every path element. Intersections: where the
// flattened outlines of two objects cross, for pairs whose boxes overlap,
// capped so a busy document cannot stall the pointer.
void Snapper::collectPoints(const QList<QPainterPath> &outlines) {
    if (nodes) {
        for (const QPainterPath &path : outlines) {
            const int n = path.elementCount();
            for (int i = 0; i < n; ++i) {
                const QPainterPath::Element e = path.elementAt(i);
                if (e.type == QPainterPath::CurveToElement) continue;   // the first control point
                if (e.type == QPainterPath::CurveToDataElement && i + 1 < n && path.elementAt(i + 1).type == QPainterPath::CurveToDataElement) continue;   // the second
                m_points.append({QPointF(e), FromNode});
            }
        }
    }
    if (!intersections || outlines.size() < 2) return;
    struct Poly { QList<QPolygonF> polys; QRectF bounds; };
    QList<Poly> polys;
    int segments = 0;
    for (const QPainterPath &path : outlines) {
        Poly p; p.polys = path.toSubpathPolygons(); p.bounds = path.controlPointRect();
        for (const QPolygonF &poly : p.polys) segments += poly.size();
        // Once over the work budget, later outlines cannot bring us
        // back under it. Anchor targets above remain complete.
        if (segments > 6000) return;
        polys.append(p);
    }
    auto cross = [](const QPointF &a, const QPointF &b, const QPointF &c, const QPointF &d, QPointF *out) {
        const QPointF r = b - a, s = d - c;
        const qreal den = r.x() * s.y() - r.y() * s.x();
        if (std::abs(den) < 1e-12) return false;
        const QPointF ac = c - a;
        const qreal t = (ac.x() * s.y() - ac.y() * s.x()) / den, u = (ac.x() * r.y() - ac.y() * r.x()) / den;
        if (t < 0 || t > 1 || u < 0 || u > 1) return false;
        *out = a + r * t;
        return true;
    };
    // Only segments inside the two outlines' common box can cross, and the
    // segment pairs actually tested share one budget across all outlines.
    struct Segment { QPointF a, b; };
    constexpr qint64 kPairBudget = 250000;
    qint64 work = 0;
    const auto inBox = [&work](const QList<QPolygonF> &polys, const QRectF &box) {
        QList<Segment> out;
        for (const QPolygonF &poly : polys)
            for (int k = 0; k + 1 < poly.size(); ++k) {
                ++work;
                const QPointF a = poly[k], b = poly[k + 1];
                if (std::max(a.x(), b.x()) < box.left() || std::min(a.x(), b.x()) > box.right()
                    || std::max(a.y(), b.y()) < box.top() || std::min(a.y(), b.y()) > box.bottom()) continue;
                out.append({a, b});
            }
        return out;
    };
    int found = 0;
    for (int i = 0; i < polys.size(); ++i)
        for (int j = i + 1; j < polys.size(); ++j) {
            // Grown by a hair: a straight line's box has no area and would never "intersect".
            const QRectF bi = polys[i].bounds.adjusted(-1, -1, 1, 1), bj = polys[j].bounds.adjusted(-1, -1, 1, 1);
            if (!bi.intersects(bj)) continue;
            if (work >= kPairBudget) return;
            const QRectF common = bi.intersected(bj);
            const QList<Segment> sa = inBox(polys[i].polys, common);
            if (sa.isEmpty()) continue;
            const QList<Segment> sb = inBox(polys[j].polys, common);
            // A pair too dense for what is left is skipped; cheaper pairs still count.
            const qint64 pairs = qint64(sa.size()) * sb.size();
            if (work + pairs > kPairBudget) continue;
            work += pairs;
            for (const Segment &a : sa)
                for (const Segment &b : sb) {
                    QPointF x;
                    if (!cross(a.a, a.b, b.a, b.b, &x)) continue;
                    // Shared anchors are anchors, not crossings.
                    if ((x - a.a).manhattanLength() < 1e-6 || (x - a.b).manhattanLength() < 1e-6) continue;
                    m_points.append({x, FromIntersection});
                    if (++found >= 400) return;
                }
        }
}

bool Snapper::nearestPoint(const QPointF &p, const PointTarget **t) const {
    if (tolerance <= 0) return false;
    qreal bestDist = tolerance;
    bool found = false;
    for (const PointTarget &c : m_points) {
        const qreal d = std::hypot(c.p.x() - p.x(), c.p.y() - p.y());
        // An intersection beats an anchor at the same distance: it is the rarer, more deliberate target.
        if (d < bestDist || (found && d == bestDist && c.kind > (*t)->kind)) { bestDist = d; *t = &c; found = true; }
    }
    return found;
}

bool Snapper::nearest(const QList<Target> &ts, qreal v, qreal *best, const Target **t) const {
    if (tolerance <= 0) return false;
    qreal bestDist = tolerance;
    bool found = false;
    for (const Target &c : ts) {
        const qreal d = std::abs(c.pos - v);
        // Ties go to the earlier kind: guides beat artboards beat objects.
        if (d < bestDist || (found && d == bestDist && c.kind < (*t)->kind)) { bestDist = d; *best = c.pos; *t = &c; found = true; }
    }
    return found;
}

qreal Snapper::gridSnap(qreal v) const { return gridSize > 0 ? std::round(v / gridSize) * gridSize : v; }

QPointF Snapper::gridSnapPoint(const QPointF &p) const {
    if (gridSize <= 0) return p;
    if (gridKind == 3) return perspective.snap(p,gridSize);
    if (gridKind == 1) {
        // Verticals every g; the ±angle families cross them at lattice points
        // (i·g, j·h + i·g·tan a) with h = 2·g·tan a, so every line of each
        // family passes through lattice points.
        const qreal g = gridSize, t = std::tan(qDegreesToRadians(std::clamp<qreal>(gridAngle, 5, 85))), h = 2 * g * t;
        const qreal i = std::round(p.x() / g);
        const qreal j = std::round((p.y() - i * g * t) / h);
        return QPointF(i * g, j * h + i * g * t);
    }
    if (gridKind == 2) {
        const QPointF d = p - gridCenter;
        const qreal r = std::round(std::hypot(d.x(), d.y()) / gridSize) * gridSize;
        if (r <= 0) return gridCenter;
        const qreal step = 2 * M_PI / std::max(gridDivisions, 2);
        const qreal a = std::round(std::atan2(d.y(), d.x()) / step) * step;
        return gridCenter + QPointF(r * std::cos(a), r * std::sin(a));
    }
    return QPointF(gridSnap(p.x()), gridSnap(p.y()));
}

QPointF Snapper::snapPoint(const QPointF &p, QList<SnapLine> *lines, bool forceGrid) const {
    QPointF out = p;
    const bool grid = gridEnabled || forceGrid;
    if (grid && gridKind == 3) return gridSnapPoint(p);
    // A point target locks both axes at once and wins over any line.
    if (const PointTarget *pt = nullptr; nearestPoint(p, &pt)) {
        if (lines) { SnapLine l; l.isPoint = true; l.point = pt->p; l.kind = pt->kind; l.pos = pt->p.x(); l.a = l.b = pt->p.y(); lines->append(l); }
        return pt->p;
    }
    qreal v; const Target *t = nullptr;
    bool hitX = false, hitY = false;
    if (nearest(m_xs, p.x(), &v, &t)) {
        out.setX(v); hitX = true;
        if (lines) lines->append({false, v, std::min(t->a, p.y()), std::max(t->b, p.y()), t->kind});
    } else if (grid && gridKind == 0) out.setX(gridSnap(p.x()));
    if (nearest(m_ys, p.y(), &v, &t)) {
        out.setY(v); hitY = true;
        if (lines) lines->append({true, v, std::min(t->a, p.x()), std::max(t->b, p.x()), t->kind});
    } else if (grid && gridKind == 0) out.setY(gridSnap(p.y()));
    // An isometric or polar lattice is a set of points, so it only takes
    // over when nothing else caught either axis.
    if (grid && gridKind != 0 && !hitX && !hitY) out = gridSnapPoint(p);
    return out;
}

QPointF Snapper::snapFrom(const QPointF &from, const QPointF &p, QList<SnapLine> *lines, bool forceGrid) const {
    if (gridKind == 3 && (gridEnabled || forceGrid)) return gridSnapPoint(p);
    QList<SnapLine> own;
    const QPointF plain = snapPoint(p, &own, forceGrid);
    bool bit = false;
    for (const SnapLine &l : own) if (l.kind != FromGrid) bit = true;
    if (bit || !tangents || tolerance <= 0 || m_polys.isEmpty() || QLineF(from, p).length() < 1e-6) {
        if (lines) lines->append(own);
        return plain;
    }
    // Construction lines through `from`: tangents touch the outline at a
    // vertex whose neighbours both lie to one side of the line; a
    // perpendicular meets a segment where the segment's direction is
    // normal to the line from `from`. The touch must be close to `p`, so
    // a far-off curve cannot pull the segment about.
    const qreal near = tolerance * 8;
    struct Best { qreal dist; QPointF at, touch; int kind; };
    Best best{tolerance, QPointF(), QPointF(), FromTangent};
    bool found = false;
    auto consider = [&](const QPointF &touch, int kind) {
        if (QLineF(touch, p).length() > near) return;
        const QPointF dir = touch - from;
        const qreal len = std::hypot(dir.x(), dir.y());
        if (len < 1e-6) return;
        const QPointF u = dir / len;
        const QPointF fp = p - from;
        const qreal along = fp.x() * u.x() + fp.y() * u.y();
        if (along <= 0) return;                                   // behind the fixed end
        const QPointF proj = from + u * along;
        const qreal d = QLineF(proj, p).length();
        // A perpendicular beats a tangent at the same distance: it is the more deliberate construction.
        if (d < best.dist || (found && d == best.dist && kind > best.kind)) { best = {d, proj, touch, kind}; found = true; }
    };
    auto cross = [](const QPointF &a, const QPointF &b) { return a.x() * b.y() - a.y() * b.x(); };
    for (const QPolygonF &poly : m_polys) {
        const int n = poly.size();
        const bool closed = n > 2 && QLineF(poly.first(), poly.last()).length() < 1e-6;
        const int count = closed ? n - 1 : n;
        // Skip an outline that `from` itself sits on: every line from it would be a tangent.
        for (int i = 0; i < count; ++i) {
            const QPointF a = poly[i], b = poly[(i + 1) % n];
            const QPointF seg = b - a;
            const qreal l2 = seg.x() * seg.x() + seg.y() * seg.y();
            if (l2 < 1e-12) continue;
            const qreal t = ((from.x() - a.x()) * seg.x() + (from.y() - a.y()) * seg.y()) / l2;
            if (t >= 0 && t <= 1) {
                const QPointF q = a + seg * t;
                if (QLineF(q, from).length() > 1e-6) consider(q, FromPerpendicular);
            }
            if (!closed && i == 0) continue;
            const QPointF prev = closed ? poly[(i - 1 + count) % count] : poly[i - 1];
            // The foot can also fall on the vertex itself: the direction to
            // `from` swaps sides between the segment in and the segment out.
            const QPointF fa = from - a;
            const qreal in = fa.x() * (a.x() - prev.x()) + fa.y() * (a.y() - prev.y()), out = fa.x() * seg.x() + fa.y() * seg.y();
            if ((in > 0) != (out > 0) && QLineF(a, from).length() > 1e-6) consider(a, FromPerpendicular);
            // Vertex a as a support point of the line from `from`.
            const QPointF va = a - from, vp = prev - from, vb = b - from;
            const qreal c1 = cross(va, vp), c2 = cross(va, vb);
            if (std::abs(c1) < 1e-9 || std::abs(c2) < 1e-9) continue;
            if ((c1 > 0) == (c2 > 0)) consider(a, FromTangent);
        }
    }
    if (!found) { if (lines) lines->append(own); return plain; }
    if (lines) { SnapLine l; l.isRay = true; l.kind = best.kind; l.p1 = from; l.p2 = best.at; l.touch = best.touch; lines->append(l); }
    return best.at;
}

namespace {
// Equal-gap candidates along one axis. `lo/hi` are the moving box's
// extent on that axis, `span` its extent on the other (neighbours must
// overlap it). Each candidate is a new `lo` with the two gaps to show.
struct GapCandidate { qreal lo; qreal gap; qreal a1, b1, a2, b2; qreal cross; };
void gapCandidates(qreal lo, qreal hi, qreal spanLo, qreal spanHi, const QList<QRectF> &rects, bool alongX, QList<GapCandidate> *out) {
    struct Box { qreal lo, hi, sLo, sHi; };
    QList<Box> boxes;
    for (const QRectF &r : rects) {
        const Box b = alongX ? Box{r.left(), r.right(), r.top(), r.bottom()} : Box{r.top(), r.bottom(), r.left(), r.right()};
        if (b.sHi < spanLo || b.sLo > spanHi) continue;   // not beside the moving box
        boxes.append(b);
    }
    const qreal w = hi - lo;
    auto overlap = [&](const Box &b) { return (std::min(b.sHi, spanHi) + std::max(b.sLo, spanLo)) / 2; };
    QMap<qreal,QList<int>> byLo,byHi;
    for(int i=0;i<boxes.size();++i){byLo[boxes[i].lo].append(i);byHi[boxes[i].hi].append(i);}
    for (int i = 0; i < boxes.size(); ++i) {
        const Box &A=boxes[i];
        struct Match { int phase,index; GapCandidate candidate; };
        QList<Match> matches;
        const auto nearest=[&](const auto &map,qreal target,auto first,auto last,int phase,auto accept,auto make){
            if(first==last)return;
            auto middle=map.lowerBound(target);
            if(middle==map.cend() || (last!=map.cend()&&middle.key()>=last.key()))middle=last;
            else if(middle.key()<first.key())middle=first;
            const auto collect=[&](auto it,int direction){
                while(it!=last){
                    // Equal coordinates produce equal spacing. A tie goes to
                    // the last eligible node.
                    const auto &ids=it.value();
                    for(auto id=ids.crbegin();id!=ids.crend();++id)
                        if(*id!=i && accept(boxes[*id])){matches.append({phase,*id,make(boxes[*id])});return;}
                    if(direction>0)++it;else{if(it==first)return;--it;}
                }
            };
            if(middle!=last)collect(middle,1);
            if(middle!=first){auto before=middle;--before;collect(before,-1);}
        };
        nearest(byLo,2*lo+w-A.hi,byLo.upperBound(A.hi+w),byLo.cend(),0,
            [](const Box &){return true;},[&](const Box &B){const qreal gap=(B.lo-A.hi-w)/2,nlo=A.hi+gap;return GapCandidate{nlo,gap,A.hi,nlo,nlo+w,B.lo,overlap(A)};});
        nearest(byLo,A.lo+A.hi-w-lo,byLo.lowerBound(A.hi),byLo.cend(),1,
            [](const Box &){return true;},[&](const Box &B){const qreal gap=B.lo-A.hi,nlo=A.lo-gap-w;return GapCandidate{nlo,gap,nlo+w,A.lo,A.hi,B.lo,overlap(A)};});
        nearest(byHi,A.hi+A.lo-lo,byHi.cbegin(),byHi.upperBound(A.lo),1,
            [&](const Box &B){return B.lo<A.hi;},[&](const Box &B){const qreal gap=A.lo-B.hi,nlo=A.hi+gap;return GapCandidate{nlo,gap,B.hi,A.lo,A.hi,nlo,overlap(A)};});
        std::sort(matches.begin(),matches.end(),[](const Match &a,const Match &b){return a.phase<b.phase||(a.phase==b.phase&&a.index<b.index);});
        for(const auto &match:matches)out->append(match.candidate);
    }
}
}

QPointF Snapper::snapRect(const QRectF &r, QList<SnapLine> *lines, QList<SnapGap> *gaps) const {
    QPointF delta(0, 0);
    // X: edges and centre compete, then equal gaps; the closest wins.
    {
        qreal bestD = tolerance + 1, bestV = 0, bestFrom = 0; const Target *bestT = nullptr;
        for (qreal x : {r.left(), r.center().x(), r.right()}) {
            qreal v; const Target *t = nullptr;
            if (nearest(m_xs, x, &v, &t) && std::abs(v - x) < bestD) { bestD = std::abs(v - x); bestV = v; bestFrom = x; bestT = t; }
        }
        // Equal gaps compete too; on a tie the gap wins and the coinciding
        // alignment line is still drawn, since both are true.
        const GapCandidate *bestG = nullptr;
        QList<GapCandidate> cands;
        if (equalGaps && tolerance > 0) {
            qreal gd = bestD + 1e-9;
            gapCandidates(r.left(), r.right(), r.top(), r.bottom(), m_rects, true, &cands);
            for (const GapCandidate &c : cands) { const qreal d = std::abs(c.lo - r.left()); if (d <= gd && d < tolerance) { gd = d; bestG = &c; } }
        }
        if (bestG) {
            delta.setX(bestG->lo - r.left());
            if (gaps) { gaps->append({true, bestG->cross, bestG->a1, bestG->b1, bestG->gap}); gaps->append({true, bestG->cross, bestG->a2, bestG->b2, bestG->gap}); }
            if (bestT && lines && std::abs((bestV - bestFrom) - delta.x()) < 1e-6) lines->append({false, bestV, std::min(bestT->a, r.top()), std::max(bestT->b, r.bottom()), bestT->kind});
        } else if (bestT) { delta.setX(bestV - bestFrom); if (lines) lines->append({false, bestV, std::min(bestT->a, r.top()), std::max(bestT->b, r.bottom()), bestT->kind}); }
        else if (gridEnabled && gridKind == 0) delta.setX(gridSnap(r.left()) - r.left());
    }
    {
        qreal bestD = tolerance + 1, bestV = 0, bestFrom = 0; const Target *bestT = nullptr;
        for (qreal y : {r.top(), r.center().y(), r.bottom()}) {
            qreal v; const Target *t = nullptr;
            if (nearest(m_ys, y, &v, &t) && std::abs(v - y) < bestD) { bestD = std::abs(v - y); bestV = v; bestFrom = y; bestT = t; }
        }
        // Equal gaps compete too; on a tie the gap wins and the coinciding
        // alignment line is still drawn, since both are true.
        const GapCandidate *bestG = nullptr;
        QList<GapCandidate> cands;
        if (equalGaps && tolerance > 0) {
            qreal gd = bestD + 1e-9;
            gapCandidates(r.top(), r.bottom(), r.left(), r.right(), m_rects, false, &cands);
            for (const GapCandidate &c : cands) { const qreal d = std::abs(c.lo - r.top()); if (d <= gd && d < tolerance) { gd = d; bestG = &c; } }
        }
        if (bestG) {
            delta.setY(bestG->lo - r.top());
            if (gaps) { gaps->append({false, bestG->cross, bestG->a1, bestG->b1, bestG->gap}); gaps->append({false, bestG->cross, bestG->a2, bestG->b2, bestG->gap}); }
            if (bestT && lines && std::abs((bestV - bestFrom) - delta.y()) < 1e-6) lines->append({true, bestV, std::min(bestT->a, r.left()), std::max(bestT->b, r.right()), bestT->kind});
        } else if (bestT) { delta.setY(bestV - bestFrom); if (lines) lines->append({true, bestV, std::min(bestT->a, r.left()), std::max(bestT->b, r.right()), bestT->kind}); }
        else if (gridEnabled && gridKind == 0) delta.setY(gridSnap(r.top()) - r.top());
    }
    // A lattice grid: the top-left corner lands on a lattice point when nothing else bit.
    if (gridEnabled && gridKind != 0 && delta.isNull()) delta = gridSnapPoint(r.topLeft()) - r.topLeft();
    return delta;
}
