#pragma once
#include <QColor>
#include <QImage>
#include <QMap>
#include <QPainterPath>
#include <QVector3D>
#include <vector>

namespace Solid3D {
struct Settings {
    int mode = 0; // extrude, revolve, inflate
    qreal depth = 60, revolve = 360;
    qreal rotateX = -18, rotateY = -28, rotateZ = 0;
    qreal roughness = .6, metallic = 0;
    qreal lightAzimuth = -40, lightElevation = 55, intensity = 1, ambient = .25;
    int texture = 0; // plain, fine grain, bands
    QString mapSymbol; // optional Document::symbols id projected onto 3D surface UV
    qreal mapScale = 1.0;
    bool valid() const;
    QMap<QString, qreal> parameters() const;
    static Settings fromParameters(const QMap<QString, qreal> &p, bool *ok = nullptr);
};
struct Vertex {
    QVector3D point, normal, materialPosition{};
};
struct Triangle {
    Vertex a, b, c;
};
struct Mesh {
    std::vector<Triangle> triangles;
    QPointF origin;
    QString error;
};
struct Rendered {
    QImage image;
    QRectF bounds;
    int triangles = 0;
    QString error;
};
Mesh makeMesh(const QPainterPath &path, const Settings &settings);
// Opaque working-linear material, alpha from geometry coverage. Depth testing
// handles concave shapes and holes. Output is a premultiplied float image.
// mapArt is display-encoded (sRGB curve) and is decoded to linear when sampled.
Rendered render(const QPainterPath &path, const QColor &linearColor, const Settings &settings, int longestSide = 768, const QImage &mapArt = QImage());
} // namespace Solid3D
