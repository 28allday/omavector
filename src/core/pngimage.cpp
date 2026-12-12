#include "pngimage.h"
#include <png.h>
#include <csetjmp>
#include <vector>

namespace {
void append(png_structp png, png_bytep data, png_size_t length) {
    static_cast<QByteArray *>(png_get_io_ptr(png))->append(reinterpret_cast<const char *>(data), int(length));
}
void flush(png_structp) {}
}

QByteArray fastPng(const QImage &source, const QByteArray &iccProfile, bool allowEightBitReduction) {
    if (source.isNull()) return {};
    QImage image = source;
    int colorType = PNG_COLOR_TYPE_RGB_ALPHA, bitDepth = 8;
    switch (image.format()) {
    case QImage::Format_Grayscale8: colorType = PNG_COLOR_TYPE_GRAY; break;
    case QImage::Format_Grayscale16: colorType = PNG_COLOR_TYPE_GRAY; bitDepth = 16; break;
    case QImage::Format_RGB888: colorType = PNG_COLOR_TYPE_RGB; break;
    case QImage::Format_RGBA8888: break;
    case QImage::Format_RGBA64: bitDepth = 16; break;
    case QImage::Format_RGBX64: case QImage::Format_RGBA64_Premultiplied:
        image = image.convertToFormat(QImage::Format_RGBA64); bitDepth = 16; break;
    default:
        if (image.hasAlphaChannel()) image = image.convertToFormat(QImage::Format_RGBA8888);
        else { image = image.convertToFormat(QImage::Format_RGB888); colorType = PNG_COLOR_TYPE_RGB; }
        break;
    }
    if (image.isNull()) return {};
    // Retained DeviceN ink planes require Grayscale16 on decode, including in
    // saved-document readers. Preserve that storage contract even
    // when their samples happen to be byte-aligned.
    if (allowEightBitReduction && bitDepth == 16 && colorType == PNG_COLOR_TYPE_RGB_ALPHA) {
        // Eight-bit PDF/Illustrator samples are often held in 16-bit component
        // planes (k * 257). Encoding those as 16-bit wastes codec work. Reduce
        // only when every component is exactly representable; one genuine
        // low-order bit keeps the entire image at its original precision.
        bool eightBit = true;
        for (int y = 0; y < image.height() && eightBit; ++y) {
            const auto row = reinterpret_cast<const QRgba64 *>(image.constScanLine(y));
            for (int x = 0; x < image.width(); ++x) {
                const quint64 value = row[x];
                if ((value ^ (value >> 8)) & Q_UINT64_C(0x00ff00ff00ff00ff)) { eightBit = false; break; }
            }
        }
        if (eightBit) {
            image = image.convertToFormat(QImage::Format_RGBA8888);
            if (image.isNull()) return {};
            bitDepth = 8;
        }
    }
    QByteArray out;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return {};
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_write_struct(&png, nullptr); return {}; }
    std::vector<png_bytep> rows(size_t(image.height()));
    if (setjmp(png_jmpbuf(png))) { png_destroy_write_struct(&png, &info); return {}; }
    png_set_write_fn(png, &out, append, flush);
    png_set_filter(png, 0, PNG_FILTER_SUB);
    png_set_compression_level(png, 3);
    png_set_IHDR(png, info, png_uint_32(image.width()), png_uint_32(image.height()), bitDepth, colorType,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    if (!iccProfile.isEmpty())
        png_set_iCCP(png, info, "ICC profile", PNG_COMPRESSION_TYPE_BASE,
                     reinterpret_cast<png_const_bytep>(iccProfile.constData()), png_uint_32(iccProfile.size()));
    png_write_info(png, info);
    if (bitDepth == 16 && Q_BYTE_ORDER == Q_LITTLE_ENDIAN) png_set_swap(png);
    for (int y = 0; y < image.height(); ++y) rows[size_t(y)] = const_cast<png_bytep>(image.constScanLine(y));
    png_write_image(png, rows.data());
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    return out;
}
