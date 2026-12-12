#include "windowmanager.h"
#include "portalfiledialog.h"
#include "agentcli.h"
#include "backend.h"
#include "canvasitem.h"
#include "historymodel.h"
#include "objectmodel.h"
#include "macrorecorder.h"
#include "scripting.h"
#include "uigraphics.h"
#include <QDir>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJSValue>
#include <QLockFile>
#include <QLocalServer>
#include <QLocalSocket>
#include <QCryptographicHash>
#include <QStandardPaths>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QMouseEvent>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopedValueRollback>
#include <QScreen>
#include <QUuid>
#include <algorithm>

struct WindowManager::Window {
    QString id;
    std::unique_ptr<Backend> backend;
    std::unique_ptr<QQmlApplicationEngine> engine;
    QPointer<QQuickWindow> window;
    QJsonArray parked;
    QJsonObject state;
};
namespace {
bool writeAtomic(const QString &path, const QByteArray &data) {
    QSaveFile file(path); return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
}
QString fileIdentity(const QString &path) {
    const QFileInfo fi(path); return fi.exists() ? fi.canonicalFilePath() : fi.absoluteFilePath();
}
QString desktopEndpoint() {
    const auto profile = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation).toUtf8();
    const auto runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (runtime.isEmpty()) return {};   // no usable XDG_RUNTIME_DIR: nothing can be reached or listened on
    return runtime + "/omavector-" + QString::fromLatin1(QCryptographicHash::hash(profile, QCryptographicHash::Sha256).toHex().left(24));
}
void activateWindow(QQuickWindow *window) {
    if (window->visibility() == QWindow::Minimized) window->showNormal();
    if (QGuiApplication::platformName() != "offscreen" && QGuiApplication::platformName() != "minimal") window->raise();
    window->requestActivate();
}
bool safeId(const QString &id) {
    static const QRegularExpression re(QStringLiteral("^[A-Za-z0-9_-]{1,128}$")); return re.match(id).hasMatch();
}
}
QString WindowManager::launchEndpoint() { return desktopEndpoint(); }
int WindowManager::forwardLaunch(const QStringList &paths) {
    if (desktopEndpoint().isEmpty()) return 0;
    QLocalSocket socket; socket.connectToServer(desktopEndpoint());
    if (!socket.waitForConnected(300)) return 0;
    QStringList absolute; for (const auto &path : paths) absolute << QFileInfo(path).absoluteFilePath();
    const QByteArray request = QJsonDocument(QJsonObject{{"version", 1}, {"paths", QJsonArray::fromStringList(absolute)}}).toJson(QJsonDocument::Compact) + '\n';
    if (request.size() > 65536 || socket.write(request) != request.size()) return 2;
    if (socket.bytesToWrite() && !socket.waitForBytesWritten(3000)) return 2;
    if (!socket.bytesAvailable() && !socket.waitForReadyRead(5000)) return 2;
    const auto reply = socket.readLine().trimmed();
    return reply == "ok" || reply == "queued" ? 1 : 2;
}
bool WindowManager::launchBusy() const {
    if (m_loading || busy() || (m_agentServer && m_agentServer->busy())) return true;
    auto *active = entry(m_activeWindow); Backend *b = active && active->backend && !active->backend->m_sessionFinished ? active->backend.get() : backends().value(0);
    return !b || !canChange(b);
}
void WindowManager::openPendingLaunches() {
    while (!m_pendingLaunches.isEmpty() && !m_quitting && !m_destroying && !launchBusy()) {
        const QStringList paths = m_pendingLaunches.takeFirst();
        if (!(paths.isEmpty() ? createWindow() != nullptr : openPaths(paths))) qWarning() << "Could not open a queued launch:" << paths;
    }
    if (m_pendingLaunches.isEmpty()) m_launchTimer.stop();
}
bool WindowManager::listenForLaunches() {
    // The profile's session lock establishes that any old endpoint is stale.
    // While a restore runs, the primary window still holds that lock itself.
    const bool locked = sessionEnabled() || (m_loading && !backends().isEmpty() && backends().first()->sessionEnabled());
    if (!locked) return false;
    if (desktopEndpoint().isEmpty()) {
        qWarning("No usable runtime directory (XDG_RUNTIME_DIR): other launches and the omavector CLI cannot reach this desktop.");
        return false;
    }
    if (sessionEnabled() && !m_agentServer) {
        m_agentServer = std::make_unique<AgentServer>(this);
        if (!m_agentServer->listen()) qWarning().noquote() << QStringLiteral("Could not start the local CLI endpoint at %1: %2").arg(AgentCli::endpoint(), m_agentServer->errorString());
    }
    if (!m_pendingLaunches.isEmpty()) m_launchTimer.start();
    if (m_server) return true;
    m_server = std::make_unique<QLocalServer>(); m_server->setSocketOptions(QLocalServer::UserAccessOption);
    QLocalServer::removeServer(desktopEndpoint());
    if (!m_server->listen(desktopEndpoint())) { m_server.reset(); return false; }
    connect(m_server.get(), &QLocalServer::newConnection, this, [this] {
        while (auto *socket = m_server->nextPendingConnection()) {
            auto bytes = std::make_shared<QByteArray>();
            auto receive = [this, socket, bytes] {
                if (socket->property("handled").toBool()) return;
                *bytes += socket->readAll();
                if (bytes->size() > 65536) { socket->disconnectFromServer(); return; }
                if (!bytes->contains('\n')) return;
                socket->setProperty("handled", true);
                const auto request = QJsonDocument::fromJson(bytes->left(bytes->indexOf('\n'))).object();
                bool valid = request.value("version").toInt() == 1 && request.value("paths").isArray();
                const auto array = request.value("paths").toArray(); QStringList paths;
                valid = valid && array.size() <= 256;
                for (const auto &value : array) { const QString path = value.toString(); if (path.isEmpty() || !QDir::isAbsolutePath(path)) valid = false; paths << path; }
                // A busy desktop (restoring, a modal edit, an operation or a
                // live CLI request) queues the launch and opens it when free.
                bool ok = false, queued = false;
                if (valid && !m_quitting && (launchBusy() || !m_pendingLaunches.isEmpty())) {
                    if (m_pendingLaunches.size() < 64) { m_pendingLaunches << paths; queued = true; m_launchTimer.start(); }
                } else if (valid && !m_quitting) ok = paths.isEmpty() ? createWindow() != nullptr : openPaths(paths);
                socket->write(ok ? "ok\n" : queued ? "queued\n" : "error\n"); socket->flush(); socket->disconnectFromServer();
            };
            connect(socket, &QLocalSocket::readyRead, this, receive);
            connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
            QTimer::singleShot(5000, socket, [socket] { socket->disconnectFromServer(); });
            if (socket->bytesAvailable()) receive();
        }
    });
    return true;
}
bool WindowManager::openPaths(const QStringList &paths) {
    if (m_quitting || busy()) return false;
    if (m_createUi) {
        auto *active = entry(m_activeWindow); Backend *b = active && active->backend && !active->backend->m_sessionFinished ? active->backend.get() : backends().value(0);
        return b && canChange(b) && b->openPathsAsync(paths);
    }
    bool ok = true;
    for (const auto &path : paths) {
        auto *active = entry(m_activeWindow); Backend *b = active && active->backend && !active->backend->m_sessionFinished ? active->backend.get() : backends().value(0);
        if (!b || !canChange(b) || !b->openPath(path)) ok = false;
    }
    return ok;
}

