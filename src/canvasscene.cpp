#include "canvasscene.h"
#include "core/documentsnapshot.h"
#include "color/colorpipeline.h"

bool CanvasScene::synchronize(const Document &source, const RenderOptions &options,
                              const QStringList &moving, bool smooth, int nodeBudget, int timeBudgetMs, const QRectF &viewport) {
    // Only verified whole-object gestures. Isolation, inline text, audits and
    // reference/export painting continue through the synchronous path.
    if (!options.liveGeneration || moving.isEmpty() || source.isolating()
        || options.rootOverride || !options.skipId.isEmpty() || options.audit || options.overrides
        || options.stopAfter || options.stopFlag || options.mapPaint || options.mapColor
        || options.mapImage || options.drawImage) return false;
    const bool cullSnapshot = viewport.isValid() && options.cullToClip && !options.outline
        && !options.overprintPreview && options.boundsCache && options.drawingCache
        && options.drawingCache->supportsLocalChanges() && options.view.isAffine() && options.view.isInvertible()
        && options.drawingCache->estimatedBytes(source.root()) > 8*1024*1024
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_SNAPSHOT_CULLING");
    if (m_source != &source || m_generation != options.liveGeneration || m_movingIds != moving
        || m_culledSnapshot != cullSnapshot
        || (cullSnapshot && (m_snapshotView != options.view || m_snapshotViewport != viewport))) {
        m_liveNodes.clear(); m_copyNodes.clear();
        m_preview.clear(); m_document.reset(); m_builder.reset(); m_recordings.clear();
        m_source = &source; m_generation = options.liveGeneration;
        m_movingIds = moving;
        m_copySlices = 0; m_copiedNodes = 0; m_skippedNodes = 0;
        m_inheritedGpuEntries = 0; m_inheritedBoundsEntries = 0;
        m_culledSnapshot = cullSnapshot; m_snapshotView = options.view; m_snapshotViewport = viewport;
        DocumentSnapshot::SkipNode skipNode;
        if (cullSnapshot) {
            // Only simple leaves with known stroke-aware bounds qualify. Keep
            // all moving descendants even when they start outside the view.
            const QSet<QString> roots(moving.cbegin(), moving.cend());
            skipNode = [roots, view = options.view, visible = viewport.adjusted(-64,-64,64,64),
                        bounds = options.boundsCache, drawings = options.drawingCache](const Node *node) {
                if (!node->children.empty() || node->isContainer() || !drawings->eligible(node)) return false;
                for (const Node *at = node; at; at = at->parent) if (roots.contains(at->id)) return false;
                const auto *local = bounds->find(node);
                if (!local || !local->isValid()) return false;
                const auto world = node->worldTransform();
                if (!world.isAffine()) return false;
                const auto screen = (world * view).mapRect(*local);
                if (!std::isfinite(screen.x()) || !std::isfinite(screen.y())
                    || !std::isfinite(screen.width()) || !std::isfinite(screen.height())) return false;
                return !screen.intersects(visible);
            };
        }
        m_bounds.clear(); m_inheritBounds = options.boundsCache != nullptr;
        // Copy local bounds in the same bounded slices as their nodes. A
        // transform changes ancestor bounds, which paint() invalidates below;
        // the leaf's own local geometry remains unchanged through a gesture.
        m_builder = std::make_unique<DocumentSnapshot>(source, DocumentSnapshot::Edit{},
            [this, bounds = options.boundsCache](const Node *original, Node *copy) {
                if (bounds) m_bounds.inheritNode(*bounds, original, copy);
            }, std::move(skipNode));
    }
    if (m_builder) {
        // The generation proves that only the listed transforms can change
        // between slices. Never step a builder after any other source edit.
        ++m_copySlices;
        if (m_builder->step(nodeBudget, timeBudgetMs)) {
            if (m_builder->error().isEmpty()) {
                m_copiedNodes = m_builder->copiedNodes(); m_skippedNodes = m_builder->skippedNodes();
                m_document = m_builder->take();
                m_inheritedBoundsEntries = m_bounds.size();
                if (options.drawingCache) m_recordings = options.drawingCache->recordings();
                // Keep unchanged ranges, including their immutable GPU tile
                // identities. A skipped child can shift subsequent indices,
                // so compare the exact ordered members before transplanting.
                if (m_skippedNodes) {
                    QSet<QString> ids;
                    for (const auto &entry : m_recordings) if (entry.first >= 0) ids.insert(entry.id);
                    const auto names = ids.values();
                    QHash<QString,const Node *> originals, copies;
                    for (const auto *node : source.findMany(names)) originals.insert(node->id,node);
                    for (const auto *node : std::as_const(*m_document).findMany(names)) copies.insert(node->id,node);
                    m_recordings.removeIf([&](const auto &entry) {
                        if (entry.first < 0) return false;
                        const auto *original = originals.value(entry.id), *copy = copies.value(entry.id);
                        if (!original || !copy || entry.end > original->childCount() || entry.end > copy->childCount()) return true;
                        for (int i=entry.first; i<entry.end; ++i)
                            if (original->child(i)->id != copy->child(i)->id) return true;
                        return false;
                    });
                }
                m_inheritedGpuEntries = options.pdfPreview ? m_preview.inheritGpu(*options.pdfPreview, source, *m_document) : 0;
                m_initializeCaches = true;
                // The existing layers belong to this same verified gesture.
                // Dropping them here would invalidate the inherited handles.
                m_dropLayers = m_inheritedGpuEntries == 0;
            }
            m_builder.reset(); // errors are not retried during this gesture
        }
    }
    if (!m_document) return false;
    if (m_liveNodes.empty()) { m_liveNodes = source.findMany(moving); m_copyNodes = m_document->findMany(moving); }
    if (m_liveNodes.size() != size_t(moving.size()) || m_copyNodes.size() != m_liveNodes.size()) {
        m_preview.clear(); m_document.reset(); return false;
    }
    // These pointers remain valid only within this verified transform
    // generation. They are discarded before a new generation is accessed and
    // are NEVER read by paint(), after Qt releases the GUI thread.
    for (size_t i = 0; i < m_liveNodes.size(); ++i) m_copyNodes[i]->transform = m_liveNodes[i]->transform;
    m_movingIds = moving;
    m_moving = options.liveMoving ? *options.liveMoving : QSet<QString>();
    m_options = options;
    // Replace every borrowed pointer, including caches and gesture lists.
    m_options.audit = nullptr;
    m_options.doc = m_document.get();
    m_options.clips = &m_document->clips; m_options.patterns = &m_document->patterns;
    m_options.boundsCache = &m_bounds;
    m_options.drawingCache = options.drawingCache ? &m_drawings : nullptr;
    m_options.pdfPreview = &m_preview;
    m_options.pdfTransformRoots = &m_movingIds; m_options.liveMoving = &m_moving;
    m_smooth = smooth;
    return true;
}

