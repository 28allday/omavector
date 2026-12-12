#include "backend.h"
#include "core/commands.h"
#include <algorithm>
#include <cmath>

namespace {
void sortStops(QList<TabStop> &stops) {
    std::sort(stops.begin(), stops.end(), [](const TabStop &a, const TabStop &b) { return a.pos < b.pos; });
}
void replaceStopAtPosition(QList<TabStop> &stops, const TabStop &stop) {
    stops.erase(std::remove_if(stops.begin(), stops.end(), [&](const TabStop &s) { return std::abs(s.pos - stop.pos) < 0.001; }), stops.end());
    stops << stop; sortStops(stops);
}
}

int Backend::tabParagraph() const {
    const Node *n = firstSelectedText();
    if (!n || m_tabParagraph < 0) return -1;
    return std::min(m_tabParagraph, int(textHead(const_cast<Node *>(n))->text.paragraphStarts().size()) - 1);
}
void Backend::setTabParagraph(int paragraph) {
    const Node *n = firstSelectedText();
    const int count = n ? textHead(const_cast<Node *>(n))->text.paragraphStarts().size() : 0;
    const int next = std::clamp(paragraph, -1, count - 1);
    if (m_tabParagraph == next) return;
    m_tabParagraph = next; emit tabContextChanged();
}
QVariantList Backend::tabParagraphs() const {
    QVariantList out;
    const Node *n = firstSelectedText(); if (!n) return out;
    const TextData &t = textHead(const_cast<Node *>(n))->text;
    const QList<int> starts = t.paragraphStarts();
    for (int i = 0; i < starts.size(); ++i) {
        const int end = i + 1 < starts.size() ? starts[i + 1] - 1 : t.text.size();
        const QString excerpt = t.text.mid(starts[i], end - starts[i]).simplified().left(36);
        out << QVariantMap{{QStringLiteral("start"), starts[i]}, {QStringLiteral("name"), tr("%1 · %2").arg(i + 1).arg(excerpt.isEmpty() ? tr("Empty paragraph") : excerpt)}, {QStringLiteral("custom"), t.paragraphTabs.contains(starts[i])}};
    }
    return out;
}
bool Backend::selectionTabOverride() const {
    const Node *n = firstSelectedText(); const int paragraph = tabParagraph();
    if (!n || paragraph < 0) return false;
    const TextData &t = textHead(const_cast<Node *>(n))->text;
    return t.paragraphTabs.contains(t.paragraphStarts().value(paragraph));
}
qreal Backend::tabRulerWidth() const {
    const Node *n = firstSelectedText(); if (!n) return 400;
    const TextData &t = textHead(const_cast<Node *>(n))->text;
    return n->text.kind == TextData::Area ? std::max<qreal>(1, n->text.box.width() - t.indentLeft - t.indentRight) : 400;
}
QVariantList Backend::selectionTabs() const {
    QVariantList out;
    const Node *n = firstSelectedText(); if (!n) return out;
    const TextData &t = textHead(const_cast<Node *>(n))->text;
    const int paragraph = tabParagraph();
    const auto stops = paragraph < 0 ? t.tabs : t.tabsAt(t.paragraphStarts().value(paragraph));
    for (const TabStop &stop : stops) out << QVariantMap{{QStringLiteral("pos"), stop.pos}, {QStringLiteral("align"), stop.align}, {QStringLiteral("leader"), stop.leader}};
    return out;
}

void Backend::editTabStops(const std::function<void(QList<TabStop> &)> &fn, const QString &label) {
    const int paragraph = tabParagraph();
    if (paragraph >= 0 && !selectionIsText()) return;
    std::vector<Node *> targets;
    for (Node *n : selectedNodes()) {
        std::vector<Node *> all{n}; n->collect(all);
        for (Node *child : all) if (child->type == NodeType::Text) {
            Node *head = textHead(child);
            if (std::find(targets.begin(), targets.end(), head) == targets.end()) targets.push_back(head);
        }
    }
    QList<QPair<NodeProps, NodeProps>> edits;
    for (Node *n : targets) {
        const NodeProps before = n->props(); NodeProps after = before;
        const int start = paragraph < 0 ? -1 : after.text.paragraphStarts().value(paragraph, -1);
        if (paragraph >= 0 && start < 0) continue;
        QList<TabStop> stops = start < 0 ? after.text.tabs : after.text.tabsAt(start);
        const auto original = stops; fn(stops);
        if (stops == original) continue;
        if (start < 0) after.text.tabs = stops; else after.text.paragraphTabs.insert(start, stops);
        edits << qMakePair(before, after);
    }
    if (edits.isEmpty()) return;
    UndoStack *stack = m_doc->undoStack();
    if (edits.size() > 1) stack->beginMacro(label);
    for (const auto &edit : edits) stack->push(new SetPropsCommand(m_doc, edit.first.id, edit.first, edit.second, label));
    if (edits.size() > 1) stack->endMacro();
}
void Backend::addTabStop(qreal pos, const QString &align, const QString &leader) {
    if (!std::isfinite(pos)) return;
    TabStop stop; stop.pos = std::clamp<qreal>(pos, 0, 100000); stop.align = align; stop.leader = leader.left(8);
    stop = TabStop::fromString(stop.toString());
    editTabStops([&](QList<TabStop> &stops) { replaceStopAtPosition(stops, stop); }, tr("Add Tab Stop"));
}
void Backend::setTabStop(int index, const QString &key, const QVariant &value) {
    if (key != QLatin1String("pos") && key != QLatin1String("align") && key != QLatin1String("leader")) return;
    if (key == QLatin1String("pos")) { bool ok; const qreal pos = value.toDouble(&ok); if (!ok || !std::isfinite(pos)) return; }
    editTabStops([&](QList<TabStop> &stops) {
        if (index < 0 || index >= stops.size()) return;
        TabStop stop = stops[index];
        if (key == QLatin1String("pos")) stop.pos = std::clamp<qreal>(value.toDouble(), 0, 100000);
        else if (key == QLatin1String("align")) stop.align = value.toString();
        else stop.leader = value.toString().left(8);
        stop = TabStop::fromString(stop.toString());
        stops.removeAt(index); replaceStopAtPosition(stops, stop);
    }, tr("Tab Stop"));
}
void Backend::removeTabStop(int index) { editTabStops([&](QList<TabStop> &stops) { if (index >= 0 && index < stops.size()) stops.removeAt(index); }, tr("Remove Tab Stop")); }
void Backend::clearTabStops() { editTabStops([](QList<TabStop> &stops) { stops.clear(); }, tr("Clear Tab Stops")); }
void Backend::resetParagraphTabs() {
    if (!selectionIsText() || !selectionTabOverride()) return;
    Node *head = textHead(firstSelectedText()); const NodeProps before = head->props(); NodeProps after = before;
    after.text.paragraphTabs.remove(after.text.paragraphStarts().value(tabParagraph()));
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, head->id, before, after, tr("Use Story Tab Stops")));
}
