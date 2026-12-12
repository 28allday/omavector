#include "printcolor.h"
#include "devicecmyk.h"
#include "color/colorpipeline.h"
#include <QColorSpace>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QStandardPaths>
#include <lcms2.h>
#include <algorithm>
#include <cmath>
#include <memory>

namespace {
struct Profile {
    cmsHPROFILE value = nullptr;
    explicit Profile(cmsHPROFILE v = nullptr) : value(v) {}
    ~Profile() { if (value) cmsCloseProfile(value); }
    Profile(const Profile &) = delete; Profile &operator=(const Profile &) = delete;
};
struct Transform {
    cmsHTRANSFORM value = nullptr;
    explicit Transform(cmsHTRANSFORM v = nullptr) : value(v) {}
    ~Transform() { if (value) cmsDeleteTransform(value); }
    Transform(const Transform &) = delete; Transform &operator=(const Transform &) = delete;
};

QMutex g_mutex;
QString g_chosen;                  // the user's profile path, empty = automatic
int g_intent = INTENT_RELATIVE_COLORIMETRIC;
bool g_scanned = false;
QVariantList g_found;              // [{path, name}] from the scan

QString descriptionOf(cmsHPROFILE p, const QString &fallback) {
    char buf[256] = {0};
    if (p && cmsGetProfileInfoASCII(p, cmsInfoDescription, "en", "US", buf, sizeof buf) > 0 && buf[0]) return QString::fromLatin1(buf).trimmed();
    return fallback;
}
bool isCmykProfile(const QString &path, QString *name) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly) || f.size() > 32 * 1024 * 1024) return false;
    const QByteArray bytes = f.readAll();
    Profile p(cmsOpenProfileFromMem(bytes.constData(), cmsUInt32Number(bytes.size())));
    if (!p.value || cmsGetColorSpace(p.value) != cmsSigCmykData) return false;
    if (name) *name = descriptionOf(p.value, QFileInfo(path).completeBaseName());
    return true;
}
void scanLocked() {
    if (g_scanned) return;
    g_scanned = true;
    QStringList dirs;
    for (const QString &d : QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation)) dirs << d + QStringLiteral("/color/icc");
    dirs << QDir::homePath() + QStringLiteral("/.color/icc") << QStringLiteral("/usr/share/color/icc") << QStringLiteral("/usr/local/share/color/icc")
         << QStringLiteral("/usr/share/ghostscript/iccprofiles");
    for (const QString &extra : qEnvironmentVariable("OMAVECTOR_ICC_DIRS").split(QLatin1Char(':'), Qt::SkipEmptyParts)) dirs.prepend(extra);
    dirs.removeDuplicates();
    QSet<QString> seen;
    for (const QString &dir : dirs) {
        if (!QFileInfo(dir).isDir()) continue;
        QDirIterator it(dir, {QStringLiteral("*.icc"), QStringLiteral("*.icm"), QStringLiteral("*.ICC"), QStringLiteral("*.ICM")}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = it.next();
            const QString canonical = QFileInfo(path).canonicalFilePath();
            if (canonical.isEmpty() || seen.contains(canonical)) continue;
            QString name;
            if (!isCmykProfile(path, &name)) continue;
            seen.insert(canonical);
            g_found << QVariantMap{{QStringLiteral("path"), path}, {QStringLiteral("name"), name}};
        }
    }
    // Press standards first, generic Ghostscript profiles last.
    const auto rank = [](const QVariant &v) {
        const QString n = (v.toMap().value(QStringLiteral("name")).toString() + v.toMap().value(QStringLiteral("path")).toString()).toLower();
        if (n.contains(QLatin1String("fogra")) || n.contains(QLatin1String("iso coated")) || n.contains(QLatin1String("isocoated"))) return 0;
        if (n.contains(QLatin1String("swop")) || n.contains(QLatin1String("gracol")) || n.contains(QLatin1String("japan"))) return 1;
        if (n.contains(QLatin1String("ghostscript"))) return 3;
        return 2;
    };
    std::stable_sort(g_found.begin(), g_found.end(), [&](const QVariant &a, const QVariant &b) { return rank(a) < rank(b); });
}
QString pathLocked() {
    if (!g_chosen.isEmpty()) return g_chosen;
    scanLocked();
    return g_found.isEmpty() ? QString() : g_found.first().toMap().value(QStringLiteral("path")).toString();
}

