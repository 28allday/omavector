#pragma once
#include "core/renderer.h"
#include "core/pdfblend.h"
#include "core/documentsnapshot.h"

// Owned by the scene-graph node, used and destroyed on its render thread.
// synchronize() is the ONLY access to the editable document and is called
// while Qt blocks the GUI. paint() can then run after that block is released.
class CanvasScene {
public:
    bool synchronize(const Document &, const RenderOptions &, const QStringList &moving,
                     bool smooth, int nodeBudget = 8192, int timeBudgetMs = 4, const QRectF &viewport = {});
    void paint(Painter &);
    QImage image(QSize pixels, qreal dpr);
    QVariantMap stats() const;
private:
    std::unique_ptr<Document> m_document;
    std::unique_ptr<DocumentSnapshot> m_builder;
    quint64 m_copySlices = 0;
    qsizetype m_copiedNodes = 0, m_skippedNodes = 0;
    QRectF m_snapshotViewport;
    QTransform m_snapshotView;
    bool m_culledSnapshot = false;
    int m_inheritedGpuEntries = 0;
    int m_inheritedBoundsEntries = 0;
    bool m_inheritBounds = false;
    const Document *m_source = nullptr; // identity only, never used by paint()
    quint64 m_generation = 0;
    QStringList m_movingIds;
    std::vector<const Node *> m_liveNodes;
    std::vector<Node *> m_copyNodes;
    QSet<QString> m_moving;
    RenderOptions m_options;
    SceneRenderer::BoundsCache m_bounds;
    SceneRenderer::DrawingCache m_drawings;
    QList<SceneRenderer::DrawingCache::Recording> m_recordings;
    PdfBlend::PreviewCache m_preview;
    bool m_smooth = true, m_dropLayers = false, m_initializeCaches = false;
};
