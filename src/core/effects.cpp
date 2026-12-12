#include "color/colorpipeline.h"
#include "effects.h"
#include "puppet.h"
#include "geometry.h"
#include <QPainter>
#include <QPainterPathStroker>
#include <QSemaphore>
#include <QThread>
#include <QThreadPool>
#include <QtMath>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace {
QThreadPool &effectPool() {
    static auto pool = [] {
        auto p = std::make_unique<QThreadPool>();
        p->setMaxThreadCount(std::clamp(QThread::idealThreadCount() - 1, 1, 31));
        return p;
    }();
    return *pool;
}

void runEffectBands(int totalUnits, qint64 pixelWork, const std::function<void(int, int)> &work) {
    if (totalUnits <= 0) return;
    const int maxWorkers = std::clamp(QThread::idealThreadCount(), 1, 32);
    const int byWork = int(std::max<qint64>(1, pixelWork / (32 * 1024)));
    const int workers = QThread::idealThreadCount() < 2 || pixelWork < 64 * 1024
        ? 1 : std::min({maxWorkers, byWork, totalUnits});
    if (workers < 2) { work(0, totalUnits); return; }
    QSemaphore complete;
    std::exception_ptr failure;
    std::mutex failureMutex;
    const auto run = [&](int band) {
        const int begin = totalUnits * band / workers;
        const int end = totalUnits * (band + 1) / workers;
        try { if (begin < end) work(begin, end); }
        catch (...) { std::lock_guard lock(failureMutex); if (!failure) failure = std::current_exception(); }
    };
    for (int i = 1; i < workers; ++i) effectPool().start([&, i] { run(i); complete.release(); });
    run(0);
    complete.acquire(workers - 1);
    if (failure) std::rethrow_exception(failure);
}

inline float hueToRgb(float p, float q, float t) {
    if (t < 0.f) t += 1.f;
    else if (t > 1.f) t -= 1.f;
    if (t < 1.f / 6.f) return p + (q - p) * 6.f * t;
    if (t < 0.5f) return q;
    if (t < 2.f / 3.f) return p + (q - p) * (2.f / 3.f - t) * 6.f;
    return p;
}

inline void adjustRgbHsl(float &r, float &g, float &b, double hueShiftNorm, double satFactor, double lightOffset) {
    const float mx = std::max({r, g, b});
    const float mn = std::min({r, g, b});
    const float delta = mx - mn;
    float l = 0.5f * (mx + mn);
    float h = 0.f, s = 0.f;
    if (delta > 0.f) {
        s = l <= 0.5f ? delta / (mx + mn) : delta / (2.f - mx - mn);
        if (mx == r) h = (g - b) / delta + (g < b ? 6.f : 0.f);
        else if (mx == g) h = (b - r) / delta + 2.f;
        else h = (r - g) / delta + 4.f;
        h /= 6.f;
    }
    double hd = std::fmod(double(h) + hueShiftNorm + 1.0, 1.0);
    if (hd < 0.0) hd += 1.0;
    h = float(hd);
    s = std::clamp(float(s * satFactor), 0.f, 1.f);
    l = std::clamp(float(l + lightOffset), 0.f, 1.f);
    if (s <= 0.f) {
        r = g = b = l;
    } else {
        const float q = l < 0.5f ? l * (1.f + s) : l + s - l * s;
        const float p = 2.f * l - q;
        r = hueToRgb(p, q, h + 1.f / 3.f);
        g = hueToRgb(p, q, h);
        b = hueToRgb(p, q, h - 1.f / 3.f);
    }
}
const QStringList kTypes = {
    QStringLiteral("blur"), QStringLiteral("drop-shadow"), QStringLiteral("inner-shadow"),
    QStringLiteral("outer-glow"), QStringLiteral("inner-glow"), QStringLiteral("feather"),
    QStringLiteral("offset"), QStringLiteral("round-corners"), QStringLiteral("zigzag"), QStringLiteral("roughen"),
    QStringLiteral("pucker-bloat"), QStringLiteral("twist"), QStringLiteral("tweak"), QStringLiteral("free-distort"),
    QStringLiteral("scribble"), QStringLiteral("convert-to-shape"), QStringLiteral("envelope"),
    QStringLiteral("warp-arc"), QStringLiteral("warp-arch"), QStringLiteral("warp-bulge"), QStringLiteral("warp-flag"), QStringLiteral("warp-wave"), QStringLiteral("warp-rise"), QStringLiteral("warp-inflate"), QStringLiteral("warp-squeeze"), QStringLiteral("warp-twist"), QStringLiteral("warp-fisheye"), QStringLiteral("transform"),
    QStringLiteral("recolor"),
    QStringLiteral("grain"), QStringLiteral("halftone"), QStringLiteral("mezzotint"), QStringLiteral("glass")
};

QString fmt(qreal v) { QString s = QString::number(v, 'f', 3); while (s.endsWith(QLatin1Char('0'))) s.chop(1); if (s.endsWith(QLatin1Char('.'))) s.chop(1); return s.isEmpty() ? QStringLiteral("0") : s; }

// Box-blur widths that approximate a Gaussian of `sigma` in three passes.
QList<int> boxesForGauss(qreal sigma, int n) {
    const qreal wIdeal = std::sqrt(12 * sigma * sigma / n + 1);
    int wl = int(std::floor(wIdeal)); if (wl % 2 == 0) --wl;
    const int wu = wl + 2;
    const qreal mIdeal = (12 * sigma * sigma - n * wl * wl - 4 * n * wl - 3 * n) / (-4.0 * wl - 4);
    const int m = int(std::lround(mIdeal));
    QList<int> out; for (int i = 0; i < n; ++i) out << (i < m ? wl : wu);
    return out;
}

// One separable box pass over premultiplied ARGB32, radius r (window 2r+1).
void boxBlurH(const QImage &src, QImage &dst, int r) {
    const int w = src.width(), h = src.height();
    const qreal iarr = 1.0 / (r + r + 1);
    const uchar *srcBase = src.constBits();
    uchar *dstBase = dst.bits();
    const qsizetype srcStride = src.bytesPerLine(), dstStride = dst.bytesPerLine();
    runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const QRgb *in = reinterpret_cast<const QRgb *>(srcBase + y * srcStride);
            QRgb *out = reinterpret_cast<QRgb *>(dstBase + y * dstStride);
            int a = 0, rr = 0, g = 0, b = 0;
            auto add = [&](int x, int sign) { const QRgb p = in[std::clamp(x, 0, w - 1)]; a += sign * qAlpha(p); rr += sign * qRed(p); g += sign * qGreen(p); b += sign * qBlue(p); };
            for (int x = -r; x <= r; ++x) add(x, 1);
            for (int x = 0; x < w; ++x) {
                out[x] = qRgba(int(rr * iarr + 0.5), int(g * iarr + 0.5), int(b * iarr + 0.5), int(a * iarr + 0.5));
                add(x - r, -1); add(x + r + 1, 1);
            }
        }
    });
}
void boxBlurV(const QImage &src, QImage &dst, int r) {
    const int w = src.width(), h = src.height();
    const qreal iarr = 1.0 / (r + r + 1);
    const uchar *srcBase = src.constBits();
    uchar *dstBase = dst.bits();
    const qsizetype srcStride = src.bytesPerLine(), dstStride = dst.bytesPerLine();
    runEffectBands(w, qint64(w) * h, [&](int x0, int x1) {
        const int span = x1 - x0;
        std::vector<int> a(span), rr(span), g(span), b(span);
        auto row = [&](int y) { return reinterpret_cast<const QRgb *>(srcBase + std::clamp(y, 0, h - 1) * srcStride) + x0; };
        auto add = [&](int y, int sign) { const QRgb *p = row(y); for (int x = 0; x < span; ++x) { a[x] += sign * qAlpha(p[x]); rr[x] += sign * qRed(p[x]); g[x] += sign * qGreen(p[x]); b[x] += sign * qBlue(p[x]); } };
        for (int y = -r; y <= r; ++y) add(y, 1);
        for (int y = 0; y < h; ++y) {
            QRgb *out = reinterpret_cast<QRgb *>(dstBase + y * dstStride) + x0;
            for (int x = 0; x < span; ++x) out[x] = qRgba(int(rr[x] * iarr + 0.5), int(g[x] * iarr + 0.5), int(b[x] * iarr + 0.5), int(a[x] * iarr + 0.5));
            add(y - r, -1); add(y + r + 1, 1);
        }
    });
}

// Floating point equivalent, with the same three-box kernel and edge rule.
void boxBlurFloat(const QImage &src, QImage &dst, int radius, bool vertical) {
    const int w = src.width(), h = src.height();
    const double divisor = 1. / (2 * radius + 1);
    const uchar *srcBase = src.constBits();
    uchar *dstBase = dst.bits();
    const qsizetype srcStride = src.bytesPerLine(), dstStride = dst.bytesPerLine();
    if (!vertical) {
        runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const float *in = reinterpret_cast<const float *>(srcBase + y * srcStride);
                float *out = reinterpret_cast<float *>(dstBase + y * dstStride);
                double sum[4] = {};
                auto add = [&](int x, int sign) {
                    const float *p = in + 4 * std::clamp(x, 0, w - 1);
                    for (int k = 0; k < 4; ++k) sum[k] += sign * p[k];
                };
                for (int x = -radius; x <= radius; ++x) add(x, 1);
                for (int x = 0; x < w; ++x) {
                    float *p = out + 4 * x;
                    for (int k = 0; k < 4; ++k) p[k] = float(sum[k] * divisor);
                    add(x - radius, -1); add(x + radius + 1, 1);
                }
            }
        });
        return;
    }
    runEffectBands(w, qint64(w) * h, [&](int x0, int x1) {
        // Tile columns into cache-friendly strips so scanline reads/writes stay sequential.
        constexpr int kStrip = 64;
        double sum[kStrip * 4];
        for (int sx = x0; sx < x1; sx += kStrip) {
            const int n = std::min(kStrip, x1 - sx);
            std::fill_n(sum, n * 4, 0.0);
            auto addRow = [&](int y, int sign) {
                const float *in = reinterpret_cast<const float *>(srcBase + std::clamp(y, 0, h - 1) * srcStride) + 4 * sx;
                for (int i = 0; i < n * 4; ++i) sum[i] += sign * in[i];
            };
            for (int y = -radius; y <= radius; ++y) addRow(y, 1);
            for (int y = 0; y < h; ++y) {
                float *out = reinterpret_cast<float *>(dstBase + y * dstStride) + 4 * sx;
                for (int i = 0; i < n * 4; ++i) out[i] = float(sum[i] * divisor);
                addRow(y - radius, -1); addRow(y + radius + 1, 1);
            }
        }
    });
}

