#include "backend.h"
#include "core/commands.h"
#include "core/renderer.h"
#include "macrorecorder.h"
#include <QSet>
#include <QXmlStreamReader>
#include <cmath>

namespace {
bool finiteTransform(const QTransform &t) {
    return std::isfinite(t.m11()) && std::isfinite(t.m12()) && std::isfinite(t.m13())
        && std::isfinite(t.m21()) && std::isfinite(t.m22()) && std::isfinite(t.m23())
        && std::isfinite(t.m31()) && std::isfinite(t.m32()) && std::isfinite(t.m33());
}

bool finiteRect(const QRectF &r) {
    return std::isfinite(r.x()) && std::isfinite(r.y()) && std::isfinite(r.right()) && std::isfinite(r.bottom());
}

QRectF areaFrameBounds(const Node *node) {
    QRectF bounds;
    if (node->type == NodeType::Text && node->text.kind == TextData::Area) bounds = node->worldTransform().mapRect(node->text.box);
    for (const auto &child : node->children) if (child->visible) bounds |= areaFrameBounds(child.get());
    return bounds;
}

QRectF copyBounds(const Node *node) {
    // Include empty area frames without re-rendering every subtree's bounds.
    return node->worldTransform().mapRect(SceneRenderer::visualLocalBounds(node)) | areaFrameBounds(node);
}

bool hasOpaqueIds(const Node *node) {
    if (node->type == NodeType::Unknown) return true;
    if (node->innerXml.isEmpty()) return false;
    QXmlStreamReader xml(QStringLiteral("<copy>") + node->innerXml + QStringLiteral("</copy>"));
    xml.setNamespaceProcessing(false);
    while (!xml.atEnd()) {
        xml.readNext();
        if (!xml.isStartElement()) continue;
        for (const auto &attribute : xml.attributes())
            if (attribute.qualifiedName() == QLatin1String("id") || attribute.qualifiedName() == QLatin1String("xml:id")) return true;
    }
    return xml.hasError();
}
}

