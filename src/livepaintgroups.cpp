#include "backend.h"
#include "core/commands.h"
#include "core/livepaint.h"
#include "macrorecorder.h"
#include <QPainterPathStroker>
#include <QRegularExpression>
#include <QScopeGuard>
#include <algorithm>

namespace {
bool boundary(const Node *n) {
    return n &&
           (n->type == NodeType::Rect || n->type == NodeType::Ellipse || n->type == NodeType::Path ||
            n->type == NodeType::Line) &&
           n->livePaintFace.isEmpty() && n->effectivelyVisible() && !n->effectivelyLocked();
}
// Keep an existing gradient in its original place when its fill is moved
// from a boundary to a face in group coordinates.
Paint facePaint(const Node *source) {
    Paint p = source->style.fill;
    if (p.isGradient() || p.isFreeform()) {
        if (p.objectBounds) {
            const QRectF b = source->localPath().boundingRect();
            p.gradientTransform = p.gradientTransform * QTransform(std::max<qreal>(b.width(), 1e-6), 0, 0,
                                                                   std::max<qreal>(b.height(), 1e-6), b.x(), b.y());
        }
        p.gradientTransform = p.gradientTransform * source->transform;
        p.objectBounds = false;
        p.ref.clear();
    }
    return p;
}
} // namespace

Node *Backend::selectedLivePaintGroup() const {
    Node *group = nullptr;
    for (Node *n : selectedNodes()) {
        while (n && !n->isLivePaint())
            n = n->parent;
        if (!n || (group && group != n))
            return nullptr;
        group = n;
    }
    return group;
}
bool Backend::selectionIsLivePaint() const {
    return selectedLivePaintGroup() != nullptr;
}
qreal Backend::shapeGap() const {
    const Node *g = m_tool == QLatin1String("livepaint") ? selectedLivePaintGroup() : nullptr;
    return g ? g->livePaintGap : m_shapeGap;
}

void Backend::refreshLivePaintRegions() const {
    if (m_tool != QLatin1String("livepaint"))
        return;
    m_regions.clear();
    m_regionKeys.clear();
    Node *g = selectedLivePaintGroup();
    if (!g && m_livePaintPreview) {
        g = m_livePaintPreview.get();
        g->livePaintGap = m_shapeGap;
        for (int i = 0; i < m_regionSources.size(); ++i) {
            Node *preview = g->child(i);
            const Node *source = m_doc->find(m_regionSources[i]);
            if (!preview)
                continue;
            if (!source) {
                preview->visible = false;
                continue;
            }
            preview->setProps(source->props());
            preview->transform = source->worldTransform();
            preview->livePaintSource = i + 1;
        }
    }
    if (!g)
        return;
    const QTransform world = g->worldTransform();
    for (const auto &face : LivePaint::regions(g).faces) {
        m_regions << Geometry::Region{world.map(face.path), face.sources};
        m_regionKeys << face.key;
    }
}

bool Backend::beginLivePaint() {
    if (Node *g = selectedLivePaintGroup()) {
        m_shapeGap = g->livePaintGap;
        refreshLivePaintRegions();
        if (!LivePaint::regions(g).error.isEmpty())
            setStatus(LivePaint::regions(g).error);
        else
            setStatus(tr("Live Paint: click to fill; Alt+click samples; Direct Selection edits the boundaries"));
        return !m_regions.isEmpty();
    }
    m_livePaintPreview = std::make_shared<Node>(NodeType::Group);
    m_livePaintPreview->livePaintGap = m_shapeGap;
    std::vector<Node *> all;
    m_doc->root()->collect(all);
    for (Node *n : all)
        if (m_selection.contains(n->id) && boundary(n)) {
            m_regionSources << n->id;
            m_livePaintPreview->appendChild(n->clone());
        }
    refreshLivePaintRegions();
    const auto &result = LivePaint::regions(m_livePaintPreview.get());
    if (!result.error.isEmpty())
        setStatus(result.error);
    else
        setStatus(m_regions.isEmpty()
                      ? tr("Live Paint: select paths or lines that enclose an area; Gap joins nearby endpoints")
                      : tr("Live Paint: click an area to create a live group and fill it; Alt+click samples"));
    return !m_regions.isEmpty();
}

