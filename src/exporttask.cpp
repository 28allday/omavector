#include "exporttask.h"
#include "importtask.h"
#include "backend.h"
#include "nativeoperations.h"
#include "snapshotjob.h"
#include <QThread>
#include <QSaveFile>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcessEnvironment>
#include <QSet>
#include <QTemporaryDir>
#include <QTimer>
#include <QPointer>
#include <cmath>
#ifdef Q_OS_LINUX
#include <cerrno>
#include <fontconfig/fontconfig.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace {
constexpr qint64 MaxSvg = 512LL * 1024 * 1024;
constexpr qint64 MaxResult = 64LL * 1024 * 1024;
constexpr qsizetype MaxMessages = 1024 * 1024;
// The final result line lists up to 4096 staged file names with warnings.
constexpr qsizetype MaxResultLine = 16 * 1024 * 1024;
QByteArray identity(const QString &path) {
#ifdef Q_OS_LINUX
    struct stat st;
    if (::lstat(QFile::encodeName(path).constData(), &st) != 0) return {};
    return QByteArray::number(qulonglong(st.st_dev)) + ':' + QByteArray::number(qulonglong(st.st_ino));
#else
    return QFileInfo(path).canonicalFilePath().toUtf8();
#endif
}
bool renameNew(const QString &from, const QString &to) {
#ifdef Q_OS_LINUX
    const QByteArray source = QFile::encodeName(from), target = QFile::encodeName(to);
    if (::syscall(SYS_renameat2, AT_FDCWD, source.constData(), AT_FDCWD, target.constData(), RENAME_NOREPLACE) == 0) return true;
    if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP) return false;
    // Without RENAME_NOREPLACE, still never replace: a file is hard-linked
    // (which fails if the name exists) and its staged name dropped; a folder
    // claims the name with mkdir and is renamed onto that empty placeholder.
    struct stat st;
    if (::lstat(source.constData(), &st) != 0) return false;
    if (!S_ISDIR(st.st_mode)) return ::link(source.constData(), target.constData()) == 0 && ::unlink(source.constData()) == 0;
    if (::mkdir(target.constData(), 0700) != 0) return false;
    if (::rename(source.constData(), target.constData()) == 0) return true;
    ::rmdir(target.constData());
    return false;
#else
    return QFile::rename(from, to);
#endif
}
// Staged bytes reach the disk before a rename can make them the destination,
// and a directory's entries after the renames that changed it.
bool syncPath(const QString &path) {
#ifdef Q_OS_LINUX
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
#else
    Q_UNUSED(path); return true;
#endif
}
bool syncTree(const QString &root) {
    QDirIterator it(root, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) { const QFileInfo info(it.next()); if (!info.isSymLink() && !syncPath(info.filePath())) return false; }
    return syncPath(root);
}
bool leafName(const QString &name) {
    return !name.isEmpty() && name != "." && name != ".." && !name.contains(QChar(0)) && QFileInfo(name).fileName() == name;
}
void report(const QVariantMap &message) {
    QFile output; if (!output.open(stdout, QIODevice::WriteOnly)) return;
    output.write(QJsonDocument(QJsonObject::fromVariantMap(message)).toJson(QJsonDocument::Compact) + '\n'); output.flush();
}
QMap<QString, QByteArray> hashFiles(const QStringList &paths, QString *failure) {
    QMap<QString, QByteArray> hashes; qint64 total = 0;
    for (const auto &path : paths) {
        QFile file(path);
        // Missing-image validation remains a warning. A resource
        // which changes while rendering makes the staged job fail instead.
        if (!file.exists()) { hashes[path] = {}; continue; }
        if (!file.open(QIODevice::ReadOnly)) { *failure = QObject::tr("Cannot read linked image %1.").arg(QFileInfo(path).fileName()); return {}; }
        QCryptographicHash hash(QCryptographicHash::Sha256); qint64 size = 0;
        while (!file.atEnd()) {
            const auto bytes = file.read(1024 * 1024); size += bytes.size(); total += bytes.size();
            if (bytes.isEmpty() || size > 256LL * 1024 * 1024 || total > 1024LL * 1024 * 1024) { *failure = QObject::tr("Cannot read linked images within the export resource limits."); return {}; }
            hash.addData(bytes);
        }
        hashes[path] = hash.result();
    }
    return hashes;
}
QMap<QString, QByteArray> imageHashes(Document *doc, QString *failure) {
    std::vector<Node *> nodes; doc->root()->collect(nodes);
    for (const auto &entry : doc->symbols) if (entry.content) { nodes.push_back(entry.content.get()); entry.content->collect(nodes); }
    for (const auto &entry : doc->patterns) if (entry.content) { nodes.push_back(entry.content.get()); entry.content->collect(nodes); }
    for (const auto &entry : doc->clips) if (entry.content) { nodes.push_back(entry.content.get()); entry.content->collect(nodes); }
    QStringList paths;
    for (const auto *node : nodes) {
        if (node->type != NodeType::Image || node->href.startsWith("data:")) continue;
        const QString path = doc->imagePath(node->href); if (!path.isEmpty() && !paths.contains(path)) paths << path;
    }
    return hashFiles(paths, failure);
}

}

