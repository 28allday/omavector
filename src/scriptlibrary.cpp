#include "scriptlibrary.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QUuid>
#include <algorithm>

namespace {
constexpr qint64 maxLibraryBytes = 16 * 1024 * 1024;
constexpr qint64 maxScriptBytes = 1024 * 1024;
QVariantMap result(const QString &error = {}) { return {{QStringLiteral("ok"), error.isEmpty()}, {QStringLiteral("error"), error}}; }
QVariantList examples() {
    QVariantList out;
    const QStringList ids{QStringLiteral("selection-report"), QStringLiteral("outline-selection"), QStringLiteral("circle-grid")};
    const QStringList names{QObject::tr("Selection report"), QObject::tr("Outline selection"), QObject::tr("Circle grid")};
    const QStringList descriptions{QObject::tr("Print the selected object IDs without editing artwork."), QObject::tr("Give selected objects a cyan 2 px stroke."), QObject::tr("Create a 6 by 4 grid of circles.")};
    for (int i = 0; i < ids.size(); ++i) {
        QFile f(QStringLiteral(":/scripts/%1.js").arg(ids[i])); if (!f.open(QIODevice::ReadOnly)) continue;
        out << QVariantMap{{QStringLiteral("id"), QStringLiteral("example:") + ids[i]}, {QStringLiteral("name"), names[i]}, {QStringLiteral("source"), QString::fromUtf8(f.readAll())}, {QStringLiteral("description"), descriptions[i]}, {QStringLiteral("builtin"), true}};
    }
    return out;
}
int indexOf(const QVariantList &items, const QString &id) {
    for (int i = 0; i < items.size(); ++i) if (items[i].toMap().value(QStringLiteral("id")) == id) return i;
    return -1;
}
}

