#include "livepaint.h"
#include "node.h"
#include "geometry.h"
#include <QMap>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <limits>

namespace {
qreal cross(QPointF a, QPointF b) { return a.x()*b.y()-a.y()*b.x(); }
qreal dot(QPointF a, QPointF b) { return a.x()*b.x()+a.y()*b.y(); }
struct Segment { QPointF a,b; int source; bool open; qreal position; QList<qreal> cuts{0,1}; };
struct Edge { int a,b; QMap<int,int> sides; qreal position; bool used = false; };
struct Loop { QPainterPath path; qreal area; QList<int> edges; };
QStringList tokens(const QString &key) { return key.section(QLatin1Char('#'),0,0).split(QLatin1Char(','),Qt::SkipEmptyParts); }
}

LivePaint::Result LivePaint::build(const QList<Source> &sources, qreal gap) {
    Result result;
    QList<Segment> segments;
    QList<QPointF> endpoints;
    QMap<int,QPainterPath> closed;
    QRectF bounds;
    for (const Source &s : sources) bounds |= s.path.controlPointRect();
    const qreal magnitude=std::max({std::abs(bounds.left()),std::abs(bounds.right()),std::abs(bounds.top()),std::abs(bounds.bottom())});
    if (!std::isfinite(magnitude) || magnitude>1e12) { result.error=QStringLiteral("Live Paint: boundary coordinates are too large"); return result; }
    const qreal epsilon = std::max({qreal(1e-7),std::max(bounds.width(),bounds.height())*1e-9,magnitude*1e-14});
    // Flatten only the derived faces; the original Béziers remain editable.
    // Scaling before Qt's adaptive flattening keeps the error below a pixel
    // even at the usual high zoom levels, without imposing a sampling grid.
    const qreal scale = 8;
    for (const Source &s : sources) {
        qreal position = 0;
        for (QPolygonF polygon : s.path.toSubpathPolygons(QTransform::fromScale(scale,scale))) {
            for (QPointF &p : polygon) p /= scale;
            if (polygon.size()<2) continue;
            const bool open = QLineF(polygon.first(),polygon.last()).length()>epsilon;
            if (open) { endpoints << polygon.first() << polygon.last(); }
            else { closed[s.key].addPolygon(polygon); closed[s.key].setFillRule(s.path.fillRule()); }
            for (int i=1;i<polygon.size();++i) {
                if (QLineF(polygon[i-1],polygon[i]).length()>epsilon)
                    segments << Segment{polygon[i-1],polygon[i],s.key,open,position};
                position += 1;
                if (segments.size()>4096) { result.error=QStringLiteral("Live Paint: simplify the boundaries first (more than 4096 flattened segments)"); return result; }
            }
        }
    }
    // Join a near-miss endpoint to the nearest edge. These virtual joins
    // affect the fill only; the visible boundary geometry is untouched.
    const int originalCount = segments.size();
    if (gap>0) for (QPointF p : endpoints) {
        qreal best = gap+epsilon; QPointF target; int touching=0;
        for (int i=0;i<originalCount;++i) {
            const Segment &s=segments[i]; const QPointF d=s.b-s.a;
            const qreal t=std::clamp(dot(p-s.a,d)/dot(d,d),qreal(0),qreal(1));
            const QPointF q=s.a+t*d; const qreal distance=QLineF(p,q).length();
            if (distance<=epsilon) { ++touching; continue; }
            if (distance<best) { best=distance; target=q; }
        }
        if (touching<2 && best<=gap) segments << Segment{p,target,0,false,0};
    }
    // An explicit limit prevents pathological imported paths from blocking
    // the UI in this quadratic intersection pass.
    if (segments.size()>4096) { result.error=QStringLiteral("Live Paint: simplify the boundaries first (more than 4096 flattened segments)"); return result; }
    int cutCount=0;
    for (int i=0;i<segments.size();++i) for (int j=i+1;j<segments.size();++j) {
        Segment &a=segments[i], &b=segments[j];
        if (!QRectF(a.a,a.b).normalized().adjusted(-epsilon,-epsilon,epsilon,epsilon).intersects(QRectF(b.a,b.b).normalized().adjusted(-epsilon,-epsilon,epsilon,epsilon))) continue;
        const QPointF u=a.b-a.a,v=b.b-b.a,w=b.a-a.a;
        const qreal det=cross(u,v);
        if (std::abs(det)>epsilon*std::max(QLineF(a.a,a.b).length(),QLineF(b.a,b.b).length())) {
            const qreal t=cross(w,v)/det, q=cross(w,u)/det;
            if (t>=-1e-9 && t<=1+1e-9 && q>=-1e-9 && q<=1+1e-9) { a.cuts<<std::clamp(t,qreal(0),qreal(1)); b.cuts<<std::clamp(q,qreal(0),qreal(1)); cutCount+=2; }
        } else if (std::abs(cross(w,u))<=epsilon*QLineF(a.a,a.b).length()) {
            // Collinear overlaps share vertices and one pair of half-edges.
            for (QPointF p : {b.a,b.b}) { const qreal t=dot(p-a.a,u)/dot(u,u); if (t>0 && t<1) { a.cuts<<t; ++cutCount; } }
            for (QPointF p : {a.a,a.b}) { const qreal t=dot(p-b.a,v)/dot(v,v); if (t>0 && t<1) { b.cuts<<t; ++cutCount; } }
        }
        if (cutCount>32768) { result.error=QStringLiteral("Live Paint: simplify the boundaries first (too many intersections)"); return result; }
    }
    QList<QPointF> vertices; QList<QList<int>> outgoing;
    QMap<QPair<qint64,qint64>,QList<int>> buckets;
    auto vertex = [&](QPointF p) {
        const qint64 x=qRound64(p.x()/epsilon),y=qRound64(p.y()/epsilon);
        for (int dx=-1;dx<=1;++dx) for (int dy=-1;dy<=1;++dy)
            for (int i : buckets.value({x+dx,y+dy})) if (QLineF(p,vertices[i]).length()<=epsilon*2) return i;
        const int i=vertices.size(); vertices<<p; outgoing<<QList<int>{}; buckets[{x,y}]<<i; return i;
    };
    QList<Edge> edges; QMap<QPair<int,int>,int> edgeMap;
    for (Segment &s : segments) {
        std::sort(s.cuts.begin(),s.cuts.end());
        for (int i=1;i<s.cuts.size();++i) {
            if (s.cuts[i]-s.cuts[i-1]<1e-10) continue;
            const int a=vertex(s.a+(s.b-s.a)*s.cuts[i-1]),b=vertex(s.a+(s.b-s.a)*s.cuts[i]);
            if (a==b) continue;
            int e=edgeMap.value({a,b},-1);
            if (e<0) {
                e=edges.size(); edges<<Edge{a,b,{},s.position+s.cuts[i-1]}<<Edge{b,a,{},s.position+s.cuts[i-1]};
                outgoing[a]<<e; outgoing[b]<<e+1; edgeMap[{a,b}]=e; edgeMap[{b,a}]=e+1;
            }
            if (s.open) { edges[e].sides[s.source]=1; edges[e^1].sides[s.source]=-1; }
        }
    }
    for (int i=0;i<outgoing.size();++i) std::sort(outgoing[i].begin(),outgoing[i].end(),[&](int a,int b) {
        const QPointF u=vertices[edges[a].b]-vertices[i],v=vertices[edges[b].b]-vertices[i];
        return std::atan2(u.y(),u.x())<std::atan2(v.y(),v.x());
    });
    // Follow each original path through the planar graph. Only intersections
    // split a paintable edge; adaptive curve-flattening vertices do not.
    QMap<int,int> edgeOrdinals;
    PaintEdge current;
    auto flush=[&]{if(current.path.isEmpty())return;current.key=QStringLiteral("edge:%1:%2").arg(current.source).arg(edgeOrdinals[current.source]++);result.edges<<current;current=PaintEdge();};
    for(const Segment &s:segments) {
        if(s.source<=0)continue;
        for(int i=1;i<s.cuts.size();++i) {
            if(s.cuts[i]-s.cuts[i-1]<1e-10)continue;
            const QPointF a=s.a+(s.b-s.a)*s.cuts[i-1],b=s.a+(s.b-s.a)*s.cuts[i];
            const int v=vertex(a);
            if(current.source!=s.source||QLineF(current.path.currentPosition(),a).length()>epsilon||outgoing[v].size()!=2)flush();
            if(current.path.isEmpty()){current.source=s.source;current.start=s.position+s.cuts[i-1];current.path.moveTo(a);}
            current.path.lineTo(b);current.end=s.position+s.cuts[i];
            if(outgoing[vertex(b)].size()!=2)flush();
        }
    }
    flush();
    QList<Loop> loops;
    for (int start=0;start<edges.size();++start) {
        if (edges[start].used) continue;
        QPolygonF polygon; QList<int> walked; int e=start;
        do {
            if (edges[e].used) break;
            edges[e].used=true; polygon<<vertices[edges[e].a]; walked<<e;
            const auto &out=outgoing[edges[e].b];
            const int reverse=out.indexOf(e^1); e=out[(reverse+out.size()-1)%out.size()];
        } while (e!=start);
        qreal area=0; for (int i=0;i<polygon.size();++i) area+=cross(polygon[i],polygon[(i+1)%polygon.size()]); area/=2;
        if (e!=start || std::abs(area)<epsilon*epsilon*10) continue;
        QPainterPath path; path.addPolygon(polygon); path.closeSubpath();
        loops<<Loop{path,area,walked};
    }
    QMap<QString,int> ordinals;
    for (const Loop &loop : loops) {
        if (loop.area<=0) continue;
        QPainterPath path=loop.path; QList<int> boundary=loop.edges;
        for (const Loop &hole : loops) {
            if (hole.area>=0 || -hole.area>=loop.area-epsilon*epsilon) continue;
            if (loop.path.contains(hole.path.pointAtPercent(0))) { path=path.subtracted(hole.path); boundary<<hole.edges; }
        }
        if (path.isEmpty()) continue;
        // Pick an interior point just to the left of a boundary edge.
        QPointF sample=path.boundingRect().center();
        for (int e : boundary) {
            const QPointF a=vertices[edges[e].a],b=vertices[edges[e].b],d=b-a;
            const qreal length=QLineF(a,b).length();
            const qreal step=std::min(length*.001,std::max(epsilon*10,qreal(.001)));
            const QPointF p=(a+b)/2+QPointF(-d.y(),d.x())*(step/length);
            if (path.contains(p)) { sample=p; break; }
        }
        QStringList key; QList<int> members;
        for (auto it=closed.cbegin();it!=closed.cend();++it) if (it->contains(sample)) { key<<QStringLiteral("c%1").arg(it.key()); members<<it.key(); }
        QSet<int> boundarySet(boundary.begin(),boundary.end()); QSet<QString> sides;
        for (int e : boundary) {
            if (boundarySet.contains(e^1)) continue; // a dangling line does not divide a face
            for (auto it=edges[e].sides.cbegin();it!=edges[e].sides.cend();++it)
                sides.insert(QStringLiteral("e%1%2").arg(it.key()).arg(it.value()>0?QLatin1Char('+'):QLatin1Char('-')));
        }
        key<<sides.values(); std::sort(key.begin(),key.end());
        const QString signature=key.join(QLatin1Char(','));
        result.faces<<Face{path,signature+QStringLiteral("#%1").arg(ordinals[signature]++),members};
    }
    return result;
}