void Backend::makeLivePaint() {
    CommandScope recording(this, QStringLiteral("makeLivePaint"), {});
    if (selectedLivePaintGroup())
        return;
    auto selected = selectedNodes();
    if (selected.empty())
        return;
    Node *parent = selected.front()->parent;
    for (Node *n : selected) {
        if (!boundary(n) || n->parent != parent || !n->style.effects.isEmpty() || !n->style.extras.isEmpty() ||
            !n->clipRef.isEmpty() || !n->maskRef.isEmpty() || n->brush.isValid() || !n->style.blend.isEmpty() ||
            n->style.opacity < 1 || n->style.fill.kind == Paint::Pattern || n->style.fill.kind == Paint::Mesh ||
            n->style.fill.kind == Paint::Reference) {
            setStatus(tr("Live Paint needs plain paths or shapes in one parent. Expand effects, patterns, meshes or "
                         "clipped artwork first."));
            return;
        }
    }
    std::sort(selected.begin(), selected.end(),
              [](Node *a, Node *b) { return a->indexInParent() < b->indexInParent(); });
    QList<LivePaint::Source> sources;
    for (Node *n : selected)
        sources << LivePaint::Source{int(sources.size() + 1), n->transform.map(n->paintPath())};
    const auto result = LivePaint::build(sources, m_shapeGap);
    if (!result.error.isEmpty() || (result.faces.isEmpty() && (!m_livePaintEdges || result.edges.isEmpty()))) {
        setStatus(result.error.isEmpty() ? tr("Those boundaries contain no paintable edges") : result.error);
        return;
    }
    auto *stack = m_doc->undoStack();
    stack->beginMacro(tr("Make Live Paint"));
    groupSelection();
    Node *g = m_doc->find(m_selection.value(0));
    NodeProps before = g->props(), after = before;
    after.livePaintGap = m_shapeGap;
    after.name = tr("Live Paint");
    stack->push(new SetPropsCommand(m_doc, g->id, before, after, tr("Make Live Paint")));
    // Faces go below the original editable outlines. Original fill colours
    // seed the cells; boundary nodes become strokes only, as on release.
    int at = 0;
    for (const auto &face : result.faces) {
        auto n = std::make_unique<Node>(NodeType::Path);
        n->id = m_doc->nextId(QStringLiteral("region"));
        n->name = tr("Painted Region");
        n->livePaintFace = face.key;
        n->path = PathData::fromPainterPath(face.path);
        n->style.fill = Paint::none();
        for (int key : face.sources)
            if (key > 0 && key <= int(selected.size()) && selected[key - 1]->style.fill.kind != Paint::None) {
                const Paint p = facePaint(selected[key - 1]);
                const bool opaque =
                    p.opacity == 1 &&
                    ((p.kind == Paint::Color && p.color.alpha() == 255) ||
                     (p.isGradient() && std::all_of(p.stops.cbegin(), p.stops.cend(),
                                                    [](const GradientStop &s) { return s.color.alpha() == 255; })));
                if (n->style.fill.kind == Paint::None || opaque) {
                    n->style.fill = p;
                    n->style.extras.clear();
                } else {
                    AppearanceItem item;
                    item.paint = p;
                    n->style.extras << item;
                }
            }
        stack->push(new InsertNodeCommand(m_doc, g->id, at++, std::move(n), tr("Make Live Paint")));
    }
    int key = 0;
    for (Node *n : selected) {
        before = n->props();
        after = before;
        after.livePaintSource = ++key;
        after.style.fill = Paint::none();
        stack->push(new SetPropsCommand(m_doc, n->id, before, after, tr("Make Live Paint")));
    }
    stack->endMacro();
    beginShapeBuilder();
    emit selectionChanged();
    emit sceneChanged();
    setStatus(tr("Live Paint group made — Direct Selection edits its boundaries; Expand freezes the fills; Release "
                 "keeps the outlines"));
}

