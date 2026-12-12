#include "backend.h"
#include "color/colorpipeline.h"
#include "core/commands.h"
#include "core/document.h"
#include "core/exporter.h"
#include "core/printcolor.h"
#include "core/svgio.h"
#include <QBuffer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPainter>
#include <QSaveFile>
#include <QSet>
#include <QUrl>
#include <algorithm>
#include <cmath>

// ── Align to Key Object, Distribute Spacing, Transform Each, Select Commands ─

QString Backend::keyObjectId() const {
    if (m_keyObjectId.isEmpty() || !m_doc) return QString();
    if (!m_selection.contains(m_keyObjectId) || !m_doc->find(m_keyObjectId)) return QString();
    return m_keyObjectId;
}

void Backend::setKeyObjectId(const QString &id) {
    const QString next = (!id.isEmpty() && m_selection.contains(id)) ? id : QString();
    if (m_keyObjectId == next) return;
    m_keyObjectId = next;
    emit selectionChanged();
    emit sceneChanged();
}

void Backend::setSelectionAsKeyObject() {
    if (m_selection.isEmpty()) return;
    m_keyObjectId = m_selection.first();
    emit selectionChanged();
    emit sceneChanged();
    setStatus(tr("Key object set — align and spacing will anchor to it"));
}

void Backend::clearKeyObject() {
    if (m_keyObjectId.isEmpty()) return;
    m_keyObjectId.clear();
    emit selectionChanged();
    emit sceneChanged();
}

void Backend::alignToKey(const QString &edge) {
    if (!m_doc) return;
    const auto nodes = selectedNodes();
    if (nodes.size() < 2) { align(edge, true); return; }
    const QString kid = keyObjectId().isEmpty() ? nodes.front()->id : keyObjectId();
    const Node *key = m_doc->find(kid);
    if (!key) { align(edge, false); return; }
    const QRectF ref = key->worldBounds();
    if (!ref.isValid()) return;

    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : nodes) {
        if (!n || n->id == kid || n->effectivelyLocked()) continue;
        const QRectF b = n->worldBounds();
        if (!b.isValid()) continue;
        qreal dx = 0, dy = 0;
        if (edge == QLatin1String("left")) dx = ref.left() - b.left();
        else if (edge == QLatin1String("hcenter")) dx = ref.center().x() - b.center().x();
        else if (edge == QLatin1String("right")) dx = ref.right() - b.right();
        else if (edge == QLatin1String("top")) dy = ref.top() - b.top();
        else if (edge == QLatin1String("vcenter")) dy = ref.center().y() - b.center().y();
        else if (edge == QLatin1String("bottom")) dy = ref.bottom() - b.bottom();
        if (std::abs(dx) < 1e-6 && std::abs(dy) < 1e-6) continue;
        const QTransform parentInv = n->parent ? n->parent->worldTransform().inverted() : QTransform();
        const QTransform worldNext = n->worldTransform() * QTransform::fromTranslate(dx, dy);
        NodeProps after = n->props();
        after.transform = worldNext * parentInv;
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Align to Key Object")));
}

