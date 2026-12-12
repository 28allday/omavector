#include "pathdata.h"
#include "liveobjects.h"
#include "readbudget.h"
#include <QTransform>
#include <QJsonArray>
#include <QJsonDocument>
#include <QtMath>
#include <cmath>

// ── builders ────────────────────────────────────────────────────────────

PathData PathData::polygon(const QPointF &c, qreal r, int sides, qreal rotation) {
    PathData pd; SubPath sp; sp.closed = true;
    sides = std::max(3, sides);
    for (int i = 0; i < sides; ++i) {
        const qreal a = qDegreesToRadians(rotation - 90 + 360.0 * i / sides);
        sp.anchors.append(Anchor::at(QPointF(c.x() + std::cos(a) * r, c.y() + std::sin(a) * r)));
    }
    pd.subs.append(sp);
    return pd;
}

PathData PathData::star(const QPointF &c, qreal outer, qreal inner, int points, qreal rotation) {
    PathData pd; SubPath sp; sp.closed = true;
    points = std::max(3, points);
    for (int i = 0; i < points * 2; ++i) {
        const qreal a = qDegreesToRadians(rotation - 90 + 180.0 * i / points);
        const qreal r = (i % 2) ? inner : outer;
        sp.anchors.append(Anchor::at(QPointF(c.x() + std::cos(a) * r, c.y() + std::sin(a) * r)));
    }
    pd.subs.append(sp);
    return pd;
}

PathData PathData::spiral(const QPointF &c, qreal radius, int segments, qreal decay, qreal rotation) {
    PathData pd; SubPath sp;
    segments = std::clamp(segments, 1, 400);
    decay = std::clamp<qreal>(decay, 0.01, 0.999);
    const qreal kappa = 0.5522847498;
    const qreal shrink = std::log(decay) / (2 * M_PI);   // dr/dθ per radian, as a fraction of r
    for (int k = 0; k <= segments; ++k) {
        const qreal th = qDegreesToRadians(rotation + 90.0 * k);
        const qreal r = radius * std::pow(decay, k / 4.0);
        const QPointF p(c.x() + std::cos(th) * r, c.y() + std::sin(th) * r);
        // The true tangent of r(θ)(cos θ, sin θ), scaled like a quarter-circle handle.
        QPointF t(shrink * r * std::cos(th) - r * std::sin(th), shrink * r * std::sin(th) + r * std::cos(th));
        const qreal len = std::hypot(t.x(), t.y());
        if (len > 1e-9) t /= len;
        Anchor a = Anchor::at(p);
        a.type = Anchor::Smooth;
        if (k > 0) a.in = p - t * (kappa * r);
        if (k < segments) a.out = p + t * (kappa * r);
        sp.anchors.append(a);
    }
    pd.subs.append(sp);
    return pd;
}

PathData PathData::arrow(const QPointF &tail, const QPointF &tip, qreal headLength, qreal headWidth, qreal shaft) {
    PathData pd; SubPath sp; sp.closed = true;
    QPointF d = tip - tail;
    const qreal len = std::hypot(d.x(), d.y());
    if (len < 1e-9) return pd;
    d /= len;
    const QPointF n(-d.y(), d.x());
    const qreal hl = std::min(std::max<qreal>(headLength, 0.5), len * 0.9);
    const qreal hw = std::max<qreal>(headWidth, shaft) / 2, sw = std::max<qreal>(shaft, 0) / 2;
    const QPointF base = tip - d * hl;
    for (const QPointF &p : {tail + n * sw, base + n * sw, base + n * hw, tip, base - n * hw, base - n * sw, tail - n * sw}) sp.anchors.append(Anchor::at(p));
    pd.subs.append(sp);
    return pd;
}

