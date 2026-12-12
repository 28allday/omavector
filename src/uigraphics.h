#pragma once
#include <QObject>

class QGuiApplication;
class QQuickWindow;

// Settings and diagnostics around the interface backend choice (quickbackend.h).
// Document rendering remains independent of the Qt Quick interface backend.
class UiGraphics : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString preference READ preference WRITE setPreference NOTIFY changed)
    Q_PROPERTY(QString status READ status NOTIFY changed)
public:
    explicit UiGraphics(QObject *parent = nullptr);
    static void selectBackend(QGuiApplication &app);
    void observe(QQuickWindow *window);
    QString preference() const { return m_preference; }
    void setPreference(const QString &value);
    QString status() const { return m_status; }
signals:
    void changed();
private:
    QString m_preference, m_status;
};
