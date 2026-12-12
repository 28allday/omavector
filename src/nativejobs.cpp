#include "backend.h"
#include "scripting.h"
#include "exporttask.h"
#include "nativeoperations.h"
#include "macrorecorder.h"
#include "windowmanager.h"
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QPointer>
#include <QSet>
#include <QTemporaryDir>
#include <QTimer>

struct NativeJob : QObject {
    explicit NativeJob(QObject *parent) : QObject(parent) {}
    ~NativeJob() override { delete task; }
    ExportTask *task = nullptr;
    QTemporaryDir folder;
    QPointer<Document> document;
    QString operation;
    QStringList selection;
    QVariantMap options;
    bool preview = false, invalidated = false;
};
bool Backend::nativeRunning() const { return opening() || m_fileAction || (m_nativeJob && !m_nativeJob->preview); }
bool Backend::tracePreviewBusy() const { return m_nativeJob && m_nativeJob->preview && m_nativeJob->operation == QLatin1String("trace"); }
void Backend::clearTracePreview() {
    if (tracePreviewBusy()) stopNativeJob();
    if (m_tracePreview.isEmpty()) { emit tracePreviewChanged(); return; }
    m_tracePreview.clear(); emit tracePreviewChanged(); emit sceneChanged();
}
void Backend::setTracePreviewVisible(bool on) { if (on == m_tracePreviewVisible) return; m_tracePreviewVisible = on; emit tracePreviewChanged(); emit sceneChanged(); }
void Backend::stopNativeJob() { auto *job = m_nativeJob; m_nativeJob = nullptr; delete job; }
void Backend::stopNativePreview() { if (m_nativeJob && m_nativeJob->preview) stopNativeJob(); }
void Backend::cancelNativeJob() {
    if (m_fileAction) { cancelFileAction(); return; }
    if (opening()) { cancelImport(); return; }
    if (!m_nativeJob) return;
    m_nativeProgress = {{"phase", "cancelling"}, {"message", tr("Cancelling operation…")}};
    m_nativeJob->task->cancel(); emit nativeChanged();
}
bool Backend::startNativeJob(const QString &operation, const QVariantMap &options, bool preview) {
    stopNativePreview();
    const bool scriptWorker = Scripting::workerStartAllowed(this);
    if (saving() || nativeRunning() || packageRunning() || (scriptRunning() && !scriptWorker) || exportRunning() || (m_windowManager && m_windowManager->busy(scriptWorker ? this : nullptr))) return false;
    if (operation != "trace" && operation != "pathfinder" && operation != "simplify") { setStatus(tr("Unknown native operation.")); return false; }
    if ((preview && operation != "pathfinder" && operation != "trace") || m_doc->isolating() || editing() || !selectedPart().isEmpty() || editRangeLength() > 0) {
        if (!preview) setStatus(tr("Finish the current edit or leave isolation before starting this operation."));
        return false;
    }
    if (m_selection.isEmpty() || (operation == "trace" && !selectionIsImage())) { if (!preview) setStatus(tr("Select suitable artwork first.")); return false; }
    if (!m_pfPreview.isEmpty()) { m_pfPreview.clear(); emit sceneChanged(); }
    // The last trace preview stays up while the next one computes; anything else clears it.
    if (!m_tracePreview.isEmpty() && !(preview && operation == "trace")) { m_tracePreview.clear(); emit tracePreviewChanged(); emit sceneChanged(); }
    auto *job = new NativeJob(this);
    if (!job->folder.isValid()) { delete job; setStatus(tr("Cannot create temporary operation storage.")); return false; }
    job->operation = operation; job->options = options; job->document = m_doc; job->selection = m_selection; job->preview = preview;
    job->task = new ExportTask(job); m_nativeJob = job;
    auto invalidate = [this, job] {
        if (m_nativeJob != job) return;
        job->invalidated = true; job->task->cancel();
    };
    connect(m_doc, &Document::changed, job, invalidate);
    connect(m_doc, &Document::filePathChanged, job, invalidate);
    connect(m_doc, &Document::isolationChanged, job, invalidate);
    connect(this, &Backend::activeDocumentChanged, job, invalidate);
    connect(this, &Backend::selectionChanged, job, [this, job, invalidate] { if (m_selection != job->selection || editing() || !selectedPart().isEmpty()) invalidate(); });
    connect(job->task, &ExportTask::progress, job, [this, job](const QVariantMap &state) {
        if (m_nativeJob != job) return;
        m_nativeProgress = state; if (!job->preview) emit nativeChanged();
    });
    connect(job->task, &ExportTask::finished, job, [this, job](const QStringList &files, const QStringList &, const QString &failure, bool cancelled) {
        if (m_nativeJob != job) return;
        m_nativeJob = nullptr; job->deleteLater();
        QString error = failure; bool applied = false; QVariantMap result;
        if (job->invalidated || job->document != m_doc || editing() || !selectedPart().isEmpty()) error = tr("Artwork changed while the operation was running; its result was discarded.");
        if (!cancelled && error.isEmpty()) {
            QFile file(files.value(0));
            if (!file.open(QIODevice::ReadOnly) || file.size() > 64LL * 1024 * 1024) error = tr("Cannot read the operation result.");
            else { QJsonParseError why; const auto json = QJsonDocument::fromJson(file.readAll(), &why); if (why.error != QJsonParseError::NoError || !json.isObject()) error = tr("Invalid operation result."); else result = json.toVariant().toMap(); }
        }
        if (!cancelled && error.isEmpty() && result.value("changed").toBool()) {
            int budget = 1000000;
            struct PathEdit { QString id; NodeProps before, after; }; QList<PathEdit> edits;
            std::unique_ptr<Node> node; QString parent; int index = -1; const auto removed = result.value("removed").toStringList();
            if (job->operation == "simplify") {
                QSet<QString> seen;
                for (const auto &item : result.value("paths").toList()) {
                    const auto map = item.toMap(); const QString id = map.value("id").toString(); Node *source = m_doc->find(id); PathData path;
                    if (!source || source->type != NodeType::Path || seen.contains(id) || !NativeOperations::decodePath(map.value("path").toList(), &path, &budget)) { error = tr("Invalid simplification result."); break; }
                    seen.insert(id); auto before = source->props(), after = before; after.path = path; if (before != after) edits << PathEdit{id, before, after};
                }
            } else {
                parent = result.value("parent").toString(); index = result.value("index", -1).toInt();
                node = NativeOperations::decodeNode(result.value("node").toMap(), m_doc, &error, &budget);
                if (!m_doc->find(parent) || index < 0) error = tr("The result's destination is no longer available.");
                QSet<QString> seen;
                if (node) { std::vector<Node *> all{node.get()}; node->collect(all); for (const auto *n : all) { if (seen.contains(n->id)) error = tr("Duplicate result object identifiers."); seen.insert(n->id); } }
                seen.clear(); for (const auto &id : removed) { if (!m_doc->find(id) || !m_doc->find(id)->parent || seen.contains(id)) error = tr("The source artwork is no longer available."); seen.insert(id); }
                if (auto *destination = m_doc->find(parent)) {
                    int remaining = destination->childCount();
                    for (auto *ancestor = destination; ancestor; ancestor = ancestor->parent)
                        if (seen.contains(ancestor->id)) error = tr("The result would remove its own destination.");
                    for (const auto &id : removed) {
                        const auto *source = m_doc->find(id);
                        if (source && source->parent == destination) --remaining;
                        for (auto *ancestor = source ? source->parent : nullptr; ancestor; ancestor = ancestor->parent)
                            if (seen.contains(ancestor->id)) error = tr("The result contains overlapping removals.");
                    }
                    if (index > remaining) error = tr("Invalid result position.");
                }
            }
            if (error.isEmpty() && job->preview && job->operation == "trace") {
                QList<TracePreviewShape> shapes;
                if (node) {
                    const auto transform = m_doc->find(parent)->worldTransform(); std::vector<Node *> all{node.get()}; node->collect(all);
                    for (const auto *n : all) if (n->type == NodeType::Path) shapes << TracePreviewShape{transform.map(n->worldPath()), n->style.fill.color};
                }
                m_tracePreview = shapes; emit tracePreviewChanged(); emit sceneChanged();
            } else if (error.isEmpty() && job->preview) {
                QList<QPainterPath> paths;
                if (node) {
                    const auto transform = m_doc->find(parent)->worldTransform(); std::vector<Node *> all{node.get()}; node->collect(all);
                    for (const auto *n : all) if (n->type == NodeType::Path) paths << transform.map(n->worldPath());
                }
                m_pfPreview = paths; emit sceneChanged();
            } else if (error.isEmpty() && (node || !edits.isEmpty())) {
                const QString command = job->operation == "simplify" ? QStringLiteral("simplifyPath") : job->operation == "pathfinder" ? QStringLiteral("pathfinder") : QStringLiteral("vectorizeImage");
                const QVariantList args = job->operation == "simplify" ? QVariantList{job->options.value("tolerance", 2)} : job->operation == "pathfinder" ? QVariantList{job->options.value("op")} : QVariantList{job->options};
                CommandScope recording(this, command, args); auto *stack = m_doc->undoStack(); const QString label = result.value("label").toString();
                stack->beginMacro(label);
                for (const auto &edit : edits) stack->push(new SetPropsCommand(m_doc, edit.id, edit.before, edit.after, label));
                for (const auto &id : removed) stack->push(new RemoveNodeCommand(m_doc, id, label));
                if (node) { m_doc->reserveIds(node.get()); stack->push(new InsertNodeCommand(m_doc, parent, index, std::move(node), label)); }
                stack->endMacro(); setSelection(result.value("selection").toStringList()); applied = true;
            }
        }
        if (job->preview) {
            if (!error.isEmpty() || cancelled || !result.value("changed").toBool()) { m_pfPreview.clear(); if (job->operation == "trace") m_tracePreview.clear(); emit sceneChanged(); }
            if (job->operation == "trace") emit tracePreviewChanged();
            return;
        }
        const QString message = !error.isEmpty() ? error : cancelled ? tr("Operation cancelled. Artwork is unchanged.") : result.value("message", tr("Operation finished.")).toString();
        m_nativeProgress = {{"phase", !error.isEmpty() ? "failed" : cancelled ? "cancelled" : "complete"}, {"message", message}};
        setStatus(message); emit nativeChanged(); emit nativeFinished(applied, error, cancelled);
    });
    job->task->startSnapshot(snapshotJob(m_doc, job->task), {{"job", QVariantMap{{"folder", job->folder.path()}}}, {"native", QVariantMap{{"operation", operation}, {"options", options}}}, {"filePath", m_doc->filePath}, {"baseDir", m_doc->resourceBaseDir()}, {"selection", m_selection}});
    if (!preview) emit nativeChanged();
    else if (operation == "trace") emit tracePreviewChanged();
    return true;
}
