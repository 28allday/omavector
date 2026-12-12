#include "snapshotjob.h"

SnapshotJob::SnapshotJob(Document &source, const DocumentSnapshot::Edit &edit,
                         std::function<bool()> current, QObject *parent)
    : QObject(parent), m_source(&source), m_current(std::move(current)),
      m_builder(std::make_unique<DocumentSnapshot>(source, edit)) {
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &SnapshotJob::advance);
}
void SnapshotJob::start() {
    if (m_started) return;
    m_started = true;
    advance(); // a small document is captured before returning to its editor
}
void SnapshotJob::advance() {
    if (m_done) return;
    if (!m_source || !m_current()) {
        finish(tr("Artwork changed while preparing the copy. Try again.")); return;
    }
    try {
        if (!m_builder->step(512, 2)) { m_timer.start(0); return; }
        const QString failure = m_builder->error();
        if (failure.isEmpty()) m_document = m_builder->take();
        finish(failure);
    } catch (const std::exception &e) { finish(QString::fromUtf8(e.what())); }
}
void SnapshotJob::finish(const QString &failure) {
    m_done = true; m_timer.stop(); m_builder.reset();
    QTimer::singleShot(0, this, [this, failure] { emit finished(failure); });
}
void SnapshotJob::cancel() {
    if (!m_done) finish(tr("Copy cancelled."));
}
std::unique_ptr<Document> SnapshotJob::take() { return std::move(m_document); }
