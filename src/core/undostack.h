#pragma once
#include <QUndoStack>
#include <vector>
#include <functional>

// QUndoStack::beginMacro discards redo immediately, even for an empty group.
// Keep group labels pending until the first command. Writers must use this
// concrete type (the corresponding Qt methods are not virtual).
class UndoStack : public QUndoStack {
public:
    using QUndoStack::QUndoStack;
    std::function<void(const QString &)> beforePush;
    void beginMacro(const QString &text) { m_groups.push_back({text, false}); }
    void endMacro() {
        if (m_groups.empty()) return;
        const bool started = m_groups.back().started;
        m_groups.pop_back();
        if (started) QUndoStack::endMacro();
        if (m_groups.empty() && m_cleanPending) { m_cleanPending = false; QUndoStack::setClean(); }
    }
    void push(QUndoCommand *command) {
        if (!command) return;
        if (command->isObsolete()) { delete command; return; }
        if (beforePush) beforePush(command->text());
        m_cleanPending = false;
        for (auto &group : m_groups) {
            if (!group.started) { QUndoStack::beginMacro(group.text); group.started = true; }
        }
        QUndoStack::push(command);
    }
    void setClean() {
        if (m_groups.empty()) QUndoStack::setClean();
        else { QUndoStack::resetClean(); m_cleanPending = true; }
    }
    void resetClean() { m_cleanPending = false; QUndoStack::resetClean(); }
    void clear() { m_groups.clear(); m_cleanPending = false; QUndoStack::clear(); }
    void undo() { if (m_groups.empty()) QUndoStack::undo(); }
    void redo() { if (m_groups.empty()) QUndoStack::redo(); }
    void setIndex(int index) { if (m_groups.empty()) QUndoStack::setIndex(index); }
private:
    struct Group { QString text; bool started; };
    std::vector<Group> m_groups;
    bool m_cleanPending = false;
};