namespace {
// The front-most text item under a window position. An open dialog or menu
// covers what lies behind it.
QQuickItem *textFieldAt(QQuickWindow *window, QPointF at) {
    QQuickItem *root = window->contentItem(), *found = nullptr;
    for (QQuickItem *child : root->childItems()) {
        if (!child->inherits("QQuickOverlay")) continue;
        const auto popups = child->childItems();
        for (auto it = popups.crbegin(); it != popups.crend(); ++it)
            if ((*it)->isVisible() && (*it)->contains((*it)->mapFromScene(at))) { root = *it; break; }
    }
    std::function<void(QQuickItem *)> visit = [&](QQuickItem *item) {
        if (!item->isVisible() || !item->isEnabled() || item->opacity() <= 0) return;
        const bool inside = item->contains(item->mapFromScene(at));
        if (!inside && item->clip()) return;
        if (inside && (item->inherits("QQuickTextInput") || item->inherits("QQuickTextEdit"))) found = item;
        for (QQuickItem *child : item->childItems()) visit(child);
    };
    visit(root);
    return found;
}
}

bool WindowManager::eventFilter(QObject *object, QEvent *event) {
    if (event->type() == QEvent::MouseButtonPress) {
        auto *mouse = static_cast<QMouseEvent *>(event);
        auto *window = qobject_cast<QQuickWindow *>(object);
        if (window && mouse->button() == Qt::RightButton && window->metaObject()->indexOfMethod("showTextMenu(QVariant,QVariant,QVariant)") >= 0) {
            if (QQuickItem *field = textFieldAt(window, mouse->position())) {
                QMetaObject::invokeMethod(window, "showTextMenu", Q_ARG(QVariant, QVariant::fromValue(field)), Q_ARG(QVariant, mouse->position().x()), Q_ARG(QVariant, mouse->position().y()));
                return true;
            }
        }
    }
    return QObject::eventFilter(object, event);
}

