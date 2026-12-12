#include "backend.h"
#include "windowmanager.h"
#include "core/svgio.h"
#include "core/readbudget.h"
#include "core/textlayout.h"
#include "scripting.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJSValue>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopedValueRollback>
#include <QStandardPaths>
#include <QTimer>
#include <QElapsedTimer>
#include <QPointer>
#include <QThread>
#include <QUuid>

namespace {
bool atomicWrite(const QString &path, const QByteArray &bytes) {
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}
QByteArray readBytes(const QString &path) {
    QFile file(path); return file.open(QIODevice::ReadOnly) && file.size() <= 256LL*1024*1024 ? file.readAll() : QByteArray();
}
bool validId(const QString &id) {
    static const QRegularExpression re(QStringLiteral("^[A-Za-z0-9_-]{1,128}$")); return re.match(id).hasMatch();
}
bool validSnapshot(const QString &name) {
    static const QRegularExpression re(QStringLiteral("^[0-9a-f]{64}\\.svg$")); return re.match(name).hasMatch();
}
}

struct SessionRowCopy {
    std::unique_ptr<Document> document;
    QString path, recovery;
    bool dirty = false;
    bool fromSnapshot = false;   // loaded from its verified blob, not a newer recovery copy
    QByteArray fingerprint;
    quint64 revision = 0;
};
struct SessionRestoreWork {
    QByteArray manifest;
    QString failure;
    QMap<int, std::shared_ptr<SessionRowCopy>> rows;
    std::atomic_bool cancelled{false};
};
namespace {
std::shared_ptr<SessionRowCopy> readSessionRow(const QJsonObject &row, const QString &directory, const QDateTime &manifestModified) {
    auto result = std::make_shared<SessionRowCopy>();
    QString path = row.value("path").toString();
    const QString snapshot = row.value("snapshot").toString();
    auto doc = std::make_unique<Document>(); QString errorText;
    doc->filePath = path; doc->assetBaseDir = row.value(QStringLiteral("baseDir")).toString();
    const QByteArray svg = readBytes(directory + QStringLiteral("/snapshots/") + snapshot);
    bool loaded = QString::fromLatin1(QCryptographicHash::hash(svg, QCryptographicHash::Sha256).toHex()) + QStringLiteral(".svg") == snapshot && doc->fromSvg(svg, &errorText);
    bool dirty = row.value(QStringLiteral("dirty")).toBool();
    QByteArray fingerprint = QByteArray::fromHex(row.value(QStringLiteral("diskFingerprint")).toString().toLatin1());
    QString recovery = row.value(QStringLiteral("recoveryId")).toString();
    if (!validId(recovery)) recovery.clear();
    // Revision ordering survives coarse/equal timestamps. Legacy records retain
    // their timestamp fallback; metadata publication commits a recovery copy.
    bool checkpointNumber = false, recoveryNumber = false;
    result->revision = row.value("revision").toString().toULongLong(&checkpointNumber);
    const QString recoveryBase = Backend::recoveryDir() + QLatin1Char('/') + recovery;
    const auto meta = recovery.isEmpty() ? QJsonObject() : QJsonDocument::fromJson(readBytes(recoveryBase + QStringLiteral(".json"))).object();
    const auto recoveryRevision = meta.value("revision").toString().toULongLong(&recoveryNumber);
    const bool ordered = checkpointNumber && recoveryNumber && meta.value("documentId") == row.value("id");
    const bool newer = ordered ? recoveryRevision > result->revision
        : QFileInfo(recoveryBase + QStringLiteral(".json")).lastModified() > manifestModified;
    result->fromSnapshot = loaded;
    if (!recovery.isEmpty() && (!loaded || newer)) {
        const QString original = meta.value(QStringLiteral("path")).toString();
        if (meta.contains(QStringLiteral("path")) && (original.isEmpty() || QDir::isAbsolutePath(original))) {
            Document newer; newer.filePath = original; newer.assetBaseDir = original.isEmpty() ? row.value(QStringLiteral("baseDir")).toString() : QFileInfo(original).absolutePath();
            if (newer.fromSvg(readBytes(Backend::recoverySvgPath(recovery)), &errorText)) {
                doc->replaceWith(newer); path = original; loaded = true; dirty = true; result->fromSnapshot = false;
                if (ordered) result->revision = recoveryRevision;
                fingerprint = QByteArray::fromHex(meta.value(QStringLiteral("diskFingerprint")).toString().toLatin1());
            }
        }
    }
    if (loaded) result->document = std::move(doc);
    result->path = path; result->recovery = recovery; result->dirty = dirty; result->fingerprint = fingerprint;
    return result;
}
}

