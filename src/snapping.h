// The snapping service: one place that knows every position a
// point or a moving box may lock to — ruler guides, artboard edges and
// centres, other objects' bounds and centres, and the grid — and reports
// which lines to draw so the canvas can show smart guides. Pure geometry,
// no Qt Quick.
#pragma once
#include "core/document.h"
#include <QList>
#include <QPointF>
#include <QPainterPath>
#include <QRectF>
#include <QSet>

struct SnapLine {
    bool horizontal = false;   // a horizontal line sits at y = pos
    qreal pos = 0;
    qreal a = 0, b = 0;        // extent along the line, document units
    int kind = 0;              // Snapper::FromGuide | FromArtboard | FromObject | FromGrid | FromNode | FromIntersection | FromTangent | FromPerpendicular
    // A point snap (anchor or intersection): drawn as a marker at `point`
    // rather than a line.
    bool isPoint = false;
    QPointF point;
    // A construction line (tangent or perpendicular): runs from `p1`, the
    // fixed end of the segment being placed, through `p2`, the snapped
    // point, and touches the other outline at `touch`.
    bool isRay = false;
    QPointF p1, p2, touch;
};

// An equal-gap match: the two gaps that came out equal, each a
// dimension line drawn from a to b at `pos` across the other axis, with
// the distance as its label.
struct SnapGap {
    bool horizontal = false;   // the gap runs along x (a horizontal dimension line at y = pos)
    qreal pos = 0;
    qreal a = 0, b = 0;
    qreal value = 0;
};

class Snapper {
public:
    enum Kind { FromGuide = 0, FromArtboard = 1, FromObject = 2, FromGrid = 3, FromNode = 4, FromIntersection = 5, FromTangent = 6, FromPerpendicular = 7 };
    struct Target { qreal pos; qreal a, b; int kind; };
    struct PointTarget { QPointF p; int kind; };

    bool nodes = true;         // snap to other objects' anchors
    bool intersections = true; // and to where their outlines cross
    bool equalGaps = true;     // a moving box snaps to equal spacing with its neighbours
    bool tangents = true;      // a segment being placed snaps tangent or perpendicular to other outlines

    qreal tolerance = 0;       // document units; 0 disables everything but the grid
    bool gridEnabled = false;
    qreal gridSize = 10;
    // Grid kind: 0 rectangular, 1 isometric (lines at ±gridAngle from
    // horizontal, vertical spacing gridSize), 2 polar (rings gridSize apart,
    // gridDivisions spokes about gridCenter). The lattice points are what
    // a point snaps to.
    int gridKind = 0; // 3: projective lattice
    PerspectiveGrid perspective;
    qreal gridAngle = 30;
    int gridDivisions = 12;
    QPointF gridCenter;
    QPointF gridSnapPoint(const QPointF &p) const;   // nearest lattice point, any kind

    // Collect targets. `exclude` are node ids (with their subtrees) that must
    // not be snapped to — the selection while it moves.
    void build(const Document &doc, const QSet<QString> &exclude, bool guides, bool objects, bool artboards);
    void clear() { m_xs.clear(); m_ys.clear(); m_points.clear(); m_rects.clear(); m_polys.clear(); }
    bool empty() const { return m_xs.isEmpty() && m_ys.isEmpty() && m_points.isEmpty(); }

    // Snap one point, each axis on its own. Lines (if given) receive the
    // smart guides to draw. forceGrid snaps to the grid even when disabled.
    QPointF snapPoint(const QPointF &p, QList<SnapLine> *lines = nullptr, bool forceGrid = false) const;
    // Snap the moving end `p` of a segment whose other end `from` is fixed
    // (the pen's last anchor, a line's start, a dragged anchor's neighbour).
    // Guides, anchors and edges bite first; otherwise the segment locks
    // tangent to another outline, or perpendicular to it, when its line
    // passes within tolerance of `p` and touches the outline near `p`.
    QPointF snapFrom(const QPointF &from, const QPointF &p, QList<SnapLine> *lines = nullptr, bool forceGrid = false) const;
    // Snap a box by its edges and centre — or into equal spacing with the
    // objects beside it; returns the delta to add to it. `gaps` receives the
    // dimension lines of an equal-gap match.
    QPointF snapRect(const QRectF &r, QList<SnapLine> *lines = nullptr, QList<SnapGap> *gaps = nullptr) const;

    const QList<Target> &xs() const { return m_xs; }
    const QList<Target> &ys() const { return m_ys; }
    const QList<PointTarget> &points() const { return m_points; }

private:
    bool nearest(const QList<Target> &ts, qreal v, qreal *best, const Target **t) const;
    bool nearestPoint(const QPointF &p, const PointTarget **t) const;
    qreal gridSnap(qreal v) const;
    void collectPoints(const QList<QPainterPath> &outlines);
    QList<Target> m_xs, m_ys;
    QList<PointTarget> m_points;   // anchors and intersections, document space
    QList<QRectF> m_rects;         // object boxes, for equal-gap detection
    QList<QPolygonF> m_polys;      // flattened outlines, document space, for tangents and perpendiculars
};
