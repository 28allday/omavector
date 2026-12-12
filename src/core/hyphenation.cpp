#include "hyphenation.h"
#include <QCache>
#include <QDir>
#include <QFile>
#include <QLocale>
#include <QMap>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStringConverter>
#include <QTextBoundaryFinder>
#include <hyphen.h>
#include <cstdio>
#include <cstdlib>

namespace {
QString normalizedTag(QString tag) {
    tag = tag.trimmed().replace(QLatin1Char('_'), QLatin1Char('-')).toLower();
    static const QRegularExpression valid(QStringLiteral("^[a-z]{2,3}(?:-[a-z0-9]{1,8})*$"));
    return valid.match(tag).hasMatch() ? tag : QString();
}

struct Catalog {
    QMap<QString, QString> paths;
    QCache<QString, Hyphenation::Dictionary> dictionaries{32};
    QCache<QString, QList<int>> words{4096};
    Catalog() {
        paths.insert(QStringLiteral("en-gb"), QStringLiteral(":/hyphen/hyph_en_GB.dic"));
        paths.insert(QStringLiteral("en-us"), QStringLiteral(":/hyphen/hyph_en_US.dic"));
        // Highest priority first. Custom dictionaries need a restart; never
        // guess another region's dictionary for an explicit regional tag.
        QStringList dirs;
        for (const QString &base : QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation))
            dirs << base + QStringLiteral("/omavector/hyphen") << base + QStringLiteral("/hyphen") << base + QStringLiteral("/myspell/dicts");
        dirs << QStringLiteral("/usr/share/hyphen") << QStringLiteral("/usr/share/myspell/dicts") << QStringLiteral("/usr/share/myspell");
        dirs.removeDuplicates();
        for (auto it = dirs.crbegin(); it != dirs.crend(); ++it) {
            const QDir dir(*it);
            for (const QString &file : dir.entryList({QStringLiteral("hyph_*.dic")}, QDir::Files, QDir::Name)) {
                const QString tag = normalizedTag(file.mid(5, file.size() - 9));
                if (!tag.isEmpty()) paths.insert(tag, dir.filePath(file));
            }
        }
    }
    QString resolve(const QString &requested) const {
        QString tag = requested.trimmed().isEmpty() ? QStringLiteral("en-gb") : normalizedTag(requested);
        if (tag.isEmpty()) return {};
        if (paths.contains(tag)) return tag;
        const bool bare = !tag.contains(QLatin1Char('-'));
        while (tag.contains(QLatin1Char('-'))) {
            tag = tag.left(tag.lastIndexOf(QLatin1Char('-')));
            if (paths.contains(tag)) return tag;
        }
        if (!bare) return {};
        if (tag == QLatin1String("en")) return QStringLiteral("en-gb");
        const QString locale = normalizedTag(QLocale(tag).name());
        if (locale.startsWith(tag + QLatin1Char('-')) && paths.contains(locale)) return locale;
        for (auto it = paths.cbegin(); it != paths.cend(); ++it)
            if (it.key().startsWith(tag + QLatin1Char('-'))) return it.key();
        return {};
    }
    Hyphenation::Dictionary *get(const QString &tag) {
        if (auto *dict = dictionaries.object(tag)) return dict;
        QFile file(paths.value(tag));
        QByteArray patterns;
        if (file.open(QIODevice::ReadOnly) && file.size() <= 8 * 1024 * 1024) patterns = file.readAll();
        auto *dict = new Hyphenation::Dictionary(patterns);
        dictionaries.insert(tag, dict);
        return dict;
    }
};
Catalog &catalog() { static thread_local Catalog c; return c; }
}

struct Hyphenation::Dictionary::Data {
    HyphenDict *dict = nullptr;
    QString error;
    ~Data() { if (dict) hnj_hyphen_free(dict); }
};

