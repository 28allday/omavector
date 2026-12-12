#pragma once
#include <QColor>
#include <QImage>
#include <QString>
#include <QMutex>
#include <QVariantMap>
#include <functional>
#include <memory>
class Painter;
class CanvasScene;
class QQuickWindow;
class QSGNode;

// Render-thread-owned scene graph resources. Live document access finishes
// in updatePaintNode; detached gesture artwork paints after synchronization.
namespace CanvasSurface {
class Completion;
struct View {
    QString workingSpace;
    bool grayscale = false, gamutWarning = false;
    bool cmyk = false;          // through the press profile (GPU 3D-LUT shader or CPU fallback)
    QString press;              // the press profile in use, so a change re-proofs
    bool operator==(const View &o) const { return workingSpace == o.workingSpace && grayscale == o.grayscale && gamutWarning == o.gamutWarning && cmyk == o.cmyk && press == o.press; }
};
struct Artwork {
    QSize pixels;
    qreal dpr = 1;
    quint64 revision = 0;
    std::function<void(Painter &)> paint;
    std::function<QImage()> cpuImage;
    // Called synchronously. On success the scene owns all painting inputs.
    std::function<bool(CanvasScene &)> detach;
    std::shared_ptr<Completion> completion;
};
// The tool overlays: interface chrome in display colours, drawn every frame
// the tools move. `paint` records them into a GPU texture; `cpuImage` is the
// fallback, prepared only when that is unavailable.
struct Overlays {
    QSize pixels;
    qreal dpr = 1;
    std::function<void(Painter &)> paint;
    std::function<QImage()> cpuImage;
};
struct Stats {
    bool gpuDisplay = false, gpuArtwork = false, gpuOverlays = false;
    quint64 gpuSceneRenders = 0;
    quint64 gpuLayerPasses = 0, gpuEffects = 0;
    double gpuLayerAllocMs = 0;
    quint64 gpuAllocatedBytes = 0, gpuFrameBudget = 0, gpuCacheBytes = 0, gpuCacheBudget = 0, gpuVectorTileHits = 0, gpuVectorTileBuilds = 0;
    QString fallbackReason, overlayFallbackReason;
    quint64 sceneUploads = 0, overlayUploads = 0, cpuTransforms = 0;
    quint64 detachedFrames = 0;
    double detachedPaintMs = 0;
    bool detachedThread = false;
    bool detachedPending = false;
};
struct CompletedFrame { quint64 revision = 0; Stats stats; double brushMs = 0; quint64 brushExpansions = 0; QVariantMap artworkStats; };
// The GUI can request diagnostics while detached painting is still running.
// Only completed values are published, without holding the lock while drawing.
class Completion {
public:
    CompletedFrame read() const { QMutexLocker lock(&m_mutex); return m_frame; }
    void publish(const CompletedFrame &frame) { QMutexLocker lock(&m_mutex); m_frame = frame; }
private:
    mutable QMutex m_mutex;
    CompletedFrame m_frame;
};
QSGNode *update(QSGNode *&old, QQuickWindow *window, const Artwork &artwork,
                const Overlays &overlays, const QColor &background, const QSizeF &size,
                const View &view, Stats &stats);
}
