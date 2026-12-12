#include "agentcli.h"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QStandardPaths>
#include <QUuid>
#include <cstdio>

namespace {
QString skillFolder() {
    const auto app = QCoreApplication::applicationDirPath();
    const auto current = QDir::homePath() + "/.local/opt/omavector/current/usr";
    QStringList candidates;
    // Keep user-local registrations on the atomically updated current link.
    if (QFileInfo(current + "/bin").canonicalFilePath() == QFileInfo(app).canonicalFilePath())
        candidates << current + "/share/omavector/skills/omavector";
    candidates << app + "/../share/omavector/skills/omavector"
               << app + "/../skills/omavector" << app + "/skills/omavector";
    for (const auto &folder : candidates)
        if (QFileInfo::exists(folder + "/SKILL.md") && QFileInfo::exists(folder + "/references/cli.md"))
            return QDir::cleanPath(folder);
    return {};
}
QStringList skillPlaces() {
    const auto home = QDir::homePath();
    QStringList places{home + "/.agents/skills", home + "/.claude/skills"};
    const auto codex = qEnvironmentVariable("CODEX_HOME", home + "/.codex");
    if (!codex.isEmpty() && QFileInfo(codex).isDir()) places << QDir(codex).absoluteFilePath("skills");
    for (const auto &agent : QStringList{".pi", ".hermes"})
        if (QFileInfo(home + '/' + agent).isDir())
            places << home + '/' + agent + (agent == ".pi" ? "/agent/skills" : "/skills");
    const QDir profiles(home + "/.hermes/profiles");
    for (const auto &profile : profiles.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
        places << profiles.filePath(profile + "/skills");
    places.removeDuplicates();
    return places;
}
bool occupied(const QString &path) {
    const QFileInfo info(path);
    return info.exists() || info.isSymLink();
}
}

QJsonObject AgentCli::skill(const QStringList &arguments) {
    bool link = false, force = false;
    for (const auto &argument : arguments) {
        if (argument == "--link") link = true;
        else if (argument == "--force") force = true;
        else return failure("INVALID_ARGUMENTS", "Unknown skill option: " + argument, 2);
    }
    if (force && !link) return failure("INVALID_ARGUMENTS", "skill --force requires --link.", 2);
    const auto folder = skillFolder();
    if (folder.isEmpty())
        return failure("SKILL_NOT_FOUND", "The bundled OmaVector skill is missing. Reinstall the complete app package.", 3);
    QJsonArray places;
    int linked = 0, exitCode = 0;
    for (const auto &place : skillPlaces()) {
        const auto path = place + "/omavector";
        const QFileInfo info(path);
        bool correct = info.isSymLink() && info.symLinkTarget() == folder;
        // Decide on one observation of occupancy. A concurrent installer may
        // link this location at any moment, so once something is seen there,
        // look at what it is before calling it a conflict: a correct link is
        // never removed without --force, so that second look is reliable.
        const bool taken = !correct && occupied(path);
        if (taken) {
            const QFileInfo now(path);
            correct = now.isSymLink() && now.symLinkTarget() == folder;
        }
        QJsonObject row{{"place", place}, {"path", path}};
        if (!correct && taken && (!link || !force)) {
            row["note"] = "Existing skill preserved. Use skill --link --force to back it up and replace it.";
            row["conflict"] = true;
            if (link) exitCode = qMax(exitCode, 4);
        } else if (!correct && link) {
            QString backup;
            bool ready = QDir().mkpath(place);
            if (!ready) row["note"] = "Cannot create agent skill directory.";
            // Concurrent installers may move or link this location between any
            // two steps: judge it by what it holds after each, a bounded number
            // of times, so a benign race never reports a correct link as failed.
            for (int attempt = 0; ready && !correct && attempt < 8; ++attempt) {
                if (force && occupied(path)) {
                    const auto backups = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)
                        + "/omavector/skill-backups/" + QUuid::createUuid().toString(QUuid::WithoutBraces);
                    const QString moved = backups + "/omavector";
                    if (!QDir().mkpath(backups)) { ready = false; row["note"] = "Cannot preserve existing skill in a backup; left unchanged."; break; }
                    if (::rename(QFile::encodeName(path).constData(), QFile::encodeName(moved).constData()) != 0) {
                        QDir().rmdir(backups);   // another installer moved it first
                    } else if (const QFileInfo was(moved); was.isSymLink() && was.symLinkTarget() == folder) {
                        // Another installer's correct link: nothing of the user's to keep.
                        if (QFile::remove(moved)) QDir().rmdir(backups);
                    } else if (backup.isEmpty()) { backup = moved; row["backup"] = backup; }
                }
                correct = !occupied(path) && QFile::link(folder, path);
                // Another installer may have linked this location meanwhile.
                if (!correct) {
                    const QFileInfo current(path);
                    correct = current.isSymLink() && current.symLinkTarget() == folder;
                }
                if (!force && !correct) break;
            }
            if (ready && !correct && force && backup.isEmpty() && occupied(path)) {
                row["note"] = "Cannot preserve existing skill in a backup; left unchanged.";
            } else if (ready) {
                if (!correct) {
                    row["note"] = "Cannot create skill link.";
                    // Restore a displaced skill only if no concurrent registration filled its place.
                    if (!backup.isEmpty() && !occupied(path) && QDir().rename(backup, path)) {
                        row.remove("backup");
                        row["note"] = "Cannot create skill link; restored the existing skill.";
                    }
                }
            }
            if (!correct) exitCode = qMax(exitCode, 3);
        }
        row["linked"] = correct;
        if (correct) ++linked;
        places.append(row);
    }
    QJsonObject result{{"skill", folder + "/SKILL.md"}, {"reference", folder + "/references/cli.md"},
                       {"places", places}, {"linked", linked},
                       {"advice", "Run omavector skill --link as each agent user. Restart the agent or start a new task to discover it."}};
    if (exitCode) {
        auto response = failure(exitCode == 4 ? "SKILL_CONFLICT" : "SKILL_LINK_FAILED",
                                "Some agent skill locations could not be linked; inspect result.places.", exitCode);
        response["result"] = result;
        return response;
    }
    return {{"version", 1}, {"ok", true}, {"exitCode", 0}, {"result", result}};
}
