#include "solid3d.h"
#include "color/colorpipeline.h"
#include <QQuaternion>
#include <QtGui/private/qtriangulator_p.h>
#include <QtMath>
#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <stdexcept>

namespace {
constexpr int MaxTriangles = 65536;
using namespace Solid3D;
qreal distance(const QPointF &p, const QPointF &a, const QPointF &b, QPointF *near = nullptr) {
    const QPointF d = b - a;
    const qreal dd = QPointF::dotProduct(d, d);
    const QPointF q = a + d * (dd > 1e-12 ? std::clamp<qreal>(QPointF::dotProduct(p - a, d) / dd, 0, 1) : 0);
    if (near)
        *near = q;
    return QLineF(p, q).length();
}
void triangle(Mesh &m, Vertex a, Vertex b, Vertex c) {
    if (QVector3D::crossProduct(b.point - a.point, c.point - a.point).lengthSquared() < 1e-12)
        return;
    if (m.triangles.size() >= MaxTriangles)
        throw std::runtime_error("This shape exceeds the 65,536-triangle 3D budget. Simplify its outline first.");
    m.triangles.push_back({a, b, c});
}
QVector3D vec(QPointF p, qreal z) {
    return {float(p.x()), float(p.y()), float(z)};
}
} // namespace

bool Solid3D::Settings::valid() const {
    for (qreal n : {depth, revolve, rotateX, rotateY, rotateZ, roughness, metallic, lightAzimuth, lightElevation,
                    intensity, ambient})
        if (!std::isfinite(n))
            return false;
    return mode >= 0 && mode <= 2 && depth >= .1 && depth <= 10000 && revolve >= 1 && revolve <= 360 &&
           std::abs(rotateX) <= 180 && std::abs(rotateY) <= 180 && std::abs(rotateZ) <= 180 && roughness >= .05 &&
           roughness <= 1 && metallic >= 0 && metallic <= 1 && std::abs(lightAzimuth) <= 180 && lightElevation >= 0 &&
           lightElevation <= 90 && intensity >= 0 && intensity <= 4 && ambient >= 0 && ambient <= 1 && texture >= 0 &&
           texture <= 2;
}
QMap<QString, qreal> Solid3D::Settings::parameters() const {
    return {{"version", 1},
            {"mode", mode},
            {"depth", depth},
            {"revolve", revolve},
            {"rotateX", rotateX},
            {"rotateY", rotateY},
            {"rotateZ", rotateZ},
            {"roughness", roughness},
            {"metallic", metallic},
            {"lightAzimuth", lightAzimuth},
            {"lightElevation", lightElevation},
            {"intensity", intensity},
            {"ambient", ambient},
            {"texture", texture}};
}
Solid3D::Settings Solid3D::Settings::fromParameters(const QMap<QString, qreal> &p, bool *ok) {
    Settings s;
    bool valid = p.size() <= 32 && p.value("version") == 1;
    auto integer = [&](const QString &k, int fallback) {
        qreal v = p.value(k, fallback);
        if (!std::isfinite(v) || v != std::floor(v) || std::abs(v) > 100)
            valid = false;
        return valid ? int(v) : fallback;
    };
    s.mode = integer("mode", 0);
    s.texture = integer("texture", 0);
    s.depth = p.value("depth", s.depth);
    s.revolve = p.value("revolve", s.revolve);
    s.rotateX = p.value("rotateX", s.rotateX);
    s.rotateY = p.value("rotateY", s.rotateY);
    s.rotateZ = p.value("rotateZ", s.rotateZ);
    s.roughness = p.value("roughness", s.roughness);
    s.metallic = p.value("metallic", s.metallic);
    s.lightAzimuth = p.value("lightAzimuth", s.lightAzimuth);
    s.lightElevation = p.value("lightElevation", s.lightElevation);
    s.intensity = p.value("intensity", s.intensity);
    s.ambient = p.value("ambient", s.ambient);
    valid &= s.valid();
    if (ok)
        *ok = valid;
    return valid ? s : Settings();
}