ScriptLibrary::ScriptLibrary(QObject *parent, const QString &file) : QObject(parent),
    m_file(file.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/script-library.json") : file) { refresh(); }

bool ScriptLibrary::read(QVariantList &items, QString &error) const {
    QFile f(m_file); items.clear(); error.clear();
    if (!f.exists()) return true;
    if (!f.open(QIODevice::ReadOnly)) { error = tr("Cannot read the script library: %1").arg(f.errorString()); return false; }
    if (f.size() > maxLibraryBytes) { error = tr("The script library exceeds 16 MiB."); return false; }
    QJsonParseError parse; const auto json = QJsonDocument::fromJson(f.readAll(), &parse);
    const auto root = json.object();
    if (parse.error != QJsonParseError::NoError || root.value(QStringLiteral("version")).toInt() != 1 || !root.value(QStringLiteral("scripts")).isArray()) {
        error = tr("The script library is damaged or uses an unsupported version. The file has been left untouched."); return false;
    }
    QSet<QString> ids, names;
    for (const QJsonValue &v : root.value(QStringLiteral("scripts")).toArray()) {
        const auto o = v.toObject();
        const QString id = o.value(QStringLiteral("id")).toString(), name = o.value(QStringLiteral("name")).toString().trimmed(), source = o.value(QStringLiteral("source")).toString();
        if (QUuid(id).isNull() || ids.contains(id) || name.isEmpty() || name.size() > 100 || names.contains(name.toCaseFolded()) || !o.value(QStringLiteral("source")).isString() || source.toUtf8().size() > maxScriptBytes) {
            error = tr("The script library contains an invalid entry. The file has been left untouched."); items.clear(); return false;
        }
        ids.insert(id); names.insert(name.toCaseFolded());
        items << QVariantMap{{QStringLiteral("id"), id}, {QStringLiteral("name"), name}, {QStringLiteral("source"), source}, {QStringLiteral("builtin"), false}};
    }
    return true;
}
void ScriptLibrary::refresh() {
    QVariantList items; QString error; read(items, error);
    if (items == m_saved && error == m_error) return;
    m_saved = items; m_error = error; emit changed();
}
QVariantList ScriptLibrary::entries() const {
    QVariantList out = m_saved;
    std::sort(out.begin(), out.end(), [](const QVariant &a, const QVariant &b) { return QString::localeAwareCompare(a.toMap().value(QStringLiteral("name")).toString(), b.toMap().value(QStringLiteral("name")).toString()) < 0; });
    return out + examples();
}
QVariantMap ScriptLibrary::entry(const QString &id) const { const auto list = entries(); const int at = indexOf(list, id); return at < 0 ? QVariantMap() : list[at].toMap(); }

QVariantMap ScriptLibrary::mutate(const std::function<QString(QVariantList &)> &edit) {
    if (!QDir().mkpath(QFileInfo(m_file).absolutePath())) return result(tr("Cannot create the script library folder."));
    QLockFile lock(m_file + QStringLiteral(".lock"));
    if (!lock.tryLock(0)) return result(tr("Another window is updating the script library. Try again."));
    QVariantList items; QString error;
    if (!read(items, error)) { m_error = error; emit changed(); return result(error); }
    error = edit(items); if (!error.isEmpty()) return result(error);
    const QByteArray bytes = QJsonDocument(QJsonObject{{QStringLiteral("version"), 1}, {QStringLiteral("scripts"), QJsonArray::fromVariantList(items)}}).toJson();
    if (bytes.size() > maxLibraryBytes) return result(tr("The script library exceeds 16 MiB."));
    QSaveFile f(m_file);
    if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size() || !f.commit()) return result(tr("Cannot save the script library: %1").arg(f.errorString()));
    m_saved = items; m_error.clear(); emit changed(); return result();
}
QVariantMap ScriptLibrary::save(const QString &id, const QString &nameIn, const QString &source) {
    const QString name = nameIn.trimmed();
    if (name.isEmpty() || name.size() > 100) return result(tr("Use a script name between 1 and 100 characters."));
    if (source.trimmed().isEmpty()) return result(tr("Enter some JavaScript before saving."));
    if (source.toUtf8().size() > maxScriptBytes) return result(tr("A script can contain up to 1 MiB of source."));
    const QString target = id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : id;
    auto r = mutate([&](QVariantList &items) -> QString {
        const int at = indexOf(items, target);
        if (!id.isEmpty() && at < 0) return tr("This script is no longer in the library. Save a copy instead.");
        for (const QVariant &v : items) { const auto item = v.toMap(); if (item.value(QStringLiteral("id")) != target && item.value(QStringLiteral("name")).toString().toCaseFolded() == name.toCaseFolded()) return tr("A script with this name already exists."); }
        const QVariantMap item{{QStringLiteral("id"), target}, {QStringLiteral("name"), name}, {QStringLiteral("source"), source}, {QStringLiteral("builtin"), false}};
        if (at < 0) items << item; else items[at] = item;
        return {};
    });
    if (r.value(QStringLiteral("ok")).toBool()) r.insert(QStringLiteral("id"), target);
    return r;
}
QVariantMap ScriptLibrary::remove(const QString &id) {
    QVariantMap removed;
    auto r = mutate([&](QVariantList &items) -> QString { const int at = indexOf(items, id); if (at < 0) return tr("This saved script is no longer in the library."); removed = items.takeAt(at).toMap(); return {}; });
    if (r.value(QStringLiteral("ok")).toBool()) { m_deleted = removed; emit changed(); }
    return r;
}
QVariantMap ScriptLibrary::restoreDeleted() {
    if (m_deleted.isEmpty()) return result(tr("There is no deleted script to restore."));
    const auto deleted = m_deleted;
    auto r = mutate([&](QVariantList &items) -> QString {
        for (const QVariant &v : items) { const auto item = v.toMap(); if (item.value(QStringLiteral("id")) == deleted.value(QStringLiteral("id")) || item.value(QStringLiteral("name")).toString().toCaseFolded() == deleted.value(QStringLiteral("name")).toString().toCaseFolded()) return tr("A script with this name already exists."); }
        items << deleted; return {};
    });
    if (r.value(QStringLiteral("ok")).toBool()) { r.insert(QStringLiteral("id"), deleted.value(QStringLiteral("id"))); m_deleted.clear(); emit changed(); }
    return r;
}
QVariantMap ScriptLibrary::readFile(const QUrl &url) const {
    if (!url.isLocalFile()) return result(tr("Choose a local JavaScript file."));
    QFile f(url.toLocalFile());
    if (!f.open(QIODevice::ReadOnly)) return result(tr("Cannot read the script: %1").arg(f.errorString()));
    if (f.size() > maxScriptBytes) return result(tr("A script can contain up to 1 MiB of source."));
    auto r = result(); r.insert(QStringLiteral("source"), QString::fromUtf8(f.readAll())); r.insert(QStringLiteral("name"), QFileInfo(f).completeBaseName()); return r;
}
