#include "backend.h"
#include "core/renderer.h"
#include "core/brushes.h"
#include "macrorecorder.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QImageReader>
#include <QMimeDatabase>
#include <QScopedValueRollback>
#include <QTimer>
#include <QThread>

namespace {
QList<Node *> imageNodes(Document &doc) {
    QList<Node *> result; QSet<Node *> seen;
    std::function<void(Node *)> visit = [&](Node *node) {
        if (!node || seen.contains(node)) return;
        seen.insert(node);
        if (node->type == NodeType::Image && !node->href.isEmpty() && !node->href.startsWith(QLatin1String("data:"))) result << node;
        for (const auto &child : node->children) visit(child.get());
    };
    visit(doc.baseRoot()); visit(doc.root());
    for (const auto &def : doc.symbols) visit(def.content.get());
    for (const auto &def : doc.patterns) visit(def.content.get());
    for (const auto &def : doc.clips) visit(def.content.get());
    return result;
}
QString resourceKey(const Document &doc, const Node *node) {
    const QString path = doc.imagePath(node->href);
    return path.isEmpty() ? node->href : path;
}
bool readable(const QByteArray &hash) { return hash.size() == 32; }
QString identity(const QString &path) {
    const QFileInfo file(path);
    return file.exists() ? file.canonicalFilePath() : file.absoluteFilePath();
}
void clearPixels() { SceneRenderer::clearImageCache(); SceneRenderer::clearTileCache(); Brushes::clearCache(); }

class ResourceCommand final : public QUndoCommand {
    Document *doc;
    QMap<QString, QString> before;
    QString after;
    void apply(bool forward) {
        for (auto it = before.cbegin(); it != before.cend(); ++it)
            if (auto *node = const_cast<Node *>(doc->findReferencedNode(it.key()))) node->href = forward ? after : it.value();
        clearPixels(); doc->notifyStructureChanged();
    }
public:
    ResourceCommand(Document *document, const QList<Node *> &nodes, const QString &href, const QString &label)
        : QUndoCommand(label), doc(document), after(href) { for (const auto *node : nodes) before.insert(node->id, node->href); }
    void undo() override { apply(false); }
    void redo() override { apply(true); }
};
}

