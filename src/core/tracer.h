// Image tracing: a raster becomes stacked or cut-out colour
// shapes. Colours are quantised, each colour's pixels are outlined along
// the pixel edges, loops are simplified, small ones dropped, and the
// rest fitted with smooth curves. Coordinates come back in the source
// image's pixel space. No dependency: this tracer is built in.
#pragma once
#include <QColor>
#include <QImage>
#include <QList>
#include <QPainterPath>
#include <QSize>

namespace Tracer {
struct Options {
    bool mono = false;        // two tones split at `threshold`, only the dark one traced
    int colors = 8;           // colour mode: palette size (2..32)
    int threshold = 128;      // mono: luminance below this is ink
    int maxSide = 512;        // the image is scaled to this before tracing (detail)
    qreal smoothing = 1.5;    // curve-fit tolerance in traced pixels; 0 keeps the corners
    qreal speckle = 4;        // loops smaller than this many pixels² are dropped
    bool stacked = true;      // each colour's shape also covers the colours above it (no gaps)
    bool ignoreWhite = false; // drop near-white background shapes
    bool centerline = false;  // extract thin stroke/line-art paths instead of filled areas
};
struct Shape {
    QColor color;
    QPainterPath path;        // source pixel coordinates, even-odd
    qreal area = 0;
};
struct Result {
    QList<Shape> shapes;      // background first
    QSize traced;             // the size the tracing ran at
    int colorsUsed = 0;
};
Result trace(const QImage &image, const Options &o);
}