namespace SessionCopies {
bool retainUnrestored(const QString &directory, QSet<QString> &retained) {
    // A damaged manifest may not parse: every blob name it still mentions stays.
    static const QRegularExpression blob(QStringLiteral("[0-9a-f]{64}\\.svg"));
    for (const auto &info : QDir(directory).entryInfoList({QStringLiteral("unrestored-*.json")}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly) || file.size() > 256LL * 1024 * 1024) return false;
        const QString text = QString::fromLatin1(file.readAll());
        for (auto it = blob.globalMatch(text); it.hasNext();) retained.insert(it.next().captured());
    }
    return true;
}
int expireUnrestored(const QString &directory) {
    int removed = 0; const auto limit = QDateTime::currentDateTimeUtc().addDays(-unrestoredDays);
    for (const auto &info : QDir(directory).entryInfoList({QStringLiteral("unrestored-*.json")}, QDir::Files))
        if (info.lastModified().toUTC() < limit && QFile::remove(info.filePath())) ++removed;
    return removed;
}
}

void Backend::setSessionNotice(const QString &message) {
    if (message == m_sessionNotice) return;
    m_sessionNotice = message; emit sessionStateChanged();
}
void Backend::dismissSessionNotice() { setSessionNotice({}); }
QVariant Backend::documentUiState(const QString &key) const { return activeSession().uiState.value(key); }
void Backend::setDocumentUiState(const QString &key, const QVariant &value) {
    if (key != QLatin1String("illustrate") && key != QLatin1String("typography") && key != QLatin1String("canvas") && key != QLatin1String("layers") && key != QLatin1String("export") && key != QLatin1String("textDraft")) return;
    auto &session = activeSession();
    const QVariant plain = value.metaType() == QMetaType::fromType<QJSValue>() ? value.value<QJSValue>().toVariant() : value;
    if (key == QLatin1String("textDraft")) {
        const auto draft = plain.toMap();
        if (draft.contains(QStringLiteral("edits"))) {
            Node *node = m_doc->find(draft.value(QStringLiteral("id")).toString());
            Node *head = node && node->type == NodeType::Text ? textHead(node) : nullptr;
            TextData text = head ? head->text : TextData();
            if (!head || head->id != draft.value(QStringLiteral("storyId")).toString()
                || draft.value(QStringLiteral("edits")).metaType().id() != QMetaType::QVariantList
                || draft.value(QStringLiteral("baseText")).metaType().id() != QMetaType::QString
                || draft.value(QStringLiteral("text")).metaType().id() != QMetaType::QString
                || text.text != draft.value(QStringLiteral("baseText")).toString()
                || !text.applyTextEdits(draft.value(QStringLiteral("edits")).toList()) || text.text != draft.value(QStringLiteral("text")).toString()) {
                setSessionNotice(QStringLiteral("The text draft no longer matches its source story.")); return;
            }
            const QString problem = TextLayout::characterScaleProblem(text);
            if (!problem.isEmpty()) { setSessionNotice(problem); return; }
        } else if (!draft.isEmpty()) {
            Node *node = m_doc->find(draft.value(QStringLiteral("id")).toString());
            Node *head = node && node->type == NodeType::Text ? textHead(node) : nullptr;
            if (head && head->text.usesReferencePointLayout()) {
                TextData text = head->text; text.replaceText(draft.value(QStringLiteral("text")).toString());
                const QString problem = TextLayout::characterScaleProblem(text);
                if (!problem.isEmpty()) { setSessionNotice(problem); return; }
            }
        }
    }
    if (session.uiState.value(key) == plain) return;
    session.uiState.insert(key, plain);
    if (key == QLatin1String("textDraft")) { session.snapshotDirty = true; ++session.snapshotRevision; }
    requestSessionSave();
}
void Backend::requestSessionSave() {
    if (m_windowManager) { m_windowManager->requestSave(); return; }
    if (m_sessionTimer && !m_sessionLoading && !m_sessionSaving && !m_sessionFinished) m_sessionTimer->start();
}

