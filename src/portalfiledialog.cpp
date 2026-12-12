#include "portalfiledialog.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QtQml/qqml.h>
#include <algorithm>
#include <atomic>
#include <mutex>

#ifdef OMAVECTOR_HAS_DBUS
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#endif

#ifdef OMAVECTOR_HAS_DBUS
QDBusArgument &operator<<(QDBusArgument &arg, const PortalFilterRule &rule) {
    arg.beginStructure();
    arg << rule.type << rule.pattern;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, PortalFilterRule &rule) {
    arg.beginStructure();
    arg >> rule.type >> rule.pattern;
    arg.endStructure();
    return arg;
}

QDBusArgument &operator<<(QDBusArgument &arg, const PortalFileFilter &filter) {
    arg.beginStructure();
    arg << filter.name << filter.rules;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, PortalFileFilter &filter) {
    arg.beginStructure();
    arg >> filter.name >> filter.rules;
    arg.endStructure();
    return arg;
}
#endif

namespace {

std::atomic<quint64> s_tokenCounter{0};
QString s_testPortalService;

#ifdef OMAVECTOR_HAS_DBUS
const QString kDefaultPortalService = QStringLiteral("org.freedesktop.portal.Desktop");
const QString kPortalPath = QStringLiteral("/org/freedesktop/portal/desktop");
const QString kFileChooserInterface = QStringLiteral("org.freedesktop.portal.FileChooser");
const QString kRequestInterface = QStringLiteral("org.freedesktop.portal.Request");

void ensurePortalMetaTypes() {
    static std::once_flag once;
    std::call_once(once, [] {
        qDBusRegisterMetaType<PortalFilterRule>();
        qDBusRegisterMetaType<QList<PortalFilterRule>>();
        qDBusRegisterMetaType<PortalFileFilter>();
        qDBusRegisterMetaType<QList<PortalFileFilter>>();
    });
}

#endif

// Lower-case suffixes a name filter such as "Images (*.png *.jpg)" names.
QStringList filterSuffixes(const QString &filter) {
    QStringList result;
    const QList<PortalFileFilter> parsed = PortalFileDialog::parseNameFilters({filter});
    if (parsed.isEmpty()) return result;
    static const QRegularExpression plainRe(QStringLiteral(R"(^\*\.([^*?\[\]/]+)$)"));
    for (const PortalFilterRule &rule : parsed.first().rules) {
        const auto match = plainRe.match(rule.pattern);
        if (!match.hasMatch()) continue;
        const QString suffix = match.captured(1).toLower();
        if (!result.contains(suffix)) result << suffix;
    }
    return result;
}

} // namespace

PortalFileDialog::PortalFileDialog(QObject *parent)
    : QObject(parent) {
#ifdef OMAVECTOR_HAS_DBUS
    ensurePortalMetaTypes();
#endif
}

PortalFileDialog::~PortalFileDialog() {
    closeActivePortalRequest(true);
}

void PortalFileDialog::setTestPortalService(const QString &service) {
    s_testPortalService = service;
}

QString PortalFileDialog::testPortalService() {
    return s_testPortalService;
}

void PortalFileDialog::setFileMode(FileMode mode) {
    if (m_fileMode == mode) return;
    m_fileMode = mode;
    emit fileModeChanged();
}

void PortalFileDialog::setTitle(const QString &title) {
    if (m_title == title) return;
    m_title = title;
    emit titleChanged();
}

void PortalFileDialog::setNameFilters(const QStringList &filters) {
    if (m_nameFilters == filters) return;
    m_nameFilters = filters;
    emit nameFiltersChanged();
}

void PortalFileDialog::setCurrentName(const QString &name) {
    if (m_currentName == name) return;
    m_currentName = name;
    emit currentNameChanged();
}

void PortalFileDialog::setCurrentFolder(const QUrl &folder) {
    if (m_currentFolder == folder) return;
    m_currentFolder = folder;
    emit currentFolderChanged();
}

void PortalFileDialog::setDefaultSuffix(const QString &suffix) {
    if (m_defaultSuffix == suffix) return;
    m_defaultSuffix = suffix;
    emit defaultSuffixChanged();
}

void PortalFileDialog::setSelectedFile(const QUrl &url) {
    if (m_selectedFile == url) return;
    m_selectedFile = url;
    emit selectedFileChanged();
}

QString PortalFileDialog::selectedPath() const {
    if (!m_selectedFile.isValid()) return {};
    return m_selectedFile.isLocalFile() ? m_selectedFile.toLocalFile() : m_selectedFile.toString();
}

