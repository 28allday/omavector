#include "backend.h"
#include "snapshotjob.h"

SnapshotJob *Backend::snapshotJob(Document *doc, QObject *parent) {
    DocumentSnapshot::Edit edit;
    bool changedDraft = false;
    if (doc == m_doc) {
        const auto draft = activeSession().uiState.value("textDraft").toMap();
        if (auto *node = doc->find(draft.value("id").toString()); node && node->type == NodeType::Text) {
            edit.draftHead = textHead(node); edit.draftText = draft.value("text").toString();
            if (draft.contains("edits")) {
                edit.draftEdits = draft.value("edits").toList(); edit.draftBaseText = draft.value("baseText").toString();
                edit.draftStoryId = draft.value("storyId").toString();
            }
            changedDraft = edit.draftHead->text.text != edit.draftText;
            if (edit.draftEdits) { TextData text = edit.draftHead->text; changedDraft = text.applyTextEdits(*edit.draftEdits) && text != edit.draftHead->text; }
        }
        if (doc->isolating() && (doc->undoStack()->index() != 0 || changedDraft)) {
            edit.isolationLayer = doc->root()->child(0);
            if (!m_editSymbol.isEmpty() && m_editSymbolsBefore.contains(m_editSymbol)) { edit.definitionId = m_editSymbol; edit.symbol = m_editSymbolsBefore.value(m_editSymbol); }
            else if (!m_editPattern.isEmpty() && m_editPatternsBefore.contains(m_editPattern)) { edit.definitionId = m_editPattern; edit.pattern = m_editPatternsBefore.value(m_editPattern); }
            else if (!m_editClip.isEmpty() && m_editClipsBefore.contains(m_editClipRef)) { edit.definitionId = m_editClipRef; edit.clip = m_editClipsBefore.value(m_editClipRef); }
        }
    }
    std::shared_ptr<DocumentSession> session;
    for (const auto &candidate : m_documents) if (candidate->doc == doc) { session = candidate; break; }
    const auto revision = session ? session->snapshotRevision : 0;
    const auto serial = m_sceneChangeSerial;
    const bool active = doc == m_doc;
    QPointer<Backend> owner(this);
    return new SnapshotJob(*doc, edit, [owner, session, revision, serial, active, doc] {
        return owner && session && session->doc == doc && session->snapshotRevision == revision
            && (!active || (owner->m_doc == doc && owner->m_sceneChangeSerial == serial));
    }, parent);
}
