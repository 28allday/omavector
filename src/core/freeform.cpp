#include "freeform.h"
#include <QCryptographicHash>
#include <QDataStream>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>
#include <cmath>
#include <vector>

namespace {
struct SamplePoint {
    double x, y, strength;
    std::array<float, 4> color;
};
std::vector<SamplePoint> prepare(const FreeformGradient &g) {
    std::vector<SamplePoint> result;
    result.reserve(g.points.size());
    for (const auto &p : g.points) {
        const float a = p.color.alphaF();
        const double r2 = p.spread * p.spread;
        result.push_back(
            {p.pos.x(), p.pos.y(), r2 * r2, {p.color.redF() * a, p.color.greenF() * a, p.color.blueF() * a, a}});
    }
    return result;
}
std::array<float, 4> evaluate(const std::vector<SamplePoint> &points, const QList<FreeformGradient::Line> &lines,
                              QPointF at) {
    std::array<double, 4> sum{};
    double weights = 0;
    std::array<bool, FreeformGradient::MaxPoints> connected{};
    auto contribute = [&](const SamplePoint &p) {
        const double x = at.x() - p.x, y = at.y() - p.y;
        const double d = std::max(x * x + y * y, 1e-8), w = p.strength / (d * d);
        weights += w;
        for (int c = 0; c < 4; ++c)
            sum[c] += w * p.color[c];
    };
    for (const auto &line : lines) {
        connected[line.a] = connected[line.b] = true;
        const auto &a = points[line.a], &b = points[line.b];
        const double dx = b.x - a.x, dy = b.y - a.y, dd = dx * dx + dy * dy;
        const double t = dd > 1e-16 ? std::clamp(((at.x() - a.x) * dx + (at.y() - a.y) * dy) / dd, 0., 1.) : .5;
        SamplePoint p{a.x + t * dx, a.y + t * dy, a.strength + (b.strength - a.strength) * t, {}};
        for (int c = 0; c < 4; ++c)
            p.color[c] = a.color[c] + (b.color[c] - a.color[c]) * t;
        contribute(p);
    }
    for (size_t i = 0; i < points.size(); ++i)
        if (!connected[i])
            contribute(points[i]);
    if (!(weights > 0) || !std::isfinite(weights))
        return {};
    return {float(sum[0] / weights), float(sum[1] / weights), float(sum[2] / weights), float(sum[3] / weights)};
}
} // namespace
bool FreeformGradient::isValid() const {
    if (points.isEmpty() || points.size() > MaxPoints || lines.size() > MaxLines)
        return false;
    for (const Point &p : points)
        if (!p.color.isValid() || !std::isfinite(p.pos.x()) || !std::isfinite(p.pos.y()) || std::abs(p.pos.x()) > 1e6 ||
            std::abs(p.pos.y()) > 1e6 || !std::isfinite(p.spread) || p.spread < .05 || p.spread > 4)
            return false;
    for (int i = 0; i < lines.size(); ++i) {
        const auto l = lines[i];
        if (l.a < 0 || l.b < 0 || l.a >= points.size() || l.b >= points.size() || l.a == l.b)
            return false;
        for (int j = 0; j < i; ++j)
            if ((lines[j].a == l.a && lines[j].b == l.b) || (lines[j].a == l.b && lines[j].b == l.a))
                return false;
    }
    return true;
}
std::array<float, 4> FreeformGradient::sample(QPointF p) const {
    return isValid() ? evaluate(prepare(*this), lines, p) : std::array<float, 4>{};
}
QColor FreeformGradient::colorAt(QPointF p) const {
    const auto c = sample(p);
    if (c[3] <= 0)
        return Qt::transparent;
    return QColor::fromRgbF(c[0] / c[3], c[1] / c[3], c[2] / c[3], std::clamp(c[3], 0.f, 1.f));
}
void FreeformGradient::render(QImage &image, const QTransform &toImage) const {
    if (!isValid() || image.isNull())
        return;
    bool ok = false;
    const QTransform inv = toImage.inverted(&ok);
    if (!ok)
        return;
    const auto data = prepare(*this);
    const bool floating = image.format() == QImage::Format_RGBA32FPx4_Premultiplied;
    if (!floating && image.format() != QImage::Format_ARGB32_Premultiplied)
        return;
    for (int y = 0; y < image.height(); ++y) {
        float *fp = reinterpret_cast<float *>(image.scanLine(y));
        QRgb *ip = reinterpret_cast<QRgb *>(image.scanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            const auto c = evaluate(data, lines, inv.map(QPointF(x + .5, y + .5)));
            if (floating)
                for (int i = 0; i < 4; ++i)
                    fp[x * 4 + i] = c[i];
            else
                ip[x] = qRgba(qRound(std::clamp(c[0], 0.f, 1.f) * 255), qRound(std::clamp(c[1], 0.f, 1.f) * 255),
                              qRound(std::clamp(c[2], 0.f, 1.f) * 255), qRound(std::clamp(c[3], 0.f, 1.f) * 255));
        }
    }
}
QString FreeformGradient::toJson() const {
    QJsonArray array;
    for (const Point &p : points)
        array.append(
            QJsonObject{{"x", p.pos.x()},
                        {"y", p.pos.y()},
                        {"spread", p.spread},
                        {"color", p.color.name(QColor::HexArgb)},
                        {"rgba", QJsonArray{p.color.redF(), p.color.greenF(), p.color.blueF(), p.color.alphaF()}}});
    QJsonArray connections;
    for (const auto &l : lines)
        connections.append(QJsonArray{l.a, l.b});
    return QString::fromUtf8(
        QJsonDocument(QJsonObject{{"version", lines.isEmpty() ? 1 : 2}, {"points", array}, {"lines", connections}})
            .toJson(QJsonDocument::Compact));
}
FreeformGradient FreeformGradient::fromJson(const QString &json) {
    FreeformGradient g;
    if (json.size() > 32768)
        return g;
    const QJsonObject root = QJsonDocument::fromJson(json.toUtf8()).object();
    if ((root.value("version").toInt() != 1 && root.value("version").toInt() != 2) || !root.value("points").isArray())
        return g;
    const QJsonArray array = root.value("points").toArray();
    if (array.size() > MaxPoints)
        return g;
    for (const auto &value : array) {
        const QJsonObject p = value.toObject();
        if (!p.value("x").isDouble() || !p.value("y").isDouble() || !p.value("spread").isDouble() ||
            !p.value("color").isString())
            return {};
        QColor color(p.value("color").toString());
        if (p.contains("rgba")) {
            const QJsonArray rgba = p.value("rgba").toArray();
            if (rgba.size() != 4)
                return {};
            for (const auto &c : rgba)
                if (!c.isDouble() || !std::isfinite(c.toDouble()) || c.toDouble() < 0 || c.toDouble() > 1)
                    return {};
            color = QColor::fromRgbF(rgba[0].toDouble(), rgba[1].toDouble(), rgba[2].toDouble(), rgba[3].toDouble());
        }
        g.points << Point{{p.value("x").toDouble(), p.value("y").toDouble()}, color, p.value("spread").toDouble()};
    }
    if (root.contains("lines")) {
        if (!root.value("lines").isArray())
            return {};
        const auto lines = root.value("lines").toArray();
        if (lines.size() > MaxLines)
            return {};
        for (const auto &value : lines) {
            const auto l = value.toArray();
            if (l.size() != 2)
                return {};
            for (const auto &v : l)
                if (!v.isDouble() || v.toDouble() != v.toInt(-1) || v.toInt(-1) < 0)
                    return {};
            g.lines << Line{l[0].toInt(), l[1].toInt()};
        }
    }
    return g.isValid() ? g : FreeformGradient{};
}
QString FreeformGradient::fingerprint() const {
    QByteArray data;
    QDataStream out(&data, QIODevice::WriteOnly);
    for (const Point &p : points)
        out << p.pos << p.color << p.spread;
    for (const Line &l : lines)
        out << l.a << l.b;
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}
