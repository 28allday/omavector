#include "desktoptheme.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QQmlEngine>

namespace {
QString base() { return QDir::homePath() + QStringLiteral("/.local/state/omarchy/current"); }
}

QString DesktopTheme::themeFile(const QString &home)
{
    return home + QStringLiteral("/.local/state/omarchy/current/theme/colors.toml");
}

DesktopTheme::DesktopTheme(QObject *parent) : QObject(parent)
{
    connect(&m_watch, &QFileSystemWatcher::fileChanged, this, [this] { reload(); });
    connect(&m_watch, &QFileSystemWatcher::directoryChanged, this, [this] { reload(); });
    reload();
}

void DesktopTheme::rearm()
{
    const QStringList had = m_watch.files() + m_watch.directories();
    if (!had.isEmpty()) m_watch.removePaths(had);
    // The parent matters as much as the target: setting a theme REPLACES
    // the `current` symlink, which leaves the inode behind it untouched, so a
    // watcher armed only on the target hears nothing. The directory holding
    // the link does get the event, and that is what makes a theme change
    // repaint a running window.
    for (const QString &p : { QFileInfo(base()).path(), base(),
                              base() + QStringLiteral("/theme"),
                              base() + QStringLiteral("/theme/colors.toml") })
        if (QFileInfo::exists(p)) m_watch.addPath(p);
}

void DesktopTheme::reload()
{
    rearm();
    const QColor found = read();
    const QColor want = found.isValid() ? found : fixedAccent();
    const bool follow = found.isValid();
    if (want == m_accent && follow == m_following) return;
    m_accent = want; m_following = follow;
    emit accentChanged();
}

// A twenty line reader beats a TOML dependency, and matches what the
// first-party Omarchy apps do: skip blanks and comments, split on the
// first '=', strip one layer of quotes, and validate before believing it.
QColor DesktopTheme::read()
{
    QFile f(themeFile(QDir::homePath()));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
    while (!f.atEnd()) {
        const QByteArray line = f.readLine().trimmed();
        if (line.isEmpty() || line.startsWith('#')) continue;
        const int eq = line.indexOf('=');
        if (eq < 0 || line.left(eq).trimmed() != "accent") continue;
        QString v = QString::fromUtf8(line.mid(eq + 1).trimmed());
        if (v.size() >= 2 && (v.front() == QLatin1Char('"') || v.front() == QLatin1Char('\'')) &&
            v.back() == v.front())
            v = v.mid(1, v.size() - 2);
        const QColor c = QColor::fromString(v);
        return c.isValid() ? c : QColor();
    }
    return {};
}

// Registered at application startup rather than beside the canvas types in
// main.cpp: every window builds its own QQmlApplicationEngine, and Theme.qml — a singleton every one of them imports —
// would fail to load wherever the registration had been forgotten.
//
// The instance is made on first use (after QGuiApplication exists, so the
// file watcher has an event loop) and shared by every engine, which is why
// it is C++-owned and outlives them all.
static void registerDesktopTheme()
{
    qmlRegisterSingletonType<DesktopTheme>(
        "OmaVector.Desktop", 1, 0, "OmarchyTheme",
        [](QQmlEngine *, QJSEngine *) -> QObject * {
            static DesktopTheme *theme = new DesktopTheme;
            QQmlEngine::setObjectOwnership(theme, QQmlEngine::CppOwnership);
            return theme;
        });
}
Q_COREAPP_STARTUP_FUNCTION(registerDesktopTheme)