int Backend::duplicateArtboard(int index, bool withArtwork) {
    if (index < 0 || index >= m_doc->artboards.size()) return -1;
    if (m_doc->isolating() || m_editing || !documentUiState(QStringLiteral("textDraft")).toMap().value(QStringLiteral("id")).toString().isEmpty()) {
        setStatus(tr("Finish the current edit before duplicating an artboard."));
        return -1;
    }
    const Artboard source = m_doc->artboards[index];
    const QRectF allBoards = m_doc->artboardsBounds();
    if (!source.rect.isValid() || !finiteRect(source.rect) || !finiteRect(allBoards)) return -1;

    QStringList candidates;
    QRectF artworkBounds;
    bool validGeometry = true;
    const auto visit = [&](const auto &self, const Node *parent) -> void {
        for (const auto &child : parent->children) {
            if (!child->visible) continue;
            if (!finiteTransform(child->worldTransform())) { validGeometry = false; continue; }
            if (child->type == NodeType::Layer) {
                if (!child->worldTransform().isInvertible()) { validGeometry = false; continue; }
                self(self, child.get()); continue;
            }
            const QRectF bounds = copyBounds(child.get());
            validGeometry = validGeometry && finiteRect(bounds);
            artworkBounds |= bounds;
            if (bounds.intersects(source.rect)) candidates << child->id;
        }
    };
    if (withArtwork) visit(visit, m_doc->root());
    if (!validGeometry) { setStatus(tr("The artwork has invalid geometry.")); return -1; }
    int additionalFrames = 0;
    const auto sources = duplicationSources(candidates, &additionalFrames);
    QRectF selectedBounds;
    QStringList sourceIds;
    for (Node *root : sources) {
        // Adding siblings must not change the bounds used by a parent's
        // clip, mask or live effects, which could alter the source artwork.
        for (Node *parent = root->parent; parent; parent = parent->parent) {
            if (!parent->clipRef.isEmpty() || !parent->maskRef.isEmpty() || parent->style.hasStack() || parent->style.opacity != 1 || (!parent->style.blend.isEmpty() && parent->style.blend != QLatin1String("normal")) || !parent->worldTransform().isInvertible()) {
                setStatus(tr("This artwork has a clipped, masked, translucent, blended, effected or collapsed parent. Duplicate an empty artboard instead."));
                return -1;
            }
        }
        std::vector<Node *> nodes{root}; root->collect(nodes);
        for (const Node *node : nodes) {
            if (!finiteTransform(node->worldTransform()) || hasOpaqueIds(node) || (node->type == NodeType::Text && node->text.kind == TextData::OnPath && !node->worldTransform().isInvertible())) {
                setStatus(tr("This artwork contains SVG content that cannot yet be copied independently. Duplicate an empty artboard instead."));
                return -1;
            }
        }
        const QRectF bounds = copyBounds(root);
        if (!finiteRect(bounds)) { setStatus(tr("The artwork has invalid geometry.")); return -1; }
        for (const Node *node : nodes) if (node->type == NodeType::Text && node->text.kind == TextData::OnPath) {
            const auto baseline = node->textPathGeometry();
            for (int i = 0; i < baseline.elementCount(); ++i) {
                const auto point = baseline.elementAt(i);
                if (!std::isfinite(point.x) || !std::isfinite(point.y)) {
                    setStatus(tr("The text baseline has invalid geometry.")); return -1;
                }
            }
        }
        sourceIds << root->id;
        selectedBounds |= bounds;
    }
    // Leave room for objects which straddle a board or live on the pasteboard.
    qreal dx = allBoards.right() + 40 - source.rect.left();
    if (!sources.empty()) dx = std::max(allBoards.right(), std::max(artworkBounds.right(), selectedBounds.right())) + 40
        - std::min(source.rect.left(), selectedBounds.left());
    dx = std::ceil(dx);
    Artboard copy = source;
    copy.rect.translate(dx, 0);
    if (!std::isfinite(dx) || !finiteRect(copy.rect) || (withArtwork && (!finiteRect(artworkBounds) || !finiteRect(selectedBounds)))) return -1;
    QSet<QString> boardIds;
    for (const Artboard &board : m_doc->artboards) boardIds.insert(board.id);
    do { copy.id = m_doc->nextId(QStringLiteral("artboard")); } while (boardIds.contains(copy.id));
    const QString base = source.name.isEmpty() ? tr("Artboard") : source.name;
    QSet<QString> names;
    for (const Artboard &board : m_doc->artboards) names.insert(board.name);
    copy.name = tr("%1 copy").arg(base);
    for (int number = 2; names.contains(copy.name); ++number) copy.name = tr("%1 copy %2").arg(base).arg(number);

    CommandScope recording(this, QStringLiteral("duplicateArtboard"), {index, withArtwork});
    UndoStack *stack = m_doc->undoStack();
    const QString label = tr("Duplicate Artboard");
    stack->beginMacro(label);
    setSelection(sourceIds);
    if (!sourceIds.isEmpty()) duplicateSelection();
    // Translate wrappers, retaining each copied object's original local
    // transform. In-tree <use> references render that local transform, so
    // translating the target itself would shift the instance twice.
    QStringList roots;
    for (Node *node : selectedNodes()) {
        auto group = std::make_unique<Node>(NodeType::Group);
        group->id = m_doc->nextId(QStringLiteral("g"));
        group->name = node->name;
        group->locked = node->locked;
        roots << group->id;
        stack->push(new InsertNodeCommand(m_doc, node->parent->id, node->indexInParent(), std::move(group), label));
        stack->push(new MoveNodeCommand(m_doc, node->id, roots.last(), -1, label));
    }
    QSet<QString> copiedIds;
    std::vector<Node *> copiedNodes;
    for (Node *root : selectedNodes()) { copiedNodes.push_back(root); root->collect(copiedNodes); }
    for (const Node *node : copiedNodes) copiedIds.insert(node->id);
    for (Node *node : copiedNodes) {
        if (node->type != NodeType::Text || node->text.kind != TextData::OnPath || node->text.pathRef.isEmpty() || copiedIds.contains(node->text.pathRef)) continue;
        // Text follows its baseline in world space. Freeze an external
        // baseline into a hidden sibling before moving this copy; keep the
        // pair in one group so subsequent moves remain independent too.
        auto baseline = std::make_unique<Node>(NodeType::Path);
        baseline->id = m_doc->nextId(QStringLiteral("path"));
        const QString baselineId = baseline->id;
        baseline->name = tr("Text baseline");
        baseline->visible = false;
        baseline->style.fill = Paint::none();
        baseline->style.stroke.paint = Paint::none();
        baseline->path = PathData::fromPainterPath(node->textPathGeometry());
        baseline->transform = node->transform;
        stack->push(new InsertNodeCommand(m_doc, node->parent->id, -1, std::move(baseline), label));
        const NodeProps before = node->props();
        NodeProps after = before; after.text.pathRef = baselineId;
        stack->push(new SetPropsCommand(m_doc, node->id, before, after, label));
    }
    setSelection(roots);
    if (!roots.isEmpty()) { beginEdit(); setEditTransform(QTransform::fromTranslate(dx, 0)); endEdit(label); }
    QList<Artboard> boards = m_doc->artboards;
    const int newIndex = boards.size();
    boards.append(copy);
    stack->push(new SetArtboardsCommand(m_doc, boards, label));
    stack->endMacro();
    setStatus(additionalFrames > 0 ? tr("Artboard duplicated; included %1 additional linked text frame(s).").arg(additionalFrames) : tr("Artboard duplicated."));
    return newIndex;
}

