#pragma once
#include <QByteArray>
#include <QImage>
#include <QRectF>
#include <QTransform>

class Node;
namespace SvgFilters {
// SourceGraphic is supplied by the normal scene renderer, in encoded sRGB.
// Geometry and primitive units remain in the filtered object's local space.
struct Request {
    QByteArray xml;
    QRectF bounds, region;
    QSizeF viewport;
    bool gpu = true;
    bool active() const { return !xml.isEmpty(); }
};
Request forNode(const Node *);
QImage apply(const QImage &, const Request &, const QTransform &localToPixels);
}
#ifdef HAVE_SKIA
#include "include/core/SkImageFilter.h"
class SkCanvas;
class SkImage;
namespace SvgFilters {
// `layer` is the matrix the graph will be drawn with; feTile uses it to
// repeat its cell at the exact (possibly fractional) layer-pixel period.
sk_sp<SkImageFilter> compile(const Request &, const QTransform &layer = QTransform());
void draw(SkCanvas *, sk_sp<SkImage>, const Request &, const QTransform &localToPixels);
}
#endif
