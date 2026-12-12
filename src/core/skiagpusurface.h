#pragma once
#ifdef HAVE_SKIA_VULKAN
#include "painter.h"
#include "include/core/SkSurface.h"
#include "include/core/SkImage.h"
class GrRecordingContext;
class SkiaGpuSurface final : public PaintSurface {
public:
    // `allocateNs` separates surface allocation from recording, so a frame
    // full of small effect layers can be told apart from an expensive one.
    // `bytes` is the frame's peak of layer bytes alive at once.
    struct FrameStats {
        quint64 passes = 0, effects = 0, bytes = 0, allocateNs = 0;
        // Attempted backend work; completed page classification is transactional
        // and belongs to PdfBlend, including when a page later falls back.
        quint64 rgbBackdropGroups = 0, rgbBackdropAlphaPasses = 0, rgbBackdropF32Surfaces = 0;
    };
    static void beginFrame(quint64 byteLimit);
    static FrameStats frameStats();
    static quint64 remainingFrameBytes();
    static quint64 liveFrameBytes();
    static void reserveSnapshot(quint64 bytes);
    static void trackSnapshot(sk_sp<SkImage>, quint64 bytes);
    static void reclaimSnapshots(GrRecordingContext *, quint64 requiredBytes);
    static void retireLayer(quint64 bytes);
    static void clearSnapshots();
    static std::unique_ptr<PaintReservation> reservePresentation(quint64 bytes);
    SkiaGpuSurface(GrRecordingContext *, QSize, qreal dpr, bool aa, bool smooth, bool precise = false, bool rgbBackdrop = false);
    ~SkiaGpuSurface() override;
    std::unique_ptr<Painter> painter() override;
    void applyEffect(const Effect &, qreal scale) override;
    void applySvgFilter(const SvgFilters::Request &, const QTransform &) override;
    void transferSrgb(bool linearize) override;
    void maskToAlpha(const std::array<float, 4> &, float backdrop = 0, const QList<qreal> &transfer = {}) override;
    bool mapCmyk(const PaintSurface &, const QImage &, int, const std::array<float, 4> *backdrop = nullptr) override;
    bool mapRgb(const QImage &, int edge, const std::array<float, 3> *backdrop = nullptr) override;
    bool knockout(const PaintSurface &, const PaintSurface &, const QPoint &) override;
    static sk_sp<SkShader> rgbShader(sk_sp<SkShader>, const QImage &, int edge, const std::array<float, 3> *backdrop = nullptr, bool linearInput = false, bool precise = false);
    sk_sp<SkImage> snapshot() const;
    void copyComponentBackdrop(sk_sp<SkImage>, const QRect &sourcePixels);
    static sk_sp<SkShader> rgbBackdropShader(sk_sp<SkImage>, const QRect &sourcePixels,
        const SkiaGpuSurface &seeded, const SkiaGpuSurface &alpha, float opacity, Painter::RgbGroupBlend);
    void debugComponentSamples(const QString &, const QTransform &) const override;
    void prepareCommands() override;
    QSizeF logicalSize() const { return QSizeF(size) / dpr; }
private:
    sk_sp<SkSurface> allocate() const;
    quint64 surfaceBytes() const;
    void release(quint64 bytes) const;
    void replace(sk_sp<SkSurface> next);
    void shade(sk_sp<SkShader> shader);
    void blur(qreal sigma);
    void translate(qreal dx, qreal dy);
    void composite(sk_sp<SkImage>, bool destinationIn = false);
    GrRecordingContext *context;
    QSize size;
    qreal dpr;
    bool aa, smooth, precise, rgbBackdrop;
    quint64 serial;               // the frame this surface's bytes were charged to
    bool keepReplaced = false;    // the next replaced surface is still referenced
    quint64 keptBytes = 0;
    sk_sp<SkSurface> surface;
};
#endif