void Backend::distributeSpacing(const QString &axis, qreal gapPx) {
    if (!m_doc) return;
    auto nodes = selectedNodes();
    if (nodes.size() < 2) return;
    const bool horiz = axis != QLatin1String("v");
    std::sort(nodes.begin(), nodes.end(), [&](const Node *a, const Node *b) {
        const QRectF ra = a->worldBounds(), rb = b->worldBounds();
        return horiz ? ra.left() < rb.left() : ra.top() < rb.top();
    });

    qreal gap = gapPx;
    if (gap < 0) {
        if (nodes.size() < 3) return;
        const QRectF first = nodes.front()->worldBounds(), last = nodes.back()->worldBounds();
        qreal totalSpan = horiz ? (last.right() - first.left()) : (last.bottom() - first.top());
        qreal sumSizes = 0;
        for (const Node *n : nodes) {
            const QRectF r = n->worldBounds();
            sumSizes += horiz ? r.width() : r.height();
        }
        gap = (totalSpan - sumSizes) / qreal(nodes.size() - 1);
    }

    const QString kid = keyObjectId();
    int anchorIdx = 0;
    if (!kid.isEmpty()) {
        for (int i = 0; i < int(nodes.size()); ++i)
            if (nodes[i]->id == kid) { anchorIdx = i; break; }
    }

    QList<qreal> targetStart(nodes.size(), 0.0);
    const QRectF anchorRect = nodes[anchorIdx]->worldBounds();
    targetStart[anchorIdx] = horiz ? anchorRect.left() : anchorRect.top();
    for (int i = anchorIdx + 1; i < int(nodes.size()); ++i) {
        const QRectF prev = nodes[i - 1]->worldBounds();
        targetStart[i] = targetStart[i - 1] + (horiz ? prev.width() : prev.height()) + gap;
    }
    for (int i = anchorIdx - 1; i >= 0; --i) {
        const QRectF cur = nodes[i]->worldBounds();
        targetStart[i] = targetStart[i + 1] - gap - (horiz ? cur.width() : cur.height());
    }

    QList<SetManyPropsCommand::Change> changes;
    for (int i = 0; i < int(nodes.size()); ++i) {
        Node *n = nodes[i];
        if (!n || n->effectivelyLocked() || i == anchorIdx) continue;
        const QRectF r = n->worldBounds();
        const qreal delta = targetStart[i] - (horiz ? r.left() : r.top());
        if (std::abs(delta) < 1e-6) continue;
        const QTransform parentInv = n->parent ? n->parent->worldTransform().inverted() : QTransform();
        const QTransform worldNext = n->worldTransform() * (horiz ? QTransform::fromTranslate(delta, 0) : QTransform::fromTranslate(0, delta));
        NodeProps after = n->props();
        after.transform = worldNext * parentInv;
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Distribute Spacing")));
}

void Backend::transformEach(qreal scaleX, qreal scaleY, qreal moveX, qreal moveY, qreal angleDeg,
                            bool reflectX, bool reflectY, bool random, int seed) {
    if (!m_doc) return;
    uint32_t state = uint32_t(std::max(1, seed)) * 2654435761u + 0x9E3779B9u;
    auto rnd01 = [&]() {
        state ^= state << 13; state ^= state >> 17; state ^= state << 5;
        return qreal(state % 10001) / 10000.0;
    };

    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked()) continue;
        const QRectF wb = n->worldBounds();
        if (!wb.isValid()) continue;
        const QPointF c = wb.center();
        const qreal sxPct = random ? (100.0 + (scaleX - 100.0) * rnd01()) : scaleX;
        const qreal syPct = random ? (100.0 + (scaleY - 100.0) * rnd01()) : scaleY;
        const qreal dx = random ? (moveX * (rnd01() * 2.0 - 1.0)) : moveX;
        const qreal dy = random ? (moveY * (rnd01() * 2.0 - 1.0)) : moveY;
        const qreal ang = random ? (angleDeg * (rnd01() * 2.0 - 1.0)) : angleDeg;
        const qreal sx = std::max<qreal>(0.01, sxPct / 100.0) * (reflectX ? -1.0 : 1.0);
        const qreal sy = std::max<qreal>(0.01, syPct / 100.0) * (reflectY ? -1.0 : 1.0);

        QTransform delta;
        delta.translate(c.x() + dx, c.y() + dy);
        if (std::abs(ang) > 1e-6) delta.rotate(ang);
        delta.scale(sx, sy);
        delta.translate(-c.x(), -c.y());

        const QTransform parentInv = n->parent ? n->parent->worldTransform().inverted() : QTransform();
        NodeProps after = n->props();
        after.transform = (n->worldTransform() * delta) * parentInv;
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Transform Each")));
    setStatus(tr("Transformed %1 object(s) individually").arg(changes.size()));
}

void Backend::selectSameExtra(const QString &what) {
    if (!m_doc || !m_doc->root()) return;
    const auto sel = selectedNodes();
    if (sel.empty()) return;
    const Node *ref = sel.front();
    std::vector<Node *> all;
    m_doc->root()->collect(all);
    QStringList ids;
    for (Node *n : all) {
        if (!n || n->type == NodeType::Layer || n->effectivelyLocked() || !n->visible) continue;
        if (what == QLatin1String("font")) {
            if (ref->type == NodeType::Text && n->type == NodeType::Text && n->text.family == ref->text.family)
                ids << n->id;
        } else if (what == QLatin1String("blend")) {
            if (n->style.blend == ref->style.blend)
                ids << n->id;
        }
    }
    if (!ids.isEmpty()) selectIds(ids);
}

