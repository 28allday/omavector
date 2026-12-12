#include "objectmodel.h"
#include "backend.h"

ObjectModel::ObjectModel(Backend *backend, QObject *parent) : QAbstractListModel(parent), m_backend(backend) {
    connect(backend, &Backend::documentAboutToChange, this, [this] { m_backend->setDocumentUiState(QStringLiteral("layers"), QStringList(m_collapsed.values())); });
    connect(backend, &Backend::activeDocumentChanged, this, [this] { const auto ids = m_backend->documentUiState(QStringLiteral("layers")).toStringList(); m_collapsed = QSet<QString>(ids.begin(), ids.end()); rebuild(); });
    connect(backend, &Backend::structureChanged, this, &ObjectModel::rebuild);
    connect(backend, &Backend::selectionChanged, this, [this] {
        const auto selected = m_backend->selectedIds();
        if (selected == m_selected) return;
        const auto previous = m_selectedSet;
        m_selectedSet = QSet<QString>(selected.begin(), selected.end()); m_selected = selected;
        int first = -1;
        for (int row = 0; row < m_rows.size(); ++row) {
            const auto &item = m_rows[row];
            const bool changed = item.clipRow.isEmpty() && previous.contains(item.node->id) != m_selectedSet.contains(item.node->id);
            if (changed && first < 0) first = row;
            if (!changed && first >= 0) { emit dataChanged(index(first), index(row-1), {SelectedRole}); first = -1; }
        }
        if (first >= 0) emit dataChanged(index(first), index(m_rows.size()-1), {SelectedRole});
    });
    connect(backend, &Backend::clipEditChanged, this, [this] { if (!m_rows.isEmpty()) emit dataChanged(index(0), index(m_rows.size() - 1), {SelectedRole}); });
    rebuild();
}

void ObjectModel::walk(Node *n, int depth) {
    for (int i = n->childCount() - 1; i >= 0; --i) {
        Node *c = n->child(i);
        const bool matches = m_filter.isEmpty() || c->displayName().contains(m_filter, Qt::CaseInsensitive) || nodeTypeName(c->type).contains(m_filter, Qt::CaseInsensitive);
        const bool open = !c->isContainer() || !m_collapsed.contains(c->id) || !m_filter.isEmpty();
        if (matches) {
            m_rows.append({c, QString()});
            // The clip and mask rows sit first beneath the node, above its children.
            if (open && m_filter.isEmpty()) {
                if (!c->clipRef.isEmpty() && m_backend->document()->clipFor(c, false)) m_rows.append({c, QStringLiteral("clip")});
                if (!c->maskRef.isEmpty() && m_backend->document()->clipFor(c, true)) m_rows.append({c, QStringLiteral("mask")});
            }
        }
        if (c->isContainer() && open) walk(c, depth + 1);
    }
}

void ObjectModel::rebuild() {
    m_selected = m_backend->selectedIds();
    m_selectedSet = QSet<QString>(m_selected.cbegin(), m_selected.cend());
    QList<Row> before; before.swap(m_rows);
    walk(m_backend->document()->root(), 0);
    QList<Row> after; after.swap(m_rows); m_rows.swap(before);
    // Rows that stayed, or only came or went in one place, keep the list
    // where it is scrolled; any other change starts the list over. The old
    // rows are compared by address only: their nodes may be gone.
    const auto same = [](const Row &a, const Row &b) { return a.node == b.node && a.clipRow == b.clipRow; };
    const int was = m_rows.size(), now = after.size();
    int head = 0; while (head < was && head < now && same(m_rows[head], after[head])) ++head;
    int tail = 0; while (tail < was - head && tail < now - head && same(m_rows[was - 1 - tail], after[now - 1 - tail])) ++tail;
    if (now > was && head + tail == was) { beginInsertRows({}, head, head + now - was - 1); m_rows = after; endInsertRows(); }
    else if (now < was && head + tail == now) { beginRemoveRows({}, head, head + was - now - 1); m_rows = after; endRemoveRows(); }
    else if (now == was && head == was) m_rows = after;
    else { beginResetModel(); m_rows = after; endResetModel(); emit countChanged(); return; }
    if (!m_rows.isEmpty()) emit dataChanged(index(0), index(m_rows.size() - 1));
    emit countChanged();
}