void CanvasScene::paint(Painter &p) {
    // Registration only reads the completed private tree. Do its full walk
    // after Qt releases the GUI, too, rather than on the final copying slice.
    if (m_initializeCaches) {
        if (!m_inheritBounds) m_bounds.reset(*m_document);
        m_drawings.reset(*m_document);
        m_drawings.restore(*m_document, m_recordings); m_recordings.clear();
        m_initializeCaches = false;
    }
    // These are the private snapshot's nodes, resolved during synchronization.
    // Never resolve against or read from the editable source on this thread.
    const std::vector<const Node *> nodes(m_copyNodes.begin(), m_copyNodes.end());
    m_bounds.invalidateAncestorNodes(nodes);
    m_drawings.invalidateAncestorNodes(nodes);
    m_preview.retainGpuTransformNodes(nodes);
    if (m_dropLayers) { p.dropCachedLayers(); m_dropLayers = false; }
    p.setAntialias(m_smooth); p.setSmoothImages(m_smooth);
    SceneRenderer::render(p, *m_document, m_options);
}

QImage CanvasScene::image(QSize pixels, qreal dpr) {
    QImage result(pixels, OmaColor::PaintFormat);
    result.setDevicePixelRatio(dpr); result.fill(Qt::transparent);
    if (!result.isNull()) { auto p = SceneRenderer::makePainter(result, SceneRenderer::Engine::Skia); paint(*p); }
    result.setColorSpace(OmaColor::iccSpace(OmaColor::linearSpace(m_document->colorProfile)));
    return result;
}

QVariantMap CanvasScene::stats() const {
    return {{"snapshotCopiedNodes", qlonglong(m_copiedNodes)}, {"snapshotSkippedNodes", qlonglong(m_skippedNodes)}, {"pdfGpuInheritedEntries", m_inheritedGpuEntries}, {"inheritedBoundsEntries", m_inheritedBoundsEntries}, {"snapshotSlices", qulonglong(m_copySlices)}, {"pdfPreviewHits", qulonglong(m_preview.hits())}, {"pdfPreviewRenders", qulonglong(m_preview.renders())},
            {"pdfGpuGroups", qulonglong(m_preview.gpuGroups())}, {"pdfGpuPatches", qulonglong(m_preview.gpuPatches())}, {"pdfGpuCacheHits", qulonglong(m_preview.gpuHits())}, {"pdfGpuRefinements", qulonglong(m_preview.gpuRefinements())},
            {"pdfGpuMasks", qulonglong(m_preview.gpuMasks())}, {"pdfCpuMasks", qulonglong(m_preview.cpuMasks())},
            {"boundsCacheEntries", m_bounds.size()}, {"vectorCacheEntries", m_drawings.size()},
            {"vectorCacheBytes", m_drawings.bytes()}, {"vectorCacheHits", qulonglong(m_drawings.hits())}};
}
