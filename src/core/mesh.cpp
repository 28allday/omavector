#include "mesh.h"
#include "readbudget.h"
#include <QPainter>
#include <QCryptographicHash>
#include <QDataStream>
#include <QIODevice>
#include <QLineF>
#include <limits>
#include <algorithm>
#include <cmath>
#include <memory>
#include <QScopeGuard>
#include <QSemaphore>
#include <QThread>
#include <QThreadPool>
#include <QVarLengthArray>
#include <exception>
#include <mutex>
#include <stdexcept>

namespace {

QPointF cubicAt(const QPointF c[4], qreal t) {
    const qreal mt = 1 - t;
    return c[0] * (mt * mt * mt) + c[1] * (3 * mt * mt * t) + c[2] * (3 * mt * t * t) + c[3] * (t * t * t);
}

// De Casteljau: the two halves of a cubic split at t.
void splitCubic(const QPointF c[4], qreal t, QPointF left[4], QPointF right[4]) {
    const QPointF p01 = c[0] + (c[1] - c[0]) * t, p12 = c[1] + (c[2] - c[1]) * t, p23 = c[2] + (c[3] - c[2]) * t;
    const QPointF p012 = p01 + (p12 - p01) * t, p123 = p12 + (p23 - p12) * t;
    const QPointF m = p012 + (p123 - p012) * t;
    left[0] = c[0]; left[1] = p01; left[2] = p012; left[3] = m;
    right[0] = m; right[1] = p123; right[2] = p23; right[3] = c[3];
}

// The cubic through four points sampled at t = 0, 1/3, 2/3, 1.
void cubicThrough(const QPointF &p0, const QPointF &pa, const QPointF &pb, const QPointF &p3, QPointF out[4]) {
    out[0] = p0;
    out[1] = (p0 * -5.0 + pa * 18.0 - pb * 9.0 + p3 * 2.0) / 6.0;
    out[2] = (p0 * 2.0 - pa * 9.0 + pb * 18.0 - p3 * 5.0) / 6.0;
    out[3] = p3;
}

QColor lerp(const QColor &a, const QColor &b, qreal t) {
    return QColor::fromRgbF(a.redF() + (b.redF() - a.redF()) * t, a.greenF() + (b.greenF() - a.greenF()) * t,
                            a.blueF() + (b.blueF() - a.blueF()) * t, a.alphaF() + (b.alphaF() - a.alphaF()) * t);
}

struct RasterVertex { qreal x, y; float c[4]; };   // premultiplied rgba

QThreadPool &meshPool() {
    static auto pool = [] {
        auto p = std::make_unique<QThreadPool>();
        p->setMaxThreadCount(std::clamp(QThread::idealThreadCount() - 1, 1, 31));
        return p;
    }();
    return *pool;
}

template<class Work>
void runMeshRange(int total, int minUnits, const Work &work) {
    if (total <= 0) return;
    const int workers = QThread::idealThreadCount() < 2 || total < minUnits
        ? 1 : std::min({std::clamp(QThread::idealThreadCount(), 1, 32), total});
    if (workers < 2) { work(0, total); return; }
    QSemaphore complete;
    std::exception_ptr failure;
    std::mutex failureMutex;
    const auto run = [&](int band) {
        const int begin = total * band / workers;
        const int end = total * (band + 1) / workers;
        try { if (begin < end) work(begin, end); }
        catch (...) { std::lock_guard lock(failureMutex); if (!failure) failure = std::current_exception(); }
    };
    for (int i = 1; i < workers; ++i) meshPool().start([&, i] { run(i); complete.release(); });
    run(0);
    complete.acquire(workers - 1);
    if (failure) std::rethrow_exception(failure);
}

void gouraudFast(uchar *bits, qsizetype bpl, int w, int h, bool floating,
                 const RasterVertex &a, const RasterVertex &b, const RasterVertex &c, bool strictCoverage = false) {
    const int x0 = std::max(0, int(std::floor(std::min({a.x, b.x, c.x}))));
    const int x1 = std::min(w - 1, int(std::ceil(std::max({a.x, b.x, c.x}))));
    const int y0 = std::max(0, int(std::floor(std::min({a.y, b.y, c.y}))));
    const int y1 = std::min(h - 1, int(std::ceil(std::max({a.y, b.y, c.y}))));
    if (x0 > x1 || y0 > y1) return;
    const qreal area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (std::abs(area) < 1e-12) return;
    const qreal inv = 1.0 / area;
    // A little slack on the edges so neighbouring triangles overlap instead of leaving a seam.
    const qreal eps = strictCoverage ? -1e-7 : -0.002;
    const qreal dw0dx = (b.y - c.y) * inv;
    const qreal dw1dx = (c.y - a.y) * inv;
    const qreal px0 = x0 + 0.5;
    if (floating) {
        for (int y = y0; y <= y1; ++y) {
            float *floatRow = reinterpret_cast<float *>(bits + qsizetype(y) * bpl);
            const qreal py = y + 0.5;
            qreal w0 = ((b.x - px0) * (c.y - py) - (b.y - py) * (c.x - px0)) * inv;
            qreal w1 = ((c.x - px0) * (a.y - py) - (c.y - py) * (a.x - px0)) * inv;
            for (int x = x0; x <= x1; ++x, w0 += dw0dx, w1 += dw1dx) {
                const qreal w2 = 1.0 - w0 - w1;
                if (w0 < eps || w1 < eps || w2 < eps) continue;
                const float fw0 = float(std::clamp<qreal>(w0, 0.0, 1.0));
                const float fw1 = float(std::clamp<qreal>(w1, 0.0, 1.0));
                const float fw2 = float(std::clamp<qreal>(w2, 0.0, 1.0));
                float *dst = floatRow + 4 * x;
                dst[0] = std::clamp(a.c[0] * fw0 + b.c[0] * fw1 + c.c[0] * fw2, 0.f, 1.f);
                dst[1] = std::clamp(a.c[1] * fw0 + b.c[1] * fw1 + c.c[1] * fw2, 0.f, 1.f);
                dst[2] = std::clamp(a.c[2] * fw0 + b.c[2] * fw1 + c.c[2] * fw2, 0.f, 1.f);
                dst[3] = std::clamp(a.c[3] * fw0 + b.c[3] * fw1 + c.c[3] * fw2, 0.f, 1.f);
            }
        }
    } else {
        for (int y = y0; y <= y1; ++y) {
            QRgb *row = reinterpret_cast<QRgb *>(bits + qsizetype(y) * bpl);
            const qreal py = y + 0.5;
            qreal w0 = ((b.x - px0) * (c.y - py) - (b.y - py) * (c.x - px0)) * inv;
            qreal w1 = ((c.x - px0) * (a.y - py) - (c.y - py) * (a.x - px0)) * inv;
            for (int x = x0; x <= x1; ++x, w0 += dw0dx, w1 += dw1dx) {
                const qreal w2 = 1.0 - w0 - w1;
                if (w0 < eps || w1 < eps || w2 < eps) continue;
                const float fw0 = float(std::clamp<qreal>(w0, 0.0, 1.0));
                const float fw1 = float(std::clamp<qreal>(w1, 0.0, 1.0));
                const float fw2 = float(std::clamp<qreal>(w2, 0.0, 1.0));
                const float r = std::clamp(a.c[0] * fw0 + b.c[0] * fw1 + c.c[0] * fw2, 0.f, 1.f);
                const float g = std::clamp(a.c[1] * fw0 + b.c[1] * fw1 + c.c[1] * fw2, 0.f, 1.f);
                const float bl = std::clamp(a.c[2] * fw0 + b.c[2] * fw1 + c.c[2] * fw2, 0.f, 1.f);
                const float al = std::clamp(a.c[3] * fw0 + b.c[3] * fw1 + c.c[3] * fw2, 0.f, 1.f);
                row[x] = qRgba(int(r * 255.f + 0.5f), int(g * 255.f + 0.5f), int(bl * 255.f + 0.5f), int(al * 255.f + 0.5f));
            }
        }
    }
}

using Cubic = MeshGradient::Cubic;

qreal cubicLength(const Cubic &c) {
    qreal length = 0;
    QPointF last = c[0];
    for (int i = 1; i <= 16; ++i) { const QPointF p = cubicAt(c.data(), i / 16.0); length += QLineF(last, p).length(); last = p; }
    return length;
}

QList<Cubic> chainOf(const QPointF &from, const MeshGradient::Edge &e, const QPointF &to) {
    QList<Cubic> chain;
    QPointF start = from, handle = e.h1;
    for (int i = 0; i + 2 < e.via.size(); i += 3) { chain.append({start, handle, e.via[i], e.via[i + 1]}); start = e.via[i + 1]; handle = e.via[i + 2]; }
    chain.append({start, handle, e.h2, to});
    return chain;
}

MeshGradient::Edge edgeOf(const QList<Cubic> &chain) {
    MeshGradient::Edge e{chain.first()[1], chain.last()[2], {}};
    for (int i = 0; i + 1 < chain.size(); ++i) e.via << chain[i][2] << chain[i][3] << chain[i + 1][1];
    return e;
}

QList<Cubic> reversed(const QList<Cubic> &chain) {
    QList<Cubic> out;
    for (auto it = chain.crbegin(); it != chain.crend(); ++it) out.append({(*it)[3], (*it)[2], (*it)[1], (*it)[0]});
    return out;
}

// A mesh line from corner to corner. A chain of cubics shares the line's
// parameter by length, so an anchor point sits where the curve puts it.
struct Line {
    // Almost every imported patch edge is one cubic. Keep that cubic and
    // its parameter interval inline instead of allocating eight little arrays
    // whenever a four-edged surface is sampled.
    QVarLengthArray<Cubic, 1> chain;
    QVarLengthArray<qreal, 8> ends{0, 1}; // where each cubic starts and stops along the line
    qreal length = -1;                 // measured only when asked for
    explicit Line(const QList<Cubic> &c) : chain(c.cbegin(), c.cend()) { parameterize(); }
    Line(const MeshGradient &m, bool horizontal, int r, int c) {
        const auto &edge = horizontal ? m.hEdges[m.hEdgeIndex(r,c)] : m.vEdges[m.vEdgeIndex(r,c)];
        QPointF start = m.corner(r,c).pos, handle = edge.h1;
        for (int i = 0; i + 2 < edge.via.size(); i += 3) {
            chain.append(Cubic{start, handle, edge.via[i], edge.via[i+1]});
            start = edge.via[i+1]; handle = edge.via[i+2];
        }
        chain.append(Cubic{start, handle, edge.h2, m.corner(r + !horizontal, c + horizontal).pos});
        parameterize();
    }
    void parameterize() {
        if (chain.size() < 2) return;
        std::vector<qreal> lengths;
        qreal total = 0;
        for (const Cubic &cubic : chain) { lengths.push_back(cubicLength(cubic)); total += lengths.back(); }
        length = total;
        ends.assign(1, 0);
        for (size_t i = 0; i < lengths.size(); ++i) ends.push_back(total > 0 ? ends.back() + lengths[i] / total : qreal(i + 1) / lengths.size());
        ends.back() = 1;
    }
    // The cubic under t and t within it.
    int segment(qreal t, qreal *local, bool after = false) const {
        int i = 0;
        while (i + 1 < chain.size() && (after ? t >= ends[size_t(i) + 1] : t > ends[size_t(i) + 1])) ++i;
        const qreal span = ends[size_t(i) + 1] - ends[size_t(i)];
        *local = span > 0 ? std::clamp<qreal>((t - ends[size_t(i)]) / span, 0, 1) : 0;
        return i;
    }
    QPointF at(qreal t) const {
        if (chain.size() == 1) return cubicAt(chain.first().data(), t);
        qreal local = 0;
        const int i = segment(t, &local);
        return cubicAt(chain[i].data(), local);
    }
    qreal measured() {
        if (length < 0) length = cubicLength(chain.first());
        return length;
    }
    // How fast the line leaves its start / reaches its end per unit of t.
    qreal speed(bool start) const {
        const Cubic &c = start ? chain.first() : chain.last();
        const qreal span = start ? ends[1] : 1 - ends[ends.size() - 2];
        const qreal handle = start ? QLineF(c[0], c[1]).length() : QLineF(c[2], c[3]).length();
        return span > 0 ? 3 * handle / span : 0;
    }
    // The part between t0 and t1, as a chain of its own.
    QList<Cubic> part(qreal t0, qreal t1) const {
        qreal a = 0, b = 0;
        const int i = segment(t0, &a, true), j = segment(t1, &b);
        QList<Cubic> out;
        for (int k = i; k <= j; ++k) {
            Cubic c = chain[k];
            const qreal from = k == i ? a : 0, to = k == j ? b : 1;
            Cubic left, right;
            if (to < 1) { splitCubic(c.data(), to, left.data(), right.data()); c = left; }
            if (from > 0) { splitCubic(c.data(), to > 0 ? from / to : 0, left.data(), right.data()); c = right; }
            out.append(c);
        }
        return out;
    }
};

// A patch surface: ordinary Coons, or an explicitly retained tensor net.
struct Surface {
    Line top, bottom, left, right;
    QPointF p00, p10, p01, p11;
    bool tensor=false; MeshGradient::Tensor controls{};
    Surface(const MeshGradient &m, int r, int c)
        : top(m, true, r, c), bottom(m, true, r + 1, c), left(m, false, r, c), right(m, false, r, c + 1),
          p00(m.corner(r, c).pos), p10(m.corner(r, c + 1).pos), p01(m.corner(r + 1, c).pos), p11(m.corner(r + 1, c + 1).pos) {
        const auto stored=m.tensorInteriors.constFind(r*m.cols+c);
        if(stored!=m.tensorInteriors.cend() && m.cubicPatch(r,c)) {
            tensor=true; const auto &t=top.chain.first(), &b=bottom.chain.first(), &l=left.chain.first(), &q=right.chain.first();
            controls={t[0],t[1],t[2],t[3],l[1],(*stored)[0],(*stored)[1],q[1],l[2],(*stored)[2],(*stored)[3],q[2],b[0],b[1],b[2],b[3]};
        }
    }
    QPointF at(qreal u, qreal v) const {
        if(tensor) {
            const qreal a[4]={(1-u)*(1-u)*(1-u),3*u*(1-u)*(1-u),3*u*u*(1-u),u*u*u};
            const qreal b[4]={(1-v)*(1-v)*(1-v),3*v*(1-v)*(1-v),3*v*v*(1-v),v*v*v};
            QPointF value;for(int j=0;j<4;++j)for(int i=0;i<4;++i)value+=controls[j*4+i]*(a[i]*b[j]);return value;
        }
        return top.at(u) * (1 - v) + bottom.at(u) * v + left.at(v) * (1 - u) + right.at(v) * u
             - (p00 * ((1 - u) * (1 - v)) + p10 * (u * (1 - v)) + p01 * ((1 - u) * v) + p11 * (u * v));
    }
};

using Tensor = MeshGradient::Tensor;
std::array<QPointF,4> interiors(const Tensor &net) { return {net[5],net[6],net[9],net[10]}; }
std::pair<Tensor,Tensor> splitTensor(const Tensor &net,bool vertical,qreal t) {
    Tensor a{},b{};
    for(int k=0;k<4;++k) {
        QPointF line[4],left[4],right[4];
        for(int i=0;i<4;++i)line[i]=net[vertical?i*4+k:k*4+i];
        splitCubic(line,t,left,right);
        for(int i=0;i<4;++i){const int index=vertical?i*4+k:k*4+i;a[index]=left[i];b[index]=right[i];}
    }
    return {a,b};
}
Tensor tensorPart(Tensor net,qreal u0,qreal u1,qreal v0,qreal v1) {
    if(u1<1)net=splitTensor(net,false,u1).first;
    if(u0>0)net=splitTensor(net,false,u0/u1).second;
    if(v1<1)net=splitTensor(net,true,v1).first;
    if(v0>0)net=splitTensor(net,true,v0/v1).second;
    return net;
}
// A corner or either linked handle changes at most four adjacent patches.
// Retain their mixed derivatives without scanning or measuring unrelated edges.
std::array<QPointF,4> zeroTwistInteriors(const MeshGradient &m,int r,int c) {
    const auto &top=m.hEdges[m.hEdgeIndex(r,c)],&bottom=m.hEdges[m.hEdgeIndex(r+1,c)];
    const auto &left=m.vEdges[m.vEdgeIndex(r,c)],&right=m.vEdges[m.vEdgeIndex(r,c+1)];
    return {top.h1+left.h1-m.corner(r,c).pos,top.h2+right.h1-m.corner(r,c+1).pos,
            bottom.h1+left.h2-m.corner(r+1,c).pos,bottom.h2+right.h2-m.corner(r+1,c+1).pos};
}
using RetainedTwists=QList<std::pair<int,std::array<QPointF,4>>>;
RetainedTwists retainTensorDerivatives(const MeshGradient &mesh,int cornerRow,int cornerColumn) {
    RetainedTwists retained;
    for(int r=cornerRow-1;r<=cornerRow;++r)for(int c=cornerColumn-1;c<=cornerColumn;++c) {
        if(r<0 || r>=mesh.rows || c<0 || c>=mesh.cols)continue;
        const auto found=mesh.tensorInteriors.constFind(r*mesh.cols+c);
        if(found==mesh.tensorInteriors.cend())continue;
        auto twist=*found;const auto base=zeroTwistInteriors(mesh,r,c);
        for(int k=0;k<4;++k)twist[k]-=base[k];
        retained.append({r*mesh.cols+c,twist});
    }
    return retained;
}
void restoreTensorDerivatives(MeshGradient &mesh,const RetainedTwists &retained) {
    for(const auto &[key,twist]:retained) {
        auto controls=zeroTwistInteriors(mesh,key/mesh.cols,key%mesh.cols);
        for(int k=0;k<4;++k)controls[k]+=twist[k];
        mesh.tensorInteriors.insert(key,controls);
    }
}
// A merged patch is an intentional fit, like its refitted boundary edges.
// Solve its four interiors from four samples of the old pair while keeping
// the new boundaries fixed, instead of silently reverting to Coons geometry.
template<class Sample> std::array<QPointF,4> fitTensorInteriors(const MeshGradient &mesh,int r,int c,Sample sample) {
    Tensor net=mesh.tensorPatch(r,c);for(int k:{5,6,9,10})net[k]={};
    QPointF residual[2][2];
    for(int j=0;j<2;++j)for(int i=0;i<2;++i) {
        const qreal u=(i+1)/3.,v=(j+1)/3.;
        const qreal a[4]={(1-u)*(1-u)*(1-u),3*u*(1-u)*(1-u),3*u*u*(1-u),u*u*u};
        const qreal b[4]={(1-v)*(1-v)*(1-v),3*v*(1-v)*(1-v),3*v*v*(1-v),v*v*v};
        QPointF boundary;for(int y=0;y<4;++y)for(int x=0;x<4;++x)boundary+=net[y*4+x]*(a[x]*b[y]);
        residual[j][i]=sample(u,v)-boundary;
    }
    constexpr qreal inverse[2][2]={{3,-1.5},{-1.5,3}};
    std::array<QPointF,4> out{};
    for(int j=0;j<2;++j)for(int i=0;i<2;++i)for(int y=0;y<2;++y)for(int x=0;x<2;++x)out[j*2+i]+=residual[y][x]*(inverse[j][y]*inverse[i][x]);
    return out;
}

using Rgba = std::array<qreal, 4>;
Rgba rgba(const QColor &c) { return {c.redF(), c.greenF(), c.blueF(), c.alphaF()}; }

// Colour along a mesh line is a cubic through its corners, as Illustrator
// paints a mesh. At a corner the colour runs on with the average of the slopes either side, by distance,
// held to three times the gentler one; it levels off at a corner that is a
// peak or a dip, so no colour overshoots its corners. The first and the last
// corner of a line end on a parabola.
struct LineColor {
    const MeshGradient &m;
    bool horizontal;
    int line;   // the row (horizontal) or the column the line runs along
    int count() const { return horizontal ? m.cols : m.rows; }
    Rgba value(int k) const { return rgba(horizontal ? m.corner(line, k).color : m.corner(k, line).color); }
    Line edge(int k) const { return horizontal ? Line(m, true, line, k) : Line(m, false, k, line); }
    // The slope at corner k along edge j (j is k or k - 1), per unit of
    // that edge's own parameter.
    Rgba slope(int k, int j) const {
        const int n = count();
        Rgba out{};
        const Rgba here = value(k);
        if (k == 0 || k == n) {
            const int other = k == 0 ? 1 : n - 1;
            const Rgba there = value(other);
            if (n == 1) { for (int i = 0; i < 4; ++i) out[i] = (k == 0 ? there[i] - here[i] : here[i] - there[i]); return out; }
            const Rgba far = slope(other, j);
            for (int i = 0; i < 4; ++i) out[i] = 2 * (k == 0 ? there[i] - here[i] : here[i] - there[i]) - far[i];
            return out;
        }
        Line before = edge(k - 1), after = edge(k);
        const qreal a = before.measured(), b = after.measured();
        const Line &own = j == k ? after : before;
        const qreal speed = own.speed(j == k);
        if (!(a > 0) || !(b > 0)) return out;
        const Rgba previous = value(k - 1), next = value(k + 1);
        for (int i = 0; i < 4; ++i) {
            const qreal da = (here[i] - previous[i]) / a, db = (next[i] - here[i]) / b;
            if (da * db <= 0) continue;
            const qreal s = (da + db) / 2;
            out[i] = std::copysign(std::min({std::abs(s), 3 * std::abs(da), 3 * std::abs(db)}), s) * speed;
        }
        return out;
    }
};

// A patch's colour: bilinear, or the bicubic surface through its corners'
// colours and slopes.
struct Shade {
    std::unique_ptr<Shade> retained;
    MeshGradient::ColorDomain domain;
    QColor c00, c10, c01, c11;
    bool bicubic = false;
    Rgba v[4]{}, du[4]{}, dv[4]{};   // corners (0,0) (1,0) (0,1) (1,1): colour, slope along u, along v
    Shade(const MeshGradient &m, int r, int c)
        : c00(m.corner(r, c).color), c10(m.corner(r, c + 1).color), c01(m.corner(r + 1, c).color), c11(m.corner(r + 1, c + 1).color), bicubic(m.bicubic) {
        const auto &root=m.colorSource();
        if (&root!=&m) {
            domain=m.colorRoot->domains[r*m.cols+c];
            retained=std::make_unique<Shade>(root,domain.cell/root.cols,domain.cell%root.cols);
            return;
        }
        if (!bicubic) return;
        v[0] = rgba(c00); v[1] = rgba(c10); v[2] = rgba(c01); v[3] = rgba(c11);
        const LineColor topLine{m, true, r}, bottomLine{m, true, r + 1}, leftLine{m, false, c}, rightLine{m, false, c + 1};
        du[0] = topLine.slope(c, c); du[1] = topLine.slope(c + 1, c);
        du[2] = bottomLine.slope(c, c); du[3] = bottomLine.slope(c + 1, c);
        dv[0] = leftLine.slope(r, r); dv[2] = leftLine.slope(r + 1, r);
        dv[1] = rightLine.slope(r, r); dv[3] = rightLine.slope(r + 1, r);
    }
    // Every vertex in a column shares the two horizontal interpolations.
    // Keep their QColor rounding exactly as at(), but do it once per column.
    auto column(qreal u) const {
        const bool linear = !retained && !bicubic;
        const QColor top = linear ? lerp(c00, c10, u) : QColor();
        const QColor bottom = linear ? lerp(c01, c11, u) : QColor();
        return [this, u, linear, top, bottom](qreal v) {
            return linear ? lerp(top, bottom, v) : at(u, v);
        };
    }
    QColor at(qreal u, qreal t) const {
        if(retained)return retained->at(domain.u0+(domain.u1-domain.u0)*u,domain.v0+(domain.v1-domain.v0)*t);
        if (!bicubic) return lerp(lerp(c00, c10, u), lerp(c01, c11, u), t);
        const qreal h0u = 2 * u * u * u - 3 * u * u + 1, h1u = 3 * u * u - 2 * u * u * u, g0u = u * u * u - 2 * u * u + u, g1u = u * u * u - u * u;
        const qreal h0v = 2 * t * t * t - 3 * t * t + 1, h1v = 3 * t * t - 2 * t * t * t, g0v = t * t * t - 2 * t * t + t, g1v = t * t * t - t * t;
        qreal out[4];
        for (int i = 0; i < 4; ++i)
            out[i] = std::clamp<qreal>(h0u * h0v * v[0][i] + h1u * h0v * v[1][i] + h0u * h1v * v[2][i] + h1u * h1v * v[3][i]
                     + (g0u * du[0][i] + g1u * du[1][i]) * h0v + (g0u * du[2][i] + g1u * du[3][i]) * h1v
                     + (g0v * dv[0][i] + g1v * dv[2][i]) * h0u + (g0v * dv[1][i] + g1v * dv[3][i]) * h1u, 0, 1);
        return QColor::fromRgbF(out[0], out[1], out[2], out[3]);
    }
};

} // namespace

