#include "rasterlayers.h"
#include "zipfile.h"
#include "pngimage.h"
#include "readbudget.h"
#include <QBuffer>
#include <QHash>
#include <QImageReader>
#include <QPainter>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <functional>
#include <stdexcept>
#include <limits>

namespace {
// Characters XML 1.0 cannot carry (controls, lone surrogates, U+FFFE and U+FFFF) are dropped.
QString esc(const QString &s) {
    QString o; o.reserve(s.size());
    for (qsizetype i = 0; i < s.size(); ++i) {
        const QChar c = s[i];
        if (c.isHighSurrogate() && i + 1 < s.size() && s[i + 1].isLowSurrogate()) { o += c; o += s[++i]; continue; }
        const char16_t u = c.unicode();
        if (c.isSurrogate() || u == 0xFFFE || u == 0xFFFF || (u < 0x20 && u != 0x09 && u != 0x0A && u != 0x0D)) continue;
        o += c;
    }
    o.replace(QLatin1Char('&'), QLatin1String("&amp;")).replace(QLatin1Char('<'), QLatin1String("&lt;")).replace(QLatin1Char('>'), QLatin1String("&gt;")).replace(QLatin1Char('"'), QLatin1String("&quot;"));
    return o;
}
QString num(qreal v) { QString s = QString::number(v, 'f', 3); if (s.contains(QLatin1Char('.'))) { while (s.endsWith(QLatin1Char('0'))) s.chop(1); if (s.endsWith(QLatin1Char('.'))) s.chop(1); } return s; }
QByteArray pngBytes(const QImage &img) { return fastPng(img); }
QString imageElement(const QByteArray &png, const QRectF &rect, qreal opacity, bool visible, const QString &blend, const QString &name) {
    QString e = QStringLiteral("<image x=\"%1\" y=\"%2\" width=\"%3\" height=\"%4\" preserveAspectRatio=\"none\"").arg(num(rect.x()), num(rect.y()), num(rect.width()), num(rect.height()));
    if (!name.isEmpty()) e += QStringLiteral(" inkscape:label=\"%1\"").arg(esc(name));
    if (opacity < 0.999) e += QStringLiteral(" opacity=\"%1\"").arg(num(opacity));
    if (!visible) e += QStringLiteral(" display=\"none\"");
    if (!blend.isEmpty()) e += QStringLiteral(" style=\"mix-blend-mode:%1\"").arg(blend);
    e += QStringLiteral(" xlink:href=\"data:image/png;base64,%1\"/>").arg(QString::fromLatin1(png.toBase64()));
    return e;
}
QString svgDocument(QString body, qreal w, qreal h, const QString &title, const QString &layer = {}) {
    if (!layer.isEmpty()) body = QStringLiteral("<g inkscape:groupmode=\"layer\" inkscape:label=\"%1\">%2</g>").arg(esc(layer), body);
    return QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" xmlns:inkscape=\"http://www.inkscape.org/namespaces/inkscape\" width=\"%1\" height=\"%2\" viewBox=\"0 0 %1 %2\">%3%4</svg>")
        .arg(num(w), num(h), title.isEmpty() ? QString() : QStringLiteral("<title>%1</title>").arg(esc(title)), body);
}
// Crop a full-canvas layer to its painted bounds.
RasterLayers::LayerImage cropped(const RasterLayers::LayerImage &in) {
    RasterLayers::LayerImage out = in;
    const QImage img = in.image.convertToFormat(QImage::Format_ARGB32);
    int minX = img.width(), minY = img.height(), maxX = -1, maxY = -1;
    for (int y = 0; y < img.height(); ++y) { const QRgb *row = reinterpret_cast<const QRgb *>(img.constScanLine(y)); for (int x = 0; x < img.width(); ++x) if (qAlpha(row[x])) { minX = std::min(minX, x); maxX = std::max(maxX, x); minY = std::min(minY, y); maxY = std::max(maxY, y); } }
    if (maxX < 0) { out.image = QImage(1, 1, QImage::Format_ARGB32); out.image.fill(Qt::transparent); out.offset = in.offset; return out; }
    out.image = img.copy(minX, minY, maxX - minX + 1, maxY - minY + 1);
    out.offset = in.offset + QPoint(minX, minY);
    return out;
}

// ── OpenRaster ───────────────────────────────────────────────────────────

QString oraBlend(const QString &op) {
    static const QHash<QString, QString> map = {{"svg:multiply", "multiply"}, {"svg:screen", "screen"}, {"svg:overlay", "overlay"}, {"svg:darken", "darken"}, {"svg:lighten", "lighten"}, {"svg:color-dodge", "color-dodge"},
        {"svg:color-burn", "color-burn"}, {"svg:hard-light", "hard-light"}, {"svg:soft-light", "soft-light"}, {"svg:difference", "difference"}, {"svg:exclusion", "exclusion"}, {"svg:hue", "hue"}, {"svg:saturation", "saturation"}, {"svg:color", "color"}, {"svg:luminosity", "luminosity"}};
    return map.value(op);
}
QString oraOp(const QString &blend) { return blend.isEmpty() ? QStringLiteral("svg:src-over") : QStringLiteral("svg:") + blend; }

// ── Photoshop ────────────────────────────────────────────────────────────

