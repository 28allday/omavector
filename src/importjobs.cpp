#include "backend.h"
#include "importtask.h"
#include "windowmanager.h"
#include "macrorecorder.h"
#include <QFileInfo>
#include <QTimer>
#include <QQuickWindow>
#include <QPointer>

bool Backend::placeArtworkAsync(const QUrl &url, int page) {
    if (!url.isLocalFile() || page < 0 || !documentOperationAllowed(tr("Place artwork"))) return false;
    const QString path = url.toLocalFile();
    auto *task = new ImportTask(this); m_importTask = task; task->setPlacementPage(page);
    QPointer<Document> target(m_doc); const auto serial = m_sceneChangeSerial;
    m_nativeProgress = {{"phase", "preparing"}, {"message", page ? tr("Preparing artwork to place…") : tr("Checking artwork pages…")}};
    connect(task, &ImportTask::progress, this, [this](const QVariantMap &state) { m_nativeProgress = state; emit nativeChanged(); });
    connect(task, &ImportTask::finished, this, [this, task, target, serial, url, path, page](const QString &failure, bool cancelled) {
        auto incoming = task->takeDocument(); const int pages = task->pageCount();
        m_importTask = nullptr; task->deleteLater(); QString problem = failure; bool success = false;
        m_importAdopting = true;
        if (!cancelled && problem.isEmpty() && (target != m_doc || serial != m_sceneChangeSerial)) problem = tr("The destination artwork changed while placing. Try again.");
        if (!cancelled && problem.isEmpty() && page && incoming) {
            success = importDocument(*incoming, tr("Place Artwork"), QFileInfo(path).fileName());
            if (success) { auto report = incoming->importReport; report.placementId = m_selection.value(0); publishImportReport(std::move(report)); setStatus(tr("Placed %1 as editable artwork.").arg(QFileInfo(path).fileName())); }
        }
        m_importAdopting = false; emit openingChanged(); emit nativeChanged();
        if (!cancelled && problem.isEmpty() && !page) {
            if (pages > 1) emit artworkPageChoiceRequired(url, pages);
            else placeArtworkAsync(url, 1);
            return;
        }
        if (!cancelled && !problem.isEmpty()) emit error(problem);
        if (cancelled) setStatus(tr("Placement cancelled. The current document is unchanged."));
        emit importFinished(path, success, cancelled);
    });
    task->start(path); emit openingChanged(); emit nativeChanged(); return true;
}

bool Backend::openAsync(const QUrl &url) { return openPathsAsync({url.isLocalFile()?url.toLocalFile():url.toString()}); }
bool Backend::openPathsAsync(const QStringList &paths) {
    if(paths.isEmpty())return true;
    if(paths.size()>256 || !documentOperationAllowed(tr("Open documents")))return false;
    if(m_macroRecorder)m_macroRecorder->unsupported(tr("Open Document"));
    for(const QString &path:paths)noteRecentFile(path);
    m_importQueue=paths;m_lastImportResult.clear();
    m_nativeProgress={{"phase","preparing"},{"message",tr("Preparing to open artwork…")}};
    emit openingChanged();emit nativeChanged();startNextImport();return true;
}
void Backend::startNextImport() {
    if(m_importTask || m_importQueue.isEmpty())return;
    // Present the empty interface before starting a cold-launch import. Qt's
    // initial graphics setup otherwise blocks progress/cancel during opening.
    if(m_windowManager)if(auto *window=m_windowManager->windowFor(this))
        if(!window->property("firstFramePresented").toBool())return;
    const auto path=QFileInfo(m_importQueue.takeFirst()).absoluteFilePath();
    const auto canonical=QFileInfo(path).canonicalFilePath();
    if(!canonical.isEmpty()){
        if(m_windowManager){const auto id=m_windowManager->documentAtPath(path);if(!id.isEmpty()){m_importAdopting=true;m_windowManager->focusDocument(id);m_importAdopting=false;QTimer::singleShot(0,this,&Backend::startNextImport);emit openingChanged();emit nativeChanged();return;}}
        for(const auto &s:m_documents)if(!s->doc->filePath.isEmpty()&&QFileInfo(s->doc->filePath).canonicalFilePath()==canonical){m_importAdopting=true;activateDocument(s->id);m_importAdopting=false;QTimer::singleShot(0,this,&Backend::startNextImport);emit openingChanged();emit nativeChanged();return;}
    }
    auto *task=new ImportTask(this);m_importTask=task;
    const auto version=m_recentVersionImport; m_recentVersionImport.clear();
    connect(task,&ImportTask::progress,this,[this](const QVariantMap &state){m_nativeProgress=state;emit nativeChanged();});
    connect(task,&ImportTask::finished,this,[this,task,path,version](const QString &failure,bool cancelled){
        auto document=task->takeDocument();m_importTask=nullptr;
        m_lastImportResult=task->statistics();m_lastImportResult["source"]=path;m_lastImportResult["success"]=bool(document);m_lastImportResult["cancelled"]=cancelled;m_lastImportResult["error"]=failure;
        if(document)m_lastImportResult["report"]=document->importReport.toVariant();
        if(cancelled)m_importQueue.clear();
        m_importAdopting=true;emit nativeChanged();
        const bool success=bool(document);
        if(success){
            if(!version.isEmpty()){document->filePath.clear();document->diskFingerprint.clear();document->markDirty();}
            adoptDocument(document.release(), true);
            if(!version.isEmpty()){activeSession().name=tr("%1 — recovered version").arg(version.value("title").toString());setStatus(tr("Opened a recent version as a separate document. Use Save As to keep it."));}
            else if(m_doc->filePath.isEmpty()){activeSession().name=QFileInfo(path).completeBaseName();activeSession().importedFrom=path;publishImportReport(m_doc->importReport);setStatus(tr("Imported %1 locally — %2 artboard(s). Save as SVG to keep editing, or Save As an AI, PDF or EPS copy; the original file is unchanged.").arg(QFileInfo(path).fileName()).arg(m_doc->artboards.size()));}
            else setStatus(tr("Opened %1").arg(QFileInfo(path).fileName()));
            emit documentsChanged();emit documentChanged();
        }else if(!cancelled){emit error(tr("Could not open %1: %2").arg(QFileInfo(path).fileName(),failure));setStatus(tr("Opening failed. The current document is unchanged."));}
        else setStatus(tr("Opening cancelled. The current document is unchanged."));
        m_importAdopting=false;task->deleteLater();emit openingChanged();emit nativeChanged();emit importFinished(path,success,cancelled);
        if(!m_importQueue.isEmpty())QTimer::singleShot(0,this,&Backend::startNextImport);
    });
    task->start(path,{},version.value("snapshot").toString().section('.',0,0).toLatin1(),version.value("baseDir").toString());emit openingChanged();emit nativeChanged();
}
void Backend::cancelImport(){m_importQueue.clear();m_recentVersionImport.clear();if(m_importTask)m_importTask->cancel();else{emit openingChanged();emit nativeChanged();}}
void Backend::stopImport(){m_importQueue.clear();m_recentVersionImport.clear();delete m_importTask;m_importTask=nullptr;}