QList<Cubic> MeshGradient::hEdgeChain(int r, int c) const { return chainOf(corner(r, c).pos, hEdges[hEdgeIndex(r, c)], corner(r, c + 1).pos); }
QList<Cubic> MeshGradient::vEdgeChain(int r, int c) const { return chainOf(corner(r, c).pos, vEdges[vEdgeIndex(r, c)], corner(r + 1, c).pos); }

const MeshGradient &MeshGradient::colorSource() const {
    if (!colorRoot) return *this;
    if (colorRoot->colorRoot || colorRoot->domains.size()!=rows*cols || colorRoot->binding.size()!=corners.size()
        || colorRoot->bicubic!=bicubic)
        throw std::runtime_error("Invalid retained mesh colour field.");
    if (colorRoot->binding.constData()!=corners.constData()) {
        for (int i=0;i<corners.size();++i)
            if (colorRoot->binding[i].color!=corners[i].color)
                throw std::runtime_error("Mesh colours changed without updating their retained source field.");
    }
    return *colorRoot;
}
void MeshGradient::retainColorField() {
    if (colorRoot) { colorSource();return; }
    if (!isValid())return;
    if(qint64(rows)*cols>65536)throw std::runtime_error("The retained mesh colour lattice exceeds 65536 cells.");
    auto root=std::make_shared<ColorField>();
    static_cast<MeshGradient &>(*root)=*this;root->tensorInteriors.clear();
    root->domains.reserve(rows*cols);
    for(int i=0;i<rows*cols;++i)root->domains.append(ColorDomain{i,0,0,1,1});
    root->binding=corners;colorRoot=std::move(root);
}
void MeshGradient::rebuildColorField() {
    colorRoot.reset();
}
void MeshGradient::refreshColorCorners() {
    if (!colorRoot)return;
    for (int r=0;r<=rows;++r)for(int c=0;c<=cols;++c) {
        const int row=std::min(r,rows-1),column=std::min(c,cols-1);
        const auto d=colorRoot->domains[row*cols+column];
        corners[cornerIndex(r,c)].color=colorRoot->colorAt(d.cell/colorRoot->cols,d.cell%colorRoot->cols,
            c==cols?d.u1:d.u0,r==rows?d.v1:d.v0);
    }
    auto root=std::make_shared<ColorField>(*colorRoot);root->binding=corners;colorRoot=std::move(root);
}
void MeshGradient::mapColors(const std::function<QColor(const QColor &, int)> &map) {
    const auto &source=colorSource();
    if (&source==this) {
        for(int i=0;i<corners.size();++i)corners[i].color=map(corners[i].color,i);
        return;
    }
    auto root=std::make_shared<ColorField>(*colorRoot);
    for(int i=0;i<root->corners.size();++i)root->corners[i].color=map(root->corners[i].color,i);
    colorRoot=std::move(root);refreshColorCorners();
}
bool MeshGradient::sameColorField(const MeshGradient &other) const {
    if(bool(colorRoot)!=bool(other.colorRoot))return false;
    return !colorRoot || colorRoot==other.colorRoot
        || (colorRoot->domains==other.colorRoot->domains && *colorRoot==*other.colorRoot);
}

