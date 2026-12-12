#include "zipfile.h"
#include <QtEndian>
#include <zlib.h>
#include <algorithm>

namespace {
quint16 u16(const QByteArray &b, qsizetype at) { return at >= 0 && at <= b.size() - 2 ? qFromLittleEndian<quint16>(reinterpret_cast<const uchar *>(b.constData()) + at) : 0; }
quint32 u32(const QByteArray &b, qsizetype at) { return at >= 0 && at <= b.size() - 4 ? qFromLittleEndian<quint32>(reinterpret_cast<const uchar *>(b.constData()) + at) : 0; }
void put16(QByteArray &b, quint16 v) { uchar d[2]; qToLittleEndian(v, d); b.append(reinterpret_cast<const char *>(d), 2); }
void put32(QByteArray &b, quint32 v) { uchar d[4]; qToLittleEndian(v, d); b.append(reinterpret_cast<const char *>(d), 4); }

constexpr quint64 MaxEntry = 256ULL * 1024 * 1024;
constexpr quint64 MaxExpanded = 512ULL * 1024 * 1024;
QByteArray inflateRaw(const QByteArray &in, quint32 expected, bool *valid) {
    *valid = false;
    if (expected > MaxEntry) return {};
    QByteArray out(qsizetype(std::max<quint32>(1, expected)), Qt::Uninitialized);
    z_stream zs{}; if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return {};
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.constData())); zs.avail_in = uInt(in.size());
    zs.next_out = reinterpret_cast<Bytef *>(out.data()); zs.avail_out = uInt(out.size());
    const int rc = inflate(&zs, Z_FINISH);
    *valid = rc == Z_STREAM_END && zs.total_out == expected && zs.total_in == uLong(in.size());
    inflateEnd(&zs);
    if (!*valid) return {};
    out.resize(expected); return out;
}
QByteArray deflateRaw(const QByteArray &in) {
    z_stream zs{}; if (deflateInit2(&zs, Z_BEST_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) return {};
    QByteArray out; out.resize(int(deflateBound(&zs, uLong(in.size()))));
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.constData())); zs.avail_in = uInt(in.size());
    zs.next_out = reinterpret_cast<Bytef *>(out.data()); zs.avail_out = uInt(out.size());
    deflate(&zs, Z_FINISH); out.resize(int(zs.total_out)); deflateEnd(&zs);
    return out;
}
}

bool ZipReader::open(const QByteArray &bytes, QString *error) {
    m_bytes.clear(); m_entries.clear(); m_order.clear(); m_directory = 0;
    if (error) error->clear();
    auto fail = [&](const QString &message) { if (error) *error = message; return false; };
    // Offsets remain wide and unsigned until checked against the actual file.
    // A high-bit ZIP offset must never become a negative pointer displacement.
    qsizetype eocd = -1;
    for (qsizetype i = bytes.size() - 22; i >= 0 && i >= bytes.size() - 65557; --i)
        if (u32(bytes, i) == 0x06054b50 && i + 22 + u16(bytes, i + 20) == bytes.size()) { eocd = i; break; }
    if (eocd < 0) return fail(QStringLiteral("Not a complete zip file"));
    const quint16 count = u16(bytes, eocd + 10);
    const quint64 directory = u32(bytes, eocd + 16), size = u32(bytes, eocd + 12);
    if (u16(bytes, eocd + 4) || u16(bytes, eocd + 6) || u16(bytes, eocd + 8) != count
        || count == 65535 || directory + size != quint64(eocd))
        return fail(QStringLiteral("Unsupported or damaged zip directory"));
    quint64 pos = directory, expanded = 0;
    QHash<QString, Entry> entries; QStringList order;
    for (int k = 0; k < count; ++k) {
        if (pos > quint64(eocd) || quint64(eocd) - pos < 46 || u32(bytes, qsizetype(pos)) != 0x02014b50)
            return fail(QStringLiteral("Damaged zip directory"));
        Entry e; e.flags = u16(bytes, pos + 8); e.method = u16(bytes, pos + 10);
        e.crc = u32(bytes, pos + 16); e.compressed = u32(bytes, pos + 20); e.uncompressed = u32(bytes, pos + 24);
        const quint64 nameLen = u16(bytes, pos + 28), extraLen = u16(bytes, pos + 30), commentLen = u16(bytes, pos + 32);
        e.offset = u32(bytes, pos + 42);
        const quint64 next = pos + 46 + nameLen + extraLen + commentLen;
        if (next > quint64(eocd) || nameLen == 0 || u16(bytes, pos + 34) || (e.flags & 1)
            || (e.method != 0 && e.method != 8) || e.offset >= directory || e.compressed > directory
            || e.uncompressed > MaxEntry || e.uncompressed > MaxExpanded - expanded)
            return fail(QStringLiteral("Unsupported, damaged or oversized zip entry"));
        e.name = bytes.mid(qsizetype(pos + 46), qsizetype(nameLen));
        const QString name = QString::fromUtf8(e.name);
        if (name.contains(QChar(0)) || entries.contains(name)) return fail(QStringLiteral("Ambiguous zip entry name"));
        expanded += e.uncompressed; entries.insert(name, e); order << name; pos = next;
    }
    if (pos != quint64(eocd)) return fail(QStringLiteral("Damaged zip directory size"));
    m_bytes = bytes; m_entries = std::move(entries); m_order = std::move(order); m_directory = directory;
    return true;
}