WindowManager::WindowManager(bool createUi, QObject *parent) : QObject(parent), m_createUi(createUi) {
    if (createUi && qApp) qApp->installEventFilter(this);
    m_timer.setSingleShot(true); m_timer.setInterval(1000);
    m_launchTimer.setInterval(250);
    connect(&m_launchTimer, &QTimer::timeout, this, &WindowManager::openPendingLaunches);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        bool ready = true;
        for (auto *b : backends()) if (!b->sessionSnapshotsReady()) { ready = false; b->requestBackgroundSave(false); }
        if (ready) saveSession();
    });
}
WindowManager::~WindowManager() {
    m_destroying = true;
    m_agentServer.reset();
    // Destroy QML contexts while their backends and documents still exist.
    for (auto &w : m_windows) w->engine.reset();
    for (auto &w : m_windows) { if (w->backend) w->backend->m_windowManager = nullptr; w->backend.reset(); }
}
WindowManager::Window *WindowManager::entry(const Backend *b) const {
    for (const auto &w : m_windows) if (w->backend.get() == b) return w.get();
    return nullptr;
}
WindowManager::Window *WindowManager::entry(const QString &id) const {
    for (const auto &w : m_windows) if (w->id == id) return w.get();
    return nullptr;
}
QList<Backend *> WindowManager::backends() const {
    QList<Backend *> out; for (const auto &w : m_windows) if (w->backend && !w->backend->m_sessionFinished) out << w->backend.get(); return out;
}
QQuickWindow *WindowManager::windowFor(Backend *b) const { const auto *w = entry(b); return w ? w->window.data() : nullptr; }
QVariantList WindowManager::otherWindows(const Backend *b) const {
    QVariantList out;
    for (const auto &w : m_windows) if (w->backend && !w->backend->m_sessionFinished && w->backend.get() != b)
        out << QVariantMap{{"id", w->id}, {"title", tr("Window %1 — %2").arg(int(&w - m_windows.data()) + 1).arg(w->backend->title())}};
    return out;
}
void WindowManager::notifyWindows() {
    if (m_destroying) return;
    // Include popup overlays as well as the main controls: a reviewed window
    // must not accept further edits while another window awaits its decision.
    for (const auto &w : m_windows) if (w->window && w->backend && !w->backend->m_sessionFinished)
        w->window->contentItem()->setEnabled(!(m_agentServer && m_agentServer->busy()) && !(m_quitting && m_quitDiscarded.contains(w->id)));
    for (auto *b : backends()) emit b->windowsChanged();
}
Backend *WindowManager::createWindow(const QString &requestedId) {
    if (m_quitting) return nullptr;
    auto w = std::make_unique<Window>(); w->id = safeId(requestedId) && !entry(requestedId) ? requestedId : QUuid::createUuid().toString(QUuid::WithoutBraces);
    w->backend = std::make_unique<Backend>(); Backend *b = w->backend.get();
    if (!backends().isEmpty()) b->m_queue = backends().first()->m_queue;
    for (auto *peer : backends()) m_untitledNumber = std::max(m_untitledNumber, peer->m_untitledNumber);
    b->m_untitledNumber = ++m_untitledNumber; b->activeSession().name = tr("Untitled %1").arg(m_untitledNumber);
    b->m_windowManager = this; b->m_windowId = w->id; b->m_sessionDir = m_directory;
    if (m_createUi) {
        qmlRegisterType<VectorCanvas>("OmaVector.Canvas", 1, 0, "VectorCanvas");
        qmlRegisterType<CanvasRuler>("OmaVector.Canvas", 1, 0, "CanvasRuler");
        qmlRegisterType<GradientPreview>("OmaVector.Canvas", 1, 0, "GradientPreview");
        qmlRegisterType<PatternPreview>("OmaVector.Canvas", 1, 0, "PatternPreview");
        qmlRegisterType<SymbolPreview>("OmaVector.Canvas", 1, 0, "SymbolPreview");
        qmlRegisterType<TextOutlinePreview>("OmaVector.Canvas", 1, 0, "TextOutlinePreview");
        qmlRegisterType<PortalFileDialog>("OmaVector.System", 1, 0, "PortalFileDialog");
        w->engine = std::make_unique<QQmlApplicationEngine>(); auto *engine = w->engine.get();
        if (!m_graphics) m_graphics = std::make_unique<UiGraphics>();
        engine->addImportPath(QStringLiteral(":/qml"));
        engine->rootContext()->setContextProperty("graphics", m_graphics.get());
        engine->rootContext()->setContextProperty("backend", b);
        engine->rootContext()->setContextProperty("objects", b->objectModel());
        engine->rootContext()->setContextProperty("history", b->historyModel());
        connect(engine, &QQmlApplicationEngine::objectCreated, this, [this](QObject *object, const QUrl &) {
            if (auto *window = qobject_cast<QQuickWindow *>(object)) m_graphics->observe(window);
        });
        engine->load(QUrl(QStringLiteral("qrc:/Main.qml")));
        if (engine->rootObjects().isEmpty()) { b->m_windowManager = nullptr; return nullptr; }
        w->window = qobject_cast<QQuickWindow *>(engine->rootObjects().first());
        if (!w->window) { b->m_windowManager = nullptr; return nullptr; }
    }
    Window *raw = w.get(); m_windows.push_back(std::move(w));
    if (raw->window) {
        connect(raw->window, &QQuickWindow::frameSwapped, b, [b, raw] {
            if (raw->window) raw->window->setProperty("firstFramePresented", true);
            b->startNextImport();
        }, Qt::ConnectionType(Qt::QueuedConnection | Qt::SingleShotConnection));
        connect(raw->window, &QQuickWindow::activeChanged, this, [this, raw] { if (!m_quitting && raw->backend && !raw->backend->m_sessionFinished && raw->window && raw->window->isActive()) { m_activeWindow = raw->id; requestSave(); } });
        connect(raw->window, &QQuickWindow::visibleChanged, this, [this, raw] {
            if (!m_destroying && raw->backend && raw->backend->m_sessionFinished && raw->window && !raw->window->isVisible())
                QTimer::singleShot(0, this, [this, raw] { if (!m_destroying) retire(raw); });
        });
        connect(raw->window, SIGNAL(draftStateChanged()), &m_timer, SLOT(start()));
        connect(raw->window, &QQuickWindow::widthChanged, this, &WindowManager::requestSave);
        connect(raw->window, &QQuickWindow::heightChanged, this, &WindowManager::requestSave);
    }
    for (auto signal : {&Backend::documentsChanged, &Backend::selectionChanged, &Backend::viewChanged, &Backend::toolChanged, &Backend::structureChanged, &Backend::scriptRunningChanged})
        connect(b, signal, this, &WindowManager::requestSave);
    connect(b->macroRecorder(), &MacroRecorder::changed, this, &WindowManager::requestSave);
    connect(b, &Backend::documentsChanged, this, &WindowManager::notifyWindows);
    connect(b, &Backend::exportQueueChanged, this, [this, b] { syncQueue(b); requestSave(); });
    m_activeWindow = raw->id; notifyWindows(); emit b->sessionStateChanged(); requestSave(); return b;
}
bool WindowManager::sessionEnabled() const { return m_lock != nullptr; }
void WindowManager::requestSave() { if (sessionEnabled() && !m_loading && !m_saving && !m_destroying) m_timer.start(); }