// The layer's alpha as a solid colour: the shape's silhouette in `color`.
QImage tinted(const QImage &layer, const QColor &color, bool inverse) {
    QImage out(layer.size(), layer.format());
    out.setDevicePixelRatio(layer.devicePixelRatio());
    const int w = layer.width(), h = layer.height();
    const uchar *srcBase = layer.constBits();
    uchar *dstBase = out.bits();
    const qsizetype srcStride = layer.bytesPerLine(), dstStride = out.bytesPerLine();
    if (layer.format() == OmaColor::PaintFormat) {
        const float cr = color.redF(), cg = color.greenF(), cb = color.blueF(), ca = color.alphaF();
        runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const float *in = reinterpret_cast<const float *>(srcBase + y * srcStride);
                float *o = reinterpret_cast<float *>(dstBase + y * dstStride);
                for (int x = 0; x < w; ++x) {
                    float a = std::clamp(in[4*x+3], 0.f, 1.f); if (inverse) a = 1.f - a;
                    a *= ca; o[4*x] = cr * a; o[4*x+1] = cg * a; o[4*x+2] = cb * a; o[4*x+3] = a;
                }
            }
        });
        return out;
    }
    const qreal ca = color.alphaF();
    const int cr = color.red(), cg = color.green(), cb = color.blue();
    runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const QRgb *in = reinterpret_cast<const QRgb *>(srcBase + y * srcStride);
            QRgb *o = reinterpret_cast<QRgb *>(dstBase + y * dstStride);
            for (int x = 0; x < w; ++x) {
                int a = qAlpha(in[x]);
                if (inverse) a = 255 - a;
                const int aa = int(a * ca + 0.5);
                o[x] = qRgba(cr * aa / 255, cg * aa / 255, cb * aa / 255, aa);
            }
        }
    });
    return out;
}

QImage translated(const QImage &img, qreal dx, qreal dy) {
    if (dx == 0 && dy == 0) return img;
    QImage out(img.size(), img.format());
    out.setDevicePixelRatio(img.devicePixelRatio());
    const int w = img.width(), h = img.height();
    const qreal rx = std::round(dx), ry = std::round(dy);
    if (std::abs(dx - rx) < 1e-4 && std::abs(dy - ry) < 1e-4
        && (img.format() == OmaColor::PaintFormat || img.format() == QImage::Format_ARGB32_Premultiplied)) {
        const int ix = int(rx), iy = int(ry);
        const int bpp = img.depth() / 8;
        const uchar *srcBase = img.constBits();
        uchar *dstBase = out.bits();
        const qsizetype srcStride = img.bytesPerLine(), dstStride = out.bytesPerLine();
        const int copyX0 = std::max(0, ix), copyX1 = std::min(w, w + ix);
        const int copyPixels = std::max(0, copyX1 - copyX0);
        runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                uchar *dstRow = dstBase + y * dstStride;
                const int sy = y - iy;
                if (sy < 0 || sy >= h || copyPixels <= 0) {
                    std::memset(dstRow, 0, size_t(w) * bpp);
                    continue;
                }
                if (copyX0 > 0) std::memset(dstRow, 0, size_t(copyX0) * bpp);
                std::memcpy(dstRow + size_t(copyX0) * bpp,
                            srcBase + sy * srcStride + size_t(copyX0 - ix) * bpp,
                            size_t(copyPixels) * bpp);
                if (copyX1 < w) std::memset(dstRow + size_t(copyX1) * bpp, 0, size_t(w - copyX1) * bpp);
            }
        });
        return out;
    }
    out.fill(Qt::transparent);
    QPainter p(&out);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    p.drawImage(QPointF(dx / img.devicePixelRatio(), dy / img.devicePixelRatio()), img);
    return out;
}

void composite(QImage &under, const QImage &over, QPainter::CompositionMode mode = QPainter::CompositionMode_SourceOver) {
    if (under.format() == OmaColor::PaintFormat && over.format() == OmaColor::PaintFormat && under.size() == over.size()
        && (mode == QPainter::CompositionMode_SourceOver || mode == QPainter::CompositionMode_DestinationIn)) {
        const int w = under.width(), h = under.height();
        uchar *uBase = under.bits();
        const uchar *oBase = over.constBits();
        const qsizetype uStride = under.bytesPerLine(), oStride = over.bytesPerLine();
        if (mode == QPainter::CompositionMode_SourceOver) {
            runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
                for (int y = y0; y < y1; ++y) {
                    float *u = reinterpret_cast<float *>(uBase + y * uStride);
                    const float *o = reinterpret_cast<const float *>(oBase + y * oStride);
                    for (int x = 0; x < w; ++x, u += 4, o += 4) {
                        const float inv = 1.f - std::clamp(o[3], 0.f, 1.f);
                        u[0] = o[0] + u[0] * inv;
                        u[1] = o[1] + u[1] * inv;
                        u[2] = o[2] + u[2] * inv;
                        u[3] = o[3] + u[3] * inv;
                    }
                }
            });
        } else {
            runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
                for (int y = y0; y < y1; ++y) {
                    float *u = reinterpret_cast<float *>(uBase + y * uStride);
                    const float *o = reinterpret_cast<const float *>(oBase + y * oStride);
                    for (int x = 0; x < w; ++x, u += 4, o += 4) {
                        const float a = std::clamp(o[3], 0.f, 1.f);
                        u[0] *= a; u[1] *= a; u[2] *= a; u[3] *= a;
                    }
                }
            });
        }
        return;
    }
    QPainter p(&under);
    p.setCompositionMode(mode);
    p.drawImage(0, 0, over);
}

// Outer: the tinted silhouette, blurred and offset, UNDER the layer.
void outer(QImage &layer, const QColor &color, qreal blurPx, qreal dx, qreal dy, const Effects::BlurFn &blur) {
    QImage sh = tinted(layer, color, false);
    blur(sh, blurPx);
    sh = translated(sh, dx, dy);
    composite(sh, layer);
    layer = sh;
}
// Inner: the tinted INVERSE silhouette, blurred and offset, kept only where
// the shape is, OVER the layer.
void inner(QImage &layer, const QColor &color, qreal blurPx, qreal dx, qreal dy, const Effects::BlurFn &blur) {
    QImage sh = tinted(layer, color, true);
    blur(sh, blurPx);
    sh = translated(sh, dx, dy);
    composite(sh, layer, QPainter::CompositionMode_DestinationIn);
    composite(layer, sh);
}

void feather(QImage &layer, qreal radiusPx, const Effects::BlurFn &blur) {
    QImage mask = tinted(layer, Qt::white, false);
    blur(mask, radiusPx);
    const int w = mask.width(), h = mask.height();
    // Square the coverage so the edge itself reaches zero rather than half.
    if (layer.format() == OmaColor::PaintFormat && mask.format() == OmaColor::PaintFormat && layer.size() == mask.size()) {
        uchar *dstBase = layer.bits();
        const uchar *maskBase = mask.constBits();
        const qsizetype dstStride = layer.bytesPerLine(), maskStride = mask.bytesPerLine();
        runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                float *dst = reinterpret_cast<float *>(dstBase + y * dstStride);
                const float *m = reinterpret_cast<const float *>(maskBase + y * maskStride);
                for (int x = 0; x < w; ++x, dst += 4, m += 4) {
                    const float a = std::clamp(m[3], 0.f, 1.f);
                    const float s = a * a;
                    dst[0] *= s; dst[1] *= s; dst[2] *= s; dst[3] *= s;
                }
            }
        });
        return;
    }
    uchar *maskBase = mask.bits();
    const qsizetype maskStride = mask.bytesPerLine();
    runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            if (mask.format() == OmaColor::PaintFormat) {
                float *m = reinterpret_cast<float *>(maskBase + y * maskStride);
                for (int x = 0; x < w; ++x) { const float a = m[4*x+3] * m[4*x+3]; for (int k = 0; k < 4; ++k) m[4*x+k] = a; }
                continue;
            }
            QRgb *m = reinterpret_cast<QRgb *>(maskBase + y * maskStride);
            for (int x = 0; x < w; ++x) { const int a = qAlpha(m[x]); const int s = a * a / 255; m[x] = qRgba(s, s, s, s); }
        }
    });
    composite(layer, mask, QPainter::CompositionMode_DestinationIn);
}

void recolor(QImage &layer, qreal hueShift, qreal saturation, qreal lightness) {
    const int w = layer.width(), h = layer.height();
    const double hueNorm = hueShift / 360.0;
    const double satFactor = saturation / 100.0;
    const double lightOffset = lightness / 100.0;
    uchar *base = layer.bits();
    const qsizetype stride = layer.bytesPerLine();
    if (layer.format() == OmaColor::PaintFormat) {
        runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                float *p = reinterpret_cast<float *>(base + y * stride);
                for (int x = 0; x < w; ++x, p += 4) {
                    const float a = p[3];
                    if (a <= 0.f) continue;
                    const float invA = 1.f / a;
                    float r = std::clamp(p[0] * invA, 0.f, 1.f);
                    float g = std::clamp(p[1] * invA, 0.f, 1.f);
                    float b = std::clamp(p[2] * invA, 0.f, 1.f);
                    adjustRgbHsl(r, g, b, hueNorm, satFactor, lightOffset);
                    p[0] = r * a; p[1] = g * a; p[2] = b * a;
                }
            }
        });
        return;
    }
    runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            QRgb *px = reinterpret_cast<QRgb *>(base + y * stride);
            for (int x = 0; x < w; ++x) {
                const int a = qAlpha(px[x]);
                if (a == 0) continue;
                const QRgb u = qUnpremultiply(px[x]);
                float r = qRed(u) * (1.f / 255.f), g = qGreen(u) * (1.f / 255.f), b = qBlue(u) * (1.f / 255.f);
                adjustRgbHsl(r, g, b, hueNorm, satFactor, lightOffset);
                px[x] = qPremultiply(qRgba(int(r * 255.f + 0.5f), int(g * 255.f + 0.5f), int(b * 255.f + 0.5f), a));
            }
        }
    });
}

// A random value in [0, 1) for a pixel. Every step is a whole number below
// 2^24, so 32-bit floats hold it exactly and the canvas shaders, which run the
// same steps, give the same value on any GPU.
inline float hashMod(float v) {
    float r = v - 4001.f * std::floor(v * (1.f / 4001.f));
    if (r <= -0.5f) r += 4001.f; else if (r >= 4000.5f) r -= 4001.f;
    return r;
}
inline float hashSeed(qreal seed) { return float(std::fmod(std::floor(std::abs(seed)), 4001.0)); }
inline float hash21(float x, float y, float seed) {
    const float a = hashMod(x * 3.f + y * 5.f + seed);
    const float b = hashMod(a * a + x * 7.f + y);
    const float c = hashMod(b * b + y * 13.f + a);
    return hashMod(c * c + x + b * 3.f) * (1.f / 4001.f);
}

// The noise repeats every 4096 pixels each way, which keeps the hash's
// arguments small however far the layer is from the artwork's origin.
void grainEffect(QImage &layer, qreal intensity, qreal contrast, qreal seed, const QPoint &origin) {
    const int w = layer.width(), h = layer.height();
    const int ox = origin.x(), oy = origin.y();
    const float amp = float(std::clamp(intensity, 0.0, 100.0) / 100.0) * 0.45f;
    const float cFactor = 0.5f + float(std::clamp(contrast, 0.0, 100.0) / 100.0);
    const float sd = hashSeed(seed);
    uchar *base = layer.bits();
    const qsizetype stride = layer.bytesPerLine();
    if (layer.format() == OmaColor::PaintFormat) {
        runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                float *p = reinterpret_cast<float *>(base + y * stride);
                for (int x = 0; x < w; ++x, p += 4) {
                    const float a = p[3];
                    if (a <= 0.f) continue;
                    const float invA = 1.f / a;
                    const float n = (hash21(float((x + ox) & 4095), float((y + oy) & 4095), sd) * 2.f - 1.f) * amp;
                    for (int k = 0; k < 3; ++k) {
                        float v = std::clamp(p[k] * invA, 0.f, 1.f);
                        v = std::clamp((v - 0.5f) * cFactor + 0.5f + n, 0.f, 1.f);
                        p[k] = v * a;
                    }
                }
            }
        });
        return;
    }
    runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            QRgb *px = reinterpret_cast<QRgb *>(base + y * stride);
            for (int x = 0; x < w; ++x) {
                const int a = qAlpha(px[x]);
                if (a == 0) continue;
                const QRgb u = qUnpremultiply(px[x]);
                const float n = (hash21(float((x + ox) & 4095), float((y + oy) & 4095), sd) * 2.f - 1.f) * amp;
                auto adj = [&](int ch) {
                    float v = ch * (1.f / 255.f);
                    v = std::clamp((v - 0.5f) * cFactor + 0.5f + n, 0.f, 1.f);
                    return int(v * 255.f + 0.5f);
                };
                px[x] = qPremultiply(qRgba(adj(qRed(u)), adj(qGreen(u)), adj(qBlue(u)), a));
            }
        }
    });
}