QByteArray MeshGradient::colorFieldData() const {
    if(!colorRoot)return {};
    const auto &root=colorSource();QByteArray out;QDataStream stream(&out,QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_0);
    stream<<quint32(0x4f564d43)<<quint16(1)<<qint32(root.rows)<<qint32(root.cols)<<root.bicubic;
    for(const auto &corner:root.corners)stream<<corner.pos<<corner.color;
    const auto edge=[&](const Edge &e){stream<<e.h1<<e.h2<<e.smoothStart<<e.smoothEnd<<qint32(e.via.size());for(const auto &point:e.via)stream<<point;};
    for(const auto &e:root.hEdges)edge(e);for(const auto &e:root.vEdges)edge(e);
    stream<<qint32(rows)<<qint32(cols);
    for(const auto &d:colorRoot->domains)stream<<qint32(d.cell)<<d.u0<<d.v0<<d.u1<<d.v1;
    for(const auto &corner:corners)stream<<corner.color;
    if(out.size()>16*1024*1024)throw std::runtime_error("The retained mesh colour data exceeds 16 MiB.");
    return out;
}
void MeshGradient::restoreColorField(const QByteArray &bytes) {
    const auto fail=[](){throw std::runtime_error("Invalid or stale retained mesh colour data.");};
    if(bytes.isEmpty() || bytes.size()>16*1024*1024 || !isValid())fail();
    QDataStream stream(bytes);stream.setVersion(QDataStream::Qt_6_0);
    quint32 magic=0;quint16 version=0;qint32 rr=0,cc=0;bool smooth=false;
    stream>>magic>>version>>rr>>cc>>smooth;
    if(magic!=0x4f564d43 || version!=1 || rr<=0 || cc<=0 || qint64(rr)*cc>65536 || smooth!=bicubic)fail();
    auto root=std::make_shared<ColorField>();root->rows=rr;root->cols=cc;root->bicubic=smooth;
    const auto validPoint=[&](QPointF point){if(!std::isfinite(point.x()) || !std::isfinite(point.y()) || std::abs(point.x())>1e12 || std::abs(point.y())>1e12)fail();};
    for(int i=0;i<(rr+1)*(cc+1);++i){ReadBudget::checkpoint();Corner corner;stream>>corner.pos>>corner.color;validPoint(corner.pos);if(!corner.color.isValid())fail();root->corners.append(corner);}
    qint64 totalAnchors=0;
    const auto edge=[&](){Edge e;qint32 count=0;stream>>e.h1>>e.h2>>e.smoothStart>>e.smoothEnd>>count;validPoint(e.h1);validPoint(e.h2);if(count<0 || count%3 || count>65536 || (totalAnchors+=count)>65536)fail();for(int i=0;i<count;++i){QPointF point;stream>>point;validPoint(point);e.via.append(point);}return e;};
    for(int i=0;i<(rr+1)*cc;++i){ReadBudget::checkpoint();root->hEdges.append(edge());}
    for(int i=0;i<rr*(cc+1);++i){ReadBudget::checkpoint();root->vEdges.append(edge());}
    qint32 savedRows=0,savedCols=0;stream>>savedRows>>savedCols;
    if(savedRows!=rows || savedCols!=cols || qint64(rows)*cols>65536)fail();
    QList<ColorDomain> domains;
    for(int i=0;i<rows*cols;++i){ReadBudget::checkpoint();ColorDomain d;qint32 cell;stream>>cell>>d.u0>>d.v0>>d.u1>>d.v1;d.cell=cell;
        if(cell<0 || cell>=rr*cc || !std::isfinite(d.u0) || !std::isfinite(d.v0) || !std::isfinite(d.u1) || !std::isfinite(d.v1) || d.u0<0 || d.v0<0 || d.u1>1 || d.v1>1 || d.u0>=d.u1 || d.v0>=d.v1)fail();domains.append(d);}
    // A retained field is a rectangular partition of the entire original
    // lattice. Refuse overlaps, gaps and independently reassigned cells.
    const auto horizontal=[&](const ColorDomain &d,bool end){return d.cell%cc+(end?d.u1:d.u0);};
    const auto vertical=[&](const ColorDomain &d,bool end){return d.cell/cc+(end?d.v1:d.v0);};
    for(int r=0;r<rows;++r)for(int c=0;c<cols;++c){
        const auto &d=domains[r*cols+c];
        if(horizontal(d,false)!=horizontal(domains[c],false) || horizontal(d,true)!=horizontal(domains[c],true)
           || vertical(d,false)!=vertical(domains[r*cols],false) || vertical(d,true)!=vertical(domains[r*cols],true))fail();
        if(c==0 ? horizontal(d,false)!=0 : horizontal(domains[r*cols+c-1],true)!=horizontal(d,false))fail();
        if(r==0 ? vertical(d,false)!=0 : vertical(domains[(r-1)*cols+c],true)!=vertical(d,false))fail();
        if(c==cols-1 && horizontal(d,true)!=cc)fail();
        if(r==rows-1 && vertical(d,true)!=rr)fail();
    }
    QList<QColor> snapshots;
    for(const auto &corner:corners){QColor saved;stream>>saved;if(!saved.isValid() || saved.name()!=corner.color.name() || std::abs(saved.alphaF()-corner.color.alphaF())>0.00006)fail();snapshots.append(saved);}
    if(stream.status()!=QDataStream::Ok || !stream.atEnd())fail();
    root->domains=domains;MeshGradient candidate=*this;candidate.colorRoot=root;candidate.refreshColorCorners();
    for(int i=0;i<snapshots.size();++i)if(candidate.corners[i].color!=snapshots[i])fail();
    colorRoot=std::move(root);refreshColorCorners();
}