Backend::DiskStamp Backend::readDiskStamp(const QString &path, const DiskStamp *previous, bool force, bool image) {
    const QFileInfo file(path);
    DiskStamp stamp;
    stamp.size = file.isFile() ? file.size() : -1;
    stamp.modified = file.lastModified().toMSecsSinceEpoch(); stamp.canonical = file.canonicalFilePath();
    if (!force && previous && previous->size == stamp.size && previous->modified == stamp.modified && previous->canonical == stamp.canonical) stamp = *previous;
    else {
        QFile data(path);
        if (!file.exists()) stamp.hash = "missing";
        else if (!file.isFile() || !data.open(QIODevice::ReadOnly)) stamp.hash = "unreadable";
        else {
            QCryptographicHash hash(QCryptographicHash::Sha256);
            while (!data.atEnd() && !QThread::currentThread()->isInterruptionRequested()) {
                const auto bytes = data.read(1024 * 1024);
                if (bytes.isEmpty()) { stamp.hash = "unreadable"; break; }
                hash.addData(bytes);
            }
            if (stamp.hash.isEmpty()) stamp.hash = QThread::currentThread()->isInterruptionRequested() ? QByteArray("cancelled") : hash.result();
        }
        if (previous && previous->hash == stamp.hash) stamp.imageValid = previous->imageValid;
    }
    if (image && readable(stamp.hash) && stamp.imageValid < 0 && !QThread::currentThread()->isInterruptionRequested())
        stamp.imageValid = !QImageReader(path).read().isNull();
    return stamp;
}
Backend::DiskStamp Backend::diskStamp(const QString &path, bool force) {
    const auto previous = m_diskStamps.constFind(path);
    auto stamp = readDiskStamp(path, previous == m_diskStamps.cend() ? nullptr : &*previous, force);
    m_diskStamps.insert(path, stamp); return stamp;
}
void Backend::invalidateExternalResources(Document *doc) {
    for (const auto &session : m_documents)
        if (!doc || session->doc == doc) session->externalResourcesValid = false;
}
const QMap<QString, Backend::ExternalResource> &Backend::externalResources(DocumentSession &session) const {
    const auto base = session.doc->resourceBaseDir();
    if (session.externalResourcesValid && session.externalResourceBase == base) return session.externalResources;
    QMap<QString, ExternalResource> groups;
    for (const auto *node : imageNodes(*session.doc)) {
        auto &group = groups[resourceKey(*session.doc, node)];
        if (group.locations.isEmpty()) group.local = session.doc->imagePath(node->href);
        group.locations << node->displayName();
    }
    // Retain values only: commands may replace/destroy nodes before the next
    // notification. Resource actions still resolve the current nodes afresh.
    session.externalResources = std::move(groups);
    session.externalResourceBase = base;
    session.externalResourcesValid = true;
    if (qEnvironmentVariableIsSet("OMAVECTOR_TRACE_EXTERNAL_TOPOLOGY")) qWarning("EXTERNAL-TOPOLOGY");
    return session.externalResources;
}
QMap<QString, bool> Backend::externalPaths() const {
    QMap<QString, bool> paths;
    for (const auto &session : m_documents) {
        const auto &doc = *session->doc;
        if (!doc.filePath.isEmpty()) paths.insert(QFileInfo(doc.filePath).absoluteFilePath(), paths.value(QFileInfo(doc.filePath).absoluteFilePath()));
        const auto &groups = externalResources(*session);
        for (const auto &group : groups)
            if (!group.local.isEmpty()) paths.insert(group.local, true);
    }
    return paths;
}
void Backend::stopExternalMonitoring() {
    if (!m_externalThread) return;
    m_externalThread->disconnect(this); m_externalThread->requestInterruption();
    m_externalThread->wait(); delete m_externalThread; m_externalThread = nullptr;
}
void Backend::scheduleExternalScan(bool force) {
    m_externalRequested = true; m_externalForce |= force;
    if (m_externalThread) return;
    const auto paths = externalPaths();
    const auto previous = m_diskStamps;
    const auto epoch = m_externalEpoch;
    force = m_externalForce; m_externalForce = m_externalRequested = false;
    auto result = std::make_shared<QMap<QString, DiskStamp>>();
    m_externalThread = QThread::create([paths, previous, force, result] {
        for (auto it = paths.cbegin(); it != paths.cend(); ++it) {
            if (QThread::currentThread()->isInterruptionRequested()) return;
            const auto old = previous.constFind(it.key());
            result->insert(it.key(), readDiskStamp(it.key(), old == previous.cend() ? nullptr : &*old, force, it.value()));
        }
    });
    connect(m_externalThread, &QThread::finished, this, [this, paths, epoch, result] {
        auto *thread = m_externalThread; m_externalThread = nullptr; thread->deleteLater();
        // A synchronous review/save has newer information. A changed resource
        // list needs another worker pass; never hash a newly linked file here.
        if (epoch == m_externalEpoch && !m_externalForce && paths == externalPaths()) scanExternalFiles(false, result.get());
        else m_externalRequested = true;
        if (m_externalRequested) scheduleExternalScan(m_externalForce);
        emit externalFilesChanged();
    });
    m_externalThread->start(); emit externalFilesChanged();
}

void Backend::startExternalMonitoring() {
    m_fileWatcher = new QFileSystemWatcher(this);
    auto *debounce = new QTimer(this); debounce->setSingleShot(true); debounce->setInterval(180);
    connect(debounce, &QTimer::timeout, this, [this] { scheduleExternalScan(true); });
    connect(m_fileWatcher, &QFileSystemWatcher::fileChanged, debounce, [debounce] { debounce->start(); });
    connect(m_fileWatcher, &QFileSystemWatcher::directoryChanged, debounce, [debounce] { debounce->start(); });
    // Editing artwork changes the resource list, but unchanged disk files
    // need only a metadata check. File notifications above force fresh hashes.
    auto *structure = new QTimer(this); structure->setSingleShot(true); structure->setInterval(180);
    connect(this, &Backend::structureChanged, structure, [structure] { structure->start(); });
    connect(structure, &QTimer::timeout, this, [this] { scheduleExternalScan(false); });
    auto *poll = new QTimer(this); poll->setInterval(2500);
    // Retain the full periodic scan as a backstop for callers that mutate raw
    // document data without a notification; edit-triggered scans reuse values.
    connect(poll, &QTimer::timeout, this, [this] { invalidateExternalResources(); scheduleExternalScan(false); }); poll->start();
    scanExternalFiles(true);
}

