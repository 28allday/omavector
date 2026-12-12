#include "colorpipeline.h"
#include "core/readbudget.h"
#include <OpenColorIO/OpenColorIO.h>
#include <lcms2.h>
#include <QCryptographicHash>
#include <QFile>
#include <QHash>
#include <QCache>
#include <QMutex>
#include <QMutexLocker>
#include <QSemaphore>
#include <QThread>
#include <QThreadPool>
#include <algorithm>
#include <exception>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <cmath>
#include <vector>

namespace OCIO = OCIO_NAMESPACE;
namespace {
struct Service {
    QByteArray bytes;
    OCIO::ConstConfigRcPtr config;
    QMutex mutex;
    QHash<QString, OCIO::ConstCPUProcessorRcPtr> processors;
    Service() {
        QFile file(QStringLiteral(":/color/oma-design-v2.ocio"));
        if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("Bundled OCIO configuration is missing");
        bytes = file.readAll(); std::istringstream stream(bytes.toStdString());
        config = OCIO::Config::CreateFromStream(stream); config->validate();
    }
    OCIO::ConstCPUProcessorRcPtr processor(const QString &from, const QString &to, bool view) {
        QMutexLocker lock(&mutex);
        const QString key = from + QLatin1Char('|') + to + (view ? QStringLiteral("|view") : QString());
        if (!processors.contains(key)) {
            auto p = view ? config->getProcessor(from.toUtf8().constData(), "sRGB", to.toUtf8().constData(), OCIO::TRANSFORM_DIR_FORWARD)
                          : config->getProcessor(from.toUtf8().constData(), to.toUtf8().constData());
            processors.insert(key, p->getOptimizedCPUProcessor(OCIO::OPTIMIZATION_LOSSLESS));
        }
        return processors.value(key);
    }
};
Service &service() { static Service instance; return instance; }
QThreadPool &colorPool() {
    static auto pool = [] {
        auto p = std::make_unique<QThreadPool>();
        p->setMaxThreadCount(std::clamp(QThread::idealThreadCount() - 1, 1, 31));
        return p;
    }();
    return *pool;
}
template<class Work>
void runColorBands(int height, int width, qint64 minPixels, const Work &work) {
    if (height <= 0 || width <= 0) return;
    const qint64 area = qint64(width) * height;
    const int maxWorkers = std::clamp(QThread::idealThreadCount(), 1, 32);
    const int byWork = int(std::max<qint64>(1, area / (16 * 1024)));
    const int workers = QThread::idealThreadCount() < 2 || area < minPixels
        ? 1 : std::min({maxWorkers, byWork, height});
    if (workers < 2) { work(0, height, true); return; }
    QSemaphore complete;
    std::exception_ptr failure;
    std::mutex failureMutex;
    const auto run = [&](int band, bool mainThread) {
        const int y0 = height * band / workers;
        const int y1 = height * (band + 1) / workers;
        try { if (y0 < y1) work(y0, y1, mainThread); }
        catch (...) { std::lock_guard lock(failureMutex); if (!failure) failure = std::current_exception(); }
    };
    for (int i = 1; i < workers; ++i) colorPool().start([&, i] { run(i, false); complete.release(); });
    run(0, true);
    complete.acquire(workers - 1);
    if (failure) std::rethrow_exception(failure);
}
void unpremultiplyRow(const float *src, float *dst, int width) {
    for (int x = 0; x < width; ++x) {
        const float a = src[4*x+3];
        if (a <= 0.f) {
            dst[4*x] = 0.f; dst[4*x+1] = 0.f; dst[4*x+2] = 0.f; dst[4*x+3] = 0.f;
        } else if (a == 1.f) {
            dst[4*x] = src[4*x]; dst[4*x+1] = src[4*x+1]; dst[4*x+2] = src[4*x+2]; dst[4*x+3] = 1.f;
        } else {
            const float inv = 1.f / a;
            dst[4*x] = src[4*x] * inv; dst[4*x+1] = src[4*x+1] * inv; dst[4*x+2] = src[4*x+2] * inv; dst[4*x+3] = a;
        }
    }
}
QImage transform(const QImage &image, const QString &from, const QString &to, bool view = false) {
    if (image.isNull()) return {};
    const auto processor = service().processor(from, to, view);
    const bool noOp = processor->isNoOp();
    const bool fusedPremul = image.format() == QImage::Format_RGBA32FPx4_Premultiplied;
    if (noOp && !fusedPremul) {
        QImage out = image.format() == QImage::Format_RGBA32FPx4 ? image : image.convertToFormat(QImage::Format_RGBA32FPx4);
        if (out.colorSpace().isValid()) out.setColorSpace({});
        return out;
    }
    QImage out;
    if (fusedPremul) {
        out = QImage(image.size(), QImage::Format_RGBA32FPx4);
        if (out.isNull()) return {};
        out.setDevicePixelRatio(image.devicePixelRatio());
    } else {
        out = image.format() == QImage::Format_RGBA32FPx4 ? image.copy() : image.convertToFormat(QImage::Format_RGBA32FPx4);
        if (out.isNull()) return {};
        if (out.colorSpace().isValid()) out.setColorSpace({});
    }
    const int w = out.width(), h = out.height();
    uchar *const dstBase = out.bits();
    const qsizetype dstStride = out.bytesPerLine();
    const uchar *const srcBase = fusedPremul ? image.constBits() : nullptr;
    const qsizetype srcStride = fusedPremul ? image.bytesPerLine() : 0;
    // Nonlinear transforms see straight RGB; data/no-op processors preserve it.
    // Alpha is coverage, never an OCIO channel. Preserve it explicitly even
    // if a processor's exponent optimization perturbs its identity channel.
    runColorBands(h, w, 32 * 1024, [&](int y0, int y1, bool mainThread) {
        std::vector<float> alpha(noOp ? 0 : size_t(w));
        for (int y = y0; y < y1; ++y) {
            if (mainThread && ((y - y0) & 31) == 0) ReadBudget::checkpoint();
            auto *row = reinterpret_cast<float *>(dstBase + qsizetype(y) * dstStride);
            if (fusedPremul) {
                const auto *src = reinterpret_cast<const float *>(srcBase + qsizetype(y) * srcStride);
                unpremultiplyRow(src, row, w);
            }
            if (!noOp) {
                for (int x = 0; x < w; ++x) alpha[size_t(x)] = row[4*x+3];
                OCIO::PackedImageDesc pixels(row, w, 1, 4, OCIO::BIT_DEPTH_F32,
                                             sizeof(float), 4 * sizeof(float), dstStride);
                processor->apply(pixels);
                for (int x = 0; x < w; ++x) row[4*x+3] = alpha[size_t(x)];
            }
        }
    });
    return out;
}
bool outside(const float *rgb) {
    for (int i = 0; i < 3; ++i) if (!std::isfinite(rgb[i]) || rgb[i] < -.002f || rgb[i] > 1.002f) return true;
    return false;
}
struct Profile {
    cmsHPROFILE value = nullptr;
    explicit Profile(cmsHPROFILE v) : value(v) {}
    ~Profile() { if (value) cmsCloseProfile(value); }
};
}
QString OmaColor::version() { return QString::fromLatin1(OCIO::GetVersion()); }
QString OmaColor::fingerprint() { static const QString hash = QString::fromLatin1(QCryptographicHash::hash(service().bytes, QCryptographicHash::Sha256).toHex()); return hash; }
QStringList OmaColor::workingSpaces() { return {QStringLiteral("sRGB"), QStringLiteral("Display P3"), QStringLiteral("Adobe RGB")}; }
QStringList OmaColor::views() { return {QStringLiteral("Standard"), QStringLiteral("Grayscale")}; }
QString OmaColor::validate(const QString &config, const QString &space, const QString &hash) {
    try {
        if (config != QLatin1String(ConfigId)) return QStringLiteral("Colour configuration '%1' is unavailable. Choose Oma Design v2 in Colour Settings.").arg(config);
        if (!workingSpaces().contains(space)) return QStringLiteral("Working colour space '%1' is unsupported by Oma Design v2.").arg(space);
        if (!hash.isEmpty() && hash != fingerprint()) return QStringLiteral("The colour configuration differs from the version saved in this document. Review and accept it in Colour Settings.");
        service().processor(space, QStringLiteral("Standard"), true);
    } catch (const std::exception &e) { return QString::fromUtf8(e.what()); }
    return {};
}
QString OmaColor::linearSpace(const QString &space) {
    if (space.startsWith(QLatin1String("Linear ")) && workingSpaces().contains(space.mid(7))) return space;
    if (workingSpaces().contains(space)) return QStringLiteral("Linear ") + space;
    throw std::runtime_error("Unsupported linear working colour space");
}
QColor OmaColor::linearColor(const QColor &color, const QString &space) {
    if (!color.isValid()) return color;
    // Repeated solid paints should not invoke a one-pixel OCIO processor for
    // every path on every frame. RGB's complete 16-bit channels form an exact
    // key; extended-range and other colour models retain the uncached path.
    static thread_local QCache<QPair<QString, quint64>, QColor> cache(4096);
    const bool cacheable = color.spec() == QColor::Rgb;
    const QPair<QString, quint64> key{space, cacheable ? quint64(color.rgba64()) : 0};
    if (cacheable) if (const auto *hit = cache.object(key)) return *hit;
    float rgb[4] = {color.redF(), color.greenF(), color.blueF(), color.alphaF()};
    OCIO::PackedImageDesc sample(rgb, 1, 1, 4, OCIO::BIT_DEPTH_F32, sizeof(float), 4 * sizeof(float), 4 * sizeof(float));
    service().processor(space, linearSpace(space), false)->apply(sample);
    const QColor result = QColor::fromRgbF(rgb[0], rgb[1], rgb[2], color.alphaF());
    if (cacheable) cache.insert(key, new QColor(result));
    return result;
}
QColorSpace OmaColor::iccSpace(const QString &space) {
    if (space.startsWith(QLatin1String("Linear "))) {
        auto result = iccSpace(space.mid(7));
        if (result.isValid()) result.setTransferFunction(QColorSpace::TransferFunction::Linear);
        return result;
    }
    if (space == QLatin1String("sRGB")) return QColorSpace(QColorSpace::SRgb);
    if (space == QLatin1String("Display P3")) return QColorSpace(QColorSpace::DisplayP3);
    if (space == QLatin1String("Adobe RGB")) return QColorSpace(QColorSpace::AdobeRgb);
    return {};
}
QImage OmaColor::toPaintFormat(QImage image) {
    if (image.format() == PaintFormat || image.isNull()) return image;
    const QPixelFormat pixel = image.pixelFormat();
    if (image.hasAlphaChannel() && pixel.premultiplied() == QPixelFormat::Premultiplied && pixel.bitsPerPixel() <= 32)
        image = std::move(image).convertToFormat(QImage::Format_RGBA64_Premultiplied);
    return std::move(image).convertToFormat(PaintFormat);
}
QImage OmaColor::convert(const QImage &image, const QString &from, const QString &to) { return transform(image, from, to); }
QImage OmaColor::display(const QImage &image, const QString &from, const QString &view, bool gamutWarning) {
    QImage out = transform(image, from, view, true);
    if (gamutWarning) {
        const QImage linear = convert(image, from, QStringLiteral("Linear sRGB"));
        const int w = out.width(), h = out.height();
        uchar *const outBase = out.bits();
        const qsizetype outStride = out.bytesPerLine();
        const uchar *const refBase = linear.constBits();
        const qsizetype refStride = linear.bytesPerLine();
        runColorBands(h, w, 64 * 1024, [&](int y0, int y1, bool mainThread) {
            for (int y = y0; y < y1; ++y) {
                if (mainThread && ((y - y0) & 31) == 0) ReadBudget::checkpoint();
                auto *row = reinterpret_cast<float *>(outBase + qsizetype(y) * outStride);
                const auto *ref = reinterpret_cast<const float *>(refBase + qsizetype(y) * refStride);
                for (int x = 0; x < w; ++x) if (ref[4*x+3] > 0 && outside(ref + 4*x)) row[4*x] = row[4*x+1] = row[4*x+2] = 128.f / 255.f;
            }
        });
    }
    out.setColorSpace(QColorSpace(QColorSpace::SRgb)); return out;
}
QColor OmaColor::displayColor(const QColor &color, const QString &from) {
    QImage pixel(1, 1, QImage::Format_RGBA32FPx4); pixel.fill(color);
    return display(pixel, from).convertToFormat(QImage::Format_ARGB32).pixelColor(0, 0);
}
bool OmaColor::outOfSrgb(const QColor &color, const QString &from) {
    QImage pixel(1, 1, QImage::Format_RGBA32FPx4); pixel.fill(color);
    const QImage linear = convert(pixel, from, QStringLiteral("Linear sRGB"));
    return outside(reinterpret_cast<const float *>(linear.constBits()));
}
QImage OmaColor::importImage(const QImage &image, const QString &workingSpace) {
    if (image.isNull()) return {};
    const QColorSpace source = image.colorSpace();
    if (source.isValid()) {
        for (const QString &space : workingSpaces()) {
            if (source == iccSpace(space)) return convert(image, space, workingSpace);
            if (source == iccSpace(linearSpace(space))) return convert(image, linearSpace(space), workingSpace);
        }
        // Arbitrary embedded ICC enters through Little CMS, then the same
        // OCIO RGB transform used by vector colours. Original bytes stay intact.
        const QByteArray bytes = source.iccProfile();
        Profile in(cmsOpenProfileFromMem(bytes.constData(), cmsUInt32Number(bytes.size()))), srgb(cmsCreate_sRGBProfile());
        if (!in.value || !srgb.value) throw std::runtime_error("Cannot read embedded image ICC profile");
        const auto signature = cmsGetColorSpace(in.value);
        const bool cmyk = signature == cmsSigCmykData, gray = signature == cmsSigGrayData;
        if (signature != cmsSigRgbData && !cmyk && !gray) throw std::runtime_error("Unsupported embedded ICC colour model");
        QImage pixels = image.convertToFormat(cmyk ? QImage::Format_CMYK8888 : QImage::Format_RGBA32FPx4);
        QImage result(image.size(), QImage::Format_RGBA32FPx4); result.setDevicePixelRatio(image.devicePixelRatio());
        const cmsUInt32Number inputType = cmyk ? TYPE_CMYK_8 : gray ? TYPE_GRAY_FLT : TYPE_RGBA_FLT;
        cmsHTRANSFORM icc = cmsCreateTransform(in.value, inputType, srgb.value, TYPE_RGBA_FLT, INTENT_RELATIVE_COLORIMETRIC,
            cmsFLAGS_BLACKPOINTCOMPENSATION | ((!cmyk && !gray) ? cmsFLAGS_COPY_ALPHA : 0));
        if (!icc) throw std::runtime_error("Cannot build embedded image ICC transform");
        std::vector<float> grayRow(image.width());
        for (int y = 0; y < image.height(); ++y) {
            if ((y & 31) == 0) ReadBudget::checkpoint();
            auto dest = reinterpret_cast<float *>(result.scanLine(y));
            const auto src = reinterpret_cast<const float *>(pixels.constScanLine(y));
            if (gray) for (int x = 0; x < image.width(); ++x) grayRow[x] = src[4*x];
            cmsDoTransform(icc, gray ? static_cast<const void *>(grayRow.data()) : pixels.constScanLine(y), dest, image.width());
            if (gray || cmyk) for (int x = 0; x < image.width(); ++x) dest[4*x+3] = gray ? src[4*x+3] : 1.f;
        }
        cmsDeleteTransform(icc); return convert(result, QStringLiteral("sRGB"), workingSpace);
    }
    return convert(image, QStringLiteral("sRGB"), workingSpace);
}
QImage OmaColor::output(const QImage &image, const QString &from, const QString &to) {
    const auto profile = iccSpace(to);
    if (!profile.isValid()) throw std::runtime_error("Output space has no supported ICC profile");
    QImage out = convert(image, from, to); out.setColorSpace(profile); return out;
}