// Every section and row has its own checked view. File-controlled lengths stay
// unsigned until they have been checked against the bytes that actually exist.
struct Cursor {
    const QByteArray &b; qsizetype pos, end;
    explicit Cursor(const QByteArray &bytes) : b(bytes), pos(0), end(bytes.size()) {}
    Cursor(const QByteArray &bytes, qsizetype first, qsizetype last) : b(bytes), pos(first), end(last) {}
    bool ok(quint64 n) const { return pos >= 0 && pos <= end && n <= quint64(end - pos); }
    void require(quint64 n) const { if (!ok(n)) throw std::runtime_error("Truncated or invalid PSD section."); }
    quint8 u8() { require(1); return quint8(b[pos++]); }
    quint16 u16() { require(2); const auto v = qFromBigEndian<quint16>(reinterpret_cast<const uchar *>(b.constData()) + pos); pos += 2; return v; }
    qint16 i16() { return qint16(u16()); }
    quint32 u32() { require(4); const auto v = qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(b.constData()) + pos); pos += 4; return v; }
    qint32 i32() { return qint32(u32()); }
    quint64 length(int version) { if (version != 2) return u32(); const quint64 hi = u32(); return (hi << 32) | u32(); }
    void skip(quint64 n) { require(n); pos += qsizetype(n); }
    QByteArray take(quint64 n) { require(n); const auto r = b.mid(pos, qsizetype(n)); pos += qsizetype(n); return r; }
    Cursor section(quint64 n) { require(n); const auto first = pos; pos += qsizetype(n); return Cursor(b, first, pos); }
};
void checkPixels(qint64 w, qint64 h, bool empty = false) {
    if (w < 0 || h < 0 || (!empty && (!w || !h)) || w > 30000 || h > 30000
        || w * h > 64LL * 1024 * 1024)
        throw std::runtime_error("Layered image dimensions exceed the 64-megapixel import limit.");
}
QByteArray unpackBits(Cursor &c, int expected) {
    QByteArray out; out.reserve(expected);
    while (c.ok(1)) {
        const int n = qint8(c.u8());
        if (n == -128) continue;
        const int count = n >= 0 ? n + 1 : 1 - n;
        if (count > expected - out.size()) throw std::runtime_error("PSD RLE row exceeds its declared width.");
        if (n >= 0) out += c.take(count);
        else out += QByteArray(count, char(c.u8()));
    }
    if (out.size() != expected) throw std::runtime_error("Incomplete PSD RLE row.");
    return out;
}
QByteArray packBits(const QByteArray &row) {
    QByteArray out; int i = 0; const int n = row.size();
    while (i < n) {
        int run = 1; while (i + run < n && run < 128 && row[i + run] == row[i]) ++run;
        if (run >= 2) { out += char(1 - run); out += row[i]; i += run; continue; }
        int lit = i + 1;
        while (lit < n && lit - i < 128) { if (lit + 1 < n && row[lit] == row[lit + 1]) break; ++lit; }
        out += char(lit - i - 1); out += row.mid(i, lit - i); i = lit;
    }
    return out;
}
QString psdBlend(const QByteArray &key) {
    static const QHash<QByteArray, QString> map = {{"mul ", "multiply"}, {"scrn", "screen"}, {"over", "overlay"}, {"dark", "darken"}, {"lite", "lighten"}, {"div ", "color-dodge"}, {"idiv", "color-burn"}, {"hLit", "hard-light"}, {"sLit", "soft-light"}, {"diff", "difference"}, {"smud", "exclusion"}, {"hue ", "hue"}, {"sat ", "saturation"}, {"colr", "color"}, {"lum ", "luminosity"}};
    return map.value(key);
}
QByteArray psdKey(const QString &blend) {
    static const QHash<QString, QByteArray> map = {{"multiply", "mul "}, {"screen", "scrn"}, {"overlay", "over"}, {"darken", "dark"}, {"lighten", "lite"}, {"color-dodge", "div "}, {"color-burn", "idiv"}, {"hard-light", "hLit"}, {"soft-light", "sLit"}, {"difference", "diff"}, {"exclusion", "smud"}, {"hue", "hue "}, {"saturation", "sat "}, {"color", "colr"}, {"luminosity", "lum "}};
    return map.value(blend, "norm");
}
// Channel planes (8-bit, one per channel id) → ARGB32 for the colour mode.
QImage assemble(const QHash<int, QByteArray> &planes, int w, int h, int mode, const QByteArray &palette) {
    QImage img(w, h, QImage::Format_ARGB32);
    if (w <= 0 || h <= 0) return QImage();
    if (img.isNull()) throw std::runtime_error("Unable to allocate the PSD layer image.");
    auto plane = [&](int id) -> const QByteArray * { auto it = planes.constFind(id); return it == planes.constEnd() ? nullptr : &*it; };
    const QByteArray *a = plane(-1), *c0 = plane(0), *c1 = plane(1), *c2 = plane(2), *c3 = plane(3);
    for (int y = 0; y < h; ++y) {
        QRgb *row = reinterpret_cast<QRgb *>(img.scanLine(y));
        for (int x = 0; x < w; ++x) {
            const int i = y * w + x;
            auto v = [&](const QByteArray *p, int d) { return p && i < p->size() ? uchar((*p)[i]) : d; };
            const int alpha = v(a, 255);
            int r = 0, g = 0, b = 0;
            if (mode == 3) { r = v(c0, 0); g = v(c1, 0); b = v(c2, 0); }
            else if (mode == 1 || mode == 8) { r = g = b = v(c0, 0); }
            else if (mode == 4) { const double C = 1 - v(c0, 255) / 255.0, M = 1 - v(c1, 255) / 255.0, Y = 1 - v(c2, 255) / 255.0, K = 1 - v(c3, 255) / 255.0; r = int((1 - C) * (1 - K) * 255); g = int((1 - M) * (1 - K) * 255); b = int((1 - Y) * (1 - K) * 255); }
            else if (mode == 2) { const int idx = v(c0, 0); r = idx < palette.size() ? uchar(palette[idx]) : 0; g = idx + 256 < palette.size() ? uchar(palette[idx + 256]) : 0; b = idx + 512 < palette.size() ? uchar(palette[idx + 512]) : 0; }
            else if (mode == 0) { const int byte = v(c0, 0); r = g = b = byte ? 0 : 255; }
            else { r = v(c0, 0); g = v(c1, r); b = v(c2, r); }
            row[x] = qRgba(r, g, b, alpha);
        }
    }
    return img;
}
QByteArray samples(const QByteArray &raw, int w, int h, int depth) {
    const int bytesPer = depth == 16 ? 2 : 1;
    const int rowBytes = depth == 1 ? (w + 7) / 8 : w * bytesPer;
    QByteArray out(w * h, Qt::Uninitialized);
    for (int y = 0; y < h; ++y) {
        ImportBudget::checkpoint();
        for (int x = 0; x < w; ++x) {
            if (depth == 1) out[y*w+x] = char((uchar(raw[y*rowBytes+x/8]) >> (7-x%8)) & 1 ? 255 : 0);
            else out[y*w+x] = raw[y*rowBytes+x*bytesPer]; // 16-bit import reduces to 8-bit.
        }
    }
    return out;
}
QByteArray readPlane(Cursor &c, int w, int h, int depth, int compression, int version) {
    const int rowBytes = depth == 1 ? (w + 7) / 8 : w * (depth == 16 ? 2 : 1);
    ImportBudget::charge(ImportBudget::Decoded, qint64(rowBytes) * h + qint64(w) * h);
    QByteArray raw;
    if (compression == 0) raw = c.take(quint64(rowBytes) * h);
    else if (compression == 1) {
        QList<quint32> counts; counts.reserve(h);
        for (int y = 0; y < h; ++y) counts << (version == 2 ? c.u32() : c.u16());
        raw.reserve(rowBytes * h);
        for (int y = 0; y < h; ++y) { ImportBudget::checkpoint(); auto row = c.section(counts[y]); raw += unpackBits(row, rowBytes); }
    } else if (compression == 2 || compression == 3) {
        const qint64 size = qint64(rowBytes) * h;
        if (size > 0x7fffffffLL) throw std::runtime_error("A ZIP-compressed PSD layer is too large.");
        const QByteArray packed = c.take(quint64(c.end - c.pos));
        QByteArray framed(4, Qt::Uninitialized); qToBigEndian<quint32>(quint32(size), reinterpret_cast<uchar *>(framed.data()));
        raw = qUncompress(framed + packed);
        if (raw.size() != size) throw std::runtime_error("Damaged ZIP-compressed PSD layer.");
        if (compression == 3) {   // each row stores differences from the sample before
            auto *d = reinterpret_cast<uchar *>(raw.data());
            for (int y = 0; y < h; ++y) {
                ImportBudget::checkpoint(); uchar *row = d + qint64(y) * rowBytes;
                if (depth == 16) for (int x = 1; x < w; ++x) { const quint16 v = quint16((row[2*x] << 8 | row[2*x+1]) + (row[2*x-2] << 8 | row[2*x-1])); row[2*x] = uchar(v >> 8); row[2*x+1] = uchar(v); }
                else for (int x = 1; x < rowBytes; ++x) row[x] = uchar(row[x] + row[x-1]);
            }
        }
    } else throw std::runtime_error("Unsupported PSD layer compression.");
    return samples(raw, w, h, depth);
}

}