void Backend::selectObjects(const QString &kind) {
    if (!m_doc || !m_doc->root()) return;
    std::vector<Node *> all;
    m_doc->root()->collect(all);
    QStringList ids;
    for (Node *n : all) {
        if (!n || n->type == NodeType::Layer || n->effectivelyLocked() || !n->visible) continue;
        if (kind == QLatin1String("stray-points")) {
            if (n->type == NodeType::Path) {
                int anchors = 0;
                for (const SubPath &sp : n->path.subs) anchors += sp.anchors.size();
                if (anchors <= 1) ids << n->id;
            }
        } else if (kind == QLatin1String("empty-text")) {
            if (n->type == NodeType::Text && n->text.text.trimmed().isEmpty()) ids << n->id;
        } else if (kind == QLatin1String("clipping-masks")) {
            if (!n->clipRef.isEmpty()) ids << n->id;
        } else if (kind == QLatin1String("path-guides")) {
            if (n->isGuide) ids << n->id;
        }
    }
    selectIds(ids);
    setStatus(ids.isEmpty() ? tr("No matching objects found") : tr("Selected %1 object(s)").arg(ids.size()));
}

// ── Intertwine (Object ▸ Intertwine) ─────────────────────────────────────

bool Backend::selectionIsIntertwine() const {
    const auto sel = selectedNodes();
    return sel.size() == 1 && sel.front()->isIntertwine();
}

QVariantList Backend::selectionIntertwineZones() const {
    QVariantList out;
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isIntertwine()) return out;
    for (const IntertwineZone &z : sel.front()->intertwine.zones) {
        out << QVariantMap{
            {QStringLiteral("x"), z.region.x()}, {QStringLiteral("y"), z.region.y()},
            {QStringLiteral("w"), z.region.width()}, {QStringLiteral("h"), z.region.height()},
            {QStringLiteral("frontChildId"), z.frontChildId}
        };
    }
    return out;
}

QString Backend::makeIntertwine() {
    if (!m_doc) return QString();
    const auto sel = selectedNodes();
    if (sel.size() < 2) return QString();
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Make Intertwine"));
    groupSelection();
    const auto afterGroup = selectedNodes();
    QString gid;
    if (afterGroup.size() == 1 && afterGroup.front()->type == NodeType::Group) {
        Node *g = afterGroup.front();
        gid = g->id;
        NodeProps after = g->props();
        after.name = QStringLiteral("Intertwine");
        after.intertwine.active = true;
        after.intertwine.zones.clear();
        // Auto-detect first overlap between bottom-most child and an upper sibling so the weave is immediately live.
        if (g->childCount() >= 2) {
            const Node *bottom = g->child(0);
            const QRectF b0 = bottom->transform.mapRect(bottom->localBounds());
            for (int i = 1; i < g->childCount(); ++i) {
                const Node *upper = g->child(i);
                const QRectF bi = upper->transform.mapRect(upper->localBounds());
                const QRectF inter = b0.intersected(bi);
                if (inter.isValid() && inter.width() > 1.0 && inter.height() > 1.0) {
                    // Place zone on the right/bottom half of the intersection so half weaves over and half under!
                    const QRectF half = inter.width() >= inter.height()
                        ? QRectF(inter.center().x(), inter.top() - 2, inter.width() * 0.5 + 2, inter.height() + 4)
                        : QRectF(inter.left() - 2, inter.center().y(), inter.width() + 4, inter.height() * 0.5 + 2);
                    after.intertwine.zones.append({half, bottom->id});
                    break;
                }
            }
        }
        st->push(new SetPropsCommand(m_doc, g->id, g->props(), after, QStringLiteral("Enable Intertwine")));
    }
    st->endMacro();
    if (!gid.isEmpty()) setStatus(tr("Intertwine created — add or swap overlap zones to weave shapes"));
    return gid;
}

void Backend::releaseIntertwine() {
    if (!m_doc) return;
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isIntertwine()) return;
    Node *g = sel.front();
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Release Intertwine"));
    NodeProps after = g->props();
    after.intertwine = {};
    st->push(new SetPropsCommand(m_doc, g->id, g->props(), after, QStringLiteral("Clear Intertwine")));
    ungroupSelection();
    st->endMacro();
    setStatus(tr("Released Intertwine group"));
}