const LivePaint::Result &LivePaint::regions(const Node *group) {
    static const Result empty;
    if (!group || !group->isLivePaint()) return empty;
    QList<Source> sources;
    for (const auto &c : group->children) if (c->livePaintSource>0 && c->visible)
        sources<<Source{c->livePaintSource,c->transform.map(c->localPath())};
    if (!group->livePaintCache) group->livePaintCache=std::make_shared<LivePaintCache>();
    auto &cache=*group->livePaintCache;
    bool same=cache.gap==group->livePaintGap && cache.sources.size()==sources.size();
    if (same) for (int i=0;i<sources.size();++i) if (sources[i].key!=cache.sources[i].key || sources[i].path!=cache.sources[i].path) { same=false; break; }
    if (!same) { cache.sources=sources; cache.gap=group->livePaintGap; cache.result=build(sources,cache.gap); }
    return cache.result;
}

const Node *LivePaint::owner(const Node *group, const Face &face) {
    const Node *best=nullptr; int bestScore=-1;
    const QStringList current=tokens(face.key);
    for (const auto &c : group->children) {
        if (c->livePaintFace.isEmpty() || c->livePaintFace.startsWith(QLatin1String("edge:"))) continue;
        int score=-1;
        if (c->livePaintFace==face.key) score=100000;
        else {
            const QStringList previous=tokens(c->livePaintFace);
            int common=0; for (const QString &t : previous) if (current.contains(t)) ++common;
            // Splits inherit their old face; merges choose the most recently
            // painted compatible face. Unrelated or vanished regions stay empty.
            if (common>0 && (common==previous.size() || common==current.size())) score=common*100-std::abs(previous.size()-current.size());
        }
        if (score>=0 && (score>bestScore || (score==bestScore && (!best || c->livePaintOrder>best->livePaintOrder)))) { best=c.get(); bestScore=score; }
    }
    return best;
}

