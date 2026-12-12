#include "skiapath.h"
#include <cmath>
#include <QCache>
#include <cstring>
#include <vector>

#ifdef HAVE_SKIA
#include "include/core/SkPath.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkPathTypes.h"
#include "include/core/SkPathUtils.h"
#include "include/core/SkPaint.h"
#include "include/effects/SkDashPathEffect.h"
#include "include/pathops/SkPathOps.h"

SkPath skPathFrom(const QPainterPath &path, const QList<bool> &closedContours) {
    struct Entry { QPainterPath source; QList<bool> closedContours; SkPath path; };
    static thread_local QCache<quint64, Entry> cache(32 * 1024);
    quint64 key = 14695981039346656037ull;
    const auto add = [&](quint64 value) { key ^= value; key *= 1099511628211ull; };
    add(path.fillRule());
    add(closedContours.size());
    for (bool closed : closedContours) add(closed);
    for (int i=0; i<path.elementCount(); ++i) {
        const auto e = path.elementAt(i); quint64 x, y;
        static_assert(sizeof(e.x) == sizeof(x));
        std::memcpy(&x, &e.x, sizeof(x)); std::memcpy(&y, &e.y, sizeof(y));
        add(x); add(y); add(e.type);
    }
    // Equality confirms the hash, including collisions. Reusing SkPath's
    // generation ID lets Ganesh retain tessellation and coverage resources.
    if (const auto *entry = cache.object(key); entry && entry->source == path && entry->closedContours == closedContours) return entry->path;
    SkPathBuilder b;
    b.setFillType(path.fillRule() == Qt::WindingFill ? SkPathFillType::kWinding : SkPathFillType::kEvenOdd);
    const int n = path.elementCount();
    QPointF start;
    bool open = false;
    int contour = -1;
    const auto closes = [&] { return closedContours.isEmpty() || closedContours.value(contour); };
    auto atStart = [&](qreal x, qreal y) { return std::abs(x - start.x()) < 1e-9 && std::abs(y - start.y()) < 1e-9; };
    auto lastOfSub = [&](int i) { return i + 1 == n || path.elementAt(i + 1).type == QPainterPath::MoveToElement; };
    for (int i = 0; i < n; ++i) {
        const QPainterPath::Element &e = path.elementAt(i);
        switch (e.type) {
        case QPainterPath::MoveToElement:
            ++contour;
            start = QPointF(e.x, e.y);
            b.moveTo(e.x, e.y);
            open = true;
            break;
        case QPainterPath::LineToElement:
            if (lastOfSub(i) && open && closes() && atStart(e.x, e.y)) { b.close(); open = false; }
            else b.lineTo(e.x, e.y);
            break;
        case QPainterPath::CurveToElement: {
            if (i + 2 >= n) break;
            const QPainterPath::Element &c1 = path.elementAt(i + 1), &c2 = path.elementAt(i + 2);
            b.cubicTo(e.x, e.y, c1.x, c1.y, c2.x, c2.y);
            i += 2;
            if (lastOfSub(i) && open && closes() && atStart(c2.x, c2.y)) { b.close(); open = false; }
            break;
        }
        case QPainterPath::CurveToDataElement:
            break;
        }
    }
    auto result = b.detach();
    const qsizetype bytes = path.elementCount()*sizeof(QPainterPath::Element) + result.approximateBytesUsed();
    if (bytes < 32*1024*1024) cache.insert(key, new Entry{path, closedContours, result}, int(std::max<qsizetype>(1, bytes/1024)));
    return result;
}

