#include "backend.h"
#include "importtask.h"
#include "macrorecorder.h"
#include "windowmanager.h"
#include "core/renderer.h"
#include "core/brushes.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMimeDatabase>
#include <QPointer>
#include <QThread>

struct FileActionJob : QObject {
    explicit FileActionJob(QObject *parent) : QObject(parent) {}
    ~FileActionJob() override {
        delete reader;
        if (thread) { thread->requestInterruption(); thread->wait(); delete thread; }
    }
    ImportTask *reader = nullptr;
    QThread *thread = nullptr;
    QPointer<Document> document;
    QString path, originalPath, operation, target, version, href, failure;
    QVariantMap recovery;
    QByteArray fingerprint;
    bool invalidated = false, cancelled = false, imageValid = false;
};

void Backend::stopFileAction() {
    auto *job = m_fileAction; m_fileAction = nullptr;
    if (job) { if (job->reader) job->reader->disconnect(job); if (job->thread) job->thread->disconnect(job); delete job; }
}
void Backend::cancelFileAction() {
    if (!m_fileAction) return;
    m_fileAction->cancelled = true;
    if (m_fileAction->reader) m_fileAction->reader->cancel();
    if (m_fileAction->thread) m_fileAction->thread->requestInterruption();
    m_nativeProgress = {{"phase", "cancelling"}, {"message", tr("Cancelling file operation…")}};
    emit nativeChanged();
}