PathData PathData::callout(const QRectF &box, const QPointF &tail, qreal radius) {
    const QRectF r = box.normalized();
    if (r.isEmpty()) return PathData();
    QPainterPath body;
    body.addRoundedRect(r, std::min({radius, r.width() / 2, r.height() / 2}), std::min({radius, r.width() / 2, r.height() / 2}));
    // The tail leaves from the edge that faces the point (the bottom when it is inside).
    QPointF a, b;
    const qreal inset = std::min(r.width(), r.height()) * 0.15, half = std::min(r.width(), r.height()) * 0.12;
    if (tail.y() > r.bottom() || (tail.y() >= r.top() && tail.x() >= r.left() && tail.x() <= r.right()) || tail.y() < r.top()) {
        const qreal y = tail.y() < r.top() ? r.top() : r.bottom();
        const qreal x = std::clamp(tail.x(), r.left() + inset + half, r.right() - inset - half);
        a = QPointF(x - half, y); b = QPointF(x + half, y);
    } else {
        const qreal x = tail.x() < r.left() ? r.left() : r.right();
        const qreal y = std::clamp(tail.y(), r.top() + inset + half, r.bottom() - inset - half);
        a = QPointF(x, y - half); b = QPointF(x, y + half);
    }
    QPainterPath tri;
    tri.moveTo(a); tri.lineTo(tail); tri.lineTo(b); tri.closeSubpath();
    body.setFillRule(Qt::WindingFill);
    return PathData::fromPainterPath(body.united(tri).simplified());
}

namespace {
void douglasPeucker(const QList<QPointF> &pts, int first, int last, qreal tol, QList<bool> &keep) {
    if (last <= first + 1) return;
    const QPointF a = pts[first], b = pts[last];
    const QPointF d = b - a;
    const qreal len = std::hypot(d.x(), d.y());
    qreal maxDist = -1; int idx = -1;
    for (int i = first + 1; i < last; ++i) {
        const QPointF p = pts[i];
        const qreal dist = len < 1e-9 ? std::hypot(p.x() - a.x(), p.y() - a.y()) : std::abs((p.x() - a.x()) * d.y() - (p.y() - a.y()) * d.x()) / len;
        if (dist > maxDist) { maxDist = dist; idx = i; }
    }
    if (maxDist > tol && idx > 0) {
        keep[idx] = true;
        douglasPeucker(pts, first, idx, tol, keep);
        douglasPeucker(pts, idx, last, tol, keep);
    }
}
}

PathData PathData::fromPolyline(const QList<QPointF> &in, bool closed, qreal tolerance, bool smooth) {
    PathData pd;
    // Drop repeats first.
    QList<QPointF> pts;
    for (const QPointF &p : in) if (pts.isEmpty() || QLineF(pts.last(), p).length() > 1e-6) pts.append(p);
    if (closed && pts.size() > 2 && QLineF(pts.first(), pts.last()).length() <= tolerance) pts.removeLast();
    if (pts.size() < 2) return pd;
    QList<bool> keep(pts.size(), false);
    keep.first() = keep.last() = true;
    douglasPeucker(pts, 0, pts.size() - 1, std::max<qreal>(tolerance, 0), keep);
    QList<QPointF> kept;
    for (int i = 0; i < pts.size(); ++i) if (keep[i]) kept.append(pts[i]);
    SubPath sp; sp.closed = closed && kept.size() >= 3;
    const int n = kept.size();
    for (int i = 0; i < n; ++i) {
        Anchor a = Anchor::at(kept[i]);
        if (smooth && n > 2) {
            // Catmull–Rom tangent → cubic handles; ends stay corners on open paths.
            const bool hasPrev = i > 0 || sp.closed, hasNext = i < n - 1 || sp.closed;
            if (hasPrev && hasNext) {
                const QPointF prev = kept[(i - 1 + n) % n], next = kept[(i + 1) % n];
                const QPointF t = (next - prev) / 6.0;
                a.in = a.p - t; a.out = a.p + t; a.type = Anchor::Smooth;
            }
        }
        sp.anchors.append(a);
    }
    pd.subs.append(sp);
    return pd;
}

namespace { thread_local bool fullPrecisionNumbers = false; }
ScopedFullPrecision::ScopedFullPrecision() : m_previous(fullPrecisionNumbers) { fullPrecisionNumbers = true; }
ScopedFullPrecision::~ScopedFullPrecision() { fullPrecisionNumbers = m_previous; }
QString formatNumber(qreal v, int precision) {
    if (fullPrecisionNumbers) return v == 0 ? QStringLiteral("0") : QString::number(v, 'g', 17);
    if (std::abs(v) < 1e-9) v = 0;
    QString s = QString::number(v, 'f', precision);
    if (s.contains(QLatin1Char('.'))) {
        while (s.endsWith(QLatin1Char('0'))) s.chop(1);
        if (s.endsWith(QLatin1Char('.'))) s.chop(1);
    }
    if (s == QLatin1String("-0")) s = QStringLiteral("0");
    return s;
}

