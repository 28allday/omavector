#pragma once
#include "node.h"
#include <QElapsedTimer>
#include <QVariantList>
#include <algorithm>
#include <vector>

// Opt-in, one-frame CPU preparation timings. GPU execution is asynchronous:
// these values must never be presented as GPU timings or summed across parents.
class RenderAudit {
public:
    struct Entry { QVariantMap value; double milliseconds; bool cached; };
    struct Scope {
        RenderAudit *audit; const Node *node, *previous = nullptr;
        QElapsedTimer timer; bool cached = false;
        Scope(RenderAudit *a, const Node *n) : audit(a), node(n) {
            if (audit) { previous = audit->current; audit->current = n; timer.start(); }
        }
        ~Scope() { if (audit) { audit->record(node, timer.nsecsElapsed()/1e6, cached); audit->current = previous; } }
    };
    void cpu(const QString &reason, const Node *node = nullptr) {
        if (!node) node = current;
        const QString key = (node ? node->id : QString()) + '\n' + reason;
        if (fallbacks.contains(key)) return;
        if (fallbacks.size() >= 100) { ++omittedFallbacks; return; }
        auto value = row(node); value["reason"] = reason; fallbacks.insert(key, value);
    }
    QVariantMap result() const {
        auto sorted = slowest;
        std::sort(sorted.begin(), sorted.end(), [](const Entry &a, const Entry &b) { return a.milliseconds > b.milliseconds; });
        QVariantList objects, cpuRows;
        for (const auto &e : sorted) { auto value = e.value; value["milliseconds"] = e.milliseconds; value["cachedSubtree"] = e.cached; objects << value; }
        for (const auto &f : fallbacks) cpuRows << f;
        return {{"objects", objects}, {"cpuFallbacks", cpuRows}, {"visited", visited}, {"omittedFallbacks", omittedFallbacks}};
    }
private:
    const Node *current = nullptr;
    int visited = 0, omittedFallbacks = 0;
    std::vector<Entry> slowest;
    QMap<QString, QVariantMap> fallbacks;
    static QVariantMap row(const Node *n) {
        if (!n) return {{"id", ""}, {"name", "Canvas"}};
        QStringList effects;
        const auto add = [&](const auto &list) { for (const auto &e : list) if (e.enabled && effects.size() < 12 && !effects.contains(e.type)) effects << e.type; };
        add(n->style.effects); add(n->style.fillEffects); add(n->style.strokeEffects);
        for (const auto &extra : n->style.extras) if (extra.enabled) add(extra.effects);
        return {{"id", n->id}, {"name", (n->name.isEmpty() ? n->id : n->name).left(512)}, {"anchors", n->path.anchorCount()},
            {"children", n->childCount()}, {"effects", effects.join(", ")}};
    }
    void record(const Node *node, double ms, bool cached) {
        ++visited;
        if (slowest.size() < 40) { slowest.push_back({row(node), ms, cached}); return; }
        const auto smallest = std::min_element(slowest.begin(), slowest.end(), [](const Entry &a, const Entry &b) { return a.milliseconds < b.milliseconds; });
        if (ms > smallest->milliseconds) *smallest = {row(node), ms, cached};
    }
};