void Backend::paintRegion(int region) {
    refreshLivePaintRegions();
    if (region < 0 || region >= m_regions.size())
        return;
    const QString key = m_regionKeys.value(region);
    auto *stack = m_doc->undoStack();
    stack->beginMacro(tr("Live Paint"));
    const auto finish = qScopeGuard([&] { stack->endMacro(); });
    Node *g = selectedLivePaintGroup();
    // Refused conversions must not create an empty undo macro or lose redo.
    if (!g) {
        makeLivePaint();
        g = selectedLivePaintGroup();
        if (!g)
            return;
    }
    if (g->effectivelyLocked() || !g->effectivelyVisible())
        return;
    const Paint paint = m_default.fill; // None deliberately clears a region.
    const LivePaint::Face *target = nullptr;
    const auto &faces = LivePaint::regions(g).faces;
    for (const auto &face : faces)
        if (face.key == key) {
            target = &face;
            break;
        }
    if (!target)
        return;
    const Node *current = LivePaint::owner(g, *target);
    if (current && current->effectivelyLocked()) {
        setStatus(tr("That Live Paint region is locked"));
        return;
    }
    if (current && current->style.fill == paint && current->style.extras.isEmpty())
        return;
    int order = 0;
    Node *assignment = nullptr;
    for (const auto &c : g->children) {
        order = std::max(order, c->livePaintOrder);
        if (c->livePaintFace == key)
            assignment = c.get();
    }
    if (assignment) {
        NodeProps before = assignment->props(), after = before;
        after.style.fill = paint;
        after.style.extras.clear();
        after.livePaintOrder = order + 1;
        m_doc->undoStack()->push(new SetPropsCommand(m_doc, assignment->id, before, after, tr("Live Paint")));
    } else {
        auto n = std::make_unique<Node>(NodeType::Path);
        n->id = m_doc->nextId(QStringLiteral("region"));
        n->name = tr("Painted Region");
        n->livePaintFace = key;
        n->livePaintOrder = order + 1;
        n->style.fill = paint;
        n->path = PathData::fromPainterPath(target->path);
        m_doc->undoStack()->push(new InsertNodeCommand(m_doc, g->id, 0, std::move(n), tr("Live Paint")));
    }
    setStatus(tr("Filled a live region — its colour follows boundary edits"));
}

void Backend::sampleRegion(int region) {
    refreshLivePaintRegions();
    if (region < 0 || region >= m_regions.size())
        return;
    const Paint *paint = nullptr;
    if (Node *g = selectedLivePaintGroup()) {
        for (const auto &face : LivePaint::regions(g).faces)
            if (face.key == m_regionKeys.value(region)) {
                if (const Node *n = LivePaint::owner(g, face))
                    paint = n->style.extras.isEmpty() ? &n->style.fill : &n->style.extras.last().paint;
                break;
            }
    } else
        for (int key : m_regions[region].sources)
            if (const Node *n = m_doc->find(m_regionSources.value(key - 1)))
                if (n->style.fill.kind != Paint::None)
                    paint = &n->style.fill;
    if (!paint)
        return;
    m_default.fill = *paint;
    emit appearanceChanged();
    setStatus(tr("Default fill sampled from the region"));
}

void Backend::expandLivePaint() {
    CommandScope recording(this, QStringLiteral("expandLivePaint"), {});
    Node *g = selectedLivePaintGroup();
    if (!g || g->effectivelyLocked())
        return;
    const QString id = g->id;
    auto *stack = m_doc->undoStack();
    stack->beginMacro(tr("Expand Live Paint"));
    // Snapshot all faces before clearing any assignments (which would change
    // ownership of merged regions while walking the children).
    QList<QPair<QString, NodeProps>> baked;
    for (const auto &c : g->children) {
        NodeProps p = c->props();
        if (!p.livePaintFace.isEmpty())
            p.path = PathData::fromPainterPath(c->localPath());
        if (p.livePaintSource > 0 && c->paintPath() != c->localPath()) {
            p.type = NodeType::Path;
            p.path = PathData::fromPainterPath(c->paintPath());
        }
        p.livePaintFace.clear();
        p.livePaintSource = 0;
        p.livePaintOrder = 0;
        baked << qMakePair(c->id, p);
    }
    for (const auto &p : baked)
        stack->push(
            new SetPropsCommand(m_doc, p.first, m_doc->find(p.first)->props(), p.second, tr("Expand Live Paint")));
    NodeProps before = g->props(), after = before;
    after.livePaintGap = -1;
    after.name = tr("Expanded Live Paint");
    stack->push(new SetPropsCommand(m_doc, id, before, after, tr("Expand Live Paint")));
    stack->endMacro();
    setSelection({id});
    beginShapeBuilder();
    setStatus(tr("Live Paint expanded to ordinary editable paths"));
}

void Backend::releaseLivePaint() {
    CommandScope recording(this, QStringLiteral("releaseLivePaint"), {});
    Node *g = selectedLivePaintGroup();
    if (!g || g->effectivelyLocked())
        return;
    const QString id = g->id;
    auto *stack = m_doc->undoStack();
    stack->beginMacro(tr("Release Live Paint"));
    QStringList remove;
    for (const auto &c : g->children)
        if (!c->livePaintFace.isEmpty())
            remove << c->id;
    for (const QString &child : remove)
        stack->push(new RemoveNodeCommand(m_doc, child, tr("Release Live Paint")));
    for (const auto &c : g->children) {
        NodeProps before = c->props(), after = before;
        after.livePaintSource = 0;
        stack->push(new SetPropsCommand(m_doc, c->id, before, after, tr("Release Live Paint")));
    }
    NodeProps before = g->props(), after = before;
    after.livePaintGap = -1;
    stack->push(new SetPropsCommand(m_doc, id, before, after, tr("Release Live Paint")));
    setSelection({id});
    ungroupSelection();
    stack->endMacro();
    setStatus(tr("Live Paint released — original boundary paths and strokes remain"));
}

