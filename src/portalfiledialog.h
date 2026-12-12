#pragma once

#include <QObject>
#include <QStringList>
#include <QUrl>
#include <QVariantMap>

class QDBusPendingCallWatcher;
class QDBusServiceWatcher;

struct PortalFilterRule {
    quint32 type = 0; // 0 = glob pattern, 1 = MIME type
    QString pattern;
};

struct PortalFileFilter {
    QString name;
    QList<PortalFilterRule> rules;
};

// Native Linux file/folder chooser backed directly by xdg-desktop-portal
// (org.freedesktop.portal.FileChooser over session D-Bus). Talking to the
// portal directly guarantees the user's configured system default file picker
// is used regardless of QT_QPA_PLATFORMTHEME or desktop environment, and
// recovers cleanly if the portal restarts or drops a request mid-dialog.
class PortalFileDialog : public QObject {
    Q_OBJECT
    Q_PROPERTY(FileMode fileMode READ fileMode WRITE setFileMode NOTIFY fileModeChanged)
    Q_PROPERTY(QString title READ title WRITE setTitle NOTIFY titleChanged)
    Q_PROPERTY(QStringList nameFilters READ nameFilters WRITE setNameFilters NOTIFY nameFiltersChanged)
    Q_PROPERTY(QString currentName READ currentName WRITE setCurrentName NOTIFY currentNameChanged)
    Q_PROPERTY(QUrl currentFolder READ currentFolder WRITE setCurrentFolder NOTIFY currentFolderChanged)
    Q_PROPERTY(QString defaultSuffix READ defaultSuffix WRITE setDefaultSuffix NOTIFY defaultSuffixChanged)
    Q_PROPERTY(QUrl selectedFile READ selectedFile WRITE setSelectedFile NOTIFY selectedFileChanged)
    Q_PROPERTY(QUrl selectedFolder READ selectedFile WRITE setSelectedFile NOTIFY selectedFileChanged)
    Q_PROPERTY(QString selectedPath READ selectedPath NOTIFY selectedFileChanged)
    Q_PROPERTY(int selectedNameFilterIndex READ selectedNameFilterIndex WRITE setSelectedNameFilterIndex NOTIFY selectedNameFilterIndexChanged)
    Q_PROPERTY(bool visible READ visible NOTIFY visibleChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)
    Q_PROPERTY(QUrl pendingOverwriteFile READ pendingOverwriteFile NOTIFY pendingOverwriteFileChanged)
    Q_PROPERTY(QString pendingOverwritePath READ pendingOverwritePath NOTIFY pendingOverwriteFileChanged)

public:
    enum FileMode {
        OpenFile = 0,
        SaveFile = 1,
        SelectFolder = 2
    };
    Q_ENUM(FileMode)

    explicit PortalFileDialog(QObject *parent = nullptr);
    ~PortalFileDialog() override;

    FileMode fileMode() const { return m_fileMode; }
    void setFileMode(FileMode mode);

    QString title() const { return m_title; }
    void setTitle(const QString &title);

    QStringList nameFilters() const { return m_nameFilters; }
    void setNameFilters(const QStringList &filters);

    QString currentName() const { return m_currentName; }
    void setCurrentName(const QString &name);

    QUrl currentFolder() const { return m_currentFolder; }
    void setCurrentFolder(const QUrl &folder);

    QString defaultSuffix() const { return m_defaultSuffix; }
    void setDefaultSuffix(const QString &suffix);

    QUrl selectedFile() const { return m_selectedFile; }
    void setSelectedFile(const QUrl &url);
    QString selectedPath() const;

    int selectedNameFilterIndex() const { return m_selectedNameFilterIndex; }
    void setSelectedNameFilterIndex(int index);

    bool visible() const { return m_visible || m_fallbackVisible || m_pendingOverwrite.isValid(); }
    QString lastError() const { return m_lastError; }

    // A save name the user was not shown (suffix added or changed to match
    // the chosen format) that already exists: waits for confirmOverwrite()
    // or declineOverwrite() before accepted() or rejected() is emitted.
    QUrl pendingOverwriteFile() const { return m_pendingOverwrite; }
    QString pendingOverwritePath() const { return m_pendingOverwrite.toLocalFile(); }