bool PathData::isEmpty() const {
    for (const SubPath &s : subs) if (!s.anchors.isEmpty()) return false;
    return true;
}

int PathData::anchorCount() const {
    int n = 0;
    for (const SubPath &s : subs) n += s.anchors.size();
    return n;
}

QPainterPath PathData::toPainterPath(QList<bool> *closedContours, QStringList *contourNames) const {
    if (hasLiveCorners()) return LiveCorners::applyToPath(*this, closedContours, contourNames);
    QPainterPath pp;
    if (closedContours) closedContours->clear();
    if (contourNames) contourNames->clear();
    int lastMove = -1;
    for (const SubPath &s : subs) {
        if (s.anchors.isEmpty()) continue;
        pp.moveTo(s.anchors.first().p);
        if (closedContours || contourNames) {
            // Consecutive moves replace an empty contour in QPainterPath.
            const int move = pp.elementCount() - 1;
            if (closedContours) {
                if (move == lastMove) closedContours->last() = s.closed;
                else closedContours->append(s.closed);
            }
            if (contourNames) {
                if (move == lastMove) contourNames->last() = s.name;
                else contourNames->append(s.name);
            }
            lastMove = move;
        }
        const int n = s.anchors.size();
        const int segs = s.closed ? n : n - 1;
        for (int i = 0; i < segs; ++i) {
            const Anchor &a = s.anchors[i];
            const Anchor &b = s.anchors[(i + 1) % n];
            if (!a.hasOut() && !b.hasIn()) pp.lineTo(b.p);
            else pp.cubicTo(a.out, b.in, b.p);
        }
        if (s.closed) pp.closeSubpath();
    }
    return pp;
}

QString PathData::subpathNamesData() const {
    QJsonArray names; bool named = false;
    // toSvg() omits empty subpaths, so metadata follows the same order.
    for (const SubPath &sub : subs) if (!sub.anchors.isEmpty()) {
        names.append(sub.name); named |= !sub.name.isEmpty();
    }
    return named ? QString::fromUtf8(QJsonDocument(names).toJson(QJsonDocument::Compact)) : QString();
}

bool PathData::readSubpathNamesData(const QString &data) {
    const auto document = QJsonDocument::fromJson(data.toUtf8());
    if (!document.isArray()) return false;
    const auto names = document.array();
    int count = 0;
    for (const SubPath &sub : subs) count += !sub.anchors.isEmpty();
    if (names.size() != count) return false;
    for (const auto &name : names) if (!name.isString()) return false;
    int index = 0;
    for (SubPath &sub : subs) if (!sub.anchors.isEmpty()) sub.name = names[index++].toString();
    return true;
}

bool PathData::hasLiveCorners() const {
    for (const SubPath &s : subs)
        for (const Anchor &a : s.anchors)
            if (a.cornerRadius > 1e-6) return true;
    return false;
}

QString PathData::cornersData() const {
    QStringList parts;
    // Indices count the subpaths toSvg() writes: an empty one is not in the
    // file, so it must not shift the ones after it.
    int si = -1;
    for (const SubPath &s : subs) {
        if (s.anchors.isEmpty()) continue;
        ++si;
        for (int ai = 0; ai < s.anchors.size(); ++ai) {
            const Anchor &a = s.anchors[ai];
            if (a.cornerRadius <= 1e-6) continue;
            QString item = QStringLiteral("%1:%2:%3").arg(si).arg(ai).arg(formatNumber(a.cornerRadius));
            if (!a.cornerStyle.isEmpty() && a.cornerStyle != QLatin1String("round"))
                item += QLatin1Char(':') + a.cornerStyle;
            parts << item;
        }
    }
    return parts.join(QLatin1Char(' '));
}

