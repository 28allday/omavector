#include "liveobjects.h"
#include "document.h"
#include "documentsnapshot.h"
#include "node.h"
#include "pathdata.h"
#include <QHash>
#include <QSet>
#include <QVarLengthArray>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

namespace {

constexpr qreal kPi = 3.14159265358979323846;

QPointF unitVec(const QPointF &v, qreal *lenOut = nullptr) {
    const qreal l = std::hypot(v.x(), v.y());
    if (lenOut) *lenOut = l;
    return l > 1e-9 ? v / l : QPointF();
}

void appendCornerCurve(QPainterPath &pp, const QPointF &pIn, const QPointF &vertex, const QPointF &pOut,
                       const QPointF &uIn, const QPointF &uOut, qreal r, qreal theta, const QString &style) {
    if (style == QLatin1String("chamfer")) {
        pp.lineTo(pOut);
        return;
    }
    if (style == QLatin1String("inverted")) {
        // Circular arc of radius r curving inward around vertex.
        // Tangent at pIn is inward perpendicular to uIn (toward uOut);
        // tangent at pOut is inward perpendicular to uOut (toward -uIn).
        const qreal dot = QPointF::dotProduct(uIn, uOut);
        const QPointF t1 = unitVec(uOut - uIn * dot);
        const QPointF t2 = unitVec((-uIn) - uOut * (-dot));
        const qreal d = std::hypot(vertex.x() - pIn.x(), vertex.y() - pIn.y());
        const qreal k = (4.0 / 3.0) * std::tan(theta * 0.25);
        pp.cubicTo(pIn + t1 * (k * d), pOut + t2 * (k * d), pOut);
        return;
    }
    // Standard round corner: circular arc of radius r tangent to uIn at pIn and uOut at pOut.
    const qreal sweep = kPi - theta;
    const qreal k = (4.0 / 3.0) * std::tan(sweep * 0.25);
    pp.cubicTo(pIn + uIn * (k * r), pOut - uOut * (k * r), pOut);
}

QList<QPointF> resamplePath(const QPainterPath &p, int count, const QPointF &startNear) {
    QList<QPointF> pts;
    pts.reserve(count);
    const qreal len = p.length();
    if (len < 1e-6 || count <= 0) return pts;
    for (int i = 0; i < count; ++i)
        pts.append(p.pointAtPercent(p.percentAtLength(len * i / count)));
    int best = 0;
    qreal bestD = 1e30;
    for (int i = 0; i < pts.size(); ++i) {
        const QPointF d = pts[i] - startNear;
        const qreal dd = d.x() * d.x() + d.y() * d.y();
        if (dd < bestD) { bestD = dd; best = i; }
    }
    std::rotate(pts.begin(), pts.begin() + best, pts.end());
    return pts;
}

qreal signedArea(const QList<QPointF> &pts) {
    qreal s = 0;
    for (int i = 0; i < pts.size(); ++i) {
        const QPointF &p = pts[i], &q = pts[(i + 1) % pts.size()];
        s += p.x() * q.y() - q.x() * p.y();
    }
    return s;
}

QColor lerpColor(const QColor &a, const QColor &b, qreal u) {
    return QColor::fromRgbF(
        a.redF() + (b.redF() - a.redF()) * u,
        a.greenF() + (b.greenF() - a.greenF()) * u,
        a.blueF() + (b.blueF() - a.blueF()) * u,
        a.alphaF() + (b.alphaF() - a.alphaF()) * u);
}

quint64 fnvMix(quint64 h, quint64 v) {
    h ^= v;
    h *= 1099511628211ULL;
    return h;
}

quint64 fnvReal(quint64 h, qreal v) {
    const double d = double(v);
    quint64 bits = 0;
    static_assert(sizeof(bits) == sizeof(d));
    memcpy(&bits, &d, sizeof(bits));
    return fnvMix(h, bits);
}

quint64 fnvString(quint64 h, const QString &s) {
    for (const QChar c : s) h = fnvMix(h, c.unicode());
    return fnvMix(h, 0xFF);
}

quint64 fnvTransform(quint64 h, const QTransform &t) {
    h = fnvReal(h, t.m11()); h = fnvReal(h, t.m12()); h = fnvReal(h, t.m13());
    h = fnvReal(h, t.m21()); h = fnvReal(h, t.m22()); h = fnvReal(h, t.m23());
    h = fnvReal(h, t.m31()); h = fnvReal(h, t.m32()); h = fnvReal(h, t.m33());
    return h;
}

quint64 fnvPath(quint64 h, const QPainterPath &pp) {
    const int n = pp.elementCount();
    h = fnvMix(h, quint64(n));
    for (int i = 0; i < n; ++i) {
        const auto e = pp.elementAt(i);
        h = fnvMix(h, quint64(e.type));
        h = fnvReal(h, e.x);
        h = fnvReal(h, e.y);
    }
    return h;
}

quint64 fnvColor(quint64 h, const QColor &c) {
    return fnvMix(h, quint64(c.rgba64().operator quint64()));
}

} // namespace

// ── LiveCorners ─────────────────────────────────────────────────────────────