bool Backend::addIntertwineZone(qreal x, qreal y, qreal w, qreal h, const QString &frontChildId) {
    if (!m_doc) return false;
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isIntertwine()) return false;
    Node *g = sel.front();
    if (g->childCount() < 2 || w <= 0 || h <= 0) return false;
    QString targetId = frontChildId;
    if (targetId.isEmpty()) targetId = g->child(0)->id;
    bool found = false;
    for (int i = 0; i < g->childCount(); ++i) if (g->child(i)->id == targetId) { found = true; break; }
    if (!found) return false;
    NodeProps after = g->props();
    after.intertwine.zones.append({QRectF(x, y, w, h), targetId});
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, g->id, g->props(), after, QStringLiteral("Add Intertwine Zone")));
    return true;
}

void Backend::swapIntertwineZone(int index) {
    if (!m_doc) return;
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isIntertwine()) return;
    Node *g = sel.front();
    if (g->childCount() < 2 || g->intertwine.zones.isEmpty()) return;
    const int zi = std::clamp(index, 0, int(g->intertwine.zones.size()) - 1);
    int curChild = 0;
    for (int i = 0; i < g->childCount(); ++i)
        if (g->child(i)->id == g->intertwine.zones[zi].frontChildId) { curChild = i; break; }
    const QString nextId = g->child((curChild + 1) % g->childCount())->id;
    NodeProps after = g->props();
    after.intertwine.zones[zi].frontChildId = nextId;
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, g->id, g->props(), after, QStringLiteral("Swap Intertwine Order")));
}

void Backend::clearIntertwineZones() {
    if (!m_doc) return;
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isIntertwine()) return;
    Node *g = sel.front();
    if (g->intertwine.zones.isEmpty()) return;
    NodeProps after = g->props();
    after.intertwine.zones.clear();
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, g->id, g->props(), after, QStringLiteral("Clear Intertwine Zones")));
}

// ── Global Edit (Select ▸ Start Global Edit) ─────────────────────────────

static bool matchesGlobally(const Node *src, const Node *cand) {
    if (!src || !cand || src == cand) return false;
    if (cand->type != src->type || cand->effectivelyLocked() || !cand->visible) return false;
    const QRectF sb = src->worldBounds(), cb = cand->worldBounds();
    if (!sb.isValid() || !cb.isValid() || sb.width() < 1e-3 || sb.height() < 1e-3) return false;
    const qreal sRatio = sb.width() / sb.height(), cRatio = cb.width() / cb.height();
    // A box has no anchors to compare, so its proportions and make-up must agree closely.
    const bool box = src->type == NodeType::Rect || src->type == NodeType::Ellipse;
    if (std::abs(sRatio - cRatio) > (box ? 0.02 : 0.12) * std::max(sRatio, 1.0)) return false;
    if (box) {
        if ((src->style.fill.kind == Paint::None) != (cand->style.fill.kind == Paint::None)) return false;
        if ((src->style.stroke.paint.kind == Paint::None) != (cand->style.stroke.paint.kind == Paint::None)) return false;
        const auto rounded = [](const Node *n) { return n->rx > 1e-6 || n->ry > 1e-6 || n->hasCustomCorners(); };
        if (rounded(src) != rounded(cand) || src->isArc() != cand->isArc()) return false;
    }
    if (src->type == NodeType::Path) {
        if (src->path.subs.size() != cand->path.subs.size()) return false;
        int sa = 0, ca = 0;
        for (const SubPath &sp : src->path.subs) sa += sp.anchors.size();
        for (const SubPath &sp : cand->path.subs) ca += sp.anchors.size();
        if (sa != ca) return false;
    } else if (src->type == NodeType::Group) {
        if (src->childCount() != cand->childCount()) return false;
    }
    return true;
}

int Backend::startGlobalEdit() {
    if (!m_doc || !m_doc->root()) return 0;
    const auto sel = selectedNodes();
    if (sel.size() != 1) return 0;
    const Node *src = sel.front();
    m_globalEditSourceId = src->id;
    m_globalEditMatches.clear();
    std::vector<Node *> all;
    m_doc->root()->collect(all);
    for (Node *n : all) {
        if (matchesGlobally(src, n)) m_globalEditMatches << n->id;
    }
    emit selectionChanged();
    emit sceneChanged();
    setStatus(tr("Global Edit started — %1 matching object(s) found").arg(m_globalEditMatches.size()));
    return m_globalEditMatches.size();
}

