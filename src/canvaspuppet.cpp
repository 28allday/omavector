#include "canvasitem.h"
#include "backend.h"
#include "core/puppet.h"
#include "overlaypainter.h"
#include <QPen>
#include <cmath>

void VectorCanvas::puppetPress(const QPointF &view,int modifiers) {
    Node *n=m_backend->selectedNodes().size()==1?m_backend->selectedNodes().front():nullptr;
    if (n && m_backend->canPuppetWarp()) {
        const int effect=Backend::puppetIndex(n);
        if (effect>=0) {
            const PuppetWarp warp=PuppetWarp::fromParameters(n->style.effects[effect].params);
            int hit=-1; qreal distance=10;
            for (int i=0;i<warp.pins.size();++i) {
                const qreal d=QLineF(docToView(n->worldTransform().map(warp.pins[i].pos)),view).length();
                if (d<=distance) { hit=i; distance=d; }
            }
            if (hit>=0) {
                if (modifiers & int(Qt::AltModifier)) { m_backend->removePuppetPin(hit); update(); return; }
                m_backend->setSelectedPuppetPin(hit); m_puppetNode=n->id; m_puppetBefore=n->props();
                m_puppetToDoc=n->worldTransform(); m_puppetEffect=effect; m_puppetPin=hit;
                if (m_puppetToDoc.isInvertible()) setMode(Mode::PuppetPin);
                update(); return;
            }
        }
    }
    if (!n || !m_backend->canPuppetWarp() || !n->worldBounds().adjusted(-3,-3,3,3).contains(m_pressDoc)) {
        const QString id=m_backend->hitTest(m_pressDoc,5/m_zoom,true);
        if (id.isEmpty()) { m_backend->clearSelection(); update(); return; }
        m_backend->select(id,false); n=m_backend->document()->find(id);
    }
    if (!n || !m_backend->canPuppetWarp()) { m_backend->setStatus(tr("Puppet Warp works on one vector shape or compound path. Select a path inside a group, or outline formatted text first.")); return; }
    bool invertible=false; const QTransform inv=n->worldTransform().inverted(&invertible); if (!invertible) return;
    if (modifiers & int(Qt::AltModifier)) return;
    auto *history=m_backend->document()->undoStack(); const bool create=Backend::puppetIndex(n)<0;
    if (create) { history->beginMacro(tr("Add Puppet Pin")); m_backend->makePuppetWarp(); }
    const QPointF local=inv.map(m_pressDoc); m_backend->addPuppetPin(local.x(),local.y());
    if (create) history->endMacro();
    update();
}
void VectorCanvas::puppetMove(const QPointF &doc,int modifiers) {
    if (!m_dragStarted) return;
    Node *n=m_backend->document()->find(m_puppetNode); if (!n || n->effectivelyLocked()) return;
    PuppetWarp warp=PuppetWarp::fromParameters(m_puppetBefore.style.effects.value(m_puppetEffect).params);
    if (!warp.isValid() || m_puppetPin<0 || m_puppetPin>=warp.pins.size()) return;
    QPointF delta=doc-m_pressDoc;
    if (modifiers & int(Qt::ShiftModifier)) { if (std::abs(delta.x())>=std::abs(delta.y())) delta.setY(0); else delta.setX(0); }
    const QTransform inverse=m_puppetToDoc.inverted();
    const QPointF position=warp.pins[m_puppetPin].pos+inverse.map(m_pressDoc+delta)-inverse.map(m_pressDoc);
    if (!PuppetWarp::finitePoint(position)) return;
    warp.pins[m_puppetPin].pos=position;
    NodeProps after=m_puppetBefore; after.style.effects[m_puppetEffect].params=warp.parameters(); n->setProps(after);
    update();
}
void VectorCanvas::puppetFinish() {
    Node *n=m_backend->document()->find(m_puppetNode); if (!n) return;
    const NodeProps after=n->props();
    if (after!=m_puppetBefore) m_backend->commitProps(n->id,m_puppetBefore,after,tr("Move Puppet Pin"));
    m_puppetNode.clear(); update();
}
void VectorCanvas::puppetCancel() {
    if (Node *n=m_backend->document()->find(m_puppetNode)) n->setProps(m_puppetBefore);
    m_puppetNode.clear(); update();
}
void VectorCanvas::drawPuppetAnnotator(OverlayPainter &painter) {
    if (!m_backend->canPuppetWarp()) return;
    const Node *n=m_backend->selectedNodes().front(); const int index=Backend::puppetIndex(n); if (index<0) return;
    const PuppetWarp warp=PuppetWarp::fromParameters(n->style.effects[index].params); if (!warp.isValid()) return;
    painter.save(); painter.setRenderHint(QPainter::Antialiasing,true);
    for (int i=0;i<warp.pins.size();++i) {
        const QPointF pos=docToView(n->worldTransform().map(warp.pins[i].pos)),rest=docToView(n->worldTransform().map(warp.pins[i].home));
        if (QLineF(pos,rest).length()>4) { QPen line(QColor(100,190,245,150),1,Qt::DashLine); painter.setPen(line); painter.drawLine(rest,pos); }
        const bool selected=i==m_backend->selectedPuppetPin();
        painter.setBrush(QColor("#182233")); painter.setPen(QPen(Qt::white,1.5)); painter.drawEllipse(pos,selected?9:7,selected?9:7);
        painter.setBrush(selected?m_accent:QColor(Qt::white)); painter.setPen(Qt::NoPen); painter.drawEllipse(pos,4,4);
    }
    painter.restore();
}