void PortalFileDialog::setSelectedNameFilterIndex(int index) {
    if (m_selectedNameFilterIndex == index) return;
    m_selectedNameFilterIndex = index;
    emit selectedNameFilterIndexChanged();
}

void PortalFileDialog::setVisibleInternal(bool visible) {
    const bool wasVisible = this->visible();
    m_visible = visible;
    if (wasVisible != this->visible()) emit visibleChanged();
}

void PortalFileDialog::setLastError(const QString &message) {
    if (m_lastError == message) return;
    m_lastError = message;
    emit lastErrorChanged();
}

void PortalFileDialog::setFallbackVisible(bool visible) {
    const bool wasVisible = this->visible();
    m_fallbackVisible = visible;
    if (visible) m_awaitingResult = true;
    if (wasVisible != this->visible()) emit visibleChanged();
}

void PortalFileDialog::setPendingOverwrite(const QUrl &url) {
    if (m_pendingOverwrite == url) return;
    const bool wasVisible = this->visible();
    m_pendingOverwrite = url;
    emit pendingOverwriteFileChanged();
    if (wasVisible != this->visible()) emit visibleChanged();
}

void PortalFileDialog::hideChoosers() {
    const bool wasVisible = this->visible();
    m_visible = false;
    m_fallbackVisible = false;
    if (wasVisible != this->visible()) emit visibleChanged();
}

void PortalFileDialog::endRequest() {
    m_awaitingResult = false;
    m_filterIndexAtOpen = -1;
}

void PortalFileDialog::failRequest(const QString &message) {
    setPendingOverwrite({});
    hideChoosers();
    endRequest();
    setLastError(message);
    emit failed(message);
    emit rejected();
}

QUrl PortalFileDialog::urlFromLocalPath(const QString &path) {
    return path.isEmpty() ? QUrl() : QUrl::fromLocalFile(path);
}

QString PortalFileDialog::localPathFromUrl(const QUrl &url) {
    if (!url.isValid()) return {};
    return url.isLocalFile() ? url.toLocalFile() : url.toString();
}

QUrl PortalFileDialog::suggestedFile() const {
    if (m_fileMode != SaveFile || m_currentName.isEmpty()) return {};
    QString folder = m_currentFolder.isLocalFile() ? m_currentFolder.toLocalFile() : QString();
    if (folder.isEmpty() || !QDir(folder).exists())
        folder = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    if (folder.isEmpty() || !QDir(folder).exists()) folder = QDir::homePath();
    return QUrl::fromLocalFile(QDir(folder).absoluteFilePath(m_currentName));
}

QString PortalFileDialog::defaultTitle() const {
    switch (m_fileMode) {
    case SaveFile: return tr("Save file");
    case SelectFolder: return tr("Choose folder");
    case OpenFile:
    default: return tr("Open file");
    }
}

QList<PortalFileFilter> PortalFileDialog::parseNameFilters(const QStringList &filters) {
    QList<PortalFileFilter> result;
    static const QRegularExpression parenRe(QStringLiteral(R"(^(.*)\(([^()]*)\)\s*$)"));
    static const QRegularExpression splitRe(QStringLiteral(R"([\s;]+)"));
    for (const QString &raw : filters) {
        const QString trimmed = raw.trimmed();
        if (trimmed.isEmpty()) continue;
        PortalFileFilter entry;
        QString patternsText;
        const auto match = parenRe.match(trimmed);
        if (match.hasMatch()) {
            entry.name = match.captured(1).trimmed();
            patternsText = match.captured(2).trimmed();
        } else {
            entry.name = trimmed;
            patternsText = trimmed;
        }
        if (entry.name.isEmpty()) entry.name = trimmed;
        QStringList seen;
        for (const QString &token : patternsText.split(splitRe, Qt::SkipEmptyParts)) {
            const QString pat = (token == QLatin1String("*.*")) ? QStringLiteral("*") : token;
            if (!seen.contains(pat)) {
                seen << pat;
                entry.rules.append(PortalFilterRule{0u, pat});
            }
            // Add uppercase glob twin (e.g. *.SVG alongside *.svg) so
            // case-sensitive portal backends still display uppercase files.
            if (pat.startsWith(QLatin1String("*.")) && pat.size() > 2) {
                const QString upper = QStringLiteral("*.") + pat.mid(2).toUpper();
                if (upper != pat && !seen.contains(upper)) {
                    seen << upper;
                    entry.rules.append(PortalFilterRule{0u, upper});
                }
            }
        }
        if (!entry.rules.isEmpty()) result.append(entry);
    }
    return result;
}

