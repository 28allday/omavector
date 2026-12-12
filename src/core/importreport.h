// Findings from the last successful import. Kept with the open document,
// independent of undo snapshots; never interpreted as document artwork.
#pragma once
#include <QString>
#include <QVariantMap>
#include <QVariantList>
#include <QList>
#include <limits>

struct ImportReport {
    struct Issue {
        QString code, effect, location, message;
        int page = 0, count = 1;
    };
    QString source, format;
    int pages = 0, omitted = 0;
    QList<Issue> issues;
    QString placementId; // runtime target after Place; generated IDs have been remapped
    QStringList artboardIds; // stable targets captured when adopted, not current page order
    bool isValid() const { return !source.isEmpty(); }
    bool hasIssues() const { return !issues.isEmpty() || omitted; }
    void add(const QString &code, const QString &effect, int page, const QString &location, const QString &message) {
        // Repeat uses of a resource are counted instead of flooding the UI.
        for (auto &i : issues) if (i.code == code && i.page == page && i.location == location && i.message == message) {
            if (i.count < std::numeric_limits<int>::max()) ++i.count;
            return;
        }
        if (issues.size() >= 200) { if (omitted < std::numeric_limits<int>::max()) ++omitted; return; }
        issues.append({code, effect, location.left(512), message.left(2048), page, 1});
    }
    QVariantMap toVariant() const {
        if (!isValid()) return {};
        QVariantList list;
        for (const auto &i : issues) list.append(QVariantMap{{"code", i.code}, {"effect", i.effect}, {"page", i.page},
            {"location", i.location}, {"message", i.message}, {"count", i.count}});
        return {{"source", source}, {"format", format}, {"pages", pages}, {"issues", list}, {"omitted", omitted}};
    }
};