// ── ORA read ─────────────────────────────────────────────────────────────

bool RasterLayers::looksLikeOra(const QByteArray &head) { return head.startsWith("PK") && head.left(128).contains("image/openraster"); }
bool RasterLayers::looksLikePsd(const QByteArray &head) { return head.startsWith("8BPS"); }

QString RasterLayers::oraToSvg(const QByteArray &ora, QString *error, const QString &title, const QString &layer) {
    if (error) error->clear();
    try {
    ImportBudget budget;
    ZipReader zip;
    if (!zip.open(ora, error)) return {};
    if (!zip.contains(QStringLiteral("stack.xml"))) { if (error) *error = QStringLiteral("Not an OpenRaster file: stack.xml is missing"); return {}; }
    const QByteArray stack = zip.read(QStringLiteral("stack.xml"), error);
    if (stack.isEmpty()) { if (error && error->isEmpty()) *error = QStringLiteral("Empty OpenRaster stack.xml"); return {}; }
    ImportBudget::charge(ImportBudget::Decoded, stack.size());
    QXmlStreamReader xml(stack);
    qreal w = 0, h = 0, xres = 72, yres = 72;
    QString body; int images = 0;
    // Layers are listed top first; SVG paints bottom first, so each stack's children are reversed.
    std::function<QString(int)> readStack = [&](int depth) -> QString {
        if (depth > 128) throw std::runtime_error("OpenRaster stacks exceed 128 nested groups.");
        ImportBudget::charge(ImportBudget::Objects, 1);
        QStringList children;
        while (!xml.atEnd()) {
            ImportBudget::checkpoint();
            const auto t = xml.readNext();
            if (t == QXmlStreamReader::EndElement && xml.name() == QLatin1String("stack")) break;
            if (t != QXmlStreamReader::StartElement) continue;
            const auto a = xml.attributes();
            const qreal opacity = a.hasAttribute(QLatin1String("opacity")) ? a.value(QLatin1String("opacity")).toDouble() : 1;
            const bool visible = a.value(QLatin1String("visibility")) != QLatin1String("hidden");
            const QString name = a.value(QLatin1String("name")).toString();
            const QString blend = oraBlend(a.value(QLatin1String("composite-op")).toString());
            if (xml.name() == QLatin1String("stack")) {
                const QString inner = readStack(depth + 1);
                QString g = QStringLiteral("<g");
                if (!name.isEmpty()) g += QStringLiteral(" inkscape:label=\"%1\"").arg(esc(name));
                if (opacity < 0.999) g += QStringLiteral(" opacity=\"%1\"").arg(num(opacity));
                if (!visible) g += QStringLiteral(" display=\"none\"");
                if (!blend.isEmpty()) g += QStringLiteral(" style=\"mix-blend-mode:%1\"").arg(blend);
                children << g + QLatin1Char('>') + inner + QStringLiteral("</g>");
            } else if (xml.name() == QLatin1String("layer")) {
                const QString src = a.value(QLatin1String("src")).toString();
                QString readError;
                QByteArray png = zip.read(src, &readError);
                if (!readError.isEmpty()) throw std::runtime_error(readError.toStdString());
                ImportBudget::charge(ImportBudget::Decoded, png.size());
                QBuffer buffer(&png); buffer.open(QIODevice::ReadOnly);
                QImageReader reader(&buffer, "PNG"); reader.setAutoDetectImageFormat(false); reader.setDecideFormatFromContent(false);
                const QSize size = reader.size(); checkPixels(size.width(), size.height());
                ImportBudget::charge(ImportBudget::Raster, qint64(size.width()) * size.height() * 4);
                ImportBudget::charge(ImportBudget::Objects, 1);
                QImage img = reader.read();
                if (img.isNull()) throw std::runtime_error(QStringLiteral("Unreadable OpenRaster layer: %1").arg(src).toStdString());
                if (!png.startsWith("\x89PNG")) png = pngBytes(img);
                ImportBudget::charge(ImportBudget::Output, ((png.size() + 2) / 3 * 4 + 1024) * 2);
                const qreal k = 72.0 / xres;
                const QRectF rect(a.value(QLatin1String("x")).toDouble() * k, a.value(QLatin1String("y")).toDouble() * (72.0 / yres), img.width() * k, img.height() * (72.0 / yres));
                children << imageElement(png, rect, opacity, visible, blend, name);
                ++images;
                xml.skipCurrentElement();
            } else xml.skipCurrentElement();
        }
        std::reverse(children.begin(), children.end());
        return children.join(QString());
    };
    while (!xml.atEnd()) {
        const auto t = xml.readNext();
        if (t != QXmlStreamReader::StartElement) continue;
        if (xml.name() == QLatin1String("image")) {
            const auto a = xml.attributes();
            w = a.value(QLatin1String("w")).toDouble(); h = a.value(QLatin1String("h")).toDouble();
            if (!std::isfinite(w) || !std::isfinite(h) || w <= 0 || h <= 0 || w > 30000 || h > 30000)
                throw std::runtime_error("Invalid OpenRaster canvas dimensions.");
            if (a.hasAttribute(QLatin1String("xres"))) xres = std::max(1.0, a.value(QLatin1String("xres")).toDouble());
            if (a.hasAttribute(QLatin1String("yres"))) yres = std::max(1.0, a.value(QLatin1String("yres")).toDouble());
        } else if (xml.name() == QLatin1String("stack")) body += readStack(1);
    }
    if (xml.hasError()) { if (error) *error = QStringLiteral("stack.xml: %1").arg(xml.errorString()); return {}; }
    if (images == 0) { if (error) *error = QStringLiteral("The OpenRaster file has no layers OmaVector can read"); return {}; }
    return svgDocument(body, std::max(1.0, w * 72.0 / xres), std::max(1.0, h * 72.0 / yres), title, layer);
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return {}; }
}