void halftoneEffect(QImage &layer, qreal dotSizePx, qreal angleDeg, const QPoint &origin) {
    const int w = layer.width(), h = layer.height();
    const int ox = origin.x(), oy = origin.y();
    const float cell = std::max(3.f, float(dotSizePx));
    const float rad = float(angleDeg * M_PI / 180.0);
    const float cs = std::cos(rad), sn = std::sin(rad);
    const QImage src = layer.copy();
    const uchar *srcBase = src.constBits();
    uchar *dstBase = layer.bits();
    const qsizetype srcStride = src.bytesPerLine(), dstStride = layer.bytesPerLine();
    if (layer.format() == OmaColor::PaintFormat) {
        runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                float *dst = reinterpret_cast<float *>(dstBase + y * dstStride);
                const float *orig = reinterpret_cast<const float *>(srcBase + y * srcStride);
                for (int x = 0; x < w; ++x, dst += 4, orig += 4) {
                    const float a = orig[3];
                    if (a <= 0.f) continue;
                    const float px = float(x + ox), py = float(y + oy);
                    const float rx = px * cs + py * sn;
                    const float ry = -px * sn + py * cs;
                    const float cx = (std::floor(rx / cell) + 0.5f) * cell;
                    const float cy = (std::floor(ry / cell) + 0.5f) * cell;
                    const int sx = std::clamp(int(std::lround(cx * cs - cy * sn)) - ox, 0, w - 1);
                    const int sy = std::clamp(int(std::lround(cx * sn + cy * cs)) - oy, 0, h - 1);
                    const float *sp = reinterpret_cast<const float *>(srcBase + sy * srcStride) + 4 * sx;
                    const float sa = sp[3] > 1e-4f ? sp[3] : a;
                    const float *use = sp[3] > 1e-4f ? sp : orig;
                    const float r = std::clamp(use[0] / sa, 0.f, 1.f);
                    const float g = std::clamp(use[1] / sa, 0.f, 1.f);
                    const float b = std::clamp(use[2] / sa, 0.f, 1.f);
                    const float lum = 0.299f * r + 0.587f * g + 0.114f * b;
                    const float dotR = std::sqrt(std::max(0.f, 1.f - lum)) * 0.65f * cell;
                    const float dist = std::hypot(rx - cx, ry - cy);
                    const float t = std::clamp(dotR - dist + 0.5f, 0.f, 1.f);
                    const float or_ = 1.f - t * (1.f - r * 0.85f);
                    const float og_ = 1.f - t * (1.f - g * 0.85f);
                    const float ob_ = 1.f - t * (1.f - b * 0.85f);
                    dst[0] = or_ * a; dst[1] = og_ * a; dst[2] = ob_ * a; dst[3] = a;
                }
            }
        });
        return;
    }
    runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            QRgb *dst = reinterpret_cast<QRgb *>(dstBase + y * dstStride);
            const QRgb *orig = reinterpret_cast<const QRgb *>(srcBase + y * srcStride);
            for (int x = 0; x < w; ++x) {
                const int a = qAlpha(orig[x]);
                if (a == 0) continue;
                const float px = float(x + ox), py = float(y + oy);
                const float rx = px * cs + py * sn;
                const float ry = -px * sn + py * cs;
                const float cx = (std::floor(rx / cell) + 0.5f) * cell;
                const float cy = (std::floor(ry / cell) + 0.5f) * cell;
                const int sx = std::clamp(int(std::lround(cx * cs - cy * sn)) - ox, 0, w - 1);
                const int sy = std::clamp(int(std::lround(cx * sn + cy * cs)) - oy, 0, h - 1);
                const QRgb sp = reinterpret_cast<const QRgb *>(srcBase + sy * srcStride)[sx];
                const QRgb u = qUnpremultiply(qAlpha(sp) > 0 ? sp : orig[x]);
                const float r = qRed(u) * (1.f / 255.f), g = qGreen(u) * (1.f / 255.f), b = qBlue(u) * (1.f / 255.f);
                const float lum = 0.299f * r + 0.587f * g + 0.114f * b;
                const float dotR = std::sqrt(std::max(0.f, 1.f - lum)) * 0.65f * cell;
                const float dist = std::hypot(rx - cx, ry - cy);
                const float t = std::clamp(dotR - dist + 0.5f, 0.f, 1.f);
                const int or_ = int((1.f - t * (1.f - r * 0.85f)) * 255.f + 0.5f);
                const int og_ = int((1.f - t * (1.f - g * 0.85f)) * 255.f + 0.5f);
                const int ob_ = int((1.f - t * (1.f - b * 0.85f)) * 255.f + 0.5f);
                dst[x] = qPremultiply(qRgba(or_, og_, ob_, a));
            }
        }
    });
}

void mezzotintEffect(QImage &layer, qreal grainPx, qreal strength, const QPoint &origin) {
    const int w = layer.width(), h = layer.height();
    const int ox = origin.x(), oy = origin.y();
    // Cells repeat every 4096 each way, as the grain does.
    const auto wrapped = [](float cell) { return cell - 4096.f * std::floor(cell * (1.f / 4096.f)); };
    // One cell is 2g x g, g never under a pixel: the same sum as the shader,
    // from the middle of each pixel so a cell edge never sits on a rounding.
    const float gy = std::max(1.f, float(grainPx));
    const float gx = gy * 2.f;
    const float mix = float(std::clamp(strength, 0.0, 100.0) / 100.0);
    uchar *base = layer.bits();
    const qsizetype stride = layer.bytesPerLine();
    if (layer.format() == OmaColor::PaintFormat) {
        runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                float *p = reinterpret_cast<float *>(base + y * stride);
                const float qy = wrapped(std::floor((float(y + oy) + 0.5f) / gy));
                for (int x = 0; x < w; ++x, p += 4) {
                    const float a = p[3];
                    if (a <= 0.f) continue;
                    const float invA = 1.f / a;
                    const float thresh = hash21(wrapped(std::floor((float(x + ox) + 0.5f) / gx)), qy, 17.f);
                    for (int k = 0; k < 3; ++k) {
                        const float v = std::clamp(p[k] * invA, 0.f, 1.f);
                        const float m = v > thresh ? 1.f : 0.f;
                        p[k] = (v * (1.f - mix) + m * mix) * a;
                    }
                }
            }
        });
        return;
    }
    runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            QRgb *px = reinterpret_cast<QRgb *>(base + y * stride);
            const float qy = wrapped(std::floor((float(y + oy) + 0.5f) / gy));
            for (int x = 0; x < w; ++x) {
                const int a = qAlpha(px[x]);
                if (a == 0) continue;
                const QRgb u = qUnpremultiply(px[x]);
                const float thresh = hash21(wrapped(std::floor((float(x + ox) + 0.5f) / gx)), qy, 17.f);
                auto adj = [&](int ch) {
                    const float v = ch * (1.f / 255.f);
                    const float m = v > thresh ? 1.f : 0.f;
                    return int((v * (1.f - mix) + m * mix) * 255.f + 0.5f);
                };
                px[x] = qPremultiply(qRgba(adj(qRed(u)), adj(qGreen(u)), adj(qBlue(u)), a));
            }
        }
    });
}

void glassEffect(QImage &layer, qreal distPx, qreal smoothPx, const QPoint &origin) {
    const int w = layer.width(), h = layer.height();
    if (w < 2 || h < 2) return;
    const int ox = origin.x(), oy = origin.y();
    const float amp = float(std::max<qreal>(0.0, distPx));
    const float freq = float(2.0 * M_PI / std::max<qreal>(4.0, smoothPx * 3.0));
    const QImage src = layer.copy();
    const uchar *srcBase = src.constBits();
    uchar *dstBase = layer.bits();
    const qsizetype srcStride = src.bytesPerLine(), dstStride = layer.bytesPerLine();
    if (layer.format() == OmaColor::PaintFormat) {
        runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                float *dst = reinterpret_cast<float *>(dstBase + y * dstStride);
                for (int x = 0; x < w; ++x, dst += 4) {
                    const float sx = std::clamp(float(x) + std::sin((y + oy) * freq) * std::cos((x + ox) * freq * 0.7f) * amp, 0.f, float(w - 1));
                    const float sy = std::clamp(float(y) + std::cos((x + ox) * freq) * std::sin((y + oy) * freq * 0.7f) * amp, 0.f, float(h - 1));
                    const int x0 = int(sx), y0i = int(sy);
                    const int x1 = std::min(x0 + 1, w - 1), y1i = std::min(y0i + 1, h - 1);
                    const float fx = sx - x0, fy = sy - y0i;
                    const float *r0 = reinterpret_cast<const float *>(srcBase + y0i * srcStride);
                    const float *r1 = reinterpret_cast<const float *>(srcBase + y1i * srcStride);
                    for (int k = 0; k < 4; ++k) {
                        const float top = r0[4 * x0 + k] * (1.f - fx) + r0[4 * x1 + k] * fx;
                        const float bot = r1[4 * x0 + k] * (1.f - fx) + r1[4 * x1 + k] * fx;
                        dst[k] = top * (1.f - fy) + bot * fy;
                    }
                }
            }
        });
        return;
    }
    runEffectBands(h, qint64(w) * h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            QRgb *dst = reinterpret_cast<QRgb *>(dstBase + y * dstStride);
            for (int x = 0; x < w; ++x) {
                const float sx = std::clamp(float(x) + std::sin((y + oy) * freq) * std::cos((x + ox) * freq * 0.7f) * amp, 0.f, float(w - 1));
                const float sy = std::clamp(float(y) + std::cos((x + ox) * freq) * std::sin((y + oy) * freq * 0.7f) * amp, 0.f, float(h - 1));
                const int x0 = int(sx), y0i = int(sy);
                const int x1 = std::min(x0 + 1, w - 1), y1i = std::min(y0i + 1, h - 1);
                const float fx = sx - x0, fy = sy - y0i;
                const QRgb *r0 = reinterpret_cast<const QRgb *>(srcBase + y0i * srcStride);
                const QRgb *r1 = reinterpret_cast<const QRgb *>(srcBase + y1i * srcStride);
                const QRgb c00 = r0[x0], c10 = r0[x1], c01 = r1[x0], c11 = r1[x1];
                auto lerp = [&](int a00, int a10, int a01, int a11) {
                    const float top = a00 * (1.f - fx) + a10 * fx;
                    const float bot = a01 * (1.f - fx) + a11 * fx;
                    return std::clamp(int(top * (1.f - fy) + bot * fy + 0.5f), 0, 255);
                };
                dst[x] = qRgba(lerp(qRed(c00), qRed(c10), qRed(c01), qRed(c11)),
                               lerp(qGreen(c00), qGreen(c10), qGreen(c01), qGreen(c11)),
                               lerp(qBlue(c00), qBlue(c10), qBlue(c01), qBlue(c11)),
                               lerp(qAlpha(c00), qAlpha(c10), qAlpha(c01), qAlpha(c11)));
            }
        }
    });
}