    Q_INVOKABLE void open();
    Q_INVOKABLE void close();
    Q_INVOKABLE void reject();

    // Used by the QML fallback wrapper when xdg-desktop-portal is absent.
    Q_INVOKABLE void setFallbackVisible(bool visible);
    Q_INVOKABLE void acceptFallback(const QUrl &url, int filterIndex = -1);
    Q_INVOKABLE void rejectFallback();

    Q_INVOKABLE void confirmOverwrite();
    Q_INVOKABLE void declineOverwrite();

    // Local path <-> file URL without string concatenation in QML.
    Q_INVOKABLE static QUrl urlFromLocalPath(const QString &path);
    Q_INVOKABLE static QString localPathFromUrl(const QUrl &url);
    // Folder and file name a fallback save dialog starts from; empty when no name is suggested.
    Q_INVOKABLE QUrl suggestedFile() const;

    // Diagnostic helpers.
    static QList<PortalFileFilter> parseNameFilters(const QStringList &filters);
    static void setTestPortalService(const QString &service);
    static QString testPortalService();

signals:
    void fileModeChanged();
    void titleChanged();
    void nameFiltersChanged();
    void currentNameChanged();
    void currentFolderChanged();
    void defaultSuffixChanged();
    void selectedFileChanged();
    void selectedNameFilterIndexChanged();
    void visibleChanged();
    void lastErrorChanged();
    void pendingOverwriteFileChanged();

    void accepted();
    void rejected();
    void failed(const QString &message);
    void portalUnavailable();
    void cancelFallback();
    void overwriteConfirmationNeeded(const QUrl &file);

private slots:
    void handlePortalResponse(uint response, const QVariantMap &results);
    void handlePortalOwnerChanged(const QString &service, const QString &oldOwner, const QString &newOwner);

private:
    void setVisibleInternal(bool visible);
    void setLastError(const QString &message);
    void closeActivePortalRequest(bool sendClose);
    QUrl applyDefaultSuffix(const QUrl &url) const;
    QUrl applyFilterSuffix(const QUrl &url) const;
    void setPendingOverwrite(const QUrl &url);
    void hideChoosers();
    void endRequest();
    void finishSelection(const QUrl &chosen);
    void failRequest(const QString &message);
    QString defaultTitle() const;

    FileMode m_fileMode = OpenFile;
    QString m_title;
    QStringList m_nameFilters;
    QString m_currentName;
    QUrl m_currentFolder;
    QString m_defaultSuffix;
    QUrl m_selectedFile;
    int m_selectedNameFilterIndex = 0;
    bool m_visible = false;
    bool m_fallbackVisible = false;
    QString m_lastError;
    QUrl m_pendingOverwrite;
    // True from open() until accepted() or rejected() has been emitted for it.
    bool m_awaitingResult = false;
    // Format filter shown when the dialog opened; -1 when no dialog is open.
    int m_filterIndexAtOpen = -1;

    QString m_portalService;
    QString m_requestPath;
    QList<PortalFileFilter> m_activeFilters;
    QDBusPendingCallWatcher *m_pendingWatcher = nullptr;
    QDBusServiceWatcher *m_serviceWatcher = nullptr;
};

Q_DECLARE_METATYPE(PortalFilterRule)
Q_DECLARE_METATYPE(QList<PortalFilterRule>)
Q_DECLARE_METATYPE(PortalFileFilter)
Q_DECLARE_METATYPE(QList<PortalFileFilter>)

#ifdef OMAVECTOR_HAS_DBUS
class QDBusArgument;
QDBusArgument &operator<<(QDBusArgument &arg, const PortalFilterRule &rule);
const QDBusArgument &operator>>(const QDBusArgument &arg, PortalFilterRule &rule);
QDBusArgument &operator<<(QDBusArgument &arg, const PortalFileFilter &filter);
const QDBusArgument &operator>>(const QDBusArgument &arg, PortalFileFilter &filter);
#endif