bool PathData::readCornersData(const QString &data) {
    if (data.trimmed().isEmpty()) return false;
    bool any = false;
    QList<int> written;   // the subpaths that have anchors, as cornersData() numbers them
    for (int i = 0; i < subs.size(); ++i) if (!subs[i].anchors.isEmpty()) written.append(i);
    for (const QString &tok : data.split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
        const QStringList p = tok.split(QLatin1Char(':'));
        if (p.size() < 3) continue;
        bool okS = false, okA = false, okR = false;
        const int wi = p[0].toInt(&okS), ai = p[1].toInt(&okA);
        const qreal r = p[2].toDouble(&okR);
        if (!okS || !okA || !okR || !std::isfinite(r) || r <= 0 || wi < 0 || wi >= written.size()) continue;
        const int si = written[wi];
        if (ai < 0 || ai >= subs[si].anchors.size()) continue;
        subs[si].anchors[ai].cornerRadius = r;
        if (p.size() >= 4) {
            const QString st = p[3].trimmed();
            if (st == QLatin1String("inverted") || st == QLatin1String("chamfer") || st == QLatin1String("round"))
                subs[si].anchors[ai].cornerStyle = st == QLatin1String("round") ? QString() : st;
        }
        any = true;
    }
    return any;
}

PathData PathData::fromPainterPath(const QPainterPath &pp, const QList<bool> &closedContours) {
    PathData pd;
    SubPath cur;
    int contour = -1;
    auto closesAt = [&](const QPointF &point, int index) {
        const bool last = index + 1 == pp.elementCount() || pp.elementAt(index + 1).isMoveTo();
        return last && !cur.anchors.isEmpty() && (closedContours.isEmpty()
            ? QLineF(cur.anchors.first().p, point).length() < 1e-6 : closedContours.value(contour));
    };
    auto flush = [&] {
        if (!cur.anchors.isEmpty()) {
            // A closing point that repeats the first anchor is implied by `closed`.
            if (cur.closed && cur.anchors.size() > 1
                && QLineF(cur.anchors.first().p, cur.anchors.last().p).length() < 1e-6) {
                cur.anchors.first().in = cur.anchors.last().in;
                cur.anchors.removeLast();
            }
            pd.subs.append(cur);
        }
        cur = SubPath();
    };
    for (int i = 0; i < pp.elementCount(); ++i) {
        const QPainterPath::Element e = pp.elementAt(i);
        switch (e.type) {
        case QPainterPath::MoveToElement:
            flush(); ++contour;
            cur.anchors.append(Anchor::at(QPointF(e.x, e.y)));
            break;
        case QPainterPath::LineToElement: {
            const QPointF p(e.x, e.y);
            if (closesAt(p, i)) {
                cur.closed = true;
            } else {
                cur.anchors.append(Anchor::at(p));
            }
            break;
        }
        case QPainterPath::CurveToElement: {
            const QPainterPath::Element c2 = pp.elementAt(i + 1);
            const QPainterPath::Element end = pp.elementAt(i + 2);
            i += 2;
            if (cur.anchors.isEmpty()) cur.anchors.append(Anchor::at(QPointF(e.x, e.y)));
            cur.anchors.last().out = QPointF(e.x, e.y);
            Anchor b = Anchor::at(QPointF(end.x, end.y));
            b.in = QPointF(c2.x, c2.y);
            b.type = Anchor::Smooth;
            cur.anchors.append(b);
            // QPainterPath can close directly after a cubic without adding
            // a line element. Preserve the closing handle when flush removes
            // the duplicate endpoint. Known open contours retain both ends.
            if (closesAt(b.p, i)) cur.closed = true;
            break;
        }
        case QPainterPath::CurveToDataElement:
            break;
        }
    }
    flush();
    return pd;
}

// ── SVG d ───────────────────────────────────────────────────────────────

