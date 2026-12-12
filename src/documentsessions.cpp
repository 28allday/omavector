#include "backend.h"
#include "windowmanager.h"
#include "objectmodel.h"
#include "macrorecorder.h"
#include "scripting.h"
#include "core/renderer.h"
#include "core/brushes.h"
#include <QUuid>
#include <QFile>
#include <algorithm>

Backend::DocumentSession &Backend::activeSession() const {
    for (const auto &s : m_documents) if (s->doc == m_doc) return *s;
    Q_UNREACHABLE();
}
QString Backend::activeDocumentId() const { return activeSession().id; }
QString Backend::title() const {
    return (m_doc->filePath.isEmpty() ? activeSession().name : m_doc->title()) + (dirty() ? QStringLiteral("*") : QString());
}
QVariantList Backend::documents() const {
    QVariantList out;
    for (const auto &s : m_documents) out << QVariantMap{{"id", s->id}, {"title", s->doc->filePath.isEmpty() ? s->name : s->doc->title()},
        {"path", s->doc->filePath}, {"dirty", s->doc->isDirty()}, {"active", s->doc == m_doc},
        {"external", !s->diskState.isEmpty() && s->diskState.value("status") != QLatin1String("unchanged")}};
    return out;
}
std::shared_ptr<Backend::DocumentSession> Backend::makeSession(Document *doc) {
    auto s = std::make_shared<DocumentSession>(); s->doc = doc; s->tool = m_tool;
    s->id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    s->name = tr("Untitled %1").arg(++m_untitledNumber);
    s->drawingStyle.fill = Paint::solid(Qt::white);
    s->drawingStyle.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13)); s->drawingStyle.stroke.width = 1;
    return s;
}
bool Backend::documentOperationAllowed(const QString &operation) {
    for (auto *peer : documentPeers()) if (peer->m_checkpointTimer) {
        emit error(tr("Wait for the session copy to finish.")); return false;
    }
    if (saving()) { emit error(tr("Wait for the document to finish saving.")); return false; }
    if (nativeRunning()) { emit error(tr("Finish or cancel the artwork operation before changing documents.")); return false; }
    if (packageRunning()) { emit error(tr("Wait for the package to finish or cancel it before changing documents.")); return false; }
    if (Scripting::rejectOperation(this, operation)) return false;
    if (m_queueRunning || (m_windowManager && m_windowManager->busy())) { emit error(tr("Wait for the export queue to finish before changing documents.")); return false; }
    return true;
}
void Backend::storeDocumentState() {
    auto &s = activeSession(); s.selection = m_selection; s.drawingStyle = m_default;
    s.brush = m_currentBrush; s.recoveryId = m_recoveryId; s.status = m_status;
    s.tool = m_tool; s.proof = m_proofMode; s.gamut = m_gamutWarning; s.outline = m_outline;
    s.stop = m_selectedStop; s.corner = m_selectedCorner; s.paragraph = m_tabParagraph;
    s.partInstance = m_partInstance; s.partId = m_partId;
}
void Backend::restoreDocumentState() {
    const auto &s = activeSession(); m_selection = s.selection; m_default = s.drawingStyle;
    m_currentBrush = s.brush; m_recoveryId = s.recoveryId; m_status = s.status;
    if (m_statusTimer) {
        if (!m_status.isEmpty() && !m_statusHeld && m_statusTimeoutMs > 0) m_statusTimer->start(m_statusTimeoutMs);
        else m_statusTimer->stop();
    }
    m_tool = s.tool; m_proofMode = s.proof; m_gamutWarning = s.gamut; m_outline = s.outline;
    m_selectedStop = s.stop; m_selectedCorner = s.corner; m_tabParagraph = s.paragraph;
    m_partInstance = s.partInstance; m_partId = s.partId;
    m_editRangeStart = m_editRangeLength = 0; m_editSnapshot.clear(); m_editing = false;
    stopTextDraft();
    m_paragraphEditContext = false; m_insertionProps.reset();
    m_pfPreview.clear(); m_measure.clear(); clearTransformPivot(); pruneSelection();
    SceneRenderer::clearTileCache(); Brushes::clearCache();
    emit unitsChanged();
    emit activeDocumentChanged(); // views restore before selection/model notifications
    resetDocumentToolState();
    emit documentChanged(); emit structureChanged(); emit historyChanged();
    emit selectionChanged(); emit appearanceChanged(); emit toolChanged(); emit prefsChanged();
    emit viewChanged(); emit guidesChanged(); emit editRangeChanged(); emit statusChanged(); emit measureChanged(); emit sceneChanged();
    emit externalFilesChanged();
    if (m_tool == QLatin1String("shapebuilder") || m_tool == QLatin1String("livepaint")) beginShapeBuilder();
}
// Tool state that names objects of one document (a slice, Live Paint faces,
// a Draw Inside target, Global Edit matches) means nothing in another.
void Backend::resetDocumentToolState() {
    const bool slice = m_selectedSliceIndex != -1;
    const bool paint = !m_lpSelectGroup.isEmpty() || !m_lpSelectedFaces.isEmpty() || !m_lpSelectedEdges.isEmpty();
    const bool draw = m_drawMode != QLatin1String("normal") || !m_drawInsideTargetId.isEmpty();
    const bool global = !m_globalEditSourceId.isEmpty() || !m_globalEditMatches.isEmpty();
    if (!slice && !paint && !draw && !global) return;
    m_selectedSliceIndex = -1;
    m_lpSelectGroup.clear(); m_lpSelectedFaces.clear(); m_lpSelectedEdges.clear();
    m_drawMode = QStringLiteral("normal"); m_drawInsideTargetId.clear();
    m_globalEditSourceId.clear(); m_globalEditMatches.clear();
    if (slice) emit structureChanged();
    if (paint || global) emit selectionChanged();
    if (draw) emit viewChanged();
    emit sceneChanged();
}
bool Backend::activateDocument(const QString &id) {
    auto it = std::find_if(m_documents.begin(), m_documents.end(), [&](const auto &s) { return s->id == id; });
    if (it == m_documents.end()) return false;
    if ((*it)->doc == m_doc) return true;
    if (!documentOperationAllowed(tr("Switch document"))) return false;
    if (m_macroRecorder) m_macroRecorder->unsupported(tr("Switch Document"));
    emit documentAboutToChange(); cancelEdit(); exitSymbolEdit(true); endShapeBuilder();
    storeDocumentState(); m_doc = (*it)->doc; restoreDocumentState();
    return true;
}
void Backend::adoptDocument(Document *doc, bool background) {
    doc->setParent(this);
    const QString placeholder = !activeSession().initialSvg.isEmpty() && !dirty() && m_doc->toSvg() == activeSession().initialSvg ? activeDocumentId() : QString();
    auto s = makeSession(doc); m_documents << s; hookDocument(doc);
    // The placeholder may only go once the new document really is the
    // active one; if activation was refused, m_doc is still the placeholder
    // and both stay open.
    const bool active = activateDocument(s->id) && m_doc == doc;
    if (!placeholder.isEmpty() && active) {
        if (background) {
            // A verified pristine placeholder owns no artwork to checkpoint.
            // Publishing the new document waits for its background snapshot.
            invalidateBackgroundSave();
            for (int i = 0; i < m_documents.size(); ++i) if (m_documents[i]->id == placeholder) {
                auto *blank = m_documents[i]->doc; m_documents.removeAt(i);
                emit documentClosed(placeholder); delete blank; break;
            }
            requestBackgroundSave(false); requestSessionSave();
        } else closeDocument(placeholder);
    }
    emit documentsChanged();
    if (background || m_windowManager) scheduleExternalScan(true); else scanExternalFiles(true);
}
bool Backend::closeDocument(const QString &id, bool discard) {
    auto it = std::find_if(m_documents.begin(), m_documents.end(), [&](const auto &s) { return s->id == id; });
    if (it == m_documents.end() || !documentOperationAllowed(tr("Close document"))) return false;
    auto closing = *it;
    // Every refusal comes before anything is torn down: a refused close must
    // leave a live edit and an open definition session exactly as they were.
    if (closing->doc->isDirty() && !discard) { emit error(tr("Save or discard this document’s changes before closing it.")); return false; }
    if (!writeSession({id})) return false;
    if (closing->doc == m_doc) { emit documentAboutToChange(); cancelEdit(); exitSymbolEdit(!discard); }
    if (m_macroRecorder) m_macroRecorder->unsupported(tr("Close Document"));
    if (closing->doc == m_doc) {
        if (m_documents.size() == 1) { auto *blank = new Document(this); blank->initBlank(QSizeF(1920, 1080)); auto fresh = makeSession(blank); m_documents << fresh; hookDocument(blank); activateDocument(fresh->id); }
        else { const int index = int(it - m_documents.begin()); activateDocument(m_documents[index == m_documents.size() - 1 ? index - 1 : index + 1]->id); }
    }
    // All views/models now refer to a surviving document.
    if (!closing->recoveryId.isEmpty()) {
        QFile::remove(recoveryDir() + QLatin1Char('/') + closing->recoveryId + QStringLiteral(".svg"));
        QFile::remove(recoveryDir() + QLatin1Char('/') + closing->recoveryId + QStringLiteral(".json"));
    }
    m_documents.removeOne(closing); emit documentClosed(id); delete closing->doc;
    emit documentsChanged(); scanRecovery();
    if (m_windowManager) scheduleExternalScan(false); else scanExternalFiles(false);
    return true;
}
bool Backend::moveDocument(const QString &id, int index) {
    if (index < 0 || index >= m_documents.size()) return false;
    for (int i = 0; i < m_documents.size(); ++i) if (m_documents[i]->id == id) {
        if (i != index) { m_documents.move(i, index); emit documentsChanged(); } return true;
    }
    return false;
}
void Backend::discardAllDocumentRecovery() {
    invalidateBackgroundSave();
    storeDocumentState();
    for (const auto &s : m_documents) if (!s->recoveryId.isEmpty()) {
        QFile::remove(recoveryDir() + QLatin1Char('/') + s->recoveryId + QStringLiteral(".svg"));
        QFile::remove(recoveryDir() + QLatin1Char('/') + s->recoveryId + QStringLiteral(".json"));
        s->recoveryId.clear();
    }
    m_recoveryId.clear(); scanRecovery();
}
