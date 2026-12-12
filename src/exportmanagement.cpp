#include "backend.h"
#include "scripting.h"
#include "exporttask.h"
#include "windowmanager.h"
#include <QDir>
#include <QFileInfo>
#include <QTimer>

QVariantMap Backend::exportProgress() const {
    if (m_windowManager) if (auto *runner = m_windowManager->queueRunner(); runner && runner != this) return runner->m_exportProgress;
    return m_exportProgress;
}
bool Backend::startExportJob(const QVariantMap &requested) {
    const bool scriptWorker = Scripting::workerStartAllowed(this);
    if (saving() || nativeRunning() || packageRunning() || (scriptRunning() && !scriptWorker) || exportRunning() || (m_windowManager && m_windowManager->busy(scriptWorker ? this : nullptr))) return false;
    auto job = defaultExportJob(); for (auto it = requested.cbegin(); it != requested.cend(); ++it) job[it.key()] = it.value();
    if (job.value("folder").toString().isEmpty()) job["folder"] = exportFolder();
    ++m_queueGeneration; m_queueRunning = true; m_queueCancel = false; m_runningQueueIndex = -1;
    return launchExport(job, m_doc, m_selection, -1);
}
bool Backend::launchExport(const QVariantMap &requested, Document *source, const QStringList &selection, int queueIndex) {
    Backend *owner = this;
    if (m_windowManager) for (auto *peer : m_windowManager->backends()) for (const auto &session : peer->m_documents) if (session->doc == source) owner = peer;
    auto job = requested;
    if (job.value("folder").toString().isEmpty()) job["folder"] = source->filePath.isEmpty() ? exportFolder() : QFileInfo(source->filePath).absolutePath();
    const QString resumeStage = job.take("resumeStage").toString();   // a paused job's stage, when it is still there
    auto *task = new ExportTask(this); m_exportTask = task; m_runningQueueIndex = queueIndex;
    const quint64 generation = m_queueGeneration;
    connect(task, &ExportTask::progress, this, [this, task, generation, queueIndex](const QVariantMap &state) {
        if (task != m_exportTask || generation != m_queueGeneration) return;
        m_exportProgress = state;
        if (queueIndex >= 0 && queueIndex < m_queue.size()) { auto job = m_queue[queueIndex].toMap(); job["message"] = state.value("message"); m_queue[queueIndex] = job; }
        emit exportQueueChanged();
    });
    const QString sourcePath = source->filePath;
    connect(task, &ExportTask::finished, this, [this, task, generation, queueIndex, sourcePath](const QStringList &files, const QStringList &warnings, const QString &failure, bool cancelled) {
        task->deleteLater();
        if (task != m_exportTask || generation != m_queueGeneration) return;
        m_exportTask = nullptr; m_runningQueueIndex = -1;
        // The copy that would have landed on the document's own file was given another name.
        const QFileInfo own(sourcePath), first(files.value(0));
        const bool spared = files.size() == 1 && !sourcePath.isEmpty() && first.absolutePath() == own.absolutePath()
            && first.fileName() == own.completeBaseName() + QStringLiteral("-export.") + own.suffix();
        const QString message = cancelled ? tr("Export cancelled.") : !failure.isEmpty() ? failure : spared ? tr("Exported %1 — named so as not to replace the open document").arg(first.fileName())
            : files.size() == 1 ? tr("Exported %1").arg(QFileInfo(files.first()).fileName()) : tr("Exported %n files.", "", files.size());
        m_exportProgress = {{"phase", cancelled ? "cancelled" : files.isEmpty() ? "failed" : "complete"}, {"message", message}, {"completed", files.size()}, {"total", files.size()}};
        if (queueIndex >= 0 && queueIndex < m_queue.size()) {
            auto job = m_queue[queueIndex].toMap();
            job["status"] = cancelled ? "cancelled" : files.isEmpty() ? "failed" : warnings.isEmpty() ? "complete" : "warning";
            job["message"] = files.isEmpty() || warnings.isEmpty() ? message : warnings.join(' ');
            job["output"] = files.value(0); job.remove("resumeStage"); job.remove("resume"); m_queue[queueIndex] = job; saveExportQueue();
        } else m_queueRunning = false;
        setStatus(message); emit exportQueueChanged(); emit exportFinished(files, failure, cancelled);
        if (queueIndex < 0 && !failure.isEmpty() && !cancelled) emit error(failure);
        if (queueIndex >= 0 && generation == m_queueGeneration && m_queueRunning) runNextExportJob();
    });
    QVariantMap request{{"job", job}, {"filePath", source->filePath}, {"baseDir", source->resourceBaseDir()}, {"selection", selection}};
    if (isOwnExportStage(resumeStage, job.value("folder").toString())) request["resumeStage"] = resumeStage;
    task->startSnapshot(owner->snapshotJob(source, task), request);
    emit exportQueueChanged(); return true;
}
void Backend::stopExport() {
    if (!m_exportTask) return;
    auto *task = m_exportTask; m_exportTask = nullptr;
    task->disconnect(this); delete task;
}
void Backend::runExportQueue() {
    if (nativeRunning() || packageRunning() || scriptRunning() || exportRunning() || (m_windowManager && m_windowManager->busy())) return;
    ++m_queueGeneration; m_queueRunning = true; m_queueCancel = false;
    emit exportQueueChanged(); runNextExportJob();
}
void Backend::pauseExportQueue() {
    if (m_windowManager) if (auto *runner = m_windowManager->queueRunner(); runner && runner != this) { runner->pauseExportQueue(); return; }
    if (!m_queueRunning) return;
    // The interrupted job keeps its staged files: a restart renders only the rest.
    QString stage;
    if (m_exportTask && m_runningQueueIndex >= 0) { m_exportTask->keepStage(); stage = m_exportTask->stagePath(); }
    const int interrupted = m_runningQueueIndex;
    ++m_queueGeneration; m_queueCancel = true; m_queueRunning = false; stopExport(); m_runningQueueIndex = -1;
    for (int i = 0; i < m_queue.size(); ++i) { auto job = m_queue[i].toMap(); if (job.value("status") == "rendering") { job["status"] = "queued"; job["message"] = i == interrupted && !stage.isEmpty() ? tr("Paused; will pick up where it stopped.") : QString(); if (i == interrupted && !stage.isEmpty()) job["resumeStage"] = stage; m_queue[i] = job; } }
    m_exportProgress = {{"phase", "paused"}, {"message", tr("Export paused.")}};
    saveExportQueue(); emit exportQueueChanged();
}
void Backend::cancelExportQueue() {
    if (m_windowManager) if (auto *runner = m_windowManager->queueRunner(); runner && runner != this) { runner->cancelExportQueue(); return; }
    if (!m_queueRunning) return;
    m_queueCancel = true;
    // Export leaves the saved queue alone. Cancelling Export All also
    // cancels its remaining jobs.
    if (m_runningQueueIndex >= 0 || !m_exportTask) for (QVariant &value : m_queue) { auto job = value.toMap(); if (job.value("status") == "queued") { job["status"] = "cancelled"; if (job.contains("resumeStage")) { const QString stage = job.take("resumeStage").toString(); if (isOwnExportStage(stage, job.value("folder").toString())) QDir(stage).removeRecursively(); job.remove("resume"); } value = job; } }
    m_exportProgress = {{"phase", "cancelling"}, {"message", tr("Cancelling export…")}};
    if (m_exportTask) m_exportTask->cancel();
    saveExportQueue(); emit exportQueueChanged();
}
void Backend::runNextExportJob() {
    int next = -1;
    for (int i = 0; i < m_queue.size(); ++i) if (m_queue[i].toMap().value("status") == "queued") { next = i; break; }
    if (next < 0 || m_queueCancel) {
        m_queueRunning = false;
        if (m_queueCancel) { m_exportProgress = {{"phase", "cancelled"}, {"message", tr("Export cancelled.")}}; setStatus(tr("Export cancelled.")); }
        emit exportQueueChanged(); return;
    }
    auto job = m_queue[next].toMap(); job["status"] = "rendering"; job["message"] = tr("Preparing export…"); m_queue[next] = job; m_runningQueueIndex = next;
    emit exportQueueChanged(); const quint64 generation = m_queueGeneration;
    QTimer::singleShot(0, this, [this, next, generation] {
        if (generation != m_queueGeneration || !m_queueRunning || next >= m_queue.size()) return;
        auto job = m_queue[next].toMap();
        if (m_queueCancel) { job["status"] = "cancelled"; job["message"] = tr("Export cancelled."); m_queue[next] = job; saveExportQueue(); runNextExportJob(); return; }
        const auto sourceId = job.value("documentId").toString();
        Document *source = m_windowManager ? m_windowManager->findDocument(sourceId) : nullptr;
        if (!m_windowManager) for (const auto &session : m_documents) if (session->id == sourceId) source = session->doc;
        if (source) launchExport(job, source, job.value("selectionIds").toStringList(), next);
        else {
            job["status"] = "failed"; job["message"] = tr("The source document is no longer open. Add this export again from its document."); m_queue[next] = job;
            saveExportQueue(); emit exportQueueChanged(); runNextExportJob();
        }
    });
}