namespace {
struct DParser {
    const QString &s;
    int i = 0;
    bool ok = true;
    explicit DParser(const QString &d) : s(d) {}
    void skip() { while (i < s.size() && (s[i].isSpace() || s[i] == QLatin1Char(','))) ++i; }
    bool atEnd() { skip(); return i >= s.size(); }
    bool number(qreal &out) {
        skip();
        const int start = i;
        if (i < s.size() && (s[i] == QLatin1Char('-') || s[i] == QLatin1Char('+'))) ++i;
        bool digits = false;
        while (i < s.size() && s[i].isDigit()) { ++i; digits = true; }
        if (i < s.size() && s[i] == QLatin1Char('.')) { ++i; while (i < s.size() && s[i].isDigit()) { ++i; digits = true; } }
        if (!digits) { i = start; return false; }
        if (i < s.size() && (s[i] == QLatin1Char('e') || s[i] == QLatin1Char('E'))) {
            int j = i + 1;
            if (j < s.size() && (s[j] == QLatin1Char('-') || s[j] == QLatin1Char('+'))) ++j;
            if (j < s.size() && s[j].isDigit()) { i = j; while (i < s.size() && s[i].isDigit()) ++i; }
        }
        out = s.mid(start, i - start).toDouble();
        return true;
    }
    bool flag(bool &out) {
        skip();
        if (i < s.size() && (s[i] == QLatin1Char('0') || s[i] == QLatin1Char('1'))) { out = s[i] == QLatin1Char('1'); ++i; return true; }
        return false;
    }
};

void arcToCubics(SubPath &sp, QPointF from, qreal rx, qreal ry, qreal rot, bool large, bool sweep, QPointF to) {
    // SVG implementation notes F.6.5 — endpoint to centre parameterisation.
    if (from == to) return;
    rx = std::abs(rx); ry = std::abs(ry);
    if (rx < 1e-9 || ry < 1e-9) { sp.anchors.append(Anchor::at(to)); return; }
    const qreal phi = qDegreesToRadians(rot);
    const qreal cp = std::cos(phi), sn = std::sin(phi);
    const qreal dx = (from.x() - to.x()) / 2, dy = (from.y() - to.y()) / 2;
    const qreal x1 = cp * dx + sn * dy, y1 = -sn * dx + cp * dy;
    qreal lambda = (x1 * x1) / (rx * rx) + (y1 * y1) / (ry * ry);
    if (lambda > 1) { rx *= std::sqrt(lambda); ry *= std::sqrt(lambda); }
    const qreal rx2 = rx * rx, ry2 = ry * ry;
    qreal num = rx2 * ry2 - rx2 * y1 * y1 - ry2 * x1 * x1;
    if (num < 0) num = 0;
    qreal coef = std::sqrt(num / (rx2 * y1 * y1 + ry2 * x1 * x1));
    if (large == sweep) coef = -coef;
    const qreal cx1 = coef * rx * y1 / ry, cy1 = -coef * ry * x1 / rx;
    const qreal cx = cp * cx1 - sn * cy1 + (from.x() + to.x()) / 2;
    const qreal cy = sn * cx1 + cp * cy1 + (from.y() + to.y()) / 2;
    auto ang = [](qreal ux, qreal uy, qreal vx, qreal vy) {
        const qreal d = std::atan2(ux * vy - uy * vx, ux * vx + uy * vy);
        return d;
    };
    const qreal t1 = ang(1, 0, (x1 - cx1) / rx, (y1 - cy1) / ry);
    qreal dt = ang((x1 - cx1) / rx, (y1 - cy1) / ry, (-x1 - cx1) / rx, (-y1 - cy1) / ry);
    if (!sweep && dt > 0) dt -= 2 * M_PI;
    if (sweep && dt < 0) dt += 2 * M_PI;
    const int n = std::max(1, int(std::ceil(std::abs(dt) / (M_PI / 2) - 1e-9)));
    const qreal delta = dt / n;
    const qreal k = 4.0 / 3.0 * std::tan(delta / 4);
    qreal t = t1;
    auto pt = [&](qreal a) {
        const qreal x = rx * std::cos(a), y = ry * std::sin(a);
        return QPointF(cp * x - sn * y + cx, sn * x + cp * y + cy);
    };
    auto deriv = [&](qreal a) {
        const qreal x = -rx * std::sin(a), y = ry * std::cos(a);
        return QPointF(cp * x - sn * y, sn * x + cp * y);
    };
    for (int s = 0; s < n; ++s) {
        const qreal t2 = t + delta;
        const QPointF p0 = pt(t), p3 = pt(t2);
        const QPointF c1 = p0 + k * deriv(t), c2 = p3 - k * deriv(t2);
        sp.anchors.last().out = c1;
        sp.anchors.last().type = Anchor::Smooth;
        Anchor b = Anchor::at(s == n - 1 ? to : p3);
        b.in = c2; b.type = Anchor::Smooth;
        sp.anchors.append(b);
        t = t2;
    }
}
} // namespace

