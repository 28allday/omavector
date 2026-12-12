#pragma once
#include <QColor>
#include <QFileSystemWatcher>
#include <QObject>

// Follows the Omarchy theme's ACCENT, and nothing else.
//
// The rest of the palette stays fixed on purpose. A drawing surface has to
// be colour-stable: a surround that changes hue changes how you read the
// artwork in front of it, which is why every editor worth the name pins
// neutral greys. So the desktop gets to colour the chrome — buttons,
// selection, guides, focus — and never the pasteboard or the panels around
// it. See the note atop src/qml/OmaVector/Ui/Theme.qml.
//
// Three things this has to survive:
//   · a theme change REPLACES the `current` symlink, so a watcher armed on the
//     old target goes deaf — re-arm all three paths on every change;
//   · the path does not exist at all on plain Arch, where the app must
//     still look finished — hence the fallback to the fixed Oma accent;
//   · the value can be junk, so it is validated before it is believed.
class DesktopTheme : public QObject {
    Q_OBJECT
    Q_PROPERTY(QColor accent READ accent NOTIFY accentChanged)
    Q_PROPERTY(bool following READ following NOTIFY accentChanged)
public:
    explicit DesktopTheme(QObject *parent = nullptr);
    QColor accent() const { return m_accent; }
    bool following() const { return m_following; }
    // The colour the app wears when there is no Omarchy theme to follow.
    static QColor fixedAccent() { return QColor(0x27, 0xC2, 0xFF); }
    // Where the accent is read from, under the given home directory.
    static QString themeFile(const QString &home);
signals:
    void accentChanged();
private:
    void rearm();
    void reload();
    static QColor read();
    QFileSystemWatcher m_watch;
    QColor m_accent = fixedAccent();
    bool m_following = false;
};
