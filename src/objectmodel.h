// Flat list model over the node tree for the Objects panel: front-most
// first (top of the list is the top of the stacking order), expand/collapse
// per container, roles for every indicator the row shows.
#pragma once
#include <QAbstractListModel>
#include <QSet>
#include <QStringList>

class Backend;
class Node;

class ObjectModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
public:
    enum Roles { IdRole = Qt::UserRole + 1, NameRole, TypeRole, IconRole, DepthRole, VisibleRole, LockedRole, SelectedRole, ExpandedRole, HasChildrenRole, IsLayerRole, IsActiveLayerRole, FillRole, StrokeRole, EffectiveHiddenRole, ChildCountRole, ClipKindRole, ClipRowRole };
    explicit ObjectModel(Backend *backend, QObject *parent = nullptr);
    int rowCount(const QModelIndex & = QModelIndex()) const override { return m_rows.size(); }
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    Q_INVOKABLE void toggleExpanded(const QString &id);
    Q_INVOKABLE void setExpanded(const QString &id, bool expanded);
    Q_INVOKABLE int rowOf(const QString &id) const;
    Q_INVOKABLE void revealSelection();
    Q_INVOKABLE void setFilter(const QString &text);
signals:
    void countChanged();
private:
    void rebuild();
    void walk(Node *n, int depth);
    Backend *m_backend;
    // A row is a node, or the synthetic <Clipping Path> / <Opacity Mask>
    // row shown beneath a node that has one (`clipRow` = "clip" | "mask").
    struct Row { Node *node; QString clipRow; };
    QList<Row> m_rows;
    QSet<QString> m_collapsed;
    QString m_filter;
    QStringList m_selected;
    QSet<QString> m_selectedSet;
};
