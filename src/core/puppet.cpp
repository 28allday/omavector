#include "puppet.h"
#include <QCache>
#include <QCryptographicHash>
#include <QDataStream>
#include <QIODevice>
#include <QLineF>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>

namespace {
qreal dot(QPointF a, QPointF b) {
    return a.x() * b.x() + a.y() * b.y();
}
qreal cross(QPointF a, QPointF b) {
    return a.x() * b.y() - a.y() * b.x();
}
bool identity(const PuppetWarp::Stage &pins) {
    for (const auto &p : pins)
        if (p.rest != p.pos || p.rotation != 0)
            return false;
    return true;
}
// Schaefer, McPhail & Warren (2006), rigid MLS, section 2.3:
// https://people.engr.tamu.edu/schaefer/research/mls.pdf
// Weighted 2D rotation from covariance; no shear or local uniform scale.
QPointF mapStage(const PuppetWarp::Stage &pins, QPointF v, bool reverse = false) {
    if (pins.isEmpty() || identity(pins))
        return v;
    std::array<qreal, PuppetWarp::MaxPins> weights{};
    QPointF centreP, centreQ;
    qreal total = 0;
    for (int i = 0; i < pins.size(); ++i) {
        const QPointF p = reverse ? pins[i].pos : pins[i].rest, q = reverse ? pins[i].rest : pins[i].pos;
        const QPointF d = v - p;
        const qreal distance = dot(d, d);
        if (distance < 1e-16)
            return q;
        const qreal w = 1 / std::max(distance, 1e-16);
        weights[i] = w;
        total += w;
        centreP += p * w;
        centreQ += q * w;
    }
    if (!(total > 0))
        return v;
    centreP /= total;
    centreQ /= total;
    qreal a = 0, b = 0, angle = 0;
    for (int i = 0; i < pins.size(); ++i) {
        const QPointF p = (reverse ? pins[i].pos : pins[i].rest) - centreP,
                      q = (reverse ? pins[i].rest : pins[i].pos) - centreQ;
        a += weights[i] * dot(p, q);
        b += weights[i] * cross(p, q);
        angle += weights[i] * pins[i].rotation / total * (reverse ? -1 : 1) * 3.14159265358979323846 / 180;
    }
    const qreal norm = std::hypot(a, b);
    const QPointF d = v - centreP;
    const QPointF rotated = norm < 1e-20 ? d : QPointF((a * d.x() - b * d.y()) / norm, (b * d.x() + a * d.y()) / norm);
    return centreQ + QPointF(std::cos(angle) * rotated.x() - std::sin(angle) * rotated.y(),
                             std::sin(angle) * rotated.x() + std::cos(angle) * rotated.y());
}
QPointF bezier(const std::array<QPointF, 4> &p, qreal t) {
    const qreal u = 1 - t;
    return p[0] * (u * u * u) + p[1] * (3 * u * u * t) + p[2] * (3 * u * t * t) + p[3] * (t * t * t);
}
} // namespace