// Round the line-line corners of a polygonal subpath; curves are left alone.
QPainterPath roundCorners(const QPainterPath &path, qreal r) {
    if (r <= 0) return path;
    QPainterPath out;
    out.setFillRule(path.fillRule());
    QList<QPointF> pts; bool polyOnly = true;
    auto flush = [&]() {
        if (pts.isEmpty()) return;
        if (!polyOnly || pts.size() < 3) { out.moveTo(pts.first()); for (int i = 1; i < pts.size(); ++i) out.lineTo(pts[i]); pts.clear(); polyOnly = true; return; }
        const bool closed = (pts.first() - pts.last()).manhattanLength() < 1e-6;
        if (closed) pts.removeLast();
        const int n = pts.size();
        auto at = [&](int i) { return pts[(i % n + n) % n]; };
        auto cutFor = [&](int i) {
            const QPointF a = at(i - 1), v = at(i), b = at(i + 1);
            const qreal la = QLineF(v, a).length(), lb = QLineF(v, b).length();
            return std::min({r, la / 2, lb / 2});
        };
        auto corner = [&](int i, QPointF *in, QPointF *outp) {
            const QPointF a = at(i - 1), v = at(i), b = at(i + 1);
            const qreal cut = cutFor(i);
            const QLineF la(v, a), lb(v, b);
            *in = la.length() > 0 ? la.pointAt(cut / la.length()) : v;
            *outp = lb.length() > 0 ? lb.pointAt(cut / lb.length()) : v;
        };
        if (closed) {
            QPointF in0, out0; corner(0, &in0, &out0);
            out.moveTo(out0);
            for (int i = 1; i <= n; ++i) {
                QPointF in, o; corner(i % n, &in, &o);
                out.lineTo(in);
                out.quadTo(at(i), o);
            }
            out.closeSubpath();
        } else {
            out.moveTo(pts.first());
            for (int i = 1; i < n - 1; ++i) {
                QPointF in, o; corner(i, &in, &o);
                out.lineTo(in);
                out.quadTo(at(i), o);
            }
            out.lineTo(pts.last());
        }
        pts.clear(); polyOnly = true;
    };
    for (int i = 0; i < path.elementCount(); ++i) {
        const QPainterPath::Element e = path.elementAt(i);
        if (e.type == QPainterPath::MoveToElement) { flush(); pts << QPointF(e.x, e.y); }
        else if (e.type == QPainterPath::LineToElement) pts << QPointF(e.x, e.y);
        else if (e.type == QPainterPath::CurveToElement) {
            // A curve: keep this subpath verbatim.
            polyOnly = false;
            QPainterPath sub; sub.moveTo(pts.first()); for (int k = 1; k < pts.size(); ++k) sub.lineTo(pts[k]);
            const QPainterPath::Element c1 = path.elementAt(i + 1), c2 = path.elementAt(i + 2);
            sub.cubicTo(QPointF(e.x, e.y), QPointF(c1.x, c1.y), QPointF(c2.x, c2.y));
            pts.clear(); pts << QPointF(c2.x, c2.y);
            // Continue collecting the rest of this subpath as raw elements.
            for (int j = i + 3; j < path.elementCount(); ++j) {
                const QPainterPath::Element f = path.elementAt(j);
                if (f.type == QPainterPath::MoveToElement) { i = j - 1; break; }
                if (f.type == QPainterPath::LineToElement) sub.lineTo(f.x, f.y);
                else if (f.type == QPainterPath::CurveToElement) { const auto d1 = path.elementAt(j + 1), d2 = path.elementAt(j + 2); sub.cubicTo(QPointF(f.x, f.y), QPointF(d1.x, d1.y), QPointF(d2.x, d2.y)); j += 2; }
                i = j;
            }
            out.addPath(sub);
            pts.clear(); polyOnly = true;
        }
    }
    flush();
    return out;
}
} // namespace

QStringList Effects::types() { return kTypes; }

QString Effects::label(const QString &t) {
    if (t == QLatin1String("blur")) return QStringLiteral("Blur");
    if (t == QLatin1String("drop-shadow")) return QStringLiteral("Drop Shadow");
    if (t == QLatin1String("inner-shadow")) return QStringLiteral("Inner Shadow");
    if (t == QLatin1String("outer-glow")) return QStringLiteral("Outer Glow");
    if (t == QLatin1String("inner-glow")) return QStringLiteral("Inner Glow");
    if (t == QLatin1String("feather")) return QStringLiteral("Feather");
    if (t == QLatin1String("offset")) return QStringLiteral("Offset Path");
    if (t == QLatin1String("round-corners")) return QStringLiteral("Round Corners");
    if (t == QLatin1String("zigzag")) return QStringLiteral("Zigzag");
    if (t == QLatin1String("roughen")) return QStringLiteral("Roughen");
    if (t == QLatin1String("pucker-bloat")) return QStringLiteral("Pucker & Bloat");
    if (t == QLatin1String("twist")) return QStringLiteral("Twist");
    if (t == QLatin1String("tweak")) return QStringLiteral("Tweak");
    if (t == QLatin1String("free-distort")) return QStringLiteral("Free Distort");
    if (t == QLatin1String("scribble")) return QStringLiteral("Scribble");
    if (t == QLatin1String("convert-to-shape")) return QStringLiteral("Convert to Shape");
    if (t == QLatin1String("envelope")) return QStringLiteral("Envelope");
    if (t == QLatin1String("puppet")) return QStringLiteral("Puppet Warp");
    if (t.startsWith(QLatin1String("warp-"))) { QString s = t.mid(5); if (!s.isEmpty()) s[0] = s[0].toUpper(); return QStringLiteral("Warp: ") + s; }
    if (t == QLatin1String("transform")) return QStringLiteral("Transform Copies");
    if (t == QLatin1String("recolor")) return QStringLiteral("Recolour");
    if (t == QLatin1String("grain")) return QStringLiteral("Film Grain");
    if (t == QLatin1String("halftone")) return QStringLiteral("Colour Halftone");
    if (t == QLatin1String("mezzotint")) return QStringLiteral("Mezzotint");
    if (t == QLatin1String("glass")) return QStringLiteral("Glass Distortion");
    return t;
}

Effect Effects::make(const QString &t) {
    Effect e; e.type = t;
    if (t == QLatin1String("blur")) e.params = {{QStringLiteral("radius"), 4}};
    else if (t == QLatin1String("drop-shadow")) { e.params = {{QStringLiteral("dx"), 4}, {QStringLiteral("dy"), 4}, {QStringLiteral("blur"), 4}}; e.color = QColor(0, 0, 0, 153); }
    else if (t == QLatin1String("inner-shadow")) { e.params = {{QStringLiteral("dx"), 3}, {QStringLiteral("dy"), 3}, {QStringLiteral("blur"), 3}}; e.color = QColor(0, 0, 0, 153); }
    else if (t == QLatin1String("outer-glow")) { e.params = {{QStringLiteral("blur"), 6}}; e.color = QColor(0xFF, 0xE0, 0x66, 204); }
    else if (t == QLatin1String("inner-glow")) { e.params = {{QStringLiteral("blur"), 6}}; e.color = QColor(0xFF, 0xFF, 0xFF, 204); }
    else if (t == QLatin1String("feather")) e.params = {{QStringLiteral("radius"), 6}};
    else if (t == QLatin1String("offset")) e.params = {{QStringLiteral("distance"), 6}, {QStringLiteral("round"), 1}};
    else if (t == QLatin1String("round-corners")) e.params = {{QStringLiteral("radius"), 12}};
    else if (t == QLatin1String("zigzag")) e.params = {{QStringLiteral("size"), 6}, {QStringLiteral("ridges"), 4}, {QStringLiteral("smooth"), 0}};
    else if (t == QLatin1String("roughen")) e.params = {{QStringLiteral("size"), 4}, {QStringLiteral("detail"), 10}, {QStringLiteral("seed"), 1}, {QStringLiteral("smooth"), 0}};
    else if (t == QLatin1String("pucker-bloat")) e.params = {{QStringLiteral("amount"), 35}};
    else if (t == QLatin1String("twist")) e.params = {{QStringLiteral("angle"), 45}};
    else if (t == QLatin1String("tweak")) e.params = {{QStringLiteral("amountX"), 10}, {QStringLiteral("amountY"), 10}, {QStringLiteral("seed"), 1}};
    else if (t == QLatin1String("free-distort")) e.params = {{QStringLiteral("tlX"), 12}, {QStringLiteral("tlY"), 0}, {QStringLiteral("trX"), -12}, {QStringLiteral("trY"), 0}, {QStringLiteral("brX"), 0}, {QStringLiteral("brY"), 0}, {QStringLiteral("blX"), 0}, {QStringLiteral("blY"), 0}};
    else if (t == QLatin1String("scribble")) e.params = {{QStringLiteral("angle"), 30}, {QStringLiteral("spacing"), 8}, {QStringLiteral("variation"), 25}, {QStringLiteral("curviness"), 35}};
    else if (t == QLatin1String("convert-to-shape")) e.params = {{QStringLiteral("shape"), 1}, {QStringLiteral("padX"), 12}, {QStringLiteral("padY"), 12}, {QStringLiteral("radius"), 12}};
    else if (t.startsWith(QLatin1String("warp-"))) e.params = {{QStringLiteral("bend"), 50}, {QStringLiteral("horizontal"), 0}, {QStringLiteral("vertical"), 0}};
    else if (t == QLatin1String("transform")) e.params = {{QStringLiteral("copies"), 3}, {QStringLiteral("dx"), 12}, {QStringLiteral("dy"), 12}, {QStringLiteral("angle"), 0}, {QStringLiteral("scale"), 100}};
    else if (t == QLatin1String("recolor")) e.params = {{QStringLiteral("hue"), 0}, {QStringLiteral("saturation"), 100}, {QStringLiteral("lightness"), 0}};
    else if (t == QLatin1String("grain")) e.params = {{QStringLiteral("intensity"), 35}, {QStringLiteral("contrast"), 50}, {QStringLiteral("seed"), 1}};
    else if (t == QLatin1String("halftone")) e.params = {{QStringLiteral("dotSize"), 8}, {QStringLiteral("angle"), 45}};
    else if (t == QLatin1String("mezzotint")) e.params = {{QStringLiteral("grain"), 3}, {QStringLiteral("strength"), 75}};
    else if (t == QLatin1String("glass")) e.params = {{QStringLiteral("distortion"), 8}, {QStringLiteral("smoothness"), 10}};
    return e;
}