void Backend::scanExternalFiles(bool force, const QMap<QString, DiskStamp> *prepared) {
    if (m_checkingFiles || m_documents.isEmpty()) return;
    if (!prepared) { ++m_externalEpoch; invalidateExternalResources(); }
    QScopedValueRollback<bool> guard(m_checkingFiles, true);
    auto stampFor = [&](const QString &path, bool refresh) {
        if (!prepared) return diskStamp(path, refresh);
        const auto stamp = prepared->value(path);
        m_diskStamps.insert(path, stamp); return stamp;
    };
    bool changed = false, pixelsChanged = false;
    QSet<QString> watches;
    auto watch = [&](const QString &path) {
        QFileInfo file(path);
        if (file.exists()) watches.insert(file.absoluteFilePath());
        // Parent directories survive atomic replacement and detect recreation.
        QString parent = file.absolutePath();
        while (!QFileInfo::exists(parent)) {
            const QString next = QFileInfo(parent).absolutePath(); if (next == parent) break; parent = next;
        }
        if (QFileInfo::exists(parent)) watches.insert(parent);
        if (!file.canonicalFilePath().isEmpty()) watches.insert(QFileInfo(file.canonicalFilePath()).absolutePath());
    };
    for (const auto &session : m_documents) {
        Document &doc = *session->doc;
        const QString path = doc.filePath.isEmpty() ? QString() : QFileInfo(doc.filePath).absoluteFilePath();
        if (session->diskPath != path) {
            session->diskPath = path;
            session->diskAccepted = !doc.diskFingerprint.isEmpty() ? doc.diskFingerprint : path.isEmpty() ? QByteArray() : stampFor(path, true).hash;
        }
        QVariantMap state{{"id", session->id}, {"path", path}, {"status", QStringLiteral("unchanged")}, {"version", QString()}};
        if (!path.isEmpty()) {
            watch(path); const auto disk = stampFor(path, force);
            state["version"] = QString::fromLatin1(disk.hash.toHex());
            state["status"] = disk.hash == "missing" ? QStringLiteral("missing") : disk.hash == "unreadable" ? QStringLiteral("unreadable") : disk.hash != session->diskAccepted ? QStringLiteral("changed") : QStringLiteral("unchanged");
        }
        if (session->diskState != state) { session->diskState = state; changed = true; }
        const auto &groups = externalResources(*session);
        QVariantList resources;
        for (auto it = groups.cbegin(); it != groups.cend(); ++it) {
            const QString key = it.key(), local = it->local;
            QString status = QStringLiteral("unsupported");
            if (!local.isEmpty()) {
                watch(local);
                const QByteArray before = m_diskStamps.value(local).hash;
                auto disk = stampFor(local, force);
                if (!prepared && readable(disk.hash) && disk.imageValid < 0) {
                    disk.imageValid = !QImageReader(local).read().isNull();
                    m_diskStamps.insert(local, disk);
                }
                if (!before.isEmpty() && before != disk.hash) pixelsChanged = true;
                if (!session->assetAccepted.contains(key)) session->assetAccepted.insert(key, disk.hash);
                status = disk.hash == "missing" ? QStringLiteral("missing") : !readable(disk.hash) || !disk.imageValid ? QStringLiteral("unreadable") : disk.hash != session->assetAccepted.value(key) ? QStringLiteral("updated") : QStringLiteral("current");
            }
            resources << QVariantMap{{"path", key}, {"name", QFileInfo(key).fileName()}, {"status", status}, {"uses", it->locations.size()}, {"locations", it->locations.join(QStringLiteral(", "))}, {"local", !local.isEmpty()}};
        }
        if (session->resources != resources) { session->resources = resources; changed = true; }
    }
    if (m_fileWatcher) {
        const QStringList existing = m_fileWatcher->files() + m_fileWatcher->directories();
        for (const QString &path : existing) if (!watches.contains(path)) m_fileWatcher->removePath(path);
        for (const QString &path : watches) if (!existing.contains(path)) m_fileWatcher->addPath(path);
    }
    if (pixelsChanged) { clearPixels(); emit sceneChanged(); }
    if (changed) { emit externalFilesChanged(); emit documentsChanged(); }
}