// ── single picture ───────────────────────────────────────────────────────

QString RasterLayers::pictureToSvg(const QByteArray &bytes, const QString &kind, QString *error, const QString &name) {
    if (error) error->clear();
    try {
    ImportBudget budget;
    QByteArray data = bytes; QBuffer buffer(&data); buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer); reader.setAutoTransform(true);
    QSize size = reader.size();
    if (!size.isValid()) throw std::runtime_error(QStringLiteral("The %1 picture could not be read.").arg(kind).toStdString());
    const bool turned = reader.transformation() & QImageIOHandler::TransformationRotate90;
    if (turned) size.transpose();
    checkPixels(size.width(), size.height());
    ImportBudget::charge(ImportBudget::Raster, qint64(size.width()) * size.height() * 4);
    QImage img = reader.read();
    if (img.isNull()) throw std::runtime_error(QStringLiteral("The %1 picture could not be read: %2").arg(kind, reader.errorString()).toStdString());
    // Formats every SVG reader shows keep their original bytes; a picture that
    // needs turning upright, or TIFF/BMP, is stored as PNG.
    static const QHash<QString, QString> kept = {{"PNG", "image/png"}, {"JPEG", "image/jpeg"}, {"GIF", "image/gif"}, {"WebP", "image/webp"}};
    QString mime = kept.value(kind);
    QByteArray encoded = bytes;
    if (mime.isEmpty() || reader.transformation() != QImageIOHandler::TransformationNone) { mime = QStringLiteral("image/png"); encoded = pngBytes(img); }
    ImportBudget::charge(ImportBudget::Output, ((encoded.size() + 2) / 3 * 4 + 1024) * 2);
    const QString image = QStringLiteral("<image x=\"0\" y=\"0\" width=\"%1\" height=\"%2\" preserveAspectRatio=\"none\"%3 xlink:href=\"data:%4;base64,%5\"/>")
        .arg(img.width()).arg(img.height()).arg(name.isEmpty() ? QString() : QStringLiteral(" inkscape:label=\"%1\"").arg(esc(name)), mime, QString::fromLatin1(encoded.toBase64()));
    return svgDocument(image, img.width(), img.height(), name, name.isEmpty() ? QStringLiteral("Layer 1") : name);
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return {}; }
}

// ── PSD read ─────────────────────────────────────────────────────────────

