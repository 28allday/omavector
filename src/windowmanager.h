#pragma once
#include <QObject>
#include <QJsonArray>
#include <QJsonObject>
#include <QPointF>
#include <QSet>
#include <QTimer>
#include <memory>
#include <functional>
#include <vector>

class Backend;
class Document;
class QLockFile;
class QLocalServer;
class QQuickWindow;
class UiGraphics;
class AgentServer;

// A damaged restore keeps its manifest as unrestored-<uuid>.json. Blobs that
// copy still names stay out of the snapshot sweep while it exists (false: a
// copy cannot be read, so nothing may be swept); after unrestoredDays it goes.
namespace SessionCopies {
constexpr int unrestoredDays = 30;
bool retainUnrestored(const QString &directory, QSet<QString> &retained);
int expireUnrestored(const QString &directory);
}

// Owns windows within one application, and commits their session as one unit.
// Headless script/export Backends never join a desktop WindowManager.
class WindowManager : public QObject {
    Q_OBJECT
public:
    explicit WindowManager(bool createUi = true, QObject *parent = nullptr);
    ~WindowManager() override;
    // A right-click on any text box or number field opens that window's text menu.
    bool eventFilter(QObject *object, QEvent *event) override;
    Backend *createWindow(const QString &id = {});
    QList<Backend *> backends() const;
    QQuickWindow *windowFor(Backend *backend) const;
    QVariantList otherWindows(const Backend *backend) const;
    bool startSession(const QString &directory = {});
    bool startSessionAsync(const QString &directory, const std::function<void(bool)> &ready);
    // 0: no desktop, 1: delivered (opened, or queued until the desktop is
    // free), 2: connected but failed/unconfirmed.
    static int forwardLaunch(const QStringList &paths);
    static QString launchEndpoint();
    // Launches are accepted as soon as this process holds the session lock,
    // and queued while a restore, modal edit or operation is in progress.
    bool listenForLaunches();
    bool openPaths(const QStringList &paths);
    bool sessionEnabled() const;
    void requestSave();
    bool saveSession(Backend *requester = nullptr, const QStringList &excluded = {}, const QStringList &discarded = {}, const QString &activeId = {});
    bool checkpointForRendererRestart();
    bool finishWindow(Backend *backend, const QStringList &discarded, const QString &activeId);
    bool transfer(Backend *source, const QString &document, const QString &target = {});
    bool transferAt(Backend *source, const QString &document, const QPointF &position);
    bool focusDocument(const QString &id);
    Backend *ownerOf(const QString &id) const;
    Document *findDocument(const QString &id) const;
    QString documentAtPath(const QString &path, const Document *except = nullptr) const;
    bool ownsRecovery(const QString &id) const;
    bool busy(const Backend *allowedScript = nullptr) const;
    void syncQueue(Backend *source);
    Backend *queueRunner() const;
    void quitApplication();
    void cancelQuit();
    bool quitting() const { return m_quitting; }

private:
    struct Window;
    std::vector<std::unique_ptr<Window>> m_windows;
    bool m_createUi = true, m_loading = false, m_saving = false, m_destroying = false, m_syncingQueue = false;
    bool m_preserveCopies = false, m_quitting = false, m_commitQuit = false;
    int m_untitledNumber = 0;
    QString m_closingWindow;
    QString m_directory, m_activeWindow, m_transferDocument, m_transferTarget, m_transferPlaceholder;
    std::unique_ptr<QLockFile> m_lock;
    std::unique_ptr<QLocalServer> m_server;
    std::unique_ptr<AgentServer> m_agentServer;
    QTimer m_timer, m_launchTimer;
    QList<QStringList> m_pendingLaunches;
    bool launchBusy() const;
    void openPendingLaunches();
    std::unique_ptr<UiGraphics> m_graphics;
    QJsonObject m_lastManifest;
    QMap<QString, QStringList> m_quitDiscarded;
    QMap<QString, QString> m_quitActive;
    Window *entry(const Backend *backend) const;
    Window *entry(const QString &id) const;
    void notifyWindows();
    bool canChange(Backend *backend) const;
    void moveLive(Backend *source, Backend *target, const QString &id);
    void retire(Window *window);
    void freeze(Window *window, const QStringList &discarded);
    void reviewNextWindow();
    QJsonObject windowState(Window *window) const;
};
