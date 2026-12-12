// Undo steps. Every document mutation goes through one of these so undo,
// redo, dirty state and the history panel agree.
#pragma once
#include "document.h"
#include <QUndoCommand>
#include <memory>

class SetPropsCommand : public QUndoCommand {
public:
    SetPropsCommand(Document *doc, const QString &id, const NodeProps &before, const NodeProps &after, const QString &text, int mergeId = -1);
    void undo() override;
    void redo() override;
    int id() const override { return m_mergeId; }
    bool mergeWith(const QUndoCommand *other) override;
private:
    Document *m_doc; QString m_id; NodeProps m_before, m_after; int m_mergeId;
};

// One completed multi-object edit, with one full property notification.
// Resolve IDs afresh for undo/redo; no node pointer survives a command call.
class SetManyPropsCommand : public QUndoCommand {
public:
    struct Change { QString id; NodeProps before, after; };
    SetManyPropsCommand(Document *doc, QList<Change> changes, const QString &text);
    void undo() override { apply(false); }
    void redo() override { apply(true); }
private:
    void apply(bool after);
    Document *m_doc;
    QList<Change> m_changes;
};

// Verified transform-only gestures retain matrices rather than whole styles,
// path data and image payloads. Resolve IDs afresh on every undo/redo.
class SetTransformsCommand : public QUndoCommand {
public:
    struct Change { QString id; QTransform before, after; };
    // `nodes`, when given, are the changed nodes in change order. Only the
    // first redo, which the stack runs at once on push, uses them.
    SetTransformsCommand(Document *doc, QList<Change> changes, const QString &text, bool geometryOnly = false, std::optional<QPointF> translation = {},
                         std::vector<Node *> nodes = {});
    void undo() override { apply(false); }
    void redo() override { apply(true); }
private:
    void apply(bool after);
    Document *m_doc;
    QList<Change> m_changes;
    QStringList m_ids;
    bool m_geometryOnly = false;
    std::optional<QPointF> m_translation;
    std::vector<Node *> m_first;
};

class InsertNodeCommand : public QUndoCommand {
public:
    InsertNodeCommand(Document *doc, const QString &parentId, int index, std::unique_ptr<Node> node, const QString &text);
    void undo() override;
    void redo() override;
    QString nodeId() const { return m_nodeId; }
private:
    Document *m_doc; QString m_parentId; int m_index; std::unique_ptr<Node> m_node; QString m_nodeId;
};