int Backend::exportArtboardIndex(const QVariantMap &job) const {
    if (job.contains(QStringLiteral("artboardId"))) {
        const QString id = job.value(QStringLiteral("artboardId")).toString();
        if (!id.isEmpty()) for (int i = 0; i < m_doc->artboards.size(); ++i) if (m_doc->artboards[i].id == id) return i;
        return -1;
    }
    bool ok = false;
    const int index = job.value(QStringLiteral("artboardIndex"), 0).toInt(&ok);
    return ok && index >= 0 && index < m_doc->artboards.size() ? index : -1;
}

void Backend::pinArtboardReferences() {
    emit artboardOrderAboutToChange();
    bool changed = false;
    for (QVariant &value : m_queue) {
        auto job = value.toMap();
        if (job.value(QStringLiteral("documentId")).toString() != activeDocumentId()
            || job.value(QStringLiteral("target")).toString() != QLatin1String("artboard") || job.contains(QStringLiteral("artboardId"))) continue;
        const int index = exportArtboardIndex(job);
        job[QStringLiteral("artboardId")] = index < 0 ? QString() : m_doc->artboards[index].id;
        value = job; changed = true;
    }
    if (changed) { saveExportQueue(); emit exportQueueChanged(); }
}

bool Backend::reorderArtboard(int index, int destination) {
    if (m_doc->isolating() || m_editing || index < 0 || destination < 0 || index >= m_doc->artboards.size() || destination >= m_doc->artboards.size()) return false;
    if (index == destination) return true;
    pinArtboardReferences();
    auto boards = m_doc->artboards; boards.move(index, destination);
    m_doc->undoStack()->push(new SetArtboardsCommand(m_doc, boards, tr("Reorder Artboards")));
    return true;
}

bool Backend::setArtboardGeometry(int index, qreal x, qreal y, qreal width, qreal height, bool withArtwork) {
    if (index < 0 || index >= m_doc->artboards.size() || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(width) || !std::isfinite(height) || width < 1 || height < 1) return false;
    auto boards = m_doc->artboards; boards[index].rect = QRectF(x, y, width, height);
    return relocateArtboards(boards, withArtwork, tr("Edit Artboard"));
}

bool Backend::moveArtboard(int index, qreal x, qreal y, bool withArtwork) {
    if (index < 0 || index >= m_doc->artboards.size() || !std::isfinite(x) || !std::isfinite(y)) return false;
    auto boards = m_doc->artboards; boards[index].rect.moveTopLeft(QPointF(x, y));
    return relocateArtboards(boards, withArtwork, tr("Move Artboard"));
}