bool MeshGradient::cubicPatch(int r,int c) const {
    return r>=0 && r<rows && c>=0 && c<cols && hEdges[hEdgeIndex(r,c)].via.isEmpty()
        && hEdges[hEdgeIndex(r+1,c)].via.isEmpty() && vEdges[vEdgeIndex(r,c)].via.isEmpty() && vEdges[vEdgeIndex(r,c+1)].via.isEmpty();
}
MeshGradient::Tensor MeshGradient::tensorPatch(int r,int c) const {
    const Surface surface(*this,r,c);
    if(surface.tensor)return surface.controls;
    Tensor sampled{},along{},result{};
    for(int y=0;y<4;++y)for(int x=0;x<4;++x)sampled[y*4+x]=surface.at(x/3.,y/3.);
    for(int y=0;y<4;++y)cubicThrough(sampled[y*4],sampled[y*4+1],sampled[y*4+2],sampled[y*4+3],along.data()+y*4);
    for(int x=0;x<4;++x){QPointF line[4];cubicThrough(along[x],along[4+x],along[8+x],along[12+x],line);for(int y=0;y<4;++y)result[y*4+x]=line[y];}
    return result;
}
bool MeshGradient::makeZeroTwistTensor(int r,int c) {
    if(!isValid() || !cubicPatch(r,c))return false;
    tensorInteriors.insert(r*cols+c,zeroTwistInteriors(*this,r,c));
    return true;
}
QRectF MeshGradient::patchBounds(int r,int c) const {
    QRectF box=patchPath(r,c).controlPointRect();
    const auto found=tensorInteriors.constFind(r*cols+c);
    if(found!=tensorInteriors.cend())for(const auto &point:*found)
        box.setCoords(std::min(box.left(),point.x()),std::min(box.top(),point.y()),
                      std::max(box.right(),point.x()),std::max(box.bottom(),point.y()));
    return box;
}

bool MeshGradient::hasAnchors() const {
    return std::any_of(hEdges.cbegin(), hEdges.cend(), [](const Edge &e) { return !e.via.isEmpty(); })
        || std::any_of(vEdges.cbegin(), vEdges.cend(), [](const Edge &e) { return !e.via.isEmpty(); });
}

// Least squares with both end tangents fixed (Schneider's method), then
// Newton steps that move each sample to its nearest point on the fit.
Cubic MeshGradient::fitChain(const QList<Cubic> &chain) {
    const QPointF p0 = chain.first()[0], p3 = chain.last()[3];
    if (chain.size() == 1) return chain.first();
    const auto unit = [](QPointF v) { const qreal l = std::hypot(v.x(), v.y()); return l > 1e-12 ? v / l : QPointF(); };
    QPointF t1, t2;
    for (const auto &c : chain) { for (int k = 1; k < 4 && t1.isNull(); ++k) t1 = unit(c[k] - p0); if (!t1.isNull()) break; }
    for (int i = chain.size() - 1; i >= 0 && t2.isNull(); --i) for (int k = 2; k >= 0 && t2.isNull(); --k) t2 = unit(chain[i][k] - p3);
    std::vector<QPointF> points; std::vector<qreal> length{0};
    for (const auto &c : chain) for (int k = points.empty() ? 0 : 1; k <= 16; ++k) {
        const QPointF q = cubicAt(c.data(), k / 16.0);
        if (!points.empty()) length.push_back(length.back() + QLineF(points.back(), q).length());
        points.push_back(q);
    }
    const qreal chord = QLineF(p0, p3).length(), total = length.back();
    Cubic fit{p0, p0 + t1 * chord / 3, p3 + t2 * chord / 3, p3};
    if (total <= 1e-9 || t1.isNull() || t2.isNull()) return fit;
    std::vector<qreal> t(points.size());
    for (size_t i = 0; i < t.size(); ++i) t[i] = length[i] / total;
    for (int pass = 0; pass < 6; ++pass) {
        qreal c00 = 0, c01 = 0, c11 = 0, x0 = 0, x1 = 0;
        for (size_t i = 0; i < points.size(); ++i) {
            const qreal u = 1 - t[i], b0 = u * u * u, b1 = 3 * u * u * t[i], b2 = 3 * u * t[i] * t[i], b3 = t[i] * t[i] * t[i];
            const QPointF a1 = t1 * b1, a2 = t2 * b2, r = points[i] - (p0 * (b0 + b1) + p3 * (b2 + b3));
            c00 += QPointF::dotProduct(a1, a1); c01 += QPointF::dotProduct(a1, a2); c11 += QPointF::dotProduct(a2, a2);
            x0 += QPointF::dotProduct(a1, r); x1 += QPointF::dotProduct(a2, r);
        }
        const qreal det = c00 * c11 - c01 * c01;
        qreal alpha1 = std::abs(det) > 1e-12 ? (x0 * c11 - c01 * x1) / det : chord / 3, alpha2 = std::abs(det) > 1e-12 ? (c00 * x1 - c01 * x0) / det : chord / 3;
        if (!(alpha1 > 1e-6 * total) || !(alpha2 > 1e-6 * total)) alpha1 = alpha2 = chord / 3;
        fit = {p0, p0 + t1 * alpha1, p3 + t2 * alpha2, p3};
        for (size_t i = 1; i + 1 < t.size(); ++i) {
            const qreal u = 1 - t[i];
            const QPointF q = cubicAt(fit.data(), t[i]) - points[i];
            const QPointF d1 = 3 * u * u * (fit[1] - fit[0]) + 6 * u * t[i] * (fit[2] - fit[1]) + 3 * t[i] * t[i] * (fit[3] - fit[2]);
            const QPointF d2 = 6 * u * (fit[2] - 2 * fit[1] + fit[0]) + 6 * t[i] * (fit[3] - 2 * fit[2] + fit[1]);
            const qreal den = QPointF::dotProduct(d1, d1) + QPointF::dotProduct(q, d2);
            if (std::abs(den) > 1e-12) t[i] = std::clamp(t[i] - QPointF::dotProduct(q, d1) / den, 0.0, 1.0);
        }
    }
    return fit;
}