QList<Effects::ParamSpec> Effects::paramSpecs(const QString &t) {
    const QString px = QStringLiteral(" px");
    if (t == QLatin1String("blur")) return {{QStringLiteral("radius"), QStringLiteral("Radius"), 0, 200, px}};
    if (t == QLatin1String("drop-shadow") || t == QLatin1String("inner-shadow"))
        return {{QStringLiteral("dx"), QStringLiteral("X offset"), -200, 200, px}, {QStringLiteral("dy"), QStringLiteral("Y offset"), -200, 200, px}, {QStringLiteral("blur"), QStringLiteral("Blur"), 0, 200, px}};
    if (t == QLatin1String("outer-glow") || t == QLatin1String("inner-glow")) return {{QStringLiteral("blur"), QStringLiteral("Blur"), 0, 200, px}};
    if (t == QLatin1String("feather")) return {{QStringLiteral("radius"), QStringLiteral("Radius"), 0, 200, px}};
    if (t == QLatin1String("offset")) return {{QStringLiteral("distance"), QStringLiteral("Offset"), -500, 500, px}, {QStringLiteral("round"), QStringLiteral("Round joins"), 0, 1, QString()}};
    if (t == QLatin1String("round-corners")) return {{QStringLiteral("radius"), QStringLiteral("Radius"), 0, 500, px}};
    if (t == QLatin1String("zigzag")) return {{QStringLiteral("size"), QStringLiteral("Size"), 0, 200, px}, {QStringLiteral("ridges"), QStringLiteral("Ridges per segment"), 1, 50, QString()}, {QStringLiteral("smooth"), QStringLiteral("Smooth points"), 0, 1, QString()}};
    if (t.startsWith(QLatin1String("warp-"))) return {{QStringLiteral("bend"), QStringLiteral("Bend"), -100, 100, QStringLiteral("%")}, {QStringLiteral("horizontal"), QStringLiteral("Horizontal distortion"), -100, 100, QStringLiteral("%")}, {QStringLiteral("vertical"), QStringLiteral("Vertical distortion"), -100, 100, QStringLiteral("%")}};
    if (t == QLatin1String("roughen")) return {{QStringLiteral("size"), QStringLiteral("Size"), 0, 200, px}, {QStringLiteral("detail"), QStringLiteral("Detail"), 1, 100, QStringLiteral(" /100 px")}, {QStringLiteral("seed"), QStringLiteral("Seed"), 0, 9999, QString()}, {QStringLiteral("smooth"), QStringLiteral("Smooth points"), 0, 1, QString()}};
    if (t == QLatin1String("pucker-bloat")) return {{QStringLiteral("amount"), QStringLiteral("Amount"), -100, 100, QStringLiteral("%")}};
    if (t == QLatin1String("twist")) return {{QStringLiteral("angle"), QStringLiteral("Angle"), -360, 360, QStringLiteral("°")}};
    if (t == QLatin1String("tweak")) return {{QStringLiteral("amountX"), QStringLiteral("Horizontal"), 0, 50, QStringLiteral("%")}, {QStringLiteral("amountY"), QStringLiteral("Vertical"), 0, 50, QStringLiteral("%")}, {QStringLiteral("seed"), QStringLiteral("Seed"), 1, 999, QString()}};
    if (t == QLatin1String("free-distort"))
        return {{QStringLiteral("tlX"), QStringLiteral("Top-left X"), -50, 50, QStringLiteral("%")}, {QStringLiteral("tlY"), QStringLiteral("Top-left Y"), -50, 50, QStringLiteral("%")},
                {QStringLiteral("trX"), QStringLiteral("Top-right X"), -50, 50, QStringLiteral("%")}, {QStringLiteral("trY"), QStringLiteral("Top-right Y"), -50, 50, QStringLiteral("%")},
                {QStringLiteral("brX"), QStringLiteral("Bottom-right X"), -50, 50, QStringLiteral("%")}, {QStringLiteral("brY"), QStringLiteral("Bottom-right Y"), -50, 50, QStringLiteral("%")},
                {QStringLiteral("blX"), QStringLiteral("Bottom-left X"), -50, 50, QStringLiteral("%")}, {QStringLiteral("blY"), QStringLiteral("Bottom-left Y"), -50, 50, QStringLiteral("%")}};
    if (t == QLatin1String("scribble"))
        return {{QStringLiteral("angle"), QStringLiteral("Angle"), -180, 180, QStringLiteral("°")}, {QStringLiteral("spacing"), QStringLiteral("Spacing"), 2, 40, px},
                {QStringLiteral("variation"), QStringLiteral("Variation"), 0, 100, QStringLiteral("%")}, {QStringLiteral("curviness"), QStringLiteral("Curviness"), 0, 100, QStringLiteral("%")}};
    if (t == QLatin1String("convert-to-shape"))
        return {{QStringLiteral("shape"), QStringLiteral("Shape (0 Rect, 1 Round, 2 Ellipse)"), 0, 2, QString()},
                {QStringLiteral("padX"), QStringLiteral("Extra width"), -50, 200, px}, {QStringLiteral("padY"), QStringLiteral("Extra height"), -50, 200, px},
                {QStringLiteral("radius"), QStringLiteral("Corner radius"), 0, 100, px}};
    if (t == QLatin1String("transform"))
        return {{QStringLiteral("copies"), QStringLiteral("Copies"), 1, 50, QString()}, {QStringLiteral("dx"), QStringLiteral("Move X"), -2000, 2000, px}, {QStringLiteral("dy"), QStringLiteral("Move Y"), -2000, 2000, px},
                {QStringLiteral("angle"), QStringLiteral("Rotate"), -360, 360, QStringLiteral("°")}, {QStringLiteral("scale"), QStringLiteral("Scale"), 1, 400, QStringLiteral("%")}};
    if (t == QLatin1String("recolor"))
        return {{QStringLiteral("hue"), QStringLiteral("Hue shift"), -180, 180, QStringLiteral("°")}, {QStringLiteral("saturation"), QStringLiteral("Saturation"), 0, 300, QStringLiteral("%")}, {QStringLiteral("lightness"), QStringLiteral("Lightness"), -100, 100, QStringLiteral("%")}};
    if (t == QLatin1String("grain"))
        return {{QStringLiteral("intensity"), QStringLiteral("Intensity"), 0, 100, QStringLiteral("%")}, {QStringLiteral("contrast"), QStringLiteral("Contrast"), 0, 100, QStringLiteral("%")}, {QStringLiteral("seed"), QStringLiteral("Seed"), 1, 99, QString()}};
    if (t == QLatin1String("halftone"))
        return {{QStringLiteral("dotSize"), QStringLiteral("Dot size"), 3, 32, px}, {QStringLiteral("angle"), QStringLiteral("Screen angle"), 0, 90, QStringLiteral("°")}};
    if (t == QLatin1String("mezzotint"))
        return {{QStringLiteral("grain"), QStringLiteral("Grain size"), 1, 10, px}, {QStringLiteral("strength"), QStringLiteral("Strength"), 0, 100, QStringLiteral("%")}};
    if (t == QLatin1String("glass"))
        return {{QStringLiteral("distortion"), QStringLiteral("Distortion"), 1, 30, px}, {QStringLiteral("smoothness"), QStringLiteral("Smoothness"), 2, 30, px}};
    return {};
}

bool Effects::hasColor(const QString &t) { return t == QLatin1String("drop-shadow") || t == QLatin1String("inner-shadow") || t == QLatin1String("outer-glow") || t == QLatin1String("inner-glow"); }
bool Effects::isPath(const QString &t) {
    return t == QLatin1String("offset") || t == QLatin1String("round-corners")
        || t == QLatin1String("zigzag") || t == QLatin1String("roughen")
        || t == QLatin1String("pucker-bloat") || t == QLatin1String("twist")
        || t == QLatin1String("tweak") || t == QLatin1String("free-distort")
        || t == QLatin1String("scribble") || t == QLatin1String("convert-to-shape")
        || t == QLatin1String("envelope") || t == QLatin1String("puppet")
        || t.startsWith(QLatin1String("warp-"));
}

MeshGradient Effects::envelopeMesh(const Effect &e) {
    MeshGradient m;
    m.rows = int(e.param(QStringLiteral("rows"))); m.cols = int(e.param(QStringLiteral("cols")));
    if (m.rows < 1 || m.cols < 1 || m.rows > 50 || m.cols > 50) return MeshGradient();
    auto pt = [&](const QString &k) { return QPointF(e.param(k + QLatin1Char('x')), e.param(k + QLatin1Char('y'))); };
    for (int i = 0; i < (m.rows + 1) * (m.cols + 1); ++i) m.corners.append({pt(QStringLiteral("p%1").arg(i)), QColor(Qt::white)});
    for (int i = 0; i < (m.rows + 1) * m.cols; ++i) m.hEdges.append({pt(QStringLiteral("h%1a").arg(i)), pt(QStringLiteral("h%1b").arg(i))});
    for (int i = 0; i < m.rows * (m.cols + 1); ++i) m.vEdges.append({pt(QStringLiteral("v%1a").arg(i)), pt(QStringLiteral("v%1b").arg(i))});
    return m.isValid() ? m : MeshGradient();
}

void Effects::setEnvelopeMesh(Effect &e, const MeshGradient &m) {
    e.params.clear();
    if (!m.isValid()) return;
    e.params.insert(QStringLiteral("rows"), m.rows); e.params.insert(QStringLiteral("cols"), m.cols);
    auto put = [&](const QString &k, const QPointF &p) { e.params.insert(k + QLatin1Char('x'), p.x()); e.params.insert(k + QLatin1Char('y'), p.y()); };
    for (int i = 0; i < m.corners.size(); ++i) put(QStringLiteral("p%1").arg(i), m.corners[i].pos);
    for (int i = 0; i < m.hEdges.size(); ++i) { put(QStringLiteral("h%1a").arg(i), m.hEdges[i].h1); put(QStringLiteral("h%1b").arg(i), m.hEdges[i].h2); }
    for (int i = 0; i < m.vEdges.size(); ++i) { put(QStringLiteral("v%1a").arg(i), m.vEdges[i].h1); put(QStringLiteral("v%1b").arg(i), m.vEdges[i].h2); }
}
bool Effects::isCopies(const QString &t) { return t == QLatin1String("transform"); }
bool Effects::isRaster(const QString &t) { return !isPath(t) && !isCopies(t) && kTypes.contains(t); }
bool Effects::anyRaster(const QList<Effect> &effects) { for (const Effect &e : effects) if (e.enabled && isRaster(e.type)) return true; return false; }

Effect Effects::bounded(const Effect &e) {
    Effect out = e;
    bool finite = true;
    for (auto it = e.params.cbegin(); it != e.params.cend() && finite; ++it) finite = std::isfinite(it.value());
    const bool sized = isRaster(e.type) || e.type == QLatin1String("zigzag") || e.type == QLatin1String("roughen");
    if (finite && !sized) return out;
    if (!finite) {
        const Effect fresh = make(e.type);
        for (auto it = e.params.cbegin(); it != e.params.cend(); ++it) {
            if (std::isfinite(it.value())) continue;
            if (fresh.params.contains(it.key())) out.params.insert(it.key(), fresh.params.value(it.key()));
            else out.params.remove(it.key());
        }
    }
    if (!sized) return out;
    static const QStringList held = {QStringLiteral("radius"), QStringLiteral("blur"), QStringLiteral("dotSize"),
                                     QStringLiteral("distortion"), QStringLiteral("ridges"), QStringLiteral("detail")};
    for (const ParamSpec &spec : paramSpecs(e.type)) {
        if (!held.contains(spec.key) || !out.params.contains(spec.key)) continue;
        // An imported SVG filter's blur is wider than the panel's: stdDeviation runs to 10000, and the radius is twice that.
        const bool blurSize = spec.key == QLatin1String("radius") || spec.key == QLatin1String("blur");
        const qreal v = out.params.value(spec.key), lo = std::min<qreal>(spec.min, 0), hi = blurSize ? 20000 : spec.max;
        if (v < lo || v > hi) out.params.insert(spec.key, std::clamp(v, lo, hi));
    }
    return out;
}

bool Effects::hasPattern(const QString &t) { return t == QLatin1String("grain") || t == QLatin1String("halftone") || t == QLatin1String("mezzotint") || t == QLatin1String("glass"); }
void Effects::setPatternOrigin(Effect &e, const QPointF &origin) {
    if (!hasPattern(e.type)) return;
    // Halves go up on both sides of zero, so two cuts of one object agree.
    e.params.insert(QStringLiteral("origin-x"), std::floor(origin.x() + 0.5));
    e.params.insert(QStringLiteral("origin-y"), std::floor(origin.y() + 0.5));
}
QPoint Effects::patternOrigin(const Effect &e) {
    // Whole pixels a float still holds exactly, for the shader that does the same sum.
    const auto whole = [&](const QString &key) { const qreal v = e.param(key); return std::isfinite(v) ? int(std::clamp<qreal>(std::round(v), -8388608, 8388608)) : 0; };
    return QPoint(whole(QStringLiteral("origin-x")), whole(QStringLiteral("origin-y")));
}