PathData PathData::parse(const QString &d, bool *okOut) {
    PathData pd;
    DParser p(d);
    QChar cmd;
    QPointF cur, start, lastCtrl;
    QChar lastCmd;
    SubPath sp;
    bool seededAfterZ = false;
    auto flush = [&] { if (!sp.anchors.isEmpty()) pd.subs.append(sp); sp = SubPath(); };
    auto lineTo = [&](QPointF to) { sp.anchors.append(Anchor::at(to)); cur = to; };
    auto cubicTo = [&](QPointF c1, QPointF c2, QPointF to) {
        if (sp.anchors.isEmpty()) sp.anchors.append(Anchor::at(cur));
        sp.anchors.last().out = c1;
        Anchor b = Anchor::at(to); b.in = c2; b.type = Anchor::Smooth;
        sp.anchors.append(b);
        cur = to; lastCtrl = c2;
    };
    while (!p.atEnd()) {
        ReadBudget::checkpoint();
        const QChar ch = p.s[p.i];
        if (ch.isLetter()) { cmd = ch; ++p.i; }
        else if (cmd.isNull()) { p.ok = false; break; }
        const bool rel = cmd.isLower();
        const QChar c = cmd.toUpper();
        qreal a = 0, b = 0, c1 = 0, c2 = 0, c3 = 0, c4 = 0;
        auto P = [&](qreal x, qreal y) { return rel ? cur + QPointF(x, y) : QPointF(x, y); };
        if (c == QLatin1Char('M')) {
            if (!p.number(a) || !p.number(b)) { p.ok = false; break; }
            // The anchor Z seeded for an implicit continuation is not a
            // subpath of its own when a moveto follows instead.
            if (seededAfterZ && sp.anchors.size() == 1) sp = SubPath();
            flush();
            cur = start = P(a, b);
            sp.anchors.append(Anchor::at(cur));
            cmd = rel ? QLatin1Char('l') : QLatin1Char('L');
        } else if (c == QLatin1Char('L')) {
            if (!p.number(a) || !p.number(b)) { p.ok = false; break; }
            lineTo(P(a, b));
        } else if (c == QLatin1Char('H')) {
            if (!p.number(a)) { p.ok = false; break; }
            lineTo(QPointF(rel ? cur.x() + a : a, cur.y()));
        } else if (c == QLatin1Char('V')) {
            if (!p.number(a)) { p.ok = false; break; }
            lineTo(QPointF(cur.x(), rel ? cur.y() + a : a));
        } else if (c == QLatin1Char('C')) {
            if (!p.number(a) || !p.number(b) || !p.number(c1) || !p.number(c2) || !p.number(c3) || !p.number(c4)) { p.ok = false; break; }
            cubicTo(P(a, b), P(c1, c2), P(c3, c4));
        } else if (c == QLatin1Char('S')) {
            if (!p.number(a) || !p.number(b) || !p.number(c1) || !p.number(c2)) { p.ok = false; break; }
            const QChar lc = lastCmd.toUpper();
            const QPointF refl = (lc == QLatin1Char('C') || lc == QLatin1Char('S')) ? cur * 2 - lastCtrl : cur;
            cubicTo(refl, P(a, b), P(c1, c2));
        } else if (c == QLatin1Char('Q')) {
            if (!p.number(a) || !p.number(b) || !p.number(c1) || !p.number(c2)) { p.ok = false; break; }
            const QPointF q = P(a, b), to = P(c1, c2);
            cubicTo(cur + 2.0 / 3.0 * (q - cur), to + 2.0 / 3.0 * (q - to), to);
            lastCtrl = q;
        } else if (c == QLatin1Char('T')) {
            if (!p.number(a) || !p.number(b)) { p.ok = false; break; }
            const QChar lc = lastCmd.toUpper();
            const QPointF q = (lc == QLatin1Char('Q') || lc == QLatin1Char('T')) ? cur * 2 - lastCtrl : cur;
            const QPointF to = P(a, b);
            cubicTo(cur + 2.0 / 3.0 * (q - cur), to + 2.0 / 3.0 * (q - to), to);
            lastCtrl = q;
        } else if (c == QLatin1Char('A')) {
            bool large = false, sweep = false;
            if (!p.number(a) || !p.number(b) || !p.number(c1) || !p.flag(large) || !p.flag(sweep) || !p.number(c3) || !p.number(c4)) { p.ok = false; break; }
            if (sp.anchors.isEmpty()) sp.anchors.append(Anchor::at(cur));
            const QPointF to = P(c3, c4);
            arcToCubics(sp, cur, a, b, c1, large, sweep, to);
            cur = to;
        } else if (c == QLatin1Char('Z')) {
            sp.closed = true;
            if (sp.anchors.size() > 1 && QLineF(sp.anchors.first().p, sp.anchors.last().p).length() < 1e-6) {
                sp.anchors.first().in = sp.anchors.last().in;
                if (sp.anchors.last().hasIn()) sp.anchors.first().type = Anchor::Smooth;
                sp.anchors.removeLast();
            }
            cur = start;
            flush();
            // A drawing command after Z without M starts at the subpath start.
            sp.anchors.append(Anchor::at(cur));
            seededAfterZ = true;
            lastCmd = cmd;
            continue;
        } else { p.ok = false; break; }
        seededAfterZ = false;
        lastCmd = cmd;
    }
    // A trailing lone moveto left by Z is not a subpath.
    if (sp.anchors.size() > 1 || (sp.anchors.size() == 1 && pd.subs.isEmpty())) flush();
    if (okOut) *okOut = p.ok;
    return pd;
}

