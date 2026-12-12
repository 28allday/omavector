#include "tracer.h"
#include "pathdata.h"
#include <QHash>
#include <QPoint>
#include <QVector>
#include <algorithm>
#include <cmath>
#include <random>

namespace {

struct Rgb { qreal r = 0, g = 0, b = 0; };
qreal dist2(const Rgb &a, const Rgb &b) { return (a.r - b.r) * (a.r - b.r) + (a.g - b.g) * (a.g - b.g) + (a.b - b.b) * (a.b - b.b); }
Rgb rgbOf(QRgb p) { return {qreal(qRed(p)), qreal(qGreen(p)), qreal(qBlue(p))}; }

// k-means on a sample of the opaque pixels, seeded evenly along luminance.
QList<Rgb> palette(const QImage &img, int k) {
    QList<Rgb> samples;
    std::mt19937 rng(7);
    const int step = std::max(1, img.width() * img.height() / 6000);
    for (int y = 0; y < img.height(); ++y) {
        const QRgb *row = reinterpret_cast<const QRgb *>(img.constScanLine(y));
        for (int x = (y * 7) % step; x < img.width(); x += step) if (qAlpha(row[x]) >= 128) samples << rgbOf(row[x]);
    }
    if (samples.isEmpty()) return {};
    std::sort(samples.begin(), samples.end(), [](const Rgb &a, const Rgb &b) { return 0.3 * a.r + 0.59 * a.g + 0.11 * a.b < 0.3 * b.r + 0.59 * b.g + 0.11 * b.b; });
    k = std::clamp(k, 1, int(samples.size()));
    QList<Rgb> centres;
    for (int i = 0; i < k; ++i) centres << samples[std::min(int(samples.size()) - 1, int((i + 0.5) * samples.size() / k))];
    QVector<int> assign(samples.size(), 0);
    for (int iter = 0; iter < 12; ++iter) {
        bool moved = false;
        for (int i = 0; i < samples.size(); ++i) {
            int best = 0; qreal bd = dist2(samples[i], centres[0]);
            for (int c = 1; c < centres.size(); ++c) { const qreal d = dist2(samples[i], centres[c]); if (d < bd) { bd = d; best = c; } }
            if (assign[i] != best) { assign[i] = best; moved = true; }
        }
        QList<Rgb> sums(centres.size()); QVector<int> counts(centres.size(), 0);
        for (int i = 0; i < samples.size(); ++i) { Rgb &s = sums[assign[i]]; s.r += samples[i].r; s.g += samples[i].g; s.b += samples[i].b; ++counts[assign[i]]; }
        for (int c = 0; c < centres.size(); ++c) if (counts[c]) centres[c] = {sums[c].r / counts[c], sums[c].g / counts[c], sums[c].b / counts[c]};
        if (!moved) break;
    }
    // Drop centres nobody uses, and near-duplicates.
    QList<Rgb> out;
    for (int c = 0; c < centres.size(); ++c) {
        bool dup = false;
        for (const Rgb &o : out) if (dist2(o, centres[c]) < 36) dup = true;
        if (!dup) out << centres[c];
    }
    return out;
}

// Pixel-edge loops around every filled cell of `mask`, filled on the
// left of the walk. Corners are integer grid points.
QList<QList<QPoint>> loops(const QVector<quint8> &mask, int w, int h) {
    auto filled = [&](int x, int y) { return x >= 0 && y >= 0 && x < w && y < h && mask[y * w + x]; };
    struct Edge { QPoint a, b; bool used = false; };
    QList<Edge> edges;
    QHash<qint64, QList<int>> from;
    auto key = [](const QPoint &p) { return qint64(p.x()) * 1000003 + p.y(); };
    auto add = [&](const QPoint &a, const QPoint &b) { from[key(a)] << edges.size(); edges << Edge{a, b}; };
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        if (!filled(x, y)) continue;
        if (!filled(x, y - 1)) add(QPoint(x + 1, y), QPoint(x, y));           // top, going left
        if (!filled(x - 1, y)) add(QPoint(x, y), QPoint(x, y + 1));           // left, going down
        if (!filled(x, y + 1)) add(QPoint(x, y + 1), QPoint(x + 1, y + 1));   // bottom, going right
        if (!filled(x + 1, y)) add(QPoint(x + 1, y + 1), QPoint(x + 1, y));   // right, going up
    }
    QList<QList<QPoint>> out;
    for (int start = 0; start < edges.size(); ++start) {
        if (edges[start].used) continue;
        QList<QPoint> loop;
        int cur = start;
        int guard = 0;
        while (!edges[cur].used && guard++ < edges.size() + 2) {
            edges[cur].used = true;
            loop << edges[cur].a;
            const QPoint at = edges[cur].b;
            const QPoint dir = edges[cur].b - edges[cur].a;
            const QList<int> next = from.value(key(at));
            int pick = -1;
            // At a saddle (two ways out) turn left, so loops never cross.
            for (int e : next) if (!edges[e].used) { const QPoint d2 = edges[e].b - edges[e].a; const int cross = dir.x() * d2.y() - dir.y() * d2.x(); if (pick < 0 || cross < 0) pick = e; }
            if (pick < 0) break;
            cur = pick;
        }
        if (loop.size() >= 4) out << loop;
    }
    return out;
}