QVariant ObjectModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() >= m_rows.size()) return {};
    const Row &row = m_rows[index.row()];
    Node *n = row.node;
    if (!row.clipRow.isEmpty()) {
        const bool mask = row.clipRow == QLatin1String("mask");
        switch (role) {
        case IdRole: return n->id;           // the clipped object: a click edits its clip
        case NameRole: return mask ? QStringLiteral("<Opacity Mask>") : QStringLiteral("<Clipping Path>");
        case TypeRole: return mask ? QStringLiteral("Opacity Mask") : QStringLiteral("Clipping Path");
        case IconRole: return mask ? QStringLiteral("blend") : QStringLiteral("crop");
        case DepthRole: return n->depth();
        case VisibleRole: return true;
        case LockedRole: return false;
        case SelectedRole: return m_backend->editingClip() == n->id && (m_backend->editingClipKind() == QLatin1String("mask")) == mask;
        case ExpandedRole: return false;
        case HasChildrenRole: return false;
        case IsLayerRole: case IsActiveLayerRole: return false;
        case FillRole: case StrokeRole: return QString();
        case EffectiveHiddenRole: return !n->effectivelyVisible();
        case ChildCountRole: return 0;
        case ClipKindRole: return QString();
        case ClipRowRole: return row.clipRow;
        }
        return {};
    }
    switch (role) {
    case ClipRowRole: return QString();
    case IdRole: return n->id;
    case NameRole: return n->displayName();
    case TypeRole: return nodeTypeName(n->type);
    case IconRole:
        switch (n->type) {
        case NodeType::Layer: return QStringLiteral("layers");
        case NodeType::Group: return QStringLiteral("folder");
        case NodeType::Rect: return QStringLiteral("square");
        case NodeType::Ellipse: return QStringLiteral("circle");
        case NodeType::Path: return QStringLiteral("pen-tool");
        case NodeType::Line: return QStringLiteral("minus");
        case NodeType::Text: return QStringLiteral("type");
        case NodeType::Image: return QStringLiteral("image");
        case NodeType::Use: return QStringLiteral("diamond");
        case NodeType::Unknown: return QStringLiteral("code");
        }
        return {};
    case ClipKindRole:
        // "clip" | "mask" | "" — the badge the row shows.
        if (!n->clipRef.isEmpty() && m_backend->document()->clipFor(n, false)) return QStringLiteral("clip");
        if (!n->maskRef.isEmpty() && m_backend->document()->clipFor(n, true)) return QStringLiteral("mask");
        return QString();
    case DepthRole: return n->depth() - 1;
    case VisibleRole: return n->visible;
    case LockedRole: return n->locked;
    case SelectedRole: return m_selectedSet.contains(n->id);
    case ExpandedRole: return !m_collapsed.contains(n->id);
    case HasChildrenRole: return n->childCount() > 0;
    case ChildCountRole: return n->childCount();
    case IsLayerRole: return n->type == NodeType::Layer;
    case IsActiveLayerRole: return n->type == NodeType::Layer && n->id == m_backend->activeLayerId();
    case FillRole: return n->hasOwnStyle() && n->style.fill.kind == Paint::Color ? n->style.fill.toSvg() : QString();
    case StrokeRole: return n->hasOwnStyle() && n->style.stroke.paint.kind == Paint::Color ? n->style.stroke.paint.toSvg() : QString();
    case EffectiveHiddenRole: return !n->effectivelyVisible();
    }
    return {};
}

QHash<int, QByteArray> ObjectModel::roleNames() const {
    return {{IdRole, "id"}, {NameRole, "name"}, {TypeRole, "type"}, {IconRole, "icon"}, {DepthRole, "depth"}, {VisibleRole, "shown"}, {LockedRole, "locked"},
            {SelectedRole, "selected"}, {ExpandedRole, "expanded"}, {HasChildrenRole, "hasChildren"}, {IsLayerRole, "isLayer"}, {IsActiveLayerRole, "isActiveLayer"},
            {FillRole, "fill"}, {StrokeRole, "stroke"}, {EffectiveHiddenRole, "effectiveHidden"}, {ChildCountRole, "childCount"}, {ClipKindRole, "clipKind"}, {ClipRowRole, "clipRow"}};
}

void ObjectModel::toggleExpanded(const QString &id) { setExpanded(id, m_collapsed.contains(id)); }

void ObjectModel::setExpanded(const QString &id, bool expanded) {
    if (expanded) m_collapsed.remove(id); else m_collapsed.insert(id);
    m_backend->setDocumentUiState(QStringLiteral("layers"), QStringList(m_collapsed.values()));
    rebuild();
}

int ObjectModel::rowOf(const QString &id) const {
    for (int i = 0; i < m_rows.size(); ++i) if (m_rows[i].clipRow.isEmpty() && m_rows[i].node->id == id) return i;
    return -1;
}

void ObjectModel::revealSelection() {
    bool changed = false;
    for (Node *n : m_backend->selectedNodes()) for (Node *p = n->parent; p; p = p->parent) if (m_collapsed.remove(p->id)) changed = true;
    if (changed) { m_backend->setDocumentUiState(QStringLiteral("layers"), QStringList(m_collapsed.values())); rebuild(); }
}

void ObjectModel::setFilter(const QString &text) { if (text == m_filter) return; m_filter = text; rebuild(); }