namespace {
struct Seg { QPointF p[4]; bool line = true; };
struct Sub { QPointF start; QList<Seg> segs; bool closed = false; };

// A path as subpaths of cubic/line segments; a subpath that ends where it
// began is closed and loses that closing segment.
QList<Sub> decompose(const QPainterPath &path) {
    QList<Sub> out;
    Sub cur; bool open = false; QPointF last;
    auto flush = [&]() {
        if (!open) return;
        if (!cur.segs.isEmpty() && QLineF(cur.segs.last().p[3], cur.start).length() < 1e-6) {
            cur.closed = true;
            if (cur.segs.last().line) cur.segs.removeLast();
        }
        if (!cur.segs.isEmpty()) out.append(cur);
        cur = Sub(); open = false;
    };
    for (int i = 0; i < path.elementCount(); ++i) {
        const QPainterPath::Element el = path.elementAt(i);
        if (el.type == QPainterPath::MoveToElement) { flush(); cur.start = last = QPointF(el.x, el.y); open = true; }
        else if (el.type == QPainterPath::LineToElement) { Seg s; s.p[0] = last; s.p[3] = QPointF(el.x, el.y); s.p[1] = s.p[0] + (s.p[3] - s.p[0]) / 3; s.p[2] = s.p[0] + (s.p[3] - s.p[0]) * 2 / 3; s.line = true; cur.segs.append(s); last = s.p[3]; }
        else if (el.type == QPainterPath::CurveToElement && i + 2 < path.elementCount()) {
            Seg s; s.p[0] = last; s.p[1] = QPointF(el.x, el.y); s.p[2] = QPointF(path.elementAt(i + 1).x, path.elementAt(i + 1).y); s.p[3] = QPointF(path.elementAt(i + 2).x, path.elementAt(i + 2).y); s.line = false;
            cur.segs.append(s); last = s.p[3]; i += 2;
        }
    }
    flush();
    return out;
}

QPointF segPoint(const Seg &s, qreal t) {
    const qreal mt = 1 - t;
    return s.p[0] * (mt * mt * mt) + s.p[1] * (3 * mt * mt * t) + s.p[2] * (3 * mt * t * t) + s.p[3] * (t * t * t);
}
QPointF segNormal(const Seg &s, qreal t) {
    const qreal mt = 1 - t;
    QPointF d = (s.p[1] - s.p[0]) * (3 * mt * mt) + (s.p[2] - s.p[1]) * (6 * mt * t) + (s.p[3] - s.p[2]) * (3 * t * t);
    const qreal len = std::hypot(d.x(), d.y());
    if (len < 1e-9) { d = s.p[3] - s.p[0]; const qreal l2 = std::hypot(d.x(), d.y()); if (l2 < 1e-9) return QPointF(0, -1); return QPointF(-d.y() / l2, d.x() / l2); }
    return QPointF(-d.y() / len, d.x() / len);
}
qreal segLength(const Seg &s) {
    if (s.line) return QLineF(s.p[0], s.p[3]).length();
    qreal len = 0; QPointF prev = s.p[0];
    for (int k = 1; k <= 16; ++k) { const QPointF q = segPoint(s, k / 16.0); len += QLineF(prev, q).length(); prev = q; }
    return len;
}

// Points back into a path: straight runs, or a Catmull-Rom curve through them.
QPainterPath fromPoints(const QList<QPair<QList<QPointF>, bool>> &subs, bool smooth) {
    QPainterPath out;
    for (const auto &sub : subs) {
        const QList<QPointF> &pts = sub.first;
        const bool closed = sub.second;
        const int n = pts.size();
        if (n < 2) continue;
        out.moveTo(pts[0]);
        if (!smooth) {
            for (int i = 1; i < n; ++i) out.lineTo(pts[i]);
        } else {
            auto at = [&](int i) { if (closed) return pts[((i % n) + n) % n]; return pts[std::clamp(i, 0, n - 1)]; };
            const int segs = closed ? n : n - 1;
            for (int i = 0; i < segs; ++i) {
                const QPointF p0 = at(i - 1), p1 = at(i), p2 = at(i + 1), p3 = at(i + 2);
                out.cubicTo(p1 + (p2 - p0) / 6, p2 - (p3 - p1) / 6, p2);
            }
        }
        if (closed) out.closeSubpath();
    }
    out.setFillRule(Qt::WindingFill);
    return out;
}

// The most points zigzag or roughen make of one outline: past it they spread
// the same number over the outline instead of adding more.
constexpr qsizetype kMaxEffectPoints = 1000000;

QPainterPath zigzagPath(const QPainterPath &path, qreal size, int ridges, bool smooth) {
    ridges = std::clamp(ridges, 1, 50);
    QList<QPair<QList<QPointF>, bool>> subs;
    const QList<Sub> parts = decompose(path);
    qsizetype segments = 0;
    for (const Sub &sub : parts) segments += sub.segs.size();
    const int n = int(std::min<qsizetype>(ridges * 2, std::max<qsizetype>(2, kMaxEffectPoints / std::max<qsizetype>(segments, 1))));
    for (const Sub &sub : parts) {
        QList<QPointF> pts; pts.append(sub.start);
        for (const Seg &s : sub.segs)
            for (int k = 1; k <= n; ++k) {
                const qreal t = qreal(k) / n;
                QPointF q = segPoint(s, t);
                if (k < n) q += segNormal(s, t) * ((k % 2) ? size : -size);
                pts.append(q);
            }
        if (sub.closed && pts.size() > 1) pts.removeLast();   // back at the start
        subs.append({pts, sub.closed});
    }
    return fromPoints(subs, smooth);
}

QPainterPath roughenPath(const QPainterPath &path, qreal size, qreal detail, uint seed, bool smooth) {
    // A tiny deterministic generator: the same seed always roughens the same way.
    uint32_t state = seed * 2654435761u + 0x9E3779B9u;
    auto rnd = [&]() { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return (state % 20001) / 10000.0 - 1.0; };
    QList<QPair<QList<QPointF>, bool>> subs;
    const QList<Sub> parts = decompose(path);
    const qreal density = std::clamp<qreal>(detail, 0.01, 100);
    qreal wanted = 0;
    for (const Sub &sub : parts) for (const Seg &s : sub.segs) { const qreal len = segLength(s); wanted += std::isfinite(len) ? std::max<qreal>(1, len * density / 100.0) : 1; }
    const qreal thin = wanted > kMaxEffectPoints ? kMaxEffectPoints / wanted : 1;
    for (const Sub &sub : parts) {
        QList<QPointF> pts;
        for (int si = 0; si < sub.segs.size(); ++si) {
            const Seg &s = sub.segs[si];
            const qreal len = segLength(s);
            const int n = std::isfinite(len) ? std::max(1, int(std::lround(len * density / 100.0 * thin))) : 1;
            for (int k = 0; k < n; ++k) pts.append(segPoint(s, qreal(k) / n) + QPointF(rnd() * size, rnd() * size));
        }
        if (!sub.closed && !sub.segs.isEmpty()) pts.append(sub.segs.last().p[3] + QPointF(rnd() * size, rnd() * size));
        subs.append({pts, sub.closed});
    }
    return fromPoints(subs, smooth);
}
// Warp: the outline's box is the unit
// square, every point moves by a style's displacement field, and each
// curve is cut into pieces first so the bend follows the curve, not just
// its ends. Bend is -1..1; the distortions taper one axis along the other.
QPointF warpPoint(const QString &style, qreal u, qreal v, qreal bend, qreal hd, qreal vd, qreal w, qreal h) {
    // u, v in -1..1 across the box; positive v is down.
    qreal x = u, y = v;
    const qreal hw = w / 2, hh = h / 2;
    if (style == QLatin1String("arc")) y += -bend * (1 - u * u);
    else if (style == QLatin1String("arch")) y += -bend * (1 - u * u) * (1 - v) / 2;
    else if (style == QLatin1String("bulge")) y += bend * (1 - u * u) * v;
    else if (style == QLatin1String("flag")) y += -bend * std::sin(M_PI * u);
    else if (style == QLatin1String("wave")) y += -bend * std::sin(M_PI * u) * (1 + v) / 2;
    else if (style == QLatin1String("rise")) { const qreal s = (u + 1) / 2; y += -bend * 2 * s * s; }
    // Radial styles measure to the box corner (distance √2), so a rectangle's or ellipse's own outline still moves.
    else if (style == QLatin1String("inflate")) { const qreal r2 = std::min<qreal>(1, (u * u + v * v) / 2); const qreal f = 1 + bend * (1 - r2) * 0.5; x = u * f; y = v * f; }
    else if (style == QLatin1String("squeeze")) x = u * (1 - bend * (1 - v * v) * 0.5);
    else if (style == QLatin1String("twist")) { const qreal r = std::min<qreal>(1, std::hypot(u, v) / M_SQRT2); const qreal a = bend * M_PI / 2 * (1 - r); x = u * std::cos(a) - v * std::sin(a); y = u * std::sin(a) + v * std::cos(a); }
    else if (style == QLatin1String("fisheye")) { const qreal r = std::hypot(u, v) / M_SQRT2; if (r > 1e-9) { const qreal f = 1 + bend * (1 - std::min<qreal>(1, r)); x = u * f; y = v * f; } }
    // Horizontal distortion: the box gets taller on one side (a perspective); vertical: wider on one side.
    if (std::abs(hd) > 1e-6) y *= 1 + hd * x * 0.5;
    if (std::abs(vd) > 1e-6) x *= 1 + vd * y * 0.5;
    return QPointF(x * hw, y * hh);
}

// Every curve cut into pieces, then each piece's control points sent
// through `map`: the shared engine of the warps and the envelope.
QPainterPath mapCurves(const QPainterPath &path, const std::function<QPointF(const QPointF &)> &map) {
    QPainterPath out;
    const int pieces = 8;
    for (const Sub &sub : decompose(path)) {
        out.moveTo(map(sub.start));
        for (const Seg &s : sub.segs) {
            QPointF cur[4] = {s.p[0], s.p[1], s.p[2], s.p[3]};
            for (int k = 0; k < pieces; ++k) {
                const qreal t = 1.0 / (pieces - k);
                const QPointF p01 = cur[0] + (cur[1] - cur[0]) * t, p12 = cur[1] + (cur[2] - cur[1]) * t, p23 = cur[2] + (cur[3] - cur[2]) * t;
                const QPointF p012 = p01 + (p12 - p01) * t, p123 = p12 + (p23 - p12) * t, m = p012 + (p123 - p012) * t;
                out.cubicTo(map(p01), map(p012), map(m));
                cur[0] = m; cur[1] = p123; cur[2] = p23;
            }
        }
        if (sub.closed) out.closeSubpath();
    }
    out.setFillRule(path.fillRule());
    return out;
}

QPainterPath warpPath(const QPainterPath &path, const QString &style, qreal bend, qreal hd, qreal vd) {
    const QRectF box = path.controlPointRect();
    if (box.width() < 1e-9 || box.height() < 1e-9) return path;
    const QPointF c = box.center();
    return mapCurves(path, [&](const QPointF &p) { return c + warpPoint(style, (p.x() - c.x()) / (box.width() / 2), (p.y() - c.y()) / (box.height() / 2), bend, hd, vd, box.width(), box.height()); });
}

// The outline's box becomes the envelope's grid: a point at (u, v) of the
// box lands at (u, v) of the mesh surface.
QPainterPath envelopePath(const QPainterPath &path, const MeshGradient &m) {
    const QRectF box = path.controlPointRect();
    if (!m.isValid() || box.width() < 1e-9 || box.height() < 1e-9) return path;
    return mapCurves(path, [&](const QPointF &p) {
        const qreal u = std::clamp<qreal>((p.x() - box.left()) / box.width(), 0, 1), v = std::clamp<qreal>((p.y() - box.top()) / box.height(), 0, 1);
        const int c = std::min(m.cols - 1, int(std::floor(u * m.cols))), r = std::min(m.rows - 1, int(std::floor(v * m.rows)));
        return m.pointAt(r, c, u * m.cols - c, v * m.rows - r);
    });
}

QPainterPath puckerBloatPath(const QPainterPath &path, qreal amountPct) {
    const qreal a = std::clamp<qreal>(amountPct, -100, 100) / 100.0;
    if (std::abs(a) < 1e-6) return path;
    const QRectF box = path.controlPointRect();
    if (box.isEmpty()) return path;
    const QPointF c = box.center();
    auto moveAnchor = [&](const QPointF &p) { return p + (c - p) * (a * 0.5); };
    auto moveHandle = [&](const QPointF &p) { return p - (c - p) * (a * 0.85); };
    QPainterPath out;
    for (const Sub &sub : decompose(path)) {
        if (sub.segs.isEmpty()) continue;
        out.moveTo(moveAnchor(sub.segs.first().p[0]));
        for (const Seg &s : sub.segs)
            out.cubicTo(moveHandle(s.p[1]), moveHandle(s.p[2]), moveAnchor(s.p[3]));
        if (sub.closed) out.closeSubpath();
    }
    out.setFillRule(path.fillRule());
    return out;
}

QPainterPath twistPath(const QPainterPath &path, qreal angleDeg) {
    if (std::abs(angleDeg) < 1e-6) return path;
    const QRectF box = path.controlPointRect();
    if (box.width() < 1e-9 && box.height() < 1e-9) return path;
    const QPointF c = box.center();
    const qreal maxR = std::max<qreal>(1e-6, std::hypot(box.width() * 0.5, box.height() * 0.5));
    const qreal rad = angleDeg * M_PI / 180.0;
    return mapCurves(path, [&](const QPointF &p) {
        const QPointF d = p - c;
        const qreal r = std::hypot(d.x(), d.y());
        const qreal theta = rad * std::max<qreal>(0.0, 1.0 - r / maxR);
        const qreal cs = std::cos(theta), sn = std::sin(theta);
        return c + QPointF(d.x() * cs - d.y() * sn, d.x() * sn + d.y() * cs);
    });
}

QPainterPath tweakPath(const QPainterPath &path, qreal amountX, qreal amountY, uint seed) {
    const QRectF box = path.controlPointRect();
    if (box.isEmpty() || (std::abs(amountX) < 1e-6 && std::abs(amountY) < 1e-6)) return path;
    const qreal rx = box.width() * std::clamp<qreal>(amountX, 0, 50) / 100.0;
    const qreal ry = box.height() * std::clamp<qreal>(amountY, 0, 50) / 100.0;
    uint32_t state = seed * 2654435761u + 0x9E3779B9u;
    auto rnd = [&]() { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return (state % 20001) / 10000.0 - 1.0; };
    auto jitter = [&](const QPointF &p, qreal scale = 1.0) { return p + QPointF(rnd() * rx * scale, rnd() * ry * scale); };
    QPainterPath out;
    for (const Sub &sub : decompose(path)) {
        const int n = sub.segs.size();
        if (n == 0) continue;
        QList<QPointF> anchors;
        anchors.reserve(n + 1);
        for (int i = 0; i < n; ++i) anchors.append(jitter(sub.segs[i].p[0]));
        anchors.append(sub.closed ? anchors.first() : jitter(sub.segs.last().p[3]));
        out.moveTo(anchors.first());
        for (int i = 0; i < n; ++i) {
            const Seg &s = sub.segs[i];
            const QPointF d0 = anchors[i] - s.p[0];
            const QPointF d3 = anchors[i + 1] - s.p[3];
            out.cubicTo(jitter(s.p[1] + d0, 0.7), jitter(s.p[2] + d3, 0.7), anchors[i + 1]);
        }
        if (sub.closed) out.closeSubpath();
    }
    out.setFillRule(path.fillRule());
    return out;
}

QPainterPath freeDistortPath(const QPainterPath &path, const Effect &e) {
    const QRectF box = path.controlPointRect();
    if (box.width() < 1e-9 || box.height() < 1e-9) return path;
    const qreal w = box.width(), h = box.height();
    const QPointF tl = box.topLeft() + QPointF(e.param(QStringLiteral("tlX")) * w / 100.0, e.param(QStringLiteral("tlY")) * h / 100.0);
    const QPointF tr = box.topRight() + QPointF(e.param(QStringLiteral("trX")) * w / 100.0, e.param(QStringLiteral("trY")) * h / 100.0);
    const QPointF br = box.bottomRight() + QPointF(e.param(QStringLiteral("brX")) * w / 100.0, e.param(QStringLiteral("brY")) * h / 100.0);
    const QPointF bl = box.bottomLeft() + QPointF(e.param(QStringLiteral("blX")) * w / 100.0, e.param(QStringLiteral("blY")) * h / 100.0);
    return mapCurves(path, [&](const QPointF &p) {
        const qreal u = (p.x() - box.left()) / w;
        const qreal v = (p.y() - box.top()) / h;
        const QPointF top = tl * (1.0 - u) + tr * u;
        const QPointF bot = bl * (1.0 - u) + br * u;
        return top * (1.0 - v) + bot * v;
    });
}

QPainterPath scribblePath(const QPainterPath &path, qreal angleDeg, qreal spacing, qreal variationPct, qreal curvinessPct) {
    const QRectF box = path.boundingRect();
    if (box.width() < 1e-3 || box.height() < 1e-3) return path;
    const qreal step = std::clamp<qreal>(spacing, 2.0, 40.0);
    const qreal var = std::clamp<qreal>(variationPct, 0.0, 100.0) / 100.0;
    const qreal curv = std::clamp<qreal>(curvinessPct, 0.0, 100.0) / 100.0;
    const QPointF c = box.center();
    QTransform rot, inv;
    rot.translate(c.x(), c.y()); rot.rotate(-angleDeg); rot.translate(-c.x(), -c.y());
    inv.translate(c.x(), c.y()); inv.rotate(angleDeg); inv.translate(-c.x(), -c.y());
    const QPainterPath rotated = rot.map(path);
    const QList<QPolygonF> polys = rotated.toSubpathPolygons();
    const QRectF rbox = rotated.boundingRect();
    if (polys.isEmpty() || rbox.isEmpty()) return path;

    uint32_t state = 0x51A7F3C1u;
    auto rnd = [&]() { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return (state % 20001) / 10000.0 - 1.0; };

    QList<QPointF> zig;
    bool flip = false;
    const int maxLines = 400;
    const qreal effectiveStep = std::max(step, rbox.height() / maxLines);
    for (qreal y = rbox.top() + effectiveStep * 0.5; y < rbox.bottom(); y += effectiveStep) {
        QList<qreal> xs;
        for (const QPolygonF &poly : polys) {
            const int m = poly.size();
            for (int i = 0; i < m; ++i) {
                const QPointF a = poly[i], b = poly[(i + 1) % m];
                if ((a.y() <= y && b.y() > y) || (b.y() <= y && a.y() > y)) {
                    const qreal t = (y - a.y()) / (b.y() - a.y());
                    xs.append(a.x() + t * (b.x() - a.x()));
                }
            }
        }
        std::sort(xs.begin(), xs.end());
        if (xs.size() < 2) continue;
        const qreal x0 = xs.first() + rnd() * var * effectiveStep * 0.6;
        const qreal x1 = xs.last() + rnd() * var * effectiveStep * 0.6;
        const qreal yJit = y + rnd() * var * effectiveStep * 0.3;
        if (!flip) { zig.append(inv.map(QPointF(x0, yJit))); zig.append(inv.map(QPointF(x1, yJit))); }
        else       { zig.append(inv.map(QPointF(x1, yJit))); zig.append(inv.map(QPointF(x0, yJit))); }
        flip = !flip;
    }
    if (zig.size() < 2) return path;

    QPainterPath center;
    center.moveTo(zig.first());
    for (int i = 1; i < zig.size(); ++i) {
        const QPointF prev = zig[i - 1], cur = zig[i];
        if (curv > 0.02 && i + 1 < zig.size()) {
            const QPointF next = zig[i + 1];
            const QPointF c1 = prev + (cur - prev) * (1.0 - curv * 0.35);
            const QPointF c2 = cur + (next - prev) * (curv * 0.12);
            center.cubicTo(c1, c2, cur);
        } else {
            center.lineTo(cur);
        }
    }
    QPainterPathStroker stroker;
    stroker.setWidth(std::clamp(effectiveStep * 0.3, 1.2, 5.0));
    stroker.setCapStyle(Qt::RoundCap);
    stroker.setJoinStyle(Qt::RoundJoin);
    QPainterPath ribbon = stroker.createStroke(center);
    ribbon.setFillRule(Qt::WindingFill);
    return ribbon;
}

QPainterPath convertToShapePath(const QPainterPath &path, int shapeKind, qreal padX, qreal padY, qreal radius) {
    QRectF box = path.boundingRect().adjusted(-padX, -padY, padX, padY);
    if (box.width() < 2.0) { const qreal cx = box.center().x(); box.setLeft(cx - 1.0); box.setRight(cx + 1.0); }
    if (box.height() < 2.0) { const qreal cy = box.center().y(); box.setTop(cy - 1.0); box.setBottom(cy + 1.0); }
    QPainterPath out;
    if (shapeKind == 0) out.addRect(box);
    else if (shapeKind == 2) out.addEllipse(box);
    else {
        const qreal r = std::clamp<qreal>(radius, 0.0, std::min(box.width(), box.height()) * 0.5);
        out.addRoundedRect(box, r, r);
    }
    out.setFillRule(Qt::WindingFill);
    return out;
}
} // namespace

