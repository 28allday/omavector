#include "historymodel.h"
#include "backend.h"

HistoryModel::HistoryModel(Backend *backend, QObject *parent) : QAbstractListModel(parent), m_backend(backend) {
    synchronize();
    connect(backend, &Backend::historyChanged, this, &HistoryModel::synchronize);
    connect(backend, &Backend::documentChanged, this, &HistoryModel::synchronize);
}

void HistoryModel::synchronize() {
    auto *stack = m_backend->document()->undoStack();
    QStringList texts;
    texts.reserve(stack->count() + 1);
    texts << (m_backend->filePath().isEmpty() ? QStringLiteral("New Document") : QStringLiteral("Open"));
    for (int row = 0; row < stack->count(); ++row) texts << stack->text(row);
    const int nextIndex = stack->index();
    // Keep a snapshot: the stack has already changed before model signals arrive,
    // but views must see the old rows until begin/endRemoveRows completes.
    if (m_stack != stack) {
        beginResetModel();
        m_stack = stack; m_texts = std::move(texts); m_index = nextIndex;
        endResetModel(); emit changed(); return;
    }
    if (texts == m_texts && nextIndex == m_index) return;
    const int oldIndex = m_index;
    if (texts.size() < m_texts.size()) {
        beginRemoveRows({}, int(texts.size()), int(m_texts.size()) - 1);
        m_texts.resize(texts.size());
        endRemoveRows();
    } else if (texts.size() > m_texts.size()) {
        beginInsertRows({}, int(m_texts.size()), int(texts.size()) - 1);
        for (qsizetype row = m_texts.size(); row < texts.size(); ++row) m_texts << texts[row];
        endInsertRows();
    }
    // A branch or merged command can replace labels without changing row count.
    for (int row = 0; row < texts.size(); ++row) {
        if (m_texts[row] == texts[row]) continue;
        m_texts[row] = texts[row];
        emit dataChanged(index(row), index(row), {TextRole});
    }
    m_index = nextIndex;
    if (oldIndex != nextIndex) {
        const int first = std::min(oldIndex, nextIndex);
        const int last = std::min(std::max(oldIndex, nextIndex), int(m_texts.size()) - 1);
        emit dataChanged(index(first), index(last), {CurrentRole, FutureRole});
    }
    emit changed();
}

int HistoryModel::rowCount(const QModelIndex &parent) const { return parent.isValid() ? 0 : int(m_texts.size()); }
int HistoryModel::currentIndex() const { return m_index; }

QVariant HistoryModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.model() != this || index.row() < 0 || index.row() >= m_texts.size()) return {};
    const int r = index.row();
    switch (role) {
    case TextRole: return m_texts[r];
    case CurrentRole: return r == m_index;
    case FutureRole: return r > m_index;
    }
    return {};
}

void HistoryModel::jumpTo(int row) { m_backend->document()->undoStack()->setIndex(std::clamp(row, 0, m_backend->document()->undoStack()->count())); }
