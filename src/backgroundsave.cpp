#include "backend.h"
#include "windowmanager.h"
#include "core/documentsnapshot.h"
#include <QCryptographicHash>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QSaveFile>
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <atomic>

namespace {
QMutex historyMutex;
// Workers serialize registry changes; weak tokens expire without taking this
// mutex on the GUI thread, even while another worker is pruning disk files.
QHash<QString, std::vector<std::weak_ptr<int>>> pendingHistory;
constexpr qint64 maximumSnapshot = 256ll * 1024 * 1024;
bool validId(const QString &id) { static const QRegularExpression re("^[A-Za-z0-9_-]{1,128}$"); return re.match(id).hasMatch(); }
bool validSnapshot(const QString &name) { static const QRegularExpression re("^[0-9a-f]{64}\\.svg$"); return re.match(name).hasMatch(); }
QString versionsRoot() { return Backend::recoveryDir() + "/versions"; }
QJsonObject readObject(const QString &path) {
    QFile file(path); if (!file.open(QIODevice::ReadOnly) || file.size() > 1024 * 1024) return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}
bool writeBytes(const QString &path, const QByteArray &bytes) {
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QSaveFile file(path); return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}
bool writeObject(const QString &path, const QJsonObject &value) { return writeBytes(path, QJsonDocument(value).toJson(QJsonDocument::Compact)); }
void pruneHistory(const QString &newFile) {
    // Keep current recovery references even if their combined size exceeds
    // the history target. History retirement can never invalidate recovery.
    QMutexLocker lock(&historyMutex);
    QSet<QString> protectedFiles{newFile};
    for (auto it = pendingHistory.begin(); it != pendingHistory.end();) {
        auto &tokens = it.value();
        tokens.erase(std::remove_if(tokens.begin(), tokens.end(), [](const auto &token) { return token.expired(); }), tokens.end());
        if (tokens.empty()) it = pendingHistory.erase(it);
        else { protectedFiles.insert(it.key()); ++it; }
    }
    const QDir recovery(Backend::recoveryDir());
    for (const auto &name : recovery.entryList({"*.json"}, QDir::Files)) {
        const auto meta = readObject(recovery.filePath(name)); const auto id = QFileInfo(name).completeBaseName();
        const auto snapshot = meta.value("snapshot").toString();
        if (validId(id) && validSnapshot(snapshot)) protectedFiles.insert(versionsRoot() + '/' + id + '/' + snapshot);
    }
    QList<QFileInfo> all; qint64 total = 0;
    for (const auto &id : QDir(versionsRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (!validId(id)) continue;
        QDir dir(versionsRoot() + '/' + id); int retained = 0;
        for (const auto &file : dir.entryInfoList({"*.svg"}, QDir::Files, QDir::Time)) {
            if (!validSnapshot(file.fileName())) continue;
            if (++retained > 5 && !protectedFiles.contains(file.absoluteFilePath())) { QFile::remove(file.absoluteFilePath()); continue; }
            all << file; total += file.size();
        }
    }
    std::sort(all.begin(), all.end(), [](const auto &a, const auto &b) { return a.lastModified() < b.lastModified(); });
    for (const auto &file : all) {
        if (total <= 512ll * 1024 * 1024) break;
        if (!protectedFiles.contains(file.absoluteFilePath()) && QFile::remove(file.absoluteFilePath())) total -= file.size();
    }
}
}

struct BackgroundSaveState {
    QPointer<Document> source;
    QString id, sessionDir, cachedSource, snapshot, versionFile, error;
    quint64 revision = 0, epoch = 0;
    bool recovery = false;
    std::shared_ptr<int> historyToken;
    QJsonObject metadata;
    std::unique_ptr<DocumentSnapshot> builder;
    QThread *thread = nullptr;
    std::atomic_bool cancelled{false};

};

bool Backend::backgroundSaving() const { return bool(m_backgroundSave) || (m_backgroundSaveTimer && m_backgroundSaveTimer->isActive()); }
bool Backend::sessionSnapshotsReady() const {
    if (!sessionEnabled() || m_sessionFinished) return true;
    for (const auto &s : m_documents) if (s->snapshotDirty || !validSnapshot(s->snapshotFile)
        || !QFileInfo::exists(m_sessionDir + "/snapshots/" + s->snapshotFile)) return false;
    return true;
}
void Backend::requestBackgroundSave(bool recovery) {
    if (m_sessionFinished) return;
    m_backgroundRecoveryRequested |= recovery;
    if (!m_backgroundSaveTimer) {
        m_backgroundSaveTimer = new QTimer(this); m_backgroundSaveTimer->setSingleShot(true);
        connect(m_backgroundSaveTimer, &QTimer::timeout, this, &Backend::advanceBackgroundSave);
    }
    if (!m_backgroundSave && !m_backgroundSaveTimer->isActive()) m_backgroundSaveTimer->start(0);
    emit backgroundSaveChanged();
}
void Backend::invalidateBackgroundSave() {
    const bool wasSaving = backgroundSaving();
    ++m_backgroundEpoch; m_backgroundRecoveryRequested = false;
    if (m_backgroundSaveTimer) m_backgroundSaveTimer->stop();
    if (m_backgroundSave) {
        m_backgroundSave->cancelled = true;
        if (!m_backgroundSave->thread) m_backgroundSave.reset();
    }
    if (wasSaving) { m_autosaveStatus = tr("Background copy cancelled."); emit backgroundSaveChanged(); }
}
void Backend::stopBackgroundSave() {
    invalidateBackgroundSave();
    if (m_backgroundSave && m_backgroundSave->thread) { m_backgroundSave->thread->wait(); delete m_backgroundSave->thread; m_backgroundSave->thread = nullptr; }
    m_backgroundSave.reset();
}
void Backend::advanceBackgroundSave() {
    if (m_sessionFinished) { invalidateBackgroundSave(); return; }
    if (m_editing || scriptRunning() || nativeRunning() || packageRunning()) {
        m_backgroundSaveTimer->start(100); return;
    }
    auto work = m_backgroundSave;
    if (work && work->thread) return;
    if (!work) {
        storeDocumentState();
        std::shared_ptr<DocumentSession> selected;
        for (const auto &s : m_documents) {
            const bool recovery = m_backgroundRecoveryRequested && (s->doc->isDirty() || !s->uiState.value("textDraft").toMap().isEmpty()) && s->recoveryRevision != s->snapshotRevision;
            const bool checkpoint = sessionEnabled() && (s->snapshotDirty || !validSnapshot(s->snapshotFile)
                || !QFileInfo::exists(m_sessionDir + "/snapshots/" + s->snapshotFile));
            if (recovery || checkpoint) { selected = s; break; }
        }
        if (!selected) {
            m_backgroundRecoveryRequested = false;
            if (sessionEnabled()) requestSessionSave();
            emit backgroundSaveChanged(); return;
        }
        work = std::make_shared<BackgroundSaveState>(); m_backgroundSave = work;
        work->id = selected->id; work->source = selected->doc; work->revision = selected->snapshotRevision; work->epoch = m_backgroundEpoch;
        work->recovery = m_backgroundRecoveryRequested && (selected->doc->isDirty() || !selected->uiState.value("textDraft").toMap().isEmpty());
        work->sessionDir = sessionEnabled() ? m_sessionDir : QString();
        auto *doc = selected->doc;
        work->metadata = QJsonObject{{"documentId", selected->id}, {"revision", QString::number(work->revision)}, {"path", doc->filePath}, {"baseDir", doc->resourceBaseDir()}, {"title", doc->filePath.isEmpty() ? selected->name : doc->title()},
            {"diskFingerprint", QString::fromLatin1((selected->diskAccepted.isEmpty() ? doc->diskFingerprint : selected->diskAccepted).toHex())},
            {"savedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)}, {"pid", qint64(QCoreApplication::applicationPid())}};
        if (!selected->snapshotDirty && validSnapshot(selected->snapshotFile) && !work->sessionDir.isEmpty()
            && QFileInfo::exists(work->sessionDir + "/snapshots/" + selected->snapshotFile))
            work->cachedSource = work->sessionDir + "/snapshots/" + selected->snapshotFile;
        else {
            DocumentSnapshot::Edit edit;
            bool changedDraft = false;
            if (doc == m_doc) {
                const auto draft = selected->uiState.value("textDraft").toMap();
                if (Node *node = doc->find(draft.value("id").toString()); node && node->type == NodeType::Text) {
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
            work->builder = std::make_unique<DocumentSnapshot>(*doc, edit);
        }
        m_autosaveStatus = tr("Saving a background copy…"); emit backgroundSaveChanged();
    }
    auto findSession = [&]() -> std::shared_ptr<DocumentSession> { for (const auto &s : m_documents) if (s->id == work->id && s->doc == work->source) return s; return {}; };
    const auto session = findSession();
    if (!session || work->cancelled || work->epoch != m_backgroundEpoch || session->snapshotRevision != work->revision) {
        m_backgroundSave.reset(); m_backgroundSaveTimer->start(100); return;
    }
    if (work->builder && !work->builder->step()) { m_backgroundSaveTimer->start(0); return; }
    if (work->builder && !work->builder->error().isEmpty()) {
        m_autosaveStatus = work->builder->error(); setStatus(m_autosaveStatus); m_backgroundSave.reset(); emit backgroundSaveChanged(); return;
    }
    Document *snapshot = work->builder ? work->builder->take().release() : nullptr;
    work->builder.reset();
    work->thread = QThread::create([work, snapshot] {
        std::unique_ptr<Document> document(snapshot);
        try {
            if (work->cancelled) return;
            QByteArray bytes;
            if (document) bytes = document->toSvg().toUtf8();
            else { QFile f(work->cachedSource); if (f.open(QIODevice::ReadOnly) && f.size() <= maximumSnapshot) bytes = f.readAll(); }
            if (work->cancelled) return;
            if (bytes.isEmpty() || bytes.size() > maximumSnapshot) { work->error = QObject::tr("The background copy could not be created within its size limit. Your previous copy is intact."); return; }
            work->snapshot = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()) + ".svg";
            if (!work->sessionDir.isEmpty() && !writeBytes(work->sessionDir + "/snapshots/" + work->snapshot, bytes)) { work->error = QObject::tr("Could not write the session copy. Check free space and folder permissions."); return; }
            if (work->recovery && !work->cancelled) {
                work->versionFile = versionsRoot() + '/' + work->id + '/' + work->snapshot;
                { QMutexLocker lock(&historyMutex); work->historyToken = std::make_shared<int>(0); pendingHistory[work->versionFile].push_back(work->historyToken); }
                if (!writeBytes(work->versionFile, bytes)) { work->error = QObject::tr("Could not write the recovery copy. Your previous copy is intact."); return; }
                pruneHistory(work->versionFile);
            }
        } catch (const std::exception &e) { work->error = QString::fromUtf8(e.what()); }
    });
    if (snapshot) snapshot->moveToThread(work->thread);
    connect(work->thread, &QThread::finished, this, [this, work] {
        auto *thread = work->thread; work->thread = nullptr; thread->deleteLater();
        if (m_backgroundSave != work) return;
        m_backgroundSave.reset();
        std::shared_ptr<DocumentSession> session;
        for (const auto &s : m_documents) if (s->id == work->id && s->doc == work->source) { session = s; break; }
        if (work->cancelled || work->epoch != m_backgroundEpoch || !session || m_sessionFinished) {
            if (!m_sessionFinished && m_backgroundRecoveryRequested) m_backgroundSaveTimer->start(0);
            emit backgroundSaveChanged(); return;
        }
        if (!work->error.isEmpty()) { m_autosaveStatus = work->error; setStatus(m_autosaveStatus); emit backgroundSaveChanged(); return; }
        if (!work->sessionDir.isEmpty() && session->snapshotRevision == work->revision
            && QFileInfo::exists(work->sessionDir + "/snapshots/" + work->snapshot)) { session->snapshotFile = work->snapshot; session->snapshotDirty = false; }
        if (work->recovery && !work->versionFile.isEmpty()) {
            auto metadata = work->metadata; metadata["snapshot"] = work->snapshot;
            const QString indexPath = versionsRoot() + '/' + work->id + "/index.json";
            QJsonArray versions; versions << metadata;
            for (const auto &v : readObject(indexPath).value("versions").toArray()) {
                const auto entry = v.toObject();
                if (versions.size() < 5 && entry.value("snapshot") != work->snapshot) versions << entry;
            }
            if (!writeObject(indexPath, QJsonObject{{"versions", versions}})
                || !writeObject(recoveryDir() + '/' + work->id + ".json", metadata)) {
                m_autosaveStatus = tr("The copy was written, but its recovery record could not be updated. Check free space and permissions."); setStatus(m_autosaveStatus); emit backgroundSaveChanged(); return;
            }
            if (!session->recoveryId.isEmpty() && session->recoveryId != work->id) {
                QFile::remove(recoveryDir() + '/' + session->recoveryId + ".json");
                QFile::remove(recoveryDir() + '/' + session->recoveryId + ".svg");
            }
            session->recoveryId = work->id; session->recoveryRevision = work->revision;
            if (session->doc == m_doc) m_recoveryId = work->id;
            m_autosaveStatus = tr("Recovery copy saved at %1").arg(QDateTime::currentDateTime().toString("HH:mm"));
            emit autosaved(work->versionFile);
        } else m_autosaveStatus = tr("Session copy saved");
        emit backgroundSaveChanged();
        m_backgroundSaveTimer->start(0);
    });
    work->thread->start(QThread::LowPriority);
}

QString Backend::recoverySvgPath(const QString &id) {
    if (!validId(id)) return {};
    const auto snapshot = readObject(recoveryDir() + '/' + id + ".json").value("snapshot").toString();
    return validSnapshot(snapshot) ? versionsRoot() + '/' + id + '/' + snapshot : recoveryDir() + '/' + id + ".svg";
}
QVariantList Backend::recentVersions() const {
    QVariantList rows;
    for (const auto &id : QDir(versionsRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time)) {
        if (!validId(id)) continue;
        for (const auto &v : readObject(versionsRoot() + '/' + id + "/index.json").value("versions").toArray()) {
            auto row = v.toObject().toVariantMap(); const auto snapshot = row.value("snapshot").toString();
            if (!validSnapshot(snapshot) || !QFileInfo::exists(versionsRoot() + '/' + id + '/' + snapshot)) continue;
            row["documentId"] = id; rows << row;
        }
        if (rows.size() >= 200) break;
    }
    std::sort(rows.begin(), rows.end(), [](const QVariant &a, const QVariant &b) { return a.toMap().value("savedAt").toString() > b.toMap().value("savedAt").toString(); });
    if (rows.size() > 200) rows = rows.mid(0, 200);
    return rows;
}
bool Backend::restoreVersion(const QString &id, const QString &snapshot) {
    if (!validId(id) || !validSnapshot(snapshot) || !documentOperationAllowed(tr("Open recent version"))) return false;
    QJsonObject metadata;
    for (const auto &v : readObject(versionsRoot() + '/' + id + "/index.json").value("versions").toArray())
        if (v.toObject().value("snapshot").toString() == snapshot) metadata = v.toObject();
    if (metadata.isEmpty()) { emit error(tr("This version is no longer available.")); return false; }
    const QString path = versionsRoot() + '/' + id + '/' + snapshot;
    if (!QFileInfo::exists(path)) { emit error(tr("This version is no longer available.")); return false; }
    m_recentVersionImport = metadata.toVariantMap();
    if (!openPathsAsync({path})) { m_recentVersionImport.clear(); return false; }
    return true;
}
