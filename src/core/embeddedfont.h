#pragma once
#include <QByteArray>
#include <QMap>
#include <QString>
#include <memory>
#include <optional>
class QTemporaryFile;

// Immutable, document-owned font programs. A private family identity keeps
// overlapping subsets and installed fonts separate. No system installation.
class EmbeddedFont {
public:
    using Ptr = std::shared_ptr<const EmbeddedFont>;
    using Map = QMap<QString,Ptr>;
    using Programs = QMap<QString,Ptr>; // SHA-256 hex identity, shared across a saved document
    static Ptr load(const QByteArray &, QString *error = nullptr);
    static QString key(const QString &family, int weight, bool italic);
    static QString encode(const Map &, Programs *programs = nullptr);
    static std::optional<Map> decode(const QString &, QString *error = nullptr, const Programs *programs = nullptr);
    static QString encodePrograms(const Programs &);
    static std::optional<Programs> decodePrograms(const QString &, QString *error = nullptr);
    ~EmbeddedFont();
    const QString &family() const { return m_family; }
    const QByteArray &source() const { return m_source; }
    const QByteArray &fingerprint() const { return m_fingerprint; }
private:
    EmbeddedFont() = default;
    QString m_family;
    QByteArray m_source, m_fingerprint;
    int m_id = -1;
    qint64 m_cost = 0;
    std::unique_ptr<QTemporaryFile> m_programFile;
};