// Include live definition edits and the inline text draft in a checkpoint
// without committing the user's edit or changing their undo/selection state.
QString Backend::snapshotSvg(Document *doc) {
    std::unique_ptr<QScopedValueRollback<TextData>> textGuard;
    bool changedDraft = false;
    if (doc == m_doc) {
        const auto draft = activeSession().uiState.value(QStringLiteral("textDraft")).toMap();
        if (Node *node = doc->find(draft.value(QStringLiteral("id")).toString()); node && node->type == NodeType::Text) {
            Node *head = textHead(node);
            changedDraft = head->text.text != draft.value(QStringLiteral("text")).toString();
            textGuard = std::make_unique<QScopedValueRollback<TextData>>(head->text);
            if (draft.contains(QStringLiteral("edits"))) {
                TextData text = head->text;
                if (head->id == draft.value(QStringLiteral("storyId")).toString()
                    && text.text == draft.value(QStringLiteral("baseText")).toString()
                    && text.applyTextEdits(draft.value(QStringLiteral("edits")).toList())
                    && text.text == draft.value(QStringLiteral("text")).toString()) {
                    const QString problem = TextLayout::characterScaleProblem(text);
                    if (!problem.isEmpty()) { setSessionNotice(problem); return {}; }
                    changedDraft = text != head->text; head->text = std::move(text);
                }
                else { changedDraft = false; setSessionNotice(QStringLiteral("The text draft no longer matches its source story.")); }
            } else {
                TextData text = head->text; text.replaceText(draft.value(QStringLiteral("text")).toString());
                const QString problem = TextLayout::characterScaleProblem(text);
                if (!problem.isEmpty()) { setSessionNotice(problem); return {}; }
                head->text = std::move(text);
            }
        }
    }
    if (doc != m_doc || !doc->isolating() || (doc->undoStack()->index() == 0 && !changedDraft)) return doc->toSvg();
    auto holder = std::make_shared<Node>(NodeType::Group);
    if (const Node *layer = doc->root()->child(0)) for (const auto &child : layer->children) holder->appendChild(child->clone());
    holder->owner = doc;
    if (!m_editSymbol.isEmpty() && m_editSymbolsBefore.contains(m_editSymbol)) {
        QScopedValueRollback<QMap<QString, SymbolDef>> guard(doc->symbols);
        auto def = m_editSymbolsBefore.value(m_editSymbol); holder->name = def.name(); def.content = holder;
        doc->symbols.insert(m_editSymbol, def); return doc->toSvg();
    }
    if (!m_editPattern.isEmpty() && m_editPatternsBefore.contains(m_editPattern)) {
        QScopedValueRollback<QMap<QString, PatternDef>> guard(doc->patterns);
        auto def = m_editPatternsBefore.value(m_editPattern); holder->transform = def.content->transform; def.content = holder;
        doc->patterns.insert(m_editPattern, def); return doc->toSvg();
    }
    if (!m_editClip.isEmpty() && m_editClipsBefore.contains(m_editClipRef)) {
        QScopedValueRollback<QMap<QString, ClipDef>> guard(doc->clips);
        auto def = m_editClipsBefore.value(m_editClipRef); holder->transform = def.content->transform; def.content = holder;
        doc->clips.insert(m_editClipRef, def); return doc->toSvg();
    }
    return doc->toSvg();
}

bool Backend::prepareSessionStorage(const QString &directory) {
    if (m_documents.size() != 1 || dirty() || activeSession().initialSvg.isEmpty() || m_doc->toSvg() != activeSession().initialSvg) {
        setSessionNotice(tr("Session restore must start before opening or editing documents.")); return false;
    }
    m_sessionDir = directory.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/session") : directory;
    if (!QDir().mkpath(m_sessionDir + QStringLiteral("/snapshots"))) { setSessionNotice(tr("Session restore could not create its storage folder.")); return false; }
    if (m_sessionLock) return true;
    auto lock = std::make_unique<QLockFile>(m_sessionDir + QStringLiteral("/session.lock")); lock->setStaleLockTime(0);
    if (!lock->tryLock(0)) { setSessionNotice(tr("Another window owns the saved session. This window still creates recovery copies, but cannot keep tabs for the next launch.")); return false; }
    m_sessionLock = std::move(lock);
    return true;
}

struct SessionDiscardWork {
    std::atomic_bool cancelled{false};
    QMap<QString, QVariantMap> rows;
    QString failure;
};