qreal loopArea(const QList<QPoint> &l) {
    qreal a = 0;
    for (int i = 0; i < l.size(); ++i) { const QPoint &p = l[i], &q = l[(i + 1) % l.size()]; a += qreal(p.x()) * q.y() - qreal(q.x()) * p.y(); }
    return std::abs(a) / 2;
}

// Collinear run removal: a staircase of unit steps keeps only its corners.
QList<QPointF> compact(const QList<QPoint> &l) {
    QList<QPointF> out;
    for (int i = 0; i < l.size(); ++i) {
        const QPoint prev = l[(i + l.size() - 1) % l.size()], cur = l[i], next = l[(i + 1) % l.size()];
        const QPoint d1 = cur - prev, d2 = next - cur;
        if (d1.x() * d2.y() - d1.y() * d2.x() != 0) out << QPointF(cur);
    }
    return out;
}

// Douglas–Peucker on an open run of points.
void dpRun(const QList<QPointF> &pts, int a, int b, qreal tol, QVector<bool> &keep) {
    if (b - a < 2) return;
    const QPointF p = pts[a], q = pts[b];
    const qreal len = QLineF(p, q).length();
    int far = -1; qreal fd = tol;
    for (int i = a + 1; i < b; ++i) {
        const qreal d = len > 1e-9 ? std::abs((q.x() - p.x()) * (p.y() - pts[i].y()) - (p.x() - pts[i].x()) * (q.y() - p.y())) / len : QLineF(p, pts[i]).length();
        if (d > fd) { fd = d; far = i; }
    }
    if (far < 0) return;
    keep[far] = true;
    dpRun(pts, a, far, tol, keep);
    dpRun(pts, far, b, tol, keep);
}

// A closed loop simplified with `tol`, split at its two farthest points so
// the ends are real features, not the arbitrary first pixel.
QList<QPointF> simplifyLoop(const QList<QPointF> &in, qreal tol) {
    if (in.size() < 4) return in;
    int a = 0, b = in.size() / 2; qreal best = -1;
    const int stride = std::max(1, int(in.size() / 64));
    for (int i = 0; i < in.size(); i += stride) for (int j = i + 1; j < in.size(); j += stride) { const qreal d = QLineF(in[i], in[j]).length(); if (d > best) { best = d; a = i; b = j; } }
    QList<QPointF> pts;
    for (int i = 0; i < in.size(); ++i) pts << in[(a + i) % in.size()];
    const int mid = (b - a + in.size()) % in.size();
    QVector<bool> keep(pts.size(), false);
    keep[0] = true; keep[mid] = true;
    dpRun(pts, 0, mid, tol, keep);
    QList<QPointF> closed = pts; closed << pts[0];
    QVector<bool> keep2(closed.size(), false);
    dpRun(closed, mid, closed.size() - 1, tol, keep2);
    QList<QPointF> out;
    for (int i = 0; i < pts.size(); ++i) if (keep[i] || (i < keep2.size() && keep2[i])) out << pts[i];
    return out;
}

