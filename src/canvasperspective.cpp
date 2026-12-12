#include "canvasitem.h"
#include "backend.h"
#include "overlaypainter.h"
#include <QLineF>
#include <algorithm>
#include <cmath>

void VectorCanvas::perspectivePress(const QPointF &view) {
    if (!m_backend->perspectiveActive() || !m_backend->showGrid()) return;
    const auto g=m_backend->perspectiveGrid(); const QTransform t=viewTransform();
    const QPointF horizon(g.origin.x(),g.horizon);
    const QList<QPointF> handles={g.origin,{g.left,g.horizon},{g.right,g.horizon},horizon};
    m_perspectiveHandle=-1;
    for (int i=0;i<handles.size();++i) {
        if (i==2 && !g.twoPoint) continue;
        if (QLineF(view,t.map(handles[i])).length()<=11) { m_perspectiveHandle=i; break; }
    }
    if (m_perspectiveHandle<0) return;
    m_perspectiveBefore=g; m_perspectiveGridId=m_backend->activeGridId(); setMode(Mode::PerspectiveHandle);
}
void VectorCanvas::perspectiveMove(const QPointF &doc) {
    if (m_backend->activeGridId()!=m_perspectiveGridId) return;
    auto g=m_perspectiveBefore;
    if (m_perspectiveHandle==0) {
        g.origin=doc; g.origin.setY(std::max(g.horizon+10,g.origin.y()));
        if (g.twoPoint) g.origin.setX(std::clamp(g.origin.x(),g.left+10,g.right-10));
    } else if (m_perspectiveHandle==1) g.left=g.twoPoint ? std::min(doc.x(),g.origin.x()-10) : doc.x();
    else if (m_perspectiveHandle==2) g.right=std::max(doc.x(),g.origin.x()+10);
    else if (m_perspectiveHandle==3) g.horizon=std::min(doc.y(),g.origin.y()-10);
    if (!g.valid()) return;
    auto *d=m_backend->document(); const int i=d->gridIndex(m_perspectiveGridId); if (i<0) return;
    d->grids[i].perspective=g; emit m_backend->viewChanged(); update();
}
void VectorCanvas::perspectiveFinish(bool cancel) {
    auto *d=m_backend->document(); const int i=d->gridIndex(m_perspectiveGridId);
    if (i>=0) {
        const auto after=d->grids[i].perspective;
        d->grids[i].perspective=m_perspectiveBefore;
        if (!cancel && m_backend->activeGridId()==m_perspectiveGridId) m_backend->commitPerspective(m_perspectiveBefore,after);
        else { emit m_backend->viewChanged(); emit m_backend->sceneChanged(); }
    }
    m_perspectiveHandle=-1; m_perspectiveGridId.clear(); update();
}
bool VectorCanvas::projectDrawnNode(Node *n) {
    if (!m_perspectiveDraw) return true;
    const QPainterPath path=m_drawPlane.projectPath(n->localPath());
    if (path.isEmpty()) { m_backend->setStatus(tr("The shape crosses the perspective plane's near limit. Draw farther from the vanishing line.")); return false; }
    n->type=NodeType::Path; n->path=PathData::fromPainterPath(path);
    n->extraAttrs.remove(QStringLiteral("omavector:shape"));
    return true;
}
void VectorCanvas::drawPerspectiveGrid(OverlayPainter &p) {
    const auto g=m_backend->perspectiveGrid(); if (!g.valid()) return;
    p.save(); p.setRenderHint(QPainter::Antialiasing,true); p.setBrush(Qt::NoBrush);
    const QTransform t=viewTransform();
    const QRectF vis=t.inverted().mapRect(QRectF(0,0,width(),height()));
    const qreal size=std::max<qreal>(1,m_backend->gridSize());
    const QColor colors[]={QColor(73,159,255),QColor(242,147,55),QColor(84,190,121)};
    auto line=[&](const QPointF &a,const QPointF &b){ p.drawLine(t.map(a),t.map(b)); };
    // Bounded lattice, with distance-dependent thinning near the horizon.
    // Each line uses exactly the same plane mapping as drawing and snapping.
    const qreal extent=std::max<qreal>(size*20,QLineF(g.origin,{g.left,g.horizon}).length()*4);
    const int count=std::clamp(int(std::ceil(extent/size)),20,100);
    for (int plane=0;plane<3;++plane) {
        QColor c=colors[plane]; c.setAlpha(plane==g.plane ? 105 : 30); p.setPen(QPen(c,1));
        const bool front=!g.twoPoint && plane==0;
        for (int axis=0;axis<2;++axis) {
            QPointF previous; bool havePrevious=false;
            for (int i=-count;i<=count;++i) {
                const qreal k=i*size;
                QPointF a,b,mid;
                const qreal low=front ? -count*size : 0, high=count*size;
                QPointF la,lb;
                if (plane<2 && !front) { const qreal height=(g.origin.y()-g.horizon)*1.3; la=axis ? QPointF(0,k) : QPointF(k,-height); lb=axis ? QPointF(high,k) : QPointF(k,0); if ((!axis && i<0) || (axis && (k>0 || k < -height))) continue; }
                else { la=axis ? QPointF(low,k) : QPointF(k,low); lb=axis ? QPointF(high,k) : QPointF(k,high); if (!front && i<0) continue; }
                if (!g.project(la,&a,plane) || !g.project(lb,&b,plane) || !g.project((la+lb)*.5,&mid,plane)) continue;
                if (havePrevious && QLineF(t.map(previous),t.map(mid)).length()<5) continue;
                previous=mid; havePrevious=true; line(a,b);
            }
        }
    }
    p.setPen(QPen(QColor(180,185,200,150),1,Qt::DashLine));
    line({vis.left(),g.horizon},{vis.right(),g.horizon});
    if (m_backend->tool()==QLatin1String("perspective")) {
        const QList<QPointF> handles={g.origin,{g.left,g.horizon},{g.right,g.horizon},{g.origin.x(),g.horizon}};
        const QStringList labels={tr("Origin"),g.twoPoint ? tr("Left VP") : tr("Vanishing point"),tr("Right VP"),tr("Horizon")};
        QFont font(m_fontFamily); font.setPixelSize(11); p.setFont(font);
        for (int i=0;i<handles.size();++i) {
            if (i==2 && !g.twoPoint) continue;
            QPointF at=t.map(handles[i]);
            // One-point VP and horizon can coincide: put the horizon grip
            // farther along the line while preserving its world-space y.
            if (i==3 && QLineF(handles[1],handles[3]).length()*m_zoom<30) at=t.map(QPointF(g.origin.x()+80/m_zoom,g.horizon));
            p.setPen(QPen(i==m_perspectiveHandle ? m_accent : m_labelColor,1.5)); p.setBrush(QColor(25,30,40));
            p.drawEllipse(at,6,6); p.drawText(at+QPointF(10,-9),labels[i]);
        }
    }
    p.restore();
}