void Backend::stopSessionRestore() {
    if (m_discardThread) {
        if (m_discardWork) m_discardWork->cancelled = true;
        m_discardThread->disconnect(this); m_discardThread->requestInterruption();
        m_discardThread->wait(); delete m_discardThread; m_discardThread = nullptr;
    }
    m_discardWork.reset();
    if (m_sessionRestoreThread) {
        if (m_sessionRestoreWork) m_sessionRestoreWork->cancelled = true;
        m_sessionRestoreThread->disconnect(this); m_sessionRestoreThread->requestInterruption();
        m_sessionRestoreThread->wait(); delete m_sessionRestoreThread; m_sessionRestoreThread = nullptr;
    }
    m_sessionRestoreWork.reset();
}
bool Backend::prepareSessionRestore(const QString &directory, const std::function<void(bool)> &ready) {
    if (m_sessionRestoreThread || !prepareSessionStorage(directory)) return false;
    auto work = std::make_shared<SessionRestoreWork>(); m_sessionRestoreWork = work;
    const auto folder = m_sessionDir; auto *gui = thread();
    m_sessionRestoreThread = QThread::create([work, folder, gui] {
        try {
            const auto manifest = folder + "/session.json";
            work->manifest = readBytes(manifest);
            const auto saved = QJsonDocument::fromJson(work->manifest).object();
            const auto modified = QFileInfo(manifest).lastModified();
            const int version = saved.value("version").toInt();
            int index = 0;
            if (version >= 1 && version <= 3) for (const auto &value : saved.value("documents").toArray()) {
                if (QThread::currentThread()->isInterruptionRequested()) break;
                const auto rowIndex = index++;
                const auto row = value.toObject(); const auto id = row.value("id").toString();
                const auto path = row.value("path").toString();
                if (!validId(id) || !validSnapshot(row.value("snapshot").toString())
                    || (!path.isEmpty() && !QDir::isAbsolutePath(path))) continue;
                // One slow or oversized tab is reported on its own; the others
                // still restore and the session stays enabled.
                try {
                    ReadBudget budget(&work->cancelled, 300000);
                    work->rows.insert(rowIndex, readSessionRow(row, folder, modified));
                } catch (const std::exception &) { work->rows.insert(rowIndex, std::make_shared<SessionRowCopy>()); }
            }
        } catch (const std::exception &error) { work->failure = QString::fromUtf8(error.what()); }
        // Transfer QObject ownership from its current thread before handing
        // private trees to the UI. Live documents never enter this worker.
        for (const auto &row : work->rows) if (row->document) row->document->moveToThread(gui);
    });
    connect(m_sessionRestoreThread, &QThread::finished, this, [this, work, ready] {
        auto *worker = m_sessionRestoreThread; m_sessionRestoreThread = nullptr; worker->deleteLater();
        const bool unchanged = work->manifest == readBytes(m_sessionDir + "/session.json");
        if (!unchanged && work->failure.isEmpty()) work->failure = tr("The saved session changed while restoring. Its files have been preserved; restart to try again.");
        if (!work->failure.isEmpty()) { setSessionNotice(work->failure); m_sessionLock.reset(); }
        // QML's documentBusy binding uses nativeChanged. Release that guard
        // before the completion callback opens command-line documents. Keep
        // openingChanged last so a diagnostic capture waits for any resulting import.
        emit nativeChanged();
        ready(work->failure.isEmpty());
        m_sessionRestoreWork.reset();
        emit openingChanged(); emit nativeChanged();
    });
    m_nativeProgress = {{"message", tr("Restoring your open documents…")}};
    m_sessionRestoreThread->start(); emit openingChanged(); emit nativeChanged(); return true;
}