bool WindowManager::startSessionAsync(const QString &directory, const std::function<void(bool)> &ready) {
    if (sessionEnabled() || m_loading || backends().size() != 1) return false;
    m_loading = true; auto *backend = backends().first();
    const bool started = backend->prepareSessionRestore(directory, [this, directory, ready](bool prepared) {
        const bool restored = prepared && startSession(directory);
        m_loading = false;
        // Launches accepted during the restore stay queued for this window;
        // without the lock, another desktop may own the endpoint from now on.
        if (!restored) m_server.reset();
        ready(restored);
    });
    if (!started) m_loading = false;
    return started;
}

bool WindowManager::startSession(const QString &directory) {
    if (sessionEnabled()) return true;
    if (backends().size() != 1) return false;
    Backend *b = backends().first(); QScopedValueRollback<bool> loading(m_loading, true);
    if (!b->startSession(directory)) return false;
    m_lock = std::move(b->m_sessionLock); m_directory = b->m_sessionDir; m_untitledNumber = b->m_untitledNumber; m_preserveCopies = b->m_preserveSessionCopies;
    if (b->m_sessionTimer) { b->m_sessionTimer->stop(); delete b->m_sessionTimer; b->m_sessionTimer = nullptr; }
    QFile file(m_directory + "/session.json"); if (file.open(QIODevice::ReadOnly)) m_lastManifest = QJsonDocument::fromJson(file.readAll()).object();
    auto windows = m_lastManifest.value("windows").toArray();
    if (!windows.isEmpty()) {
        auto first = windows.first().toObject(); Window *primary = entry(b);
        if (safeId(first.value("id").toString())) { primary->id = first.value("id").toString(); b->m_windowId = primary->id; }
        for (int i = 1; i < windows.size(); ++i) {
            const QString id = windows[i].toObject().value("id").toString(); if (safeId(id) && !entry(id)) createWindow(id);
        }
        const auto rows = m_lastManifest.value("documents").toArray();
        for (const auto &rowValue : rows) {
            const auto row = rowValue.toObject(); Window *target = entry(row.value("window").toString());
            if (target && target->backend && target->backend.get() != b && ownerOf(row.value("id").toString()) == b)
                moveLive(b, target->backend.get(), row.value("id").toString());
        }
        for (const auto &value : windows) {
            const auto state = value.toObject(); Window *w = entry(state.value("id").toString()); if (!w || !w->backend) continue;
            const QString active = state.value("active").toString(); if (ownerOf(active) == w->backend.get()) w->backend->activateDocument(active);
            if (w->window) {
                w->window->resize(std::clamp(state.value("width").toInt(1600), 1280, 7680), std::clamp(state.value("height").toInt(960), 720, 4320));
                const QString workspace = state.value("workspace").toString();
                if (QStringList{"Illustrate", "Typography", "Assets", "Export"}.contains(workspace)) w->window->setProperty("workspace", workspace);
            }
        }
    }
    bool damagedDraft = false;
    for (const auto &value : windows) {
        const auto state = value.toObject(); auto *w = entry(state.value("id").toString()); if (!w || !w->backend) continue;
        if ((state.contains("macroDraft") && !state.value("macroDraft").isObject()) || (state.contains("drafts") && !state.value("drafts").isObject())) damagedDraft = true;
        if (!w->backend->macroRecorder()->restoreDraft(state.value("macroDraft").toObject().toVariantMap())) damagedDraft = true;
        if (w->window && state.contains("drafts")) {
            QVariant restored; const QVariant drafts = state.value("drafts").toObject().toVariantMap();
            if (!QMetaObject::invokeMethod(w->window, "restoreDrafts", Q_RETURN_ARG(QVariant, restored), Q_ARG(QVariant, drafts)) || !restored.toBool()) damagedDraft = true;
        }
    }
    if (damagedDraft) {
        const auto backup = m_directory + "/unrestored-" + QUuid::createUuid().toString(QUuid::WithoutBraces) + ".json";
        if (!writeAtomic(backup, QJsonDocument(m_lastManifest).toJson())) {
            m_lock.reset(); for (auto *peer : backends()) peer->setSessionNotice(tr("An editor draft could not be restored or backed up. The original saved session has been left intact.")); return false;
        }
        m_preserveCopies = true;
        for (auto *peer : backends()) peer->setSessionNotice(tr("An editor draft could not be restored. Its saved copy remains in %1.").arg(backup));
    }
    const QString active = m_lastManifest.value("active").toString(); if (!active.isEmpty()) focusDocument(active);
    for (auto *peer : backends()) { peer->m_untitledNumber = std::max(peer->m_untitledNumber, b->m_untitledNumber); peer->scanRecovery(); emit peer->sessionStateChanged(); }
    notifyWindows(); return true;
}
QJsonObject WindowManager::windowState(Window *w) const {
    if (!w->backend || w->backend->m_sessionFinished) return w->state;
    QJsonObject out{{"id", w->id}, {"active", w->backend->activeDocumentId()}};
    out["macroDraft"] = QJsonObject::fromVariantMap(w->backend->macroRecorder()->draft());
    if (w->window) {
        out["width"] = w->window->width(); out["height"] = w->window->height(); out["workspace"] = w->window->property("workspace").toString();
        QVariant value;
        if (QMetaObject::invokeMethod(w->window, "checkpointDrafts", Q_RETURN_ARG(QVariant, value))) {
            if (value.metaType() == QMetaType::fromType<QJSValue>()) value = value.value<QJSValue>().toVariant();
            out["drafts"] = QJsonObject::fromVariantMap(value.toMap());
        } else return {}; // Refuse to discard an editor snapshot silently.
    }
    return out;
}
bool WindowManager::saveSession(Backend *requester, const QStringList &excluded, const QStringList &discarded, const QString &activeId) {
    if (!sessionEnabled() || m_loading || m_destroying || (requester && requester->m_sessionFinished)) return true;
    if (m_saving) return false;
    if (requester && (!excluded.isEmpty() || !discarded.isEmpty())) requester->invalidateBackgroundSave();
    for (auto *b : backends()) if (b->nativeRunning() || b->scriptRunning() || b->exportRunning()) return false;
    QScopedValueRollback<bool> saving(m_saving, true);
    auto fail = [this, requester] {
        const QString message = tr("Could not save the window session. The previous checkpoint and all open documents are intact. Check storage and try again.");
        for (auto *b : backends()) b->setSessionNotice(message);
        if (requester) emit requester->error(message);
        return false;
    };
    QJsonArray rows, windows; int counter = m_untitledNumber;
    for (const auto &w : m_windows) {
        QJsonArray local; auto state = windowState(w.get()); if (state.isEmpty()) return fail();
        if (w->backend && !w->backend->m_sessionFinished) {
            Backend *b = w->backend.get(); bool ok = false;
            const auto choices = m_commitQuit && m_quitDiscarded.contains(w->id) ? m_quitDiscarded.value(w->id) : b == requester ? discarded : QStringList();
            local = b->sessionRows(ok, b == requester ? excluded : QStringList(), choices); if (!ok) return fail();
            counter = std::max(counter, b->m_untitledNumber);
            if (m_commitQuit && m_quitActive.contains(w->id)) state["active"] = m_quitActive.value(w->id);
            else if (b == requester && !activeId.isEmpty()) state["active"] = activeId;
        } else local = w->parked;
        for (const auto &value : local) { auto row = value.toObject(); row["window"] = w->id; rows << row; }
        windows << state;
    }
    // A transfer is checkpointed in its destination before moving live objects.
    // Failure leaves both windows, undo stacks and recovery ownership unchanged.
    if (!m_transferDocument.isEmpty()) {
        QJsonArray moved; QJsonObject transfer;
        for (const auto &value : rows) { auto row = value.toObject(); const auto id = row.value("id").toString();
            if (id == m_transferDocument) { row["window"] = m_transferTarget; transfer = row; }
            else if (id != m_transferPlaceholder) moved << row;
        }
        moved << transfer; rows = moved;
    }
    QJsonArray ordered, validWindows; QSet<QString> retained;
    QString active;
    for (const auto &value : windows) {
        auto state = value.toObject(); const QString id = state.value("id").toString(); QStringList ids;
        for (const auto &rowValue : rows) { const auto row = rowValue.toObject(); if (row.value("window").toString() != id) continue;
            ordered << row; ids << row.value("id").toString(); retained.insert(row.value("snapshot").toString()); }
        if (ids.isEmpty() && (m_commitQuit || id == m_closingWindow || !entry(id)->backend || entry(id)->backend->m_sessionFinished)) continue;
        QString selected = state.value("active").toString();
        if (id == m_transferTarget) selected = m_transferDocument;
        if (!ids.contains(selected)) selected = ids.value(0);
        state["active"] = selected; validWindows << state;
        if (id == (m_transferTarget.isEmpty() ? m_activeWindow : m_transferTarget)) active = selected;
    }
    if (active.isEmpty() && !ordered.isEmpty()) active = ordered.first().toObject().value("id").toString();
    const QJsonObject manifest{{"version", 3}, {"untitledNumber", counter}, {"active", active}, {"documents", ordered}, {"windows", validWindows}, {"savedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)}};
    const QByteArray bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
    if (bytes.size() > 32 * 1024 * 1024 || !writeAtomic(m_directory + "/session.json", bytes)) return fail();
    m_lastManifest = manifest; m_untitledNumber = counter;
    bool preparingDiscard = false;
    for (auto *peer : backends()) {
        preparingDiscard |= peer->m_discardThread != nullptr;
        for (const auto &copy : peer->m_discardRows) retained.insert(copy.value("snapshot").toString());
    }
    if (!m_preserveCopies && !preparingDiscard && SessionCopies::retainUnrestored(m_directory, retained)) {
        const QDir dir(m_directory + "/snapshots"); static const QRegularExpression blob("^[0-9a-f]{64}\\.svg$");
        for (const auto &name : dir.entryList({"*.svg"}, QDir::Files)) if (blob.match(name).hasMatch() && !retained.contains(name)) QFile::remove(dir.filePath(name));
    }
    return true;
}
bool WindowManager::checkpointForRendererRestart() {
    if (m_loading || m_saving || m_destroying) return false;
    cancelQuit();
    for (auto *b : backends()) {
        if (b->nativeRunning()) { b->cancelNativeJob(); return false; }
        if (b->scriptRunning()) { b->cancelScript(); return false; }
        b->cancelPackage(); b->pauseExportQueue();
        if (auto *window = windowFor(b)) QMetaObject::invokeMethod(window, "finishDocumentEdits");
        b->macroRecorder()->stop();
    }
    if (sessionEnabled()) return saveSession();
    // No saved session to restore from (another window owns it, or its
    // storage failed): unsaved work survives as recovery copies instead,
    // offered by the restarted window. Never wait for a session that cannot come.
    bool ok = true;
    for (auto *b : backends()) {
        bool dirty = false; for (const auto &s : b->m_documents) dirty |= s->doc->isDirty();
        if (dirty) ok = b->autosaveNow() && ok;
    }
    return ok;
}

void WindowManager::freeze(Window *w, const QStringList &discarded) {
    Backend *b = w->backend.get(); w->state = windowState(w); w->parked = {};
    for (const auto &row : m_lastManifest.value("documents").toArray()) if (row.toObject().value("window").toString() == w->id) w->parked << row;
    for (const auto &state : m_lastManifest.value("windows").toArray()) if (state.toObject().value("id").toString() == w->id) w->state = state.toObject();
    if (!sessionEnabled()) b->discardAllDocumentRecovery();
    else for (const auto &s : b->m_documents) if (discarded.contains(s->id) && !s->recoveryId.isEmpty()) {
        QFile::remove(Backend::recoveryDir() + '/' + s->recoveryId + ".svg"); QFile::remove(Backend::recoveryDir() + '/' + s->recoveryId + ".json"); s->recoveryId.clear();
    }
    b->m_recoveryId = b->activeSession().recoveryId; b->m_sessionFinished = true; b->m_autosaveTimer->stop();
    if (b->m_sessionTimer) b->m_sessionTimer->stop();
    notifyWindows();
}
void WindowManager::retire(Window *w) {
    if (!w->backend || !w->backend->m_sessionFinished) return;
    w->engine.reset(); w->backend->m_windowManager = nullptr; w->backend.reset(); notifyWindows();
}
bool WindowManager::finishWindow(Backend *b, const QStringList &discarded, const QString &activeId) {
    Window *w = entry(b); if (!w) return false;
    QStringList choices = discarded;
    for (const auto &s : b->m_documents) if (!s->doc->isDirty() && !s->initialSvg.isEmpty() && s->doc->toSvg() == s->initialSvg) choices << s->id;
    if (m_quitting) {
        m_quitDiscarded[w->id] = choices; m_quitActive[w->id] = activeId;
        if (m_quitDiscarded.size() < backends().size()) { notifyWindows(); QTimer::singleShot(0, this, &WindowManager::reviewNextWindow); return true; }
        QScopedValueRollback<bool> committing(m_commitQuit, true);
        if (!saveSession(b)) { m_quitDiscarded.remove(w->id); m_quitActive.remove(w->id); return false; }
        // Review is complete. Freeze every window before any is actually closed.
        for (const auto &item : m_windows) if (item->backend && !item->backend->m_sessionFinished) freeze(item.get(), m_quitDiscarded.value(item->id));
        QTimer::singleShot(0, this, [this] {
            for (const auto &item : m_windows) if (item->window && item->backend && item->backend->m_sessionFinished) { item->window->setProperty("closeApproved", true); item->window->close(); }
            for (const auto &item : m_windows) if (!item->window && item->backend && item->backend->m_sessionFinished) retire(item.get());
            m_quitting = false; notifyWindows();
        });
        return true;
    }
    QScopedValueRollback<QString> closing(m_closingWindow, w->id);
    if (!saveSession(b, {}, choices, activeId)) return false;
    freeze(w, choices);
    if (!w->window) QTimer::singleShot(0, this, [this, w] { retire(w); });
    return true;
}
bool WindowManager::canChange(Backend *b) const {
    if (!b || b->m_sessionFinished || b->packageRunning() || b->nativeRunning() || b->scriptRunning() || b->exportRunning() || m_quitting) return false;
    auto *w = windowFor(b); return !w || !w->property("documentBusy").toBool();
}
bool WindowManager::busy(const Backend *allowedScript) const {
    for (auto *b : backends()) if (b->saving() || b->nativeRunning() || (b->scriptRunning() && b != allowedScript) || b->m_queueRunning) return true;
    return false;
}
Backend *WindowManager::ownerOf(const QString &id) const {
    for (auto *b : backends()) for (const auto &s : b->m_documents) if (s->id == id) return b;
    return nullptr;
}
Document *WindowManager::findDocument(const QString &id) const {
    if (auto *b = ownerOf(id)) for (const auto &s : b->m_documents) if (s->id == id) return s->doc;
    return nullptr;
}
QString WindowManager::documentAtPath(const QString &path, const Document *except) const {
    const QString identity = fileIdentity(path);
    for (auto *b : backends()) for (const auto &s : b->m_documents) if (s->doc != except && !s->doc->filePath.isEmpty() && fileIdentity(s->doc->filePath) == identity) return s->id;
    return {};
}
bool WindowManager::focusDocument(const QString &id) {
    auto *b = ownerOf(id); if (!b) return false;
    if (auto *w = windowFor(b); w && w->property("documentBusy").toBool() && b->activeDocumentId() != id) return false;
    if (!b->activateDocument(id)) return false;
    m_activeWindow = b->m_windowId;
    if (auto *w = windowFor(b)) activateWindow(w);
    return true;
}
bool WindowManager::ownsRecovery(const QString &id) const {
    for (auto *b : backends()) for (const auto &s : b->m_documents) if (s->recoveryId == id || s->id == id) return true;
    for (const auto &w : m_windows) for (const auto &row : w->parked) if (row.toObject().value("recoveryId").toString() == id) return true;
    return false;
}
void WindowManager::moveLive(Backend *source, Backend *target, const QString &id) {
    auto it = std::find_if(source->m_documents.begin(), source->m_documents.end(), [&](const auto &s) { return s->id == id; });
    if (it == source->m_documents.end()) return;
    const auto moving = *it; const int index = int(it - source->m_documents.begin());
    source->storeDocumentState(); target->storeDocumentState();
    std::shared_ptr<Backend::DocumentSession> placeholder;
    if (target->m_documents.size() == 1 && !target->dirty() && !target->activeSession().initialSvg.isEmpty() && target->svgText() == target->activeSession().initialSvg) placeholder = target->m_documents.first();
    source->m_macroRecorder->unsupported(tr("Move Document to Window")); target->m_macroRecorder->unsupported(tr("Receive Document from Window"));
    source->m_documents.removeOne(moving);
    if (source->m_documents.isEmpty()) { auto *blank = new Document(source); blank->initBlank(QSizeF(1920, 1080)); auto s = source->makeSession(blank); s->initialSvg = blank->toSvg(); source->m_documents << s; source->hookDocument(blank); }
    const bool wasActive = source->m_doc == moving->doc;
    if (wasActive) source->m_doc = source->m_documents[std::min(index, int(source->m_documents.size()) - 1)]->doc;
    disconnect(moving->doc, nullptr, source, nullptr); disconnect(moving->doc, nullptr, source->m_macroRecorder, nullptr);
    moving->doc->mainUndoStack()->beforePush = {}; moving->doc->setParent(target);
    target->m_documents << moving; target->hookDocument(moving->doc); target->m_doc = moving->doc;
    if (placeholder) target->m_documents.removeOne(placeholder);
    source->restoreDocumentState(); target->restoreDocumentState();
    if (placeholder) { emit target->documentClosed(placeholder->id); delete placeholder->doc; }
    emit source->documentClosed(id); emit source->documentsChanged(); emit target->documentsChanged();
    if (source->m_sessionRestoreWork || target->m_sessionRestoreWork) {
        source->scheduleExternalScan(true); target->scheduleExternalScan(true);
    } else { source->scanExternalFiles(true); target->scanExternalFiles(true); }
    source->scanRecovery(); target->scanRecovery();
}
bool WindowManager::transfer(Backend *source, const QString &id, const QString &targetId) {
    if (Scripting::rejectOperation(source, tr("Move document to window"))) return false;
    if (ownerOf(id) != source || !canChange(source) || busy()) { emit source->error(tr("Finish document operations before moving tabs between windows.")); return false; }
    Window *targetEntry = targetId.isEmpty() ? nullptr : entry(targetId);
    if (!targetId.isEmpty() && (!targetEntry || !canChange(targetEntry->backend.get()))) { emit source->error(tr("The destination window is unavailable or busy.")); return false; }
    if (targetEntry && targetEntry->backend.get() == source) return true;
    const QString previousActive = m_activeWindow;
    const bool created = !targetEntry;
    if (created) { auto *b = createWindow(); if (!b) { emit source->error(tr("Could not create the destination window. The document remains here.")); return false; } targetEntry = entry(b); }
    Backend *target = targetEntry->backend.get();
    emit source->documentAboutToChange(); source->cancelEdit(); source->exitSymbolEdit(true); source->endShapeBuilder(); source->storeDocumentState();
    emit target->documentAboutToChange(); target->cancelEdit(); target->exitSymbolEdit(true); target->endShapeBuilder(); target->storeDocumentState();
    QScopedValueRollback<QString> moved(m_transferDocument, id), destination(m_transferTarget, targetEntry->id), placeholder(m_transferPlaceholder);
    if (target->m_documents.size() == 1 && !target->dirty() && !target->activeSession().initialSvg.isEmpty() && target->svgText() == target->activeSession().initialSvg) m_transferPlaceholder = target->activeDocumentId();
    if (!saveSession(source)) {
        m_activeWindow = previousActive;
        if (created) { targetEntry->engine.reset(); target->m_windowManager = nullptr; targetEntry->backend.reset(); m_windows.erase(std::remove_if(m_windows.begin(), m_windows.end(), [&](const auto &w) { return w.get() == targetEntry; }), m_windows.end()); notifyWindows(); }
        return false;
    }
    moveLive(source, target, id); focusDocument(id); requestSave(); return true;
}
bool WindowManager::transferAt(Backend *source, const QString &id, const QPointF &position) {
    for (auto it = m_windows.rbegin(); it != m_windows.rend(); ++it) if ((*it)->window && (*it)->window->isVisible() && (*it)->window->geometry().contains(position.toPoint())) {
        if ((*it)->backend.get() == source) return transfer(source, id);
        return transfer(source, id, (*it)->id);
    }
    return transfer(source, id);
}
void WindowManager::syncQueue(Backend *source) {
    if (m_syncingQueue || m_destroying) return;
    QScopedValueRollback<bool> guard(m_syncingQueue, true);
    for (auto *b : backends()) if (b != source) { b->m_queue = source->m_queue; b->m_exportProgress = source->m_exportProgress; emit b->exportQueueChanged(); }
}
Backend *WindowManager::queueRunner() const { for (auto *b : backends()) if (b->m_queueRunning) return b; return nullptr; }
void WindowManager::quitApplication() {
    if (m_quitting || busy()) return;
    for (auto *b : backends()) if (!canChange(b)) return;
    for (const auto &w : m_windows) if (w->window) w->window->setProperty("quitReviewSubmitted", false);
    m_quitting = true; m_quitDiscarded.clear(); m_quitActive.clear(); notifyWindows(); reviewNextWindow();
}
void WindowManager::reviewNextWindow() {
    if (!m_quitting) return;
    for (const auto &w : m_windows) if (w->backend && !w->backend->m_sessionFinished && !m_quitDiscarded.contains(w->id)) {
        if (w->window) { activateWindow(w->window); w->window->close(); }
        return;
    }
}
void WindowManager::cancelQuit() {
    if (!m_quitting) return;
    m_quitting = false; m_quitDiscarded.clear(); m_quitActive.clear();
    for (const auto &w : m_windows) if (w->window) w->window->setProperty("quitReviewSubmitted", false);
    notifyWindows(); requestSave();
}

bool Backend::exportRunning() const { return m_queueRunning || (m_windowManager && m_windowManager->queueRunner()); }
bool Backend::sessionEnabled() const { return m_sessionLock != nullptr || (m_windowManager && m_windowManager->sessionEnabled()); }
QList<Backend *> Backend::documentPeers() const { return m_windowManager ? m_windowManager->backends() : QList<Backend *>{const_cast<Backend *>(this)}; }
QVariantList Backend::otherWindows() const { return m_windowManager ? m_windowManager->otherWindows(this) : QVariantList(); }
bool Backend::applicationQuitPending() const { return m_windowManager && m_windowManager->quitting(); }
bool Backend::newWindow() { return !Scripting::rejectOperation(this, tr("New window")) && m_windowManager && documentOperationAllowed(tr("New window")) && m_windowManager->createWindow(); }
bool Backend::moveDocumentToWindow(const QString &id, const QString &window) { return m_windowManager && m_windowManager->transfer(this, id, window); }
bool Backend::moveDocumentAt(const QString &id, const QPointF &position) { return m_windowManager && m_windowManager->transferAt(this, id, position); }
void Backend::quitApplication() { if (!Scripting::rejectOperation(this, tr("Quit application")) && m_windowManager) m_windowManager->quitApplication(); }
void Backend::cancelApplicationQuit() { if (m_windowManager) m_windowManager->cancelQuit(); }