namespace LiveCorners {

QPainterPath applyToPath(const PathData &path, QList<bool> *closedContours, QStringList *contourNames) {
    QPainterPath pp;
    if (closedContours) closedContours->clear();
    if (contourNames) contourNames->clear();
    int lastMove = -1;

    for (const SubPath &s : path.subs) {
        const int n = s.anchors.size();
        if (n == 0) continue;
        if (n < 2) {
            pp.moveTo(s.anchors.first().p);
            continue;
        }
        const int segs = s.closed ? n : n - 1;

        struct CornerInfo {
            bool active = false;
            QPointF uIn, uOut;
            qreal lenIn = 0, lenOut = 0;
            qreal theta = kPi;
            qreal reqD = 0;
            qreal effD = 0;
            qreal effR = 0;
            QPointF pIn, pOut;
            QString style;
        };
        QList<CornerInfo> corners(n);

        for (int i = 0; i < n; ++i) {
            const Anchor &a = s.anchors[i];
            if (a.cornerRadius <= 1e-6) continue;
            if (!s.closed && (i == 0 || i == n - 1)) continue;
            const Anchor &prev = s.anchors[(i - 1 + n) % n];
            const Anchor &next = s.anchors[(i + 1) % n];
            // Only round straight-edged corners so curved Bézier handles aren't corrupted.
            if (prev.hasOut() || a.hasIn() || a.hasOut() || next.hasIn()) continue;

            CornerInfo ci;
            ci.uIn = unitVec(a.p - prev.p, &ci.lenIn);
            ci.uOut = unitVec(next.p - a.p, &ci.lenOut);
            if (ci.lenIn < 1e-6 || ci.lenOut < 1e-6) continue;
            const qreal cosT = std::clamp<qreal>(QPointF::dotProduct(-ci.uIn, ci.uOut), -1.0, 1.0);
            ci.theta = std::acos(cosT);
            if (ci.theta < 0.02 || ci.theta > kPi - 0.02) continue;
            const qreal tanHalf = std::tan(ci.theta * 0.5);
            if (tanHalf < 1e-6) continue;
            ci.reqD = a.cornerRadius / tanHalf;
            ci.effD = ci.reqD;
            ci.style = a.cornerStyle;
            ci.active = true;
            corners[i] = ci;
        }

        // Clamp adjacent corners sharing an edge so dOut[i] + dIn[j] <= edgeLen.
        QList<qreal> maxScale(n, 1.0);
        for (int i = 0; i < segs; ++i) {
            const int j = (i + 1) % n;
            const qreal edgeLen = std::hypot(s.anchors[j].p.x() - s.anchors[i].p.x(),
                                             s.anchors[j].p.y() - s.anchors[i].p.y());
            const qreal sumD = (corners[i].active ? corners[i].reqD : 0.0)
                             + (corners[j].active ? corners[j].reqD : 0.0);
            if (sumD > edgeLen && sumD > 1e-9) {
                const qreal sc = edgeLen / sumD;
                if (corners[i].active) maxScale[i] = std::min(maxScale[i], sc);
                if (corners[j].active) maxScale[j] = std::min(maxScale[j], sc);
            }
        }
        for (int i = 0; i < n; ++i) {
            if (!corners[i].active) continue;
            corners[i].effD = corners[i].reqD * maxScale[i];
            corners[i].effR = corners[i].effD * std::tan(corners[i].theta * 0.5);
            if (corners[i].effD <= 1e-6) {
                corners[i].active = false;
                continue;
            }
            corners[i].pIn = s.anchors[i].p - corners[i].uIn * corners[i].effD;
            corners[i].pOut = s.anchors[i].p + corners[i].uOut * corners[i].effD;
        }

        const QPointF startPt = corners[0].active ? corners[0].pOut : s.anchors[0].p;
        pp.moveTo(startPt);
        if (closedContours || contourNames) {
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

        for (int i = 0; i < segs; ++i) {
            const int j = (i + 1) % n;
            const Anchor &a = s.anchors[i];
            const Anchor &b = s.anchors[j];
            const QPointF segEnd = corners[j].active ? corners[j].pIn : b.p;
            if (!a.hasOut() && !b.hasIn()) pp.lineTo(segEnd);
            else pp.cubicTo(a.out, b.in, segEnd);

            if (corners[j].active) {
                appendCornerCurve(pp, corners[j].pIn, b.p, corners[j].pOut,
                                  corners[j].uIn, corners[j].uOut,
                                  corners[j].effR, corners[j].theta, corners[j].style);
            }
        }
        if (s.closed) pp.closeSubpath();
    }
    return pp;
}

QPainterPath applyToRect(const QRectF &rect, const std::array<qreal, 4> &radii, const QString &style) {
    const QRectF r = rect.normalized();
    if (r.isEmpty()) return {};
    PathData pd;
    SubPath sp;
    sp.closed = true;
    const QPointF pts[4] = {r.topLeft(), r.topRight(), r.bottomRight(), r.bottomLeft()};
    for (int i = 0; i < 4; ++i) {
        Anchor a = Anchor::at(pts[i]);
        a.cornerRadius = std::max<qreal>(0, radii[i]);
        a.cornerStyle = style;
        sp.anchors.append(a);
    }
    pd.subs.append(sp);
    return applyToPath(pd);
}

QList<LiveCornerHandle> handlesFor(const Node *node) {
    QList<LiveCornerHandle> out;
    if (!node) return out;
    if (node->type == NodeType::Rect) {
        const QRectF r = node->rect.normalized();
        if (r.width() < 2 || r.height() < 2) return out;
        const qreal maxR = std::min(r.width(), r.height()) * 0.5;
        const qreal invSqrt2 = 0.7071067811865475;
        const QPointF verts[4] = {r.topLeft(), r.topRight(), r.bottomRight(), r.bottomLeft()};
        const QPointF bis[4] = {
            {invSqrt2, invSqrt2}, {-invSqrt2, invSqrt2},
            {-invSqrt2, -invSqrt2}, {invSqrt2, -invSqrt2}
        };
        const bool custom = node->hasCustomCorners();
        const qreal uniformR = node->rx > 0 ? node->rx : node->ry;
        for (int i = 0; i < 4; ++i) {
            LiveCornerHandle h;
            h.sub = -1;
            h.idx = i;
            h.vertex = verts[i];
            h.bisector = bis[i];
            h.halfAngle = kPi * 0.25;
            h.maxRadius = maxR;
            h.radius = std::clamp<qreal>(custom ? node->cornerRadii[i] : uniformR, 0, maxR);
            h.style = node->cornerStyle;
            out.append(h);
        }
        return out;
    }
    if (node->type == NodeType::Path) {
        for (int si = 0; si < node->path.subs.size(); ++si) {
            const SubPath &s = node->path.subs[si];
            const int n = s.anchors.size();
            if (n < 3) continue;
            for (int ai = 0; ai < n; ++ai) {
                if (!s.closed && (ai == 0 || ai == n - 1)) continue;
                const Anchor &a = s.anchors[ai];
                const Anchor &prev = s.anchors[(ai - 1 + n) % n];
                const Anchor &next = s.anchors[(ai + 1) % n];
                if (prev.hasOut() || a.hasIn() || a.hasOut() || next.hasIn()) continue;
                qreal lenIn = 0, lenOut = 0;
                const QPointF uIn = unitVec(a.p - prev.p, &lenIn);
                const QPointF uOut = unitVec(next.p - a.p, &lenOut);
                if (lenIn < 2.0 || lenOut < 2.0) continue;
                const qreal cosT = std::clamp<qreal>(QPointF::dotProduct(-uIn, uOut), -1.0, 1.0);
                const qreal theta = std::acos(cosT);
                if (theta < 0.08 || theta > kPi - 0.08) continue;
                const QPointF bis = unitVec((-uIn) + uOut);
                if (bis.isNull()) continue;
                const qreal half = theta * 0.5;
                const qreal maxR = 0.5 * std::min(lenIn, lenOut) * std::tan(half);
                if (maxR < 0.5) continue;
                LiveCornerHandle h;
                h.sub = si;
                h.idx = ai;
                h.vertex = a.p;
                h.bisector = bis;
                h.halfAngle = half;
                h.maxRadius = maxR;
                h.radius = std::clamp<qreal>(a.cornerRadius, 0, maxR);
                h.style = a.cornerStyle;
                out.append(h);
            }
        }
    }
    return out;
}

QString encodeRectCorners(const std::array<qreal, 4> &radii, const QString &style) {
    QString s = QStringLiteral("%1,%2,%3,%4")
        .arg(formatNumber(radii[0]), formatNumber(radii[1]),
             formatNumber(radii[2]), formatNumber(radii[3]));
    if (!style.isEmpty() && style != QLatin1String("round"))
        s += QLatin1Char(':') + style;
    return s;
}

bool decodeRectCorners(const QString &text, std::array<qreal, 4> &radii, QString &style) {
    const QStringList mainParts = text.trimmed().split(QLatin1Char(':'));
    if (mainParts.isEmpty()) return false;
    const QStringList nums = mainParts[0].split(QLatin1Char(','));
    if (nums.size() != 4) return false;
    std::array<qreal, 4> parsed = {0, 0, 0, 0};
    for (int i = 0; i < 4; ++i) {
        bool ok = false;
        parsed[i] = std::max<qreal>(0, nums[i].toDouble(&ok));
        if (!ok) return false;
    }
    radii = parsed;
    style.clear();
    if (mainParts.size() >= 2) {
        const QString st = mainParts[1].trimmed();
        if (st == QLatin1String("inverted") || st == QLatin1String("chamfer")) style = st;
    }
    return true;
}

QString nextStyle(const QString &style) {
    if (style.isEmpty() || style == QLatin1String("round")) return QStringLiteral("inverted");
    if (style == QLatin1String("inverted")) return QStringLiteral("chamfer");
    return QString();
}

} // namespace LiveCorners

// ── LiveRepeat ──────────────────────────────────────────────────────────────

namespace LiveRepeat {

QRectF sourceBounds(const Node *group) {
    QRectF r;
    if (!group) return r;
    for (const auto &c : group->children) {
        if (!c->visible) continue;
        const QRectF cb = c->transform.mapRect(c->localBounds());
        if (!cb.isValid() || cb.isNull()) continue;
        r = r.isValid() ? r.united(cb) : cb;
    }
    return r;
}

QPointF mirrorAxisPoint(const Node *group, const QRectF &sb) {
    if (group && group->repeat.hasAxis) return QPointF(group->repeat.axisX, group->repeat.axisY);
    if (sb.isValid()) return QPointF(sb.right() + 12.0, sb.center().y());
    return QPointF(0, 0);
}

int instanceCount(const Node *group) {
    if (!group || !group->isRepeat()) return 1;
    const RepeatSpec &sp = group->repeat;
    if (sp.kind == QLatin1String("mirror")) return 2;
    if (sp.kind == QLatin1String("radial")) return std::clamp(sp.instances, 1, 120);
    if (sp.kind == QLatin1String("grid")) return std::clamp(sp.rows, 1, 30) * std::clamp(sp.cols, 1, 30);
    return 1;
}

// Walk the repeat ancestors from the outermost in: each one that fits
// multiplies the running total, each one that does not draws once.
static bool overInstanceBudget(const Node *group) {
    QVarLengthArray<const Node *, 8> chain;
    for (const Node *n = group; n; n = n->parent) if (n->isRepeat()) chain.append(n);
    if (chain.size() < 2) return false;
    qint64 total = 1;
    bool over = false;
    for (qsizetype i = chain.size() - 1; i >= 0; --i) {
        const qint64 count = instanceCount(chain[i]);
        over = total * count > kInstanceBudget;
        if (!over) total *= count;
    }
    return over;
}

QList<QTransform> transforms(const Node *group, const QRectF *precomputedSourceBounds) {
    QList<QTransform> out;
    if (!group || !group->isRepeat() || overInstanceBudget(group)) {
        out.append(QTransform());
        return out;
    }
    const RepeatSpec &sp = group->repeat;
    const QRectF sb = precomputedSourceBounds ? *precomputedSourceBounds : sourceBounds(group);

    if (sp.kind == QLatin1String("mirror")) {
        out.append(QTransform());
        const QPointF ax = mirrorAxisPoint(group, sb);
        QTransform refl;
        refl.translate(ax.x(), ax.y());
        refl.rotate(sp.axisAngle);
        refl.scale(1.0, -1.0);
        refl.rotate(-sp.axisAngle);
        refl.translate(-ax.x(), -ax.y());
        out.append(refl);
        return out;
    }

    if (sp.kind == QLatin1String("radial")) {
        const int count = std::clamp(sp.instances, 1, 120);
        const qreal rad = std::clamp<qreal>(sp.radius, 0.0, 5000.0);
        const QPointF srcCenter = sb.isValid() ? sb.center() : QPointF(0, 0);
        const QPointF ringCenter = sp.hasAxis ? QPointF(sp.axisX, sp.axisY)
                                              : QPointF(srcCenter.x(), srcCenter.y() + rad);
        const qreal span = sp.endAngle - sp.startAngle;
        const bool fullCircle = std::abs(std::abs(span) - 360.0) < 1e-3;
        const qreal step = count <= 1 ? 0.0 : (fullCircle ? span / count : span / (count - 1));
        for (int i = 0; i < count; ++i) {
            const qreal deg = sp.startAngle + i * step;
            QTransform t;
            t.translate(ringCenter.x(), ringCenter.y());
            t.rotate(deg);
            t.translate(0, -rad);
            if (!sp.rotateInstances) t.rotate(-deg);
            t.translate(-srcCenter.x(), -srcCenter.y());
            out.append(t);
        }
        return out;
    }

    if (sp.kind == QLatin1String("grid")) {
        const int rows = std::clamp(sp.rows, 1, 30);
        const int cols = std::clamp(sp.cols, 1, 30);
        const qreal w = sb.isValid() ? std::max<qreal>(1.0, sb.width()) : 40.0;
        const qreal h = sb.isValid() ? std::max<qreal>(1.0, sb.height()) : 40.0;
        const qreal stepX = std::max<qreal>(1.0, w + sp.spacingX);
        const qreal stepY = std::max<qreal>(1.0, h + sp.spacingY);
        const QPointF sc = sb.isValid() ? sb.center() : QPointF(0, 0);
        const bool brickRow = sp.gridType == QLatin1String("brick-row");
        const bool brickCol = sp.gridType == QLatin1String("brick-col");
        for (int r = 0; r < rows; ++r) {
            for (int c = 0; c < cols; ++c) {
                const qreal dx = c * stepX + (brickRow && (r & 1) ? stepX * 0.5 : 0.0);
                const qreal dy = r * stepY + (brickCol && (c & 1) ? stepY * 0.5 : 0.0);
                qreal sx = 1.0, sy = 1.0;
                if (r & 1) {
                    if (sp.flipRow == QLatin1String("h")) sx = -sx;
                    else if (sp.flipRow == QLatin1String("v")) sy = -sy;
                }
                if (c & 1) {
                    if (sp.flipCol == QLatin1String("h")) sx = -sx;
                    else if (sp.flipCol == QLatin1String("v")) sy = -sy;
                }
                QTransform t;
                t.translate(dx, dy);
                if (sx != 1.0 || sy != 1.0) {
                    t.translate(sc.x(), sc.y());
                    t.scale(sx, sy);
                    t.translate(-sc.x(), -sc.y());
                }
                out.append(t);
            }
        }
        return out;
    }

    out.append(QTransform());
    return out;
}

QPainterPath mirrorClipPath(const Node *group, const QRectF &sb) {
    QPainterPath clip;
    if (!group || !group->isRepeat() || group->repeat.kind != QLatin1String("mirror") || !group->repeat.clipHalf)
        return clip;
    const QPointF ax = mirrorAxisPoint(group, sb);
    const qreal rad = qDegreesToRadians(group->repeat.axisAngle);
    const QPointF dir(std::cos(rad), std::sin(rad));
    QPointF normal(-dir.y(), dir.x());
    // Ensure the clipped half-plane contains the source bounds center.
    const QPointF srcC = sb.isValid() ? sb.center() : (ax - normal);
    if (QPointF::dotProduct(srcC - ax, normal) < 0) normal = -normal;
    const qreal extent = std::max<qreal>(20000.0, (sb.width() + sb.height()) * 8.0);
    const QPointF p1 = ax - dir * extent;
    const QPointF p2 = ax + dir * extent;
    const QPointF p3 = p2 + normal * extent;
    const QPointF p4 = p1 + normal * extent;
    clip.moveTo(p1); clip.lineTo(p2); clip.lineTo(p3); clip.lineTo(p4); clip.closeSubpath();
    return clip;
}

std::vector<std::unique_ptr<Node>> expandChildren(const Node *group, Document *doc, QMap<QString, ClipDef> *clips) {
    std::vector<std::unique_ptr<Node>> out;
    if (!group) return out;
    const QRectF sb = sourceBounds(group);
    const QList<QTransform> xforms = transforms(group, &sb);
    QHash<QString, QString> renamed;
    std::function<void(Node *)> reId = [&](Node *n) {
        if (doc) {
            const QString fresh = doc->nextId(n->isContainer() ? QStringLiteral("g") : QStringLiteral("n"));
            if (!n->id.isEmpty()) renamed.insert(n->id, fresh);
            n->id = fresh;
        }
        for (const auto &ch : n->children) reId(ch.get());
    };
    // A reference from one copied object to another follows the copy.
    std::function<void(Node *)> reRef = [&](Node *n) {
        auto follow = [&](QString &ref) { const auto it = renamed.constFind(ref); if (it != renamed.constEnd()) ref = it.value(); };
        follow(n->text.pathRef); follow(n->text.linkPrev); follow(n->text.linkNext);
        for (IntertwineZone &zone : n->intertwine.zones) follow(zone.frontChildId);
        for (const auto &ch : n->children) reRef(ch.get());
    };
    // The canvas clips each mirror copy to the source's side of the axis,
    // in the copy's own space, so one definition serves every copy.
    QString clipId;
    if (doc && clips) {
        const QPainterPath half = mirrorClipPath(group, sb);
        if (!half.isEmpty()) {
            ClipDef def;
            def.content = std::make_shared<Node>(NodeType::Group);
            auto shape = std::make_unique<Node>(NodeType::Path);
            shape->path = PathData::fromPainterPath(half);
            def.content->appendChild(std::move(shape));
            clipId = doc->nextId(QStringLiteral("clip"));
            clips->insert(clipId, def);
        }
    }
    for (int i = 0; i < xforms.size(); ++i) {
        const QTransform &t = xforms[i];
        renamed.clear();
        if (group->children.size() == 1 && clipId.isEmpty()) {
            auto c = group->children.front()->clone();
            reId(c.get());
            reRef(c.get());
            c->transform = c->transform * t;
            out.push_back(std::move(c));
        } else {
            auto sub = std::make_unique<Node>(NodeType::Group);
            sub->id = doc ? doc->nextId(QStringLiteral("repeat")) : QStringLiteral("repeat-%1").arg(i + 1);
            sub->name = QStringLiteral("Instance %1").arg(i + 1);
            sub->transform = t;
            sub->clipRef = clipId;
            for (const auto &ch : group->children) {
                auto cl = ch->clone();
                reId(cl.get());
                sub->appendChild(std::move(cl));
            }
            reRef(sub.get());
            out.push_back(std::move(sub));
        }
    }
    return out;
}

QString encode(const RepeatSpec &sp) {
    if (!sp.isValid()) return {};
    QStringList kv;
    kv << (QStringLiteral("kind=") + sp.kind);
    if (sp.hasAxis) kv << QStringLiteral("axis=%1,%2").arg(formatNumber(sp.axisX), formatNumber(sp.axisY));
    if (sp.kind == QLatin1String("mirror")) {
        kv << QStringLiteral("angle=") + formatNumber(sp.axisAngle);
        kv << QStringLiteral("clip=") + (sp.clipHalf ? QStringLiteral("1") : QStringLiteral("0"));
    } else if (sp.kind == QLatin1String("radial")) {
        kv << QStringLiteral("instances=") + QString::number(sp.instances);
        kv << QStringLiteral("radius=") + formatNumber(sp.radius);
        kv << QStringLiteral("start=") + formatNumber(sp.startAngle);
        kv << QStringLiteral("end=") + formatNumber(sp.endAngle);
        kv << QStringLiteral("rotate=") + (sp.rotateInstances ? QStringLiteral("1") : QStringLiteral("0"));
    } else if (sp.kind == QLatin1String("grid")) {
        kv << QStringLiteral("rows=") + QString::number(sp.rows);
        kv << QStringLiteral("cols=") + QString::number(sp.cols);
        kv << QStringLiteral("sx=") + formatNumber(sp.spacingX);
        kv << QStringLiteral("sy=") + formatNumber(sp.spacingY);
        if (!sp.gridType.isEmpty() && sp.gridType != QLatin1String("grid"))
            kv << QStringLiteral("type=") + sp.gridType;
        if (!sp.flipRow.isEmpty()) kv << QStringLiteral("fr=") + sp.flipRow;
        if (!sp.flipCol.isEmpty()) kv << QStringLiteral("fc=") + sp.flipCol;
    }
    return kv.join(QLatin1Char(';'));
}

bool decode(const QString &text, RepeatSpec &sp) {
    sp = RepeatSpec();
    // A number that is missing, malformed or not finite keeps the default.
    auto number = [](const QString &v, qreal fallback) { bool ok = false; const double d = v.toDouble(&ok); return ok && std::isfinite(d) ? qreal(d) : fallback; };
    auto flip = [](const QString &v) { return v == QLatin1String("h") || v == QLatin1String("v") ? v : QString(); };
    for (const QString &part : text.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
        const int eq = part.indexOf(QLatin1Char('='));
        if (eq <= 0) continue;
        const QString k = part.left(eq).trimmed();
        const QString v = part.mid(eq + 1).trimmed();
        if (k == QLatin1String("kind")) sp.kind = v;
        else if (k == QLatin1String("axis")) {
            const QStringList xy = v.split(QLatin1Char(','));
            bool okX = false, okY = false;
            const double x = xy.size() == 2 ? xy[0].toDouble(&okX) : 0.0, y = xy.size() == 2 ? xy[1].toDouble(&okY) : 0.0;
            if (okX && okY && std::isfinite(x) && std::isfinite(y)) { sp.hasAxis = true; sp.axisX = x; sp.axisY = y; }
        } else if (k == QLatin1String("angle")) sp.axisAngle = number(v, sp.axisAngle);
        else if (k == QLatin1String("clip")) sp.clipHalf = v != QLatin1String("0");
        else if (k == QLatin1String("instances")) sp.instances = std::clamp(v.toInt(), 1, 120);
        else if (k == QLatin1String("radius")) sp.radius = std::clamp<qreal>(number(v, sp.radius), 0.0, 5000.0);
        else if (k == QLatin1String("start")) sp.startAngle = number(v, sp.startAngle);
        else if (k == QLatin1String("end")) sp.endAngle = number(v, sp.endAngle);
        else if (k == QLatin1String("rotate")) sp.rotateInstances = v != QLatin1String("0");
        else if (k == QLatin1String("rows")) sp.rows = std::clamp(v.toInt(), 1, 30);
        else if (k == QLatin1String("cols")) sp.cols = std::clamp(v.toInt(), 1, 30);
        else if (k == QLatin1String("sx")) sp.spacingX = number(v, sp.spacingX);
        else if (k == QLatin1String("sy")) sp.spacingY = number(v, sp.spacingY);
        else if (k == QLatin1String("type")) sp.gridType = v == QLatin1String("brick-row") || v == QLatin1String("brick-col") ? v : QString();
        else if (k == QLatin1String("fr")) sp.flipRow = flip(v);
        else if (k == QLatin1String("fc")) sp.flipCol = flip(v);
    }
    return sp.kind == QLatin1String("mirror") || sp.kind == QLatin1String("radial") || sp.kind == QLatin1String("grid");
}

} // namespace LiveRepeat

// ── LiveBlend ───────────────────────────────────────────────────────────────

namespace LiveBlend {

namespace {

std::vector<const Node *> keyShapes(const Node *group) {
    std::vector<const Node *> keys;
    if (!group) return keys;
    for (const auto &c : group->children) {
        if (!c->visible) continue;
        if (!c->hasOwnStyle() || c->type == NodeType::Image || c->type == NodeType::Text) continue;
        keys.push_back(c.get());
    }
    return keys;
}

quint64 computeBlendKey(const Node *group, const std::vector<const Node *> &keys) {
    quint64 h = 14695981039346656037ULL;
    const BlendSpec &sp = group->blendSpec;
    h = fnvMix(h, quint64(sp.steps));
    h = fnvString(h, sp.spacing);
    h = fnvReal(h, sp.distance);
    h = fnvString(h, sp.orientation);
    h = fnvMix(h, sp.reverseStack ? 1 : 0);
    h = fnvMix(h, sp.reverseSpine ? 1 : 0);
    if (!sp.spine.isEmpty()) h = fnvPath(h, sp.spine.toPainterPath());
    h = fnvMix(h, quint64(keys.size()));
    for (const Node *k : keys) {
        h = fnvTransform(h, k->transform);
        h = fnvPath(h, k->paintPath());
        h = fnvMix(h, quint64(k->style.fill.kind));
        h = fnvColor(h, k->style.fill.color);
        h = fnvMix(h, quint64(k->style.stroke.paint.kind));
        h = fnvColor(h, k->style.stroke.paint.color);
        h = fnvReal(h, k->style.stroke.width);
        h = fnvReal(h, k->style.opacity);
    }
    return h;
}

std::vector<std::unique_ptr<Node>> buildBlendNodes(const Node *group, Document *doc) {
    std::vector<std::unique_ptr<Node>> out;
    auto keys = keyShapes(group);
    if (keys.size() < 2) {
        for (const Node *k : keys) out.push_back(k->clone());
        return out;
    }
    const BlendSpec &sp = group->blendSpec;
    if (sp.reverseSpine) std::reverse(keys.begin(), keys.end());

    const bool hasSpine = !sp.spine.isEmpty();
    const QPainterPath spinePath = hasSpine ? sp.spine.toPainterPath() : QPainterPath();
    const qreal spineLen = hasSpine ? spinePath.length() : 0.0;
    const bool useSpine = hasSpine && spineLen > 1e-3;
    const bool alignPath = sp.orientation == QLatin1String("path");

    // Precompute step counts per adjacent pair so spine parameterization is uniform across all pairs.
    QList<int> pairSteps;
    int totalIntervals = 0;
    for (size_t pi = 0; pi + 1 < keys.size(); ++pi) {
        const Node *a = keys[pi], *b = keys[pi + 1];
        const QPainterPath pa = a->transform.map(a->paintPath());
        const QPainterPath pb = b->transform.map(b->paintPath());
        int st = std::clamp(sp.steps, 1, 200);
        if (sp.spacing == QLatin1String("distance")) {
            const qreal segLen = useSpine
                ? spineLen / qreal(keys.size() - 1)
                : QLineF(pa.boundingRect().center(), pb.boundingRect().center()).length();
            st = std::clamp(int(std::round(segLen / std::max<qreal>(1.0, sp.distance))) - 1, 1, 200);
        } else if (sp.spacing == QLatin1String("smooth")) {
            int maxDiff = 0;
            if (a->style.fill.kind == Paint::Color && b->style.fill.kind == Paint::Color) {
                maxDiff = std::max({
                    std::abs(a->style.fill.color.red() - b->style.fill.color.red()),
                    std::abs(a->style.fill.color.green() - b->style.fill.color.green()),
                    std::abs(a->style.fill.color.blue() - b->style.fill.color.blue()),
                    std::abs(a->style.fill.color.alpha() - b->style.fill.color.alpha())
                });
            }
            if (a->style.stroke.paint.kind == Paint::Color && b->style.stroke.paint.kind == Paint::Color) {
                maxDiff = std::max({
                    maxDiff,
                    std::abs(a->style.stroke.paint.color.red() - b->style.stroke.paint.color.red()),
                    std::abs(a->style.stroke.paint.color.green() - b->style.stroke.paint.color.green()),
                    std::abs(a->style.stroke.paint.color.blue() - b->style.stroke.paint.color.blue())
                });
            }
            st = std::clamp(maxDiff / 3, 4, 64);
        }
        pairSteps.append(st);
        totalIntervals += st + 1;
    }

    auto placeOnSpine = [&](Node *node, const QPointF &baseCenter, qreal globalT) {
        if (!useSpine) return;
        const qreal pct = spinePath.percentAtLength(std::clamp<qreal>(globalT, 0.0, 1.0) * spineLen);
        const QPointF target = spinePath.pointAtPercent(pct);
        QTransform xform;
        xform.translate(target.x(), target.y());
        if (alignPath) xform.rotate(-spinePath.angleAtPercent(pct));
        xform.translate(-baseCenter.x(), -baseCenter.y());
        node->transform = node->transform * xform;
    };

    int intervalCursor = 0;
    for (size_t pi = 0; pi + 1 < keys.size(); ++pi) {
        const Node *a = keys[pi], *b = keys[pi + 1];
        const QPainterPath pa = a->transform.map(a->paintPath());
        const QPainterPath pb = b->transform.map(b->paintPath());

        // Emit starting key shape for first pair (subsequent pairs reuse previous end key).
        if (pi == 0) {
            auto ka = a->clone();
            if (doc) ka->id = doc->nextId(QStringLiteral("blend-key"));
            if (useSpine) placeOnSpine(ka.get(), pa.boundingRect().center(), 0.0);
            out.push_back(std::move(ka));
        }

        const int st = pairSteps[int(pi)];
        if (!pa.isEmpty() && !pb.isEmpty()) {
            const int count = std::max(48, std::max(a->path.anchorCount(), b->path.anchorCount()) * 6);
            const QPointF startA = pa.pointAtPercent(0);
            const QPointF startB = pb.boundingRect().center() + (startA - pa.boundingRect().center());
            const QList<QPointF> A = resamplePath(pa, count, startA);
            QList<QPointF> B = resamplePath(pb, count, startB);
            if (A.size() == B.size() && !A.isEmpty()) {
                if ((signedArea(A) < 0) != (signedArea(B) < 0))
                    std::reverse(B.begin() + 1, B.end());
                for (int s = 1; s <= st; ++s) {
                    const qreal u = qreal(s) / (st + 1);
                    const qreal globalT = totalIntervals > 0 ? qreal(intervalCursor + s) / totalIntervals : u;
                    PathData pd;
                    SubPath sub;
                    sub.closed = true;
                    for (int i = 0; i < A.size(); ++i)
                        sub.anchors.append(Anchor::at(A[i] * (1.0 - u) + B[i] * u));
                    pd.subs.append(sub);
                    auto stepNode = std::make_unique<Node>(NodeType::Path);
                    stepNode->id = doc ? doc->nextId(QStringLiteral("blend-step"))
                                       : QStringLiteral("blend-step-%1-%2").arg(pi).arg(s);
                    stepNode->name = QStringLiteral("Step %1").arg(s);
                    stepNode->path = pd;
                    stepNode->style = a->style;
                    stepNode->style.opacity = a->style.opacity + (b->style.opacity - a->style.opacity) * u;
                    if (a->style.fill.kind == Paint::Color && b->style.fill.kind == Paint::Color)
                        stepNode->style.fill = Paint::solid(lerpColor(a->style.fill.color, b->style.fill.color, u));
                    if (a->style.stroke.paint.kind == Paint::Color && b->style.stroke.paint.kind == Paint::Color) {
                        stepNode->style.stroke.paint = Paint::solid(lerpColor(a->style.stroke.paint.color, b->style.stroke.paint.color, u));
                        stepNode->style.stroke.width = a->style.stroke.width + (b->style.stroke.width - a->style.stroke.width) * u;
                    }
                    if (useSpine) placeOnSpine(stepNode.get(), pd.bounds().center(), globalT);
                    out.push_back(std::move(stepNode));
                }
            }
        }
        intervalCursor += st + 1;

        auto kb = b->clone();
        if (doc) kb->id = doc->nextId(QStringLiteral("blend-key"));
        if (useSpine) {
            const qreal endT = totalIntervals > 0 ? qreal(intervalCursor) / totalIntervals : 1.0;
            placeOnSpine(kb.get(), pb.boundingRect().center(), endT);
        }
        out.push_back(std::move(kb));
    }

    if (sp.reverseStack) std::reverse(out.begin(), out.end());
    return out;
}

} // namespace

std::shared_ptr<Node> generated(const Node *group) {
    if (!group || !group->isLiveBlend()) return nullptr;
    const auto keys = keyShapes(group);
    const quint64 key = computeBlendKey(group, keys);
    // The hash covers the geometry. The copies also carry each key shape's
    // whole appearance, so every other property is compared exactly.
    auto sameKeys = [&](const LiveBlendCache &cache) {
        if (cache.keyProps.size() != qsizetype(keys.size())) return false;
        for (size_t i = 0; i < keys.size(); ++i) if (!cache.keyProps[qsizetype(i)].equals(*keys[i])) return false;
        return true;
    };
    if (group->liveBlendCache && group->liveBlendCache->key == key && group->liveBlendCache->generated && sameKeys(*group->liveBlendCache))
        return group->liveBlendCache->generated;

    auto gen = std::make_shared<Node>(NodeType::Group);
    gen->id = group->id;
    gen->name = group->name;
    gen->visible = group->visible;
    gen->owner = group->document();
    auto items = buildBlendNodes(group, nullptr);
    for (auto &n : items) gen->appendChild(std::move(n));

    auto cache = std::make_shared<LiveBlendCache>();
    cache->key = key;
    cache->keyProps.reserve(qsizetype(keys.size()));
    for (const Node *k : keys) cache->keyProps.append(k->props());
    cache->generated = gen;
    group->liveBlendCache = cache;
    return gen;
}

std::vector<std::unique_ptr<Node>> expandChildren(const Node *group, Document *doc) {
    return buildBlendNodes(group, doc);
}

QString encode(const BlendSpec &sp) {
    if (!sp.active) return {};
    QStringList kv;
    kv << QStringLiteral("steps=") + QString::number(std::clamp(sp.steps, 1, 200));
    if (!sp.spacing.isEmpty() && sp.spacing != QLatin1String("steps"))
        kv << QStringLiteral("spacing=") + sp.spacing;
    if (sp.spacing == QLatin1String("distance"))
        kv << QStringLiteral("distance=") + formatNumber(sp.distance);
    if (!sp.orientation.isEmpty() && sp.orientation != QLatin1String("page"))
        kv << QStringLiteral("orient=") + sp.orientation;
    if (sp.reverseStack) kv << QStringLiteral("revStack=1");
    if (sp.reverseSpine) kv << QStringLiteral("revSpine=1");
    return kv.join(QLatin1Char(';'));
}

bool decode(const QString &text, BlendSpec &sp) {
    sp = BlendSpec();
    sp.active = true;
    for (const QString &part : text.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
        const int eq = part.indexOf(QLatin1Char('='));
        if (eq <= 0) continue;
        const QString k = part.left(eq).trimmed();
        const QString v = part.mid(eq + 1).trimmed();
        if (k == QLatin1String("steps")) sp.steps = std::clamp(v.toInt(), 1, 200);
        else if (k == QLatin1String("spacing")) sp.spacing = v;
        else if (k == QLatin1String("distance")) sp.distance = std::max<qreal>(1.0, v.toDouble());
        else if (k == QLatin1String("orient")) sp.orientation = v;
        else if (k == QLatin1String("revStack")) sp.reverseStack = v == QLatin1String("1");
        else if (k == QLatin1String("revSpine")) sp.reverseSpine = v == QLatin1String("1");
    }
    return true;
}

} // namespace LiveBlend

// ── Expansion for writers ───────────────────────────────────────────────────

namespace LiveObjects {

namespace {

bool liveInTree(const Node *n) {
    if (n->isGuide || n->isRepeat() || n->isLiveBlend()) return true;
    for (const auto &c : n->children) if (liveInTree(c.get())) return true;
    return false;
}

void materialiseTree(Node *node, Document &doc, qint64 above) {
    const qint64 inside = above * materialise(node, doc, above);
    for (const auto &child : node->children) materialiseTree(child.get(), doc, inside);
}

void collectTextPaths(const Node *n, QSet<QString> &refs) {
    if (!n->text.pathRef.isEmpty()) refs.insert(n->text.pathRef);
    for (const auto &c : n->children) collectTextPaths(c.get(), refs);
}

void dropGuidesIn(Node *node, const QSet<QString> &textPaths) {
    for (int i = node->childCount() - 1; i >= 0; --i) {
        Node *c = node->child(i);
        if (!c->isGuide) { dropGuidesIn(c, textPaths); continue; }
        if (!c->id.isEmpty() && textPaths.contains(c->id)) { c->isGuide = false; c->visible = false; }
        else node->takeChild(i);
    }
}

} // namespace

qint64 materialise(Node *node, Document &doc, qint64 above) {
    if (!node) return 1;
    if (node->isLiveBlend()) {
        auto expanded = LiveBlend::expandChildren(node, &doc);
        node->children.clear();
        node->blendSpec = BlendSpec();
        node->liveBlendCache.reset();
        for (auto &ch : expanded) node->appendChild(std::move(ch));
    }
    if (!node->isRepeat()) return 1;
    const qint64 count = LiveRepeat::instanceCount(node);
    if (above * count > LiveRepeat::kInstanceBudget) {
        node->repeat = RepeatSpec();
        return 1;
    }
    auto expanded = LiveRepeat::expandChildren(node, &doc, &doc.clips);
    node->children.clear();
    node->repeat = RepeatSpec();
    for (auto &ch : expanded) node->appendChild(std::move(ch));
    return count;
}

void dropGuides(Document &doc) {
    QSet<QString> textPaths;
    collectTextPaths(doc.root(), textPaths);
    for (const auto &def : doc.symbols) if (def.content) collectTextPaths(def.content.get(), textPaths);
    for (const auto &def : doc.patterns) if (def.content) collectTextPaths(def.content.get(), textPaths);
    for (const auto &def : doc.clips) if (def.content) collectTextPaths(def.content.get(), textPaths);
    dropGuidesIn(doc.root(), textPaths);
    for (const auto &def : doc.symbols) if (def.content) dropGuidesIn(def.content.get(), textPaths);
}

bool needsExpansion(const Document &doc) {
    if (doc.root() && liveInTree(doc.root())) return true;
    for (const auto &def : doc.symbols) if (def.content && liveInTree(def.content.get())) return true;
    return false;
}

std::unique_ptr<Document> expandedCopy(const Document &doc) {
    DocumentSnapshot snapshot(doc, {});
    while (!snapshot.step()) {}
    if (!snapshot.error().isEmpty()) return nullptr;
    auto copy = snapshot.take();
    if (!copy || !copy->root()) return nullptr;
    materialiseTree(copy->root(), *copy, 1);
    for (const auto &def : copy->symbols) if (def.content) materialiseTree(def.content.get(), *copy, 1);
    dropGuides(*copy);
    // A caller asks for a copy while one is needed, so a copy that still
    // needs one (a definition whose own top node is live) must not go back.
    if (needsExpansion(*copy)) return nullptr;
    return copy;
}

} // namespace LiveObjects
