#include "documentsnapshot.h"
#include "textlayout.h"
#include <QElapsedTimer>

DocumentSnapshot::DocumentSnapshot(const Document &s, const Edit &edit, CopiedNode copiedNode, SkipNode skipNode)
    : m_document(std::make_unique<Document>()), m_edit(edit), m_copiedNode(std::move(copiedNode)), m_skipNode(std::move(skipNode)),
      m_symbols(s.symbols), m_patterns(s.patterns), m_clips(s.clips) {
    auto &d = *m_document;
#define COPY(field) d.field = s.field
    COPY(artboards); COPY(units); COPY(guides); COPY(guidesLocked); COPY(guidesVisible);
    COPY(grids); COPY(activeGrid); COPY(savedSelections); COPY(textStyles); COPY(paragraphStyleResources); COPY(characterStyleResources); COPY(graphicStyles);
    COPY(brushPresets); COPY(swatches); COPY(slices); COPY(colorProfile); COPY(colorConfig);
    COPY(colorConfigHash); COPY(globalColors); COPY(rootAttrs); COPY(namespaces); COPY(defsXml);
    COPY(gradients); COPY(illustratorData); COPY(metadataXml); COPY(preservedTopLevel);
    COPY(filePath); COPY(assetBaseDir); COPY(diskFingerprint); COPY(activeLayerId); COPY(foreignIds);
    COPY(variablesCsv); COPY(exportAssets);
#undef COPY
    if (edit.symbol) m_symbols.insert(edit.definitionId, *edit.symbol);
    if (edit.pattern) m_patterns.insert(edit.definitionId, *edit.pattern);
    if (edit.clip) m_clips.insert(edit.definitionId, *edit.clip);
    m_symbol = m_symbols.cbegin(); m_pattern = m_patterns.cbegin(); m_clip = m_clips.cbegin();
    startTree(s.baseRoot(), d.baseRoot());
}
void DocumentSnapshot::copyNode(const Node *source, Node *target) {
    // Node already owns a NodeProps value. Copy it directly rather than
    // constructing and destroying an intermediate copy for every node.
    target->setProps(*source);
    target->detachedTextPath = source->detachedTextPath;
    if (source == m_edit.draftHead) {
        if (m_edit.draftEdits) {
            if (source->id != m_edit.draftStoryId || target->text.text != m_edit.draftBaseText
                || !target->text.applyTextEdits(*m_edit.draftEdits) || target->text.text != m_edit.draftText)
                m_error = QStringLiteral("The text draft no longer matches its source story.");
        } else target->text.replaceText(m_edit.draftText);
        if (m_error.isEmpty()) m_error = TextLayout::characterScaleProblem(target->text);
    }
    ++m_nodes;
    if (m_copiedNode) m_copiedNode(source, target);
}
void DocumentSnapshot::startTree(const Node *source, Node *target) {
    copyNode(source, target); target->owner = m_document.get();
    m_stack.push_back({source, target, 0});
}
bool DocumentSnapshot::nextDefinition() {
    auto begin = [this](const QString &id, const std::shared_ptr<Node> &source, auto definition, auto &map, bool edited) {
        if (!source) { map.insert(id, definition); return; }
        auto target = std::make_shared<Node>(NodeType::Group);
        definition.content = target; map.insert(id, definition);
        if (edited && m_edit.isolationLayer) {
            // Match snapshotSvg's holder: only edited children replace the
            // definition content; its original placement remains intact.
            target->owner = m_document.get();
            if (m_edit.symbol) target->name = m_edit.symbol->name();
            else target->transform = source->transform;
            m_stack.push_back({m_edit.isolationLayer, target.get(), 0});
        } else startTree(source.get(), target.get());
    };
    if (m_symbol != m_symbols.cend()) {
        const auto it = m_symbol++; auto def = it.value();
        begin(it.key(), def.content, def, m_document->symbols, bool(m_edit.symbol) && it.key() == m_edit.definitionId); return true;
    }
    if (m_pattern != m_patterns.cend()) {
        const auto it = m_pattern++; auto def = it.value();
        begin(it.key(), def.content, def, m_document->patterns, bool(m_edit.pattern) && it.key() == m_edit.definitionId); return true;
    }
    if (m_clip != m_clips.cend()) {
        const auto it = m_clip++; auto def = it.value();
        begin(it.key(), def.content, def, m_document->clips, bool(m_edit.clip) && it.key() == m_edit.definitionId); return true;
    }
    return false;
}
bool DocumentSnapshot::step(int nodes, int milliseconds) {
    if (!m_error.isEmpty()) return true;
    QElapsedTimer timer; timer.start();
    for (int i = 0; i < nodes && timer.elapsed() < milliseconds; ++i) {
        if (!m_error.isEmpty()) return true;
        if (m_stack.size() > 128) { m_error = QStringLiteral("The document exceeds the background snapshot nesting limit."); return true; }
        if (m_nodes + m_skippedNodes >= 300000) { m_error = QStringLiteral("The document exceeds the background snapshot node limit."); return true; }
        if (m_stack.empty()) { if (!nextDefinition()) return true; continue; }
        auto &frame = m_stack.back();
        if (frame.child == frame.source->children.size()) { m_stack.pop_back(); continue; }
        const Node *source = frame.source->children[frame.child++].get();
        if (m_skipNode && m_skipNode(source)) { ++m_skippedNodes; continue; }
        auto target = std::make_unique<Node>(); copyNode(source, target.get());
        Node *copied = frame.target->appendChild(std::move(target));
        m_stack.push_back({source, copied, 0});
        if (!m_error.isEmpty()) return true;
    }
    return false;
}
std::unique_ptr<Document> DocumentSnapshot::take() { return std::move(m_document); }