QUrl PortalFileDialog::applyDefaultSuffix(const QUrl &url) const {
    if (m_fileMode != SaveFile || !url.isLocalFile() || m_defaultSuffix.isEmpty()) return url;
    QString local = url.toLocalFile();
    const QString fileName = QFileInfo(local).fileName();
    if (!fileName.isEmpty() && !fileName.contains(QLatin1Char('.'))) {
        QString suffix = m_defaultSuffix;
        while (suffix.startsWith(QLatin1Char('.'))) suffix.remove(0, 1);
        if (!suffix.isEmpty()) {
            local += QLatin1Char('.') + suffix;
            return QUrl::fromLocalFile(local);
        }
    }
    return url;
}

// When the format filter was changed while the dialog was open, a name still
// carrying another listed format's suffix follows the chosen format. A name
// with an unrelated suffix, or a filter left alone, is kept as typed.
QUrl PortalFileDialog::applyFilterSuffix(const QUrl &url) const {
    if (m_fileMode != SaveFile || !url.isLocalFile()) return url;
    if (m_filterIndexAtOpen < 0 || m_selectedNameFilterIndex == m_filterIndexAtOpen) return url;
    const QStringList chosen = filterSuffixes(m_nameFilters.value(m_selectedNameFilterIndex));
    if (chosen.isEmpty()) return url;
    QString local = url.toLocalFile();
    const QString typed = QFileInfo(local).suffix();
    if (typed.isEmpty() || chosen.contains(typed.toLower())) return url;
    bool listed = false;
    for (const QString &filter : m_nameFilters) {
        if (filterSuffixes(filter).contains(typed.toLower())) { listed = true; break; }
    }
    if (!listed) return url;
    local.chop(typed.size());
    local += chosen.first();
    return QUrl::fromLocalFile(local);
}

void PortalFileDialog::finishSelection(const QUrl &chosen) {
    if (!chosen.isLocalFile()) {
        failRequest(tr("That location is not a file on this computer. Choose a local file or folder."));
        return;
    }
    const QUrl resolved = applyDefaultSuffix(applyFilterSuffix(chosen));
    const bool askFirst = m_fileMode == SaveFile
        && resolved.toLocalFile() != chosen.toLocalFile()
        && QFileInfo::exists(resolved.toLocalFile());
    m_filterIndexAtOpen = -1;
    if (askFirst) {
        // Set before hiding the chooser so `visible` stays true throughout.
        setPendingOverwrite(resolved);
        hideChoosers();
        emit overwriteConfirmationNeeded(resolved);
        return;
    }
    setPendingOverwrite({});
    if (m_selectedFile != resolved) {
        m_selectedFile = resolved;
        emit selectedFileChanged();
    }
    hideChoosers();
    endRequest();
    emit accepted();
}

void PortalFileDialog::confirmOverwrite() {
    if (!m_pendingOverwrite.isValid()) return;
    const QUrl file = m_pendingOverwrite;
    if (m_selectedFile != file) {
        m_selectedFile = file;
        emit selectedFileChanged();
    }
    setPendingOverwrite({});
    endRequest();
    emit accepted();
}

void PortalFileDialog::declineOverwrite() {
    if (!m_pendingOverwrite.isValid()) return;
    setPendingOverwrite({});
    endRequest();
    emit rejected();
}