bool Backend::startSession(const QString &directory) {
    if (m_sessionRestoreThread) return false;
    if (sessionEnabled() && !m_sessionRestoreWork) return true;
    if (!prepareSessionStorage(directory)) return false;
    QScopedValueRollback<bool> loading(m_sessionLoading, true);
    const QString manifest = m_sessionDir + QStringLiteral("/session.json");
    const QByteArray bytes = m_sessionRestoreWork ? m_sessionRestoreWork->manifest : readBytes(manifest);
    QJsonParseError parseError; const auto saved = QJsonDocument::fromJson(bytes, &parseError);
    // Blobs of earlier damaged restores stay while their copy is kept (see
    // SessionCopies); only a restore damaged in this run keeps every blob.
    m_preserveSessionCopies = false;
    if (const int expired = SessionCopies::expireUnrestored(m_sessionDir))
        setSessionNotice(tr("Removed %n unrestored session copy(s) older than %1 days.", "", expired).arg(SessionCopies::unrestoredDays));
    if (QFileInfo::exists(manifest) && bytes.isEmpty()) {
        m_sessionLock.reset(); setSessionNotice(tr("The saved session could not be read. It has been left intact.")); return false;
    }
    if (!bytes.isEmpty() && saved.isObject() && (saved.object().value(QStringLiteral("version")).toInt() < 1 || saved.object().value(QStringLiteral("version")).toInt() > 3)) {
        m_sessionLock.reset(); setSessionNotice(tr("The saved session uses an unsupported format. It has been left intact.")); return false;
    }
    QList<std::shared_ptr<DocumentSession>> restored;
    QStringList issues; QSet<QString> ids, paths; int rowIndex = 0;
    if (!bytes.isEmpty() && (parseError.error != QJsonParseError::NoError || !saved.isObject() || !saved.object().value(QStringLiteral("documents")).isArray())) issues << tr("The saved tab list is damaged.");
    else for (const auto &value : saved.object().value(QStringLiteral("documents")).toArray()) {
        const auto index = rowIndex++;
        const auto row = value.toObject(); const QString id = row.value(QStringLiteral("id")).toString();
        QString path = row.value(QStringLiteral("path")).toString();
        const QString snapshot = row.value(QStringLiteral("snapshot")).toString();
        if (!validId(id) || ids.contains(id) || !validSnapshot(snapshot) || (!path.isEmpty() && !QDir::isAbsolutePath(path))) { issues << tr("A saved tab has invalid metadata."); continue; }
        auto prepared = m_sessionRestoreWork ? m_sessionRestoreWork->rows.value(index) : nullptr;
        if (!prepared) prepared = readSessionRow(row, m_sessionDir, QFileInfo(manifest).lastModified());
        auto doc = std::move(prepared->document); const bool loaded = bool(doc);
        path = prepared->path; const QString recovery = prepared->recovery;
        bool dirty = prepared->dirty; const QByteArray fingerprint = prepared->fingerprint;
        if (!loaded) { issues << tr("Could not restore %1.").arg(row.value(QStringLiteral("name")).toString()); continue; }
        doc->diskFingerprint = fingerprint;
        const QString identity = path.isEmpty() ? QString() : QFileInfo(path).exists() ? QFileInfo(path).canonicalFilePath() : QDir::cleanPath(path);
        if (!identity.isEmpty() && paths.contains(identity)) { doc->filePath.clear(); dirty = true; }
        else if (!identity.isEmpty()) paths.insert(identity);
        if (dirty) doc->markDirty();
        auto session = makeSession(doc.release()); session->id = id; ids.insert(id);
        session->snapshotRevision = prepared->revision;
        // The verified blob already is this tab's checkpoint: the next session
        // write, and quit, need not wait for it to be serialised again.
        if (prepared->fromSnapshot && QFileInfo::exists(m_sessionDir + QStringLiteral("/snapshots/") + snapshot)) { session->snapshotFile = snapshot; session->snapshotDirty = false; }
        session->name = row.value(QStringLiteral("name")).toString(); if (session->name.isEmpty()) session->name = tr("Untitled");
        session->uiState = row.value(QStringLiteral("ui")).toObject().toVariantMap(); session->uiState.remove(QStringLiteral("textDraft"));
        for (const auto &selected : row.value(QStringLiteral("selection")).toArray()) session->selection << selected.toString();
        session->proof = row.value(QStringLiteral("proof")).toString(QStringLiteral("off"));
        if (session->proof != QLatin1String("gray") && session->proof != QLatin1String("srgb")) session->proof = QStringLiteral("off");
        session->outline = row.value(QStringLiteral("outline")).toBool(); session->gamut = row.value(QStringLiteral("gamut")).toBool();
        const QString tool = row.value(QStringLiteral("tool")).toString();
        if (validSessionTool(tool)) session->tool = tool;
        const QString layer = row.value(QStringLiteral("layer")).toString();
        if (const Node *node = session->doc->find(layer); node && node->type == NodeType::Layer) session->doc->activeLayerId = layer;
        session->recoveryId = recovery;
        if (session->recoveryId.isEmpty() && dirty) session->recoveryId = id;
        session->importedFrom = row.value(QStringLiteral("importedFrom")).toString().left(4096);
        const auto assets = row.value(QStringLiteral("assets")).toObject();
        for (auto it = assets.begin(); it != assets.end(); ++it) session->assetAccepted.insert(it.key(), QByteArray::fromHex(it.value().toString().toLatin1()));
        restored << session;
    }
    if (!issues.isEmpty()) {
        const QString backup = m_sessionDir + QStringLiteral("/unrestored-") + QUuid::createUuid().toString(QUuid::WithoutBraces) + QStringLiteral(".json");
        if (!atomicWrite(backup, bytes)) { for (const auto &session : restored) delete session->doc; m_sessionLock.reset(); setSessionNotice(tr("The saved session is damaged and could not be backed up. It has been left intact.")); return false; }
        m_preserveSessionCopies = true;
        setSessionNotice(issues.join(QLatin1Char(' ')) + tr(" Saved copies remain in %1.").arg(m_sessionDir));
    }
    if (!restored.isEmpty()) {
        const auto previous = m_documents; m_documents = restored;
        const QString active = saved.object().value(QStringLiteral("active")).toString(); m_doc = restored.first()->doc;
        for (const auto &session : restored) { session->doc->setParent(this); hookDocument(session->doc); if (session->id == active) m_doc = session->doc; }
        restoreDocumentState();
        for (const auto &session : previous) { emit documentClosed(session->id); delete session->doc; }
        if (m_sessionRestoreWork) scheduleExternalScan(true); else scanExternalFiles(true);
        scanRecovery(); emit documentsChanged();
        if (m_sessionNotice.isEmpty() && externalIssueCount() > 0) setSessionNotice(tr("Session restored. Some files changed or are missing; use Files & Linked Resources to review them."));
    }
    m_untitledNumber = std::max(m_untitledNumber, saved.object().value(QStringLiteral("untitledNumber")).toInt());
    m_sessionTimer = new QTimer(this); m_sessionTimer->setSingleShot(true); m_sessionTimer->setInterval(1000);
    connect(m_sessionTimer, &QTimer::timeout, this, [this] { if (sessionSnapshotsReady()) saveSessionNow(); else requestBackgroundSave(false); });
    connect(this, &Backend::documentsChanged, this, &Backend::requestSessionSave);
    connect(this, &Backend::selectionChanged, this, &Backend::requestSessionSave);
    connect(this, &Backend::viewChanged, this, &Backend::requestSessionSave);
    connect(this, &Backend::toolChanged, this, &Backend::requestSessionSave);
    connect(this, &Backend::structureChanged, this, &Backend::requestSessionSave);
    connect(this, &Backend::scriptRunningChanged, this, &Backend::requestSessionSave);
    connect(this, &Backend::exportQueueChanged, this, &Backend::requestSessionSave);
    emit sessionStateChanged(); return true;
}