void Backend::stopGlobalEdit() {
    if (m_globalEditSourceId.isEmpty() && m_globalEditMatches.isEmpty()) return;
    m_globalEditSourceId.clear();
    m_globalEditMatches.clear();
    emit selectionChanged();
    emit sceneChanged();
    setStatus(tr("Global Edit ended"));
}

int Backend::propagateGlobalEdit() {
    if (!m_doc || m_globalEditSourceId.isEmpty()) return 0;
    const Node *src = m_doc->find(m_globalEditSourceId);
    if (!src) { stopGlobalEdit(); return 0; }
    const QRectF srcWb = src->worldBounds();

    QList<SetManyPropsCommand::Change> changes;
    for (const QString &mid : m_globalEditMatches) {
        Node *m = m_doc->find(mid);
        if (!m || m == src || m->effectivelyLocked() || m->type != src->type) continue;
        const QPointF oldCenter = m->worldBounds().center();
        NodeProps after = m->props();
        after.style = src->style;
        // Only shapes whose geometry is copied take the source's transform;
        // groups, text, images and lines keep their own and receive the style alone.
        if (src->type == NodeType::Rect || src->type == NodeType::Ellipse || src->type == NodeType::Path) {
            after.rx = src->rx; after.ry = src->ry;
            after.cornerRadii = src->cornerRadii; after.cornerStyle = src->cornerStyle;
            if (src->type == NodeType::Path) after.path = src->path;
            else after.rect = src->rect;
            // Preserve each match's original center position in document space.
            const QPointF delta = oldCenter - srcWb.center();
            const QTransform parentInv = m->parent ? m->parent->worldTransform().inverted() : QTransform();
            after.transform = (src->worldTransform() * QTransform::fromTranslate(delta.x(), delta.y())) * parentInv;
        }
        if (after != m->props()) changes.append({m->id, m->props(), after});
    }
    if (!changes.isEmpty()) {
        m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Global Edit Sync")));
        setStatus(tr("Synced edits to %1 matching object(s)").arg(changes.size()));
    }
    return changes.size();
}

void Backend::selectGlobalEditMatches() {
    if (m_globalEditSourceId.isEmpty()) return;
    QStringList ids{m_globalEditSourceId};
    ids.append(m_globalEditMatches);
    selectIds(ids);
}

// ── Asset Export Panel (Multi-Asset / Multi-Scale Collector) ─────────────

QVariantList Backend::exportAssets() const {
    QVariantList out;
    if (!m_doc) return out;
    for (const ExportAsset &ea : m_doc->exportAssets) {
        const Node *n = m_doc->find(ea.nodeId);
        const QRectF b = n ? n->worldBounds() : QRectF();
        out << QVariantMap{
            {QStringLiteral("id"), ea.id},
            {QStringLiteral("nodeId"), ea.nodeId},
            {QStringLiteral("name"), ea.name},
            {QStringLiteral("exists"), n != nullptr},
            {QStringLiteral("width"), b.isValid() ? std::round(b.width()) : 0},
            {QStringLiteral("height"), b.isValid() ? std::round(b.height()) : 0}
        };
    }
    return out;
}

int Backend::addSelectionToAssets() {
    if (!m_doc) return 0;
    QList<ExportAsset> after = m_doc->exportAssets;
    int added = 0;
    for (const Node *n : selectedNodes()) {
        if (!n) continue;
        bool already = false;
        for (const ExportAsset &ea : after)
            if (ea.nodeId == n->id) { already = true; break; }
        if (already) continue;
        ExportAsset ea;
        const auto idTaken = [&](const QString &id) { for (const ExportAsset &o : after) if (o.id == id) return true; return false; };
        int serial = int(after.size()) + 1;
        while (idTaken(QStringLiteral("asset-%1").arg(serial))) ++serial;
        ea.id = QStringLiteral("asset-%1").arg(serial);
        ea.nodeId = n->id;
        ea.name = n->name.isEmpty() ? n->id : n->name;
        after << ea;
        ++added;
    }
    if (added > 0) {
        m_doc->undoStack()->push(new SetExportAssetsCommand(m_doc, m_doc->exportAssets, after, tr("Add to Asset Export")));
        setStatus(tr("Added %1 object(s) to Asset Export").arg(added));
    }
    return added;
}