// Anchors through the simplified loop: a gentle turn is a smooth anchor
// with Catmull–Rom handles, a sharp one stays a corner.
PathData fitLoop(const QList<QPointF> &pts, qreal smoothing) {
    SubPath sp; sp.closed = true;
    const int n = pts.size();
    for (int i = 0; i < n; ++i) {
        const QPointF prev = pts[(i + n - 1) % n], cur = pts[i], next = pts[(i + 1) % n];
        Anchor a = Anchor::at(cur);
        const QPointF d1 = cur - prev, d2 = next - cur;
        const qreal l1 = std::hypot(d1.x(), d1.y()), l2 = std::hypot(d2.x(), d2.y());
        if (smoothing > 0.05 && l1 > 0 && l2 > 0) {
            const qreal cosA = (d1.x() * d2.x() + d1.y() * d2.y()) / (l1 * l2);
            if (cosA > 0.5) {   // turns under 60° are curves
                QPointF tan = (next - prev) * 0.5;
                const qreal lt = std::hypot(tan.x(), tan.y());
                const qreal limit = std::min(l1, l2) * 0.5;
                if (lt > limit && lt > 0) tan *= limit / lt;
                a.out = cur + tan / 3.0; a.in = cur - tan / 3.0; a.type = Anchor::Smooth;
            }
        }
        sp.anchors << a;
    }
    PathData pd; pd.subs << sp; return pd;
}

} // namespace