QString PathData::toSvg(int prec) const {
    QString out;
    auto pt = [&](const QPointF &p) { return formatNumber(p.x(), prec) + QLatin1Char(' ') + formatNumber(p.y(), prec); };
    for (const SubPath &s : subs) {
        if (s.anchors.isEmpty()) continue;
        if (!out.isEmpty()) out += QLatin1Char(' ');
        out += QLatin1Char('M') + pt(s.anchors.first().p);
        const int n = s.anchors.size();
        const int segs = s.closed ? n : n - 1;
        for (int i = 0; i < segs; ++i) {
            const Anchor &a = s.anchors[i];
            const Anchor &b = s.anchors[(i + 1) % n];
            const bool straight = !a.hasOut() && !b.hasIn();
            if (straight && s.closed && i == n - 1) continue;   // Z draws the closing line
            if (straight) out += QLatin1String(" L") + pt(b.p);
            else out += QLatin1String(" C") + pt(a.out) + QLatin1Char(' ') + pt(b.in) + QLatin1Char(' ') + pt(b.p);
        }
        if (s.closed) out += QLatin1String(" Z");
    }
    return out;
}

void PathData::translate(const QPointF &d) {
    for (SubPath &s : subs) for (Anchor &a : s.anchors) { a.p += d; a.in += d; a.out += d; }
}

void PathData::transform(const QTransform &t) {
    // A live corner radius is a length in the path's own units.
    const qreal scale = std::sqrt(std::abs(t.m11() * t.m22() - t.m12() * t.m21()));
    const bool rescale = std::isfinite(scale) && scale > 1e-9 && std::abs(scale - 1.0) > 1e-12;
    for (SubPath &s : subs) for (Anchor &a : s.anchors) {
        a.p = t.map(a.p); a.in = t.map(a.in); a.out = t.map(a.out);
        if (rescale && a.cornerRadius > 0) a.cornerRadius *= scale;
    }
}

void PathData::reverse() {
    for (SubPath &s : subs) {
        std::reverse(s.anchors.begin(), s.anchors.end());
        for (Anchor &a : s.anchors) std::swap(a.in, a.out);
    }
}

bool PathData::segment(int sub, int idx, QPointF out[4]) const {
    if (sub < 0 || sub >= subs.size()) return false;
    const SubPath &s = subs[sub];
    const int n = s.anchors.size();
    if (idx < 0 || idx >= n) return false;
    if (!s.closed && idx == n - 1) return false;
    const Anchor &a = s.anchors[idx];
    const Anchor &b = s.anchors[(idx + 1) % n];
    out[0] = a.p; out[1] = a.out; out[2] = b.in; out[3] = b.p;
    return true;
}

QPointF PathData::cubicAt(const QPointF c[4], qreal t) {
    const qreal u = 1 - t;
    return u * u * u * c[0] + 3 * u * u * t * c[1] + 3 * u * t * t * c[2] + t * t * t * c[3];
}

