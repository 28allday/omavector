#pragma once
#include <QByteArray>

namespace PsRecords {
inline constexpr qsizetype EncodingBlockLimit=64*1024;
inline constexpr qsizetype EncodingTotalLimit=16*1024*1024;
inline constexpr int EncodingCountLimit=512;
// Illustrator setup comments include distinct records such as BeginSymbol
// and BeginSymbolList. A streaming search must also wait for the byte after
// the name before deciding which record it has found.
inline bool delimiter(char c) {
    return c == '\r' || c == '\n' || c == ' ' || c == '\t' || c == '\0' || c == ':';
}
inline qsizetype find(const QByteArray &bytes, const QByteArray &record, qsizetype from = 0,
                      bool streaming = false) {
    qsizetype at = from;
    while ((at = bytes.indexOf(record, at)) >= 0) {
        const qsizetype after = at + record.size();
        if (after == bytes.size()) return streaming ? -1 : at;
        if (delimiter(bytes[after])) return at;
        at = after;
    }
    return -1;
}
inline bool starts(const QByteArray &line, const QByteArray &record) {
    return line.startsWith(record) && (line.size() == record.size() || delimiter(line[record.size()]));
}
}
