#include "commands.h"
#include "renderer.h"

SetPropsCommand::SetPropsCommand(Document *doc, const QString &id, const NodeProps &before, const NodeProps &after, const QString &text, int mergeId)
    : QUndoCommand(text), m_doc(doc), m_id(id), m_before(before), m_after(after), m_mergeId(mergeId) {}

void SetPropsCommand::undo() {
    if (Node *n = m_doc->find(m_id)) { auto props = m_before; if (!m_doc->resolveTextStyles(props.text)) { setObsolete(true); return; } n->setProps(props); m_doc->notifyNodeChanged(m_id); }
}
void SetPropsCommand::redo() {
    if (Node *n = m_doc->find(m_id)) { auto props = m_after; if (!m_doc->resolveTextStyles(props.text)) { setObsolete(true); return; } n->setProps(props); m_doc->notifyNodeChanged(m_id); }
}

bool SetPropsCommand::mergeWith(const QUndoCommand *other) {
    const auto *o = dynamic_cast<const SetPropsCommand *>(other);
    if (!o || o->m_id != m_id || m_mergeId < 0) return false;
    m_after = o->m_after;
    return true;
}

SetManyPropsCommand::SetManyPropsCommand(Document *doc, QList<Change> changes, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_changes(std::move(changes)) {}

void SetManyPropsCommand::apply(bool after) {
    QStringList ids; ids.reserve(m_changes.size());
    QHash<QString, qsizetype> indices;
    for (qsizetype i = 0; i < m_changes.size(); ++i) { ids << m_changes[i].id; indices.insert(m_changes[i].id, i); }
    const auto nodes = m_doc->findMany(ids);
    QList<NodeProps> props; QList<TextData> textValues;
    for (Node *node : nodes) {
        const auto &change = m_changes[indices.value(node->id)];
        props.append(after ? change.after : change.before); textValues.append(props.last().text);
    }
    if (!m_doc->resolveTextStyles(textValues)) { setObsolete(true); return; }
    qsizetype i = 0;
    for (Node *node : nodes) {
        props[i].text = std::move(textValues[i]); node->setProps(props[i]); ++i;
    }
    if (!nodes.empty()) m_doc->notifyNodeChanged({});
}

SetTransformsCommand::SetTransformsCommand(Document *doc, QList<Change> changes, const QString &text, bool geometryOnly, std::optional<QPointF> translation,
                                           std::vector<Node *> nodes)
    : QUndoCommand(text), m_doc(doc), m_changes(std::move(changes)), m_geometryOnly(geometryOnly), m_translation(translation), m_first(std::move(nodes)) {
    m_ids.reserve(m_changes.size());
    for (const auto &change : std::as_const(m_changes)) m_ids << change.id;
}
void SetTransformsCommand::apply(bool after) {
    const auto nodes = !m_first.empty() && after && m_first.size() == size_t(m_changes.size()) ? std::move(m_first) : m_doc->findMany(m_ids);
    m_first.clear(); m_first.shrink_to_fit();
    // findMany preserves request order (including repeats), omitting missing IDs.
    // Walk both sequences once; no retained node pointers or second ID hash needed.
    auto node = nodes.cbegin();
    for (const auto &change : std::as_const(m_changes)) {
        if (node == nodes.cend()) break;
        if ((*node)->id != change.id) continue;
        (*node)->transform = after ? change.after : change.before;
        ++node;
    }
    if (!nodes.empty()) m_doc->notifyTransformsChanged(m_ids,m_geometryOnly,
        m_translation ? std::optional<QPointF>(after ? *m_translation : -*m_translation) : std::nullopt);
}

InsertNodeCommand::InsertNodeCommand(Document *doc, const QString &parentId, int index, std::unique_ptr<Node> node, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_parentId(parentId), m_index(index), m_node(std::move(node)) {
    if (m_node->id.isEmpty()) m_node->id = doc->nextId(svgTagFor(m_node->type).isEmpty() ? QStringLiteral("el") : svgTagFor(m_node->type));
    m_nodeId = m_node->id;
}

void InsertNodeCommand::redo() {
    Node *parent = m_doc->find(m_parentId);
    if (!parent || !m_node) return;
    if (!m_doc->resolveTextStylesInTrees({m_node.get()})) { setObsolete(true); return; }
    parent->insertChild(m_index < 0 ? parent->childCount() : m_index, std::move(m_node));
    m_doc->notifyStructureChanged();
}

void InsertNodeCommand::undo() {
    Node *n = m_doc->find(m_nodeId);
    if (!n || !n->parent) return;
    m_index = n->indexInParent();
    m_node = n->parent->takeChild(m_index);
    m_doc->notifyStructureChanged();
}

RemoveNodeCommand::RemoveNodeCommand(Document *doc, const QString &id, const QString &text) : QUndoCommand(text), m_doc(doc), m_id(id) {}

void RemoveNodeCommand::redo() {
    Node *n = m_doc->find(m_id);
    if (!n || !n->parent) return;
    m_parentId = n->parent->id;
    m_index = n->indexInParent();
    m_node = n->parent->takeChild(m_index);
    m_doc->notifyStructureChanged();
}

void RemoveNodeCommand::undo() {
    Node *parent = m_doc->find(m_parentId);
    if (!parent || !m_node) return;
    if (!m_doc->resolveTextStylesInTrees({m_node.get()})) { setObsolete(true); return; }
    parent->insertChild(m_index, std::move(m_node));
    m_doc->notifyStructureChanged();
}

MoveNodeCommand::MoveNodeCommand(Document *doc, const QString &id, const QString &toParentId, int toIndex, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_id(id), m_toParent(toParentId), m_toIndex(toIndex) {
    if (Node *n = doc->find(id); n && n->parent) { m_fromParent = n->parent->id; m_fromIndex = n->indexInParent(); }
}

// redo: `index` is an insertion slot counted before the node is taken out
// (so a same-parent move toward the end shifts down by one). undo: `index`
// is the exact final position the node occupied before redo.
void MoveNodeCommand::move(const QString &parentId, int index, bool finalIndex) {
    Node *n = m_doc->find(m_id);
    Node *to = m_doc->find(parentId);
    if (!n || !n->parent || !to || n == to || n->isAncestorOf(to)) return;
    const bool sameParent = n->parent == to;
    const int from = n->indexInParent();
    if (!finalIndex) { m_fromParent = n->parent->id; m_fromIndex = from; }
    std::unique_ptr<Node> owned = n->parent->takeChild(from);
    if (!finalIndex && sameParent && index > from) --index;
    to->insertChild(index < 0 ? to->childCount() : index, std::move(owned));
    m_doc->notifyStructureChanged();
}

void MoveNodeCommand::redo() { move(m_toParent, m_toIndex, false); }
void MoveNodeCommand::undo() { move(m_fromParent, m_fromIndex, true); }

ReplaceNodeCommand::ReplaceNodeCommand(Document *doc,const QString &id,std::unique_ptr<Node> replacement,const QString &text)
    : QUndoCommand(text),m_doc(doc),m_id(id),m_other(std::move(replacement)) { if(m_other)m_other->id=id; }
void ReplaceNodeCommand::swap() {
    Node *node=m_doc->find(m_id);if(!node||!node->parent||!m_other)return;
    if (!m_doc->resolveTextStylesInTrees({m_other.get()})) { setObsolete(true); return; }
    Node *parent=node->parent;const int at=node->indexInParent();
    auto previous=parent->takeChild(at);parent->insertChild(at,std::move(m_other));m_other=std::move(previous);m_doc->notifyStructureChanged();
}
void ReplaceNodeCommand::undo() { swap(); }
void ReplaceNodeCommand::redo() { swap(); }

SetGuidesCommand::SetGuidesCommand(Document *doc, const QList<Guide> &after, bool lockedAfter, bool visibleAfter, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->guides), m_after(after), m_lockedBefore(doc->guidesLocked), m_lockedAfter(lockedAfter), m_visibleBefore(doc->guidesVisible), m_visibleAfter(visibleAfter) {}
void SetGuidesCommand::undo() { m_doc->guides = m_before; m_doc->guidesLocked = m_lockedBefore; m_doc->guidesVisible = m_visibleBefore; m_doc->notifyGuidesChanged(); }
void SetGuidesCommand::redo() { m_doc->guides = m_after; m_doc->guidesLocked = m_lockedAfter; m_doc->guidesVisible = m_visibleAfter; m_doc->notifyGuidesChanged(); }

SetTextStylesCommand::SetTextStylesCommand(Document *doc, const QList<TextStyle> &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->textStyles), m_after(after) {}
void SetTextStylesCommand::undo() { m_doc->textStyles = m_before; m_doc->notifyTextStylesChanged(); }
void SetTextStylesCommand::redo() { m_doc->textStyles = m_after; m_doc->notifyTextStylesChanged(); }

SetParagraphStyleResourcesCommand::SetParagraphStyleResourcesCommand(Document *doc, const ParagraphStyles::Table &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->paragraphStyleResources), m_after(after) {}
void SetParagraphStyleResourcesCommand::apply(const ParagraphStyles::Table &table) {
    if (!m_doc->setParagraphStyleResources(table)) setObsolete(true);
}
void SetParagraphStyleResourcesCommand::undo() { apply(m_before); }
void SetParagraphStyleResourcesCommand::redo() { apply(m_after); }
SetNamedTextStyleResourcesCommand::SetNamedTextStyleResourcesCommand(Document *doc, const ParagraphStyles::Table &paragraphs,
                                                                     const CharacterStyles::Table &characters, const QString &text)
    : SetNamedTextStyleResourcesCommand(doc, paragraphs, characters, doc->defsXml, text) {}
SetNamedTextStyleResourcesCommand::SetNamedTextStyleResourcesCommand(Document *doc, const ParagraphStyles::Table &paragraphs,
                                                                     const CharacterStyles::Table &characters, const QString &definitions, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_beforeParagraphs(doc->paragraphStyleResources), m_afterParagraphs(paragraphs),
      m_beforeCharacters(doc->characterStyleResources), m_afterCharacters(characters), m_beforeDefinitions(doc->defsXml), m_afterDefinitions(definitions) {}
void SetNamedTextStyleResourcesCommand::apply(const ParagraphStyles::Table &paragraphs, const CharacterStyles::Table &characters, const QString &definitions) {
    if (!m_doc->setNamedTextStyleContext(paragraphs, characters, definitions)) setObsolete(true);
}
void SetNamedTextStyleResourcesCommand::undo() { apply(m_beforeParagraphs, m_beforeCharacters, m_beforeDefinitions); }
void SetNamedTextStyleResourcesCommand::redo() { apply(m_afterParagraphs, m_afterCharacters, m_afterDefinitions); }

SetGraphicStylesCommand::SetGraphicStylesCommand(Document *doc, const QList<GraphicStyle> &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->graphicStyles), m_after(after) {}
void SetGraphicStylesCommand::undo() { m_doc->graphicStyles = m_before; m_doc->notifyTextStylesChanged(); }
void SetGraphicStylesCommand::redo() { m_doc->graphicStyles = m_after; m_doc->notifyTextStylesChanged(); }

SetBrushPresetsCommand::SetBrushPresetsCommand(Document *doc, const QList<BrushPreset> &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->brushPresets), m_after(after) {}
void SetBrushPresetsCommand::undo() { m_doc->brushPresets = m_before; m_doc->notifyTextStylesChanged(); }
void SetBrushPresetsCommand::redo() { m_doc->brushPresets = m_after; m_doc->notifyTextStylesChanged(); }

SetGlobalColorsCommand::SetGlobalColorsCommand(Document *doc, const QList<GlobalColor> &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->globalColors), m_after(after) {}
void SetGlobalColorsCommand::undo() { m_doc->globalColors = m_before; m_doc->notifyTextStylesChanged(); }
void SetGlobalColorsCommand::redo() { m_doc->globalColors = m_after; m_doc->notifyTextStylesChanged(); }

SetGridsCommand::SetGridsCommand(Document *doc, const QList<Grid> &after, const QString &activeAfter, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->grids), m_after(after), m_activeBefore(doc->activeGrid), m_activeAfter(activeAfter) {}
void SetGridsCommand::undo() { m_doc->grids = m_before; m_doc->activeGrid = m_activeBefore; m_doc->notifyGridsChanged(); }
void SetGridsCommand::redo() { m_doc->grids = m_after; m_doc->activeGrid = m_activeAfter; m_doc->notifyGridsChanged(); }

SetSlicesCommand::SetSlicesCommand(Document *doc, const QList<Slice> &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->slices), m_after(after) {}
void SetSlicesCommand::undo() { m_doc->slices = m_before; m_doc->notifyArtboardsChanged(); }
void SetSlicesCommand::redo() { m_doc->slices = m_after; m_doc->notifyArtboardsChanged(); }

SetColorProfileCommand::SetColorProfileCommand(Document *doc, const QString &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->colorProfile), m_after(after) {}
void SetColorProfileCommand::undo() { if (!m_doc->setWorkingColorProfile(m_before)) setObsolete(true); }
void SetColorProfileCommand::redo() { if (!m_doc->setWorkingColorProfile(m_after)) setObsolete(true); }

SetArtboardsCommand::SetArtboardsCommand(Document *doc, const QList<Artboard> &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->artboards), m_after(after) {}
void SetArtboardsCommand::undo() { m_doc->artboards = m_before; m_doc->notifyArtboardsChanged(); }
void SetArtboardsCommand::redo() { m_doc->artboards = m_after; m_doc->notifyArtboardsChanged(); }

SetClipsCommand::SetClipsCommand(Document *doc, const QMap<QString, ClipDef> &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->clips), m_after(after) {}

void SetClipsCommand::apply(const QMap<QString, ClipDef> &definitions) {
    auto next = definitions;
    if (!m_doc->resolveTextStylesInDefinitions(next)) { setObsolete(true); return; }
    m_doc->clips = std::move(next); m_doc->notifyClipsChanged();
}
void SetClipsCommand::undo() { apply(m_before); }
void SetClipsCommand::redo() { apply(m_after); }

SetPatternsCommand::SetPatternsCommand(Document *doc, const QMap<QString, PatternDef> &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->patterns), m_after(after) {}

void SetPatternsCommand::apply(const QMap<QString, PatternDef> &definitions) {
    auto next = definitions;
    if (!m_doc->resolveTextStylesInDefinitions(next)) { setObsolete(true); return; }
    m_doc->patterns = std::move(next); m_doc->notifyClipsChanged();
}
void SetPatternsCommand::undo() { apply(m_before); }
void SetPatternsCommand::redo() { apply(m_after); }

SetSymbolsCommand::SetSymbolsCommand(Document *doc, const QMap<QString, SymbolDef> &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->symbols), m_after(after) {}

// Pattern tiles are cached by the pattern's revision, and a pattern may
// paint a symbol instance, so a symbol change drops the tile cache too.
void SetSymbolsCommand::apply(const QMap<QString, SymbolDef> &definitions) {
    auto next = definitions;
    if (!m_doc->resolveTextStylesInDefinitions(next)) { setObsolete(true); return; }
    m_doc->symbols = std::move(next); SceneRenderer::clearTileCache(); m_doc->notifyClipsChanged();
}
void SetSymbolsCommand::undo() { apply(m_before); }
void SetSymbolsCommand::redo() { apply(m_after); }

SetUnitsCommand::SetUnitsCommand(Document *doc, const UnitSettings &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(doc->units), m_after(after) {}
void SetUnitsCommand::undo() { m_doc->units = m_before; m_doc->notifyUnitsChanged(); }
void SetUnitsCommand::redo() { m_doc->units = m_after; m_doc->notifyUnitsChanged(); }

SetVariablesCsvCommand::SetVariablesCsvCommand(Document *doc, const QString &before, const QString &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(before), m_after(after) {}
void SetVariablesCsvCommand::undo() { m_doc->variablesCsv = m_before; m_doc->notifyStructureChanged(); }
void SetVariablesCsvCommand::redo() { m_doc->variablesCsv = m_after; m_doc->notifyStructureChanged(); }

SetExportAssetsCommand::SetExportAssetsCommand(Document *doc, const QList<ExportAsset> &before, const QList<ExportAsset> &after, const QString &text)
    : QUndoCommand(text), m_doc(doc), m_before(before), m_after(after) {}
void SetExportAssetsCommand::undo() { m_doc->exportAssets = m_before; m_doc->notifyStructureChanged(); }
void SetExportAssetsCommand::redo() { m_doc->exportAssets = m_after; m_doc->notifyStructureChanged(); }