void Backend::removeExportAsset(const QString &assetId) {
    if (!m_doc) return;
    QList<ExportAsset> after = m_doc->exportAssets;
    after.removeIf([&](const ExportAsset &a) { return a.id == assetId; });
    if (after.size() != m_doc->exportAssets.size())
        m_doc->undoStack()->push(new SetExportAssetsCommand(m_doc, m_doc->exportAssets, after, tr("Remove Export Asset")));
}

void Backend::renameExportAsset(const QString &assetId, const QString &name) {
    if (!m_doc || name.trimmed().isEmpty()) return;
    QList<ExportAsset> after = m_doc->exportAssets;
    for (ExportAsset &ea : after) {
        if (ea.id == assetId) {
            if (ea.name == name.trimmed()) return;
            ea.name = name.trimmed();
            m_doc->undoStack()->push(new SetExportAssetsCommand(m_doc, m_doc->exportAssets, after, tr("Rename Export Asset")));
            return;
        }
    }
}

void Backend::clearExportAssets() {
    if (!m_doc || m_doc->exportAssets.isEmpty()) return;
    m_doc->undoStack()->push(new SetExportAssetsCommand(m_doc, m_doc->exportAssets, {}, tr("Clear Asset Export")));
}

static QString sanitizeAssetName(const QString &raw) {
    QString out;
    for (QChar ch : raw) out += (ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_')) ? ch : QLatin1Char('_');
    return out.isEmpty() ? QStringLiteral("asset") : out;
}

QVariantMap Backend::exportCollectedAssets(const QUrl &folderUrl, const QVariantList &scalesIn, const QStringList &formatsIn) {
    QVariantMap res{{QStringLiteral("exported"), 0}, {QStringLiteral("error"), QString()}, {QStringLiteral("files"), QStringList{}}, {QStringLiteral("errors"), QStringList{}}, {QStringLiteral("replaced"), 0}};
    if (!m_doc) { res[QStringLiteral("error")] = tr("No active document"); return res; }
    const QString folder = folderUrl.isLocalFile() ? folderUrl.toLocalFile() : folderUrl.toString();
    QDir dir(folder);
    if (folder.isEmpty() || (!dir.exists() && !dir.mkpath(QStringLiteral(".")))) {
        res[QStringLiteral("error")] = tr("Cannot access export folder: %1").arg(folder);
        return res;
    }
    QList<qreal> scales;
    for (const QVariant &v : scalesIn) if (v.toDouble() > 0) scales << v.toDouble();
    if (scales.isEmpty()) scales << 1.0;
    QStringList formats = formatsIn;
    if (formats.isEmpty()) formats << QStringLiteral("png");

    // Raster and PDF output draw a copy in which only the asset is shown, so
    // artwork that merely overlaps its bounds stays out of the file.
    Document scratch;
    std::vector<Node *> scratchNodes;
    std::vector<bool> scratchShown;
    bool needsRender = false;
    for (const QString &f : formats) if (f.trimmed().toLower() != QLatin1String("svg")) needsRender = true;
    if (needsRender) {
        QString loadErr;
        scratch.filePath = m_doc->filePath; scratch.assetBaseDir = m_doc->resourceBaseDir();
        if (!scratch.fromSvg(m_doc->toSvg().toUtf8(), &loadErr)) { res[QStringLiteral("error")] = loadErr; return res; }
        scratch.root()->collect(scratchNodes);
        for (const Node *o : scratchNodes) scratchShown.push_back(o->visible);
    }
    const auto showOnly = [&](const Node *keep) {
        for (size_t i = 0; i < scratchNodes.size(); ++i) {
            Node *o = scratchNodes[i];
            o->visible = scratchShown[i] && (!keep || o == keep || o->isAncestorOf(keep) || keep->isAncestorOf(o));
        }
    };

    QStringList files, errors, replaced;
    QSet<QString> usedBases;
    const auto wrote = [&](const QString &path, bool existed) { files << path; if (existed) replaced << path; };
    const auto failed = [&](const QString &path, const QString &why) { errors << tr("%1: %2").arg(QFileInfo(path).fileName(), why.isEmpty() ? tr("cannot write the file") : why); };
    for (const ExportAsset &ea : m_doc->exportAssets) {
        const Node *n = m_doc->find(ea.nodeId);
        if (!n) { errors << tr("%1: the object is no longer in the document").arg(ea.name); continue; }
        const QRectF bounds = n->worldBounds();
        if (!bounds.isValid() || bounds.width() < 0.5 || bounds.height() < 0.5) { errors << tr("%1: the object is empty").arg(ea.name); continue; }
        // Two assets with one name must not write over each other.
        const QString plain = sanitizeAssetName(ea.name);
        QString base = plain;
        for (int k = 2; usedBases.contains(base.toLower()); ++k) base = QStringLiteral("%1-%2").arg(plain).arg(k);
        usedBases.insert(base.toLower());
        const Node *solo = needsRender ? scratch.find(ea.nodeId) : nullptr;

        for (const QString &rawFmt : formats) {
            const QString fmt = rawFmt.trimmed().toLower();
            if (fmt == QLatin1String("svg")) {
                const QString path = dir.filePath(base + QStringLiteral(".svg"));
                const bool existed = QFileInfo::exists(path);
                const QByteArray svg = SvgIo::writeFragment({n}, m_doc).toUtf8();
                QSaveFile f(path);
                if (f.open(QIODevice::WriteOnly) && f.write(svg) == svg.size() && f.commit()) wrote(path, existed);
                else failed(path, f.errorString());
                continue;
            }
            if (!solo) { errors << tr("%1: the object could not be prepared for %2").arg(ea.name, fmt.toUpper()); continue; }
            showOnly(solo);
            if (fmt == QLatin1String("pdf")) {
                const QString path = dir.filePath(base + QStringLiteral(".pdf"));
                const bool existed = QFileInfo::exists(path);
                Exporter::PdfOptions po;
                QString err;
                if (Exporter::writePdf(scratch, {bounds}, {Qt::transparent}, path, po, &err)) wrote(path, existed);
                else failed(path, err);
                continue;
            }
            for (qreal sc : scales) {
                const QString suffix = std::abs(sc - 1.0) < 1e-4 ? QString() : QStringLiteral("@%1x").arg(sc, 0, 'g', 3);
                const QString ext = (fmt == QLatin1String("webp") || fmt == QLatin1String("jpg")) ? fmt : QStringLiteral("png");
                const QString path = dir.filePath(base + suffix + QLatin1Char('.') + ext);
                const bool existed = QFileInfo::exists(path);
                const QImage img = Exporter::renderArea(scratch, bounds, sc, Qt::transparent, false);
                QString err;
                if (Exporter::writeImage(img, path, 92, &err)) wrote(path, existed);
                else failed(path, err);
            }
        }
    }
    res[QStringLiteral("exported")] = files.size();
    res[QStringLiteral("files")] = files;
    res[QStringLiteral("errors")] = errors;
    res[QStringLiteral("replaced")] = replaced.size();
    QString note = tr("Exported %1 asset file(s)").arg(files.size());
    if (!replaced.isEmpty()) note += tr("; %1 existing file(s) were replaced").arg(replaced.size());
    if (!errors.isEmpty()) note += tr("; %1 could not be written (%2)").arg(errors.size()).arg(errors.first());
    setStatus(note);
    return res;
}

// ── Separations Preview & Ink Limit (Prepress) ───────────────────────────

// Colours here are in the document's working space; the press profile (or the
// built-in formula when none is installed) turns them into ink.
QColor Backend::mapSeparationColor(const QColor &c) const {
    if (!c.isValid() || c.alpha() == 0) return c;
    const QString space = m_doc ? m_doc->colorProfile : QStringLiteral("sRGB");
    PrintColor::Cmyk ink = PrintColor::toCmyk(c, space);
    const qreal tac = (ink.c + ink.m + ink.y + ink.k) * 100.0;
    if (m_inkLimitEnabled && tac > qreal(m_inkLimitPercent)) {
        return QColor(0xFF, 0x1E, 0x3C, c.alpha());
    }
    if (m_plateCyan && m_plateMagenta && m_plateYellow && m_plateBlack) return c;
    if (!m_plateCyan) ink.c = 0;
    if (!m_plateMagenta) ink.m = 0;
    if (!m_plateYellow) ink.y = 0;
    if (!m_plateBlack) ink.k = 0;
    QColor out = PrintColor::fromCmyk(ink, space);
    out.setAlphaF(c.alphaF());
    return out;
}

void Backend::setShowSeparationsPreview(bool show) {
    if (m_showSeparationsPreview == show) return;
    m_showSeparationsPreview = show;
    if (show) refreshSeparationsPreview();
    emit viewChanged();
    emit sceneChanged();
}

void Backend::setPlateCyan(bool on) { if (m_plateCyan == on) return; m_plateCyan = on; if (m_showSeparationsPreview) refreshSeparationsPreview(); emit viewChanged(); emit sceneChanged(); }
void Backend::setPlateMagenta(bool on) { if (m_plateMagenta == on) return; m_plateMagenta = on; if (m_showSeparationsPreview) refreshSeparationsPreview(); emit viewChanged(); emit sceneChanged(); }
void Backend::setPlateYellow(bool on) { if (m_plateYellow == on) return; m_plateYellow = on; if (m_showSeparationsPreview) refreshSeparationsPreview(); emit viewChanged(); emit sceneChanged(); }
void Backend::setPlateBlack(bool on) { if (m_plateBlack == on) return; m_plateBlack = on; if (m_showSeparationsPreview) refreshSeparationsPreview(); emit viewChanged(); emit sceneChanged(); }
void Backend::setInkLimitEnabled(bool on) { if (m_inkLimitEnabled == on) return; m_inkLimitEnabled = on; if (m_showSeparationsPreview) refreshSeparationsPreview(); emit viewChanged(); emit sceneChanged(); }
void Backend::setInkLimitPercent(int pct) {
    const int clamped = std::clamp(pct, 100, 400);
    if (m_inkLimitPercent == clamped) return;
    m_inkLimitPercent = clamped;
    if (m_showSeparationsPreview) refreshSeparationsPreview();
    emit viewChanged();
    emit sceneChanged();
}

void Backend::refreshSeparationsPreview() {
    if (!m_doc) return;
    const QRectF area = !m_doc->artboards.isEmpty() ? m_doc->artboards.first().rect : QRectF(0, 0, 400, 300);
    const qreal maxDim = std::max(area.width(), area.height());
    const qreal sc = maxDim > 0 ? std::min<qreal>(1.0, 240.0 / maxDim) : 1.0;
    // The render is linear light: encode it in the document's space before reading ink from it.
    QImage img = OmaColor::output(Exporter::renderArea(*m_doc, area, sc, Qt::white, true), OmaColor::linearSpace(m_doc->colorProfile), m_doc->colorProfile).convertToFormat(QImage::Format_ARGB32);
    int peak = 0;
    // Flat artwork repeats the same pixel for long runs; convert each run once.
    QRgb lastIn = 0, lastOut = 0;
    int lastTac = -1;
    for (int y = 0; y < img.height(); ++y) {
        QRgb *row = reinterpret_cast<QRgb *>(img.scanLine(y));
        for (int x = 0; x < img.width(); ++x) {
            if (lastTac < 0 || row[x] != lastIn) {
                lastIn = row[x];
                const QColor orig = QColor::fromRgba(lastIn);
                const PrintColor::Cmyk ink = PrintColor::toCmyk(orig, m_doc->colorProfile);
                lastTac = int(std::lround((ink.c + ink.m + ink.y + ink.k) * 100.0));
                lastOut = mapSeparationColor(orig).rgba();
            }
            peak = std::max(peak, lastTac);
            row[x] = lastOut;
        }
    }
    m_separationsPeakTac = peak;
    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    m_separationsUri = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
    emit viewChanged();
}

QVariantMap Backend::sampleInkAt(qreal docX, qreal docY) const {
    if (!m_doc) return {};
    const QImage px = OmaColor::output(Exporter::renderArea(*m_doc, QRectF(docX - 0.5, docY - 0.5, 1.0, 1.0), 1.0, Qt::white, true), OmaColor::linearSpace(m_doc->colorProfile), m_doc->colorProfile).convertToFormat(QImage::Format_ARGB32);
    const QColor c = px.isNull() ? QColor(Qt::white) : QColor::fromRgba(px.pixel(0, 0));
    const PrintColor::Cmyk ink = PrintColor::toCmyk(c, m_doc->colorProfile);
    const qreal C = ink.c, M = ink.m, Y = ink.y, K = ink.k;
    return {
        {QStringLiteral("c"), int(std::lround(C * 100.0))},
        {QStringLiteral("m"), int(std::lround(M * 100.0))},
        {QStringLiteral("y"), int(std::lround(Y * 100.0))},
        {QStringLiteral("k"), int(std::lround(K * 100.0))},
        {QStringLiteral("total"), int(std::lround((C + M + Y + K) * 100.0))}
    };
}
