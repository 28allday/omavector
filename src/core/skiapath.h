// Skia PathOps behind the geometry seam: Booleans and
// simplification on real curves, where QPainterPath flattens in places
// and can leave stray nodes on tangent contacts. Every entry reports
// `ok = false` when Skia is not built in or the operation failed, and
// the Qt geometry takes over.
#pragma once
#include "geometry.h"
#include <QPainterPath>

namespace SkiaPath {
bool available();
QPainterPath strokeOutline(const QPainterPath &path, const StrokeStyle &stroke, bool *ok, const QList<bool> &closedContours = {});
QPainterPath boolean(Geometry::BoolOp op, const QPainterPath &back, const QPainterPath &front, bool *ok);
QPainterPath simplify(const QPainterPath &path, bool *ok);
}

#ifdef HAVE_SKIA
class SkPath;
// QPainterPath ⇄ SkPath. Explicit contour flags preserve open loops. When
// unavailable (generated outlines), a return to the start implies closure.
SkPath skPathFrom(const QPainterPath &path, const QList<bool> &closedContours = {});
QPainterPath qtPathFrom(const SkPath &path);
#endif