Tracer::Result Tracer::trace(const QImage &source, const Options &o) {
    Result r;
    if (source.isNull()) return r;
    QImage img = source.convertToFormat(QImage::Format_ARGB32);
    const int maxSide = std::clamp(o.maxSide, 32, 4096);
    if (std::max(img.width(), img.height()) > maxSide) img = img.scaled(maxSide, maxSide, Qt::KeepAspectRatio, Qt::SmoothTransformation).convertToFormat(QImage::Format_ARGB32);
    const int w = img.width(), h = img.height();
    r.traced = img.size();
    const qreal sx = qreal(source.width()) / w, sy = qreal(source.height()) / h;

    // Classes: one per palette colour, or ink/paper.
    QList<Rgb> pal;
    QVector<int> label(w * h, -1);
    if (o.mono || o.centerline) {
        pal << Rgb{0, 0, 0};
        for (int y = 0; y < h; ++y) { const QRgb *row = reinterpret_cast<const QRgb *>(img.constScanLine(y)); for (int x = 0; x < w; ++x) if (qAlpha(row[x]) >= 128 && qGray(row[x]) < o.threshold) label[y * w + x] = 0; }
        if (o.centerline) {
            // Morphological thinning (Zhang-Suen iterations) to extract clean 1px centerlines for line art.
            QVector<quint8> skel(w * h, 0);
            for (int i = 0; i < w * h; ++i) skel[i] = label[i] == 0 ? 1 : 0;
            auto at = [&](int x, int y) -> quint8 { return (x >= 0 && x < w && y >= 0 && y < h) ? skel[y * w + x] : 0; };
            for (int iter = 0; iter < 16; ++iter) {
                bool changed = false;
                for (int step = 0; step < 2; ++step) {
                    QVector<int> drop;
                    for (int y = 1; y < h - 1; ++y) {
                        for (int x = 1; x < w - 1; ++x) {
                            if (!at(x, y)) continue;
                            const quint8 p2 = at(x, y - 1), p3 = at(x + 1, y - 1), p4 = at(x + 1, y), p5 = at(x + 1, y + 1);
                            const quint8 p6 = at(x, y + 1), p7 = at(x - 1, y + 1), p8 = at(x - 1, y), p9 = at(x - 1, y - 1);
                            const int B = p2 + p3 + p4 + p5 + p6 + p7 + p8 + p9;
                            if (B < 2 || B > 6) continue;
                            const int A = (!p2 && p3) + (!p3 && p4) + (!p4 && p5) + (!p5 && p6)
                                        + (!p6 && p7) + (!p7 && p8) + (!p8 && p9) + (!p9 && p2);
                            if (A != 1) continue;
                            const bool c1 = step == 0 ? (p2 * p4 * p6 == 0) : (p2 * p4 * p8 == 0);
                            const bool c2 = step == 0 ? (p4 * p6 * p8 == 0) : (p2 * p6 * p8 == 0);
                            if (c1 && c2) drop << (y * w + x);
                        }
                    }
                    if (!drop.isEmpty()) { changed = true; for (int idx : drop) skel[idx] = 0; }
                }
                if (!changed) break;
            }
            // Only adopt thinned skeleton if non-empty (tiny 1px regions stay intact).
            int kept = 0; for (quint8 v : skel) kept += v;
            if (kept > 0) for (int i = 0; i < w * h; ++i) label[i] = skel[i] ? 0 : -1;
        }
    } else {
        pal = palette(img, std::clamp(o.colors, 2, 32));
        for (int y = 0; y < h; ++y) {
            const QRgb *row = reinterpret_cast<const QRgb *>(img.constScanLine(y));
            for (int x = 0; x < w; ++x) {
                if (qAlpha(row[x]) < 128) continue;
                const Rgb c = rgbOf(row[x]);
                int best = 0; qreal bd = dist2(c, pal[0]);
                for (int k = 1; k < pal.size(); ++k) { const qreal d = dist2(c, pal[k]); if (d < bd) { bd = d; best = k; } }
                label[y * w + x] = best;
            }
        }
    }
    r.colorsUsed = pal.size();
    // Biggest colour first: it is the background the others stack on.
    QVector<int> counts(pal.size(), 0);
    for (int v : label) if (v >= 0) ++counts[v];
    QList<int> order;
    for (int k = 0; k < pal.size(); ++k) if (counts[k] > 0) order << k;
    std::sort(order.begin(), order.end(), [&](int a, int b) { return counts[a] > counts[b]; });
    QVector<int> rank(pal.size(), 0);
    for (int i = 0; i < order.size(); ++i) rank[order[i]] = i;

    for (int i = 0; i < order.size(); ++i) {
        const int k = order[i];
        QVector<quint8> mask(w * h, 0);
        for (int p = 0; p < w * h; ++p) { const int v = label[p]; if (v < 0) continue; mask[p] = o.stacked ? (rank[v] >= i) : (v == k); }
        if (o.stacked) {
            // Later colours only ride along where they touch this one, so the
            // layer hides the seam under its neighbours but stays its own shape.
            QVector<quint8> keep(w * h, 0);
            QVector<int> stack;
            for (int p = 0; p < w * h; ++p) {
                if (!mask[p] || keep[p] || label[p] != k) continue;
                stack.clear(); stack << p; keep[p] = 1;
                while (!stack.isEmpty()) {
                    const int q = stack.takeLast();
                    const int x = q % w, y = q / w;
                    const int nb[4] = {x > 0 ? q - 1 : -1, x + 1 < w ? q + 1 : -1, y > 0 ? q - w : -1, y + 1 < h ? q + w : -1};
                    for (int n : nb) if (n >= 0 && mask[n] && !keep[n]) { keep[n] = 1; stack << n; }
                }
            }
            mask = keep;
        }
        QPainterPath path;
        path.setFillRule(Qt::OddEvenFill);
        qreal area = 0;
        const qreal minArea = o.centerline ? 0.5 : o.speckle;
        const qreal tol = o.centerline ? 0.25 : std::max<qreal>(0.5, o.smoothing);
        const qreal fitSmooth = o.centerline ? std::min<qreal>(0.35, o.smoothing) : o.smoothing;
        for (const QList<QPoint> &loop : loops(mask, w, h)) {
            const qreal a = loopArea(loop);
            if (a < minArea) continue;
            area += a;
            const QList<QPointF> pts = simplifyLoop(compact(loop), tol);
            if (pts.size() < 3) continue;
            PathData pd = fitLoop(pts, fitSmooth);
            if (pd.anchorCount() < 3) continue;
            QPainterPath one = pd.toPainterPath();
            one.setFillRule(Qt::OddEvenFill);
            path.addPath(one);
        }
        if (path.isEmpty()) continue;
        QTransform back; back.scale(sx, sy);
        Shape s;
        s.color = QColor(int(std::lround(pal[k].r)), int(std::lround(pal[k].g)), int(std::lround(pal[k].b)));
        if (o.ignoreWhite && s.color.red() > 245 && s.color.green() > 245 && s.color.blue() > 245) continue;
        s.path = back.map(path);
        s.path.setFillRule(Qt::OddEvenFill);
        s.area = area * sx * sy;
        r.shapes << s;
    }
    return r;
}