bool PuppetWarp::finitePoint(const QPointF &p) {
    return std::isfinite(p.x()) && std::isfinite(p.y()) && std::abs(p.x()) <= 1e7 && std::abs(p.y()) <= 1e7;
}
bool PuppetWarp::isValid() const {
    if (!valid || pins.size() > MaxPins || stages.size() > MaxStages)
        return false;
    auto check = [](const Stage &s) {
        if (s.size() > MaxPins)
            return false;
        for (const Pin &p : s)
            if (!finitePoint(p.rest) || !finitePoint(p.pos) || !finitePoint(p.home) || !std::isfinite(p.rotation) ||
                std::abs(p.rotation) > 180 || !std::isfinite(p.depth) || std::abs(p.depth) > 1000)
                return false;
        return true;
    };
    if (!check(pins))
        return false;
    for (const Stage &s : stages)
        if (!check(s))
            return false;
    return true;
}
bool PuppetWarp::isIdentity() const {
    if (!identity(pins))
        return false;
    for (const Stage &s : stages)
        if (!identity(s))
            return false;
    return true;
}
QPointF PuppetWarp::map(const QPointF &point) const {
    if (!isValid())
        return point;
    QPointF p = point;
    for (const Stage &s : stages)
        p = mapStage(s, p);
    p = mapStage(pins, p);
    return std::isfinite(p.x()) && std::isfinite(p.y()) ? p : point;
}
QPointF PuppetWarp::inverse(const QPointF &point, bool *ok) const {
    *ok = false;
    if (!isValid() || !finitePoint(point))
        return point;
    QPointF p = mapStage(pins, point, true);
    for (auto it = stages.crbegin(); it != stages.crend(); ++it)
        p = mapStage(*it, p, true);
    // Inverting swapped MLS pins is only an initial guess. Refine against
    // the actual composed field so adding a pin at a fold cannot jump it.
    for (int i = 0; i < 24; ++i) {
        const QPointF value = map(p), error = point - value;
        if (std::hypot(error.x(), error.y()) < 1e-5) {
            *ok = finitePoint(p);
            return p;
        }
        const qreal h = std::max<qreal>(1e-4, std::max(std::abs(p.x()), std::abs(p.y())) * 1e-7);
        const QPointF dx = (map(p + QPointF(h, 0)) - map(p - QPointF(h, 0))) / (2 * h),
                      dy = (map(p + QPointF(0, h)) - map(p - QPointF(0, h))) / (2 * h);
        const qreal det = cross(dx, dy);
        if (std::abs(det) < 1e-12)
            break;
        const QPointF step(cross(error, dy) / det, cross(dx, error) / det);
        qreal damping = 1;
        bool improved = false;
        for (int j = 0; j < 10; ++j) {
            const QPointF candidate = p + step * damping;
            if (finitePoint(candidate) && QLineF(map(candidate), point).length() < QLineF(value, point).length()) {
                p = candidate;
                improved = true;
                break;
            }
            damping *= .5;
        }
        if (!improved)
            break;
    }
    return p;
}
qreal PuppetWarp::depthAt(const QPointF &point) const {
    if (!isValid())
        return 0;
    QPointF at = point;
    for (const auto &s : stages)
        at = mapStage(s, at);
    qreal sum = 0, total = 0;
    for (const auto &p : pins) {
        const auto d = at - p.rest;
        const qreal w = 1 / std::max<qreal>(dot(d, d), 1e-8);
        sum += w * p.depth;
        total += w;
    }
    return total > 0 ? sum / total : 0;
}
bool PuppetWarp::freeze() {
    if (identity(pins))
        return true;
    if (stages.size() >= MaxStages)
        return false;
    stages << pins;
    for (Pin &p : pins) {
        p.rest = p.pos;
        p.rotation = 0;
    }
    return true;
}
bool PuppetWarp::addPin(const QPointF &position) {
    if (!isValid() || !finitePoint(position) || pins.size() >= MaxPins)
        return false;
    for (const Pin &p : pins)
        if (QLineF(p.pos, position).length() < 1e-5)
            return false;
    bool ok = false;
    const QPointF home = inverse(position, &ok);
    if (!ok || !freeze())
        return false;
    pins << Pin{position, position, home};
    return true;
}
bool PuppetWarp::removePin(int index) {
    if (!isValid() || index < 0 || index >= pins.size() || !freeze())
        return false;
    pins.removeAt(index);
    return true;
}
void PuppetWarp::reset() {
    stages.clear();
    for (Pin &p : pins) {
        p.rest = p.pos = p.home;
        p.rotation = p.depth = 0;
    }
}

