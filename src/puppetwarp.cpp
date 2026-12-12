#include "backend.h"
#include "core/commands.h"
#include "core/effects.h"
#include "core/puppet.h"
#include "core/puppetscene.h"
#include "macrorecorder.h"
#include <algorithm>

int Backend::puppetIndex(const Node *n) {
    if (n)
        for (int i = n->style.effects.size() - 1; i >= 0; --i)
            if (n->style.effects[i].type == QLatin1String("puppet") && n->style.effects[i].enabled)
                return i;
    return -1;
}
bool Backend::canPuppetWarp() const {
    const auto nodes = selectedNodes();
    if (nodes.size() != 1 || partNode())
        return false;
    const Node *n = nodes.front();
    if (n->effectivelyLocked() || !n->effectivelyVisible() || n->isUse() || n->isLivePaintFace() ||
        n->livePaintSource > 0)
        return false;
    if (n->type == NodeType::Image || (n->isContainer() && !n->isCompound()))
        return PuppetScene::supported(n);
    if (n->type == NodeType::Text && (n->text.hasRuns() || !n->text.linkNext.isEmpty() || !n->text.linkPrev.isEmpty()))
        return false;
    const auto path = n->localPath();
    return !path.isEmpty() && path.elementCount() <= 8192;
}
bool Backend::selectionHasPuppet() const {
    const auto nodes = selectedNodes();
    return nodes.size() == 1 && puppetIndex(nodes.front()) >= 0;
}
QVariantList Backend::puppetPins() const {
    QVariantList out;
    const auto nodes = selectedNodes();
    if (nodes.size() != 1)
        return out;
    const int index = puppetIndex(nodes.front());
    if (index < 0)
        return out;
    const PuppetWarp warp = PuppetWarp::fromParameters(nodes.front()->style.effects[index].params);
    if (warp.isValid())
        for (const auto &p : warp.pins)
            out << QVariantMap{{"x", p.pos.x()},      {"y", p.pos.y()},         {"restX", p.home.x()},
                               {"restY", p.home.y()}, {"rotation", p.rotation}, {"depth", p.depth}};
    return out;
}
int Backend::selectedPuppetPin() const {
    return std::clamp(m_selectedPuppet, -1, int(puppetPins().size()) - 1);
}
void Backend::setSelectedPuppetPin(int index) {
    index = std::clamp(index, -1, PuppetWarp::MaxPins - 1);
    if (index == m_selectedPuppet)
        return;
    m_selectedPuppet = index;
    emit appearanceChanged();
    emit sceneChanged();
}
void Backend::makePuppetWarp() {
    CommandScope record(this, QStringLiteral("makePuppetWarp"), {});
    if (!canPuppetWarp()) {
        setStatus(tr("Select a vector shape, image or group for Puppet Warp. Expand symbols, clipped artwork and "
                     "nested rigs first."));
        return;
    }
    Node *n = selectedNodes().front();
    if (puppetIndex(n) < 0) {
        const NodeProps before = n->props();
        NodeProps after = before;
        Effect e;
        e.type = QStringLiteral("puppet");
        e.params = PuppetWarp().parameters();
        after.style.effects << e;
        commitProps(n->id, before, after, tr("Puppet Warp"));
    }
    m_selectedPuppet = -1;
    setTool(QStringLiteral("puppet"));
    emit appearanceChanged();
    emit sceneChanged();
    setStatus(tr("Puppet Warp: click to add holding pins, then drag a pin to pose. Alt+click or Delete removes a pin; "
                 "Escape cancels a drag."));
}
void Backend::addPuppetPin(qreal x, qreal y) {
    CommandScope record(this, QStringLiteral("addPuppetPin"), {x, y});
    if (!canPuppetWarp())
        return;
    Node *n = selectedNodes().front();
    const int i = puppetIndex(n);
    if (i < 0)
        return;
    PuppetWarp warp = PuppetWarp::fromParameters(n->style.effects[i].params);
    if (!warp.addPin({x, y})) {
        setStatus(tr("Cannot add a pin here: keep pins apart, use at most 32, and reset or expand after 16 changes to "
                     "a posed pin layout."));
        return;
    }
    const NodeProps before = n->props();
    NodeProps after = before;
    after.style.effects[i].params = warp.parameters();
    commitProps(n->id, before, after, tr("Add Puppet Pin"));
    setSelectedPuppetPin(warp.pins.size() - 1);
}
void Backend::movePuppetPin(int index, qreal x, qreal y) {
    CommandScope record(this, QStringLiteral("movePuppetPin"), {index, x, y});
    if (!canPuppetWarp() || !PuppetWarp::finitePoint({x, y}))
        return;
    Node *n = selectedNodes().front();
    const int i = puppetIndex(n);
    if (i < 0)
        return;
    PuppetWarp warp = PuppetWarp::fromParameters(n->style.effects[i].params);
    if (!warp.isValid() || index < 0 || index >= warp.pins.size() || warp.pins[index].pos == QPointF(x, y))
        return;
    warp.pins[index].pos = {x, y};
    const NodeProps before = n->props();
    NodeProps after = before;
    after.style.effects[i].params = warp.parameters();
    commitProps(n->id, before, after, tr("Move Puppet Pin"));
}
void Backend::removePuppetPin(int index) {
    CommandScope record(this, QStringLiteral("removePuppetPin"), {index});
    if (!canPuppetWarp())
        return;
    Node *n = selectedNodes().front();
    const int i = puppetIndex(n);
    if (i < 0)
        return;
    PuppetWarp warp = PuppetWarp::fromParameters(n->style.effects[i].params);
    if (!warp.removePin(index))
        return;
    const NodeProps before = n->props();
    NodeProps after = before;
    after.style.effects[i].params = warp.parameters();
    commitProps(n->id, before, after, tr("Remove Puppet Pin"));
    setSelectedPuppetPin(std::min(index, int(warp.pins.size()) - 1));
}
void Backend::resetPuppetPose() {
    CommandScope record(this, QStringLiteral("resetPuppetPose"), {});
    if (!canPuppetWarp())
        return;
    Node *n = selectedNodes().front();
    const int i = puppetIndex(n);
    if (i < 0)
        return;
    PuppetWarp warp = PuppetWarp::fromParameters(n->style.effects[i].params);
    if (!warp.isValid())
        return;
    warp.reset();
    const NodeProps before = n->props();
    NodeProps after = before;
    after.style.effects[i].params = warp.parameters();
    commitProps(n->id, before, after, tr("Reset Puppet Pose"));
}
void Backend::releasePuppetWarp() {
    CommandScope record(this, QStringLiteral("releasePuppetWarp"), {});
    if (!canPuppetWarp())
        return;
    Node *n = selectedNodes().front();
    const NodeProps before = n->props();
    NodeProps after = before;
    for (int i = after.style.effects.size() - 1; i >= 0; --i)
        if (after.style.effects[i].type == QLatin1String("puppet"))
            after.style.effects.removeAt(i);
    if (before != after)
        commitProps(n->id, before, after, tr("Release Puppet Warp"));
    setSelectedPuppetPin(-1);
}
void Backend::expandPuppetWarp() {
    CommandScope record(this, QStringLiteral("expandPuppetWarp"), {});
    if (!canPuppetWarp())
        return;
    Node *n = selectedNodes().front();
    if (puppetIndex(n) < 0)
        return;
    if (PuppetScene::needsScene(n)) {
        auto posed = PuppetScene::posed(n);
        const QString id = n->id;
        m_doc->undoStack()->push(new ReplaceNodeCommand(m_doc, id, std::move(posed), tr("Expand Puppet Warp")));
        setSelection({id});
        setSelectedPuppetPin(-1);
        return;
    }
    // Expanding the complete appearance also preserves compound children,
    // formatted rows, brushes and the order of preceding path effects.
    expandAppearance();
    setSelectedPuppetPin(-1);
}

void Backend::setPuppetPinSetting(int index, const QString &key, qreal value) {
    CommandScope record(this, QStringLiteral("setPuppetPinSetting"), {index, key, value});
    if (!canPuppetWarp() || !std::isfinite(value))
        return;
    Node *n = selectedNodes().front();
    const int effect = puppetIndex(n);
    if (effect < 0)
        return;
    auto warp = PuppetWarp::fromParameters(n->style.effects[effect].params);
    if (!warp.isValid() || index < 0 || index >= warp.pins.size())
        return;
    if (key == QLatin1String("rotation") && std::abs(value) <= 180)
        warp.pins[index].rotation = value;
    else if (key == QLatin1String("depth") && std::abs(value) <= 1000)
        warp.pins[index].depth = value;
    else
        return;
    const NodeProps before = n->props();
    NodeProps after = before;
    after.style.effects[effect].params = warp.parameters();
    if (after != before)
        commitProps(n->id, before, after, tr("Puppet Pin Settings"));
}