QString RasterLayers::psdToSvg(const QByteArray &psd, QString *error, const QString &title, const QString &layer) {
    if (error) error->clear();
    try {
    ImportBudget budget;
    Cursor c(psd);
    if (c.take(4) != "8BPS") throw std::runtime_error("Not a Photoshop file.");
    const int version = c.u16(); c.skip(6);
    const int channels = c.u16(); const quint32 height = c.u32(), width = c.u32();
    const int depth = c.u16(), mode = c.u16();
    if (version != 1 && version != 2) throw std::runtime_error("Unsupported PSD version.");
    checkPixels(width, height);
    const int colorChannels = mode == 3 ? 3 : mode == 4 ? 4 : 1;
    if (channels < colorChannels || channels > 56) throw std::runtime_error("Invalid PSD channel count.");
    if ((depth != 1 && depth != 8 && depth != 16) || (mode != 0 && mode != 1 && mode != 2 && mode != 3 && mode != 4 && mode != 8)
        || (depth == 1 && mode != 0) || (mode == 0 && depth != 1) || (mode == 2 && depth != 8))
        throw std::runtime_error("Unsupported PSD colour mode or bit depth. Convert a copy to 8-bit RGB before importing.");
    const QByteArray palette = c.take(c.u32());
    if (mode == 2 && palette.size() != 768) throw std::runtime_error("Invalid indexed PSD palette.");
    qreal dpi = 72;
    auto resources = c.section(c.u32());
    while (resources.ok(1)) {
        const auto sig = resources.take(4);
        if (sig != "8BIM" && sig != "MeSa" && sig != "PHUT" && sig != "DCSR" && sig != "AgHg")
            throw std::runtime_error("Invalid PSD image resource.");
        const int id = resources.u16(), nameLen = resources.u8();
        resources.skip(nameLen + ((nameLen + 1) % 2));
        const quint32 size = resources.u32(); auto data = resources.section(size);
        if (sig == "8BIM" && id == 0x03ED) { const quint32 fixed = data.u32(); if (fixed) dpi = fixed / 65536.0; }
        resources.skip(size % 2);
    }
    auto layerMask = c.section(c.length(version));
    struct Rec { QRect rect; QList<QPair<int, quint64>> channels; QByteArray blend; int opacity = 255; int flags = 0; QString name; int section = 0; bool clipped = false, masked = false; QRect mask; int maskDefault = 255; };
    QList<Rec> recs; QString body;
    if (layerMask.ok(1)) {
        // 16-bit documents keep their layers in an additional block.
        auto findLayers = [&]() -> Cursor {
            Cursor first = layerMask.section(layerMask.length(version));
            if (first.ok(2)) { Cursor peek = first; if (peek.i16() != 0) return first; }
            if (!layerMask.ok(4)) return first;
            layerMask.skip(layerMask.u32());
            while (layerMask.ok(12)) {
                const QByteArray sig = layerMask.take(4), key = layerMask.take(4);
                if (sig != "8BIM" && sig != "8B64") break;
                static const QList<QByteArray> wide = {"LMsk", "Lr16", "Lr32", "Layr", "Mt16", "Mt32", "Mtrn", "Alph", "FMsk", "lnk2", "FEid", "FXid", "PxSD"};
                const quint64 len = layerMask.length(version == 2 && wide.contains(key) ? 2 : 1);
                Cursor data = layerMask.section(len);
                if (key == "Lr16") return data;
                const quint64 pad = (4 - len % 4) % 4; if (!layerMask.ok(pad)) break; layerMask.skip(pad);
            }
            return first;
        };
        auto info = findLayers();
        int count = info.ok(2) ? info.i16() : 0; if (count < 0) count = -count;
        ImportBudget::charge(ImportBudget::Objects, count);
        for (int i = 0; i < count; ++i) {
            ImportBudget::checkpoint(); Rec r;
            const qint64 top = info.i32(), left = info.i32(), bottom = info.i32(), right = info.i32();
            // A layer may extend well beyond the canvas; the part outside it is
            // dropped after decoding when the layer is larger than a canvas may be.
            if (right - left < 0 || bottom - top < 0 || right - left > 30000 || bottom - top > 30000 || (right - left) * (bottom - top) > 300LL * 1024 * 1024)
                throw std::runtime_error("A PSD layer exceeds the 300-megapixel import limit.");
            // QRect stores an inclusive right/bottom, so guard INT_MIN - 1 for empty records.
            if ((! (right-left) && left == std::numeric_limits<int>::min()) || (!(bottom-top) && top == std::numeric_limits<int>::min()))
                throw std::runtime_error("Invalid empty PSD layer bounds.");
            r.rect = QRect(int(left), int(top), int(right-left), int(bottom-top));
            const int nch = info.u16(); if (nch > 56) throw std::runtime_error("Too many PSD layer channels.");
            for (int k = 0; k < nch; ++k) { const int id = info.i16(); const quint64 len = info.length(version); r.channels << qMakePair(id, len); }
            if (info.take(4) != "8BIM") throw std::runtime_error("Invalid PSD layer signature.");
            r.blend = info.take(4); r.opacity = info.u8(); r.clipped = info.u8() != 0; r.flags = info.u8(); info.u8();
            auto extra = info.section(info.u32());
            auto maskData = extra.section(extra.u32()); extra.skip(extra.u32());
            if (maskData.ok(18)) {
                const qint64 mt = maskData.i32(), ml = maskData.i32(), mb = maskData.i32(), mr = maskData.i32();
                r.maskDefault = maskData.u8(); const int maskFlags = maskData.u8();
                if (mr - ml < 0 || mb - mt < 0 || mr - ml > 30000 || mb - mt > 30000 || (mr - ml) * (mb - mt) > 300LL * 1024 * 1024)
                    throw std::runtime_error("A PSD layer mask exceeds the 300-megapixel import limit.");
                if (!(maskFlags & 2)) { r.masked = true; r.mask = QRect(int(ml), int(mt), int(mr - ml), int(mb - mt)); }
            }
            const int nameLen = extra.u8(); r.name = QString::fromLatin1(extra.take(nameLen)); extra.skip((4 - (nameLen + 1) % 4) % 4);
            while (extra.ok(12)) {
                const auto sig = extra.take(4); if (sig != "8BIM" && sig != "8B64") throw std::runtime_error("Invalid PSD additional layer data.");
                const auto key = extra.take(4);
                static const QList<QByteArray> wideKeys = {"LMsk", "Lr16", "Lr32", "Layr", "Mt16", "Mt32", "Mtrn", "Alph", "FMsk", "lnk2", "FEid", "FXid", "PxSD"};
                const quint64 len = extra.length(version == 2 && wideKeys.contains(key) ? 2 : 1);
                auto data = extra.section(len);
                if (key == "luni") {
                    const quint32 n = data.u32(); data.require(quint64(n) * 2);
                    QString name; name.reserve(n); for (quint32 k = 0; k < n; ++k) name += QChar(data.u16());
                    if (!name.isEmpty()) r.name = name;
                } else if (key == "lsct") r.section = int(data.u32());
                extra.skip(len % 2);
            }
            recs << r;
        }
        // Each layer is decoded, encoded and released in turn, so only one
        // is held uncompressed at a time.
        QList<QByteArray> pngs, folderMasks; QList<QRect> placed;
        // The layer a run of clipped layers above it is clipped to.
        QImage baseAlpha; QPoint baseAt; bool baseKnown = false;
        for (const Rec &r : recs) {
            ImportBudget::checkpoint(); QHash<int, QByteArray> planes; QByteArray maskPlane;
            for (const auto &ch : r.channels) {
                auto data = info.section(ch.second);
                const int compression = data.u16();
                if (!r.rect.isEmpty() && ch.first >= -1 && ch.first < colorChannels) {
                    if (planes.contains(ch.first)) throw std::runtime_error("Duplicate PSD layer channel.");
                    planes.insert(ch.first, readPlane(data, r.rect.width(), r.rect.height(), depth, compression, version));
                } else if ((!r.rect.isEmpty() || r.section == 1 || r.section == 2) && ch.first == -2 && r.masked && !r.mask.isEmpty() && maskPlane.isEmpty())
                    maskPlane = readPlane(data, r.mask.width(), r.mask.height(), depth, compression, version);
            }
            if (!r.rect.isEmpty() && !r.section) {
                for (int ch = 0; ch < colorChannels; ++ch) if (!planes.contains(ch)) throw std::runtime_error("Missing PSD layer colour channel.");
            }
            QByteArray png; QRect rect = r.rect;
            if (!r.rect.isEmpty() && !r.section) {
                const qint64 pixels = qint64(r.rect.width()) * r.rect.height();
                ImportBudget::Reservation live(ImportBudget::Raster, pixels * 4);
                QImage image = assemble(planes, r.rect.width(), r.rect.height(), mode, palette);
                planes.clear();
                const bool clip = r.clipped && baseKnown;
                if (r.masked || clip) {
                    const QRect inBase(baseAt, baseAlpha.size());
                    for (int y = 0; y < image.height(); ++y) {
                        ImportBudget::checkpoint(); QRgb *row = reinterpret_cast<QRgb *>(image.scanLine(y)); const int dy = r.rect.y() + y;
                        const uchar *baseRow = clip && dy >= inBase.top() && dy <= inBase.bottom() ? baseAlpha.constScanLine(dy - inBase.top()) : nullptr;
                        const bool maskRow = !maskPlane.isEmpty() && dy >= r.mask.top() && dy <= r.mask.bottom();
                        for (int x = 0; x < image.width(); ++x) {
                            const int dx = r.rect.x() + x; int a = qAlpha(row[x]); if (!a) continue;
                            if (r.masked) a = a * (maskRow && dx >= r.mask.left() && dx <= r.mask.right() ? uchar(maskPlane[qsizetype(dy - r.mask.top()) * r.mask.width() + dx - r.mask.left()]) : r.maskDefault) / 255;
                            if (clip) a = baseRow && dx >= inBase.left() && dx <= inBase.right() ? a * baseRow[dx - inBase.left()] / 255 : 0;
                            row[x] = (row[x] & 0x00ffffffu) | (uint(a) << 24);
                        }
                    }
                    maskPlane.clear();
                }
                if (!r.clipped) { baseAlpha = image.convertToFormat(QImage::Format_Alpha8); baseAt = r.rect.topLeft(); baseKnown = !baseAlpha.isNull(); }
                if (pixels > 64LL * 1024 * 1024) {
                    rect = r.rect.intersected(QRect(0, 0, int(width), int(height)));
                    image = rect.isEmpty() ? QImage() : image.copy(rect.translated(-r.rect.topLeft()));
                }
                if (!image.isNull()) png = pngBytes(image);
            }
            else if (!r.clipped) { baseKnown = false; baseAlpha = QImage(); }   // a folder or a layer without pixels: what sits on it stays unclipped
            QByteArray folderMask;
            if ((r.section == 1 || r.section == 2) && !maskPlane.isEmpty()) {
                ImportBudget::Reservation live(ImportBudget::Raster, qint64(r.mask.width()) * r.mask.height() * 4);
                QImage grey(r.mask.width(), r.mask.height(), QImage::Format_ARGB32);
                if (grey.isNull()) throw std::runtime_error("Unable to allocate the PSD layer image.");
                for (int y = 0; y < grey.height(); ++y) {
                    ImportBudget::checkpoint(); QRgb *row = reinterpret_cast<QRgb *>(grey.scanLine(y)); const uchar *m = reinterpret_cast<const uchar *>(maskPlane.constData()) + qsizetype(y) * grey.width();
                    for (int x = 0; x < grey.width(); ++x) row[x] = qRgba(m[x], m[x], m[x], 255);
                }
                folderMask = pngBytes(grey);
            }
            pngs << png; placed << rect; folderMasks << folderMask;
        }
        // Bottom-to-top records; folders close with a divider record below their children.
        const qreal k = 72.0 / dpi;
        std::vector<QStringList> stack(1);
        for (int i = 0; i < recs.size(); ++i) {
            const Rec &r = recs[i];
            if (r.section == 3) { stack.emplace_back(); continue; }                       // a folder's end marker: start collecting its children
            if (r.section == 1 || r.section == 2) {                                        // the folder itself, above its children
                if (stack.size() < 2) continue;
                QStringList children = stack.back(); stack.pop_back();
                QString g = QStringLiteral("<g inkscape:label=\"%1\"").arg(esc(r.name));
                if (r.opacity < 255) g += QStringLiteral(" opacity=\"%1\"").arg(num(r.opacity / 255.0));
                if (r.flags & 2) g += QStringLiteral(" display=\"none\"");
                const QString blend = psdBlend(r.blend);
                if (!blend.isEmpty() && r.blend != "pass") g += QStringLiteral(" style=\"mix-blend-mode:%1\"").arg(blend);
                QString maskDef;
                if (!folderMasks[i].isEmpty()) {
                    // The folder's mask: white shows its contents, black hides them.
                    ImportBudget::charge(ImportBudget::Output, ((folderMasks[i].size() + 2) / 3 * 4 + 1024) * 2);
                    const QRectF at(r.mask.x() * k, r.mask.y() * k, r.mask.width() * k, r.mask.height() * k);
                    const QRectF box = r.maskDefault ? QRectF(-100000, -100000, 200000, 200000) : at;
                    const QString id = QStringLiteral("psd-folder-mask-%1").arg(i);
                    maskDef = QStringLiteral("<mask id=\"%1\" maskUnits=\"userSpaceOnUse\" x=\"%2\" y=\"%3\" width=\"%4\" height=\"%5\">").arg(id, num(box.x()), num(box.y()), num(box.width()), num(box.height()));
                    if (r.maskDefault) maskDef += QStringLiteral("<rect x=\"%1\" y=\"%2\" width=\"%3\" height=\"%4\" fill=\"#%5\"/>").arg(num(box.x()), num(box.y()), num(box.width()), num(box.height()), QString::number(r.maskDefault * 0x010101, 16).rightJustified(6, QLatin1Char('0')));
                    maskDef += imageElement(folderMasks[i], at, 1, true, QString(), QString()) + QStringLiteral("</mask>");
                    g += QStringLiteral(" mask=\"url(#%1)\"").arg(id);
                }
                stack.back() << maskDef + g + QLatin1Char('>') + children.join(QString()) + QStringLiteral("</g>");
                continue;
            }
            if (pngs[i].isEmpty()) continue;
            const QByteArray png = pngs[i]; const QRect rect = placed[i];
            ImportBudget::charge(ImportBudget::Output, ((png.size() + 2) / 3 * 4 + 1024) * 2);
            stack.back() << imageElement(png, QRectF(rect.x() * k, rect.y() * k, rect.width() * k, rect.height() * k), r.opacity / 255.0, !(r.flags & 2), psdBlend(r.blend), r.name);
        }
        while (stack.size() > 1) { QStringList children = stack.back(); stack.pop_back(); stack.back() << children.join(QString()); }
        body = stack.front().join(QString());
    }
    if (body.isEmpty()) {
        // No layers: decode the merged picture. Extra spot channels must not
        // overwrite the first alpha channel.
        const int compression = c.u16();
        if (compression != 0 && compression != 1) throw std::runtime_error("ZIP-compressed PSD images are not supported. Save a copy with raw or RLE compression.");
        QList<quint32> counts;
        if (compression == 1) {
            c.require(quint64(channels) * height * (version == 2 ? 4 : 2));
            counts.reserve(channels * height);
            for (quint64 k = 0; k < quint64(channels) * height; ++k) counts << (version == 2 ? c.u32() : c.u16());
        }
        QHash<int, QByteArray> planes;
        const int rowBytes = depth == 1 ? (width + 7) / 8 : width * (depth == 16 ? 2 : 1);
        for (int ch = 0; ch < channels; ++ch) {
            ImportBudget::checkpoint(); QByteArray plane;
            if (compression == 0) plane = readPlane(c, width, height, depth, 0, version);
            else {
                ImportBudget::charge(ImportBudget::Decoded, qint64(rowBytes) * height + qint64(width) * height);
                QByteArray raw; raw.reserve(rowBytes * height);
                for (quint32 y = 0; y < height; ++y) { ImportBudget::checkpoint(); auto row = c.section(counts[ch * height + y]); raw += unpackBits(row, rowBytes); }
                plane = samples(raw, width, height, depth);
            }
            if (ch <= colorChannels) planes.insert(ch == colorChannels ? -1 : ch, plane);
        }
        ImportBudget::charge(ImportBudget::Raster, qint64(width) * height * 4);
        const QImage merged = assemble(planes, width, height, mode, palette);
        const QByteArray png = pngBytes(merged);
        ImportBudget::charge(ImportBudget::Output, ((png.size() + 2) / 3 * 4 + 1024) * 2);
        const qreal k = 72.0 / dpi;
        body = imageElement(png, QRectF(0, 0, width * k, height * k), 1, true, QString(), title);
    }
    const qreal k = 72.0 / dpi;
    return svgDocument(body, width * k, height * k, title, layer);
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return {}; }
}

