#include "perspective.h"
#include <QLineF>
#include <algorithm>
#include <cmath>

namespace {
bool boundedCoordinate(qreal x) { return std::isfinite(x) && std::abs(x) <= 1e7; }
bool finitePoint(const QPointF &p) { return boundedCoordinate(p.x()) && boundedCoordinate(p.y()); }
}
bool PerspectiveGrid::valid() const {
    return finitePoint(origin) && boundedCoordinate(horizon) && boundedCoordinate(left) && boundedCoordinate(right)
        && origin.y() - horizon >= 10 && plane >= 0 && plane <= 2
        && (twoPoint ? (left <= origin.x()-10 && right >= origin.x()+10) : std::abs(left-origin.x()) >= 10);
}
QTransform PerspectiveGrid::transform(int which) const {
    if (!valid()) return {};
    const int p = which < 0 ? plane : which;
    const QPointF vl(left,horizon), vr(right,horizon);
    const qreal dl = std::max<qreal>(10,QLineF(origin,vl).length());
    const qreal dr = std::max<qreal>(10,QLineF(origin,vr).length());
    if (!twoPoint && p == 0) return QTransform::fromTranslate(origin.x(),origin.y());
    if (!twoPoint && p == 2) return QTransform(1,0,0, left/dl,horizon/dl,1/dl, origin.x(),origin.y(),1);
    if (p == 2) return QTransform(left/dl,horizon/dl,1/dl, right/dr,horizon/dr,1/dr, origin.x(),origin.y(),1);
    const QPointF v = twoPoint && p == 1 ? vr : vl;
    const qreal d = twoPoint && p == 1 ? dr : dl;
    return QTransform(v.x()/d,v.y()/d,1/d, 0,1,0, origin.x(),origin.y(),1);
}
bool PerspectiveGrid::project(const QPointF &p, QPointF *out, int which) const {
    if (!valid() || !finitePoint(p)) return false;
    const QTransform t = transform(which);
    if (t.m13()*p.x()+t.m23()*p.y()+t.m33() < .02) return false;
    const QPointF q = t.map(p);
    if (!finitePoint(q)) return false;
    if (out) *out=q;
    return true;
}
bool PerspectiveGrid::unproject(const QPointF &p, QPointF *out, int which) const {
    if (!valid() || !finitePoint(p)) return false;
    bool ok=false; const QTransform inv=transform(which).inverted(&ok);
    if (!ok || std::abs(inv.m13()*p.x()+inv.m23()*p.y()+inv.m33()) < 1e-9) return false;
    const QPointF q=inv.map(p); QPointF check;
    if (!project(q,&check,which) || QLineF(check,p).length() > .01) return false;
    if (out) *out=q;
    return true;
}
QPointF PerspectiveGrid::snap(const QPointF &p, qreal spacing) const {
    QPointF local,out;
    if (!std::isfinite(spacing) || spacing < 1 || !unproject(p,&local)) return p;
    local={std::round(local.x()/spacing)*spacing,std::round(local.y()/spacing)*spacing};
    return project(local,&out) ? out : p;
}
QPainterPath PerspectiveGrid::projectPath(const QPainterPath &p) const {
    if (p.isEmpty()) return {};
    const QRectF r=p.controlPointRect();
    for (const QPointF &q : {r.topLeft(),r.topRight(),r.bottomLeft(),r.bottomRight()}) if (!project(q,nullptr)) return {};
    return transform().map(p);
}