int Backend::livePaintEdgeAt(const QPointF &point, qreal tolerance) const {
    refreshLivePaintRegions();
    const Node *g = selectedLivePaintGroup();
    if (!g && m_livePaintPreview)
        g = m_livePaintPreview.get();
    if (!g)
        return -1;
    const auto &edges = LivePaint::regions(g).edges;
    QPainterPathStroker hit;
    hit.setWidth(tolerance * 2);
    hit.setCapStyle(Qt::RoundCap);
    for (int i = edges.size() - 1; i >= 0; --i)
        if (hit.createStroke(g->worldTransform().map(edges[i].path)).contains(point))
            return i;
    return -1;
}
QPainterPath Backend::livePaintEdgePath(int index) const {
    refreshLivePaintRegions();
    const Node *g = selectedLivePaintGroup();
    if (!g && m_livePaintPreview)
        g = m_livePaintPreview.get();
    if (!g)
        return {};
    const auto &edges = LivePaint::regions(g).edges;
    return index >= 0 && index < edges.size() ? g->worldTransform().map(edges[index].path) : QPainterPath();
}
void Backend::paintLivePaintEdge(int index, bool sample) {
    CommandScope recording(this, QStringLiteral("paintLivePaintEdge"), {index, sample});
    refreshLivePaintRegions();
    Node *g = selectedLivePaintGroup();
    if (!g) {
        makeLivePaint();
        g = selectedLivePaintGroup();
    }
    if (!g || g->effectivelyLocked() || !g->effectivelyVisible())
        return;
    const auto &edges = LivePaint::regions(g).edges;
    if (index < 0 || index >= edges.size())
        return;
    const auto edge = edges[index];
    const Node *current = LivePaint::edgeOwner(g, edge);
    const Node *source = nullptr;
    int order = 0;
    for (const auto &c : g->children) {
        if (c->livePaintSource == edge.source)
            source = c.get();
        order = std::max(order, c->livePaintOrder);
    }
    if ((current && current->effectivelyLocked()) || (source && source->effectivelyLocked()))
        return;
    if (sample) {
        if (current)
            m_default.stroke = current->style.stroke;
        else if (source)
            m_default.stroke = source->style.stroke;
        emit appearanceChanged();
        setStatus(tr("Default stroke sampled from the Live Paint edge"));
        return;
    }
    const StrokeStyle stroke = m_default.stroke;
    if (current && current->style.stroke == stroke)
        return;
    if (current) {
        NodeProps before = current->props(), after = before;
        after.style.stroke = stroke;
        after.livePaintOrder = order + 1;
        commitProps(current->id, before, after, tr("Paint Live Edge"));
    } else {
        auto node = std::make_unique<Node>(NodeType::Path);
        node->id = m_doc->nextId(QStringLiteral("edge"));
        node->name = tr("Painted Edge");
        node->livePaintFace = edge.key;
        node->livePaintOrder = order + 1;
        node->path = PathData::fromPainterPath(edge.path);
        node->style.fill = Paint::none();
        node->style.stroke = stroke;
        m_doc->undoStack()->push(new InsertNodeCommand(m_doc, g->id, -1, std::move(node), tr("Paint Live Edge")));
    }
    setStatus(tr("Edge painted with the default stroke; its colour follows boundary edits"));
}