QPainterPath LivePaint::facePath(const Node *face) {
    if (!face->parent || !face->parent->isLivePaint()) return face->path.toPainterPath();
    QPainterPath path;
    if(face->livePaintFace.startsWith(QLatin1String("edge:"))) {
        for(const auto &edge:regions(face->parent).edges)if(edgeOwner(face->parent,edge)==face)path.addPath(edge.path);
        return path;
    }
    for (const Face &region : regions(face->parent).faces) if (owner(face->parent,region)==face) path.addPath(region.path);
    return path;
}

const Node *LivePaint::edgeOwner(const Node *group,const PaintEdge &edge) {
    const Node *best=nullptr;
    for(const auto &c:group->children)if(c->livePaintFace==edge.key&&(!best||c->livePaintOrder>best->livePaintOrder))best=c.get();
    return best;
}
QPainterPath LivePaint::boundaryPath(const Node *source) {
    if(!source->parent||!source->parent->isLivePaint()||source->livePaintSource<=0)return source->localPath();
    QPainterPath path;bool altered=false;
    for(const auto &edge:regions(source->parent).edges)if(edge.source==source->livePaintSource){if(edgeOwner(source->parent,edge))altered=true;else path.addPath(edge.path);}
    return altered?source->transform.inverted().map(path):source->localPath();
}