MeshGradient MeshGradient::flattened() const {
    ReadBudget::checkpoint();
    if (!isValid()) return *this;
    if (!bicubic && !hasAnchors()) { auto out=*this;out.rebuildColorField();return out; }
    quint64 work = 0;
    const auto checkpoint = [&] { if (!(work++ % 256)) ReadBudget::checkpoint(); };
    // Eight cells a patch side keep a bicubic colour within a level or two
    // of its bilinear cells; a line's anchor points want a few cells each.
    std::vector<int> across(size_t(cols), bicubic ? 8 : 1), down(size_t(rows), bicubic ? 8 : 1);
    for (int r = 0; r <= rows; ++r) for (int c = 0; c < cols; ++c) {
        checkpoint(); across[size_t(c)] = std::max<int>(across[size_t(c)], 4 * hEdges[hEdgeIndex(r, c)].via.size() / 3);
    }
    for (int r = 0; r < rows; ++r) for (int c = 0; c <= cols; ++c) {
        checkpoint(); down[size_t(r)] = std::max<int>(down[size_t(r)], 4 * vEdges[vEdgeIndex(r, c)].via.size() / 3);
    }
    // Limit added subdivision to 16,384 patches, but never demand fewer
    // than the existing grid. Every original cell needs at least one patch;
    // reducing below that minimum would loop forever once all counts reach 1.
    const qint64 limit = std::max<qint64>(16384, qint64(rows) * cols);
    for (;;) {
        ReadBudget::checkpoint();
        qint64 a = 0, d = 0;
        for (int k : across) a += k;
        for (int k : down) d += k;
        if (a * d <= limit) break;
        for (int &k : across) k = std::max(1, k * 3 / 4);
        for (int &k : down) k = std::max(1, k * 3 / 4);
    }
    struct Cell { int patch; qreal t; };
    std::vector<Cell> us, vs;   // for every new grid line: its patch and its parameter there
    for (int c = 0; c < cols; ++c) for (int i = 0; i < across[size_t(c)]; ++i) { checkpoint(); us.push_back({c, qreal(i) / across[size_t(c)]}); }
    us.push_back({cols - 1, 1});
    for (int r = 0; r < rows; ++r) for (int i = 0; i < down[size_t(r)]; ++i) { checkpoint(); vs.push_back({r, qreal(i) / down[size_t(r)]}); }
    vs.push_back({rows - 1, 1});
    MeshGradient out;
    out.rows = int(vs.size()) - 1; out.cols = int(us.size()) - 1;
    std::vector<std::unique_ptr<Surface>> surfaces;
    for (int r = 0; r < rows; ++r) for (int c = 0; c < cols; ++c) { checkpoint(); surfaces.push_back(std::make_unique<Surface>(*this, r, c)); }
    const auto surface = [&](int r, int c) -> const Surface & { return *surfaces[size_t(r) * cols + c]; };
    for (const Cell &v : vs) for (const Cell &u : us) { checkpoint(); out.corners.append({surface(v.patch, u.patch).at(u.t, v.t), colorAt(v.patch, u.patch, u.t, v.t)}); }
    // A cell edge on one of the mesh's own lines is that line's own piece;
    // inside a patch it is the surface's iso-curve.
    const auto piece = [&](const Line &line, qreal t0, qreal t1) { const Cubic c = fitChain(line.part(t0, t1)); return Edge{c[1], c[2], {}}; };
    const auto through = [](const QPointF &a, const QPointF &b, const QPointF &c, const QPointF &d) { QPointF fit[4]; cubicThrough(a, b, c, d, fit); return Edge{fit[1], fit[2], {}}; };
    for (size_t j = 0; j < vs.size(); ++j) for (size_t i = 0; i + 1 < us.size(); ++i) {
        checkpoint();
        const int c = us[i].patch, r = vs[j].patch;
        const qreal u0 = us[i].t, u1 = us[i + 1].patch == c ? us[i + 1].t : 1, v = vs[j].t;
        const Surface &s = surface(r, c);
        if (v == 0 || v == 1) out.hEdges.append(piece(v == 0 ? s.top : s.bottom, u0, u1));
        else out.hEdges.append(through(s.at(u0, v), s.at(u0 + (u1 - u0) / 3, v), s.at(u0 + (u1 - u0) * 2 / 3, v), s.at(u1, v)));
    }
    for (size_t j = 0; j + 1 < vs.size(); ++j) for (size_t i = 0; i < us.size(); ++i) {
        checkpoint();
        const int c = us[i].patch, r = vs[j].patch;
        const qreal v0 = vs[j].t, v1 = vs[j + 1].patch == r ? vs[j + 1].t : 1, u = us[i].t;
        const Surface &s = surface(r, c);
        if (u == 0 || u == 1) out.vEdges.append(piece(u == 0 ? s.left : s.right, v0, v1));
        else out.vEdges.append(through(s.at(u, v0), s.at(u, v0 + (v1 - v0) / 3), s.at(u, v0 + (v1 - v0) * 2 / 3), s.at(u, v1)));
    }
    for(size_t j=0;j+1<vs.size();++j)for(size_t i=0;i+1<us.size();++i) {
        checkpoint();
        const int r=vs[j].patch,c=us[i].patch;
        if(!tensorInteriors.contains(r*cols+c))continue;
        const qreal u1=us[i+1].patch==c?us[i+1].t:1,v1=vs[j+1].patch==r?vs[j+1].t:1;
        out.tensorInteriors.insert(int(j)*out.cols+int(i),interiors(tensorPart(tensorPatch(r,c),us[i].t,u1,vs[j].t,v1)));
    }
    return out;
}

void MeshGradient::hEdgePoints(int r, int c, QPointF out[4]) const {
    const Edge &e = hEdges[hEdgeIndex(r, c)];
    out[0] = corner(r, c).pos; out[1] = e.h1; out[2] = e.h2; out[3] = corner(r, c + 1).pos;
}

void MeshGradient::vEdgePoints(int r, int c, QPointF out[4]) const {
    const Edge &e = vEdges[vEdgeIndex(r, c)];
    out[0] = corner(r, c).pos; out[1] = e.h1; out[2] = e.h2; out[3] = corner(r + 1, c).pos;
}

MeshGradient MeshGradient::grid(const QRectF &box, int rows, int cols, const QColor &color) {
    MeshGradient m;
    m.rows = std::max(1, rows); m.cols = std::max(1, cols);
    for (int r = 0; r <= m.rows; ++r)
        for (int c = 0; c <= m.cols; ++c)
            m.corners.append({QPointF(box.x() + box.width() * c / m.cols, box.y() + box.height() * r / m.rows), color});
    for (int r = 0; r <= m.rows; ++r)
        for (int c = 0; c < m.cols; ++c) {
            const QPointF a = m.corner(r, c).pos, b = m.corner(r, c + 1).pos;
            m.hEdges.append({a + (b - a) / 3, a + (b - a) * 2 / 3});
        }
    for (int r = 0; r < m.rows; ++r)
        for (int c = 0; c <= m.cols; ++c) {
            const QPointF a = m.corner(r, c).pos, b = m.corner(r + 1, c).pos;
            m.vEdges.append({a + (b - a) / 3, a + (b - a) * 2 / 3});
        }
    return m;
}

static void addChain(QPainterPath &p, const QList<Cubic> &chain) { for (const Cubic &c : chain) p.cubicTo(c[1], c[2], c[3]); }

QPainterPath MeshGradient::patchPath(int r, int c) const {
    QPainterPath p;
    p.moveTo(corner(r, c).pos);
    addChain(p, hEdgeChain(r, c));
    addChain(p, vEdgeChain(r, c + 1));
    addChain(p, reversed(hEdgeChain(r + 1, c)));
    addChain(p, reversed(vEdgeChain(r, c)));
    p.closeSubpath();
    return p;
}

QPainterPath MeshGradient::outline() const {
    QPainterPath p;
    if (!isValid()) return p;
    p.moveTo(corner(0, 0).pos);
    for (int c = 0; c < cols; ++c) addChain(p, hEdgeChain(0, c));
    for (int r = 0; r < rows; ++r) addChain(p, vEdgeChain(r, cols));
    for (int c = cols - 1; c >= 0; --c) addChain(p, reversed(hEdgeChain(rows, c)));
    for (int r = rows - 1; r >= 0; --r) addChain(p, reversed(vEdgeChain(r, 0)));
    p.closeSubpath();
    return p;
}

QRectF MeshGradient::bounds() const {
    if (corners.isEmpty()) return QRectF();
    qreal x0 = corners.first().pos.x(), y0 = corners.first().pos.y(), x1 = x0, y1 = y0;
    auto add = [&](const QPointF &p) { x0 = std::min(x0, p.x()); y0 = std::min(y0, p.y()); x1 = std::max(x1, p.x()); y1 = std::max(y1, p.y()); };
    for (const Corner &c : corners) add(c.pos);
    for (const Edge &e : hEdges) { add(e.h1); add(e.h2); for (const QPointF &p : e.via) add(p); }
    for (const Edge &e : vEdges) { add(e.h1); add(e.h2); for (const QPointF &p : e.via) add(p); }
    for(const auto &controls:tensorInteriors)for(const auto &point:controls)add(point);
    return QRectF(QPointF(x0, y0), QPointF(x1, y1));
}

QPointF MeshGradient::pointAt(int r, int c, qreal u, qreal v) const { return Surface(*this, r, c).at(u, v); }

QColor MeshGradient::colorAt(int r, int c, qreal u, qreal v) const { return Shade(*this, r, c).at(u, v); }

bool MeshGradient::patchAt(const QPointF &p, int *rOut, int *cOut, qreal *uOut, qreal *vOut) const {
    if (!isValid()) return false;
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < cols; ++c) {
            if (!patchPath(r, c).contains(p)) continue;
            if (rOut) *rOut = r;
            if (cOut) *cOut = c;
            if (uOut || vOut) {
                // Coarse grid, then refine around the best cell.
                qreal bu = 0.5, bv = 0.5, best = std::numeric_limits<qreal>::max();
                qreal span = 1;
                for (int pass = 0; pass < 5; ++pass) {
                    const int n = pass == 0 ? 12 : 6;
                    const qreal cu = bu, cv = bv, s = pass == 0 ? 1 : span;
                    for (int i = 0; i <= n; ++i)
                        for (int j = 0; j <= n; ++j) {
                            const qreal u = pass == 0 ? qreal(i) / n : std::clamp<qreal>(cu - s / 2 + s * i / n, 0, 1);
                            const qreal v = pass == 0 ? qreal(j) / n : std::clamp<qreal>(cv - s / 2 + s * j / n, 0, 1);
                            const QPointF d = pointAt(r, c, u, v) - p;
                            const qreal dist = d.x() * d.x() + d.y() * d.y();
                            if (dist < best) { best = dist; bu = u; bv = v; }
                        }
                    span = (pass == 0 ? 1.0 / 12 : span / 6) * 2;
                }
                if (uOut) *uOut = bu;
                if (vOut) *vOut = bv;
            }
            return true;
        }
    return false;
}