bool Backend::startFileAction(const QString &operation, const QString &target, const QString &version, const QUrl &replacement) {
    if (!documentOperationAllowed(tr("Review files")) || exportRunning() || editing() || m_doc->isolating()) return false;
    const bool reading = operation == "compare" || operation == "reload" || operation == "recover";
    const bool resource = operation == "refresh" || operation == "relink" || operation == "embed";
    if (!reading && !resource && operation != "keep") return false;
    auto *job = new FileActionJob(this);
    job->document = m_doc; job->originalPath = m_doc->filePath;
    job->operation = operation; job->target = target; job->version = version;
    if (operation == "recover") {
        for (auto *peer : documentPeers()) for (const auto &s : peer->m_documents)
            if (s->recoveryId == target || (s->doc == peer->m_doc && peer->m_recoveryId == target)) {
                delete job; return m_windowManager ? m_windowManager->focusDocument(s->id) : activateDocument(s->id);
            }
        job->path = recoverySvgPath(target);
        QFile metadata(recoveryDir() + '/' + target + ".json");
        if (job->path.isEmpty() || metadata.size() > 1024 * 1024) { delete job; emit error(tr("The recovery record is unavailable.")); return false; }
        if (metadata.open(QIODevice::ReadOnly)) job->recovery = QJsonDocument::fromJson(metadata.readAll()).object().toVariantMap();
        if (job->recovery.value("baseDir").toString().isEmpty()) {
            const auto original = job->recovery.value("path").toString();
            job->recovery["baseDir"] = original.isEmpty() ? QDir::currentPath() : QFileInfo(original).absolutePath();
        }
    } else if (resource) {
        const auto paths = externalPaths();
        bool used = false;
        for (const auto &row : activeSession().resources) if (row.toMap().value("path").toString() == target) used = true;
        if (!used || !paths.value(target)) { delete job; emit error(tr("The linked image changed. Check files again.")); return false; }
        if (operation == "relink" && !replacement.isLocalFile()) { delete job; emit error(tr("Choose a local image file.")); return false; }
        job->path = operation == "relink" ? replacement.toLocalFile() : target;
    } else {
        if (target != activeDocumentId() || m_doc->filePath.isEmpty()) { delete job; return false; }
        job->path = m_doc->filePath;
        if (QByteArray::fromHex(version.toLatin1()).isEmpty()) { delete job; emit error(tr("Check the disk version before reviewing it.")); return false; }
    }
    connect(m_doc, &Document::changed, job, [job] { job->invalidated = true; });
    connect(m_doc, &Document::filePathChanged, job, [job] { job->invalidated = true; });
    m_fileAction = job; ++m_externalEpoch;
    auto complete = [this, job](QString failure, bool cancelled) {
        if (m_fileAction != job) return;
        const bool stale = job->invalidated || !job->document || job->document != m_doc || m_doc->filePath != job->originalPath;
        std::unique_ptr<Document> incoming = job->reader ? job->reader->takeDocument() : nullptr;
        m_fileAction = nullptr;
        // Release QML's documentBusy binding before adopting a new tab.
        emit nativeChanged();
        bool success = false;
        if (!cancelled && stale) failure = tr("Artwork changed while reviewing the file. Its result was discarded; try again.");
        if (!cancelled && failure.isEmpty()) {
            const auto &op = job->operation;
            if (op == "compare" && incoming) {
                const auto name = incoming->title() + tr(" (disk copy)");
                incoming->filePath.clear(); incoming->diskFingerprint.clear();
                adoptDocument(incoming.release(), true); activeSession().name = name;
                emit documentChanged(); emit documentsChanged(); success = true;
            } else if (op == "reload" && incoming) {
                emit documentAboutToChange(); cancelEdit(); endShapeBuilder(); storeDocumentState();
                if (m_macroRecorder) m_macroRecorder->unsupported(tr("Reload Document"));
                m_doc->replaceWith(*incoming);
                auto &s = activeSession(); s.diskAccepted = m_doc->diskFingerprint; s.assetAccepted.clear(); s.selection.clear();
                if (!s.recoveryId.isEmpty()) {
                    QFile::remove(recoveryDir() + '/' + s.recoveryId + ".svg");
                    QFile::remove(recoveryDir() + '/' + s.recoveryId + ".json"); s.recoveryId.clear();
                }
                SceneRenderer::clearImageCache(); SceneRenderer::clearTileCache(); Brushes::clearCache();
                restoreDocumentState(); setStatus(tr("Reloaded the disk version.")); success = true;
            } else if (op == "recover" && incoming) {
                QString path = job->recovery.value("path").toString();
                incoming->assetBaseDir = job->recovery.value("baseDir").toString();
                if (incoming->assetBaseDir.isEmpty()) incoming->assetBaseDir = path.isEmpty() ? QDir::currentPath() : QFileInfo(path).absolutePath();
                incoming->diskFingerprint = QByteArray::fromHex(job->recovery.value("diskFingerprint").toByteArray());
                for (auto *peer : documentPeers()) for (const auto &s : peer->m_documents)
                    if (!path.isEmpty() && !s->doc->filePath.isEmpty() && QFileInfo(s->doc->filePath).absoluteFilePath() == QFileInfo(path).absoluteFilePath()) path.clear();
                incoming->filePath = path; incoming->markDirty(); adoptDocument(incoming.release(), true);
                m_recoveryId = job->target; activeSession().recoveryId = job->target;
                if (m_macroRecorder) m_macroRecorder->unsupported(tr("Recover Document"));
                emit documentChanged(); emit structureChanged(); emit sceneChanged(); emit historyChanged();
                scanRecovery(); setStatus(tr("Recovered unsaved work. Save the document to keep it.")); success = true;
            } else if (op == "keep") {
                auto &s = activeSession(); s.diskAccepted = job->fingerprint;
                if (job->fingerprint != m_doc->diskFingerprint) m_doc->markDirty();
                setStatus(tr("Local work kept. The next save will replace the reviewed disk version.")); success = true;
            } else if (op == "refresh") {
                activeSession().assetAccepted[job->target] = job->fingerprint;
                SceneRenderer::clearImageCache(); SceneRenderer::clearTileCache(); Brushes::clearCache(); emit sceneChanged(); success = true;
            } else if (op == "relink" || op == "embed") {
                const auto href = op == "embed" ? job->href : QString::fromLatin1(QUrl::toPercentEncoding(QDir(m_doc->resourceBaseDir()).relativeFilePath(job->path), "/"));
                success = replaceResource(job->target, href, op == "embed" ? tr("Embed Image") : tr("Relink Image"), true);
            }
            if (!success && failure.isEmpty()) failure = tr("The file operation produced no usable result.");
        }
        ++m_externalEpoch; scheduleExternalScan(true);
        if (!cancelled && !failure.isEmpty()) emit error(failure);
        if (cancelled) setStatus(tr("File operation cancelled. Your document is unchanged."));
        emit fileActionFinished(job->operation, success, cancelled);
        job->deleteLater();
    };
    m_nativeProgress = {{"phase", "reading"}, {"message", tr("Preparing file operation…")}};
    emit nativeChanged();
    if (reading) {
        job->reader = new ImportTask(job);
        connect(job->reader, &ImportTask::progress, job, [this, job](const QVariantMap &state) {
            if (m_fileAction == job) { m_nativeProgress = state; emit nativeChanged(); }
        });
        connect(job->reader, &ImportTask::finished, job, complete);
        const auto base = job->recovery.value("baseDir").toString();
        job->reader->start(job->path, {}, operation == "recover" ? QByteArray() : version.toLatin1(), base);
    } else {
        job->thread = QThread::create([job] {
            const bool image = job->operation != "keep";
            const auto stamp = readDiskStamp(job->path, nullptr, true, image);
            job->fingerprint = stamp.hash; job->imageValid = stamp.imageValid == 1;
            if (QThread::currentThread()->isInterruptionRequested()) return;
            if (!image) {
                if (stamp.hash == "unreadable" || stamp.hash.toHex() != job->version.toLatin1()) job->failure = tr("The disk version changed again or cannot be read. Check files before keeping local work.");
            } else if (stamp.hash.size() != 32 || !job->imageValid) job->failure = tr("The image is missing or cannot be read.");
            else if (job->operation == "embed") {
                QFile file(job->path);
                if (!file.open(QIODevice::ReadOnly) || file.size() > 256LL * 1024 * 1024) { job->failure = tr("The image cannot be embedded or exceeds 256 MiB."); return; }
                QByteArray bytes;
                while (!file.atEnd()) {
                    if (QThread::currentThread()->isInterruptionRequested()) return;
                    const auto chunk = file.read(1024 * 1024);
                    if (chunk.isEmpty() || bytes.size() > 256LL * 1024 * 1024 - chunk.size()) { job->failure = tr("The image changed or could not be read."); return; }
                    bytes += chunk;
                }
                if (QCryptographicHash::hash(bytes, QCryptographicHash::Sha256) != stamp.hash) { job->failure = tr("The image changed while embedding. Try again."); return; }
                job->href = QStringLiteral("data:%1;base64,").arg(QMimeDatabase().mimeTypeForData(bytes).name()) + QString::fromLatin1(bytes.toBase64());
            }
            // Image validation may reopen the file. Accept only the bytes whose
            // fingerprint was inspected; a later write remains a new disk change.
            if (image && job->failure.isEmpty() && readDiskStamp(job->path, nullptr, true).hash != stamp.hash)
                job->failure = tr("The image changed while preparing it. Try again.");
        });
        connect(job->thread, &QThread::finished, job, [job, complete] { complete(job->failure, job->cancelled); });
        job->thread->start(QThread::LowPriority);
    }
    return true;
}
