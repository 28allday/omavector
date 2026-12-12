#pragma once
#include <QObject>
#include <QJsonObject>
#include <QPointer>
#include <QStringList>
#include <memory>
class Backend;
class WindowManager;
class QLocalServer;

// Versioned JSON document operations shared by one-shot commands, stdio sessions
// and the same-user desktop endpoint. No JavaScript evaluation is needed.
namespace AgentCli {
constexpr qsizetype requestLimit = 16 * 1024 * 1024;
constexpr qsizetype responseLimit = 64 * 1024 * 1024;
bool requested(const QStringList &arguments);
int run(const QStringList &arguments);
// The general help, or one verb's usage when arguments name a verb.
QString help(const QStringList &arguments = {});
QJsonObject skill(const QStringList &arguments);
QString endpoint();
QJsonObject failure(const QString &code, const QString &message, int exitCode = 1);
QJsonObject dispatch(Backend &backend, const QJsonObject &request, bool live = false);
QJsonObject validate(const QJsonObject &request);
QJsonObject catalogue(Backend &backend);
QJsonObject remote(const QJsonObject &request, int timeoutMs);
}

class AgentServer : public QObject {
public:
    explicit AgentServer(WindowManager *desktop);
    ~AgentServer() override;
    bool listen();
    QString errorString() const { return m_error; }   // why listen() failed
    bool busy() const { return m_busy; }
    // Cancel the live request in progress, where that is safe.
    void cancelActive(const QString &why);
protected:
    bool eventFilter(QObject *object, QEvent *event) override;
private:
    WindowManager *m_desktop;
    QPointer<Backend> m_target;
    std::unique_ptr<QLocalServer> m_server;
    bool m_busy = false;
    QString m_error;
    QJsonObject handle(const QJsonObject &request);
};