void MeshGradient::moveCorner(int index, const QPointF &delta) {
    colorSource();const auto colorBind=qScopeGuard([&]{if(colorRoot){auto root=std::make_shared<ColorField>(*colorRoot);root->binding=corners;colorRoot=std::move(root);}});
    if (index < 0 || index >= corners.size()) return;
    const auto retained=retainTensorDerivatives(*this,index/(cols+1),index%(cols+1));
    corners[index].pos += delta;
    for (const Handle &h : handlesOf(index)) {
        Edge &e = h.horizontal ? hEdges[h.edge] : vEdges[h.edge];
        (h.first ? e.h1 : e.h2) += delta;
    }
    restoreTensorDerivatives(*this,retained);
}

QList<MeshGradient::Handle> MeshGradient::handlesOf(int index) const {
    QList<Handle> out;
    if (!isValid() || index < 0 || index >= corners.size()) return out;
    const int r = index / (cols + 1), c = index % (cols + 1);
    if (c < cols) out.append({true, hEdgeIndex(r, c), true});          // to the right
    if (c > 0) out.append({true, hEdgeIndex(r, c - 1), false});        // to the left
    if (r < rows) out.append({false, vEdgeIndex(r, c), true});         // downwards
    if (r > 0) out.append({false, vEdgeIndex(r - 1, c), false});       // upwards
    return out;
}

QPointF MeshGradient::handlePos(const Handle &h) const {
    const Edge &e = h.horizontal ? hEdges[h.edge] : vEdges[h.edge];
    return h.first ? e.h1 : e.h2;
}

void MeshGradient::setHandlePos(const Handle &h, const QPointF &p) {
    colorSource();const auto colorBind=qScopeGuard([&]{if(colorRoot){auto root=std::make_shared<ColorField>(*colorRoot);root->binding=corners;colorRoot=std::move(root);}});
    const int cornerRow=h.horizontal?h.edge/cols:h.edge/(cols+1)+!h.first;
    const int cornerColumn=h.horizontal?h.edge%cols+!h.first:h.edge%(cols+1);
    const auto twists=retainTensorDerivatives(*this,cornerRow,cornerColumn);
    const auto retained=qScopeGuard([&]{restoreTensorDerivatives(*this,twists);});
    Edge &e = h.horizontal ? hEdges[h.edge] : vEdges[h.edge];
    (h.first ? e.h1 : e.h2) = p;
    if (!(h.first ? e.smoothStart : e.smoothEnd)) return;
    const int r = h.horizontal ? h.edge / cols : h.edge / (cols + 1) + !h.first;
    const int c = h.horizontal ? h.edge % cols + !h.first : h.edge % (cols + 1);
    if (h.horizontal ? (h.first ? c == 0 : c == cols) : (h.first ? r == 0 : r == rows)) return;
    Edge &opposite = h.horizontal ? hEdges[hEdgeIndex(r, h.first ? c - 1 : c)]
                                 : vEdges[vEdgeIndex(h.first ? r - 1 : r, c)];
    if (!(h.first ? opposite.smoothEnd : opposite.smoothStart)) return;
    QPointF &handle = h.first ? opposite.h2 : opposite.h1;
    const QPointF origin = corner(r,c).pos, direction = p - origin;
    const qreal length = std::hypot(direction.x(), direction.y());
    if (length > 0) handle = origin - direction * (QLineF(origin,handle).length() / length);
}

void MeshGradient::splitColumn(int c, qreal u) {
    if (!isValid() || c < 0 || c >= cols || u <= 0.02 || u >= 0.98) return;
    if(qint64(rows)*(cols+1)>65536)throw std::runtime_error("A subdivided mesh exceeds 65536 cells.");
    retainColorField();
    const auto oldDomains=colorRoot->domains;
    const int oldCols = cols;
    QMap<int,std::array<QPointF,4>> retained;
    for(auto it=tensorInteriors.cbegin();it!=tensorInteriors.cend();++it) {
        const int row=it.key()/oldCols,column=it.key()%oldCols;
        if(column==c) {
            const auto halves=splitTensor(tensorPatch(row,column),false,u);
            retained.insert(row*(oldCols+1)+column,interiors(halves.first));
            retained.insert(row*(oldCols+1)+column+1,interiors(halves.second));
        } else retained.insert(row*(oldCols+1)+column+(column>c),it.value());
    }
    QList<Corner> nc;
    QList<Edge> nh, nv;
    // Corners and horizontal edges row by row.
    for (int r = 0; r <= rows; ++r) {
        for (int cc = 0; cc <= oldCols; ++cc) {
            nc.append(corner(r, cc));
            if (cc == c) {
                const Line line(hEdgeChain(r, cc));
                const QList<Cubic> l = line.part(0, u), rt = line.part(u, 1);
                nc.append({l.last()[3], bicubic ? colorAt(std::min(r, rows - 1), cc, u, r == rows ? 1 : 0) : lerp(corner(r, cc).color, corner(r, cc + 1).color, u)});
                const Edge &original = hEdges[hEdgeIndex(r,cc)];
                Edge left = edgeOf(l), right = edgeOf(rt);
                left.smoothStart = original.smoothStart; left.smoothEnd = true;
                right.smoothStart = true; right.smoothEnd = original.smoothEnd;
                nh.append(left); nh.append(right);
            } else if (cc < oldCols) nh.append(hEdges[hEdgeIndex(r, cc)]);
        }
    }
    // Vertical edges: the old ones, plus the iso-curve at u in the split column.
    for (int r = 0; r < rows; ++r) {
        for (int cc = 0; cc <= oldCols; ++cc) {
            nv.append(vEdges[vEdgeIndex(r, cc)]);
            if (cc == c) {
                QPointF fit[4];
                cubicThrough(pointAt(r, cc, u, 0), pointAt(r, cc, u, 1.0 / 3), pointAt(r, cc, u, 2.0 / 3), pointAt(r, cc, u, 1), fit);
                nv.append({fit[1], fit[2]});
            }
        }
    }
    cols = oldCols + 1;
    corners = nc; hEdges = nh; vEdges = nv; tensorInteriors=std::move(retained);
    auto root=std::make_shared<ColorField>(*colorRoot);root->domains.clear();
    for(int row=0;row<rows;++row)for(int column=0;column<oldCols;++column) {
        auto d=oldDomains[row*oldCols+column];
        if(column==c) { auto right=d;const qreal mid=d.u0+(d.u1-d.u0)*u;d.u1=mid;right.u0=mid;root->domains<<d<<right; }
        else root->domains<<d;
    }
    colorRoot=std::move(root);refreshColorCorners();
}

void MeshGradient::splitRow(int r, qreal v) {
    // A split on or beside an existing line would make a sliver row whose
    // corners take almost the neighbours' colours; there is a line there already.
    if (!isValid() || r < 0 || r >= rows || v <= 0.02 || v >= 0.98) return;
    if(qint64(rows+1)*cols>65536)throw std::runtime_error("A subdivided mesh exceeds 65536 cells.");
    retainColorField();
    const auto oldDomains=colorRoot->domains;
    const int oldRows = rows;
    QMap<int,std::array<QPointF,4>> retained;
    for(auto it=tensorInteriors.cbegin();it!=tensorInteriors.cend();++it) {
        const int row=it.key()/cols,column=it.key()%cols;
        if(row==r) {
            const auto halves=splitTensor(tensorPatch(row,column),true,v);
            retained.insert(row*cols+column,interiors(halves.first));
            retained.insert((row+1)*cols+column,interiors(halves.second));
        } else retained.insert((row+(row>r))*cols+column,it.value());
    }
    QList<Corner> nc;
    QList<Edge> nh, nv;
    for (int rr = 0; rr <= oldRows; ++rr) {
        for (int c = 0; c <= cols; ++c) nc.append(corner(rr, c));
        for (int c = 0; c < cols; ++c) nh.append(hEdges[hEdgeIndex(rr, c)]);
        if (rr == r) {
            // The new corner row: each vertical edge split at v.
            for (int c = 0; c <= cols; ++c) {
                const Line line(vEdgeChain(rr, c));
                nc.append({line.part(0, v).last()[3], bicubic ? colorAt(rr, std::min(c, cols - 1), c == cols ? 1 : 0, v) : lerp(corner(rr, c).color, corner(rr + 1, c).color, v)});
            }
            // Its horizontal edges: the iso-curves at v.
            for (int c = 0; c < cols; ++c) {
                QPointF fit[4];
                cubicThrough(pointAt(rr, c, 0, v), pointAt(rr, c, 1.0 / 3, v), pointAt(rr, c, 2.0 / 3, v), pointAt(rr, c, 1, v), fit);
                nh.append({fit[1], fit[2]});
            }
        }
    }
    for (int rr = 0; rr < oldRows; ++rr) {
        for (int c = 0; c <= cols; ++c) {
            if (rr == r) {
                Edge part = edgeOf(Line(vEdgeChain(rr,c)).part(0,v));
                part.smoothStart = vEdges[vEdgeIndex(rr,c)].smoothStart; part.smoothEnd = true;
                nv.append(part);
            }
            else nv.append(vEdges[vEdgeIndex(rr, c)]);
        }
        if (rr == r) for (int c = 0; c <= cols; ++c) {
            Edge part = edgeOf(Line(vEdgeChain(rr,c)).part(v,1));
            part.smoothStart = true; part.smoothEnd = vEdges[vEdgeIndex(rr,c)].smoothEnd;
            nv.append(part);
        }
    }
    rows = oldRows + 1;
    corners = nc; hEdges = nh; vEdges = nv; tensorInteriors=std::move(retained);
    auto root=std::make_shared<ColorField>(*colorRoot);root->domains.clear();
    for(int row=0;row<oldRows;++row) {
        for(int column=0;column<cols;++column) {auto d=oldDomains[row*cols+column];if(row==r)d.v1=d.v0+(d.v1-d.v0)*v;root->domains<<d;}
        if(row==r)for(int column=0;column<cols;++column) {auto d=oldDomains[row*cols+column];d.v0=d.v0+(d.v1-d.v0)*v;root->domains<<d;}
    }
    colorRoot=std::move(root);refreshColorCorners();
}

