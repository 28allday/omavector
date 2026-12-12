#pragma once
#include <QObject>
#include <QHash>
#include <QVariantList>
class Backend;

class MacroRecorder : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool recording READ recording NOTIFY changed)
    Q_PROPERTY(bool dirty READ dirty NOTIFY changed)
    Q_PROPERTY(int count READ count NOTIFY changed)
    Q_PROPERTY(int inputCount READ inputCount NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(QString source READ source NOTIFY changed)
    Q_PROPERTY(QVariantList steps READ steps NOTIFY changed)
public:
    explicit MacroRecorder(Backend *backend);
    bool recording() const { return m_recording; }
    bool dirty() const { return m_recording || !m_steps.isEmpty(); }
    int count() const { return m_steps.size(); }
    int inputCount() const { return m_inputCount; }
    QString error() const { return m_error; }
    QString source() const;
    QVariantList steps() const { return m_steps; }
    QVariantMap draft() const;
    bool restoreDraft(const QVariantMap &draft);
    Q_INVOKABLE bool start();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void discard();
    Q_INVOKABLE QVariantMap save(const QString &name);
    void unsupported(const QString &label);
    void mutation(const QString &label);
    bool begin(const QString &command, const QVariantList &args);
    void end();
signals:
    void changed();
private:
    Backend *m_backend;
    bool m_recording = false, m_mutated = false;
    int m_depth = 0, m_inputCount = 0;
    QString m_error;
    QVariantList m_steps;
    QHash<QString, QString> m_refs;
    QVariantMap m_pending;
    QVariant m_before;
};

class CommandScope {
public:
    CommandScope(Backend *backend, const QString &command, const QVariantList &args = {});
    ~CommandScope();
    CommandScope(const CommandScope &) = delete;
    CommandScope &operator=(const CommandScope &) = delete;
private:
    MacroRecorder *m_recorder = nullptr;
};
