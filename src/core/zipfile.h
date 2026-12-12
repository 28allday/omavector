// A small zip reader and writer (stored and deflated entries) for the
// OpenRaster container. Nothing beyond what those files need.
#pragma once
#include <QByteArray>
#include <QHash>
#include <QString>
#include <QStringList>

class ZipReader {
public:
    bool open(const QByteArray &bytes, QString *error = nullptr);
    QStringList names() const { return m_order; }
    bool contains(const QString &name) const { return m_entries.contains(name); }
    QByteArray read(const QString &name, QString *error = nullptr) const;
private:
    struct Entry { int method = 0; quint16 flags = 0; quint32 crc = 0, compressed = 0, uncompressed = 0, offset = 0; QByteArray name; };
    QByteArray m_bytes; QHash<QString, Entry> m_entries; QStringList m_order; quint64 m_directory = 0;
};

class ZipWriter {
public:
    // `store` keeps the bytes as they are (the ORA mimetype entry must be stored first).
    void add(const QString &name, const QByteArray &data, bool store = false);
    QByteArray finish() const;
private:
    struct Entry { QString name; QByteArray data; int method = 8; quint32 crc = 0, size = 0, offset = 0; };
    QList<Entry> m_entries; QByteArray m_body;
};
