// Live effects: the catalogue, the path effects that rewrite an
// outline before it is painted, the raster effects that work on painted
// pixels, transform copies, and the plain-SVG <filter> fallback a browser
// can show. Nothing here mutates a document.
#pragma once
#include <functional>
#include "node.h"
#include <QImage>
#include <QList>
#include <QPainterPath>
#include <QStringList>
#include <QTransform>

namespace Effects {
QStringList types();                       // every effect type, menu order
QString label(const QString &type);        // "Drop Shadow"
Effect make(const QString &type);          // an effect with its default parameters
// The parameters an effect type takes, in panel order: {key, label, min, max, suffix}.
struct ParamSpec { QString key, label; qreal min, max; QString suffix; };
QList<ParamSpec> paramSpecs(const QString &type);
bool hasColor(const QString &type);        // shadows and glows carry a colour

bool isPath(const QString &type);          // offset, round-corners
// Envelope distort: a Coons-patch mesh in
// the object's local space, kept in the effect's params; the outline's
// box maps onto the mesh.
MeshGradient envelopeMesh(const Effect &e);
void setEnvelopeMesh(Effect &e, const MeshGradient &m);
bool isRaster(const QString &type);        // blur, shadows, glows, feather, recolor
bool isCopies(const QString &type);        // transform
bool anyRaster(const QList<Effect> &effects);
// The effect as the effect code may use it (a file can carry anything): a
// value that is not finite goes back to the type's default, or is dropped
// when the type has no such parameter. A blur's radius is never negative
// and never wider than an imported SVG filter's can be; dot size, distortion,
// ridges and detail stay within the top of the panel's range and zero.
// Everything else passes through as stored.
Effect bounded(const Effect &e);
// Grain, halftone, mezzotint and glass lay a pattern over the layer's pixels.
// Whoever cuts the layer says where the artwork's own origin is: layer pixel
// (x, y) takes the pattern at (x, y) + patternOrigin(), in whole pixels, so
// the pattern stays on the artwork when the view or the cut moves. Kept in
// the effect's "origin-x"/"origin-y" for that one paint; zero when unset.
bool hasPattern(const QString &type);
void setPatternOrigin(Effect &e, const QPointF &origin);
QPoint patternOrigin(const Effect &e);

// Every cubic of `path` cut into pieces and its control points sent
// through `map` (the warp and envelope machinery; brushes bend with it).
QPainterPath mapPath(const QPainterPath &path, const std::function<QPointF(const QPointF &)> &map);
// Path effects, applied in order (disabled ones skipped).
QPainterPath applyPath(const QPainterPath &path, const Effect &e);
QPainterPath pathWithEffects(const QPainterPath &path, const QList<Effect> &effects);

// Transform copies: identity first, then every copy, about the centre of
// `localBounds`. Only the first enabled transform effect counts.
QList<QTransform> copyTransforms(const QList<Effect> &effects, const QRectF &localBounds);

// How far raster effects reach beyond the painted geometry, in local units.
qreal padding(const QList<Effect> &effects);
// How far raster effects read beyond what is painted: padding() plus the
// inward effects (inner shadow/glow, feather), which paint nothing outside
// the shape but sample its silhouette that far away. A layer cut to a tile
// needs this much surrounding artwork, or the cut reads as a shape edge.
qreal reach(const QList<Effect> &effects);
// The painted bounds grown by that reach and by every transform copy.
QRectF grownBounds(const QRectF &painted, const QList<Effect> &effects);

// Raster effects on premultiplied ARGB32 or float layers; other formats are
// converted to premultiplied float before processing. `scale` is device pixels
// per local unit (the effective resolution the panel reports).
// `blur` is the Gaussian the effect uses (sigma in pixels, in place);
// empty = gaussianBlur below. The Skia painter supplies its own.
using BlurFn = std::function<void(QImage &, qreal)>;
void applyRaster(QImage &layer, const Effect &e, qreal scale, const BlurFn &blur = {});
void gaussianBlur(QImage &img, qreal sigmaPx);   // ARGB32 or float, in place: three box passes

// The <filter> primitives plain SVG can carry for these effects (blur,
// drop shadow, outer glow); empty when nothing maps. Ids/indent are the
// caller's business.
QString svgFilterPrimitives(const QList<Effect> &effects);
}
