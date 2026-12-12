// Geometry service: Boolean operations, stroke outlines, hit testing and
// bounds — the one place path geometry is computed. Booleans use Skia
// PathOps when it is built in, and the Qt clipper otherwise.
#pragma once
#include "node.h"
#include <QPainterPath>

namespace Geometry {
enum class BoolOp { Unite, MinusFront, Intersect, Exclude };
QPainterPath boolean(BoolOp op, const QPainterPath &back, const QPainterPath &front);
QPainterPath strokeOutline(const QPainterPath &path, const StrokeStyle &stroke, const QList<bool> &closedContours = {});
// True when coordinate-only closure inference would close an open contour.
bool hasOpenLoops(const QPainterPath &path, const QList<bool> &closedContours);
// The outline of a stroke whose width follows its profile: the path is
// sampled, each sample gets its own half-width, and the two sides close
// into a filled shape (round-ish ends). Falls back to strokeOutline.
QPainterPath variableStrokeOutline(const QPainterPath &path, const StrokeStyle &stroke);
// Where along a path (0..1 of its length) a point falls closest.
qreal positionAlong(const QPainterPath &path, const QPointF &p, QPointF *nearest = nullptr);
// Visual bounds in document space: geometry grown by the stroke.
QRectF visualBounds(const Node *n);
// True when a document-space point is on the node's fill or within
// `tolerance` of its stroke (tolerance in document units).
bool hitTest(const Node *n, const QPointF &docPoint, qreal tolerance);
// Where content of a natural size lands inside a box under an SVG
// preserveAspectRatio value (empty = xMidYMid meet). "slice" overflows
// the box: the caller clips.
QRectF fitRect(const QSizeF &content, const QRectF &box, const QString &aspect);
// Nearest point on any segment: returns distance; sub/idx/t locate it.
qreal nearestOnPath(const PathData &pd, const QPointF &p, int *sub, int *idx, qreal *t);
QPainterPath simplified(const QPainterPath &p);
// Where a path crosses itself: every point at which two
// of its segments cross, from any of its sub-paths, in the path's own units.
// Touching ends of consecutive segments are not crossings.
QList<QPointF> selfIntersections(const QPainterPath &p);
// Arrowheads. The presets, by key; a preset's shape in marker
// units (the stroke width = 1, the path's end at the origin, pointing along
// +x); and every marker of a stroked path placed at the ends of its open
// sub-paths, in the path's own units, as one filled shape.
QStringList markerPresets();
QString markerPresetName(const QString &key);
QPainterPath markerShape(const QString &key);
QPainterPath markerPaths(const QPainterPath &path, const StrokeStyle &stroke);
qreal area(const QPainterPath &p);

// Shape Builder. The overlapping fill areas of `paths` are cut
// into the distinct regions the user can click: every region records which
// input paths cover it, in input order (back to front). Regions smaller
// than `minArea` are dropped, which is what keeps the subset explosion in
// check — a region only survives if it is really there.
struct Region {
    QPainterPath path;
    QList<int> sources;
};
QList<Region> buildRegions(const QList<QPainterPath> &paths, qreal minArea = 0.02);
// Bridge gaps up to `gap` by joining open subpath ends that are close
// enough, so a nearly-closed outline still encloses a region.
QPainterPath closeGaps(const QPainterPath &p, qreal gap);
}