bool Backend::arrangeArtboards(int columns, qreal spacing, bool withArtwork) {
    const int count = m_doc->artboards.size();
    if (count < 1 || columns < 1 || columns > count || !std::isfinite(spacing) || spacing < 0 || spacing > 10000000) return false;
    auto boards = m_doc->artboards;
    QVector<qreal> widths(columns, 0), heights((count + columns - 1) / columns, 0);
    for (int i = 0; i < count; ++i) {
        if (!boards[i].rect.isValid() || !finiteRect(boards[i].rect)) return false;
        widths[i % columns] = std::max(widths[i % columns], boards[i].rect.width());
        heights[i / columns] = std::max(heights[i / columns], boards[i].rect.height());
    }
    const QPointF origin = boards.first().rect.topLeft();
    qreal y = origin.y();
    for (int row = 0, i = 0; i < count; ++row) {
        qreal x = origin.x();
        for (int col = 0; col < columns && i < count; ++col, ++i) {
            boards[i].rect.moveTopLeft(QPointF(x, y)); x += widths[col] + spacing;
        }
        y += heights[row] + spacing;
    }
    return relocateArtboards(boards, withArtwork, tr("Arrange Artboards"));
}

bool Backend::relocateArtboards(const QList<Artboard> &boards, bool withArtwork, const QString &label) {
    if (m_doc->isolating() || m_editing || !documentUiState(QStringLiteral("textDraft")).toMap().value(QStringLiteral("id")).toString().isEmpty()) {
        setStatus(tr("Finish the current edit before moving artboards.")); return false;
    }
    if (boards == m_doc->artboards) return true;
    for (const auto &board : boards) if (!board.rect.isValid() || !finiteRect(board.rect)) return false;
    QMap<Node *, QPointF> moves;
    QMap<const Node *, QPointF> deltas;
    bool valid = true;
    const auto boundsOf = [&](const auto &self, const Node *node) -> QRectF {
        QRectF bounds;
        if (!node->isContainer() || node->isCompound()) {
            const auto path = node->worldPath();
            if (!path.isEmpty()) {
                bounds = path.controlPointRect();
                // Hidden straight lines still belong to an artboard. Give
                // their zero-width/height axis a small footprint for overlap.
                if (bounds.width() == 0) bounds.adjust(-.5, 0, .5, 0);
                if (bounds.height() == 0) bounds.adjust(0, -.5, 0, .5);
            }
        }
        if (node->type == NodeType::Text && node->text.kind == TextData::Area) bounds |= node->worldTransform().mapRect(node->text.box);
        for (const auto &child : node->children) bounds |= self(self, child.get());
        return bounds;
    };
    const auto visit = [&](const auto &self, Node *parent) -> void {
        for (const auto &child : parent->children) {
            if (child->type == NodeType::Layer) { self(self, child.get()); continue; }
            const QRectF bounds = copyBounds(child.get()) | boundsOf(boundsOf, child.get());
            if (!finiteRect(bounds)) { valid = false; continue; }
            int owner = -1; qreal overlap = 0;
            for (int i = 0; i < m_doc->artboards.size(); ++i) {
                const auto intersection = bounds.intersected(m_doc->artboards[i].rect);
                const qreal area = intersection.isEmpty() ? 0 : intersection.width() * intersection.height();
                if (area > overlap) { overlap = area; owner = i; }
            }
            if (owner < 0) continue;
            const QPointF delta = boards[owner].rect.topLeft() - m_doc->artboards[owner].rect.topLeft();
            if (delta.isNull()) continue;
            const auto parentWorld = child->parent->worldTransform();
            const auto translation = parentWorld * QTransform::fromTranslate(delta.x(), delta.y()) * parentWorld.inverted();
            if (!finiteTransform(translation) || !finiteTransform(child->transform * translation)) valid = false;
            moves[child.get()] = delta;
            std::vector<Node *> nodes{child.get()}; child->collect(nodes);
            for (const Node *node : nodes) {
                deltas[node] = delta;
                if (hasOpaqueIds(node) || !finiteTransform(node->worldTransform())) valid = false;
            }
            for (Node *node = child->parent; node; node = node->parent)
                if (!node->clipRef.isEmpty() || !node->maskRef.isEmpty() || node->style.hasStack() || node->style.opacity != 1
                    || (!node->style.blend.isEmpty() && node->style.blend != QLatin1String("normal")) || !node->worldTransform().isInvertible()) valid = false;
        }
    };
    if (withArtwork) visit(visit, m_doc->root());
    // Text baselines use world coordinates; instances use a target's local
    // transform. Preserve both contracts when their roots move independently.
    QMap<Node *, QPainterPath> baselines;
    QSet<const Node *> instanceTargets;
    std::vector<Node *> all; m_doc->root()->collect(all);
    for (const auto &symbol : m_doc->symbols) if (symbol.content) symbol.content->collect(all);
    for (const auto &clip : m_doc->clips) if (clip.content) clip.content->collect(all);
    for (const auto &pattern : m_doc->patterns) if (pattern.content) pattern.content->collect(all);
    if (withArtwork) for (Node *node : all) {
        if (node->type == NodeType::Use) instanceTargets.insert(m_doc->useTarget(node));
        if (node->type != NodeType::Text || node->text.kind != TextData::OnPath) continue;
        const Node *path = m_doc->findReferencedNode(node->text.pathRef);
        if (!path || deltas.value(path) == deltas.value(node)) continue;
        if (!node->worldTransform().isInvertible() || !node->parent || !m_doc->find(node->id)) { valid = false; continue; }
        const auto geometry = node->textPathGeometry();
        for (int i = 0; i < geometry.elementCount(); ++i) if (!std::isfinite(geometry.elementAt(i).x) || !std::isfinite(geometry.elementAt(i).y)) valid = false;
        baselines[node] = geometry;
    }
    if (!valid) {
        setStatus(tr("This artwork has unsupported SVG, invalid geometry or a composited parent. Turn off Move artwork to move only the artboards.")); return false;
    }
    CommandScope recording(this, QStringLiteral("relocateArtboards"), {});
    auto *stack = m_doc->undoStack(); stack->beginMacro(label);
    // Wrap only roots whose original local transform is externally meaningful.
    QMap<Node *, QPointF> translated;
    for (auto it = moves.cbegin(); it != moves.cend(); ++it) {
        Node *node = it.key();
        if (instanceTargets.contains(node) || baselines.contains(node)) {
            auto wrapper = std::make_unique<Node>(NodeType::Group);
            wrapper->id = m_doc->nextId(QStringLiteral("g")); wrapper->name = node->name; wrapper->locked = node->locked;
            const QString id = wrapper->id;
            stack->push(new InsertNodeCommand(m_doc, node->parent->id, node->indexInParent(), std::move(wrapper), label));
            stack->push(new MoveNodeCommand(m_doc, node->id, id, -1, label));
            translated[m_doc->find(id)] = it.value();
        } else translated[node] = it.value();
    }
    for (auto it = baselines.cbegin(); it != baselines.cend(); ++it) {
        Node *node = it.key();
        if (!moves.contains(node) && (node->parent == m_doc->root() || node->parent->type == NodeType::Layer)) {
            auto wrapper = std::make_unique<Node>(NodeType::Group);
            wrapper->id = m_doc->nextId(QStringLiteral("g")); wrapper->name = node->name; wrapper->locked = node->locked;
            const QString id = wrapper->id;
            stack->push(new InsertNodeCommand(m_doc, node->parent->id, node->indexInParent(), std::move(wrapper), label));
            stack->push(new MoveNodeCommand(m_doc, node->id, id, -1, label));
        }
        auto path = std::make_unique<Node>(NodeType::Path);
        path->id = m_doc->nextId(QStringLiteral("path")); path->name = tr("Text baseline"); path->visible = false;
        path->style.fill = Paint::none(); path->style.stroke.paint = Paint::none();
        path->path = PathData::fromPainterPath(it.value()); path->transform = node->transform;
        const QString id = path->id;
        stack->push(new InsertNodeCommand(m_doc, node->parent->id, -1, std::move(path), label));
        const auto before = node->props(); auto after = before; after.text.pathRef = id;
        stack->push(new SetPropsCommand(m_doc, node->id, before, after, label));
    }
    for (auto it = translated.cbegin(); it != translated.cend(); ++it) {
        Node *node = it.key(); const auto parent = node->parent->worldTransform();
        const auto before = node->props(); auto after = before;
        after.transform = before.transform * parent * QTransform::fromTranslate(it.value().x(), it.value().y()) * parent.inverted();
        stack->push(new SetPropsCommand(m_doc, node->id, before, after, label));
    }
    stack->push(new SetArtboardsCommand(m_doc, boards, label)); stack->endMacro();
    setStatus(withArtwork ? tr("Artboards and their artwork moved.") : tr("Artboards moved.")); return true;
}
