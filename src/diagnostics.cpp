#include "backend.h"

bool Backend::selectDiagnosticObject(const QString &documentId, const QString &id) {
    if (documentId != activeDocumentId() || id.isEmpty()) return false;
    // Definition-only objects and stale report IDs cannot be selected in the
    // current canvas. Never enter isolation or unlock artwork implicitly.
    Node *node = m_doc->root()->find(id);
    if (!node || node == m_doc->root() || !node->effectivelyVisible()) {
        setStatus(tr("This object is no longer visible in the current canvas.")); return false;
    }
    setSelection({id}); return true;
}
QVariantMap Backend::importIssueTarget(int index) {
    const auto &report = m_doc->importReport;
    if (index < 0 || index >= report.issues.size()) return {};
    const auto &issue = report.issues[index];
    const Node *scope = report.placementId.isEmpty() ? m_doc->root() : m_doc->root()->find(report.placementId);
    if (!scope) { setStatus(tr("The imported artwork has been removed.")); return {}; }
    if (issue.code == "dxf.pattern-hatch") {
        QStringList ids; std::vector<const Node *> todo{scope}; int visited = 0;
        while (!todo.empty() && ++visited <= 200000) {
            const auto *node = todo.back(); todo.pop_back();
            if (node->extraAttrs.value("omavector:dxf-hatch") == issue.location && node->effectivelyVisible() && !node->id.isEmpty()) ids << node->id;
            for (const auto &child : node->children) todo.push_back(child.get());
        }
        if (!ids.isEmpty()) { setSelection(ids); setStatus(tr("Selected the hatch shapes described by this import warning.")); return {{"kind", "objects"}}; }
    }
    if (!report.placementId.isEmpty()) {
        if (selectDiagnosticObject(activeDocumentId(), report.placementId)) {
            setStatus(tr("Showing the imported group. The source did not identify an exact surviving object."));
            return {{"kind", "objects"}};
        }
        return {};
    }
    int sourceIndex = issue.page > 0 ? issue.page - 1 : -1;
    if (report.artboardIds.size() == 1) sourceIndex = 0;
    if (sourceIndex >= 0 && sourceIndex < report.artboardIds.size()) {
        const auto id = report.artboardIds[sourceIndex];
        for (int i = 0; i < m_doc->artboards.size(); ++i) if (m_doc->artboards[i].id == id) {
            setStatus(tr("Showing the affected page. The source did not identify an exact surviving object."));
            return {{"kind", "page"}, {"index", i}};
        }
    }
    setStatus(tr("This finding has no exact object or surviving page to show. Its source location is in the report."));
    return {};
}
