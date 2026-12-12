// Layered raster files: OpenRaster (.ora) and Photoshop (.psd), both ways.
// Reading turns each layer into a placed image, keeping names, opacity,
// visibility, blend modes and groups. Writing takes one rendered image per
// layer plus the merged picture.
#pragma once
#include <QByteArray>
#include <QImage>
#include <QList>
#include <QPoint>
#include <QString>

namespace RasterLayers {
struct LayerImage {
    QString name;
    QImage image;            // ARGB32, sRGB
    QPoint offset;           // of the image within the canvas
    qreal opacity = 1;
    bool visible = true;
    QString blend;           // CSS mix-blend-mode keyword, empty = normal
};

bool looksLikeOra(const QByteArray &head);
bool looksLikePsd(const QByteArray &head);

// Layers → editable SVG (one image per layer, groups for folders), in points.
// A non-empty `layer` gathers them into one document layer of that name, as
// opening the file does; placing leaves them loose.
QString oraToSvg(const QByteArray &ora, QString *error = nullptr, const QString &title = {}, const QString &layer = {});
QString psdToSvg(const QByteArray &psd, QString *error = nullptr, const QString &title = {}, const QString &layer = {});
// One picture as a document: an artboard of its pixel size (1 px per unit,
// as Place Image sizes it) holding the embedded image on a layer named
// after the file. `kind` is the format name the caller detected.
QString pictureToSvg(const QByteArray &bytes, const QString &kind, QString *error = nullptr, const QString &name = {});

// Layers (bottom first) and the merged picture, all `canvas` sized, at `dpi`.
QByteArray writeOra(const QList<LayerImage> &layers, const QImage &merged, const QSize &canvas, qreal dpi, QString *error = nullptr);
QByteArray writePsd(const QList<LayerImage> &layers, const QImage &merged, const QSize &canvas, qreal dpi, QString *error = nullptr);
}
