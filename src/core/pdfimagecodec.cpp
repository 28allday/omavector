#include "pdfimagecodec.h"
#include <QDebug>
#include <QSet>
#include <qpdf/Pipeline.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFWriter.hh>
// Qt keywords must not affect GLib headers.
#pragma push_macro("signals")
#undef signals
#include <poppler.h>
#pragma pop_macro("signals")
#include <memory>
#include <mutex>

namespace {
using O = QPDFObjectHandle;
thread_local QString *diagnostic = nullptr;
QByteArray boundedRaw(O stream, int limit) {
    if (!stream.isStream())
        throw std::runtime_error("Missing image stream");
    auto bytes = stream.getRawStreamData();
    if (bytes->getSize() > size_t(limit))
        throw std::runtime_error("Compressed image data exceeds its size limit");
    return QByteArray(reinterpret_cast<const char *>(bytes->getBuffer()), bytes->getSize());
}
O filters(O value, bool globals = false) {
    static const QSet<QString> allowed = {
        "/ASCIIHexDecode",  "/AHx", "/ASCII85Decode",  "/A85", "/LZWDecode",  "/LZW", "/FlateDecode", "/Fl",
        "/RunLengthDecode", "/RL",  "/CCITTFaxDecode", "/CCF", "/JBIG2Decode"};
    if (value.isArray()) {
        if (value.getArrayNItems() > 8)
            throw std::runtime_error("Too many image filters");
        O out = O::newArray();
        for (int i = 0; i < value.getArrayNItems(); ++i) {
            O item = value.getArrayItem(i);
            if (!item.isName())
                throw std::runtime_error("Invalid image filter name");
            out.appendItem(filters(item, globals));
        }
        return out;
    }
    if (!value.isName() || !allowed.contains(QString::fromStdString(value.getName())) ||
        (globals &&
         (value.getName() == "/JBIG2Decode" || value.getName() == "/CCITTFaxDecode" || value.getName() == "/CCF")))
        throw std::runtime_error("Unsupported monochrome image filter");
    return O::newName(value.getName());
}
class LimitedBytes final : public Pipeline {
  public:
    QByteArray bytes;
    LimitedBytes() : Pipeline("monochrome image", nullptr) {}
    void write(const unsigned char *data, size_t length) override {
        if (length > 32 * 1024 * 1024 - size_t(bytes.size()))
            throw std::runtime_error("Wrapped monochrome data exceeds its decoding limit");
        bytes.append(reinterpret_cast<const char *>(data), qsizetype(length));
    }
    void finish() override {}
};
QByteArray generalized(O stream) {
    LimitedBytes out;
    if (!stream.pipeStreamData(&out, nullptr, 0, qpdf_dl_generalized, true))
        throw std::runtime_error("Invalid generalized image filter");
    return out.bytes;
}
void validateJbig(const QByteArray &bytes) {
    qsizetype at = 0;
    int segments = 0;
    qint64 pixels = 0, symbols = 0;
    const auto take = [&](int count) -> quint32 {
        if (count < 1 || count > 4 || at + count > bytes.size())
            throw std::runtime_error("Truncated JBIG2 segment header");
        quint32 out = 0;
        while (count--)
            out = (out << 8) | uchar(bytes[at++]);
        return out;
    };
    while (at < bytes.size()) {
        if (++segments > 65536)
            throw std::runtime_error("JBIG2 exceeds its segment limit");
        const quint32 number = take(4), flags = take(1), retention = take(1);
        quint32 refs = retention >> 5;
        if (refs == 7) {
            --at;
            refs = take(4) & 0x1fffffffu;
            if (refs > 65536)
                throw std::runtime_error("JBIG2 exceeds its reference limit");
            at += (refs + 8) / 8;
        } else if (refs > 4)
            throw std::runtime_error("Invalid JBIG2 reference count");
        at += qsizetype(refs) * (number <= 256 ? 1 : number <= 65536 ? 2 : 4);
        take(flags & 64 ? 4 : 1);
        const quint32 length = take(4);
        const qsizetype end = at + qint64(length);
        if (length == 0xffffffffu || end > bytes.size())
            throw std::runtime_error("Unbounded or truncated JBIG2 segment");
        const int type = flags & 63;
        if (type == 48 || type == 4 || type == 6 || type == 7 || type == 20 || type == 22 || type == 23 || type == 36 ||
            type == 38 || type == 39 || type == 40 || type == 42 || type == 43) {
            if (length < 8)
                throw std::runtime_error("Truncated JBIG2 region dimensions");
            const quint32 width = take(4), height = take(4);
            if (width < 1 || height < 1 || width > 20000 || height > 20000 || qint64(width) * height > 64 * 1024 * 1024)
                throw std::runtime_error("JBIG2 internal dimensions exceed their limit");
            pixels += qint64(width) * height;
            if (pixels > 256 * 1024 * 1024)
                throw std::runtime_error("JBIG2 exceeds its aggregate region limit");
        } else if (type == 0) {
            const quint32 options = take(2);
            const bool huffman = options & 1, refinement = options & 2;
            at += huffman ? 0 : ((options >> 10) & 3) ? 2 : 8;
            if (refinement && !(options & 0x1000))
                at += 4;
            const quint32 exported = take(4), added = take(4);
            symbols += added;
            if (exported > 131072 || added > 131072 || symbols > 262144)
                throw std::runtime_error("JBIG2 exceeds its symbol limit");
        }
        if (at > end)
            throw std::runtime_error("Truncated JBIG2 segment data");
        at = end;
    }
    if (!segments)
        throw std::runtime_error("Empty JBIG2 stream");
}
O parameters(O value, QPDF &pdf, int depth = 0) {
    if (depth > 4)
        throw std::runtime_error("Image filter parameters exceed the nesting limit");
    if (value.isNull())
        return O::newNull();
    if (value.isArray()) {
        if (value.getArrayNItems() > 8)
            throw std::runtime_error("Too many image filters");
        O out = O::newArray();
        for (int i = 0; i < value.getArrayNItems(); ++i)
            out.appendItem(parameters(value.getArrayItem(i), pdf, depth + 1));
        return out;
    }
    if (!value.isDictionary())
        throw std::runtime_error("Invalid image filter parameters");
    O out = O::newDictionary();
    static const QSet<QString> allowed = {"/K",         "/EndOfLine",  "/EncodedByteAlign", "/Columns",
                                          "/Rows",      "/EndOfBlock", "/BlackIs1",         "/DamagedRowsBeforeError",
                                          "/Predictor", "/Colors",     "/BitsPerComponent", "/EarlyChange"};
    for (const auto &key : value.getKeys()) {
        O v = value.getKey(key);
        if (key == "/JBIG2Globals") {
            const QByteArray bytes = boundedRaw(v, 16 * 1024 * 1024);
            O stream = pdf.newStream(bytes.toStdString());
            // Globals may themselves be wrapped in a generalized filter.
            O filter = v.getDict().getKey("/Filter");
            if (!filter.isNull())
                stream.getDict().replaceKey("/Filter", filters(filter, true));
            O dp = v.getDict().getKey("/DecodeParms");
            if (!dp.isNull())
                stream.getDict().replaceKey("/DecodeParms", parameters(dp, pdf, depth + 1));
            validateJbig(generalized(stream));
            out.replaceKey(key, stream);
        } else if (allowed.contains(QString::fromStdString(key))) {
            if (!v.isNumber() && !v.isBool())
                throw std::runtime_error("Invalid scalar image filter parameter");
            if (v.isNumber() && (v.getNumericValue() < -1000000 || v.getNumericValue() > 1000000))
                throw std::runtime_error("Image filter parameter exceeds its limit");
            if ((key == "/Columns" || key == "/Rows") && v.isNumber() &&
                (v.getNumericValue() < 0 || v.getNumericValue() > 20000))
                throw std::runtime_error("Fax dimensions exceed their limit");
            out.replaceKey(key, O::parse(v.unparseResolved()));
        }
    }
    return out;
}
} // namespace
QByteArray PdfImageCodec::monochrome(O image, int width, int height, QString *error) {
    try {
        if (width < 1 || height < 1 || width > 20000 || height > 20000 || qint64(width) * height > 64 * 1024 * 1024)
            throw std::runtime_error("Monochrome image dimensions exceed their limit");
        const QByteArray raw = boundedRaw(image, 32 * 1024 * 1024);
        QPDF pdf;
        pdf.emptyPDF();
        O stream = pdf.newStream(raw.toStdString());
        O d = O::parse(
            "<< /Type /XObject /Subtype /Image /BitsPerComponent 1 /ColorSpace /DeviceGray /Interpolate false >>");
        d.replaceKey("/Width", O::newInteger(width));
        d.replaceKey("/Height", O::newInteger(height));
        O filter = image.getDict().getKey("/Filter");
        if (filter.isArray() && filter.getArrayNItems() > 8)
            throw std::runtime_error("Too many image filters");
        if (!filter.isName() && !filter.isArray())
            throw std::runtime_error("Invalid image filter");
        d.replaceKey("/Filter", filters(filter));
        d.replaceKey("/DecodeParms", parameters(image.getDict().getKey("/DecodeParms"), pdf));
        stream.replaceDict(d);
        const O chain = d.getKey("/Filter");
        const int count = chain.isArray() ? chain.getArrayNItems() : 1;
        const O last = chain.isArray() ? chain.getArrayItem(count - 1) : chain;
        if (last.isNameAndEquals("/JBIG2Decode")) {
            O decoded = pdf.newStream(raw.toStdString());
            if (count > 1) {
                O prefix = O::newArray(), params = O::newArray();
                const O dp = d.getKey("/DecodeParms");
                for (int i = 0; i < count - 1; ++i) {
                    prefix.appendItem(filters(chain.getArrayItem(i), true));
                    params.appendItem(dp.isArray() && i < dp.getArrayNItems() ? dp.getArrayItem(i) : O::newNull());
                }
                decoded.getDict().replaceKey("/Filter", prefix);
                decoded.getDict().replaceKey("/DecodeParms", params);
            }
            validateJbig(generalized(decoded));
        }
        O page = O::parse("<< /Type /Page /Resources << /XObject << >> >> >>");
        page.replaceKey("/MediaBox",
                        O::newArray({O::newInteger(0), O::newInteger(0), O::newInteger(width), O::newInteger(height)}));
        page.getKey("/Resources").getKey("/XObject").replaceKey("/Im", stream);
        page.replaceKey("/Contents",
                        pdf.newStream(std::to_string(width) + " 0 0 " + std::to_string(height) + " 0 0 cm /Im Do"));
        QPDFPageDocumentHelper(pdf).addPage(pdf.makeIndirectObject(page), false);
        QPDFWriter writer(pdf);
        writer.setOutputMemory();
        writer.write();
        auto bytes = writer.getBufferSharedPointer();
        GError *failure = nullptr;
        auto storage = g_bytes_new_static(bytes->getBuffer(), bytes->getSize());
        PopplerDocument *rawDocument = poppler_document_new_from_bytes(storage, nullptr, &failure);
        g_bytes_unref(storage);
        if (failure)
            g_error_free(failure);
        if (!rawDocument)
            throw std::runtime_error("The monochrome decoder could not read the image");
        std::unique_ptr<PopplerDocument, decltype(&g_object_unref)> doc(rawDocument, g_object_unref);
        std::unique_ptr<PopplerPage, decltype(&g_object_unref)> p(poppler_document_get_page(doc.get(), 0),
                                                                  g_object_unref);
        if (!p)
            throw std::runtime_error("Missing monochrome image page");
        static std::once_flag callback;
        std::call_once(callback, [] {
            g_log_set_handler(
                "Poppler", GLogLevelFlags(G_LOG_LEVEL_INFO | G_LOG_LEVEL_WARNING | G_LOG_LEVEL_CRITICAL),
                [](const gchar *domain, GLogLevelFlags level, const gchar *message, gpointer) {
                    if (diagnostic) {
                        if (diagnostic->size() < 4096)
                            *diagnostic += QString::fromUtf8(message) + '\n';
                    } else
                        g_log_default_handler(domain, level, message, nullptr);
                },
                nullptr);
        });
        QString messages;
        diagnostic = &messages;
        struct Clear {
            ~Clear() { diagnostic = nullptr; }
        } clear;
        GList *mapping = poppler_page_get_image_mapping(p.get());
        const int id = mapping && !mapping->next ? static_cast<PopplerImageMapping *>(mapping->data)->image_id : -1;
        poppler_page_free_image_mapping(mapping);
        if (id < 0)
            throw std::runtime_error("The monochrome image stream is damaged or unsupported");
        std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> decoded(poppler_page_get_image(p.get(), id),
                                                                                   cairo_surface_destroy);
        if (!decoded || cairo_surface_status(decoded.get()) != CAIRO_STATUS_SUCCESS ||
            cairo_surface_get_type(decoded.get()) != CAIRO_SURFACE_TYPE_IMAGE ||
            cairo_image_surface_get_width(decoded.get()) != width ||
            cairo_image_surface_get_height(decoded.get()) != height || !messages.isEmpty())
            throw std::runtime_error(
                (QString("The monochrome image stream is damaged or unsupported. ") + messages.trimmed())
                    .toStdString());
        const auto pixelFormat = cairo_image_surface_get_format(decoded.get());
        if (pixelFormat != CAIRO_FORMAT_RGB24 && pixelFormat != CAIRO_FORMAT_ARGB32)
            throw std::runtime_error("Unexpected monochrome decoder pixel format");
        cairo_surface_flush(decoded.get());
        const int stride = (width + 7) / 8;
        QByteArray out(qsizetype(stride) * height, 0);
        // Extract intrinsic image samples, without rendering/resampling them on
        // a page. This also preserves every bit in odd-width fax scanlines.
        for (int y = 0; y < height; ++y) {
            const auto *row =
                reinterpret_cast<const quint32 *>(cairo_image_surface_get_data(decoded.get()) +
                                                  qsizetype(y) * cairo_image_surface_get_stride(decoded.get()));
            for (int x = 0; x < width; ++x)
                if ((row[x] & 255) >= 128)
                    out[y * stride + x / 8] |= char(1 << (7 - (x & 7)));
        }
        return out;
    } catch (const std::exception &e) {
        if (error)
            *error = QString::fromUtf8(e.what());
        return {};
    }
}