void PortalFileDialog::open() {
    setLastError({});
    setPendingOverwrite({});
    // Each save starts on the first format, not the one chosen last time.
    if (m_fileMode == SaveFile) setSelectedNameFilterIndex(0);
    m_filterIndexAtOpen = m_selectedNameFilterIndex;
    m_awaitingResult = true;

    // On the offscreen/minimal platforms with no explicit portal
    // service, enter a clean virtual open state without contacting the host
    // desktop's real file chooser.
    const QString platform = QGuiApplication::platformName();
    if (s_testPortalService.isEmpty()
        && (platform == QLatin1String("offscreen") || platform == QLatin1String("minimal"))) {
        setVisibleInternal(true);
        return;
    }

#ifdef OMAVECTOR_HAS_DBUS
    // Close any stale in-flight request before opening a new one so an
    // unanswered or abandoned portal dialog can never wedge Open/Save.
    if (m_visible || !m_requestPath.isEmpty() || m_pendingWatcher) {
        closeActivePortalRequest(true);
    }

    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        setVisibleInternal(false);
        emit portalUnavailable();
        return;
    }

    const QString service = s_testPortalService.isEmpty() ? kDefaultPortalService : s_testPortalService;
    const QString token = QStringLiteral("omavector_%1_%2")
        .arg(QCoreApplication::applicationPid())
        .arg(++s_tokenCounter);
    QString sender = bus.baseService();
    if (sender.startsWith(QLatin1Char(':'))) sender.remove(0, 1);
    sender.replace(QLatin1Char('.'), QLatin1Char('_'));
    const QString expectedPath = QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2")
        .arg(sender, token);

    if (!bus.connect(service, expectedPath, kRequestInterface, QStringLiteral("Response"),
                     this, SLOT(handlePortalResponse(uint,QVariantMap)))) {
        setVisibleInternal(false);
        emit portalUnavailable();
        return;
    }

    m_portalService = service;
    m_requestPath = expectedPath;
    m_activeFilters = (m_fileMode == SelectFolder) ? QList<PortalFileFilter>{} : parseNameFilters(m_nameFilters);

    if (!m_serviceWatcher) {
        m_serviceWatcher = new QDBusServiceWatcher(service, bus, QDBusServiceWatcher::WatchForOwnerChange, this);
        connect(m_serviceWatcher, &QDBusServiceWatcher::serviceOwnerChanged,
                this, &PortalFileDialog::handlePortalOwnerChanged);
    } else {
        m_serviceWatcher->setWatchedServices({service});
    }

    QVariantMap options;
    options.insert(QStringLiteral("handle_token"), token);
    options.insert(QStringLiteral("modal"), true);
    if (m_fileMode == SelectFolder) {
        options.insert(QStringLiteral("directory"), true);
    } else if (m_fileMode == OpenFile) {
        options.insert(QStringLiteral("multiple"), false);
        options.insert(QStringLiteral("directory"), false);
    }
    if (m_fileMode != SelectFolder && !m_activeFilters.isEmpty()) {
        options.insert(QStringLiteral("filters"), QVariant::fromValue(m_activeFilters));
        const int idx = std::clamp(m_selectedNameFilterIndex, 0, int(m_activeFilters.size()) - 1);
        options.insert(QStringLiteral("current_filter"), QVariant::fromValue(m_activeFilters.at(idx)));
    }
    if (m_fileMode == SaveFile && !m_currentName.isEmpty()) {
        options.insert(QStringLiteral("current_name"), m_currentName);
    }
    if (m_currentFolder.isValid()) {
        const QString dirPath = m_currentFolder.isLocalFile()
            ? m_currentFolder.toLocalFile()
            : m_currentFolder.toString();
        if (!dirPath.isEmpty() && QDir(dirPath).exists()) {
            QByteArray encoded = QFile::encodeName(QDir(dirPath).absolutePath());
            encoded.append('\0');
            options.insert(QStringLiteral("current_folder"), encoded);
        }
    }

    const QString method = (m_fileMode == SaveFile)
        ? QStringLiteral("SaveFile")
        : QStringLiteral("OpenFile");
    QDBusMessage msg = QDBusMessage::createMethodCall(service, kPortalPath, kFileChooserInterface, method);
    // Passing an empty parent_window matches Omarchy's native portal pickers
    // (Omacut/Omawrite) and works across Folio, GTK, KDE and Hyprland without
    // relying on frameless-window xdg_foreign handle export.
    msg << QString() << (m_title.isEmpty() ? defaultTitle() : m_title) << options;

    setVisibleInternal(true);

    QDBusPendingCall pending = bus.asyncCall(msg);
    auto *watcher = new QDBusPendingCallWatcher(pending, this);
    m_pendingWatcher = watcher;
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher] {
        if (watcher != m_pendingWatcher) {
            watcher->deleteLater();
            return;
        }
        m_pendingWatcher = nullptr;
        const QDBusPendingReply<QDBusObjectPath> reply = *watcher;
        watcher->deleteLater();

        if (!m_visible) return;

        if (reply.isError()) {
            // No Request handle exists yet, so no system chooser is showing:
            // whatever went wrong, the built-in dialog can take over.
            closeActivePortalRequest(false);
            setVisibleInternal(false);
            emit portalUnavailable();
            return;
        }

        const QString actualPath = reply.value().path();
        if (!actualPath.isEmpty() && actualPath != m_requestPath) {
            QDBusConnection bus = QDBusConnection::sessionBus();
            bus.disconnect(m_portalService, m_requestPath, kRequestInterface, QStringLiteral("Response"),
                           this, SLOT(handlePortalResponse(uint,QVariantMap)));
            m_requestPath = actualPath;
            bus.connect(m_portalService, m_requestPath, kRequestInterface, QStringLiteral("Response"),
                        this, SLOT(handlePortalResponse(uint,QVariantMap)));
        }
    });
