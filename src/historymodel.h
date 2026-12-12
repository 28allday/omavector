// Rows of the undo stack for the History panel; row 0 is the document's
// opening state, clicking a row jumps the stack there.
#pragma once
#include <QAbstractListModel>
#include <QPointer>

class QUndoStack;

class Backend;

class HistoryModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int currentIndex READ currentIndex NOTIFY changed)
    Q_PROPERTY(int count READ rowCount NOTIFY changed)
public:
    enum Roles { TextRole = Qt::UserRole + 1, CurrentRole, FutureRole };
    explicit HistoryModel(Backend *backend, QObject *parent = nullptr);
    int rowCount(const QModelIndex & = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override { return {{TextRole, "text"}, {CurrentRole, "current"}, {FutureRole, "future"}}; }
    int currentIndex() const;
    Q_INVOKABLE void jumpTo(int row);
signals:
    void changed();
private:
    Backend *m_backend;
    void synchronize();
    QPointer<QUndoStack> m_stack;
    QStringList m_texts;
    int m_index = 0;
};