// One set of transforms per (working space, press profile).
struct Bridge {
    Profile work, press, lab;
    Transform toCmyk, fromCmyk, toLab, fromLab, srgbToCmyk, cmykToSrgb;
    // Relative colorimetric forward legs for the gamut check when the chosen
    // intent differs: perceptual moves in-gamut colours too, so measuring the
    // round trip through it would flag almost everything.
    Transform toCmykGamut, srgbToCmykGamut;
    cmsHTRANSFORM gamutToCmyk() const { return toCmykGamut.value ? toCmykGamut.value : toCmyk.value; }
    cmsHTRANSFORM gamutSrgbToCmyk() const { return srgbToCmykGamut.value ? srgbToCmykGamut.value : srgbToCmyk.value; }
    bool valid = false;
};
QHash<QString, std::shared_ptr<Bridge>> g_bridges;

std::shared_ptr<Bridge> bridgeFor(const QString &spaceIn) {
    const QString space = spaceIn.isEmpty() ? QStringLiteral("sRGB") : spaceIn;
    QMutexLocker lock(&g_mutex);
    const QString press = pathLocked();
    const int intent = g_intent;
    const QString key = space + QLatin1Char('|') + press + QLatin1Char('|') + QString::number(intent);
    if (auto it = g_bridges.constFind(key); it != g_bridges.constEnd()) return *it;
    auto b = std::make_shared<Bridge>();
    QByteArray icc;
    try { icc = OmaColor::iccSpace(space).iccProfile(); } catch (...) {}
    b->work.value = icc.isEmpty() ? cmsCreate_sRGBProfile() : cmsOpenProfileFromMem(icc.constData(), cmsUInt32Number(icc.size()));
    if (!b->work.value) b->work.value = cmsCreate_sRGBProfile();
    b->lab.value = cmsCreateLab4Profile(nullptr);
    if (!press.isEmpty()) { QFile f(press); if (f.open(QIODevice::ReadOnly)) { const QByteArray bytes = f.readAll(); b->press.value = cmsOpenProfileFromMem(bytes.constData(), cmsUInt32Number(bytes.size())); } }
    if (b->press.value && cmsGetColorSpace(b->press.value) != cmsSigCmykData) { cmsCloseProfile(b->press.value); b->press.value = nullptr; }
    const cmsUInt32Number flags = cmsFLAGS_BLACKPOINTCOMPENSATION | cmsFLAGS_NOCACHE;
    b->toLab.value = cmsCreateTransform(b->work.value, TYPE_RGB_DBL, b->lab.value, TYPE_Lab_DBL, INTENT_RELATIVE_COLORIMETRIC, flags);
    b->fromLab.value = cmsCreateTransform(b->lab.value, TYPE_Lab_DBL, b->work.value, TYPE_RGB_DBL, INTENT_RELATIVE_COLORIMETRIC, flags);
    if (b->press.value) {
        b->toCmyk.value = cmsCreateTransform(b->work.value, TYPE_RGB_DBL, b->press.value, TYPE_CMYK_DBL, cmsUInt32Number(intent), flags);
        b->fromCmyk.value = cmsCreateTransform(b->press.value, TYPE_CMYK_DBL, b->work.value, TYPE_RGB_DBL, INTENT_RELATIVE_COLORIMETRIC, flags);
        Profile srgb(cmsCreate_sRGBProfile());
        b->srgbToCmyk.value = cmsCreateTransform(srgb.value, TYPE_BGRA_8, b->press.value, TYPE_CMYK_8, cmsUInt32Number(intent), flags);
        if (intent != INTENT_RELATIVE_COLORIMETRIC) {
            b->toCmykGamut.value = cmsCreateTransform(b->work.value, TYPE_RGB_DBL, b->press.value, TYPE_CMYK_DBL, INTENT_RELATIVE_COLORIMETRIC, flags);
            b->srgbToCmykGamut.value = cmsCreateTransform(srgb.value, TYPE_BGRA_8, b->press.value, TYPE_CMYK_8, INTENT_RELATIVE_COLORIMETRIC, flags);
        }
        b->cmykToSrgb.value = cmsCreateTransform(b->press.value, TYPE_CMYK_8, srgb.value, TYPE_BGRA_8, INTENT_RELATIVE_COLORIMETRIC, flags);
    }
    b->valid = b->toLab.value && b->fromLab.value;
    g_bridges.insert(key, b);
    return b;
}

