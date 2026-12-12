#pragma once
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <QElapsedTimer>
#include <QVariantMap>
#include <memory>
#include "core/importreport.h"
class Document;
class QTemporaryDir;
class QThread;

// One isolated, bounded reader followed by cancellable background preparation.
// A document is handed over only after the complete input has been validated.
class ImportTask : public QObject {
    Q_OBJECT
public:
    struct Limits { int milliseconds = 300000; qint64 residentBytes = 6LL*1024*1024*1024; };
    explicit ImportTask(QObject *parent = nullptr);
    ~ImportTask() override;
    void start(const QString &path, const QString &program = {}, const QByteArray &expectedSha256 = {}, const QString &baseDir = {});
    void setLimits(Limits limits) { m_limits=limits; }
    void setPlacementPage(int page) { m_placementPage = page; }
    // Convert one page of artwork (PDF, PostScript, DXF, PSD, ORA or SVG,
    // detected by content) and keep only the SVG text; see takeSvg().
    void setArtworkPage(int page) { m_artworkPage = page; }
    // The desktop pre-decodes images so the first canvas frame is quick. A
    // caller that only waits for the document (CLI, reload, placement) skips it.
    void setWarmCaches(bool warm) { m_warmCaches = warm; }
    QByteArray takeSvg();
    ImportReport svgReport() const;
    // Synchronous callers (scripting, Reload/Compare, Document::load) use the
    // same isolated reader. The read runs on a private thread and the calling
    // thread waits without processing events, so no re-entrant UI work can
    // run meanwhile. Returns the prepared document, or the SVG text when
    // artworkPage > 0, or a failure message.
    struct Isolated { std::unique_ptr<Document> document; QByteArray svg; ImportReport report; QString failure; };
    static Isolated readIsolated(const QString &path, int placementPage = -1, int artworkPage = 0);
    int pageCount() const { return m_result.value("pageCount").toInt(); }
    void cancel();
    std::unique_ptr<Document> takeDocument();
    QVariantMap statistics() const;
    static qint64 residentBytes(qint64 pid, bool descendants = false);
signals:
    void progress(const QVariantMap &state);
    void finished(const QString &failure, bool cancelled);
private:
    struct Work;
    void readOutput();
    void workerFinished();
    void prepare();
    void complete();
    void stopProcess();
    QProcess m_process;
    QTimer m_watchdog;
    QElapsedTimer m_elapsed;
    std::unique_ptr<QTemporaryDir> m_stage;
    std::shared_ptr<Work> m_work;
    QThread *m_thread = nullptr;
    Limits m_limits;
    QString m_path, m_failure, m_baseDir, m_printProfile;
    int m_printIntent = 1;
    QByteArray m_expectedSha256;
    QByteArray m_output;
    qint64 m_outputBytes = 0;
    QVariantMap m_result;
    qint64 m_pid = 0, m_peakRss = 0, m_parentRss = 0, m_lastPulse = 0, m_maxDelay = 0;
    bool m_done = false, m_started = false;
    int m_placementPage = -1, m_artworkPage = 0;
    bool m_warmCaches = true;
};
void prepareImportWorker();
int runImportWorker();
