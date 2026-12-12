#pragma once
#include <QObject>
#include <QVariantList>
#include <QUrl>
#include <functional>

// Personal reusable scripts, separate from SVG documents and their undo stacks.
class ScriptLibrary : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantList entries READ entries NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(bool canRestore READ canRestore NOTIFY changed)
public:
    explicit ScriptLibrary(QObject *parent = nullptr, const QString &file = QString());
    QVariantList entries() const;
    QString error() const { return m_error; }
    bool canRestore() const { return !m_deleted.isEmpty(); }
    QVariantMap entry(const QString &id) const;
    Q_INVOKABLE void refresh();
    Q_INVOKABLE QVariantMap save(const QString &id, const QString &name, const QString &source);
    Q_INVOKABLE QVariantMap remove(const QString &id);
    Q_INVOKABLE QVariantMap restoreDeleted();
    Q_INVOKABLE QVariantMap readFile(const QUrl &url) const;
signals:
    void changed();
private:
    QString m_file, m_error;
    QVariantList m_saved;
    QVariantMap m_deleted;
    bool read(QVariantList &items, QString &error) const;
    QVariantMap mutate(const std::function<QString(QVariantList &)> &edit);
};
