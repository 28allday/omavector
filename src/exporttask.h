#pragma once
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <QElapsedTimer>
#include <QVariantMap>
#include <memory>
#include <atomic>

class QTemporaryDir;
class QThread;
class SnapshotJob;

// A private renderer process owns its document, fonts and rendering caches.
// Only a successful, uncancelled result may publish the staged files.
class ExportTask : public QObject {
    Q_OBJECT
public:
    struct Limits { int milliseconds = 900000; qint64 residentBytes = 6LL * 1024 * 1024 * 1024; };
    void setLimits(Limits limits) { m_limits = limits; }
    explicit ExportTask(QObject *parent = nullptr);
    ~ExportTask() override;
    void start(QByteArray svg, QVariantMap request, const QString &program = QString());
    void startSnapshot(SnapshotJob *snapshot, QVariantMap request);
    void cancel();
    // The folder the renderer stages files in. A paused queue keeps it and
    // hands it back through the job's `resumeStage`, so a restart renders
    // only the files that are not there yet.
    QString stagePath() const { return m_stageDir; }
    void keepStage();
signals:
    void progress(const QVariantMap &state);
    void finished(const QStringList &files, const QStringList &warnings, const QString &failure, bool cancelled);
private:
    void stopProcess();
    void readOutput();
    void complete();
    QStringList publish(QString *failure);
    void finish();
    QProcess m_process;
    QTimer m_watchdog;
    QElapsedTimer m_elapsed;
    Limits m_limits;
    qint64 m_pid = 0;
    std::unique_ptr<QTemporaryDir> m_stage;   // a fresh stage; empty when resuming an earlier one
    QString m_stageDir;
    bool m_keepStage = false;
    QByteArray m_input, m_output, m_diagnostics, m_parentIdentity;
    QVariantMap m_result;
    QString m_folder, m_failure;
    bool m_cancelled = false, m_complete = false, m_completing = false, m_native = false, m_packageRequest = false;
    QString m_packageName;
    SnapshotJob *m_snapshot = nullptr;
    QThread *m_thread = nullptr;
    QStringList m_files;
    // 0 accepts cancellation, -1 rolls back, 1 has committed publication.
    std::atomic_int m_publicationState{0};
    bool m_publicationKeepsStage = false;
};

// Called by the application's private --export-worker entry point.
// It never joins a desktop session or creates a window.
// Run before QGuiApplication: parent-death guard and original font config.
void prepareExportWorker();
int runExportWorker();