Hyphenation::Dictionary::Dictionary(const QByteArray &patterns) : d(std::make_unique<Data>()) {
    const int firstLine = patterns.indexOf('\n');
    const QByteArray charset = patterns.left(firstLine).trimmed();
    if (firstLine < 1 || charset.size() >= MAX_NAME || patterns.contains('\0')) {
        d->error = QStringLiteral("Dictionary is missing or invalid"); return;
    }
    QStringEncoder encoder(QString::fromLatin1(charset));
    if (!encoder.isValid()) { d->error = QStringLiteral("Unsupported dictionary encoding: %1").arg(QString::fromLatin1(charset)); return; }
    // load_file works with older libhyphen versions as well as resources.
    FILE *stream = std::tmpfile();
    if (stream) {
        if (std::fwrite(patterns.constData(), 1, patterns.size(), stream) == size_t(patterns.size())) {
            std::rewind(stream); d->dict = hnj_hyphen_load_file(stream);
        }
        std::fclose(stream);
    }
    if (!d->dict) d->error = QStringLiteral("Could not load dictionary");
}
Hyphenation::Dictionary::~Dictionary() = default;
QString Hyphenation::Dictionary::error() const { return d->error; }

QList<int> Hyphenation::Dictionary::breaks(const QString &word, const QString &language) const {
    QList<int> result;
    if (!d->dict || word.size() < 4 || word.size() > 512 || word.contains(QChar(0x00ad))) return result;
    // Normalise each grapheme separately and retain its original boundary.
    // Casing and NFC may change lengths (İ, decomposed accents, ligatures).
    QMap<int, int> boundaries;
    QString lowered;
    QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, word);
    int start = 0, characters = 0;
    const QLocale locale(language.isEmpty() ? QStringLiteral("en_GB") : language);
    for (int end = finder.toNextBoundary(); end >= 0; end = finder.toNextBoundary()) {
        const QString cluster = locale.toLower(word.mid(start, end - start).normalized(QString::NormalizationForm_C));
        lowered += cluster;
        characters += cluster.toUcs4().size();
        boundaries.insert(characters, end);
        start = end;
    }
    QStringEncoder encoder(QString::fromLatin1(d->dict->cset));
    const QByteArray encoded = encoder(lowered);
    if (encoder.hasError() || encoded.isEmpty()) return result;
    // Legacy dictionaries are single byte; avoid mis-indexing other encodings.
    if (!d->dict->utf8 && encoded.size() != lowered.toUcs4().size()) return result;
    QByteArray points(encoded.size() + 5, '\0');
    char **replacements = nullptr; int *positions = nullptr, *cuts = nullptr;
    const int code = hnj_hyphen_hyphenate2(d->dict, encoded.constData(), encoded.size(), points.data(), nullptr, &replacements, &positions, &cuts);
    if (code == 0) {
        const int count = lowered.toUcs4().size();
        for (int i = 0; i + 1 < count; ++i) {
            // A nonstandard break may replace spelling (Schiffahrt). Layout
            // does not support replacements: omit it rather than misspell.
            if ((points[i] & 1) && (!replacements || !replacements[i]) && boundaries.contains(i + 1))
                result << boundaries.value(i + 1);
        }
    }
    if (replacements) { for (int i = 0; i < encoded.size(); ++i) std::free(replacements[i]); std::free(replacements); }
    std::free(positions); std::free(cuts);
    return result;
}

QStringList Hyphenation::languages() { return catalog().paths.keys(); }
QString Hyphenation::languageName(const QString &language) {
    const QLocale locale(language);
    if (locale.language() == QLocale::C) return language;
    return QStringLiteral("%1 (%2) · %3").arg(QLocale::languageToString(locale.language()), QLocale::territoryToString(locale.territory()), language);
}
Hyphenation::DictionaryInfo Hyphenation::dictionaryInfo(const QString &language) {
    Catalog &c = catalog(); const QString tag = c.resolve(language);
    if (tag.isEmpty()) return {{}, QStringLiteral("No dictionary installed")};
    return {tag, c.get(tag)->error()};
}
QList<int> Hyphenation::breaks(const QString &word, const QString &language) {
    Catalog &c = catalog(); const QString tag = c.resolve(language);
    if (tag.isEmpty()) return {};
    const QString key = tag + QChar(0) + language + QChar(0) + word;
    if (const auto *cached = c.words.object(key)) return *cached;
    const QList<int> result = c.get(tag)->breaks(word, language);
    c.words.insert(key, new QList<int>(result));
    return result;
}