void PathData::insertAnchor(int sub, int idx, qreal t) {
    QPointF c[4];
    if (!segment(sub, idx, c)) return;
    SubPath &s = subs[sub];
    const int n = s.anchors.size();
    const int j = (idx + 1) % n;
    // de Casteljau split
    const QPointF p01 = c[0] + t * (c[1] - c[0]), p12 = c[1] + t * (c[2] - c[1]), p23 = c[2] + t * (c[3] - c[2]);
    const QPointF p012 = p01 + t * (p12 - p01), p123 = p12 + t * (p23 - p12);
    const QPointF mid = p012 + t * (p123 - p012);
    const bool straight = c[1] == c[0] && c[2] == c[3];
    Anchor a = Anchor::at(mid);
    if (!straight) { a.in = p012; a.out = p123; a.type = Anchor::Smooth; s.anchors[idx].out = p01; s.anchors[j].in = p23; }
    s.anchors.insert(idx + 1, a);
}

void PathData::removeAnchor(int sub, int idx) {
    if (sub < 0 || sub >= subs.size()) return;
    SubPath &s = subs[sub];
    if (idx < 0 || idx >= s.anchors.size()) return;
    s.anchors.removeAt(idx);
    if (s.anchors.isEmpty()) subs.removeAt(sub);
}


namespace {
bool finitePoint(const QPointF &p) { return qIsFinite(p.x()) && qIsFinite(p.y()); }
bool validGridBox(const QRectF &r) {
    return finitePoint(r.topLeft()) && finitePoint(r.bottomRight()) && qIsFinite(r.width()) && qIsFinite(r.height()) && r.width() > 0 && r.height() > 0;
}
}

PathData PathData::arc(const QPointF &start, const QPointF &end, qreal bend) {
    if (!finitePoint(start) || !finitePoint(end) || !qIsFinite(bend) || start == end) return {};
    bend = qBound<qreal>(-1, bend, 1);
    const QPointF d = end - start;
    if (!finitePoint(d)) return {};
    constexpr qreal k = 0.5522847498307936;
    Anchor a = Anchor::at(start), b = Anchor::at(end);
    const QPointF c1 = bend >= 0 ? start + QPointF(k*d.x(), 0) : start + QPointF(0, k*d.y());
    const QPointF c2 = bend >= 0 ? end - QPointF(0, k*d.y()) : end - QPointF(k*d.x(), 0);
    const qreal amount = qAbs(bend);
    a.out = (start + d/3)*(1-amount) + c1*amount;
    b.in = (end - d/3)*(1-amount) + c2*amount;
    SubPath sub; sub.anchors = {a, b};
    PathData result; result.subs.append(sub); return result;
}

PathData PathData::rectangularGrid(const QRectF &box, int rows, int columns) {
    const QRectF r = box.normalized();
    if (!validGridBox(r)) return {};
    rows = qBound(0, rows, 100); columns = qBound(0, columns, 100);
    QPainterPath path; path.addRect(r);
    for (int i = 1; i <= rows; ++i) {
        const qreal y = r.top() + r.height()*(qreal(i)/(rows+1));
        path.moveTo(r.left(), y); path.lineTo(r.right(), y);
    }
    for (int i = 1; i <= columns; ++i) {
        const qreal x = r.left() + r.width()*(qreal(i)/(columns+1));
        path.moveTo(x, r.top()); path.lineTo(x, r.bottom());
    }
    return fromPainterPath(path);
}

PathData PathData::polarGrid(const QRectF &box, int rings, int spokes) {
    const QRectF r = box.normalized();
    if (!validGridBox(r)) return {};
    rings = qBound(1, rings, 100); spokes = qBound(0, spokes, 180);
    const QPointF centre = r.center();
    QPainterPath path;
    for (int i = 1; i <= rings; ++i) path.addEllipse(centre, r.width()*(0.5*i/rings), r.height()*(0.5*i/rings));
    for (int i = 0; i < spokes; ++i) {
        const qreal angle = 2*M_PI*i/spokes - M_PI/2;
        path.moveTo(centre); path.lineTo(centre + QPointF(r.width()*0.5*std::cos(angle), r.height()*0.5*std::sin(angle)));
    }
    PathData result = fromPainterPath(path);
    // QPainterPath represents an ellipse's close as a final cubic, not a
    // close-line. Restore the editable closed-ring topology explicitly.
    for (int i = 0; i < rings; ++i) {
        SubPath &ring = result.subs[i];
        ring.anchors.first().in = ring.anchors.last().in;
        ring.anchors.removeLast(); ring.closed = true;
    }
    return result;
}