QMap<QString, qreal> PuppetWarp::parameters() const {
    QMap<QString, qreal> out{{"version", 2}, {"stages", qreal(stages.size())}, {"pins", qreal(pins.size())}};
    auto put = [&](const QString &key, QPointF p) {
        out[key + "x"] = p.x();
        out[key + "y"] = p.y();
    };
    auto stage = [&](const QString &prefix, const Stage &s, bool home) {
        out[prefix + "count"] = s.size();
        for (int i = 0; i < s.size(); ++i) {
            const QString k = prefix + QString::number(i);
            put(k + "p", s[i].rest);
            put(k + "q", s[i].pos);
            out[k + "rotation"] = s[i].rotation;
            out[k + "depth"] = s[i].depth;
            if (home)
                put(k + "h", s[i].home);
        }
    };
    for (int i = 0; i < stages.size(); ++i)
        stage(QStringLiteral("s%1-").arg(i), stages[i], false);
    stage("a", pins, true);
    return out;
}
PuppetWarp PuppetWarp::fromParameters(const QMap<QString, qreal> &params) {
    PuppetWarp invalid;
    invalid.valid = false;
    if (params.size() > 4600 || (params.value("version") != 1 && params.value("version") != 2))
        return invalid;
    auto count = [&](const QString &key, int limit) {
        const qreal n = params.value(key, -1);
        return std::isfinite(n) && n >= 0 && n <= limit && std::floor(n) == n ? int(n) : -1;
    };
    const int stagesCount = count("stages", MaxStages), pinsCount = count("pins", MaxPins);
    if (stagesCount < 0 || pinsCount < 0)
        return invalid;
    bool ok = true;
    PuppetWarp result;
    auto point = [&](const QString &key) {
        if (!params.contains(key + "x") || !params.contains(key + "y"))
            ok = false;
        const QPointF p(params.value(key + "x"), params.value(key + "y"));
        if (!finitePoint(p))
            ok = false;
        return p;
    };
    auto stage = [&](const QString &prefix, bool home) {
        Stage s;
        const int n = count(prefix + "count", MaxPins);
        if (n < 0)
            ok = false;
        for (int i = 0; i < n; ++i) {
            const QString k = prefix + QString::number(i);
            const QPointF p = point(k + "p"), q = point(k + "q");
            s << Pin{p, q, home ? point(k + "h") : p, params.value(k + "rotation"), params.value(k + "depth")};
        }
        return s;
    };
    for (int i = 0; i < stagesCount; ++i)
        result.stages << stage(QStringLiteral("s%1-").arg(i), false);
    result.pins = stage("a", true);
    return ok && result.pins.size() == pinsCount && result.isValid() ? result : invalid;
}

QPainterPath PuppetWarp::mapPath(const QPainterPath &path) const {
    if (!isValid() || isIdentity() || path.isEmpty())
        return path;
    QByteArray bytes;
    QDataStream stream(&bytes, QIODevice::WriteOnly);
    stream << path << parameters();
    const QByteArray key = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
    thread_local QCache<QByteArray, QPainterPath> cache(16 * 1024);
    if (const auto *saved = cache.object(key))
        return *saved;
    QPainterPath out;
    out.setFillRule(path.fillRule());
    QPointF current, start;
    const qreal tolerance = std::max<qreal>(
        .015, std::min<qreal>(.2, std::max(path.boundingRect().width(), path.boundingRect().height()) * 1e-4));
    int pieces = 0;
    std::function<void(const std::array<QPointF, 4> &, int)> curve;
    curve = [&](const std::array<QPointF, 4> &p, int depth) {
        const std::array<QPointF, 4> q{map(p[0]), map(p[1]), map(p[2]), map(p[3])};
        qreal error = 0;
        for (qreal t : {.25, .5, .75})
            error = std::max(error, QLineF(map(bezier(p, t)), bezier(q, t)).length());
        if (depth >= 10 || (depth >= 2 && error <= tolerance) || pieces >= 32768) {
            out.cubicTo(q[1], q[2], q[3]);
            ++pieces;
            return;
        }
        const QPointF a = (p[0] + p[1]) / 2, b = (p[1] + p[2]) / 2, c = (p[2] + p[3]) / 2, d = (a + b) / 2,
                      e = (b + c) / 2, f = (d + e) / 2;
        curve({p[0], a, d, f}, depth + 1);
        curve({f, e, c, p[3]}, depth + 1);
    };
    for (int i = 0; i < path.elementCount(); ++i) {
        const auto e = path.elementAt(i);
        const QPointF p(e.x, e.y);
        if (e.isMoveTo()) {
            current = start = p;
            out.moveTo(map(p));
        } else if (e.isLineTo()) {
            curve({current, current + (p - current) / 3, current + (p - current) * 2 / 3, p}, 0);
            current = p;
            if (p == start && (i + 1 == path.elementCount() || path.elementAt(i + 1).isMoveTo()))
                out.closeSubpath();
        } else if (e.type == QPainterPath::CurveToElement && i + 2 < path.elementCount()) {
            const QPointF c2(path.elementAt(i + 1).x, path.elementAt(i + 1).y),
                end(path.elementAt(i + 2).x, path.elementAt(i + 2).y);
            curve({current, p, c2, end}, 0);
            current = end;
            i += 2;
            if (end == start && (i + 1 == path.elementCount() || path.elementAt(i + 1).isMoveTo()))
                out.closeSubpath();
        }
    }
    cache.insert(key, new QPainterPath(out), std::max(1, out.elementCount() * 24 / 1024));
    return out;
}