PrintColor::Cmyk formulaCmyk(const QColor &c) {
    const auto ink = DeviceCmyk::fromRgb(c.redF(), c.greenF(), c.blueF());
    return {ink[0], ink[1], ink[2], ink[3]};
}
QColor formulaRgb(const PrintColor::Cmyk &i) {
    const auto rgb = DeviceCmyk::toRgb(i.c, i.m, i.y, i.k);
    return QColor::fromRgbF(rgb[0], rgb[1], rgb[2]);
}
qreal clamp01(qreal v) { return std::clamp<qreal>(std::isfinite(v) ? v : 0, 0, 1); }
}

QString PrintColor::profilePath() { QMutexLocker lock(&g_mutex); return pathLocked(); }
void PrintColor::setProfilePath(const QString &path) {
    QMutexLocker lock(&g_mutex);
    const QString next = path.isEmpty() || !QFileInfo::exists(path) || !isCmykProfile(path, nullptr) ? QString() : path;
    if (next == g_chosen) return;
    g_chosen = next; g_bridges.clear();
}
bool PrintColor::usingProfile() { return !profilePath().isEmpty(); }
int PrintColor::renderingIntent() { QMutexLocker lock(&g_mutex); return g_intent; }
void PrintColor::setRenderingIntent(int intent) {
    QMutexLocker lock(&g_mutex);
    const int next = intent >= INTENT_PERCEPTUAL && intent <= INTENT_ABSOLUTE_COLORIMETRIC ? intent : INTENT_RELATIVE_COLORIMETRIC;
    if (next == g_intent) return;
    g_intent = next; g_bridges.clear();
}
QStringList PrintColor::renderingIntentNames() {
    return {QStringLiteral("Perceptual"), QStringLiteral("Relative colorimetric"), QStringLiteral("Saturation"), QStringLiteral("Absolute colorimetric")};
}
QString PrintColor::profileName() {
    const QString path = profilePath();
    if (path.isEmpty()) return QStringLiteral("Built-in formula");
    QString name;
    return isCmykProfile(path, &name) ? name : QFileInfo(path).completeBaseName();
}
QVariantList PrintColor::availableProfiles() { QMutexLocker lock(&g_mutex); scanLocked(); return g_found; }
QByteArray PrintColor::profileBytes() {
    const QString path = profilePath();
    if (path.isEmpty()) return {};
    QFile f(path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

PrintColor::Cmyk PrintColor::toCmyk(const QColor &color, const QString &space) {
    auto b = bridgeFor(space);
    if (!b->toCmyk.value) return formulaCmyk(color);
    const double in[3] = {clamp01(color.redF()), clamp01(color.greenF()), clamp01(color.blueF())};
    double out[4] = {0, 0, 0, 0};
    cmsDoTransform(b->toCmyk.value, in, out, 1);
    return {clamp01(out[0] / 100.0), clamp01(out[1] / 100.0), clamp01(out[2] / 100.0), clamp01(out[3] / 100.0)};
}
QColor PrintColor::fromCmyk(const Cmyk &ink, const QString &space) {
    auto b = bridgeFor(space);
    const Cmyk i{clamp01(ink.c), clamp01(ink.m), clamp01(ink.y), clamp01(ink.k)};
    if (!b->fromCmyk.value) return formulaRgb(i);
    const double in[4] = {i.c * 100, i.m * 100, i.y * 100, i.k * 100};
    double out[3] = {0, 0, 0};
    cmsDoTransform(b->fromCmyk.value, in, out, 1);
    return QColor::fromRgbF(clamp01(out[0]), clamp01(out[1]), clamp01(out[2]));
}
QColor PrintColor::cmykColor(const QColor &color, const QString &space) {
    const Cmyk i = toCmyk(color, space);
    QColor c = QColor::fromCmykF(i.c, i.m, i.y, i.k);
    c.setAlphaF(color.alphaF());
    return c;
}
PrintColor::Lab PrintColor::toLab(const QColor &color, const QString &space) {
    auto b = bridgeFor(space);
    if (!b->toLab.value) return {};
    const double in[3] = {clamp01(color.redF()), clamp01(color.greenF()), clamp01(color.blueF())};
    double out[3] = {0, 0, 0};
    cmsDoTransform(b->toLab.value, in, out, 1);
    return {out[0], out[1], out[2]};
}
QColor PrintColor::fromLab(const Lab &lab, const QString &space) {
    auto b = bridgeFor(space);
    if (!b->fromLab.value) return QColor(Qt::black);
    const double in[3] = {std::clamp<qreal>(lab.L, 0, 100), std::clamp<qreal>(lab.a, -128, 127), std::clamp<qreal>(lab.b, -128, 127)};
    double out[3] = {0, 0, 0};
    cmsDoTransform(b->fromLab.value, in, out, 1);
    return QColor::fromRgbF(clamp01(out[0]), clamp01(out[1]), clamp01(out[2]));
}
qreal PrintColor::cmykDelta(const QColor &color, const QString &space) {
    if (!usingProfile()) return 0;
    auto bridge = bridgeFor(space);
    if (!bridge->gamutToCmyk() || !bridge->fromCmyk.value) return 0;
    const double in[3] = {clamp01(color.redF()), clamp01(color.greenF()), clamp01(color.blueF())};
    double ink[4] = {0, 0, 0, 0}, back[3] = {0, 0, 0};
    cmsDoTransform(bridge->gamutToCmyk(), in, ink, 1);
    cmsDoTransform(bridge->fromCmyk.value, ink, back, 1);
    const Lab a = toLab(color, space), b = toLab(QColor::fromRgbF(clamp01(back[0]), clamp01(back[1]), clamp01(back[2])), space);
    return std::sqrt((a.L - b.L) * (a.L - b.L) + (a.a - b.a) * (a.a - b.a) + (a.b - b.b) * (a.b - b.b));
}
bool PrintColor::outOfCmyk(const QColor &color, const QString &space) { return cmykDelta(color, space) > 2.5; }

QImage PrintColor::cmykImage(const QImage &srgbIn) {
    if (srgbIn.isNull()) return srgbIn;
    QImage src = srgbIn.convertToFormat(QImage::Format_ARGB32);
    auto b = bridgeFor(QStringLiteral("sRGB"));
    if (!b->srgbToCmyk.value) return src.convertToFormat(QImage::Format_CMYK8888);   // Qt's formula
    QImage out(src.size(), QImage::Format_CMYK8888); out.setDevicePixelRatio(src.devicePixelRatio());
    if (out.isNull()) return out;
    for (int y = 0; y < src.height(); ++y) cmsDoTransform(b->srgbToCmyk.value, src.constScanLine(y), out.scanLine(y), cmsUInt32Number(src.width()));
    return out;
}
QImage PrintColor::proof(const QImage &srgbIn, bool gamutWarn) {
    if (srgbIn.isNull()) return srgbIn;
    QImage src = srgbIn.convertToFormat(QImage::Format_ARGB32);
    auto b = bridgeFor(QStringLiteral("sRGB"));
    if (!b->srgbToCmyk.value || !b->cmykToSrgb.value) return src;   // the formula round-trips exactly: nothing to show
    QImage out(src.size(), QImage::Format_ARGB32); out.setDevicePixelRatio(src.devicePixelRatio());
    QByteArray ink(size_t(src.width()) * 4, Qt::Uninitialized);
    // With a non-relative intent the warning measures a separate relative
    // round trip, so it marks what the press cannot hold, not every colour
    // the intent chose to move.
    const bool separateGamut = gamutWarn && b->srgbToCmykGamut.value;
    QByteArray gamutInk, gamutBack;
    if (separateGamut) { gamutInk.resize(qsizetype(src.width()) * 4); gamutBack.resize(qsizetype(src.width()) * 4); }
    for (int y = 0; y < src.height(); ++y) {
        const uchar *row = src.constScanLine(y); uchar *dst = out.scanLine(y);
        cmsDoTransform(b->srgbToCmyk.value, row, ink.data(), cmsUInt32Number(src.width()));
        cmsDoTransform(b->cmykToSrgb.value, ink.constData(), dst, cmsUInt32Number(src.width()));
        const uchar *check = dst;
        if (separateGamut) {
            cmsDoTransform(b->srgbToCmykGamut.value, row, gamutInk.data(), cmsUInt32Number(src.width()));
            cmsDoTransform(b->cmykToSrgb.value, gamutInk.constData(), gamutBack.data(), cmsUInt32Number(src.width()));
            check = reinterpret_cast<const uchar *>(gamutBack.constData());
        }
        for (int x = 0; x < src.width(); ++x) {
            dst[4 * x + 3] = row[4 * x + 3];
            if (gamutWarn && row[4 * x + 3]) {
                const int d = std::abs(int(check[4 * x]) - row[4 * x]) + std::abs(int(check[4 * x + 1]) - row[4 * x + 1]) + std::abs(int(check[4 * x + 2]) - row[4 * x + 2]);
                if (d > 24) dst[4 * x] = dst[4 * x + 1] = dst[4 * x + 2] = 128;
            }
        }
    }
    return out;
}

QString PrintColor::proofLutKey() {
    QMutexLocker lock(&g_mutex);
    return pathLocked() + QLatin1Char('|') + QString::number(g_intent);
}

QImage PrintColor::proofLut33() {
    constexpr int N = 33;
    const QString key = proofLutKey();
    {
        QMutexLocker lock(&g_mutex);
        static QString cachedKey;
        static QImage cachedLut;
        if (cachedKey == key && !cachedLut.isNull()) return cachedLut;
        lock.unlock();
        QImage grid(N * N, N, QImage::Format_ARGB32);
        for (int g = 0; g < N; ++g) {
            const int gv = int(std::lround(g * 255.0 / (N - 1)));
            auto *row = reinterpret_cast<QRgb *>(grid.scanLine(g));
            for (int b = 0; b < N; ++b) {
                const int bv = int(std::lround(b * 255.0 / (N - 1)));
                for (int r = 0; r < N; ++r) {
                    const int rv = int(std::lround(r * 255.0 / (N - 1)));
                    row[b * N + r] = qRgba(rv, gv, bv, 255);
                }
            }
        }
        QImage lut(N * N, N, QImage::Format_RGBA8888);
        auto bridge = bridgeFor(QStringLiteral("sRGB"));
        if (!bridge->srgbToCmyk.value || !bridge->cmykToSrgb.value) {
            for (int y = 0; y < N; ++y) {
                const auto *src = reinterpret_cast<const QRgb *>(grid.constScanLine(y));
                uchar *dst = lut.scanLine(y);
                for (int x = 0; x < N * N; ++x) {
                    dst[4 * x + 0] = uchar(qRed(src[x]));
                    dst[4 * x + 1] = uchar(qGreen(src[x]));
                    dst[4 * x + 2] = uchar(qBlue(src[x]));
                    dst[4 * x + 3] = 0;
                }
            }
        } else {
            const int w = N * N;
            QByteArray ink(size_t(w) * 4, Qt::Uninitialized);
            QByteArray back(size_t(w) * 4, Qt::Uninitialized);
            const bool separateGamut = bridge->srgbToCmykGamut.value != nullptr;
            QByteArray gamutInk, gamutBack;
            if (separateGamut) { gamutInk.resize(qsizetype(w) * 4); gamutBack.resize(qsizetype(w) * 4); }
            for (int y = 0; y < N; ++y) {
                const uchar *row = grid.constScanLine(y);
                cmsDoTransform(bridge->srgbToCmyk.value, row, ink.data(), cmsUInt32Number(w));
                cmsDoTransform(bridge->cmykToSrgb.value, ink.constData(), back.data(), cmsUInt32Number(w));
                const uchar *check = reinterpret_cast<const uchar *>(back.constData());
                if (separateGamut) {
                    cmsDoTransform(bridge->srgbToCmykGamut.value, row, gamutInk.data(), cmsUInt32Number(w));
                    cmsDoTransform(bridge->cmykToSrgb.value, gamutInk.constData(), gamutBack.data(), cmsUInt32Number(w));
                    check = reinterpret_cast<const uchar *>(gamutBack.constData());
                }
                const auto *proofPx = reinterpret_cast<const QRgb *>(back.constData());
                uchar *dst = lut.scanLine(y);
                for (int x = 0; x < w; ++x) {
                    const int d = std::abs(int(check[4 * x]) - row[4 * x])
                        + std::abs(int(check[4 * x + 1]) - row[4 * x + 1])
                        + std::abs(int(check[4 * x + 2]) - row[4 * x + 2]);
                    dst[4 * x + 0] = uchar(qRed(proofPx[x]));
                    dst[4 * x + 1] = uchar(qGreen(proofPx[x]));
                    dst[4 * x + 2] = uchar(qBlue(proofPx[x]));
                    dst[4 * x + 3] = d > 24 ? 255 : 0;
                }
            }
        }
        lock.relock();
        cachedKey = key;
        cachedLut = lut;
        return cachedLut;
    }
}