void Backend::mergeLivePaint() {
    CommandScope recording(this, QStringLiteral("mergeLivePaint"), {});
    auto groups = selectedNodes();
    if (groups.size() < 2) {
        setStatus(tr("Select two or more Live Paint groups to merge"));
        return;
    }
    Node *parent = groups.front()->parent;
    for (const Node *g : groups)
        if (!g->isLivePaint() || g->parent != parent || g->effectivelyLocked() || !g->effectivelyVisible() ||
            g->style.opacity != 1 || !g->style.blend.isEmpty() || !g->style.effects.isEmpty() ||
            !g->clipRef.isEmpty() || !g->maskRef.isEmpty()) {
            setStatus(
                tr("Merge needs unlocked Live Paint groups in one parent, without group effects, opacity or clipping"));
            return;
        }
    std::sort(groups.begin(), groups.end(),
              [](const Node *a, const Node *b) { return a->indexInParent() < b->indexInParent(); });
    auto merged = std::make_unique<Node>(NodeType::Group);
    merged->id = m_doc->nextId(QStringLiteral("livepaint"));
    merged->name = tr("Live Paint");
    merged->livePaintGap = 0;
    QList<LivePaint::Source> sources;
    int key = 0, order = 0;
    struct OldEdge {
        QPainterPath path;
        StrokeStyle stroke;
    };
    QList<OldEdge> painted;
    for (const Node *g : groups) {
        QMap<int, int> mapping;
        for (const auto &c : g->children)
            if (c->livePaintSource > 0)
                mapping[c->livePaintSource] = ++key;
        merged->livePaintGap = std::max(merged->livePaintGap, g->livePaintGap);
        for (const auto &edge : LivePaint::regions(g).edges)
            if (const Node *owner = LivePaint::edgeOwner(g, edge))
                painted << OldEdge{g->transform.map(edge.path), owner->style.stroke};
        for (const auto &c : g->children) {
            if (c->livePaintFace.startsWith(QLatin1String("edge:")))
                continue;
            auto node = c->clone();
            node->transform = node->transform * g->transform;
            if (node->livePaintSource > 0) {
                node->livePaintSource = mapping.value(node->livePaintSource);
                sources << LivePaint::Source{node->livePaintSource, node->transform.map(node->localPath())};
            } else if (!node->livePaintFace.isEmpty()) {
                QStringList tokens;
                for (QString token : node->livePaintFace.section('#', 0, 0).split(',')) {
                    const QRegularExpression pattern(QStringLiteral("^([ce])(\\d+)([+-]?)$"));
                    const auto match = pattern.match(token);
                    if (match.hasMatch())
                        token = match.captured(1) + QString::number(mapping.value(match.captured(2).toInt())) +
                                match.captured(3);
                    tokens << token;
                }
                std::sort(tokens.begin(), tokens.end());
                node->livePaintFace = tokens.join(',') + "#" + node->livePaintFace.section('#', 1);
                node->livePaintOrder = ++order;
                node->path = PathData::fromPainterPath(node->transform.map(c->localPath()));
                node->style.fill = facePaint(c.get());
                if (node->style.fill.isGradient() || node->style.fill.isFreeform())
                    node->style.fill.gradientTransform = node->style.fill.gradientTransform * g->transform;
                for (auto &extra : node->style.extras)
                    if (extra.paint.isGradient() || extra.paint.isFreeform())
                        extra.paint.gradientTransform = extra.paint.gradientTransform * g->transform;
                node->transform = QTransform();
            }
            merged->appendChild(std::move(node));
        }
    }
    const auto topology = LivePaint::build(sources, merged->livePaintGap);
    if (!topology.error.isEmpty()) {
        setStatus(topology.error);
        return;
    }
    QPainterPathStroker probe;
    probe.setWidth(.5);
    for (const auto &edge : topology.edges)
        for (auto it = painted.crbegin(); it != painted.crend(); ++it)
            if (probe.createStroke(it->path).contains(edge.path.pointAtPercent(.5))) {
                auto n = std::make_unique<Node>(NodeType::Path);
                n->id = m_doc->nextId("edge");
                n->name = tr("Painted Edge");
                n->livePaintFace = edge.key;
                n->livePaintOrder = ++order;
                n->path = PathData::fromPainterPath(edge.path);
                n->style.fill = Paint::none();
                n->style.stroke = it->stroke;
                merged->appendChild(std::move(n));
                break;
            }
    const QString id = merged->id, parentId = parent->id;
    const int at = groups.front()->indexInParent();
    QStringList ids;
    for (Node *g : groups)
        ids << g->id;
    auto *stack = m_doc->undoStack();
    stack->beginMacro(tr("Merge Live Paint"));
    for (const QString &old : ids)
        stack->push(new RemoveNodeCommand(m_doc, old, tr("Merge Live Paint")));
    stack->push(new InsertNodeCommand(m_doc, parentId, at, std::move(merged), tr("Merge Live Paint")));
    stack->endMacro();
    setSelection({id});
    setTool(QStringLiteral("livepaint"));
    beginShapeBuilder();
    setStatus(tr("Live Paint groups merged; their boundaries, fills and painted edges remain editable"));
}
