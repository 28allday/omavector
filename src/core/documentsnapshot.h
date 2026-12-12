#pragma once
#include "document.h"
#include <memory>
#include <vector>
#include <functional>

// Copies only value data, in bounded GUI-thread slices. The caller must stop
// before another step if its document revision changes. No live tree pointers
// escape to the serialization thread.
class DocumentSnapshot {
public:
    struct Edit {
        const Node *draftHead = nullptr;
        QString draftText, definitionId;
        QString draftBaseText, draftStoryId;
        std::optional<QVariantList> draftEdits;
        const Node *isolationLayer = nullptr;
        std::optional<SymbolDef> symbol;
        std::optional<PatternDef> pattern;
        std::optional<ClipDef> clip;
    };
    using CopiedNode = std::function<void(const Node *, Node *)>;
    // Canvas-only omission of proven stationary offscreen subtrees. Ordinary
    // save/export snapshots leave this empty and always copy the complete tree.
    using SkipNode = std::function<bool(const Node *)>;
    DocumentSnapshot(const Document &source, const Edit &edit, CopiedNode copiedNode = {}, SkipNode skipNode = {});
    qsizetype copiedNodes() const { return m_nodes; }
    qsizetype skippedNodes() const { return m_skippedNodes; }
    bool step(int nodes = 128, int milliseconds = 2);
    QString error() const { return m_error; }
    std::unique_ptr<Document> take();
private:
    struct Frame { const Node *source; Node *target; size_t child = 0; };
    std::unique_ptr<Document> m_document;
    Edit m_edit;
    CopiedNode m_copiedNode;
    SkipNode m_skipNode;
    std::vector<Frame> m_stack;
    QMap<QString, SymbolDef> m_symbols;
    QMap<QString, PatternDef> m_patterns;
    QMap<QString, ClipDef> m_clips;
    QMap<QString, SymbolDef>::const_iterator m_symbol;
    QMap<QString, PatternDef>::const_iterator m_pattern;
    QMap<QString, ClipDef>::const_iterator m_clip;
    qsizetype m_nodes = 0, m_skippedNodes = 0;
    QString m_error;
    void copyNode(const Node *source, Node *target);
    void startTree(const Node *source, Node *target);
    bool nextDefinition();
};