// ── ORA write ────────────────────────────────────────────────────────────

QByteArray RasterLayers::writeOra(const QList<LayerImage> &layers, const QImage &merged, const QSize &canvas, qreal dpi, QString *error) {
    if (canvas.isEmpty()) { if (error) *error = QStringLiteral("Nothing to write"); return {}; }
    ZipWriter zip;
    zip.add(QStringLiteral("mimetype"), "image/openraster", true);
    QByteArray xml;
    {
        QXmlStreamWriter x(&xml); x.setAutoFormatting(true);
        x.writeStartDocument();
        x.writeStartElement(QStringLiteral("image"));
        x.writeAttribute(QStringLiteral("version"), QStringLiteral("0.0.3"));
        x.writeAttribute(QStringLiteral("w"), QString::number(canvas.width())); x.writeAttribute(QStringLiteral("h"), QString::number(canvas.height()));
        x.writeAttribute(QStringLiteral("xres"), QString::number(int(std::lround(dpi)))); x.writeAttribute(QStringLiteral("yres"), QString::number(int(std::lround(dpi))));
        x.writeStartElement(QStringLiteral("stack"));
        for (int i = layers.size() - 1; i >= 0; --i) {   // top first
            const LayerImage &l = layers[i];
            x.writeStartElement(QStringLiteral("layer"));
            x.writeAttribute(QStringLiteral("name"), l.name.isEmpty() ? QStringLiteral("Layer %1").arg(i + 1) : l.name);
            x.writeAttribute(QStringLiteral("src"), QStringLiteral("data/layer%1.png").arg(i + 1));
            x.writeAttribute(QStringLiteral("x"), QString::number(l.offset.x())); x.writeAttribute(QStringLiteral("y"), QString::number(l.offset.y()));
            x.writeAttribute(QStringLiteral("opacity"), num(l.opacity));
            x.writeAttribute(QStringLiteral("visibility"), l.visible ? QStringLiteral("visible") : QStringLiteral("hidden"));
            x.writeAttribute(QStringLiteral("composite-op"), oraOp(l.blend));
            x.writeEndElement();
        }
        x.writeEndElement(); x.writeEndElement(); x.writeEndDocument();
    }
    zip.add(QStringLiteral("stack.xml"), xml);
    for (int i = 0; i < layers.size(); ++i) zip.add(QStringLiteral("data/layer%1.png").arg(i + 1), pngBytes(layers[i].image.convertToFormat(QImage::Format_ARGB32)));
    QImage flat = merged.convertToFormat(QImage::Format_ARGB32);
    if (flat.isNull()) { flat = QImage(canvas, QImage::Format_ARGB32); flat.fill(Qt::transparent); }
    zip.add(QStringLiteral("mergedimage.png"), pngBytes(flat));
    zip.add(QStringLiteral("Thumbnails/thumbnail.png"), pngBytes(flat.scaled(256, 256, Qt::KeepAspectRatio, Qt::SmoothTransformation)));
    return zip.finish();
}