#else
    emit portalUnavailable();
#endif
}

void PortalFileDialog::close() {
    reject();
}

void PortalFileDialog::reject() {
    const bool wasFallbackVisible = m_fallbackVisible;
    closeActivePortalRequest(true);
    setPendingOverwrite({});
    setVisibleInternal(false);
    // Closing the fallback may report its own cancel through rejectFallback().
    if (wasFallbackVisible) emit cancelFallback();
    if (!m_awaitingResult) return;
    endRequest();
    emit rejected();
}

void PortalFileDialog::acceptFallback(const QUrl &url, int filterIndex) {
    if (filterIndex >= 0) setSelectedNameFilterIndex(filterIndex);
    finishSelection(url);
}

void PortalFileDialog::rejectFallback() {
    // The fallback may already have reported visible == false, so the open
    // request, not the visible flag, decides whether a cancel is still owed.
    setFallbackVisible(false);
    if (!m_awaitingResult) return;
    endRequest();
    emit rejected();
}

void PortalFileDialog::closeActivePortalRequest(bool sendClose) {
#ifdef OMAVECTOR_HAS_DBUS
    if (m_pendingWatcher) {
        m_pendingWatcher->disconnect(this);
        m_pendingWatcher->deleteLater();
        m_pendingWatcher = nullptr;
    }
    if (m_serviceWatcher) {
        m_serviceWatcher->setWatchedServices({});
    }
    if (!m_requestPath.isEmpty()) {
        QDBusConnection bus = QDBusConnection::sessionBus();
        bus.disconnect(m_portalService, m_requestPath, kRequestInterface, QStringLiteral("Response"),
                       this, SLOT(handlePortalResponse(uint,QVariantMap)));
        if (sendClose && bus.isConnected()) {
            QDBusMessage closeMsg = QDBusMessage::createMethodCall(
                m_portalService, m_requestPath, kRequestInterface, QStringLiteral("Close"));
            bus.asyncCall(closeMsg);
        }
        m_requestPath.clear();
    }
    m_portalService.clear();
    m_activeFilters.clear();
#else
    Q_UNUSED(sendClose);
#endif
}

void PortalFileDialog::handlePortalResponse(uint response, const QVariantMap &results) {
#ifdef OMAVECTOR_HAS_DBUS
    if (!m_visible) return;
    const QList<PortalFileFilter> filters = m_activeFilters;
    closeActivePortalRequest(false);

    if (response == 1) {
        setVisibleInternal(false);
        endRequest();
        emit rejected();
        return;
    }
    if (response != 0) {
        failRequest(tr("The system file chooser closed without a result. Try again."));
        return;
    }

    const QStringList uris = results.value(QStringLiteral("uris")).toStringList();
    if (uris.isEmpty()) {
        setVisibleInternal(false);
        endRequest();
        emit rejected();
        return;
    }

    // Update selectedNameFilterIndex before applying defaultSuffix so QML
    // bindings (such as Save As's format suffix) settle for the chosen filter.
    if (results.contains(QStringLiteral("current_filter")) && !filters.isEmpty()) {
        const QVariant fv = results.value(QStringLiteral("current_filter"));
        if (fv.canConvert<QDBusArgument>()) {
            PortalFileFilter chosen;
            const QDBusArgument arg = fv.value<QDBusArgument>();
            arg >> chosen;
            const QString chosenName = chosen.name.trimmed();
            for (int i = 0; i < filters.size(); ++i) {
                if (filters.at(i).name.trimmed() == chosenName) {
                    setSelectedNameFilterIndex(i);
                    break;
                }
            }
        }
    }

    QUrl url(uris.first());
    if (url.scheme().isEmpty()) url = QUrl::fromLocalFile(uris.first());
    finishSelection(url);
#else
    Q_UNUSED(response);
    Q_UNUSED(results);
#endif
}

void PortalFileDialog::handlePortalOwnerChanged(const QString &service, const QString &oldOwner, const QString &newOwner) {
    Q_UNUSED(service);
    if (!m_visible) return;
    // If the portal service vanished or was replaced while our dialog was open,
    // our request handle is no longer valid — reset state so the user can retry.
    if (!oldOwner.isEmpty() && oldOwner != newOwner) {
        closeActivePortalRequest(false);
        failRequest(tr("The system file chooser disconnected. Try again."));
    }
}

namespace {
void registerPortalFileDialog() {
    qmlRegisterType<PortalFileDialog>("OmaVector.System", 1, 0, "PortalFileDialog");
}
}
Q_COREAPP_STARTUP_FUNCTION(registerPortalFileDialog)