QJsonArray Backend::sessionRows(bool &ok, const QStringList &excluded, const QStringList &discarded) {
    ok = false; storeDocumentState(); QJsonArray rows;
    for (const auto &session : m_documents) {
        if (excluded.contains(session->id)) continue;
        Document *doc = session->doc; Document saved;
        const bool discard = discarded.contains(session->id);
        const auto prepared = m_discardRows.value(session->id);
        const bool preparedDiscard = discard && m_discardRows.contains(session->id) && prepared.value("path").toString() == doc->filePath;
        if (discard) {
            if (doc->filePath.isEmpty()) continue;
            if (preparedDiscard) {
                saved.filePath = prepared.value("path").toString(); saved.activeLayerId = prepared.value("layer").toString();
                saved.assetBaseDir = prepared.value("baseDir").toString();
                saved.diskFingerprint = QByteArray::fromHex(prepared.value("diskFingerprint").toByteArray());
            } else if (!saved.load(doc->filePath)) continue;
            doc = &saved;
        }
        QString snapshot = preparedDiscard ? prepared.value("snapshot").toString() : discard ? QString() : session->snapshotFile;
        if (preparedDiscard && (!validSnapshot(snapshot) || !QFileInfo::exists(m_sessionDir + "/snapshots/" + snapshot))) return {};
        if ((discard && !preparedDiscard) || (!discard && session->snapshotDirty) || !validSnapshot(snapshot) || !QFileInfo::exists(m_sessionDir + QStringLiteral("/snapshots/") + snapshot)) {
            const QByteArray svg = snapshotSvg(doc).toUtf8();
            if (svg.isEmpty()) return {};
            snapshot = QString::fromLatin1(QCryptographicHash::hash(svg, QCryptographicHash::Sha256).toHex()) + QStringLiteral(".svg");
            if (!atomicWrite(m_sessionDir + QStringLiteral("/snapshots/") + snapshot, svg)) return {};
            if (!discard) { session->snapshotFile = snapshot; session->snapshotDirty = false; }
        }
        auto ui = session->uiState; const auto draft = ui.take(QStringLiteral("textDraft")).toMap();
        bool changedDraft = false;
        if (!discard && doc == m_doc) if (Node *node = doc->find(draft.value(QStringLiteral("id")).toString()); node && node->type == NodeType::Text) {
            const Node *head = textHead(node);
            changedDraft = head->text.text != draft.value(QStringLiteral("text")).toString();
            if (draft.contains(QStringLiteral("edits"))) {
                TextData text = head->text;
                changedDraft = head->id == draft.value(QStringLiteral("storyId")).toString()
                    && text.text == draft.value(QStringLiteral("baseText")).toString()
                    && text.applyTextEdits(draft.value(QStringLiteral("edits")).toList())
                    && text.text == draft.value(QStringLiteral("text")).toString()
                    && TextLayout::characterScaleProblem(text).isEmpty() && text != head->text;
            }
        }
        const bool dirty = !discard && (doc->isDirty() || changedDraft);
        QJsonObject assets; for (auto it = session->assetAccepted.cbegin(); it != session->assetAccepted.cend(); ++it) assets.insert(it.key(), QString::fromLatin1(it.value().toHex()));
        rows << QJsonObject{{"id", session->id}, {"revision", QString::number(session->snapshotRevision)}, {"name", doc->filePath.isEmpty() ? session->name : doc->title()}, {"path", doc->filePath}, {"snapshot", snapshot}, {"dirty", dirty},
            {"baseDir", doc->filePath.isEmpty() ? doc->resourceBaseDir() : QFileInfo(doc->filePath).absolutePath()},
            {"diskFingerprint", QString::fromLatin1((discard || session->diskAccepted.isEmpty() ? doc->diskFingerprint : session->diskAccepted).toHex())},
            {"recoveryId", discard ? QString() : session->recoveryId}, {"ui", QJsonObject::fromVariantMap(ui)},
            {"selection", QJsonArray::fromStringList(session->selection)}, {"layer", doc->activeLayerId},
            {"proof", session->proof}, {"outline", session->outline}, {"gamut", session->gamut}, {"tool", session->tool}, {"assets", assets},
            {"importedFrom", session->importedFrom}};   // a copy must not replace the opened file after a restart either
    }
    ok = true; return rows;
}