// ── PSD write ────────────────────────────────────────────────────────────

QByteArray RasterLayers::writePsd(const QList<LayerImage> &layersIn, const QImage &mergedIn, const QSize &canvas, qreal dpi, QString *error) {
    if (canvas.isEmpty() || canvas.width() > 30000 || canvas.height() > 30000) { if (error) *error = QStringLiteral("The PSD would exceed 30000 pixels per side"); return {}; }
    QByteArray out;
    auto put16 = [&](quint16 v) { uchar d[2]; qToBigEndian(v, d); out.append(reinterpret_cast<const char *>(d), 2); };
    auto put32 = [&](quint32 v) { uchar d[4]; qToBigEndian(v, d); out.append(reinterpret_cast<const char *>(d), 4); };
    // Header: RGB, 8 bits, three channels in the merged picture.
    out += "8BPS"; put16(1); out += QByteArray(6, '\0'); put16(3); put32(quint32(canvas.height())); put32(quint32(canvas.width())); put16(8); put16(3);
    put32(0);   // colour mode data
    // Image resources: resolution.
    { QByteArray res; QBuffer rb(&res); rb.open(QIODevice::WriteOnly);
      res += "8BIM"; uchar d[4]; qToBigEndian<quint16>(0x03ED, d); res.append(reinterpret_cast<const char *>(d), 2); res += QByteArray(2, '\0'); qToBigEndian<quint32>(16, d); res.append(reinterpret_cast<const char *>(d), 4);
      const quint32 fixed = quint32(std::lround(dpi * 65536));
      qToBigEndian<quint32>(fixed, d); res.append(reinterpret_cast<const char *>(d), 4); qToBigEndian<quint16>(1, d); res.append(reinterpret_cast<const char *>(d), 2); qToBigEndian<quint16>(1, d); res.append(reinterpret_cast<const char *>(d), 2);
      qToBigEndian<quint32>(fixed, d); res.append(reinterpret_cast<const char *>(d), 4); qToBigEndian<quint16>(1, d); res.append(reinterpret_cast<const char *>(d), 2); qToBigEndian<quint16>(1, d); res.append(reinterpret_cast<const char *>(d), 2);
      put32(quint32(res.size())); out += res; }
    // Layers, cropped to what they paint.
    QList<LayerImage> layers; for (const LayerImage &l : layersIn) layers << cropped(l);
    QByteArray records, channelData;
    auto r16 = [&](QByteArray &b, quint16 v) { uchar d[2]; qToBigEndian(v, d); b.append(reinterpret_cast<const char *>(d), 2); };
    auto r32 = [&](QByteArray &b, quint32 v) { uchar d[4]; qToBigEndian(v, d); b.append(reinterpret_cast<const char *>(d), 4); };
    for (int i = 0; i < layers.size(); ++i) {
        const LayerImage &l = layers[i];
        const QImage img = l.image.convertToFormat(QImage::Format_ARGB32);
        const int w = img.width(), h = img.height();
        // Channel data: -1 alpha, 0 red, 1 green, 2 blue, RLE per row.
        QList<QByteArray> chans;
        for (int ch : {-1, 0, 1, 2}) {
            QByteArray data; QByteArray counts, rows;
            for (int y = 0; y < h; ++y) {
                QByteArray row; row.resize(w);
                const QRgb *px = reinterpret_cast<const QRgb *>(img.constScanLine(y));
                for (int x = 0; x < w; ++x) row[x] = char(ch == -1 ? qAlpha(px[x]) : ch == 0 ? qRed(px[x]) : ch == 1 ? qGreen(px[x]) : qBlue(px[x]));
                const QByteArray packed = packBits(row); r16(counts, quint16(packed.size())); rows += packed;
            }
            r16(data, 1); data += counts; data += rows;
            chans << data;
        }
        r32(records, quint32(l.offset.y())); r32(records, quint32(l.offset.x())); r32(records, quint32(l.offset.y() + h)); r32(records, quint32(l.offset.x() + w));
        r16(records, 4);
        const int ids[] = {-1, 0, 1, 2};
        for (int k = 0; k < 4; ++k) { r16(records, quint16(qint16(ids[k]))); r32(records, quint32(chans[k].size())); }
        records += "8BIM"; records += psdKey(l.blend); records += char(int(std::lround(std::clamp(l.opacity, 0.0, 1.0) * 255))); records += char(0); records += char(l.visible ? 0 : 2); records += char(0);
        QByteArray extra;
        r32(extra, 0); r32(extra, 0);   // no mask, no blending ranges
        const QByteArray ascii = l.name.toLatin1().left(255);
        extra += char(ascii.size()); extra += ascii; extra += QByteArray((4 - (ascii.size() + 1) % 4) % 4, '\0');
        QByteArray uni; r32(uni, quint32(l.name.size())); for (const QChar ch : l.name) r16(uni, ch.unicode());
        if (uni.size() % 2) uni += '\0';
        extra += "8BIM"; extra += "luni"; r32(extra, quint32(uni.size())); extra += uni;
        r32(records, quint32(extra.size())); records += extra;
        for (const QByteArray &cd : chans) channelData += cd;
    }
    QByteArray layerInfo; r16(layerInfo, quint16(layers.size())); layerInfo += records; layerInfo += channelData;
    if (layerInfo.size() % 2) layerInfo += '\0';
    QByteArray layerMask; r32(layerMask, quint32(layerInfo.size())); layerMask += layerInfo;
    put32(quint32(layerMask.size())); out += layerMask;
    // The merged picture over white, RLE, planar.
    QImage flat(canvas, QImage::Format_ARGB32); flat.fill(Qt::white);
    if (!mergedIn.isNull()) { QPainter p(&flat); p.drawImage(0, 0, mergedIn); }
    put16(1);
    QByteArray counts, rows;
    for (int ch = 0; ch < 3; ++ch) for (int y = 0; y < flat.height(); ++y) {
        QByteArray row; row.resize(flat.width());
        const QRgb *px = reinterpret_cast<const QRgb *>(flat.constScanLine(y));
        for (int x = 0; x < flat.width(); ++x) row[x] = char(ch == 0 ? qRed(px[x]) : ch == 1 ? qGreen(px[x]) : qBlue(px[x]));
        const QByteArray packed = packBits(row); r16(counts, quint16(packed.size())); rows += packed;
    }
    out += counts; out += rows;
    return out;
}
