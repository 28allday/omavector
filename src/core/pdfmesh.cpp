#include "pdfmesh.h"
#include "readbudget.h"
#include <QHash>
#include <QSet>
#include <array>
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace {
// Every primitive produces at least one editable cell. A separate smaller
// primitive cap rejects large, simple meshes that fit the output budget.
constexpr int maxCells = 65536, maxPrimitives = maxCells;
struct Bits {
    const QByteArray &data; qsizetype at = 0;
    qsizetype remaining() const { return data.size()*8-at; }
    quint32 read(int count) {
        if (count < 1 || count > 32 || remaining() < count) throw std::runtime_error("Incomplete mesh data");
        quint32 value = 0;
        for (int i = 0; i < count; ++i, ++at) value = (value << 1) | ((uchar(data[at/8]) >> (7-at%8)) & 1);
        return value;
    }
    void align() { at = (at+7)&~qsizetype(7); }
    bool padding() const {
        return remaining() < 8;
    }
};
using Values = std::vector<double>;
struct Vertex { QPointF pos; Values values; };
struct Surface {
    MeshGradient boundary;
    std::array<QPointF,16> controls{};
    std::array<Values,4> values;
    bool tensor = false;
    QPointF point(double u, double v) const {
        if (!tensor) return boundary.pointAt(0,0,u,v);
        const std::array<double,4> a{(1-u)*(1-u)*(1-u),3*u*(1-u)*(1-u),3*u*u*(1-u),u*u*u};
        const std::array<double,4> b{(1-v)*(1-v)*(1-v),3*v*(1-v)*(1-v),3*v*v*(1-v),v*v*v};
        // Stream order walks around the boundary, then the four interiors.
        constexpr int indices[4][4] = {{0,1,2,3},{11,12,13,4},{10,15,14,5},{9,8,7,6}};
        QPointF p;
        for (int r=0;r<4;++r) for (int c=0;c<4;++c) p += controls[indices[r][c]] * (a[c]*b[r]);
        return p;
    }
    Values components(double u, double v) const {
        Values out(values[0].size());
        for (size_t i=0;i<out.size();++i) out[i] = (1-v)*((1-u)*values[0][i]+u*values[1][i]) + v*((1-u)*values[3][i]+u*values[2][i]);
        return out;
    }
};
MeshGradient boundary(const std::array<QPointF,16> &p) {
    MeshGradient m=MeshGradient::grid(QRectF(0,0,1,1),1,1,Qt::black);
    m.corner(0,0).pos=p[0]; m.corner(0,1).pos=p[3]; m.corner(1,1).pos=p[6]; m.corner(1,0).pos=p[9];
    m.hEdges[0]={p[1],p[2]}; m.hEdges[1]={p[8],p[7]}; m.vEdges[0]={p[11],p[10]}; m.vEdges[1]={p[4],p[5]};
    return m;
}
Surface triangle(const Vertex &a, const Vertex &b, const Vertex &c) {
    Surface s; s.values={a.values,b.values,c.values,c.values};
    const std::array<QPointF,4> corners{a.pos,b.pos,c.pos,c.pos};
    for (int i=0;i<4;++i) {
        s.controls[i*3]=corners[i];
        s.controls[i*3+1]=corners[i]+(corners[(i+1)%4]-corners[i])/3;
        s.controls[i*3+2]=corners[i]+(corners[(i+1)%4]-corners[i])*2/3;
    }
    s.boundary=boundary(s.controls); return s;
}
MeshGradient::Edge edge(const QPointF &p0,const QPointF &a,const QPointF &b,const QPointF &p3) {
    // Cubic interpolation at 0, 1/3, 2/3, 1; exact for tensor iso-curves.
    return {(p0*-5+a*18-b*9+p3*2)/6,(p0*2-a*9+b*18-p3*5)/6};
}
double linear(double v) { return v <= .04045 ? v/12.92 : std::pow((v+.055)/1.055,2.4); }
double encoded(double v) { return v <= .0031308 ? 12.92*v : 1.055*std::pow(v,1/2.4)-.055; }
std::array<double,3> rgb(const QColor &c) { return {c.redF(),c.greenF(),c.blueF()}; }
bool accurate(const Surface &s,const MeshGradient &m,const PdfMesh::Parameters &p,const PdfMesh::Color &color) {
    const int n=m.rows;
    for (int r=0;r<n;++r) for (int c=0;c<n;++c) {
        const auto a=rgb(m.corner(r,c).color),b=rgb(m.corner(r,c+1).color),cc=rgb(m.corner(r+1,c+1).color),d=rgb(m.corner(r+1,c).color);
        for (double v : {.25,.5,.75}) for (double u : {.25,.5,.75}) {
            const double su=(c+u)/n,sv=(r+v)/n;
            const QPointF delta=p.toPage.map(s.point(su,sv))-p.toPage.map(m.pointAt(r,c,u,v));
            if (!std::isfinite(delta.x()) || !std::isfinite(delta.y()) || std::hypot(delta.x(),delta.y())>.01) return false;
            const auto expected=rgb(color(s.components(su,sv)));
            for (int i=0;i<3;++i) {
                const double actual=encoded((1-v)*((1-u)*linear(a[i])+u*linear(b[i]))+v*((1-u)*linear(d[i])+u*linear(cc[i])));
                if (!std::isfinite(expected[i]) || std::abs(actual-expected[i])>1.25/255) return false;
            }
        }
    }
    return true;
}
// Exact restriction of the tensor net to a sampled colour cell. Geometry
// must not be approximated merely because colour conversion needs subdivision.
MeshGradient::Tensor tensorRegion(const Surface &surface,double u0,double u1,double v0,double v1) {
    constexpr int order[]={0,1,2,3,11,12,13,4,10,15,14,5,9,8,7,6};
    MeshGradient::Tensor net{};
    for(int i=0;i<16;++i)net[i]=surface.controls[order[i]];
    const auto split=[&](bool vertical,double t,bool right){
        for(int k=0;k<4;++k){
            std::array<QPointF,4> p,left{},end{};
            for(int i=0;i<4;++i)p[i]=net[vertical?i*4+k:k*4+i];
            left[0]=p[0];end[3]=p[3];
            for(int level=1;level<4;++level){
                for(int i=0;i<4-level;++i)p[i]=p[i]*(1-t)+p[i+1]*t;
                left[level]=p[0];end[3-level]=p[3-level];
            }
            for(int i=0;i<4;++i)net[vertical?i*4+k:k*4+i]=(right?end:left)[i];
        }
    };
    if(u1<1)split(false,u1,false);
    if(u0>0)split(false,u0/u1,true);
    if(v1<1)split(true,v1,false);
    if(v0>0)split(true,v0/v1,true);
    return net;
}
MeshGradient sample(const Surface &s,int n,const PdfMesh::Color &color) {
    MeshGradient m=MeshGradient::grid(QRectF(0,0,1,1),n,n,Qt::black);
    for (int r=0;r<=n;++r) for (int c=0;c<=n;++c) m.corner(r,c)={s.point(double(c)/n,double(r)/n),color(s.components(double(c)/n,double(r)/n))};
    for (int r=0;r<=n;++r) for (int c=0;c<n;++c) {
        const double v=double(r)/n;
        m.hEdges[m.hEdgeIndex(r,c)]=edge(m.corner(r,c).pos,s.point((c+1.0/3)/n,v),s.point((c+2.0/3)/n,v),m.corner(r,c+1).pos);
    }
    for (int r=0;r<n;++r) for (int c=0;c<=n;++c) {
        const double u=double(c)/n;
        m.vEdges[m.vEdgeIndex(r,c)]=edge(m.corner(r,c).pos,s.point(u,(r+1.0/3)/n),s.point(u,(r+2.0/3)/n),m.corner(r+1,c).pos);
    }
    if(s.tensor)for(int r=0;r<n;++r)for(int c=0;c<n;++c){
        const auto net=tensorRegion(s,double(c)/n,double(c+1)/n,double(r)/n,double(r+1)/n);
        m.tensorInteriors.insert(r*n+c,{net[5],net[6],net[9],net[10]});
    }
    return m;
}
// Patches that tile a compatible grid are one mesh, regardless of stream order. A writer with no other
// way to say "gradient mesh" lists its cells; opened cell by cell they would be
// that many objects, with a seam wherever two of them meet.
void stitch(PdfMesh::Result &result) {
    const int count=int(result.meshes.size());
    if (count<2 || result.resampled || result.sourceComponents.size()!=count) return;
    QRectF extent;
    for (int i=0;i<count;++i) {
        const auto &m=result.meshes[i];
        if (m.rows!=1 || m.cols!=1 || !m.isValid() || result.sourceComponents[i].size()!=4) return;
        extent=i?extent.united(m.bounds()):m.bounds();
    }
    const double tolerance=1e-6*std::max({extent.width(),extent.height(),1e-9});
    auto near=[&](const QPointF &a,const QPointF &b){ return std::hypot(a.x()-b.x(),a.y()-b.y())<=tolerance; };
    auto sameEdge=[&](const MeshGradient::Edge &a,const MeshGradient::Edge &b){ return near(a.h1,b.h1) && near(a.h2,b.h2); };
    auto sameValues=[&](int a,int ai,int b,int bi){
        const auto &x=result.sourceComponents[a][ai],&y=result.sourceComponents[b][bi];
        if (x.size()!=y.size()) return false;
        for (size_t i=0;i<x.size();++i) if (std::abs(x[i]-y[i])>1e-4) return false;
        return true;
    };
    // Corners of a single patch, row-major: 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right.
    auto rightOf=[&](int a,int b){ const auto &l=result.meshes[a],&r=result.meshes[b];
        return near(l.corners[1].pos,r.corners[0].pos) && near(l.corners[3].pos,r.corners[2].pos) && sameEdge(l.vEdges[1],r.vEdges[0]) && sameValues(a,1,b,0) && sameValues(a,3,b,2); };
    auto below=[&](int a,int b){ const auto &t=result.meshes[a],&u=result.meshes[b];
        return near(t.corners[2].pos,u.corners[0].pos) && near(t.corners[3].pos,u.corners[1].pos) && sameEdge(t.hEdges[1],u.hEdges[0]) && sameValues(a,2,b,0) && sameValues(a,3,b,1); };
    // Index the first corner so stitching stays bounded for large patch sets.
    // Adjacent buckets cover tolerance boundaries; complete edges and source
    // component values still have to agree before two patches may be joined.
    using Cell = QPair<qint64,qint64>;
    auto cell=[&](const QPointF &p) { return Cell(qint64(std::floor((p.x()-extent.left())/tolerance)),qint64(std::floor((p.y()-extent.top())/tolerance))); };
    QHash<Cell,QList<int>> starts;
    for(int i=0;i<count;++i) starts[cell(result.meshes[i].corners[0].pos)].append(i);
    QList<int> right(count,-1),belowNext(count,-1),left(count,-1),above(count,-1);
    for(int i=0;i<count;++i) {
        ReadBudget::checkpoint();
        for(bool horizontal:{true,false}) {
            const auto at=cell(result.meshes[i].corners[horizontal?1:2].pos);
            int found=-1, candidates=0;
            for(int y=-1;y<=1;++y)for(int x=-1;x<=1;++x)for(int next:starts.value({at.first+x,at.second+y})) {
                if(++candidates>64) return; // ambiguous/dense meshes remain individual patches
                if(next==i || !(horizontal?rightOf(i,next):below(i,next)))continue;
                if(found>=0)return;
                found=next;
            }
            if(found<0)continue;
            auto &forward=horizontal?right:belowNext;auto &backward=horizontal?left:above;
            if(backward[found]>=0)return;
            forward[i]=found;backward[found]=i;
        }
    }
    int first=-1;
    for(int i=0;i<count;++i)if(left[i]<0&&above[i]<0){if(first>=0)return;first=i;}
    if(first<0)return;
    QList<int> order; QSet<int> visited; int cols=0,rows=0;
    for(int row=first;row>=0;row=belowNext[row]) {
        int width=0;
        for(int next=row;next>=0;next=right[next]) {
            if(visited.contains(next))return;
            visited.insert(next);order.append(next);++width;
        }
        if(rows && width!=cols)return;
        cols=width;++rows;
    }
    if(order.size()!=count)return;
    for (int r=0;r<rows;++r) for (int c=0;c<cols;++c) {
        if (c && !rightOf(order[r*cols+c-1],order[r*cols+c])) return;
        if (r && !below(order[(r-1)*cols+c],order[r*cols+c])) return;
    }
    MeshGradient whole=MeshGradient::grid(QRectF(0,0,1,1),rows,cols,Qt::black);
    whole.bicubic=result.meshes.first().bicubic;
    QList<std::vector<double>> source;
    for (int r=0;r<=rows;++r) for (int c=0;c<=cols;++c) {
        const int pr=std::min(r,rows-1),pc=std::min(c,cols-1),patch=order[pr*cols+pc],local=(r-pr)*2+(c-pc);
        whole.corner(r,c)=result.meshes[patch].corners[local]; source.append(result.sourceComponents[patch][local]);
    }
    for (int r=0;r<=rows;++r) for (int c=0;c<cols;++c) { const int pr=std::min(r,rows-1); whole.hEdges[whole.hEdgeIndex(r,c)]=result.meshes[order[pr*cols+c]].hEdges[r-pr]; }
    for (int r=0;r<rows;++r) for (int c=0;c<=cols;++c) { const int pc=std::min(c,cols-1); whole.vEdges[whole.vEdgeIndex(r,c)]=result.meshes[order[r*cols+pc]].vEdges[c-pc]; }
    for(int r=0;r<rows;++r)for(int c=0;c<cols;++c){
        const auto &patch=result.meshes[order[r*cols+c]];
        const auto interior=patch.tensorInteriors.constFind(0);
        if(interior!=patch.tensorInteriors.cend())whole.tensorInteriors.insert(r*cols+c,*interior);
    }
    if (!whole.isValid()) return;
    result.meshes={whole}; result.sourceComponents={source};
}
}