QPainterPath qtPathFrom(const SkPath &path) {
    QPainterPath out;
    out.setFillRule(SkPathFillType_IsEvenOdd(path.getFillType()) ? Qt::OddEvenFill : Qt::WindingFill);
    SkPath::Iter it(path, false);
    SkPoint pts[4];
    SkPoint cur = {0, 0};
    for (SkPath::Verb v = it.next(pts); v != SkPath::kDone_Verb; v = it.next(pts)) {
        switch (v) {
        case SkPath::kMove_Verb: out.moveTo(pts[0].x(), pts[0].y()); cur = pts[0]; break;
        case SkPath::kLine_Verb: out.lineTo(pts[1].x(), pts[1].y()); cur = pts[1]; break;
        case SkPath::kQuad_Verb: {
            // Degree elevation: the same curve as a cubic.
            const QPointF p0(cur.x(), cur.y()), p1(pts[1].x(), pts[1].y()), p2(pts[2].x(), pts[2].y());
            out.cubicTo(p0 + (p1 - p0) * (2.0 / 3.0), p2 + (p1 - p2) * (2.0 / 3.0), p2);
            cur = pts[2];
            break;
        }
        case SkPath::kConic_Verb: {
            SkPoint q[1 + 2 * 4];
            const int count = SkPath::ConvertConicToQuads(pts[0], pts[1], pts[2], it.conicWeight(), q, 2);
            for (int k = 0; k < count; ++k) {
                const QPointF p0(q[2 * k].x(), q[2 * k].y()), p1(q[2 * k + 1].x(), q[2 * k + 1].y()), p2(q[2 * k + 2].x(), q[2 * k + 2].y());
                out.cubicTo(p0 + (p1 - p0) * (2.0 / 3.0), p2 + (p1 - p2) * (2.0 / 3.0), p2);
            }
            cur = pts[2];
            break;
        }
        case SkPath::kCubic_Verb: out.cubicTo(pts[1].x(), pts[1].y(), pts[2].x(), pts[2].y(), pts[3].x(), pts[3].y()); cur = pts[3]; break;
        case SkPath::kClose_Verb: out.closeSubpath(); break;
        default: break;
        }
    }
    return out;
}

bool SkiaPath::available() { return true; }

QPainterPath SkiaPath::strokeOutline(const QPainterPath &path, const StrokeStyle &stroke, bool *ok, const QList<bool> &closedContours) {
    SkPaint paint;
    paint.setStyle(SkPaint::kStroke_Style);
    paint.setStrokeWidth(float(std::max<qreal>(stroke.width, .01)));
    paint.setStrokeCap(stroke.cap==Qt::RoundCap ? SkPaint::kRound_Cap : stroke.cap==Qt::SquareCap ? SkPaint::kSquare_Cap : SkPaint::kButt_Cap);
    paint.setStrokeJoin(stroke.join==Qt::RoundJoin ? SkPaint::kRound_Join : stroke.join==Qt::BevelJoin ? SkPaint::kBevel_Join : SkPaint::kMiter_Join);
    paint.setStrokeMiter(float(std::max<qreal>(stroke.miter,1)));
    if (!stroke.dash.isEmpty()) {
        std::vector<SkScalar> intervals;
        for (qreal v:stroke.dash) intervals.push_back(float(std::max<qreal>(v,.01)));
        if (intervals.size()%2) { const auto copy=intervals; intervals.insert(intervals.end(),copy.begin(),copy.end()); }
        auto effect=SkDashPathEffect::Make(SkSpan<const SkScalar>(intervals.data(),intervals.size()),float(stroke.dashOffset));
        if (!effect) { if(ok)*ok=false; return {}; }
        paint.setPathEffect(std::move(effect));
    }
    bool filled=false;
    const auto outline=skpathutils::FillPathWithPaint(skPathFrom(path,closedContours),paint,&filled);
    if(ok)*ok=filled;
    return filled ? qtPathFrom(outline) : QPainterPath();
}

QPainterPath SkiaPath::boolean(Geometry::BoolOp op, const QPainterPath &back, const QPainterPath &front, bool *ok) {
    SkPathOp sop = kUnion_SkPathOp;
    switch (op) {
    case Geometry::BoolOp::Unite: sop = kUnion_SkPathOp; break;
    case Geometry::BoolOp::MinusFront: sop = kDifference_SkPathOp; break;
    case Geometry::BoolOp::Intersect: sop = kIntersect_SkPathOp; break;
    case Geometry::BoolOp::Exclude: sop = kXOR_SkPathOp; break;
    }
    std::optional<SkPath> r = Op(skPathFrom(back), skPathFrom(front), sop);
    if (ok) *ok = r.has_value();
    return r ? qtPathFrom(*r) : QPainterPath();
}

QPainterPath SkiaPath::simplify(const QPainterPath &path, bool *ok) {
    std::optional<SkPath> r = Simplify(skPathFrom(path));
    if (ok) *ok = r.has_value();
    return r ? qtPathFrom(*r) : QPainterPath();
}

#else

bool SkiaPath::available() { return false; }
QPainterPath SkiaPath::strokeOutline(const QPainterPath &, const StrokeStyle &, bool *ok, const QList<bool> &) { if (ok) *ok=false; return {}; }
QPainterPath SkiaPath::boolean(Geometry::BoolOp, const QPainterPath &, const QPainterPath &, bool *ok) { if (ok) *ok = false; return QPainterPath(); }
QPainterPath SkiaPath::simplify(const QPainterPath &, bool *ok) { if (ok) *ok = false; return QPainterPath(); }

#endif