ExportTask::ExportTask(QObject *parent) : QObject(parent), m_process(this) {
    m_process.setObjectName(QStringLiteral("exportWorkerProcess"));
    m_watchdog.setInterval(100);
    connect(&m_watchdog, &QTimer::timeout, this, [this] {
        if (m_elapsed.elapsed() > m_limits.milliseconds)
            m_failure = tr("Artwork processing exceeded its time limit. Existing output files are unchanged.");
        else if (ImportTask::residentBytes(m_pid, true) > m_limits.residentBytes)
            m_failure = tr("Artwork processing exceeded its memory limit. Existing output files are unchanged.");
        if (!m_failure.isEmpty()) stopProcess();
    });
    connect(&m_process, &QProcess::started, this, [this] {
        m_pid = m_process.processId();
        if (m_cancelled) { stopProcess(); return; }
        if (m_process.write(m_input) != m_input.size()) { m_failure = tr("Cannot send the export snapshot to the renderer."); stopProcess(); }
        m_input.clear(); if (!m_packageRequest) m_process.closeWriteChannel();
    });
    connect(&m_process, &QProcess::readyReadStandardOutput, this, &ExportTask::readOutput);
    connect(&m_process, &QProcess::readyReadStandardError, this, [this] { m_diagnostics += m_process.readAllStandardError(); m_diagnostics = m_diagnostics.right(MaxMessages); });
    connect(&m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) { m_failure = (m_native ? tr("Cannot start artwork processing: %1") : tr("Cannot start the export renderer: %1")).arg(m_process.errorString()); complete(); }
    });
    connect(&m_process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        m_watchdog.stop(); readOutput(); stopProcess(); m_pid = 0;
        if (!m_cancelled && (code != 0 || status != QProcess::NormalExit) && m_failure.isEmpty())
            m_failure = m_result.value("error").toString().isEmpty() ? (m_native ? tr("Artwork processing stopped unexpectedly. Try a smaller selection or check the artwork.") : tr("The export renderer stopped unexpectedly. Try a smaller export or check the artwork.")) : m_result.value("error").toString();
        QTimer::singleShot(0, this, &ExportTask::complete);
    });
}
ExportTask::~ExportTask() {
    m_watchdog.stop();
    int pending = 0; m_publicationState.compare_exchange_strong(pending, -1);
    if (m_snapshot) { delete m_snapshot; m_snapshot = nullptr; }
    m_process.disconnect(this);
    if (m_process.state() != QProcess::NotRunning) { stopProcess(); m_process.waitForFinished(5000); }
    if (m_thread) { m_thread->disconnect(this); m_thread->wait(); delete m_thread; m_thread = nullptr; }
    if (m_publicationKeepsStage) keepStage();
    if (m_keepStage) { if (m_stage) m_stage->setAutoRemove(false); }
    else if (!m_stage && !m_stageDir.isEmpty()) QDir(m_stageDir).removeRecursively();   // a resumed stage is ours to clear
}
void ExportTask::stopProcess() {
#ifdef Q_OS_LINUX
    if (m_pid > 0) ::kill(-pid_t(m_pid), SIGKILL);
#endif
    if (m_process.state() != QProcess::NotRunning) m_process.kill();
}
void ExportTask::keepStage() { m_keepStage = true; if (m_stage) m_stage->setAutoRemove(false); }
void ExportTask::startSnapshot(SnapshotJob *snapshot, QVariantMap request) {
    m_snapshot = snapshot; snapshot->setParent(this);
    connect(snapshot, &SnapshotJob::finished, this, [this, snapshot, request](const QString &failure) {
        auto document = snapshot->take(); m_snapshot = nullptr; snapshot->deleteLater();
        if (m_cancelled || !failure.isEmpty() || !document) { m_failure = failure; complete(); return; }
        struct Work { QByteArray svg; QString failure; };
        auto work = std::make_shared<Work>(); auto *copy = document.release();
        m_thread = QThread::create([this, copy, work] {
            std::unique_ptr<Document> document(copy);
            try { ScopedFullPrecision precision; if (m_publicationState.load() >= 0) work->svg = document->toSvg().toUtf8(); }
            catch (const std::exception &e) { work->failure = QString::fromUtf8(e.what()); }
        });
        copy->moveToThread(m_thread);
        connect(m_thread, &QThread::finished, this, [this, work, request] {
            m_thread->wait(); m_thread->deleteLater(); m_thread = nullptr;
            if (m_cancelled || !work->failure.isEmpty()) { m_failure = work->failure; complete(); return; }
            start(std::move(work->svg), request);
        }, Qt::QueuedConnection);
        m_thread->start(QThread::LowPriority);
    });
    snapshot->start();
    emit progress({{"phase", "preparing"}, {"message", tr("Preparing export copy…")}});
}
void ExportTask::start(QByteArray svg, QVariantMap request, const QString &program) {
    m_packageRequest = request.contains("package");
    const auto package = request.value("package").toMap();
    m_packageName = m_packageRequest && !package.value("reportOnly").toBool() ? package.value("name").toString() : QString();
    m_native = request.contains("native") || m_packageRequest;
    if (svg.size() > MaxSvg) { m_failure = tr("The export snapshot exceeds 512 MiB."); QTimer::singleShot(0, this, &ExportTask::complete); return; }
    auto job = request.value("job").toMap(); m_folder = QDir(job.value("folder").toString()).absolutePath();
    if (!QDir().mkpath(m_folder)) { m_failure = tr("Cannot create the export folder."); QTimer::singleShot(0, this, &ExportTask::complete); return; }
    m_folder = QFileInfo(m_folder).canonicalFilePath(); m_parentIdentity = identity(m_folder);
    job["folder"] = m_folder; request["job"] = job;
    const QString resume = request.value("resumeStage").toString();
    if (!resume.isEmpty() && QFileInfo(resume).isDir() && QFileInfo(resume).absolutePath() == m_folder) {
        // Pick up where a paused export left off: what is staged stays staged.
        m_stageDir = resume; job["resume"] = true; request["job"] = job;
    } else {
        m_stage = std::make_unique<QTemporaryDir>(QDir(m_folder).filePath(m_packageRequest ? ".omavector-package-XXXXXX" : ".omavector-export-XXXXXX"));
        if (!m_stage->isValid()) { m_failure = tr("Cannot stage the export here. Check permissions and free space."); QTimer::singleShot(0, this, &ExportTask::complete); return; }
        m_stageDir = m_stage->path();
    }
    request["stage"] = m_stageDir; request["svgBytes"] = svg.size();
    m_input = QJsonDocument(QJsonObject::fromVariantMap(request)).toJson(QJsonDocument::Compact) + '\n' + svg;
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("OMAVECTOR_EXPORT_PARENT_PID", QString::number(QCoreApplication::applicationPid()));
    // Fontconfig must see the editor's original paths/cache ordering, even
    // when duplicate font families are installed. Qt/application data remains
    // isolated; the worker initializes Fontconfig before QGuiApplication.
    for (const auto *name : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"})
        env.insert(QStringLiteral("OMAVECTOR_FONT_") + name, env.value(name));
    for (const auto &kind : {QStringLiteral("config"), QStringLiteral("data"), QStringLiteral("cache"), QStringLiteral("runtime")}) {
        const QString path = m_stageDir + "/profile/" + kind; QDir().mkpath(path);
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        env.insert(kind == "runtime" ? QStringLiteral("XDG_RUNTIME_DIR") : "XDG_" + kind.toUpper() + "_HOME", path);
    }
    env.insert("QT_QPA_PLATFORM", "offscreen"); env.insert("QT_QPA_PLATFORMTHEME", ""); env.insert("QT_QUICK_BACKEND", "software");
    m_process.setProcessEnvironment(env);
#ifdef Q_OS_LINUX
    m_process.setChildProcessModifier([] { ::setsid(); ::setpriority(PRIO_PROCESS, 0, 10); });
#endif
    m_elapsed.start(); m_watchdog.start();
    m_process.setProgram(program.isEmpty() ? QCoreApplication::applicationFilePath() : program);
    m_process.setArguments({QStringLiteral("--export-worker")}); m_process.start();
    emit progress({{"phase", "preparing"}, {"message", request.contains("native") ? tr("Preparing operation…") : tr("Preparing export…")}, {"completed", 0}, {"total", 0}});
}
void ExportTask::cancel() {
    if (m_complete) return;
    int pending = 0;
    if (!m_publicationState.compare_exchange_strong(pending, -1) && pending == 1) return;
    m_cancelled = true;
    if (m_snapshot) { m_snapshot->cancel(); return; }
    if (m_process.state() != QProcess::NotRunning) stopProcess();
    else QTimer::singleShot(0, this, &ExportTask::complete);
}
void ExportTask::readOutput() {
    m_output += m_process.readAllStandardOutput();
    if (m_output.size() > MaxResultLine) { m_failure = tr("The export renderer returned too much data."); stopProcess(); return; }
    while (m_output.contains('\n')) {
        const auto end = m_output.indexOf('\n'); const auto line = m_output.left(end); m_output.remove(0, end + 1);
        const auto message = QJsonDocument::fromJson(line).object().toVariantMap();
        if (message.value("type") == "result") m_result = message;
        else if (message.value("type") == "progress" && !m_cancelled) {
            const QPointer<ExportTask> guard(this);
            emit progress(message);
            if (!guard) return;
            // Package phase boundaries are acknowledged only after the UI has
            // processed cancellation and review callbacks for that phase.
            if (m_packageRequest && message.value("wait").toBool() && !m_cancelled)
                m_process.write("continue\n");
        }
    }
}
QStringList ExportTask::publish(QString *failure) {
    const auto names = m_result.value("files").toStringList(); QSet<QString> unique; QMap<QString, QByteArray> destinations;
    if (names.isEmpty() || names.size() > 4096 || identity(m_folder) != m_parentIdentity) { *failure = tr("The export destination changed or the renderer returned no files."); return {}; }
    if (!m_packageName.isEmpty()) {
        const QString source = QDir(m_stageDir).filePath(m_packageName), destination = QDir(m_folder).filePath(m_packageName);
        const QFileInfo from(source), to(destination);
        if (names != QStringList{m_packageName} || !leafName(m_packageName) || !from.isDir() || from.isSymLink()
            || to.exists() || to.isSymLink()) { *failure = tr("The package destination already exists or the package result is invalid."); return {}; }
        if (!syncTree(source)) { *failure = tr("Cannot flush the package to storage."); return {}; }
        if (m_publicationState.load() < 0) return {};
        if (!renameNew(source, destination)) { *failure = tr("Cannot publish the package. The destination may already exist."); return {}; }
        syncPath(m_folder);
        const auto published = identity(destination);
        int pending = 0;
        if (m_publicationState.compare_exchange_strong(pending, 1)) return {destination};
        if (identity(destination) != published || !renameNew(destination, source)) {
            m_publicationKeepsStage = true;
            *failure = tr("The package destination changed during cancellation. Review %1.").arg(destination);
        }
        return {};
    }
    for (const auto &name : names) {
        if (m_publicationState.load() < 0) return {};
        const QFileInfo source(QDir(m_stageDir).filePath(name)), destination(QDir(m_folder).filePath(name));
        if (!leafName(name) || unique.contains(name) || !source.isFile() || source.isSymLink() || source.size() == 0
            || destination.isSymLink() || (destination.exists() && !destination.isFile())) { *failure = tr("Cannot replace export destination %1.").arg(name); return {}; }
        unique.insert(name);
        destinations[name] = identity(destination.absoluteFilePath());
        if (destination.exists() && !QFile::setPermissions(source.absoluteFilePath(), destination.permissions())) { *failure = tr("Cannot preserve permissions for %1.").arg(name); return {}; }
        if (!syncPath(source.absoluteFilePath())) { *failure = tr("Cannot flush %1 to storage.").arg(name); return {}; }
    }
    struct Written { QString destination, backup; QByteArray published; };
    QList<Written> changes; QStringList files;
    for (const auto &name : names) {
        if (m_publicationState.load() < 0) { *failure = tr("Export cancelled."); break; }
        const QString destination = QDir(m_folder).filePath(name), source = QDir(m_stageDir).filePath(name);
        if (identity(destination) != destinations.value(name)) { *failure = tr("The destination %1 changed during export.").arg(name); break; }
        Written change{destination, {}, {}};
        if (QFileInfo::exists(destination)) {
            change.backup = QDir(m_stageDir).filePath("previous-" + QString::number(changes.size()));
            if (!renameNew(destination, change.backup)) { *failure = tr("Cannot replace %1.").arg(name); break; }
        }
        changes << change;
        if (!change.backup.isEmpty() && identity(change.backup) != destinations.value(name)) { *failure = tr("The destination %1 changed during export.").arg(name); break; }
        if (!renameNew(source, destination)) { *failure = tr("Cannot publish %1.").arg(name); break; }
        changes.last().published = identity(destination); files << destination;
    }
    // Best effort: the renames are done, and undoing them would not help.
    if (!changes.isEmpty()) syncPath(m_folder);
    int pending = 0;
    if (failure->isEmpty() && m_publicationState.compare_exchange_strong(pending, 1)) return files;
    bool restored = true;
    for (auto it = changes.crbegin(); it != changes.crend(); ++it) {
        if (!it->published.isEmpty()) {
            if (identity(it->destination) != it->published || !QFile::remove(it->destination)) { restored = false; continue; }
        }
        if (!it->backup.isEmpty() && !renameNew(it->backup, it->destination)) restored = false;
    }
    if (!restored) { m_publicationKeepsStage = true; *failure += tr(" Some previous files could not be restored; recover them from %1.").arg(m_stageDir); }
    return {};
}
void ExportTask::complete() {
    if (m_complete || m_completing) return;
    if (m_process.state() != QProcess::NotRunning || m_snapshot || m_thread) return;
    // Progress handlers may run a nested event loop (Escape/window close).
    // Cancellation must not re-enter completion and delete this task while
    // the first completion is still notifying those handlers.
    m_completing = true;
    if (!m_cancelled && m_failure.isEmpty()) {
        m_failure = m_result.value("error").toString();
        if (m_failure.isEmpty()) {
            const QPointer<ExportTask> guard(this);
            emit progress({{"phase", "publishing"}, {"message", m_native ? tr("Finishing operation…") : tr("Finishing export…")}, {"completed", 0}, {"total", 0}});
            if (!guard) return;
            if (!m_cancelled) {
                // Only immutable job paths/results cross this boundary. The
                // worker rolls back replacements if cancellation wins the
                // publication commit; destruction joins before touching stage.
                m_thread = QThread::create([this] { m_files = publish(&m_failure); });
                connect(m_thread, &QThread::finished, this, [this] {
                    m_thread->wait(); m_thread->deleteLater(); m_thread = nullptr;
                    if (m_publicationKeepsStage) keepStage();
                    finish();
                }, Qt::QueuedConnection);
                m_thread->start(QThread::LowPriority); return;
            }
        }
    }
    finish();
}
void ExportTask::finish() {
    if (m_complete) return;
    m_complete = true; m_watchdog.stop();
    if (!m_keepStage) { m_stage.reset(); if (!m_stageDir.isEmpty() && !QFileInfo(m_stageDir).isSymLink()) QDir(m_stageDir).removeRecursively(); m_stageDir.clear(); }
    emit finished(m_files, m_result.value("warnings").toStringList(), m_failure, m_cancelled);
}

void prepareExportWorker() {
#ifdef Q_OS_LINUX
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
    const auto expectedParent = qEnvironmentVariableIntValue("OMAVECTOR_EXPORT_PARENT_PID");
    if (expectedParent > 0 && ::getppid() != expectedParent) ::_exit(1);
    // Skia's allocator reserves large sparse address ranges. RLIMIT_AS can
    // make even decommit trap; the parent supervises resident memory and time
    // in addition to document, resource and pixel limits.
    const struct rlimit core{0, 0}; ::setrlimit(RLIMIT_CORE, &core);
    if (!qEnvironmentVariableIsSet("OMAVECTOR_FONT_XDG_DATA_HOME")) return;
    QMap<QByteArray, QByteArray> isolated;
    for (const auto *name : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        isolated[name] = qgetenv(name);
        const auto original = qgetenv((QByteArray("OMAVECTOR_FONT_") + name).constData());
        if (original.isEmpty()) qunsetenv(name); else qputenv(name, original);
    }
    FcInit();
    for (auto it = isolated.cbegin(); it != isolated.cend(); ++it) {
        if (it.value().isNull()) qunsetenv(it.key().constData()); else qputenv(it.key().constData(), it.value());
    }
#endif
}

int runExportWorker() {
    QFile input; if (!input.open(stdin, QIODevice::ReadOnly)) return 1;
    const auto header = input.readLine(MaxMessages + 1);
    const auto request = QJsonDocument::fromJson(header).object().toVariantMap();
    const qint64 size = request.value("svgBytes").toLongLong();
    if (!header.endsWith('\n') || size < 1 || size > MaxSvg) return 1;
    QByteArray svg;
    while (svg.size() < size) { const auto bytes = input.read(std::min<qint64>(1024 * 1024, size - svg.size())); if (bytes.isEmpty()) return 1; svg += bytes; }
    QString failure;
    auto fail = [&](const QString &error) { report({{"type", "result"}, {"error", error}}); return 1; };
    try {
        Backend backend;
        backend.document()->filePath = request.value("filePath").toString(); backend.document()->assetBaseDir = request.value("baseDir").toString();
        if (!backend.document()->fromSvg(svg, &failure)) return fail(failure);
        backend.setSelection(request.value("selection").toStringList());
        const auto job = request.value("job").toMap();
        report({{"type", "progress"}, {"phase", "validating"}, {"message", request.contains("native") ? QObject::tr("Checking artwork resources…") : QObject::tr("Checking export resources…")}});
        if (request.contains("package")) {
            const auto package = request.value("package").toMap();
            const QString stage = request.value("stage").toString();
            QObject::connect(&backend, &Backend::error, &backend, [&](const QString &error) { failure = error; });
            if (package.value("reportOnly").toBool()) {
                auto result = backend.packageReport(); result["documentId"] = package.value("documentId");
                const auto bytes = QJsonDocument::fromVariant(result).toJson(QJsonDocument::Compact);
                QSaveFile file(QDir(stage).filePath("package-report.json"));
                if (bytes.size() > MaxMessages || !file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) return fail(QObject::tr("Cannot write the package report."));
                report({{"type", "result"}, {"files", QStringList{"package-report.json"}}}); return 0;
            }
            const auto path = backend.packageDocumentForWorker(QUrl::fromLocalFile(stage), package.value("name").toString(), [&](int value, const QString &message) {
                const bool wait = value == 65 || value == 80;
                report({{"type", "progress"}, {"phase", "packaging"}, {"message", message}, {"completed", value}, {"total", 100}, {"wait", wait}});
                if (wait && input.readLine(32) != "continue\n") throw std::runtime_error("Package supervisor disconnected.");
            });
            if (path.isEmpty()) return fail(failure.isEmpty() ? QObject::tr("Package failed.") : failure);
            report({{"type", "result"}, {"files", QStringList{QFileInfo(path).fileName()}}}); return 0;
        }
        const auto before = imageHashes(backend.document(), &failure); if (!failure.isEmpty()) return fail(failure);
        if (request.contains("native")) {
            report({{"type", "progress"}, {"phase", "working"}, {"message", QObject::tr("Computing artwork…")}});
            const auto result = NativeOperations::run(backend, request.value("native").toMap());
            if (result.contains("error")) return fail(result.value("error").toString());
            if (hashFiles(before.keys(), &failure) != before || !failure.isEmpty()) return fail(QObject::tr("A linked image changed during the operation. Try again."));
            const auto bytes = QJsonDocument::fromVariant(result).toJson(QJsonDocument::Compact);
            if (bytes.size() > MaxResult) return fail(QObject::tr("The operation result exceeds 64 MiB."));
            QSaveFile file(QDir(request.value("stage").toString()).filePath("result.json"));
            if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) return fail(QObject::tr("Cannot write the operation result."));
            report({{"type", "result"}, {"files", QStringList{"result.json"}}}); return 0;
        }
        const auto warnings = backend.validateExport(job);
        QObject::connect(&backend, &Backend::error, &backend, [&](const QString &error) { failure = error; });
        const auto files = backend.writeExportJob(job, request.value("stage").toString(), [](int done, int total, const QString &name) {
            report({{"type", "progress"}, {"phase", "rendering"}, {"message", QObject::tr("Rendering %1").arg(name)}, {"completed", done}, {"total", total}});
        });
        if (files.isEmpty()) return fail(failure.isEmpty() ? QObject::tr("Export failed.") : failure);
        report({{"type", "progress"}, {"phase", "checking"}, {"message", QObject::tr("Checking completed export…")}});
        if (imageHashes(backend.document(), &failure) != before || !failure.isEmpty()) return fail(QObject::tr("A linked image changed during export. Try the export again."));
        QStringList names; for (const auto &file : files) names << QFileInfo(file).fileName();
        report({{"type", "result"}, {"files", names}, {"warnings", warnings}}); return 0;
    } catch (const std::exception &error) { return fail(QObject::tr("Export renderer failed: %1").arg(QString::fromUtf8(error.what()))); }
}
