#include "backend.h"
#include "macrorecorder.h"
#include <cmath>

bool Backend::perspectiveActive() const {
    const int i=activeGridIndex(); return i>=0 && m_doc->grids[i].isPerspective();
}
PerspectiveGrid Backend::perspectiveGrid() const {
    return perspectiveActive() ? m_doc->grids[activeGridIndex()].perspective : PerspectiveGrid();
}
QVariantMap Backend::perspectiveSettings() const {
    const auto p=perspectiveGrid();
    return {{"points",p.twoPoint ? 2 : 1},{"plane",p.plane},{"drawing",p.drawing},{"x",p.origin.x()},{"y",p.origin.y()},{"horizon",p.horizon},{"left",p.left},{"right",p.right}};
}
void Backend::makePerspectiveGrid(int points) {
    CommandScope record(this,QStringLiteral("makePerspectiveGrid"),{points});
    if (points!=1 && points!=2) return;
    const QRectF r=m_doc->artboards.isEmpty() ? QRectF(0,0,800,600) : m_doc->artboards.first().rect;
    const qreal w=std::max<qreal>(100,r.width()), h=std::max<qreal>(100,r.height());
    Grid g; g.id=m_doc->nextGridId(); g.kind=QStringLiteral("perspective%1").arg(points);
    g.name=tr("%1-point perspective %2").arg(points).arg(m_doc->grids.size()+1);
    g.size=std::max<qreal>(10,std::round(w/20));
    auto &p=g.perspective; p.twoPoint=points==2; p.origin={p.twoPoint ? r.center().x() : r.left()+w*.65,r.top()+h*.85};
    p.horizon=r.top()+h*.3; p.left=p.twoPoint ? r.left()+w*.05 : r.center().x(); p.right=r.left()+w*.95;
    QList<Grid> next=m_doc->grids; next<<g; commitGrids(next,g.id,tr("Create Perspective Grid"));
    setShowGrid(true); setSnapToGrid(true); setTool(QStringLiteral("perspective"));
    setStatus(tr("Drag the horizon, vanishing points or front origin. Choose a plane, then draw with the shape tools. Shift constrains on the plane."));
}
void Backend::setPerspectiveSetting(const QString &key,const QVariant &value) {
    CommandScope record(this,QStringLiteral("setPerspectiveSetting"),{key,value});
    if (!perspectiveActive()) return;
    const auto before=perspectiveGrid(); auto p=before;
    if (key==QLatin1String("drawing")) p.drawing=value.toBool();
    else {
        bool ok=false; const qreal v=value.toDouble(&ok); if (!ok || !std::isfinite(v)) return;
        if (key==QLatin1String("plane")) { if (v!=std::floor(v)) return; p.plane=int(v); }
        else if (key==QLatin1String("x")) p.origin.setX(v);
        else if (key==QLatin1String("y")) p.origin.setY(v);
        else if (key==QLatin1String("horizon")) p.horizon=v;
        else if (key==QLatin1String("left")) p.left=v;
        else if (key==QLatin1String("right")) p.right=v;
        else return;
    }
    if (!p.valid()) { setStatus(tr("Keep the origin below the horizon and between the two vanishing points.")); return; }
    commitPerspective(before,p);
}
void Backend::commitPerspective(const PerspectiveGrid &before,const PerspectiveGrid &after) {
    if (!perspectiveActive() || !after.valid()) return;
    auto next=m_doc->grids; m_doc->grids[activeGridIndex()].perspective=before;
    next[activeGridIndex()].perspective=after;
    commitGrids(next,m_doc->activeGrid,tr("Edit Perspective Grid"));
    emit viewChanged(); emit sceneChanged();
}