Solid3D::Mesh Solid3D::makeMesh(const QPainterPath &path, const Settings &s) {
    Mesh mesh;
    try {
        if (!s.valid())
            throw std::runtime_error("Invalid 3D settings.");
        const QRectF bounds = path.boundingRect();
        if (path.isEmpty() || bounds.width() < .1 || bounds.height() < .1 || path.elementCount() > 8192)
            throw std::runtime_error("3D needs a filled vector outline with at most 8,192 path elements.");
        for (int i = 0; i < path.elementCount(); ++i) {
            const auto p = path.elementAt(i);
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || std::abs(p.x) > 1e7 || std::abs(p.y) > 1e7)
                throw std::runtime_error("Invalid 3D source geometry.");
        }
        mesh.origin = bounds.center();
        auto polygons = path.toSubpathPolygons(QTransform::fromScale(2, 2));
        QPainterPath flattened;
        flattened.setFillRule(path.fillRule());
        for (auto &polygon : polygons) {
            for (auto &point : polygon)
                point /= 2;
            if (polygon.size() > 1 && polygon.first() == polygon.last())
                polygon.removeLast();
            flattened.addPolygon(polygon);
            flattened.closeSubpath();
        }
        int segments = 0;
        for (const auto &p : polygons)
            segments += p.size();
        if (segments > 4096 || (s.mode == 2 && segments > 1024))
            throw std::runtime_error("Simplify this outline before making a 3D object.");
        const auto planar = qTriangulate(flattened, QTransform(), 1, true);
        auto index = [&](int i) {
            return planar.indices.type() == QVertexIndexVector::UnsignedInt
                       ? static_cast<const quint32 *>(planar.indices.data())[i]
                       : static_cast<const quint16 *>(planar.indices.data())[i];
        };
        auto point = [&](int i) {
            const auto k = index(i);
            if (k * 2 + 1 >= quint32(planar.vertices.size()))
                throw std::runtime_error("Invalid triangulation.");
            return QPointF(planar.vertices[k * 2], planar.vertices[k * 2 + 1]);
        };
        auto normalFor = [&](QPointF a, QPointF b) {
            QPointF d = b - a;
            QPointF n(d.y(), -d.x());
            const qreal len = std::hypot(n.x(), n.y());
            if (len > 1e-9)
                n /= len;
            const qreal epsilon = std::max<qreal>(.001, std::min(bounds.width(), bounds.height()) * 1e-5);
            if (flattened.contains((a + b) * .5 + n * epsilon))
                n = -n;
            return n;
        };
        auto smoothNormal = [&](QPointF previous, QPointF at, QPointF next, QPointF face) {
            const QPointF a = normalFor(previous, at), b = normalFor(at, next);
            if (QPointF::dotProduct(a, b) < .85)
                return face;
            const QPointF sum = a + b;
            const qreal length = std::hypot(sum.x(), sum.y());
            return length > 1e-8 ? sum / length : face;
        };
        if (s.mode == 0) {
            for (int i = 0; i + 2 < planar.indices.size(); i += 3) {
                Vertex a{vec(point(i) - mesh.origin, s.depth * .5), {0, 0, 1}},
                    b{vec(point(i + 1) - mesh.origin, s.depth * .5), {0, 0, 1}},
                    c{vec(point(i + 2) - mesh.origin, s.depth * .5), {0, 0, 1}};
                triangle(mesh, a, b, c);
                a.point.setZ(-s.depth * .5);
                b.point.setZ(-s.depth * .5);
                c.point.setZ(-s.depth * .5);
                a.normal = b.normal = c.normal = {0, 0, -1};
                triangle(mesh, a, c, b);
            }
            for (const auto &poly : polygons)
                for (int i = 0; i < poly.size(); ++i) {
                    const QPointF a = poly[i], b = poly[(i + 1) % poly.size()], normal = normalFor(a, b);
                    const QVector3D na = vec(smoothNormal(poly[(i + poly.size() - 1) % poly.size()], a, b, normal), 0),
                                    nb = vec(smoothNormal(a, b, poly[(i + 2) % poly.size()], normal), 0);
                    Vertex p{vec(a - mesh.origin, s.depth * .5), na}, q{vec(b - mesh.origin, s.depth * .5), nb},
                        r{vec(b - mesh.origin, -s.depth * .5), nb}, t{vec(a - mesh.origin, -s.depth * .5), na};
                    triangle(mesh, p, q, r);
                    triangle(mesh, p, r, t);
                }
        } else if (s.mode == 1) {
            const int steps = std::max(4, int(std::ceil(s.revolve / 4)));
            auto turn = [&](QPointF p, QPointF n, qreal a) {
                const qreal radius = p.x() - bounds.left();
                return Vertex{
                    {float(radius * std::cos(a)), float(p.y() - mesh.origin.y()), float(radius * std::sin(a))},
                    {float(n.x() * std::cos(a)), float(n.y()), float(n.x() * std::sin(a))}};
            };
            for (const auto &poly : polygons)
                for (int i = 0; i < poly.size(); ++i) {
                    const QPointF p = poly[i], q = poly[(i + 1) % poly.size()], n = normalFor(p, q);
                    const QPointF np = smoothNormal(poly[(i + poly.size() - 1) % poly.size()], p, q, n),
                                  nq = smoothNormal(p, q, poly[(i + 2) % poly.size()], n);
                    for (int k = 0; k < steps; ++k) {
                        const qreal a = qDegreesToRadians(s.revolve * k / steps),
                                    b = qDegreesToRadians(s.revolve * (k + 1) / steps);
                        auto v0 = turn(p, np, a), v1 = turn(q, nq, a), v2 = turn(q, nq, b), v3 = turn(p, np, b);
                        triangle(mesh, v0, v1, v2);
                        triangle(mesh, v0, v2, v3);
                    }
                }
            if (s.revolve < 360)
                for (qreal a : {qreal(0), qDegreesToRadians(s.revolve)})
                    for (int i = 0; i + 2 < planar.indices.size(); i += 3) {
                        auto p = turn(point(i), {}, a), q = turn(point(i + 1), {}, a), r = turn(point(i + 2), {}, a);
                        p.normal = q.normal = r.normal =
                            QVector3D(float(std::sin(a)), 0, float(-std::cos(a))) * (a == 0 ? 1.f : -1.f);
                        triangle(mesh, p, q, r);
                    }
        } else {
            const qreal radius = std::max<qreal>(.1, std::min(bounds.width(), bounds.height()) * .5);
            struct Boundary {
                QPointF a, b, normal;
                qreal weight;
            };
            std::vector<Boundary> boundary;
            qreal perimeter = 0;
            for (const auto &poly : polygons)
                for (int k = 0; k < poly.size(); ++k) {
                    const auto a = poly[k], b = poly[(k + 1) % poly.size()];
                    const qreal length = QLineF(a, b).length();
                    if (length > 1e-8) {
                        boundary.push_back({a, b, normalFor(a, b), length});
                        perimeter += length;
                    }
                }
            for (auto &edge : boundary)
                edge.weight *= 4 / perimeter;
            auto inflate = [&](QPointF pos, qreal sign) {
                QPointF outward;
                qreal best = 1e20;
                std::vector<std::pair<qreal, QPointF>> samples;
                samples.reserve(boundary.size());
                for (const auto &edge : boundary) {
                    QPointF q;
                    const qreal d = distance(pos, edge.a, edge.b, &q);
                    if (d < best) {
                        best = d;
                        outward = edge.normal;
                    }
                    samples.push_back({d, d > 1e-8 ? (pos - q) / d : -edge.normal});
                }
                // A smooth inverse-power distance rounds the medial ridges
                // instead of making four creased planes in a rectangle.
                if (best < 1e-5)
                    best = 0;
                qreal d = best;
                QPointF gradient = -outward;
                if (best > 1e-8) {
                    qreal sum = 0;
                    QPointF derivative;
                    for (size_t i = 0; i < samples.size(); ++i) {
                        const qreal ratio = best / samples[i].first, w = boundary[i].weight * std::pow(ratio, 8);
                        sum += w;
                        derivative += samples[i].second * (w * ratio);
                    }
                    d = best * std::pow(sum, -.125);
                    gradient = derivative * std::pow(sum, -1.125);
                }
                const qreal t = std::clamp<qreal>(d / radius, 0, 1), z = s.depth * .5 * std::sqrt(t * (2 - t));
                const qreal derivative =
                    s.depth * .5 * (1 - t) / (radius * std::sqrt(std::max<qreal>(t * (2 - t), 1e-5)));
                return Vertex{
                    vec(pos - mesh.origin, sign * z),
                    QVector3D(float(-gradient.x() * derivative), float(-gradient.y() * derivative), float(sign))
                        .normalized()};
            };
            // A common grid gives neighbouring triangles matching boundary
            // samples. Independent recursive subdivisions create cracks when
            // their shared edge receives different nonlinear heights.
            const qreal cell = std::max(bounds.width(), bounds.height()) / 32;
            const int nx = std::max(1, int(std::ceil(bounds.width() / cell))),
                      ny = std::max(1, int(std::ceil(bounds.height() / cell)));
            for (int y = 0; y < ny; ++y)
                for (int x = 0; x < nx; ++x) {
                    QPainterPath tile;
                    tile.addRect(QRectF(bounds.left() + bounds.width() * x / nx,
                                        bounds.top() + bounds.height() * y / ny, bounds.width() / nx,
                                        bounds.height() / ny));
                    const auto clipped = flattened.intersected(tile);
                    if (clipped.isEmpty())
                        continue;
                    const auto triangles = qTriangulate(clipped, QTransform(), 1, true);
                    auto pointAt = [&](int i) {
                        const auto k = triangles.indices.type() == QVertexIndexVector::UnsignedInt
                                           ? static_cast<const quint32 *>(triangles.indices.data())[i]
                                           : static_cast<const quint16 *>(triangles.indices.data())[i];
                        return QPointF(triangles.vertices[k * 2], triangles.vertices[k * 2 + 1]);
                    };
                    for (int i = 0; i + 2 < triangles.indices.size(); i += 3) {
                        const auto a = pointAt(i), b = pointAt(i + 1), c = pointAt(i + 2);
                        triangle(mesh, inflate(a, 1), inflate(b, 1), inflate(c, 1));
                        triangle(mesh, inflate(a, -1), inflate(c, -1), inflate(b, -1));
                    }
                }
        }
        if (mesh.triangles.empty())
            throw std::runtime_error("The source does not enclose a filled 3D surface.");
    } catch (const std::exception &e) {
        mesh.triangles.clear();
        mesh.error = QString::fromUtf8(e.what());
    }
    return mesh;
}