bool Backend::writeSession(const QStringList &excluded, const QStringList &discarded, const QString &activeId) {
    if (!excluded.isEmpty() || !discarded.isEmpty()) invalidateBackgroundSave();
    if (m_windowManager) return m_windowManager->saveSession(this, excluded, discarded, activeId);
    if (!sessionEnabled() || m_sessionLoading || m_sessionFinished) return true;
    if (m_sessionSaving || scriptRunning() || exportRunning()) return false;
    QScopedValueRollback<bool> saving(m_sessionSaving, true);
    auto fail = [this] {
        const QString message = tr("Could not save the session. The previous checkpoint is intact. Check free space and folder permissions, then try again.");
        setSessionNotice(message); emit error(message); return false;
    };
    bool ok = false; QJsonArray rows = sessionRows(ok, excluded, discarded);
    if (!ok) return fail();
    QSet<QString> retained;
    for (const auto &row : rows) retained.insert(row.toObject().value("snapshot").toString());
    QString active = activeId.isEmpty() ? activeDocumentId() : activeId;
    bool found = false; for (const auto &row : rows) if (row.toObject().value(QStringLiteral("id")).toString() == active) found = true;
    if (!found) active = rows.isEmpty() ? QString() : rows.first().toObject().value(QStringLiteral("id")).toString();
    const QJsonObject manifest{{"version", 1}, {"untitledNumber", m_untitledNumber}, {"active", active}, {"documents", rows}, {"savedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)}};
    if (!atomicWrite(m_sessionDir + QStringLiteral("/session.json"), QJsonDocument(manifest).toJson(QJsonDocument::Compact))) return fail();
    // Only retire blobs after the replacement manifest is committed. Damaged
    // restore attempts retain their original manifest and every available blob.
    for (const auto &copy : m_discardRows) retained.insert(copy.value("snapshot").toString());
    if (!m_preserveSessionCopies && !m_discardThread && SessionCopies::retainUnrestored(m_sessionDir, retained)) {
        const QDir snapshots(m_sessionDir + QStringLiteral("/snapshots"));
        for (const auto &file : snapshots.entryList({QStringLiteral("*.svg")}, QDir::Files)) if (validSnapshot(file) && !retained.contains(file)) QFile::remove(snapshots.filePath(file));
    }
    return true;
}
bool Backend::saveSessionNow() {
    if (Scripting::rejectOperation(this, tr("Save session"))) return false;
    return writeSession();
}
bool Backend::prepareSessionCheckpoint(const QStringList &discarded) {
    if (!documentOperationAllowed(tr("Prepare session")) || editing() || m_discardThread) return false;
    m_discardRows.clear(); m_discardFailure.clear();
    QMap<QString, QString> inputs;
    for (const auto &s : m_documents) if (discarded.contains(s->id)) inputs.insert(s->id, s->doc->filePath);
    if (!inputs.isEmpty() && sessionEnabled()) {
        auto work = std::make_shared<SessionDiscardWork>(); m_discardWork = work;
        const auto folder = m_sessionDir;
        m_discardThread = QThread::create([work, inputs, folder] {
            try {
                ReadBudget budget(&work->cancelled, 300000);
                for (auto it = inputs.cbegin(); it != inputs.cend(); ++it) {
                    ReadBudget::checkpoint();
                    if (it.value().isEmpty()) { work->rows.insert(it.key(), {}); continue; }
                    Document saved; QString failure;
                    if (!saved.load(it.value(), &failure)) { work->failure = tr("Cannot preserve the saved disk copy: %1").arg(failure); return; }
                    const auto bytes = saved.toSvg().toUtf8(); ReadBudget::checkpoint();
                    const auto snapshot = QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()) + ".svg";
                    if (!atomicWrite(folder + "/snapshots/" + snapshot, bytes)) { work->failure = tr("Could not prepare the saved disk copy. Your open work is intact."); return; }
                    work->rows.insert(it.key(), {{"path", saved.filePath}, {"baseDir", saved.resourceBaseDir()}, {"layer", saved.activeLayerId},
                        {"diskFingerprint", QString::fromLatin1(saved.diskFingerprint.toHex())}, {"snapshot", snapshot}});
                }
            } catch (const std::exception &e) { work->failure = QString::fromUtf8(e.what()); }
        });
        connect(m_discardThread, &QThread::finished, this, [this, work] {
            auto *thread = m_discardThread; m_discardThread = nullptr; thread->deleteLater();
            m_discardRows = work->rows; m_discardFailure = work->failure; m_discardWork.reset();
        });
        m_discardThread->start(QThread::LowPriority);
    }
    QList<QPointer<Backend>> peers;
    for (auto *peer : documentPeers()) {
        peers << peer;
        if (!peer->sessionSnapshotsReady()) peer->requestBackgroundSave(false);
    }
    // Poll after worker completion handlers have scheduled their next document.
    // A direct backgroundSaveChanged callback observes a temporary idle gap.
    auto *timer = new QTimer(this); m_checkpointTimer = timer; timer->setInterval(25);
    auto elapsed = std::make_shared<QElapsedTimer>(); elapsed->start();
    connect(timer, &QTimer::timeout, this, [this, timer, peers, elapsed] {
        bool ready = !m_discardThread; QString failure = m_discardFailure;
        for (const auto &peer : peers) {
            if (!peer) { failure = tr("A window changed while preparing the session. Try again."); break; }
            if (!peer->sessionSnapshotsReady()) {
                ready = false;
                if (!peer->backgroundSaving()) { failure = peer->autosaveStatus(); break; }
            }
        }
        if (!ready && failure.isEmpty() && elapsed->elapsed() < 60000) return;
        if (!ready && failure.isEmpty()) failure = tr("The session copy is taking too long. Your documents remain open; try again after background saving finishes.");
        m_checkpointTimer = nullptr; timer->stop(); timer->deleteLater();
        emit sessionCheckpointReady(ready && failure.isEmpty(), failure);
    });
    setStatus(tr("Preparing the session copy…")); timer->start(); return true;
}

bool Backend::finishSession(const QStringList &discarded, const QString &activeId) {
    if (!documentOperationAllowed(tr("Keep session"))) return false;
    if (m_windowManager) return m_windowManager->finishWindow(this, discarded, activeId);
    if (!sessionEnabled()) { discardAllDocumentRecovery(); return true; }
    if (!writeSession({}, discarded, activeId)) return false;
    m_sessionFinished = true; m_sessionTimer->stop(); m_autosaveTimer->stop();
    for (const auto &session : m_documents) if (discarded.contains(session->id) && !session->recoveryId.isEmpty()) {
        QFile::remove(recoveryDir() + QLatin1Char('/') + session->recoveryId + QStringLiteral(".svg"));
        QFile::remove(recoveryDir() + QLatin1Char('/') + session->recoveryId + QStringLiteral(".json")); session->recoveryId.clear();
    }
    m_recoveryId = activeSession().recoveryId;
    return true;
}