void MeshGradient::removeColumn(int c) {
    if (!isValid() || c <= 0 || c >= cols || cols < 2) return;
    const int oldCols = cols;
    const MeshGradient before=*this;
    QMap<int,std::array<QPointF,4>> retained;
    QList<int> merged;
    for(int row=0;row<rows;++row)if(tensorInteriors.contains(row*cols+c-1) || tensorInteriors.contains(row*cols+c)) {
        // Do not silently replace a surviving anchored boundary with a cubic.
        if(!vEdges[vEdgeIndex(row,c-1)].via.isEmpty() || !vEdges[vEdgeIndex(row,c+1)].via.isEmpty())return;
        merged.append(row);
    }
    for(auto it=tensorInteriors.cbegin();it!=tensorInteriors.cend();++it) {
        const int row=it.key()/oldCols,column=it.key()%oldCols;
        if(column!=c-1 && column!=c)retained.insert(row*(oldCols-1)+column-(column>c),it.value());
    }
    QList<Corner> nc;
    QList<Edge> nh, nv;
    for (int r = 0; r <= rows; ++r) {
        for (int cc = 0; cc <= oldCols; ++cc) if (cc != c) nc.append(corner(r, cc));
        for (int cc = 0; cc < oldCols; ++cc) {
            if (cc == c) continue;
            if (cc == c - 1) {
                // The two edges either side become one, refitted through the join.
                const Line a(hEdgeChain(r, cc)), b(hEdgeChain(r, cc + 1));
                QPointF fit[4];
                cubicThrough(corner(r, cc).pos, a.at(2.0 / 3), b.at(1.0 / 3), corner(r, cc + 2).pos, fit);
                nh.append({fit[1], fit[2], {}, hEdges[hEdgeIndex(r,cc)].smoothStart, hEdges[hEdgeIndex(r,cc+1)].smoothEnd});
            } else nh.append(hEdges[hEdgeIndex(r, cc)]);
        }
    }
    for (int r = 0; r < rows; ++r)
        for (int cc = 0; cc <= oldCols; ++cc) if (cc != c) nv.append(vEdges[vEdgeIndex(r, cc)]);
    rebuildColorField();
    cols = oldCols - 1;
    corners = nc; hEdges = nh; vEdges = nv; tensorInteriors=std::move(retained);
    for(int row:merged)tensorInteriors.insert(row*cols+c-1,fitTensorInteriors(*this,row,c-1,[&](qreal u,qreal v){
        return before.pointAt(row,u<.5?c-1:c,u<.5?2*u:2*u-1,v);
    }));
}

void MeshGradient::removeRow(int r) {
    if (!isValid() || r <= 0 || r >= rows || rows < 2) return;
    const int oldRows = rows;
    const MeshGradient before=*this;
    QMap<int,std::array<QPointF,4>> retained;
    QList<int> merged;
    for(int column=0;column<cols;++column)if(tensorInteriors.contains((r-1)*cols+column) || tensorInteriors.contains(r*cols+column)) {
        if(!hEdges[hEdgeIndex(r-1,column)].via.isEmpty() || !hEdges[hEdgeIndex(r+1,column)].via.isEmpty())return;
        merged.append(column);
    }
    for(auto it=tensorInteriors.cbegin();it!=tensorInteriors.cend();++it) {
        const int row=it.key()/cols,column=it.key()%cols;
        if(row!=r-1 && row!=r)retained.insert((row-(row>r))*cols+column,it.value());
    }
    QList<Corner> nc;
    QList<Edge> nh, nv;
    for (int rr = 0; rr <= oldRows; ++rr) {
        if (rr == r) continue;
        for (int c = 0; c <= cols; ++c) nc.append(corner(rr, c));
        for (int c = 0; c < cols; ++c) nh.append(hEdges[hEdgeIndex(rr, c)]);
    }
    for (int rr = 0; rr < oldRows; ++rr) {
        if (rr == r) continue;
        for (int c = 0; c <= cols; ++c) {
            if (rr == r - 1) {
                const Line a(vEdgeChain(rr, c)), b(vEdgeChain(rr + 1, c));
                QPointF fit[4];
                cubicThrough(corner(rr, c).pos, a.at(2.0 / 3), b.at(1.0 / 3), corner(rr + 2, c).pos, fit);
                nv.append({fit[1], fit[2], {}, vEdges[vEdgeIndex(rr,c)].smoothStart, vEdges[vEdgeIndex(rr+1,c)].smoothEnd});
            } else nv.append(vEdges[vEdgeIndex(rr, c)]);
        }
    }
    rebuildColorField();
    rows = oldRows - 1;
    corners = nc; hEdges = nh; vEdges = nv; tensorInteriors=std::move(retained);
    for(int column:merged)tensorInteriors.insert((r-1)*cols+column,fitTensorInteriors(*this,r-1,column,[&](qreal u,qreal v){
        return before.pointAt(v<.5?r-1:r,column,u,v<.5?2*v:2*v-1);
    }));
}

void MeshGradient::transform(const QTransform &t) {
    colorSource();const auto colorBind=qScopeGuard([&]{if(colorRoot){auto root=std::make_shared<ColorField>(*colorRoot);root->binding=corners;colorRoot=std::move(root);}});
    for(auto &controls:tensorInteriors)for(auto &point:controls)point=t.map(point);
    for (Corner &c : corners) c.pos = t.map(c.pos);
    for (Edge &e : hEdges) { e.h1 = t.map(e.h1); e.h2 = t.map(e.h2); for (QPointF &p : e.via) p = t.map(p); }
    for (Edge &e : vEdges) { e.h1 = t.map(e.h1); e.h2 = t.map(e.h2); for (QPointF &p : e.via) p = t.map(p); }
}

QColor MeshGradient::average() const {
    if (corners.isEmpty()) return QColor(0x80, 0x80, 0x80);
    qreal r = 0, g = 0, b = 0;
    for (const Corner &c : corners) { r += c.color.redF(); g += c.color.greenF(); b += c.color.blueF(); }
    const int n = corners.size();
    return QColor::fromRgbF(r / n, g / n, b / n);
}

bool MeshGradient::isOpaque() const {
    if(colorRoot)return colorSource().isOpaque();
    return isValid() && std::all_of(corners.cbegin(), corners.cend(), [](const Corner &c) { return c.color.alphaF() == 1; });
}

void MeshGradient::render(QImage &img, const QTransform &toDevice, bool conservativeCoverage, CoveragePass pass) const {
    if (!isValid() || img.isNull()) return;
    if (conservativeCoverage && isOpaque()) {
        // Share the GPU's boundary geometry. Expanding every interior
        // triangle would overwrite neighbouring samples and change colour.
        uchar *const bits = img.bits();
        const qsizetype bpl = img.bytesPerLine();
        const int w = img.width(), h = img.height();
        const bool floating = img.format() == QImage::Format_RGBA32FPx4_Premultiplied;
        for (const auto &patch : tessellate(toDevice, {}, 4, true, pass)) {
            std::vector<RasterVertex> vertices;
            vertices.reserve(patch.vertices.size());
            for (const auto &v : patch.vertices) {
                const auto at = toDevice.map(QPointF(v.x, v.y));
                vertices.push_back({at.x(), at.y(), {v.r, v.g, v.b, v.a}});
            }
            for (size_t i = 0; i + 2 < patch.indices.size(); i += 3)
                gouraudFast(bits, bpl, w, h, floating, vertices[patch.indices[i]], vertices[patch.indices[i + 1]], vertices[patch.indices[i + 2]], true);
        }
        return;
    }
    if (!conservativeCoverage && pass == CoveragePass::All && isOpaque() && toDevice.isInvertible()) {
        // Antialias the outer silhouette of unfolded opaque meshes against
        // their exact cubic outline while keeping conservative boundary fill
        // behind the clip so edge pixels never blend with transparent zero.
        QPainterPath border = outline();
        border.setFillRule(Qt::WindingFill);
        // Zero-twist Bezier interior controls on convex curves can sit outside
        // the tight curve bounds while staying inside the outline's control hull.
        const QRectF ob = border.controlPointRect().adjusted(-1e-3, -1e-3, 1e-3, 1e-3);
        bool unfolded = !border.isEmpty() && ob.isValid();
        for (int r = 1; unfolded && r < rows; ++r)
            for (int c = 1; unfolded && c < cols; ++c)
                if (!ob.contains(corner(r, c).pos)) unfolded = false;
        for (auto it = tensorInteriors.cbegin(); unfolded && it != tensorInteriors.cend(); ++it)
            for (const QPointF &pt : *it)
                if (!ob.contains(pt)) { unfolded = false; break; }
        if (unfolded) {
            render(img, toDevice, true, CoveragePass::All);
            QImage mask(img.size(), QImage::Format_Alpha8);
            if (!mask.isNull()) {
                mask.fill(0);
                QPainter mp(&mask);
                mp.setRenderHint(QPainter::Antialiasing, true);
                mp.setPen(Qt::NoPen);
                mp.setBrush(Qt::white);
                mp.drawPath(toDevice.map(border));
                mp.end();
                const int w = img.width(), h = img.height();
                const bool floating = img.format() == QImage::Format_RGBA32FPx4_Premultiplied;
                uchar *const dstBase = img.bits();
                const qsizetype dstBpl = img.bytesPerLine();
                const uchar *const maskBase = mask.constBits();
                const qsizetype maskBpl = mask.bytesPerLine();
                const int minRows = qint64(w) * h >= 256 * 1024 ? 32 : h + 1;
                runMeshRange(h, minRows, [&](int y0, int y1) {
                    for (int y = y0; y < y1; ++y) {
                        const uchar *m = maskBase + qsizetype(y) * maskBpl;
                        if (floating) {
                            float *row = reinterpret_cast<float *>(dstBase + qsizetype(y) * dstBpl);
                            for (int x = 0; x < w; ++x) {
                                const uchar a = m[x];
                                if (a == 255) continue;
                                if (a == 0) { row[4*x]=0; row[4*x+1]=0; row[4*x+2]=0; row[4*x+3]=0; continue; }
                                const float f = a * (1.f / 255.f);
                                row[4*x] *= f; row[4*x+1] *= f; row[4*x+2] *= f; row[4*x+3] *= f;
                            }
                        } else {
                            QRgb *row = reinterpret_cast<QRgb *>(dstBase + qsizetype(y) * dstBpl);
                            for (int x = 0; x < w; ++x) {
                                const uchar a = m[x];
                                if (a == 255) continue;
                                if (a == 0) { row[x] = 0; continue; }
                                const QRgb p = row[x];
                                row[x] = qRgba((qRed(p) * a + 127) / 255, (qGreen(p) * a + 127) / 255,
                                               (qBlue(p) * a + 127) / 255, (qAlpha(p) * a + 127) / 255);
                            }
                        }
                    }
                });
            }
            return;
        }
    }
    struct PatchJob { int r, c, n; std::vector<RasterVertex> grid; };
    std::vector<PatchJob> jobs;
    const QRectF imgRect(0, 0, img.width(), img.height());
    jobs.reserve(size_t(rows) * cols);
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < cols; ++c) {
            const QRectF dev = toDevice.mapRect(patchBounds(r, c));
            if (!dev.intersects(imgRect)) continue;
            const int n = std::clamp(int(std::ceil(std::max(dev.width(), dev.height()) / 4.0)), 2, 128);
            jobs.push_back({r, c, n, {}});
        }
    runMeshRange(int(jobs.size()), 4, [&](int begin, int end) {
        for (int idx = begin; idx < end; ++idx) {
            PatchJob &job = jobs[size_t(idx)];
            const int n = job.n;
            job.grid.resize(size_t(n + 1) * (n + 1));
            const Surface surface(*this, job.r, job.c);
            const Shade shade(*this, job.r, job.c);
            for (int i = 0; i <= n; ++i) {
                const qreal u = qreal(i) / n;
                const auto column = shade.column(u);
                for (int j = 0; j <= n; ++j) {
                    const qreal v = qreal(j) / n;
                    const QPointF d = toDevice.map(surface.at(u, v));
                    const QColor col = column(v);
                    RasterVertex &vx = job.grid[size_t(j) * (n + 1) + i];
                    vx.x = d.x(); vx.y = d.y();
                    const float a = float(col.alphaF());
                    vx.c[0] = float(col.redF()) * a; vx.c[1] = float(col.greenF()) * a; vx.c[2] = float(col.blueF()) * a; vx.c[3] = a;
                }
            }
        }
    });
    uchar *const bits = img.bits();
    const qsizetype bpl = img.bytesPerLine();
    const int w = img.width(), h = img.height();
    const bool floating = img.format() == QImage::Format_RGBA32FPx4_Premultiplied;
    for (const PatchJob &job : jobs) {
        const int n = job.n;
        const auto &grid = job.grid;
        for (int i = 0; i < n; ++i)
            for (int j = 0; j < n; ++j) {
                const RasterVertex &a = grid[size_t(j) * (n + 1) + i], &b = grid[size_t(j) * (n + 1) + i + 1],
                                   &cc = grid[size_t(j + 1) * (n + 1) + i + 1], &d = grid[size_t(j + 1) * (n + 1) + i];
                gouraudFast(bits, bpl, w, h, floating, a, b, cc);
                gouraudFast(bits, bpl, w, h, floating, a, cc, d);
            }
    }
}