void Backend::checkExternalFiles() { scanExternalFiles(true); }
void Backend::checkExternalFilesAsync() { invalidateExternalResources(); scheduleExternalScan(true); }
QVariantMap Backend::externalDocument() const { return activeSession().diskState; }
QVariantList Backend::linkedResources() const { return activeSession().resources; }
int Backend::externalIssueCount() const {
    int count = 0;
    for (const auto &session : m_documents) {
        if (!session->diskState.isEmpty() && session->diskState.value("status") != QLatin1String("unchanged")) ++count;
        for (const auto &row : session->resources) if (row.toMap().value("status") != QLatin1String("current")) ++count;
    }
    return count;
}
bool Backend::canSaveDocument(const QString &path) {
    scanExternalFiles(true);
    if (!m_doc->filePath.isEmpty() && identity(path) == identity(m_doc->filePath)) {
        const auto &session = activeSession();
        if (diskStamp(session.diskPath, true).hash != session.diskAccepted) {
            emit error(tr("The file changed outside OmaVector. Review the disk version, keep local work, or Save As before saving."));
            emit externalSaveConflict(); return false;
        }
    }
    return true;
}
void Backend::acceptSavedDocument() {
    auto &session = activeSession(); session.diskPath = QFileInfo(m_doc->filePath).absoluteFilePath(); session.diskAccepted = m_doc->diskFingerprint;
    scanExternalFiles(true);
}
bool Backend::keepLocalDocument(const QString &id, const QString &version) {
    if (!documentOperationAllowed(tr("Keep local document"))) return false;
    scanExternalFiles(true);
    for (const auto &session : m_documents) if (session->id == id && !session->diskPath.isEmpty()) {
        const auto stamp = diskStamp(session->diskPath, true);
        if (version != QString::fromLatin1(stamp.hash.toHex()) || stamp.hash == "unreadable") { emit error(tr("The disk version changed again or cannot be read. Refresh and review it again.")); return false; }
        session->diskAccepted = stamp.hash;
        // Keeping an otherwise clean tab must still require a save: the local
        // version is no longer the version on disk, and needs crash recovery.
        if (stamp.hash != session->doc->diskFingerprint) session->doc->markDirty();
        scanExternalFiles(true);
        setStatus(tr("Local work kept. The next save will replace the reviewed disk version.")); return true;
    }
    return false;
}
bool Backend::reloadDocument(const QString &id, const QString &version, bool discard) {
    if (!documentOperationAllowed(tr("Reload document"))) return false;
    for (const auto &session : m_documents) if (session->id == id && !session->doc->filePath.isEmpty()) {
        if (session->doc == m_doc) emit documentAboutToChange();
        if (session->doc->isDirty() && !discard) { emit error(tr("Reload would discard local edits. Compare the disk copy or confirm discarding them.")); return false; }

        Document incoming; QString errorText;
        if (!incoming.load(session->doc->filePath, &errorText)) { emit error(tr("Reload failed: %1").arg(errorText)); return false; }
        if (version != QString::fromLatin1(incoming.diskFingerprint.toHex()) || incoming.diskFingerprint != diskStamp(session->doc->filePath, true).hash) { emit error(tr("The disk version changed again. Refresh before reloading.")); return false; }
        if (session->doc == m_doc) { cancelEdit(); exitSymbolEdit(false); endShapeBuilder(); storeDocumentState(); }
        if (m_macroRecorder) m_macroRecorder->unsupported(tr("Reload Document"));
        session->doc->replaceWith(incoming); session->diskAccepted = session->doc->diskFingerprint; session->assetAccepted.clear(); session->selection.clear();
        if (!session->recoveryId.isEmpty()) {
            QFile::remove(recoveryDir() + QLatin1Char('/') + session->recoveryId + QStringLiteral(".svg"));
            QFile::remove(recoveryDir() + QLatin1Char('/') + session->recoveryId + QStringLiteral(".json")); session->recoveryId.clear();
        }
        clearPixels();
        if (session->doc == m_doc) restoreDocumentState();
        scanExternalFiles(true); emit documentsChanged(); setStatus(tr("Reloaded the disk version.")); return true;
    }
    return false;
}
QString Backend::compareDocument(const QString &id, const QString &version) {
    if (!documentOperationAllowed(tr("Compare disk document"))) return {};
    for (const auto &session : m_documents) if (session->id == id && !session->doc->filePath.isEmpty()) {

        auto incoming = std::make_unique<Document>(); QString errorText;
        if (!incoming->load(session->doc->filePath, &errorText)) { emit error(tr("Cannot read the disk copy: %1").arg(errorText)); return {}; }
        if (version != QString::fromLatin1(incoming->diskFingerprint.toHex())) { emit error(tr("The disk version changed again. Refresh before comparing.")); return {}; }
        const QString name = incoming->title() + tr(" (disk copy)"); incoming->filePath.clear(); incoming->diskFingerprint.clear();
        adoptDocument(incoming.release()); activeSession().name = name; emit documentChanged(); emit documentsChanged(); scanExternalFiles(true);
        return activeDocumentId();
    }
    return {};
}
bool Backend::refreshLinkedResource(const QString &path) {
    scanExternalFiles(true);
    for (Node *node : imageNodes(*m_doc)) if (resourceKey(*m_doc, node) == path) {
        const QString local = m_doc->imagePath(node->href);
        if (local.isEmpty()) return false;
        QImageReader reader(local); if (reader.read().isNull()) { emit error(tr("Cannot read %1: %2").arg(QFileInfo(local).fileName(), reader.errorString())); return false; }
        activeSession().assetAccepted[path] = diskStamp(local, true).hash; clearPixels(); scanExternalFiles(true); emit sceneChanged(); return true;
    }
    return false;
}
bool Backend::replaceResource(const QString &path, const QString &href, const QString &label, bool background) {
    if (!documentOperationAllowed(label)) return false;
    if (m_doc->isolating()) { emit error(tr("Finish symbol, pattern or mask editing before changing linked resources.")); return false; }
    QList<Node *> nodes;
    for (Node *node : imageNodes(*m_doc)) if (resourceKey(*m_doc, node) == path) nodes << node;
    if (nodes.isEmpty()) return false;
    if (m_doc->assetBaseDir.isEmpty()) m_doc->assetBaseDir = m_doc->resourceBaseDir();
    if (m_macroRecorder) m_macroRecorder->unsupported(label);
    m_doc->undoStack()->push(new ResourceCommand(m_doc, nodes, href, label));
    if (background) scheduleExternalScan(true); else scanExternalFiles(true);
    setStatus(label); return true;
}
bool Backend::relinkResource(const QString &path, const QUrl &replacement) {
    if (!replacement.isLocalFile()) { emit error(tr("Choose a local image file.")); return false; }
    const QString local = replacement.toLocalFile(); QImageReader reader(local); reader.setAutoTransform(true);
    if (reader.read().isNull()) { emit error(tr("Cannot use this image: %1").arg(reader.errorString())); return false; }
    return replaceResource(path, QString::fromLatin1(QUrl::toPercentEncoding(QDir(m_doc->resourceBaseDir()).relativeFilePath(local), "/")), tr("Relink Image"));
}
bool Backend::embedLinkedResource(const QString &path) {
    for (Node *node : imageNodes(*m_doc)) if (resourceKey(*m_doc, node) == path) {
        const QString local = m_doc->imagePath(node->href); if (local.isEmpty()) return false;
        QFile file(local); if (!file.open(QIODevice::ReadOnly)) { emit error(file.errorString()); return false; }
        const QByteArray bytes = file.readAll();
        if (QImage::fromData(bytes).isNull()) { emit error(tr("Cannot embed an unreadable image.")); return false; }
        const QString mime = QMimeDatabase().mimeTypeForData(bytes).name();
        return replaceResource(path, QStringLiteral("data:%1;base64,").arg(mime) + QString::fromLatin1(bytes.toBase64()), tr("Embed Image"));
    }
    return false;
}
