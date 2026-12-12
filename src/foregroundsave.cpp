#include "backend.h"
#include "snapshotjob.h"
#include "core/svgio.h"
#include "core/exporter.h"
#include <QCryptographicHash>
#include <QFileInfo>
#include <QSaveFile>
#include <QThread>

namespace {
QByteArray fileHash(const QString &path) {
    QFile file(path);
    if (!file.exists()) return {};
    if (!file.open(QIODevice::ReadOnly)) return "unreadable";
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return hash.addData(&file) ? hash.result() : QByteArray("unreadable");
}
struct SavedCopy { QByteArray hash; QString failure, warning; bool conflict = false; };
}

void Backend::stopForegroundSave() {
    delete m_saveSnapshot; m_saveSnapshot = nullptr;
    if (m_saveThread) { m_saveThread->disconnect(this); m_saveThread->wait(); delete m_saveThread; m_saveThread = nullptr; }
}

bool Backend::saveAsync(const QUrl &url) {
    if (!documentOperationAllowed(tr("Save")) || editing()) return false;
    QString path = url.isEmpty() ? m_doc->filePath : (url.isLocalFile() ? url.toLocalFile() : url.toString());
    if (path.isEmpty() || (url.isEmpty() && !canSaveInPlace()) || isInterchangeFile(QUrl::fromLocalFile(path))) {
        emit error(tr("Choose an SVG filename to save the editable document.")); return false;
    }
    if (!path.endsWith(".svg", Qt::CaseInsensitive) && !path.endsWith(".svgz", Qt::CaseInsensitive)) path += ".svg";
    path = QFileInfo(path).absoluteFilePath();
    const auto identity = [](const QString &p) { const QFileInfo f(p); return f.exists() ? f.canonicalFilePath() : f.absoluteFilePath(); };
    for (auto *peer : documentPeers()) for (const auto &session : peer->m_documents)
        if (session->doc != m_doc && !session->doc->filePath.isEmpty() && identity(session->doc->filePath) == identity(path)) {
            emit error(tr("That file is already open in another tab. Choose another filename.")); return false;
        }
    exitSymbolEdit(true);
    QPointer<Document> source(m_doc);
    const auto revision = activeSession().snapshotRevision;
    const auto sceneRevision = m_sceneChangeSerial;
    // Read the destination on a worker too. Keep the request revision: edits
    // made during preflight must not silently enter the requested save copy.
    const bool inPlace = !m_doc->filePath.isEmpty() && identity(path) == identity(m_doc->filePath);
    QByteArray accepted = activeSession().diskAccepted;
    if (accepted.isEmpty()) accepted = m_doc->diskFingerprint;
    if (accepted == "missing") accepted.clear();
    auto preflight = std::make_shared<SavedCopy>();
    const auto baseDir = m_doc->resourceBaseDir();
    auto *job = snapshotJob(m_doc, this); m_saveSnapshot = job;
    connect(job, &SnapshotJob::finished, this, [this, job, source, path, revision, sceneRevision, preflight, baseDir](const QString &failure) {
        auto copy = job->take(); m_saveSnapshot = nullptr; job->deleteLater();
        if (!failure.isEmpty() || !copy || !source || source != m_doc) {
            const QString message = failure.isEmpty() ? tr("The document changed before saving.") : failure;
            emit savingChanged(); emit error(message); emit saveFinished(false, message); return;
        }
        auto result = std::make_shared<SavedCopy>();
        Document *snapshot = copy.release();
        m_saveThread = QThread::create([snapshot, result, path, expected = preflight->hash] {
            std::unique_ptr<Document> document(snapshot);
            try {
                QByteArray bytes = SvgIo::write(*document, path).toUtf8();
                result->warning = Document::reopenWarning(bytes.size());
                if (path.endsWith(".svgz", Qt::CaseInsensitive)) bytes = Exporter::gzip(bytes, &result->failure);
                if (bytes.isEmpty()) { if (result->failure.isEmpty()) result->failure = QObject::tr("The save copy is empty."); return; }
                QSaveFile file(path);
                if (fileHash(path) != expected) { result->failure = QObject::tr("The destination changed while preparing the save. Review it before saving again."); return; }
                if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) { result->failure = file.errorString(); return; }
                if (fileHash(path) != expected) { file.cancelWriting(); result->failure = QObject::tr("The destination changed while saving. Its newer copy was preserved."); return; }
                if (!file.commit()) { result->failure = file.errorString(); return; }
                result->hash = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
            } catch (const std::exception &e) { result->failure = QString::fromUtf8(e.what()); }
        });
        snapshot->moveToThread(m_saveThread);
        connect(m_saveThread, &QThread::finished, this, [this, source, path, revision, sceneRevision, baseDir, result] {
            auto *thread = m_saveThread; m_saveThread = nullptr; thread->deleteLater();
            bool complete = false;
            if (result->failure.isEmpty() && source && source == m_doc) {
                complete = activeSession().snapshotRevision == revision && m_sceneChangeSerial == sceneRevision && !editing();
                if (source->assetBaseDir.isEmpty()) source->assetBaseDir = baseDir;
                source->diskFingerprint = result->hash;
                if (source->filePath != path) { source->filePath = path; emit source->filePathChanged(); }
                if (complete) source->undoStack()->setClean();
                auto &session = activeSession();
                session.diskPath = path; session.diskAccepted = source->diskFingerprint;
                ++m_externalEpoch; scheduleExternalScan(true);
                if (complete) dropOwnRecovery();
                setStatus(complete ? tr("Saved %1").arg(source->title()) : tr("Saved %1; newer edits still need saving.").arg(source->title()));
                emit documentChanged();
                if (!result->warning.isEmpty()) emit warning(result->warning);
            } else if (!result->failure.isEmpty()) emit error(tr("Save failed: %1").arg(result->failure));
            emit savingChanged(); emit saveFinished(complete, result->failure);
        });
        m_saveThread->start();
    });
    m_saveThread = QThread::create([preflight, path, accepted, inPlace] {
        preflight->hash = fileHash(path);
        if (inPlace && preflight->hash != accepted) {
            preflight->conflict = true;
            preflight->failure = QObject::tr("The file changed outside OmaVector. Review the disk version, keep local work, or Save As before saving.");
        }
    });
    connect(m_saveThread, &QThread::finished, this, [this, job, preflight] {
        auto *thread = m_saveThread; m_saveThread = nullptr; thread->deleteLater();
        if (!preflight->failure.isEmpty()) {
            m_saveSnapshot = nullptr; delete job;
            scheduleExternalScan(true);
            emit savingChanged(); emit error(preflight->failure);
            if (preflight->conflict) emit externalSaveConflict();
            emit saveFinished(false, preflight->failure); return;
        }
        job->start();
    });
    setStatus(tr("Saving %1…").arg(QFileInfo(path).fileName())); emit savingChanged(); m_saveThread->start(); return true;
}