QPainterPath Effects::mapPath(const QPainterPath &path, const std::function<QPointF(const QPointF &)> &map) { return mapCurves(path, map); }

QPainterPath Effects::applyPath(const QPainterPath &path, const Effect &stored) {
    if (path.isEmpty()) return path;
    const Effect e = bounded(stored);
    if (e.type == QLatin1String("offset")) {
        const qreal d = e.param(QStringLiteral("distance"));
        if (std::abs(d) < 1e-6) return path;
        QPainterPathStroker s;
        s.setWidth(std::abs(d) * 2);
        s.setJoinStyle(e.param(QStringLiteral("round"), 1) > 0.5 ? Qt::RoundJoin : Qt::MiterJoin);
        s.setCapStyle(Qt::RoundCap);
        const QPainterPath band = s.createStroke(path);
        QPainterPath filled = path; filled.setFillRule(Qt::WindingFill);
        return Geometry::boolean(d > 0 ? Geometry::BoolOp::Unite : Geometry::BoolOp::MinusFront, filled, band);
    }
    if (e.type == QLatin1String("round-corners")) return roundCorners(path, e.param(QStringLiteral("radius")));
    if (e.type == QLatin1String("zigzag")) return zigzagPath(path, e.param(QStringLiteral("size")), int(std::lround(e.param(QStringLiteral("ridges"), 4))), e.param(QStringLiteral("smooth")) > 0.5);
    if (e.type == QLatin1String("envelope")) return envelopePath(path, Effects::envelopeMesh(e));
    if (e.type == QLatin1String("puppet")) return PuppetWarp::fromParameters(e.params).mapPath(path);
    if (e.type.startsWith(QLatin1String("warp-"))) return warpPath(path, e.type.mid(5), e.param(QStringLiteral("bend")) / 100.0, e.param(QStringLiteral("horizontal")) / 100.0, e.param(QStringLiteral("vertical")) / 100.0);
    if (e.type == QLatin1String("roughen")) return roughenPath(path, e.param(QStringLiteral("size")), e.param(QStringLiteral("detail"), 10), uint(std::clamp<qreal>(e.param(QStringLiteral("seed")), 0, 4294967295.0)), e.param(QStringLiteral("smooth")) > 0.5);
    if (e.type == QLatin1String("pucker-bloat")) return puckerBloatPath(path, e.param(QStringLiteral("amount"), 35));
    if (e.type == QLatin1String("twist")) return twistPath(path, e.param(QStringLiteral("angle"), 45));
    if (e.type == QLatin1String("tweak")) return tweakPath(path, e.param(QStringLiteral("amountX"), 10), e.param(QStringLiteral("amountY"), 10), uint(std::clamp<qreal>(e.param(QStringLiteral("seed"), 1), 1, 4294967295.0)));
    if (e.type == QLatin1String("free-distort")) return freeDistortPath(path, e);
    if (e.type == QLatin1String("scribble")) return scribblePath(path, e.param(QStringLiteral("angle"), 30), e.param(QStringLiteral("spacing"), 8), e.param(QStringLiteral("variation"), 25), e.param(QStringLiteral("curviness"), 35));
    if (e.type == QLatin1String("convert-to-shape")) return convertToShapePath(path, int(std::lround(e.param(QStringLiteral("shape"), 1))), e.param(QStringLiteral("padX"), 12), e.param(QStringLiteral("padY"), 12), e.param(QStringLiteral("radius"), 12));
    return path;
}