PdfMesh::Result PdfMesh::decode(const QByteArray &data,const Parameters &p,const Color &color) {
    Result result;
    try {
        auto allowed=[](int value,std::initializer_list<int> set){return std::find(set.begin(),set.end(),value)!=set.end();};
        if (p.type<4 || p.type>7 || !allowed(p.coordinateBits,{1,2,4,8,12,16,24,32}) || !allowed(p.componentBits,{1,2,4,8,12,16}) ||
            (p.type!=5 && !allowed(p.flagBits,{2,4,8})) || p.components<1 || p.components>32 || p.decode.size()!=size_t(4+2*p.components) ||
            (p.type==5 && (p.verticesPerRow<2 || p.verticesPerRow>maxPrimitives))) throw std::runtime_error("Invalid mesh parameters");
        for (double value:p.decode) if (!std::isfinite(value) || std::abs(value)>1e8) throw std::runtime_error("Invalid mesh decode range");
        if (data.size()>16LL*1024*1024) throw std::runtime_error("Mesh data exceeds 16 MiB");
        Bits bits{data}; int primitives=0;
        auto value=[&](int count,int pair){ return p.decode[pair]+double(bits.read(count))/double((quint64(1)<<count)-1)*(p.decode[pair+1]-p.decode[pair]); };
        auto position=[&](){ const double x=value(p.coordinateBits,0),y=value(p.coordinateBits,2); return QPointF(x,y); };
        auto components=[&](){ Values v; for(int i=0;i<p.components;++i) v.push_back(value(p.componentBits,4+2*i)); return v; };
        auto vertex=[&](){ Vertex v; v.pos=position(); v.values=components(); bits.align(); return v; };
        auto append=[&](const Surface &surface){
            ReadBudget::checkpoint();
            if (++primitives>maxPrimitives) throw std::runtime_error("Mesh exceeds 65536 triangles or patches");
            int n=1; MeshGradient m;
            while (true) {
                if (result.cells+n*n>maxCells) throw std::runtime_error("Mesh exceeds 65536 editable cells");
                m=sample(surface,n,color);
                if (accurate(surface,m,p,color)) break;
                if (n==64) { result.samplingLimit=true; break; }
                n*=2;
            }
            QList<std::vector<double>> source;
            for(int r=0;r<=n;++r)for(int c=0;c<=n;++c)source.append(surface.components(double(c)/n,double(r)/n));
            result.sourceComponents.append(source);
            result.resampled |= n>1; result.cells+=n*n; result.meshes.append(std::move(m));
        };
        if (p.type==4) {
            std::array<Vertex,3> previous; bool havePrevious=false;
            while (bits.remaining()) {
                const int flag=int(bits.read(p.flagBits))&3; Vertex v=vertex();
                if (flag==0) {
                    previous[0]=std::move(v);
                    bits.read(p.flagBits); previous[1]=vertex();
                    bits.read(p.flagBits); previous[2]=vertex(); havePrevious=true;
                } else if (havePrevious && (flag==1 || flag==2)) {
                    if (flag==1) previous[0]=previous[1];
                    previous[1]=previous[2]; previous[2]=std::move(v);
                } else throw std::runtime_error("Invalid triangle continuation flag");
                append(triangle(previous[0],previous[1],previous[2]));
            }
        } else if (p.type==5) {
            std::vector<Vertex> previous,row;
            while (bits.remaining()) {
                row.push_back(vertex());
                if (row.size()!=size_t(p.verticesPerRow)) continue;
                if (!previous.empty()) for (int c=0;c<p.verticesPerRow-1;++c) {
                    append(triangle(previous[c],previous[c+1],row[c]));
                    append(triangle(previous[c+1],row[c],row[c+1]));
                }
                previous=std::move(row); row.clear();
            }
            if (!row.empty() || primitives==0) throw std::runtime_error("Incomplete mesh lattice");
        } else {
            Surface previous; bool havePrevious=false;
            while (bits.remaining() && !bits.padding()) {
                const int flag=int(bits.read(p.flagBits))&3;
                Surface s; s.tensor=p.type==7;
                if (flag) {
                    if (!havePrevious) throw std::runtime_error("Patch continuation has no preceding patch");
                    for (int i=0;i<4;++i) s.controls[i]=previous.controls[(3*flag+i)%12];
                    s.values[0]=previous.values[flag]; s.values[1]=previous.values[(flag+1)%4];
                }
                for (int i=flag?4:0;i<(s.tensor?16:12);++i) s.controls[i]=position();
                for (int i=flag?2:0;i<4;++i) s.values[i]=components();
                bits.align(); // each complete patch occupies whole bytes
                s.boundary=boundary(s.controls); append(s); previous=std::move(s); havePrevious=true;
            }
        }
        if (!primitives) throw std::runtime_error("The mesh contains no complete patches");
        stitch(result);
    } catch (const std::exception &e) { result.meshes.clear(); result.sourceComponents.clear(); result.cells=0; result.error=QString::fromUtf8(e.what()); }
    return result;
}
