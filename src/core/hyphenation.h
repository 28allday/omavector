#pragma once
#include <QList>
#include <QString>
#include <QStringList>
#include <memory>

namespace Hyphenation {
// Libhyphen patterns, loaded from a resource or an installed dictionary.
// Positions are UTF-16 boundaries in the original word. Only spelling-
// preserving, whole-grapheme breaks are returned.
class Dictionary {
public:
    explicit Dictionary(const QByteArray &patterns);
    ~Dictionary();
    QString error() const;
    QList<int> breaks(const QString &word, const QString &language) const;
private:
    struct Data;
    std::unique_ptr<Data> d;
};

struct DictionaryInfo {
    QString language;
    QString error;
    bool available() const { return !language.isEmpty() && error.isEmpty(); }
};

// Catalogues and loaded patterns are cached per thread until app restart.
QStringList languages();
QString languageName(const QString &language);
DictionaryInfo dictionaryInfo(const QString &language);
QList<int> breaks(const QString &word, const QString &language);
}