QPainterPath Effects::pathWithEffects(const QPainterPath &path, const QList<Effect> &effects) {
    QPainterPath p = path;
    for (const Effect &e : effects) if (e.enabled && isPath(e.type)) p = applyPath(p, e);
    return p;
}

QList<QTransform> Effects::copyTransforms(const QList<Effect> &effects, const QRectF &localBounds) {
    QList<QTransform> out; out << QTransform();
    for (const Effect &stored : effects) {
        if (!stored.enabled || !isCopies(stored.type)) continue;
        const Effect e = bounded(stored);
        const int copies = std::clamp(int(std::lround(e.param(QStringLiteral("copies"), 1))), 0, 200);
        const QPointF c = localBounds.center();
        QTransform step;
        step.translate(c.x() + e.param(QStringLiteral("dx")), c.y() + e.param(QStringLiteral("dy")));
        step.rotate(e.param(QStringLiteral("angle")));
        const qreal s = std::max<qreal>(e.param(QStringLiteral("scale"), 100), 0.1) / 100.0;
        step.scale(s, s);
        step.translate(-c.x(), -c.y());
        QTransform acc;
        for (int i = 0; i < copies; ++i) { acc = acc * step; out << acc; }
        break;
    }
    return out;
}

qreal Effects::padding(const QList<Effect> &effects) {
    qreal pad = 0;
    for (const Effect &stored : effects) {
        if (!stored.enabled || !isRaster(stored.type)) continue;
        const Effect e = bounded(stored);
        if (e.type == QLatin1String("blur")) pad += e.param(QStringLiteral("radius")) * 3;
        else if (e.type == QLatin1String("drop-shadow")) pad += e.param(QStringLiteral("blur")) * 3 + std::max(std::abs(e.param(QStringLiteral("dx"))), std::abs(e.param(QStringLiteral("dy"))));
        else if (e.type == QLatin1String("outer-glow")) pad += e.param(QStringLiteral("blur")) * 3;
        else if (e.type == QLatin1String("glass")) pad += std::abs(e.param(QStringLiteral("distortion"), 8));
    }
    return pad;
}

qreal Effects::reach(const QList<Effect> &effects) {
    qreal pad = padding(effects);
    for (const Effect &stored : effects) {
        if (!stored.enabled || !isRaster(stored.type)) continue;
        const Effect e = bounded(stored);
        if (e.type == QLatin1String("inner-shadow")) pad += e.param(QStringLiteral("blur")) * 3 + std::max(std::abs(e.param(QStringLiteral("dx"))), std::abs(e.param(QStringLiteral("dy"))));
        else if (e.type == QLatin1String("inner-glow")) pad += e.param(QStringLiteral("blur")) * 3;
        else if (e.type == QLatin1String("feather")) pad += e.param(QStringLiteral("radius")) * 3;
        else if (e.type == QLatin1String("halftone")) pad += std::max<qreal>(3, e.param(QStringLiteral("dotSize"), 8));
    }
    return pad;
}

QRectF Effects::grownBounds(const QRectF &painted, const QList<Effect> &effects) {
    if (!painted.isValid()) return painted;
    QRectF r = painted;
    const auto copies = copyTransforms(effects, painted);
    for (const QTransform &t : copies) r = r.united(t.mapRect(painted));
    const qreal pad = padding(effects);
    return r.adjusted(-pad, -pad, pad, pad);
}

void Effects::gaussianBlur(QImage &img, qreal sigmaPx) {
    if (!(sigmaPx >= 0.3) || !std::isfinite(sigmaPx) || img.isNull()) return;
    if (img.format() != QImage::Format_ARGB32_Premultiplied && img.format() != OmaColor::PaintFormat) img = OmaColor::toPaintFormat(std::move(img));
    QImage tmp(img.size(), img.format());
    tmp.setDevicePixelRatio(img.devicePixelRatio());
    for (int w : boxesForGauss(sigmaPx, 3)) {
        const int r = (w - 1) / 2;
        if (r <= 0) continue;
        if (img.format() == OmaColor::PaintFormat) { boxBlurFloat(img, tmp, r, false); boxBlurFloat(tmp, img, r, true); }
        else { boxBlurH(img, tmp, r); boxBlurV(tmp, img, r); }
    }
}

void Effects::applyRaster(QImage &layer, const Effect &stored, qreal scale, const BlurFn &blurIn) {
    if (!stored.enabled || layer.isNull() || !std::isfinite(scale)) return;
    const Effect e = bounded(stored);
    // Mask surfaces use RGBA64 to avoid Qt's float-gradient rendering bug.
    // The pixel routines below understand ARGB32 and premultiplied float;
    // convert other formats before tinting/recolouring, preserving precision.
    if (layer.format() != QImage::Format_ARGB32_Premultiplied && layer.format() != OmaColor::PaintFormat)
        layer = OmaColor::toPaintFormat(std::move(layer));
    const BlurFn blur = blurIn ? blurIn : BlurFn([](QImage &img, qreal sigma) { gaussianBlur(img, sigma); });
    const qreal s = std::max<qreal>(scale, 1e-3);
    const QString &t = e.type;
    if (t == QLatin1String("blur")) blur(layer, e.param(QStringLiteral("radius")) * s / 2);
    else if (t == QLatin1String("drop-shadow")) outer(layer, e.color, e.param(QStringLiteral("blur")) * s / 2, e.param(QStringLiteral("dx")) * s, e.param(QStringLiteral("dy")) * s, blur);
    else if (t == QLatin1String("outer-glow")) outer(layer, e.color, e.param(QStringLiteral("blur")) * s / 2, 0, 0, blur);
    else if (t == QLatin1String("inner-shadow")) inner(layer, e.color, e.param(QStringLiteral("blur")) * s / 2, e.param(QStringLiteral("dx")) * s, e.param(QStringLiteral("dy")) * s, blur);
    else if (t == QLatin1String("inner-glow")) inner(layer, e.color, e.param(QStringLiteral("blur")) * s / 2, 0, 0, blur);
    else if (t == QLatin1String("feather")) feather(layer, e.param(QStringLiteral("radius")) * s / 2, blur);
    else if (t == QLatin1String("recolor")) recolor(layer, e.param(QStringLiteral("hue")), e.param(QStringLiteral("saturation"), 100), e.param(QStringLiteral("lightness")));
    else if (t == QLatin1String("grain")) grainEffect(layer, e.param(QStringLiteral("intensity"), 35), e.param(QStringLiteral("contrast"), 50), e.param(QStringLiteral("seed"), 1), patternOrigin(e));
    else if (t == QLatin1String("halftone")) halftoneEffect(layer, e.param(QStringLiteral("dotSize"), 8) * s, e.param(QStringLiteral("angle"), 45), patternOrigin(e));
    else if (t == QLatin1String("mezzotint")) mezzotintEffect(layer, e.param(QStringLiteral("grain"), 3) * s, e.param(QStringLiteral("strength"), 75), patternOrigin(e));
    else if (t == QLatin1String("glass")) glassEffect(layer, e.param(QStringLiteral("distortion"), 8) * s, e.param(QStringLiteral("smoothness"), 10) * s, patternOrigin(e));
}

QString Effects::svgFilterPrimitives(const QList<Effect> &effects) {
    QString out;
    int n = 0;
    QString prev = QStringLiteral("SourceGraphic");
    for (const Effect &e : effects) {
        if (!e.enabled) continue;
        const QString res = QStringLiteral("fx%1").arg(++n);
        const qsizetype start = out.size();
        if (e.type == QLatin1String("blur")) {
            out += QStringLiteral("      <feGaussianBlur in=\"%1\" stdDeviation=\"%2\" result=\"%3\"/>\n").arg(prev, fmt(e.param(QStringLiteral("radius")) / 2), res);
        } else if (e.type == QLatin1String("drop-shadow") || e.type == QLatin1String("outer-glow")) {
            const bool glow = e.type == QLatin1String("outer-glow");
            // SVG 1.1 primitives also work in Illustrator's SVG importer,
            // which can discard the whole object for SVG 2 feDropShadow.
            out += QStringLiteral(
                "      <feGaussianBlur in=\"%1\" stdDeviation=\"%3\" result=\"%2-blur\"/>\n"
                "      <feOffset in=\"%2-blur\" dx=\"%4\" dy=\"%5\" result=\"%2-offset\"/>\n"
                "      <feFlood flood-color=\"%6\" flood-opacity=\"%7\" result=\"%2-flood\"/>\n"
                "      <feComposite in=\"%2-flood\" in2=\"%2-offset\" operator=\"in\" result=\"%2-shadow\"/>\n"
                "      <feMerge result=\"%2\"><feMergeNode in=\"%2-shadow\"/><feMergeNode in=\"%1\"/></feMerge>\n")
                .arg(prev,res,fmt(e.param(QStringLiteral("blur"))/2),fmt(glow?0:e.param(QStringLiteral("dx"))),
                    fmt(glow?0:e.param(QStringLiteral("dy"))),e.color.name(QColor::HexRgb).toUpper(),fmt(e.color.alphaF()));
        } else { --n; continue; }
        if (e.param("svg-srgb",0) != 0) {
            QString primitive = out.mid(start);
            primitive.replace(QStringLiteral(" result="),QStringLiteral(" color-interpolation-filters=\"sRGB\" result="));
            out.truncate(start); out += primitive;
        }
        prev = res;
    }
    return out;
}