QByteArray ZipReader::read(const QString &name, QString *error) const {
    if (error) error->clear();
    auto fail = [&](const QString &message) { if (error) *error = message; return QByteArray(); };
    const auto it = m_entries.constFind(name);
    if (it == m_entries.constEnd()) return fail(QStringLiteral("%1 is not in the archive").arg(name));
    const Entry &e = *it; const quint64 at = e.offset;
    if (at > m_directory || m_directory - at < 30 || u32(m_bytes, at) != 0x04034b50)
        return fail(QStringLiteral("Damaged zip entry %1").arg(name));
    const quint64 nameLen = u16(m_bytes, at + 26), extraLen = u16(m_bytes, at + 28);
    const quint64 data = at + 30 + nameLen + extraLen;
    if (data > m_directory || e.compressed > m_directory - data
        || u16(m_bytes, at + 6) != e.flags || u16(m_bytes, at + 8) != e.method
        || m_bytes.mid(qsizetype(at + 30), qsizetype(nameLen)) != e.name
        || (!(e.flags & 8) && (u32(m_bytes, at + 14) != e.crc
            || u32(m_bytes, at + 18) != e.compressed || u32(m_bytes, at + 22) != e.uncompressed)))
        return fail(QStringLiteral("Damaged zip entry bounds or header: %1").arg(name));
    const QByteArray raw = m_bytes.mid(qsizetype(data), e.compressed);
    bool valid = e.compressed == e.uncompressed;
    const QByteArray out = e.method == 0 ? raw : inflateRaw(raw, e.uncompressed, &valid);
    if (!valid || quint32(crc32(0, reinterpret_cast<const Bytef *>(out.constData()), uInt(out.size()))) != e.crc)
        return fail(QStringLiteral("Damaged or incomplete zip data: %1").arg(name));
    return out;
}

void ZipWriter::add(const QString &name, const QByteArray &data, bool store) {
    Entry e; e.name = name; e.size = quint32(data.size()); e.crc = quint32(crc32(0, reinterpret_cast<const Bytef *>(data.constData()), uInt(data.size())));
    e.method = store ? 0 : 8;
    e.data = store ? data : deflateRaw(data);
    if (!store && e.data.size() >= data.size()) { e.method = 0; e.data = data; }
    e.offset = quint32(m_body.size());
    const QByteArray n = name.toUtf8();
    put32(m_body, 0x04034b50); put16(m_body, 20); put16(m_body, 0x0800); put16(m_body, quint16(e.method)); put16(m_body, 0); put16(m_body, 0x21);
    put32(m_body, e.crc); put32(m_body, quint32(e.data.size())); put32(m_body, e.size); put16(m_body, quint16(n.size())); put16(m_body, 0);
    m_body += n; m_body += e.data;
    m_entries << e;
}

QByteArray ZipWriter::finish() const {
    QByteArray out = m_body;
    const quint32 dirStart = quint32(out.size());
    for (const Entry &e : m_entries) {
        const QByteArray n = e.name.toUtf8();
        put32(out, 0x02014b50); put16(out, 20); put16(out, 20); put16(out, 0x0800); put16(out, quint16(e.method)); put16(out, 0); put16(out, 0x21);
        put32(out, e.crc); put32(out, quint32(e.data.size())); put32(out, e.size); put16(out, quint16(n.size())); put16(out, 0); put16(out, 0); put16(out, 0); put16(out, 0); put32(out, 0); put32(out, e.offset);
        out += n;
    }
    const quint32 dirSize = quint32(out.size()) - dirStart;
    put32(out, 0x06054b50); put16(out, 0); put16(out, 0); put16(out, quint16(m_entries.size())); put16(out, quint16(m_entries.size())); put32(out, dirSize); put32(out, dirStart); put16(out, 0);
    return out;
}