Solid3D::Rendered Solid3D::render(const QPainterPath &path, const QColor &color, const Settings &s, int longestSide, const QImage &mapArtIn) {
    Rendered out;
    Mesh mesh = makeMesh(path, s);
    if (!mesh.error.isEmpty()) {
        out.error = mesh.error;
        return out;
    }
    const QImage mapArt = mapArtIn.isNull() ? QImage() : mapArtIn.convertToFormat(QImage::Format_ARGB32);
    // Map art arrives display-encoded while the material is shaded in linear
    // light, so each texel is decoded (sRGB curve) before it is mixed in.
    float mapLinear[256];
    for (int i = 0; i < 256; ++i) {
        const float e = i / 255.f;
        mapLinear[i] = e <= 0.04045f ? e / 12.92f : std::pow((e + 0.055f) / 1.055f, 2.4f);
    }
    qreal matMinX = 1e20, matMaxX = -1e20, matMinY = 1e20, matMaxY = -1e20;
    out.triangles = int(mesh.triangles.size());
    const QQuaternion rotation = QQuaternion::fromEulerAngles(s.rotateX, s.rotateY, s.rotateZ);
    qreal left = 1e20, right = -1e20, top = 1e20, bottom = -1e20;
    for (auto &t : mesh.triangles)
        for (Vertex *v : {&t.a, &t.b, &t.c}) {
            v->materialPosition = v->point;
            matMinX = std::min<qreal>(matMinX, v->point.x());
            matMaxX = std::max<qreal>(matMaxX, v->point.x());
            matMinY = std::min<qreal>(matMinY, v->point.y());
            matMaxY = std::max<qreal>(matMaxY, v->point.y());
            v->point = rotation.rotatedVector(v->point);
            v->normal = rotation.rotatedVector(v->normal);
            left = std::min<qreal>(left, v->point.x());
            right = std::max<qreal>(right, v->point.x());
            top = std::min<qreal>(top, v->point.y());
            bottom = std::max<qreal>(bottom, v->point.y());
        }
    const qreal matW = std::max<qreal>(1e-4, matMaxX - matMinX);
    const qreal matH = std::max<qreal>(1e-4, matMaxY - matMinY);
    out.bounds = QRectF(QPointF(left, top) + mesh.origin, QPointF(right, bottom) + mesh.origin).adjusted(-1, -1, 1, 1);
    if (out.bounds.isEmpty() || !std::isfinite(out.bounds.width()) || !std::isfinite(out.bounds.height())) {
        out.error = QStringLiteral("Invalid projected 3D bounds.");
        return out;
    }
    const int side = std::clamp(longestSide, 64, 1024), sample = 2;
    const qreal scale = side / std::max(out.bounds.width(), out.bounds.height());
    const int w = std::max(1, int(std::ceil(out.bounds.width() * scale)) * sample),
              h = std::max(1, int(std::ceil(out.bounds.height() * scale)) * sample);
    QImage image(w, h, OmaColor::PaintFormat);
    if (image.isNull()) {
        out.error = QStringLiteral("Cannot allocate the 3D preview.");
        return out;
    }
    image.fill(Qt::transparent);
    std::vector<float> depth(size_t(w) * h, -std::numeric_limits<float>::infinity());
    const qreal az = qDegreesToRadians(s.lightAzimuth), el = qDegreesToRadians(s.lightElevation);
    const QVector3D light(float(std::sin(az) * std::cos(el)), float(-std::sin(el)), float(std::cos(az) * std::cos(el))),
        half = (light + QVector3D(0, 0, 1)).normalized();
    const qreal exponent = std::clamp<qreal>(2 / std::pow(s.roughness, 4) - 2, 2, 256), alpha = color.alphaF();
    auto screen = [&](const QVector3D &p) {
        return QPointF((p.x() + mesh.origin.x() - out.bounds.left()) * scale * sample,
                       (p.y() + mesh.origin.y() - out.bounds.top()) * scale * sample);
    };
    auto cross = [](const QPointF &a, const QPointF &b) { return a.x() * b.y() - a.y() * b.x(); };
    for (const Triangle &t : mesh.triangles) {
        const QPointF a = screen(t.a.point), b = screen(t.b.point), c = screen(t.c.point);
        const qreal area = cross(b - a, c - a);
        if (std::abs(area) < 1e-9)
            continue;
        const int x0 = std::clamp(int(std::floor(std::min({a.x(), b.x(), c.x()}))), 0, w - 1),
                  x1 = std::clamp(int(std::ceil(std::max({a.x(), b.x(), c.x()}))), 0, w - 1),
                  y0 = std::clamp(int(std::floor(std::min({a.y(), b.y(), c.y()}))), 0, h - 1),
                  y1 = std::clamp(int(std::ceil(std::max({a.y(), b.y(), c.y()}))), 0, h - 1);
        for (int y = y0; y <= y1; ++y) {
            float *row = reinterpret_cast<float *>(image.scanLine(y));
            for (int x = x0; x <= x1; ++x) {
                const QPointF p(x + .5, y + .5);
                const qreal u = cross(b - p, c - p) / area, v = cross(c - p, a - p) / area, z = 1 - u - v;
                if (u < -1e-7 || v < -1e-7 || z < -1e-7)
                    continue;
                const qreal front = t.a.point.z() * u + t.b.point.z() * v + t.c.point.z() * z;
                if (front <= depth[size_t(y) * w + x])
                    continue;
                depth[size_t(y) * w + x] = front;
                QVector3D n = (t.a.normal * float(u) + t.b.normal * float(v) + t.c.normal * float(z)).normalized();
                const qreal diffuse = std::max<qreal>(0, QVector3D::dotProduct(n, light)),
                            specular = std::pow(std::max<qreal>(0, QVector3D::dotProduct(n, half)), exponent) *
                                       (1 - s.roughness * .65) * s.intensity;
                const QVector3D pos =
                    t.a.materialPosition * float(u) + t.b.materialPosition * float(v) + t.c.materialPosition * float(z);
                qreal texture = 1;
                if (s.texture == 1)
                    texture = .93 + .07 * std::sin(pos.x() * 3.13 + std::sin(pos.y() * 5.71));
                if (s.texture == 2)
                    texture = .78 + .22 * (.5 + .5 * std::sin(pos.y() * .18));
                const qreal illumination = s.ambient + s.intensity * diffuse * (1 - s.metallic * .65);
                qreal channels[] = {color.redF(), color.greenF(), color.blueF()};
                if (!mapArt.isNull()) {
                    qreal mu = s.mode == 1
                        ? (std::atan2(pos.x(), pos.z()) / (2.0 * M_PI) + 0.5)
                        : ((pos.x() - matMinX) / matW);
                    qreal mv = (pos.y() - matMinY) / matH;
                    if (mu >= 0.0 && mu <= 1.0 && mv >= 0.0 && mv <= 1.0) {
                        const int mx = std::clamp(int(mu * (mapArt.width() - 1)), 0, mapArt.width() - 1);
                        const int my = std::clamp(int(mv * (mapArt.height() - 1)), 0, mapArt.height() - 1);
                        const QRgb mp = mapArt.pixel(mx, my);
                        const qreal ma = qAlpha(mp) / 255.0;
                        if (ma > 0.0) {
                            const qreal mr = mapLinear[qRed(mp)], mg = mapLinear[qGreen(mp)], mb = mapLinear[qBlue(mp)];
                            channels[0] = channels[0] * (1.0 - ma) + mr * ma;
                            channels[1] = channels[1] * (1.0 - ma) + mg * ma;
                            channels[2] = channels[2] * (1.0 - ma) + mb * ma;
                        }
                    }
                }
                for (int k = 0; k < 3; ++k)
                    row[x * 4 + k] =
                        float(std::clamp<qreal>(channels[k] * illumination * texture +
                                                    specular * (.04 * (1 - s.metallic) + channels[k] * s.metallic),
                                                0, 1) *
                              alpha);
                row[x * 4 + 3] = alpha;
            }
        }
    }
    out.image =
        image.scaled(std::max(1, w / sample), std::max(1, h / sample), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    return out;
}
