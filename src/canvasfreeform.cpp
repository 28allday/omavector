#include "canvasitem.h"
#include "backend.h"
#include "overlaypainter.h"
#include <QPen>

bool VectorCanvas::freeformOf(const Node **node, QTransform *toDoc) const {
    if (!m_backend || m_backend->selectedCount()!=1) return false;
    Node *n=m_backend->selectedNodes().front();
    const Paint *p=Backend::freeformPaint(n,m_backend->freeformTarget());
    if (!n->hasOwnStyle() || n->effectivelyLocked() || !n->effectivelyVisible() || !p || !p->isFreeform() || !p->freeform.isValid()) return false;
    const QRectF b=n->paintPath().boundingRect();
    const QTransform units=p->objectBounds?QTransform(std::max<qreal>(b.width(),1e-6),0,0,std::max<qreal>(b.height(),1e-6),b.x(),b.y()):QTransform();
    const QTransform t=p->gradientTransform*units*n->worldTransform();
    if (!t.isInvertible()) return false;
    if (node) *node=n;
    if (toDoc) *toDoc=t;
    return true;
}
bool VectorCanvas::freeformPress(const QPointF &view, int modifiers) {
    const Node *n=nullptr; QTransform transform;
    if (!freeformOf(&n,&transform)) return false;
    const QString target=m_backend->freeformTarget();
    const Paint *p=Backend::freeformPaint(const_cast<Node *>(n),target);
    int hit=-1;
    for (int i=0;i<p->freeform.points.size();++i)
        if (QLineF(docToView(transform.map(p->freeform.points[i].pos)),view).length()<=9) hit=i;
    if (hit>=0 && (modifiers & int(Qt::AltModifier))) { m_backend->removeFreeformPoint(target,hit); update(); return true; }
    if (hit>=0 && (modifiers & int(Qt::ShiftModifier))) { m_backend->connectFreeformPoints(target,m_backend->selectedFreeformPoint(),hit);m_backend->setSelectedFreeformPoint(hit);update();return true; }
    if (hit<0) {
        if (!n->worldPath().contains(m_pressDoc) || !m_backend->document()->clipAllows(n,m_pressDoc)) return false;
        const QPointF at=transform.inverted().map(m_pressDoc);
        m_backend->addFreeformPoint(target,at.x(),at.y()); update(); return true;
    }
    m_backend->setSelectedFreeformPoint(hit);
    m_freeformNode=n->id; m_freeformPaint=target; m_freeformBefore=n->props(); m_freeformToDoc=transform; m_freeformIndex=hit;
    setMode(Mode::FreeformPoint); update(); return true;
}
void VectorCanvas::drawFreeformAnnotator(OverlayPainter &painter) {
    const Node *n=nullptr; QTransform transform;
    if (!freeformOf(&n,&transform)) return;
    const auto &gradient=Backend::freeformPaint(const_cast<Node *>(n),m_backend->freeformTarget())->freeform;
    painter.save(); painter.setRenderHint(QPainter::Antialiasing,true);
    for(const auto &line:gradient.lines){const QPointF a=docToView(transform.map(gradient.points[line.a].pos)),b=docToView(transform.map(gradient.points[line.b].pos));painter.setPen(QPen(QColor("#273240"),4));painter.drawLine(a,b);painter.setPen(QPen(QColor("#27C2FF"),2));painter.drawLine(a,b);}
    for (int i=0;i<gradient.points.size();++i) {
        const QPointF v=docToView(transform.map(gradient.points[i].pos));
        painter.setBrush(Qt::NoBrush); painter.setPen(QPen(QColor("#273240"),2)); painter.drawEllipse(v,7.5,7.5);
        if (i==m_backend->selectedFreeformPoint()) { painter.setBrush(Qt::NoBrush); painter.setPen(QPen(QColor("#27C2FF"),2)); painter.drawEllipse(v,10,10); }
        painter.setBrush(m_backend->displayColor(gradient.points[i].color)); painter.setPen(QPen(Qt::white,2)); painter.drawEllipse(v,6,6);
    }
    painter.restore();
}