class RemoveNodeCommand : public QUndoCommand {
public:
    RemoveNodeCommand(Document *doc, const QString &id, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QString m_id, m_parentId; int m_index = 0; std::unique_ptr<Node> m_node;
};

class MoveNodeCommand : public QUndoCommand {
public:
    MoveNodeCommand(Document *doc, const QString &id, const QString &toParentId, int toIndex, const QString &text);
    void undo() override;
    void redo() override;
private:
    void move(const QString &parentId, int index, bool finalIndex);
    Document *m_doc; QString m_id, m_fromParent, m_toParent; int m_fromIndex = 0, m_toIndex = 0;
};

// Replace a complete subtree without publishing an intermediate state in
// which its stable root ID is missing (selection and inspectors retain it).
class ReplaceNodeCommand : public QUndoCommand {
public:
    ReplaceNodeCommand(Document *doc, const QString &id, std::unique_ptr<Node> replacement, const QString &text);
    void undo() override;
    void redo() override;
private:
    void swap();
    Document *m_doc;
    QString m_id;
    std::unique_ptr<Node> m_other;
};

class SetGuidesCommand : public QUndoCommand {
public:
    SetGuidesCommand(Document *doc, const QList<Guide> &after, bool lockedAfter, bool visibleAfter, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QList<Guide> m_before, m_after; bool m_lockedBefore, m_lockedAfter, m_visibleBefore, m_visibleAfter;
};

// Clip and mask defs are held as one map, so an edit snapshots the whole
// map — the same shape as guides and artboards, and the reason a ClipDef is
// never mutated in place.
class SetClipsCommand : public QUndoCommand {
public:
    SetClipsCommand(Document *doc, const QMap<QString, ClipDef> &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    void apply(const QMap<QString, ClipDef> &);
    Document *m_doc; QMap<QString, ClipDef> m_before, m_after;
};

// Pattern defs are one map too, snapshotted whole like the clips.
class SetPatternsCommand : public QUndoCommand {
public:
    SetPatternsCommand(Document *doc, const QMap<QString, PatternDef> &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    void apply(const QMap<QString, PatternDef> &);
    Document *m_doc; QMap<QString, PatternDef> m_before, m_after;
};

// Symbol defs: one map, snapshotted whole. Every instance re-resolves on
// the next paint, which is how "edit the source, update every instance"
// works without touching the instances at all.
class SetSymbolsCommand : public QUndoCommand {
public:
    SetSymbolsCommand(Document *doc, const QMap<QString, SymbolDef> &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    void apply(const QMap<QString, SymbolDef> &);
    Document *m_doc; QMap<QString, SymbolDef> m_before, m_after;
};

class SetTextStylesCommand : public QUndoCommand {
public:
    SetTextStylesCommand(Document *doc, const QList<TextStyle> &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QList<TextStyle> m_before, m_after;
};

class SetParagraphStyleResourcesCommand : public QUndoCommand {
public:
    SetParagraphStyleResourcesCommand(Document *doc, const ParagraphStyles::Table &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    void apply(const ParagraphStyles::Table &);
    Document *m_doc; ParagraphStyles::Table m_before, m_after;
};
class SetNamedTextStyleResourcesCommand : public QUndoCommand {
public:
    SetNamedTextStyleResourcesCommand(Document *, const ParagraphStyles::Table &, const CharacterStyles::Table &, const QString &text);
    SetNamedTextStyleResourcesCommand(Document *, const ParagraphStyles::Table &, const CharacterStyles::Table &, const QString &definitions, const QString &text);
    void undo() override;
    void redo() override;
private:
    void apply(const ParagraphStyles::Table &, const CharacterStyles::Table &, const QString &);
    Document *m_doc;
    ParagraphStyles::Table m_beforeParagraphs, m_afterParagraphs;
    CharacterStyles::Table m_beforeCharacters, m_afterCharacters;
    QString m_beforeDefinitions, m_afterDefinitions;
};

class SetGraphicStylesCommand : public QUndoCommand {
public:
    SetGraphicStylesCommand(Document *doc, const QList<GraphicStyle> &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QList<GraphicStyle> m_before, m_after;
};

class SetBrushPresetsCommand : public QUndoCommand {
public:
    SetBrushPresetsCommand(Document *doc, const QList<BrushPreset> &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QList<BrushPreset> m_before, m_after;
};

class SetGlobalColorsCommand : public QUndoCommand {
public:
    SetGlobalColorsCommand(Document *doc, const QList<GlobalColor> &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QList<GlobalColor> m_before, m_after;
};

class SetGridsCommand : public QUndoCommand {
public:
    SetGridsCommand(Document *doc, const QList<Grid> &after, const QString &activeAfter, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QList<Grid> m_before, m_after; QString m_activeBefore, m_activeAfter;
};

class SetSlicesCommand : public QUndoCommand {
public:
    SetSlicesCommand(Document *doc, const QList<Slice> &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QList<Slice> m_before, m_after;
};

class SetColorProfileCommand : public QUndoCommand {
public:
    SetColorProfileCommand(Document *doc, const QString &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QString m_before, m_after;
};

class SetArtboardsCommand : public QUndoCommand {
public:
    SetArtboardsCommand(Document *doc, const QList<Artboard> &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QList<Artboard> m_before, m_after;
};

class SetUnitsCommand : public QUndoCommand {
public:
    SetUnitsCommand(Document *doc, const UnitSettings &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; UnitSettings m_before, m_after;
};

// The variables table and the Asset Export list are each one value,
// snapshotted whole. The caller passes both states, so an edit made in
// place can still be recorded.
class SetVariablesCsvCommand : public QUndoCommand {
public:
    SetVariablesCsvCommand(Document *doc, const QString &before, const QString &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QString m_before, m_after;
};

class SetExportAssetsCommand : public QUndoCommand {
public:
    SetExportAssetsCommand(Document *doc, const QList<ExportAsset> &before, const QList<ExportAsset> &after, const QString &text);
    void undo() override;
    void redo() override;
private:
    Document *m_doc; QList<ExportAsset> m_before, m_after;
};