std::vector<MeshGradient::Patch> MeshGradient::tessellate(const QTransform &toDevice, const QRectF &deviceClip,
                                                        qreal cellPixels, bool conservativeCoverage, CoveragePass pass) const {
    std::vector<Patch> patches;
    if (!isValid()) return patches;
    if (conservativeCoverage && isOpaque() && toDevice.isInvertible() && pass != CoveragePass::Interior) {
        // A pixel square touching a boundary segment must receive its colour.
        // The convex hull of the segment's endpoint squares is exactly that
        // footprint. Draw these opaque strips first, then the unmodified
        // interior, so boundary padding cannot change interior interpolation.
        const QTransform back = toDevice.inverted();
        const auto cross = [](QPointF a, QPointF b, QPointF c) {
            return (b.x()-a.x())*(c.y()-a.y()) - (b.y()-a.y())*(c.x()-a.x());
        };
        auto segment = [&](QPointF pa, QPointF pb, QColor ca, QColor cb) {
            const QPointF a = toDevice.map(pa), b = toDevice.map(pb), delta = b-a;
            const qreal lengthSquared = QPointF::dotProduct(delta, delta);
            if (lengthSquared < 1e-20) return;
            if (!deviceClip.isEmpty() && !QRectF(a,b).normalized().adjusted(-1,-1,1,1).intersects(deviceClip)) return;
            std::vector<QPointF> points;
            for (QPointF at : {a,b}) for (qreal x : {-.5,.5}) for (qreal y : {-.5,.5}) points.push_back(at+QPointF(x,y));
            std::sort(points.begin(), points.end(), [](QPointF a, QPointF b) { return a.x()<b.x() || (a.x()==b.x() && a.y()<b.y()); });
            std::vector<QPointF> hull;
            for (QPointF at : points) {
                while (hull.size()>1 && cross(hull[hull.size()-2],hull.back(),at)<=0) hull.pop_back();
                hull.push_back(at);
            }
            const auto lower = hull.size();
            for (auto it=points.rbegin()+1; it!=points.rend(); ++it) {
                while (hull.size()>lower && cross(hull[hull.size()-2],hull.back(),*it)<=0) hull.pop_back();
                hull.push_back(*it);
            }
            hull.pop_back();
            if (hull.size()<3) return;
            if (patches.empty() || patches.back().vertices.size()+hull.size()>65000) patches.emplace_back();
            auto &patch = patches.back();
            const uint16_t first = uint16_t(patch.vertices.size());
            for (QPointF at : hull) {
                const qreal t = std::clamp(QPointF::dotProduct(at-a,delta)/lengthSquared, qreal(0), qreal(1));
                const QColor color = lerp(ca,cb,t);
                const QPointF local = back.map(at);
                patch.vertices.push_back({float(local.x()),float(local.y()),float(color.redF()),float(color.greenF()),float(color.blueF()),1});
            }
            for (size_t i=1; i+1<hull.size(); ++i)
                for (uint16_t index : {first,uint16_t(first+i),uint16_t(first+i+1)}) patch.indices.push_back(index);
        };
        for (int r=0; r<rows; ++r) for (int c=0; c<cols; ++c) {
            if (r>0 && r+1<rows && c>0 && c+1<cols) continue;
            const QRectF dev = toDevice.mapRect(patchBounds(r,c));
            if (!deviceClip.isEmpty() && !dev.adjusted(-1,-1,1,1).intersects(deviceClip)) continue;
            const int n = std::clamp(int(std::ceil(std::max(dev.width(),dev.height())/std::max<qreal>(cellPixels,1))),2,128);
            const Surface surface(*this,r,c);
            const Shade shade(*this,r,c);
            for (int i=0; i<n; ++i) {
                const qreal a=qreal(i)/n, b=qreal(i+1)/n;
                if (r==0) segment(surface.at(a,0),surface.at(b,0),shade.at(a,0),shade.at(b,0));
                if (r+1==rows) segment(surface.at(a,1),surface.at(b,1),shade.at(a,1),shade.at(b,1));
                if (c==0) segment(surface.at(0,a),surface.at(0,b),shade.at(0,a),shade.at(0,b));
                if (c+1==cols) segment(surface.at(1,a),surface.at(1,b),shade.at(1,a),shade.at(1,b));
            }
        }
    }
    if (pass == CoveragePass::Boundary) return patches;
    struct TessJob { int r, c, n; };
    std::vector<TessJob> jobs;
    jobs.reserve(size_t(rows) * cols);
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < cols; ++c) {
            const QRectF dev = toDevice.mapRect(patchBounds(r, c));
            if (!deviceClip.isEmpty() && !dev.intersects(deviceClip)) continue;
            const int n = std::clamp(int(std::ceil(std::max(dev.width(), dev.height()) / std::max<qreal>(cellPixels, 1))), 2, 128);
            jobs.push_back({r, c, n});
        }
    const size_t baseOffset = patches.size();
    patches.resize(baseOffset + jobs.size());
    runMeshRange(int(jobs.size()), 4, [&](int begin, int end) {
        for (int idx = begin; idx < end; ++idx) {
            const TessJob &job = jobs[size_t(idx)];
            const int n = job.n;
            Patch &patch = patches[baseOffset + size_t(idx)];
            patch.vertices.resize(size_t(n + 1) * (n + 1));
            const Surface surface(*this, job.r, job.c);
            const Shade shade(*this, job.r, job.c);
            for (int i = 0; i <= n; ++i) {
                const qreal u = qreal(i) / n;
                const auto column = shade.column(u);
                for (int j = 0; j <= n; ++j) {
                    const qreal v = qreal(j) / n;
                    const QPointF p = surface.at(u, v);
                    const QColor col = column(v);
                    Vertex &vertex = patch.vertices[size_t(j) * (n + 1) + i];
                    vertex.x = float(p.x()); vertex.y = float(p.y());
                    const float alpha = float(col.alphaF());
                    vertex.r = float(col.redF()) * alpha; vertex.g = float(col.greenF()) * alpha;
                    vertex.b = float(col.blueF()) * alpha; vertex.a = alpha;
                }
            }
            patch.indices.reserve(size_t(n) * n * 6);
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j) {
                    const uint16_t a = uint16_t(j * (n + 1) + i), b = uint16_t(a + 1);
                    const uint16_t d = uint16_t((j + 1) * (n + 1) + i), e = uint16_t(d + 1);
                    for (uint16_t index : {a, b, e, a, e, d}) patch.indices.push_back(index);
                }
        }
    });
    return patches;
}

QString MeshGradient::fingerprint() const {
    QByteArray bytes;
    QDataStream s(&bytes, QIODevice::WriteOnly);
    s << rows << cols << bicubic << bool(colorRoot);
    if(colorRoot) {
        s << colorSource().fingerprint() << colorRoot->domains.size();
        for(const auto &d:colorRoot->domains)s << d.cell << d.u0 << d.v0 << d.u1 << d.v1;
    }
    for (const Corner &c : corners) s << c.pos << c.color;
    for (const Edge &e : hEdges) { s << e.h1 << e.h2; if (!e.via.isEmpty()) s << e.via; s << e.smoothStart << e.smoothEnd; }
    for (const Edge &e : vEdges) { s << e.h1 << e.h2; if (!e.via.isEmpty()) s << e.via; s << e.smoothStart << e.smoothEnd; }
    s << tensorInteriors.size();for(auto it=tensorInteriors.cbegin();it!=tensorInteriors.cend();++it){s << it.key();for(const auto &point:it.value())s << point;}
    // One hasher per thread: the static hash() looks the algorithm up in the
    // crypto provider on every call, which costs more than hashing a mesh.
    thread_local QCryptographicHash md5(QCryptographicHash::Md5);
    md5.reset(); md5.addData(bytes);
    return QString::fromLatin1(md5.result().toHex());
}
