// The Skia Painter implementation wraps CPU images or borrows a Ganesh GPU
// surface. Brushes and pens become Skia paints; the shared document renderer
// creates compositing layers in the painter's own memory domain.
// Compiled to stubs when the tree is built without Skia (skia.pri).
#pragma once
#include "painter.h"

class SkSurface;
class SkImage;
class SkPicture;
class SkPath;
class SkPaint;
class SkiaPainter : public Painter {
public:
    static bool available();          // built with Skia
    // `target` becomes Format_ARGB32_Premultiplied if it is not already;
    // its device pixel ratio scales everything underneath the transform.
    explicit SkiaPainter(QImage &target);
    ~SkiaPainter() override;
#ifdef HAVE_SKIA_VULKAN
    // Borrowed GPU surface; its owner outlives this painter.
    SkiaPainter(SkSurface *surface, qreal dpr);
    bool hasGpuSurfaces() const override;
    bool hasPreciseGpuSurfaces() const override;
    bool supportsRgbBackdropGroups() const override;
    std::unique_ptr<PaintReservation> reserveRgbBackdropPresentation() const override;
    bool drawRgbBackdropGroup(const QRectF &, qreal, RgbGroupBlend,
        const std::function<void(Painter &, ComponentPass)> &) override;
    bool drawIsolated(const QRectF &, qreal, QPainter::CompositionMode, const std::function<void(Painter &)> &) override;
    std::unique_ptr<PaintSurface> makeSurface(QSize pixels, qreal dpr, bool coverage = false) const override;
    void drawSurface(const QPointF &at, const PaintSurface &surface) override;
    bool drawComponentImage(const QRectF &, const QImage &, const QImage &, const QImage &, int) override;
    bool keepsTiles(QSize pixels) const override;
    QBrush cachedTile(const QString &key) override;
    QBrush cacheTile(const QString &key, const PaintSurface &tile) override;
#endif
    void save() override;
    void restore() override;
    QTransform transform() const override;
    void setTransform(const QTransform &t, bool combine) override;
    qreal opacity() const override;
    void setOpacity(qreal o) override;
    void setBlend(QPainter::CompositionMode mode) override;
    void clipRect(const QRectF &r) override;
    bool hasAntialiasedClip() const override;
    void clipPath(const QPainterPath &path) override;
    // Everything this painter keeps on the GPU for a device: cached layers and
    // mesh buffers. They hold references to the context, so the owner must
    // drop them while it is still alive — a thread's own teardown runs too
    // late and takes the driver with it.
    static void clearGpuCaches();
#ifdef HAVE_SKIA_VULKAN
    static void setGpuCacheBudget(quint64 bytes);
    static quint64 gpuCacheBytes();
    static quint64 gpuCacheBudget();
    static quint64 gpuVectorTileHits();
    static quint64 gpuVectorTileBuilds();
#endif
    bool drawCachedLayer(quint64 key) override;
    void cacheLayer(quint64 key, const PaintSurface &surface, const QPointF &at) override;
    void dropCachedLayer(quint64 key) override;
    void dropCachedLayers() override;
    bool hasVectorRecording() const override;
    std::unique_ptr<PaintDrawing> recordDrawing(const QRectF &, const std::function<void(Painter &)> &) override;
    bool drawDrawing(const PaintDrawing &, bool = false, quint64 instance = 0) override;
    bool hasMeshFill() const override;
    bool hasFreeformFill() const override;
    void fillPathWithFreeform(const QPainterPath &, const FreeformGradient &, const QTransform &) override;
    void fillPathWithMesh(const QPainterPath &path, const MeshGradient &mesh, const QTransform &meshToLocal) override;
    bool tryFillPathWithMesh(const QPainterPath &path, const MeshGradient &mesh, const QTransform &meshToLocal,
                             bool conservativeCoverage = false, MeshGradient::CoveragePass pass = MeshGradient::CoveragePass::All) override;
    void fillPath(const QPainterPath &path, const QBrush &brush) override;
    bool tryDrawRect(const QRectF &rect, const QBrush &brush, const QPen &pen) override;
    bool tryFillMarks(const std::vector<Mark> &marks, const QBrush &first, const QBrush &second) override;
    bool tryStrokeLines(const std::vector<QLineF> &lines, const QPen &pen) override;
    void strokePath(const QPainterPath &path, const QPen &pen, const QList<bool> &closedContours = {}) override;
    void drawImage(const QRectF &dest, const QImage &img) override;
    using Painter::drawImage;
    void setAntialias(bool on) override;
    bool antialias() const override;
    void setSmoothImages(bool on) override;
    bool smoothImages() const override;
    QSizeF deviceSize() const override;
    QRectF clipBounds() const override;
    qreal devicePixelRatio() const override;
    std::unique_ptr<Painter> layer(QImage &target) const override;
    void blur(QImage &img, qreal sigmaPx) const override;
    void blurPreview(QImage &img, qreal sigmaPx) const override;
    // The same blur split into `bands` row ranges (0 = chosen from the image).
    // Preview permits bounded, separately parallelized axes for float layers.
    static void blurRows(QImage &img, qreal sigmaPx, int bands, bool preview = false);
private:
#ifdef HAVE_SKIA
    bool composePageTarget(const QImage &, const QRect &, QPainter::CompositionMode) override;
    bool drawPageResult(const QPoint &, const QImage &) override;
#endif
#ifdef HAVE_SKIA_VULKAN
    bool drawFineCoverage(const SkPath &, const SkPaint &);
    bool drawPageLayer(SkImage *, const QRectF &);
    bool drawVectorTiles(SkPicture *, int *navigationLevel = nullptr, int forcedLevel = -10000, QList<QByteArray> *retainedKeys = nullptr);
#endif
    SkiaPainter(); // private recording-canvas constructor
    struct Impl;
    std::unique_ptr<Impl> d;
};
