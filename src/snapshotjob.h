#pragma once
#include "core/documentsnapshot.h"
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <functional>

// Copies a live tree in short GUI-thread slices. Its revision predicate must
// reject structural/content edits BEFORE the builder reads another pointer.
// Once copied, the result is private and can move to a serialization worker.
class SnapshotJob final : public QObject {
    Q_OBJECT
public:
    SnapshotJob(Document &source, const DocumentSnapshot::Edit &edit,
                std::function<bool()> current, QObject *parent);
    void start();
    void cancel();
    std::unique_ptr<Document> take();
signals:
    void finished(const QString &failure);
private:
    void advance();
    void finish(const QString &failure);
    QPointer<Document> m_source;
    std::function<bool()> m_current;
    std::unique_ptr<DocumentSnapshot> m_builder;
    std::unique_ptr<Document> m_document;
    QTimer m_timer;
    bool m_started = false, m_done = false;
};
