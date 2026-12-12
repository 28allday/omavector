#include <stdexcept>
#include <atomic>
#include "color/colorpipeline.h"
#include "canvasitem.h"
#include "core/colorproof.h"
#include "core/printcolor.h"
#include "core/pdfblend.h"
#include <QQuickWindow>
#include <QElapsedTimer>
#include "core/textlayout.h"
#include "core/effects.h"
#include "core/geometry.h"
#include "core/commands.h"
#include "core/renderer.h"
#include "core/brushes.h"
#include "overlaypainter.h"
#include "canvasscene.h"
#include <QCursor>
#include <QClipboard>
#include <QDateTime>
#include <QJsonDocument>
#include <QGuiApplication>
#include <QFileInfo>
#include <QHoverEvent>
#include <QMouseEvent>
#include <QTabletEvent>
#include <QPointingDevice>
#include <QPainter>
#include <QPainterPathStroker>
#include <QSet>
#include <QScopedValueRollback>
#include <QWheelEvent>
#include <QtMath>

namespace { constexpr qreal kSmoothRadius = 12.0; }   // the smooth tool's reach, in screen pixels
#include <cmath>
#include <limits>

namespace {
// One monotonic clock for the whole canvas, so stamps taken on the GUI thread
// and the render thread can be compared.
QElapsedTimer &frameClock() { static QElapsedTimer clock = [] { QElapsedTimer t; t.start(); return t; }(); return clock; }
PathData pointToolPath(const Node *n) {
    if (n->type == NodeType::Path) return n->path;
    PathData path = PathData::fromPainterPath(n->localPath());
    const bool closed = n->type == NodeType::Rect || (n->type == NodeType::Ellipse && (!n->isArc() || n->arcKind != QLatin1String("arc")));
    if (closed) for (SubPath &sub : path.subs) {
        if (!sub.closed && sub.anchors.size() > 1 && QLineF(sub.anchors.first().p, sub.anchors.last().p).length() < 1e-6) {
            sub.anchors.first().in = sub.anchors.last().in; sub.anchors.removeLast();
        }
        sub.closed = true;
    }
    return path;
}
bool isPointTool(const QString &tool) {
    return tool == QLatin1String("addanchor") || tool == QLatin1String("deleteanchor") || tool == QLatin1String("anchorconvert") || tool == QLatin1String("scissors");
}
bool isGridOrArc(const QString &tool) {
    return tool == QLatin1String("arc") || tool == QLatin1String("rectgrid") || tool == QLatin1String("polargrid");
}
constexpr qreal kHandle = 7;       // view px
constexpr qreal kAnchor = 6;
constexpr qreal kHitTol = 4;       // view px
constexpr qreal kRotateZone = 16;
constexpr qreal kDragThreshold = 4;
constexpr qreal kSnapTol = 6;      // view px: smart guides and guide snapping
}

VectorCanvas::VectorCanvas(QQuickItem *parent) : QQuickItem(parent) {
    setAcceptedMouseButtons(Qt::AllButtons);
    setAcceptHoverEvents(true);
    setAntialiasing(true);
    setFlag(ItemHasContents);
    setFlag(ItemAcceptsInputMethod);
    setClip(true);
    m_pdfPreview.setAsynchronous(true);
    m_pdfBackgroundTimer.setSingleShot(true); m_pdfBackgroundTimer.setInterval(16);
    connect(&m_pdfBackgroundTimer,&QTimer::timeout,this,[this]{m_pdfRefine=true;update();});
    m_pdfNavigationTimer.setSingleShot(true);
    m_pdfNavigationTimer.setInterval(180);
    connect(&m_pdfNavigationTimer, &QTimer::timeout, this, [this] {
        m_pdfNavigating = false; m_pdfRefine = true; update();
    });
    connect(this, &VectorCanvas::viewChanged, this, &VectorCanvas::saveSessionView);
    connect(this, &QQuickItem::visibleChanged, this, [this] { requestInitialFit(); update(); });
    connect(this, &VectorCanvas::styleChanged, this, [this] { clearOutlineDrawing(); m_localNodeChanges.clear(); m_committedTransforms.clear(); m_committedTranslation.reset(); m_pdfTransformOnly = false; m_sceneDirty = true; update(); });
    connect(this, &VectorCanvas::anchorsChanged, this, [this] { m_anchorIndexDirty = true; ++m_anchorGen; });
}

void VectorCanvas::setBackend(Backend *b) {
    if (b == m_backend) return;
    if (penActive()) cancelPen();
    if (interacting()) cancelInteraction();
    if (m_backend) disconnect(m_backend, nullptr, this, nullptr);
    m_backend = b; clearOutlineDrawing();
    ++m_reportSequence; m_auditRequested = false; m_performanceReport.clear(); emit performanceReportChanged();
    m_localNodeChanges.clear(); m_committedTransforms.clear(); m_committedTranslation.reset(); m_pdfTransformOnly = false; m_sceneDirty = true; m_frame = {}; m_recycledFrame = {}; m_displayFrame = {};
    if (b) {
        connect(b, &Backend::sceneChanged, this, [this] {
            m_localNodeChanges.clear();
            const auto committed=m_backend->committedTransformIds();
            // Repeated keyboard moves may reuse a fractional page image while
            // input continues. Start the settling timer on the GUI thread so
            // the last move also gets a fresh raster phase after input stops.
            if (!committed.isEmpty() && m_backend->committedTranslation()) beginPdfNavigation();
            if (m_outlineDrawing) {
                const auto translation=m_backend->committedTranslation();
                if (translation && committed == m_outlineIds && m_backend->selectedIds() == m_outlineIds)
                    m_outlineOffset += *translation;
                else clearOutlineDrawing();
            }
            if(!committed.isEmpty() && (!m_sceneDirty || m_pdfTransformOnly || !m_committedTransforms.isEmpty())) {
                const auto translation = m_backend->committedTranslation();
                if(m_committedTransforms.isEmpty()) {
                    m_committedTransforms=committed; m_committedTranslation=translation;
                } else {
                    if (m_committedTransforms == committed) {
                        if (m_committedTranslation && translation) *m_committedTranslation += *translation;
                        else m_committedTranslation.reset();
                    } else {
                        m_committedTranslation.reset();
                        QSet<QString> ids(m_committedTransforms.cbegin(),m_committedTransforms.cend());
                        for(const auto &id:committed) ids.insert(id);
                        m_committedTransforms=ids.values();
                    }
                }
            } else { m_committedTransforms.clear(); m_committedTranslation.reset(); }
            m_pdfTransformOnly = m_backend->transformSceneChange() && (!m_sceneDirty || m_pdfTransformOnly);
            m_sceneDirty = true; m_snapDirty = true; update();
            // Shape Builder regions were cut from the artwork as it was: an
            // undo or any other edit under them means cutting them again,
            // once the change that is being made has finished.
            if (!m_shapeRegionsQueued && m_backend->tool() == QLatin1String("shapebuilder") && m_backend->shapeRegionCount() > 0) {
                m_shapeRegionsQueued = true;
                QMetaObject::invokeMethod(this, [this] {
                    m_shapeRegionsQueued = false;
                    if (!m_backend || m_backend->tool() != QLatin1String("shapebuilder") || m_mode == Mode::ShapeBuild) return;
                    const QString said = m_backend->statusMessage();
                    m_backend->beginShapeBuilder(); m_backend->setStatus(said);
                    m_shapeHover = -1; update();
                }, Qt::QueuedConnection);
            }
        });
        connect(b, &Backend::viewChanged, this, [this] { clearOutlineDrawing(); m_localNodeChanges.clear(); m_committedTransforms.clear(); m_committedTranslation.reset(); m_pdfTransformOnly = false; m_sceneDirty = true; m_snapDirty = true; update(); });
        connect(b, &Backend::overlaysChanged, this, [this] { update(); });
        connect(b, &Backend::unitsChanged, this, &VectorCanvas::rulerChanged);
        connect(b, &Backend::guidesChanged, this, [this] { m_snapDirty = true; emit guidesChanged(); update(); });
        connect(b, &Backend::selectionChanged, this, [this] {
            if (m_outlineDrawing && m_backend->selectedIds() != m_outlineIds) clearOutlineDrawing();
            m_snapDirty = true;
            // Anchors of paths that left the selection go with them, the
            // path last clicked included.
            QSet<QString> keep;
            if (!m_anchors.isEmpty() || !m_anchorNode.isEmpty())
                for (const Node *n : nodePaths(false)) keep.insert(n->id);
            bool changed = false;
            for (int i = m_anchors.size() - 1; i >= 0; --i) if (!keep.contains(m_anchors[i].node)) { m_anchors.removeAt(i); changed = true; }
            if (!m_anchorNode.isEmpty() && !keep.contains(m_anchorNode)) { m_anchorNode.clear(); changed = true; }
            if (changed) emit anchorsChanged();
            update();
        });
        connect(b, &Backend::interactionCancelRequested, this, [this] {
            if (m_ownUndo || !m_backend) return;
            // A path being drawn gives up its last anchor to Undo (Redo has
            // nothing to give back); a drag in progress is dropped. Either
            // way the key is spent here and the history is left alone.
            if (penActive()) { if (m_backend->historyRequest() < 0) penDeleteLast(); m_backend->consumeHistoryRequest(); return; }
            if (interacting()) { cancelInteraction(); if (m_backend) m_backend->consumeHistoryRequest(); }
        });
        connect(b, &Backend::toolChanged, this, [this] { m_blendFirstId.clear(); m_blendHoverId.clear(); clearOutlineDrawing(); if (penActive()) finishPen(); else if (m_mode == Mode::ConvertAnchor) cancelInteraction(); clearAnchors(); updateCursor(); update(); });
        connect(b, &Backend::documentAboutToChange, this, [this] {
            clearOutlineDrawing();
            m_blendFirstId.clear(); m_blendHoverId.clear();
            if (penActive()) finishPen(); else if (interacting()) cancelInteraction();
            ++m_reportSequence; m_auditRequested = false; m_performanceReport.clear(); emit performanceReportChanged();
            saveSessionView();
            clearAnchors(); setEditingTextId({});
        });
        connect(b, &Backend::activeDocumentChanged, this, [this] {
            restoreSessionView();
        });
        connect(b, &Backend::documentChanged, this, [this] {
            // Undo index/clean-state notifications follow the verified transform
            // notification. They change the title/history, not native artwork.
            // Document adoption and visual settings also emit scene/view changes,
            // which clear the pending transform proof independently.
            if(!m_committedTransforms.isEmpty() && m_drawingCache.supportsLocalChanges()) {update();return;}
            m_localNodeChanges.clear();m_committedTransforms.clear(); m_committedTranslation.reset();m_pdfTransformOnly=false;m_sceneDirty=true;update();
        });
        connect(b, &Backend::structureChanged, this, [this] { requestInitialFit(); update(); });
    }
    restoreSessionView();
    emit backendChanged();
    updateCursor();
    update();
}

void VectorCanvas::setSessionViewKey(const QString &key) {
    if (key == m_sessionViewKey) return;
    m_sessionViewKey = key; restoreSessionView(); emit backendChanged();
}
void VectorCanvas::saveSessionView() {
    if (m_backend) m_backend->setDocumentUiState(m_sessionViewKey, QVariantMap{{"zoom", m_zoom}, {"panX", m_pan.x()}, {"panY", m_pan.y()}, {"rotation", m_rotation}, {"fitted", m_fitted}});
}
void VectorCanvas::restoreSessionView() {
    if (!m_backend) return;
    const auto view = m_backend->documentUiState(m_sessionViewKey).toMap();
    const qreal zoom = view.value("zoom", 1).toDouble(), x = view.value("panX", 0).toDouble(), y = view.value("panY", 0).toDouble();
    m_fitted = view.value("fitted").toBool() && std::isfinite(zoom) && zoom >= .02 && zoom <= 256 && std::isfinite(x) && std::isfinite(y) && std::abs(x) < 1e9 && std::abs(y) < 1e9;
    m_zoom = m_fitted ? zoom : 1; m_pan = m_fitted ? QPointF(x, y) : QPointF(); m_snapDirty = true;
    const qreal rot = view.value("rotation", 0).toDouble();
    m_rotation = m_fitted && std::isfinite(rot) && std::abs(rot) <= 180 ? rot : 0;
    requestInitialFit();
    emit viewChanged(); update();
}

void VectorCanvas::requestInitialFit() {
    if (m_fitted || !m_backend || width() <= 0 || height() <= 0) return;
    // Standalone canvases used by document tools have no deferred QML layout.
    if (!window()) { fitArtboard(0); return; }
    if (m_initialFitQueued) return;
    m_initialFitQueued = true;
    QMetaObject::invokeMethod(this, [this] {
        m_initialFitQueued = false;
        // Hidden workspaces have provisional geometry. Fit only after their
        // first visible layout, while preserving every restored or edited view.
        if (!m_fitted && m_backend && isVisible() && width() > 0 && height() > 0)
            fitArtboard(0);
    }, Qt::QueuedConnection);
}

void VectorCanvas::setSpaceHeld(bool s) { if (s == m_space) return; m_space = s; emit spaceHeldChanged(); updateCursor(); }

void VectorCanvas::setMode(Mode m) {
    if (m == m_mode) return;
    m_mode = m;
    if (m == Mode::None) { m_snapLines.clear(); m_snapGaps.clear(); }
    emit interactingChanged();
}

void VectorCanvas::geometryChange(const QRectF &n, const QRectF &o) {
    QQuickItem::geometryChange(n, o);
    requestInitialFit();
    update();
}

// ── view ────────────────────────────────────────────────────────────────

void VectorCanvas::beginPdfNavigation() {
    m_pdfNavigating = true;
    m_pdfNavigationTimer.start();
}

void VectorCanvas::zoomAt(qreal z, const QPointF &v) {
    beginPdfNavigation();
    z = std::clamp<qreal>(z, 0.02, 256);
    const QPointF d = viewToDoc(v);
    m_zoom = z; m_fitted = true;
    m_pan += v - docToView(d);   // the point under the pointer stays put, whatever the turn
    m_snapDirty = true;
    emit viewChanged();
    update();
}
void VectorCanvas::setRotation(qreal degrees) {
    if (!std::isfinite(degrees)) return;
    degrees = std::fmod(degrees, 360.0);
    if (degrees > 180) degrees -= 360; else if (degrees <= -180) degrees += 360;
    if (std::abs(degrees) < 1e-9) degrees = 0;
    if (degrees == m_rotation) return;
    beginPdfNavigation();
    // Turn about the middle of the view: what was in the centre stays there.
    const QPointF centre(width() / 2, height() / 2);
    const QPointF d = viewToDoc(centre);
    m_rotation = degrees; m_fitted = true;
    m_pan += centre - docToView(d);
    m_snapDirty = true;
    emit viewChanged();
    update();
}
void VectorCanvas::zoomTo(qreal z) { zoomAt(z, QPointF(width() / 2, height() / 2)); }
void VectorCanvas::zoomIn() { zoomTo(m_zoom * 1.25); }
void VectorCanvas::zoomOut() { zoomTo(m_zoom / 1.25); }
void VectorCanvas::zoom100() { zoomTo(1.0); }

void VectorCanvas::fitRect(const QRectF &r, qreal margin) {
    if (r.isEmpty() || width() <= 0 || height() <= 0) return;
    const qreal z = std::min((width() - margin * 2) / r.width(), (height() - margin * 2) / r.height());
    m_zoom = std::clamp<qreal>(z, 0.02, 256);
    m_pan = QPointF();
    m_pan = QPointF(width() / 2, height() / 2) - docToView(r.center());
    m_fitted = true;
    m_snapDirty = true;
    emit viewChanged();
    update();
}

void VectorCanvas::fitArtboard(int index) {
    if (!m_backend) return;
    const auto &abs = m_backend->document()->artboards;
    if (abs.isEmpty()) { fitAll(); return; }
    if (index < 0) { index = m_backend->document()->artboardAt(viewToDoc(QPointF(width() / 2, height() / 2))); if (index < 0) index = 0; }
    fitRect(abs[std::clamp(index, 0, int(abs.size()) - 1)].rect, 48);
}
void VectorCanvas::fitAll() { if (m_backend) fitRect(m_backend->document()->artboardsBounds(), 48); }
void VectorCanvas::fitSelection() { if (m_backend && m_backend->selectedCount()) fitRect(m_backend->selectionBounds(), 80); }
void VectorCanvas::panBy(qreal dx, qreal dy) { beginPdfNavigation(); m_fitted = true; m_pan += QPointF(dx, dy); emit viewChanged(); update(); }

// ── snapping ────────────────────────────────────────────────────────────

void VectorCanvas::buildSnapper(const QSet<QString> &exclude) {
    if (!m_backend) return;
    const bool smart = m_backend->smartGuides(), guides = m_backend->snapToGuides();
    m_snapper.tolerance = (smart || guides) ? kSnapTol / m_zoom : 0;
    m_snapper.gridEnabled = m_backend->snapToGrid();
    m_snapper.gridSize = m_backend->gridSize();
    m_snapper.gridKind = m_backend->gridKind() == QLatin1String("iso") ? 1 : m_backend->gridKind() == QLatin1String("polar") ? 2 : 0;
    if (m_backend->perspectiveActive()) { m_snapper.gridKind=3; m_snapper.perspective=m_backend->perspectiveGrid(); }
    m_snapper.gridAngle = m_backend->gridAngle();
    m_snapper.gridDivisions = m_backend->gridDivisions();
    m_snapper.gridCenter = m_backend->gridCenter();
    QSet<QString> ex = exclude;
    // Excluding a node excludes its subtree (the snapper walks parents), so
    // listing the selection is enough.
    m_snapper.build(*m_backend->document(), ex, guides, smart, smart);
    m_snapDirty = false;
}

void VectorCanvas::buildGuideSnapper() {
    if (!m_backend) return;
    // A guide being placed snaps to artwork and artboards, never to guides.
    m_guideSnapper.tolerance = m_backend->smartGuides() ? kSnapTol / m_zoom : 0;
    m_guideSnapper.gridEnabled = m_backend->snapToGrid();
    m_guideSnapper.gridSize = m_backend->gridSize();
    m_guideSnapper.gridKind = 0;   // a guide is a straight line: it lands on the rectangular spacing whatever the grid kind
    m_guideSnapper.build(*m_backend->document(), {}, false, m_backend->smartGuides(), true);
}

qreal VectorCanvas::snapGuidePos(qreal pos, bool horizontal) {
    QList<SnapLine> lines;
    const QPointF p = m_guideSnapper.snapPoint(horizontal ? QPointF(1e9, pos) : QPointF(pos, 1e9), &lines);
    qreal out = horizontal ? p.y() : p.x();
    bool hit = false;
    for (const SnapLine &l : lines) if (l.horizontal == horizontal) hit = true;
    if (!hit && !m_guideSnapper.gridEnabled) { const qreal prec = m_zoom >= 8 ? 10 : 1; out = std::round(out * prec) / prec; }
    return out;
}

QPointF VectorCanvas::snap(const QPointF &d, bool force) {
    if (!m_backend) return d;
    m_snapLines.clear();
    m_snapGaps.clear();
    return m_snapper.snapPoint(d, &m_snapLines, force);
}

QPointF VectorCanvas::snapFrom(const QPointF &from, const QPointF &d) {
    if (!m_backend) return d;
    m_snapLines.clear();
    m_snapGaps.clear();
    return m_snapper.snapFrom(from, d, &m_snapLines);
}

QVariantList VectorCanvas::snapLines() const {
    QVariantList out;
    for (const SnapLine &l : m_snapLines) out << l.horizontal << l.pos;
    return out;
}

int VectorCanvas::guideAt(const QPointF &v, bool includeLocked) const {
    if (!m_backend) return -1;
    const Document &doc = *m_backend->document();
    if (!doc.guidesVisible || (doc.guidesLocked && !includeLocked)) return -1;
    for (int i = doc.guides.size() - 1; i >= 0; --i) {
        const Guide &g = doc.guides[i];
        if (g.locked && !includeLocked) continue;
        const qreal at = g.horizontal ? docToView(QPointF(0, g.pos)).y() : docToView(QPointF(g.pos, 0)).x();
        if (std::abs(at - (g.horizontal ? v.y() : v.x())) <= kHitTol) return i;
    }
    return -1;
}

void VectorCanvas::guideDragBegin(bool horizontal) {
    if (!m_backend) return;
    if (penActive()) finishPen();
    if (m_backend->editing()) m_backend->cancelEdit();
    buildGuideSnapper();
    m_newGuideH = horizontal;
    m_newGuideInside = false;
    m_newGuidePos = 0;
    setMode(Mode::NewGuide);
    update();
}

void VectorCanvas::guideDragMove(const QPointF &v) {
    if (m_mode != Mode::NewGuide) return;
    const QPointF d = viewToDoc(v);
    m_newGuidePos = snapGuidePos(m_newGuideH ? d.y() : d.x(), m_newGuideH);
    m_newGuideInside = boundingRect().contains(v);
    m_pointer = d;
    emit pointerChanged();
    update();
}

void VectorCanvas::guideDragEnd(const QPointF &v) {
    if (m_mode != Mode::NewGuide) return;
    guideDragMove(v);
    const bool inside = m_newGuideInside;
    setMode(Mode::None);
    if (inside) m_backend->addGuide(m_newGuideH, m_newGuidePos);
    update();
}

void VectorCanvas::addGuideAtView(bool horizontal, const QPointF &v) {
    if (!m_backend) return;
    buildGuideSnapper();
    const QPointF d = viewToDoc(v);
    m_backend->addGuide(horizontal, snapGuidePos(horizontal ? d.y() : d.x(), horizontal));
}

QRectF VectorCanvas::selectionViewRect() const {
    if (!m_backend) return {};
    const QRectF b = m_backend->selectionBounds();
    return b.isNull() ? QRectF() : viewTransform().mapRect(b);
}

// ── handles ─────────────────────────────────────────────────────────────

// Handles sit at the document-space corners and edge midpoints of the
// selection bounds, mapped through the (possibly turned) view: the gestures
// read the handle index against those same document-space bounds.
QRectF VectorCanvas::handleRect(int i, const QRectF &docBounds) const {
    static const qreal fx[8] = {0, 0.5, 1, 1, 1, 0.5, 0, 0};
    static const qreal fy[8] = {0, 0, 0, 0.5, 1, 1, 1, 0.5};
    const QPointF c = viewTransform().map(QPointF(docBounds.x() + docBounds.width() * fx[i], docBounds.y() + docBounds.height() * fy[i]));
    return QRectF(c.x() - kHandle / 2, c.y() - kHandle / 2, kHandle, kHandle);
}

int VectorCanvas::handleAt(const QPointF &v) const {
    if (!m_backend) return -1;
    const QRectF b = m_backend->selectionBounds();
    if (b.isNull()) return -1;
    for (int i = 0; i < 8; ++i) if (handleRect(i, b).adjusted(-2, -2, 2, 2).contains(v)) return i;
    // Rotate zones sit just outside each corner, outside in document space.
    bool invertible = false;
    const QTransform toDoc = viewTransform().inverted(&invertible);
    if (!invertible) return -1;
    const QPointF doc = toDoc.map(v);
    const QPointF corners[4] = {b.topLeft(), b.topRight(), b.bottomRight(), b.bottomLeft()};
    for (int i = 0; i < 4; ++i) {
        const QPointF d = doc - corners[i];
        const bool outside = (i == 0 && d.x() < 0 && d.y() < 0) || (i == 1 && d.x() > 0 && d.y() < 0) || (i == 2 && d.x() > 0 && d.y() > 0) || (i == 3 && d.x() < 0 && d.y() > 0);
        if (outside && QLineF(viewTransform().map(corners[i]), v).length() < kRotateZone) return 8 + i;
    }
    return -1;
}

qreal VectorCanvas::pathViewDistance(const Node *n, const QPointF &v, int *sub, int *idx, qreal *t) const {
    // The nearest point in the path's own space, measured on screen: the
    // node's world scale and the view both count toward the pixel tolerance.
    bool invertible = false;
    const QTransform toView = n->worldTransform() * viewTransform(), toLocal = toView.inverted(&invertible);
    if (!invertible) return std::numeric_limits<qreal>::infinity();
    *sub = *idx = -1; *t = 0;
    Geometry::nearestOnPath(n->path, toLocal.map(v), sub, idx, t);
    if (*sub < 0 || *sub >= n->path.subs.size() || *idx < 0 || *idx >= n->path.subs[*sub].anchors.size()) return std::numeric_limits<qreal>::infinity();
    QPointF cubic[4];
    const QPointF local = n->path.segment(*sub, *idx, cubic) ? PathData::cubicAt(cubic, *t) : n->path.subs[*sub].anchors[*idx].p;
    return QLineF(toView.map(local), v).length();
}

Node *VectorCanvas::anchorNode() const { return m_backend && !m_anchorNode.isEmpty() ? m_backend->document()->find(m_anchorNode) : nullptr; }

std::vector<Node *> VectorCanvas::nodePaths(bool withAnchorNode) const {
    std::vector<Node *> out;
    if (!m_backend) return out;
    QSet<QString> seen;
    const auto add = [&](Node *n) { if (n && n->type == NodeType::Path && !n->isLivePaintFace() && !seen.contains(n->id)) { seen.insert(n->id); out.push_back(n); } };
    for (Node *n : m_backend->selectedNodes()) {
        if (n->type == NodeType::Path) add(n);
        else if (!n->isUse()) { std::vector<Node *> all; n->collect(all); for (Node *c : all) add(c); }
    }
    if (withAnchorNode) add(anchorNode());
    return out;
}

bool VectorCanvas::anchorAt(const QPointF &v, QString *node, int *sub, int *idx) const {
    // The path last clicked wins a tie, so its anchors stay reachable
    // where two paths cross.
    std::vector<Node *> paths = nodePaths();
    if (Node *primary = anchorNode()) { auto it = std::find(paths.begin(), paths.end(), primary); if (it != paths.end()) std::rotate(paths.begin(), it, it + 1); }
    for (const Node *n : paths) {
        const QTransform t = n->worldTransform() * viewTransform();
        for (int s = 0; s < n->path.subs.size(); ++s)
            for (int i = 0; i < n->path.subs[s].anchors.size(); ++i)
                if (QLineF(t.map(n->path.subs[s].anchors[i].p), v).length() <= kAnchor) { *node = n->id; *sub = s; *idx = i; return true; }
    }
    return false;
}

bool VectorCanvas::handleOfAnchorAt(const QPointF &v, QString *node, int *sub, int *idx, bool *isIn) const {
    if (!m_backend || m_anchors.isEmpty()) return false;
    // Resolve each path once for this hit-test, without retaining node pointers
    // across edits. The anchor list still determines which overlapping handle wins.
    QHash<QString, const Node *> paths;
    for (const AnchorRef &r : m_anchors) paths.insert(r.node, nullptr);
    for (const Node *n : m_backend->document()->findMany(paths.keys())) paths[n->id] = n;
    for (const AnchorRef &r : m_anchors) {
        const Node *n = paths.value(r.node);
        if (!n || n->type != NodeType::Path || r.sub >= n->path.subs.size() || r.idx >= n->path.subs[r.sub].anchors.size()) continue;
        const QTransform t = n->worldTransform() * viewTransform();
        const Anchor &a = n->path.subs[r.sub].anchors[r.idx];
        if (a.hasIn() && QLineF(t.map(a.in), v).length() <= kAnchor) { *node = r.node; *sub = r.sub; *idx = r.idx; *isIn = true; return true; }
        if (a.hasOut() && QLineF(t.map(a.out), v).length() <= kAnchor) { *node = r.node; *sub = r.sub; *idx = r.idx; *isIn = false; return true; }
    }
    return false;
}

const VectorCanvas::AnchorIndex &VectorCanvas::anchorIndex() const {
    if (m_anchorIndexDirty) {
        m_anchorIndex.clear();
        for (const AnchorRef &r : m_anchors) {
            if (r.sub >= 0 && r.idx >= 0)
                m_anchorIndex[r.node].insert((quint64(quint32(r.sub)) << 32) | quint32(r.idx));
        }
        m_anchorIndexDirty = false;
    }
    return m_anchorIndex;
}

void VectorCanvas::snapshotAnchorNodes(bool singleNode) {
    m_anchorBefore.clear(); m_dragStartPath.clear();
    m_anchorDragNodes.clear(); m_anchorDragIds.clear();
    m_anchorTransformOnly = false; m_anchorDragDelta = {};
    if (singleNode) {
        if (Node *n = anchorNode()) {
            m_anchorBefore.insert(n->id, n->props());
            m_dragStartPath.insert(n->id, n->path);
        }
        return;
    }
    QHash<QString, QList<std::pair<int, int>>> byNode;
    QHash<QString, QSet<quint64>> seenByNode;
    QStringList order;
    for (const AnchorRef &r : m_anchors) {
        if (r.node.isEmpty()) continue;
        if (!byNode.contains(r.node)) order << r.node;
        const quint64 key = (quint64(quint32(r.sub)) << 32) | quint32(r.idx);
        if (r.sub >= 0 && r.idx >= 0 && !seenByNode[r.node].contains(key)) {
            seenByNode[r.node].insert(key);
            byNode[r.node].append({r.sub, r.idx});
        }
    }
    if (!m_anchorNode.isEmpty() && !byNode.contains(m_anchorNode)) order << m_anchorNode;
    const auto nodes = m_backend->document()->findMany(order);
    m_anchorDragNodes.reserve(nodes.size());
    m_anchorDragIds.reserve(nodes.size());
    bool allWholeEligible = !nodes.empty() && !m_backend->document()->isolating()
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_LAYER_CACHE");
    for (const Node *n : nodes) {
        m_anchorBefore.insert(n->id, n->props());
        m_dragStartPath.insert(n->id, n->path);
        AnchorDragNode entry;
        entry.id = n->id;
        entry.startTransform = n->transform;
        entry.parentWorld = n->parent ? n->parent->worldTransform() : QTransform();
        bool parentInvOk = false, worldInvOk = false;
        entry.parentWorldInv = entry.parentWorld.inverted(&parentInvOk);
        const QTransform world = n->worldTransform();
        entry.worldInv = world.inverted(&worldInvOk);
        entry.anchors = byNode.value(n->id);
        const int total = n->type == NodeType::Path ? n->path.anchorCount() : 0;
        int inPath = 0;
        for (const auto &[sub, idx] : entry.anchors)
            if (sub < n->path.subs.size() && idx < n->path.subs[sub].anchors.size()) ++inPath;
        entry.wholePath = n->type == NodeType::Path && total > 0 && inPath == total;
        if (!entry.wholePath || !parentInvOk || !worldInvOk || !m_drawingCache.eligible(n))
            allWholeEligible = false;
        m_anchorDragIds.append(n->id);
        m_anchorDragNodes.push_back(std::move(entry));
    }
    m_anchorTransformOnly = allWholeEligible;
}

void VectorCanvas::restoreAnchorNodes() {
    for (Node *n : m_backend->document()->findMany(m_anchorBefore.keys()))
        n->setProps(m_anchorBefore.constFind(n->id).value());
    m_anchorDragNodes.clear(); m_anchorDragIds.clear();
    m_anchorTransformOnly = false; m_anchorDragDelta = {};
    clearOutlineDrawing();
}

void VectorCanvas::commitAnchorNodes(const QString &text) {
    const bool bakeTransform = m_anchorTransformOnly;
    const QPointF delta = m_anchorDragDelta;
    const auto dragNodes = std::move(m_anchorDragNodes);
    m_anchorDragNodes.clear(); m_anchorDragIds.clear();
    m_anchorTransformOnly = false; m_anchorDragDelta = {};
    QHash<QString, QTransform> invById;
    if (bakeTransform) {
        invById.reserve(int(dragNodes.size()));
        for (const AnchorDragNode &e : dragNodes) invById.insert(e.id, e.worldInv);
    }
    QList<SetManyPropsCommand::Change> changed;
    for (Node *n : m_backend->document()->findMany(m_anchorBefore.keys())) {
        const auto &before = m_anchorBefore.constFind(n->id).value();
        if (bakeTransform) {
            n->transform = before.transform;
            if (!delta.isNull()) {
                const auto invIt = invById.constFind(n->id);
                if (invIt != invById.cend()) {
                    const QPointF dl = invIt->map(delta) - invIt->map(QPointF(0, 0));
                    for (SubPath &sp : n->path.subs)
                        for (Anchor &a : sp.anchors) { a.p += dl; a.in += dl; a.out += dl; }
                }
            }
        }
        if (static_cast<const NodeProps &>(*n) != before) {
            changed.append({n->id, before, n->props()}); n->setProps(before);
        }
    }
    if (bakeTransform) {
        clearOutlineDrawing();
        m_pdfTransformOnly = false; m_sceneDirty = true;
    }
    if (changed.isEmpty()) return;
    // The gesture is one edit. Publish all path changes together, avoiding a
    // full document refresh for each path. Commands resolve IDs again on replay.
    UndoStack *st = m_backend->document()->undoStack();
    if (changed.size() == 1) {
        const auto &change = changed.first();
        st->push(new SetPropsCommand(m_backend->document(), change.id, change.before, change.after, text));
    } else st->push(new SetManyPropsCommand(m_backend->document(), std::move(changed), text));
}

void VectorCanvas::editAnchorNodes(const QString &text, const std::function<void(Node *, const QList<std::pair<int, int>> &)> &fn) {
    if (!m_backend || m_anchors.isEmpty()) return;
    QHash<QString, QList<std::pair<int, int>>> byNode;
    QStringList order;
    for (const AnchorRef &r : m_anchors) { if (!byNode.contains(r.node)) order << r.node; byNode[r.node].append({r.sub, r.idx}); }
    snapshotAnchorNodes();
    for (Node *n : m_backend->document()->findMany(order)) if (n->type == NodeType::Path) fn(n, byNode.value(n->id));
    commitAnchorNodes(text);
}

// ── inline text ─────────────────────────────────────────────────────────

void VectorCanvas::setEditingTextId(const QString &id) { if (id == m_editingText) return; m_editingText = id; emit editingTextChanged(); update(); }

QVariantMap VectorCanvas::textFrame(const QString &id) const {
    QVariantMap m;
    const Node *n = m_backend ? m_backend->document()->find(id) : nullptr;
    if (!n || n->type != NodeType::Text) return m;
    const Node *head = m_backend->textHead(const_cast<Node *>(n));
    const TextData &td = head->text;
    m.insert(QStringLiteral("storyId"), head->id);
    const QTransform t = n->worldTransform() * viewTransform();
    const QPointF origin = t.map(n->text.pos);
    const QPointF along = t.map(n->text.pos + QPointF(1, 0)) - origin;
    const qreal scale = std::hypot(along.x(), along.y());
    m.insert(QStringLiteral("x"), origin.x());
    m.insert(QStringLiteral("y"), origin.y());
    m.insert(QStringLiteral("angle"), qRadiansToDegrees(std::atan2(along.y(), along.x())));
    m.insert(QStringLiteral("scale"), scale);
    m.insert(QStringLiteral("family"), td.family);
    m.insert(QStringLiteral("size"), td.size);
    m.insert(QStringLiteral("weight"), td.weight);
    m.insert(QStringLiteral("italic"), td.italic);
    m.insert(QStringLiteral("letterSpacing"), td.letterSpacing);
    m.insert(QStringLiteral("anchor"), td.anchor.isEmpty() ? QStringLiteral("start") : td.anchor);
    m.insert(QStringLiteral("text"), td.text);
    m.insert(QStringLiteral("color"), n->style.fill.kind == Paint::None ? QColor(0x0B, 0x0E, 0x13) : n->style.fill.representative());
    m.insert(QStringLiteral("kind"), td.kind == TextData::Area ? QStringLiteral("area") : td.kind == TextData::OnPath ? QStringLiteral("path") : QStringLiteral("point"));
    m.insert(QStringLiteral("lineHeight"), TextLayout::lineHeightFor(td));
    m.insert(QStringLiteral("align"), td.kind == TextData::Area ? td.align : QStringLiteral("left"));
    m.insert(QStringLiteral("wordSpacing"), td.wordSpacing);
    m.insert(QStringLiteral("uppercase"), td.transformCase == QLatin1String("uppercase"));
    if (td.kind == TextData::Area) {
        // The frame's top-left and size in view pixels (the editor box).
        const QPointF tl = t.map(n->text.box.topLeft());
        m.insert(QStringLiteral("x"), tl.x());
        m.insert(QStringLiteral("y"), tl.y());
        m.insert(QStringLiteral("boxWidth"), n->text.box.width() * scale);
        m.insert(QStringLiteral("boxHeight"), n->text.box.height() * scale);
    } else if (td.kind == TextData::OnPath) {
        // Edited as a straight line from where the text starts on the path.
        const QPainterPath g = n->textPathGeometry();
        if (!g.isEmpty()) {
            const QPointF start = g.pointAtPercent(std::clamp<qreal>(td.startOffset, 0, 1));
            const QPointF o = t.map(start);
            const QPointF b = g.pointAtPercent(std::min<qreal>(g.percentAtLength(g.length() * std::clamp<qreal>(td.startOffset, 0, 1) + 2), 1.0));
            const QPointF along2 = t.map(b) - o;
            m.insert(QStringLiteral("x"), o.x()); m.insert(QStringLiteral("y"), o.y());
            m.insert(QStringLiteral("angle"), qRadiansToDegrees(std::atan2(along2.y(), along2.x())));
        }
    }
    return m;
}

// ── gradient tool ───────────────────────────────────────────────────────

bool VectorCanvas::gradientLine(QPointF *a, QPointF *b) const {
    if (!m_backend) return false;
    const QVariantList l = m_backend->gradientLine(QStringLiteral("fill"));
    if (l.size() != 4) return false;
    *a = docToView(QPointF(l[0].toDouble(), l[1].toDouble()));
    *b = docToView(QPointF(l[2].toDouble(), l[3].toDouble()));
    return true;
}

int VectorCanvas::gradientPartAt(const QPointF &v) const {
    QPointF a, b;
    if (!gradientLine(&a, &b)) return -1;
    if (QLineF(a, v).length() <= kAnchor + 2) return 0;
    if (QLineF(b, v).length() <= kAnchor + 2) return 1;
    const Node *n = m_backend->selectedNodes().empty() ? nullptr : m_backend->selectedNodes().front();
    if (!n) return -1;
    const auto stops=m_backend->fillStops();
    for (int i = 0; i < stops.size(); ++i) {
        const QPointF s = a + (b - a) * stops[i].toMap().value(QStringLiteral("offset")).toDouble();
        if (QLineF(s, v).length() <= kAnchor) return 2 + i;
    }
    return -1;
}

// The tile of the first selected shape's pattern fill, in document space:
// the one under the shape's centre, through the def's transform, the
// paint's own and the node's. `centreLocal` is the tile centre in the
// node's local space, the pivot for scaling and rotating.
bool VectorCanvas::patternTile(QPolygonF *tileDoc, QPointF *centreLocal, const Node **node) const {
    if (!m_backend || m_backend->selectedNodes().empty()) return false;
    const Node *n = m_backend->selectedNodes().front();
    if (!n->isShape() || !n->style.fill.isPattern()) return false;
    const Document *doc = m_backend->document();
    if (!doc->patterns.contains(n->style.fill.ref)) return false;
    const PatternDef &d = doc->patterns.value(n->style.fill.ref);
    const QRectF bbox = n->paintPath().boundingRect();
    QRectF tile = d.tileRect(bbox);
    if (tile.width() <= 0 || tile.height() <= 0) return false;
    const QTransform m = d.patternTransform * n->style.fill.patternTransform;   // pattern space → local
    const QPointF q = m.inverted().map(bbox.center());
    tile.translate(std::floor((q.x() - tile.x()) / tile.width()) * tile.width(), std::floor((q.y() - tile.y()) / tile.height()) * tile.height());
    const QTransform toDoc = m * n->worldTransform();
    if (tileDoc) *tileDoc = toDoc.map(QPolygonF(tile));
    if (centreLocal) *centreLocal = m.map(tile.center());
    if (node) *node = n;
    return true;
}

QPointF VectorCanvas::patternHandle(int part) const {
    QPolygonF tile;
    if (!patternTile(&tile, nullptr, nullptr) || tile.size() < 4) return QPointF();
    QPolygonF v; for (const QPointF &pt : tile) v << docToView(pt);
    const QPointF c = (v[0] + v[2]) / 2;
    if (part == 0) return c;
    if (part == 1) return v[2];                                   // bottom-right corner of the tile
    // Rotate: a ring just beyond the top-right corner, on the diagonal from the centre.
    const QPointF d = v[1] - c;
    const qreal len = std::hypot(d.x(), d.y());
    return len > 1e-6 ? v[1] + d / len * 14 : v[1];
}

int VectorCanvas::patternPartAt(const QPointF &v) const {
    QPolygonF tile;
    if (!patternTile(&tile, nullptr, nullptr)) return -1;
    if (QLineF(patternHandle(1), v).length() <= kAnchor + 2) return 1;
    if (QLineF(patternHandle(2), v).length() <= kAnchor + 2) return 2;
    QPolygonF view; for (const QPointF &pt : tile) view << docToView(pt);
    if (view.containsPoint(v, Qt::OddEvenFill)) return 0;
    return -1;
}

void VectorCanvas::drawPatternAnnotator(OverlayPainter &p) {
    QPolygonF tile;
    if (!patternTile(&tile, nullptr, nullptr) || tile.size() < 4) return;
    QPolygonF v; for (const QPointF &pt : tile) v << docToView(pt);
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    QPen under(QColor(0, 0, 0, 110), 3); under.setCosmetic(true);
    QPen pen(m_accent, 1, Qt::DashLine); pen.setCosmetic(true);
    p.setBrush(Qt::NoBrush);
    p.setPen(under); p.drawPolygon(v);
    p.setPen(pen); p.drawPolygon(v);
    pen.setStyle(Qt::SolidLine); p.setPen(pen);
    const QPointF c = patternHandle(0), sc = patternHandle(1), rot = patternHandle(2);
    p.setBrush(Qt::white);
    p.drawEllipse(c, 4, 4);
    p.drawRect(QRectF(sc.x() - 4.5, sc.y() - 4.5, 9, 9));
    p.drawLine(v[1], rot);
    p.drawEllipse(rot, 5, 5);
    p.setBrush(Qt::NoBrush);
    p.drawEllipse(rot, 2, 2);
    if ((m_mode == Mode::PatternScale || m_mode == Mode::PatternRotate) && !m_pivotLabel.isEmpty()) {
        const QPointF at = m_lastView;
        QFont f(m_fontFamily); f.setPixelSize(11); p.setFont(f);
        const QRectF tag(at.x() + 12, at.y() + 12, QFontMetricsF(f).horizontalAdvance(m_pivotLabel) + 12, 18);
        p.setPen(Qt::NoPen); p.setBrush(QColor(0x0B, 0x0E, 0x13, 220)); p.drawRoundedRect(tag, 4, 4);
        p.setPen(Qt::white); p.drawText(tag, Qt::AlignCenter, m_pivotLabel);
    }
    p.restore();
}

// Shape Builder overlay: the arrangement drawn faintly so the regions are
// visible, with the hovered one and everything the drag has crossed filled
// in the accent (red when Alt is erasing).
void VectorCanvas::drawShapeBuilder(OverlayPainter &p) {
    if(m_backend->tool()==QLatin1String("livepaint")&&m_backend->livePaintEdges()) {
        const int hit=m_backend->livePaintEdgeAt(m_pointer,8/m_zoom);
        p.save();p.setTransform(viewTransform());p.setBrush(Qt::NoBrush);p.setPen(QPen(m_accent,3/m_zoom));p.drawPath(m_backend->livePaintEdgePath(hit));p.restore();return;
    }
    const int n = m_backend->shapeRegionCount();
    if (n == 0) return;
    const bool erasing = m_mode == Mode::ShapeBuild && (QGuiApplication::keyboardModifiers() & Qt::AltModifier);
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setTransform(viewTransform());
    QPen edge(m_accent, 1.0 / m_zoom);
    edge.setCosmetic(true);
    edge.setStyle(Qt::DashLine);
    QColor faint = m_accent; faint.setAlpha(90);
    edge.setColor(faint);
    p.setPen(edge);
    p.setBrush(Qt::NoBrush);
    for (int i = 0; i < n; ++i) p.drawPath(m_backend->shapeRegionPath(i));
    QColor wash = erasing ? QColor(0xEF, 0x44, 0x44) : m_accent;
    wash.setAlpha(110);
    p.setPen(Qt::NoPen);
    p.setBrush(wash);
    for (int i : std::as_const(m_shapePicked)) p.drawPath(m_backend->shapeRegionPath(i));
    if (m_shapeHover >= 0 && !m_shapePicked.contains(m_shapeHover)) {
        QColor hover = wash; hover.setAlpha(60);
        p.setBrush(hover);
        p.drawPath(m_backend->shapeRegionPath(m_shapeHover));
    }
    p.restore();
}

void VectorCanvas::drawGradientAnnotator(OverlayPainter &p) {
    QPointF a, b;
    if (!gradientLine(&a, &b)) return;
    const auto stops=m_backend->fillStops();
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    QPen pen(m_accent, 1); pen.setCosmetic(true);
    p.setPen(QPen(QColor(0, 0, 0, 110), 3)); p.drawLine(a, b);
    p.setPen(pen); p.drawLine(a, b);
    const int sel = m_backend->selectedStop();
    for (int i = 0; i < stops.size(); ++i) {
        const auto stop=stops[i].toMap();
        const QPointF s = a + (b - a) * stop.value(QStringLiteral("offset")).toDouble();
        QColor c = stop.value(QStringLiteral("color")).value<QColor>(); c.setAlpha(255);
        p.setBrush(c);
        p.setPen(QPen(i == sel ? m_accent : QColor(Qt::white), i == sel ? 2 : 1));
        p.save(); p.translate(s); p.rotate(45); p.drawRect(QRectF(-4, -4, 8, 8)); p.restore();
    }
    p.setPen(pen);
    p.setBrush(Qt::white); p.drawEllipse(a, 5, 5);
    p.drawRect(QRectF(b.x() - 4.5, b.y() - 4.5, 9, 9));
    p.restore();
}

// ── touch type ──────────────────────────────────────────────────────────

int VectorCanvas::glyphAt(const Node *text, const QPointF &doc) const {
    if (!text || text->type != NodeType::Text) return -1;
    const QPointF local = text->worldTransform().inverted().map(doc);
    const TextLayoutResult lay = text->textLayout();
    for (int i = lay.glyphs.size() - 1; i >= 0; --i) if (lay.glyphs[i].box.adjusted(-1, -1, 1, 1).contains(local)) return lay.glyphs[i].index;
    return -1;
}

bool VectorCanvas::touchBox(const Node *text, int index, QPolygonF *docBox, QPointF *docOrigin) const {
    if (!text || text->type != NodeType::Text) return false;
    const TextLayoutResult lay = text->textLayout();
    for (const TextGlyph &g : lay.glyphs) {
        if (g.index != index) continue;
        const QTransform w = text->worldTransform();
        if (docBox) *docBox = w.map(QPolygonF(g.box));
        if (docOrigin) *docOrigin = w.map(g.origin);
        return true;
    }
    return false;
}

int VectorCanvas::touchPartAt(const QPointF &v) const {
    const Node *text = m_backend->document()->find(m_touchNode);
    QPolygonF box;
    if (m_touchGlyph < 0 || !touchBox(text, m_touchGlyph, &box, nullptr) || box.size() < 4) return -1;
    QPolygonF view; for (const QPointF &p : box) view << docToView(p);
    for (int i = 0; i < 4; ++i) if (QLineF(view[i], v).length() <= kAnchor + 2) return 1 + i;
    const QPointF top = (view[0] + view[1]) / 2, rot = top + QPointF(0, -18);
    if (QLineF(rot, v).length() <= kAnchor + 2) return 5;
    return view.containsPoint(v, Qt::OddEvenFill) ? 0 : -1;
}

void VectorCanvas::drawTouchType(OverlayPainter &p) {
    const Node *text = m_backend->document()->find(m_touchNode);
    QPolygonF box;
    if (m_touchGlyph < 0 || !touchBox(text, m_touchGlyph, &box, nullptr) || box.size() < 4) return;
    QPolygonF view; for (const QPointF &pt : box) view << docToView(pt);
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    QPen pen(m_accent, 1); pen.setCosmetic(true);
    p.setPen(pen); p.setBrush(Qt::NoBrush);
    p.drawPolygon(view);
    p.setBrush(Qt::white);
    for (int i = 0; i < 4; ++i) p.drawRect(QRectF(view[i].x() - 3.5, view[i].y() - 3.5, 7, 7));
    const QPointF top = (view[0] + view[1]) / 2, rot = top + QPointF(0, -18);
    p.drawLine(top, rot);
    p.drawEllipse(rot, 4, 4);
    p.restore();
}

// ── gradient mesh ───────────────────────────────────────────────────────

bool VectorCanvas::meshOf(const Node **node, QTransform *toDoc) const {
    if (!m_backend || m_backend->selectedNodes().empty()) return false;
    const Node *n = m_backend->selectedNodes().front();
    const Paint &p = Backend::meshTargetFor(n) == QLatin1String("stroke") ? n->style.stroke.paint : n->style.fill;
    if (!n->hasOwnStyle() || !p.isMesh() || !p.mesh.isValid()) return false;
    if (node) *node = n;
    if (toDoc) *toDoc = p.gradientTransform * n->worldTransform();
    return true;
}

int VectorCanvas::meshCornerAt(const QPointF &v) const {
    const Node *n = nullptr; QTransform toDoc;
    if (!meshOf(&n, &toDoc)) return -1;
    const MeshGradient &m = (Backend::meshTargetFor(n) == QLatin1String("stroke") ? n->style.stroke.paint : n->style.fill).mesh;
    int best = -1; qreal bd = kAnchor + 2;
    for (int i = 0; i < m.corners.size(); ++i) { const qreal d = QLineF(docToView(toDoc.map(m.corners[i].pos)), v).length(); if (d <= bd) { bd = d; best = i; } }
    return best;
}

int VectorCanvas::meshHandleAt(const QPointF &v) const {
    const Node *n = nullptr; QTransform toDoc;
    if (!meshOf(&n, &toDoc)) return -1;
    const MeshGradient &m = (Backend::meshTargetFor(n) == QLatin1String("stroke") ? n->style.stroke.paint : n->style.fill).mesh;
    const auto hs = m.handlesOf(m_backend->selectedMeshCorner());
    for (int i = 0; i < hs.size(); ++i) if (QLineF(docToView(toDoc.map(m.handlePos(hs[i]))), v).length() <= kAnchor) return i;
    return -1;
}

void VectorCanvas::drawMeshAnnotator(OverlayPainter &p) {
    const Node *n = nullptr; QTransform toDoc;
    if (!meshOf(&n, &toDoc)) return;
    const MeshGradient &m = (Backend::meshTargetFor(n) == QLatin1String("stroke") ? n->style.stroke.paint : n->style.fill).mesh;
    drawMeshGeometry(p, m, toDoc, m_backend->selectedMeshCorner(), true);
}

void VectorCanvas::drawMeshGeometry(OverlayPainter &p, const MeshGradient &m, const QTransform &toDoc, int sel, bool colours) {
    if (!m.isValid()) return;
    const QTransform toView = toDoc * viewTransform();
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    QPainterPath lines;
    const auto add = [&](const QList<MeshGradient::Cubic> &chain) { lines.moveTo(chain.first()[0]); for (const auto &e : chain) lines.cubicTo(e[1], e[2], e[3]); };
    for (int r = 0; r <= m.rows; ++r) for (int c = 0; c < m.cols; ++c) add(m.hEdgeChain(r, c));
    for (int r = 0; r < m.rows; ++r) for (int c = 0; c <= m.cols; ++c) add(m.vEdgeChain(r, c));
    const QPainterPath view = toView.map(lines);
    QPen shadow(QColor(0, 0, 0, 110), 3); shadow.setCosmetic(true);
    QPen pen(m_accent, 1); pen.setCosmetic(true);
    p.setBrush(Qt::NoBrush);
    p.setPen(shadow); p.drawPath(view);
    p.setPen(pen); p.drawPath(view);
    if (sel >= 0 && sel < m.corners.size()) {
        const QPointF a = toView.map(m.corners[sel].pos);
        for (const MeshGradient::Handle &h : m.handlesOf(sel)) {
            const QPointF b = toView.map(m.handlePos(h));
            p.setPen(pen); p.drawLine(a, b);
            p.setBrush(Qt::white); p.drawEllipse(b, 3.5, 3.5);
        }
    }
    for (int i = 0; i < m.corners.size(); ++i) {
        const QPointF v = toView.map(m.corners[i].pos);
        QColor c = colours ? m.corners[i].color : QColor(Qt::white); c.setAlpha(255);
        p.setBrush(i == sel ? m_accent : c);
        p.setPen(QPen(i == sel ? QColor(Qt::white) : m_accent, i == sel ? 2 : 1));
        p.drawRect(QRectF(v.x() - 3.5, v.y() - 3.5, 7, 7));
    }
    p.restore();
}

// ── envelope ────────────────────────────────────────────────────────────

bool VectorCanvas::envelopeOf(const Node **node, int *effectIndex, MeshGradient *mesh, QTransform *toDoc) const {
    if (!m_backend || m_backend->selectedNodes().empty()) return false;
    const Node *n = m_backend->selectedNodes().front();
    const int i = Backend::envelopeIndex(n);
    if (i < 0) return false;
    if (node) *node = n;
    if (effectIndex) *effectIndex = i;
    if (mesh) *mesh = Effects::envelopeMesh(n->style.effects[i]);
    if (toDoc) *toDoc = n->worldTransform();
    return true;
}

int VectorCanvas::envelopeCornerAt(const QPointF &v) const {
    MeshGradient m; QTransform toDoc;
    if (!envelopeOf(nullptr, nullptr, &m, &toDoc)) return -1;
    int best = -1; qreal bd = kAnchor + 2;
    for (int i = 0; i < m.corners.size(); ++i) { const qreal d = QLineF(docToView(toDoc.map(m.corners[i].pos)), v).length(); if (d <= bd) { bd = d; best = i; } }
    return best;
}

int VectorCanvas::envelopeHandleAt(const QPointF &v) const {
    MeshGradient m; QTransform toDoc;
    if (!envelopeOf(nullptr, nullptr, &m, &toDoc)) return -1;
    const auto hs = m.handlesOf(m_envCorner);
    for (int i = 0; i < hs.size(); ++i) if (QLineF(docToView(toDoc.map(m.handlePos(hs[i]))), v).length() <= kAnchor) return i;
    return -1;
}

PathData VectorCanvas::shapePreview(Qt::KeyboardModifiers mods) const {
    const QPointF d = m_drawP2 - m_drawP1;
    const qreal r = std::hypot(d.x(), d.y());
    qreal rot = (mods & Qt::ShiftModifier) ? 0 : qRadiansToDegrees(std::atan2(d.y(), d.x())) + 90;
    const QString tool = m_backend->tool();
    if (tool == QLatin1String("arc")) return PathData::arc((mods & Qt::AltModifier) ? m_drawP1 - d : m_drawP1, m_drawP2, m_backend->arcBend());
    if (tool == QLatin1String("rectgrid")) return PathData::rectangularGrid(m_drawRect, m_backend->rectGridRows(), m_backend->rectGridColumns());
    if (tool == QLatin1String("polargrid")) return PathData::polarGrid(m_drawRect, m_backend->polarGridRings(), m_backend->polarGridSpokes());
    if (tool == QLatin1String("spiral")) return PathData::spiral(m_drawP1, r, m_backend->spiralSegments(), m_backend->spiralDecay() / 100.0, (mods & Qt::ShiftModifier) ? 0 : qRadiansToDegrees(std::atan2(d.y(), d.x())));
    if (tool == QLatin1String("arrow")) {
        QPointF tip = m_drawP2;
        if (mods & Qt::ShiftModifier) { const qreal ang = std::round(std::atan2(d.y(), d.x()) / (M_PI / 4)) * (M_PI / 4); tip = m_drawP1 + QPointF(std::cos(ang) * r, std::sin(ang) * r); }
        return PathData::arrow(m_drawP1, tip, m_backend->arrowHead(), m_backend->arrowHeadWidth(), m_backend->arrowShaft());
    }
    if (tool == QLatin1String("callout")) {
        const QRectF box = m_drawRect.isNull() ? QRectF(m_drawP1, m_drawP2).normalized() : m_drawRect;
        return PathData::callout(box, QPointF(box.left() + box.width() * 0.25, box.bottom() + box.height() * 0.4), m_backend->calloutRadius());
    }
    if (tool == QLatin1String("star")) return PathData::star(m_drawP1, r, r * m_backend->starRatio(), m_backend->starPoints(), rot);
    return PathData::polygon(m_drawP1, r, m_backend->polygonSides(), rot);
}

void VectorCanvas::drawSidesDelta(int delta) {
    if (!m_backend) return;
    if (m_backend->tool() == QLatin1String("star")) m_backend->setStarPoints(m_backend->starPoints() + delta);
    else if (m_backend->tool() == QLatin1String("spiral")) m_backend->setSpiralSegments(m_backend->spiralSegments() + delta);
    else if (m_backend->tool() == QLatin1String("rectgrid")) m_backend->setRectGridRows(m_backend->rectGridRows() + delta);
    else if (m_backend->tool() == QLatin1String("polargrid")) m_backend->setPolarGridRings(m_backend->polarGridRings() + delta);
    else if (m_backend->tool() == QLatin1String("arc")) m_backend->setArcBend(m_backend->arcBend() + delta * 0.1);
    else if (m_backend->tool() == QLatin1String("roundedrect")) m_backend->setRoundedRectRadius(m_backend->roundedRectRadius() + delta);
    else m_backend->setPolygonSides(m_backend->polygonSides() + delta);
    update();
}

void VectorCanvas::drawColumnsDelta(int delta) {
    if (!m_backend) return;
    if (m_backend->tool() == QLatin1String("rectgrid")) m_backend->setRectGridColumns(m_backend->rectGridColumns() + delta);
    else if (m_backend->tool() == QLatin1String("polargrid")) m_backend->setPolarGridSpokes(m_backend->polarGridSpokes() + delta);
    update();
}

void VectorCanvas::updateCursor() {
    const QString tool = m_backend ? m_backend->tool() : QStringLiteral("select");
    if (m_mode == Mode::Pan) setCursor(Qt::ClosedHandCursor);
    else if (m_space || tool == QLatin1String("hand")) setCursor(Qt::OpenHandCursor);
    else if (tool == QLatin1String("select") || tool == QLatin1String("node") || tool == QLatin1String("freetransform") || tool == QLatin1String("touchtype") || tool == QLatin1String("livepaintselect") || tool == QLatin1String("perspectiveselect")) setCursor(Qt::ArrowCursor);
    else setCursor(Qt::CrossCursor);
}

// ── input ───────────────────────────────────────────────────────────────

namespace {
// A mouse presses fully; a stylus that reached us as a mouse event still carries its pressure.
qreal pressureOf(const QMouseEvent *e) {
    const QPointingDevice *dev = e->pointingDevice();
    if (!dev || dev->type() != QInputDevice::DeviceType::Stylus || e->points().isEmpty()) return 1.0;
    return std::clamp<qreal>(e->points().first().pressure(), 0, 1);
}
}

bool VectorCanvas::event(QEvent *e) {
    // A stylus: the same press/move/release as the mouse, with its pressure.
    if (e->type() == QEvent::TabletPress || e->type() == QEvent::TabletMove || e->type() == QEvent::TabletRelease) {
        auto *t = static_cast<QTabletEvent *>(e);
        m_pressure = std::clamp<qreal>(t->pressure(), 0, 1);
        m_tiltX = t->xTilt(); m_tiltY = t->yTilt();
        if (e->type() == QEvent::TabletPress) { forceActiveFocus(); pressAt(t->position(), t->modifiers(), t->button()); }
        else if (e->type() == QEvent::TabletMove) { if (m_mode == Mode::None) { m_pointer = viewToDoc(t->position()); emit pointerChanged(); trackIdlePointer(t->position()); } else moveTo(t->position(), t->modifiers()); }
        else releaseAt(t->position(), t->modifiers(), t->button());
        e->accept();
        return true;
    }
    return QQuickItem::event(e);
}

qreal VectorCanvas::nibAngleNow() const {
    // A leaning stylus: the nib lies along the lean. Upright (or a mouse): the held angle.
    if (std::abs(m_tiltX) > 2 || std::abs(m_tiltY) > 2) return std::atan2(m_tiltY, m_tiltX) * 180 / M_PI;
    return m_backend ? m_backend->calligraphyAngle() : 0;
}

void VectorCanvas::beginStroke() {
    m_pencil.clear(); m_pencilPressure.clear(); m_pencilAngle.clear();
    m_pencil.append(m_pressDoc); m_pencilPressure.append(m_pressure); m_pencilAngle.append(nibAngleNow());
    m_steady = m_pressDoc; m_steadyLive = true;
}

void VectorCanvas::mousePressEvent(QMouseEvent *e) { forceActiveFocus(); m_pressure = pressureOf(e); pressAt(e->position(), e->modifiers(), e->button()); e->accept(); }
void VectorCanvas::mouseMoveEvent(QMouseEvent *e) { m_pressure = pressureOf(e); moveTo(e->position(), e->modifiers()); e->accept(); }
void VectorCanvas::mouseReleaseEvent(QMouseEvent *e) { releaseAt(e->position(), e->modifiers(), e->button()); e->accept(); }
void VectorCanvas::trackIdlePointer(const QPointF &v) {
    // Between gestures the reach and nib overlays follow the pointer.
    if (m_mode != Mode::None) return;
    m_lastView = v;
    if (!m_backend) return;
    const QString tool = m_backend->tool();
    if (tool == QLatin1String("reshape") || tool == QLatin1String("smooth") || tool == QLatin1String("calligraphy")
        || tool == QLatin1String("blob") || tool == QLatin1String("eraser")
        || tool == QLatin1String("liquify") || tool == QLatin1String("symbolspray")) update();
    extraToolHover(v, viewToDoc(v));
}
void VectorCanvas::mouseUngrabEvent() {
    // Losing the grab mid-gesture (a popup, a window change, another handler)
    // delivers no release: close the gesture so no backend edit stays open.
    if (m_mode == Mode::None || m_mode == Mode::NewGuide) return;
    if (m_mode == Mode::Pan || m_mode == Mode::Zoom) { m_marquee = QRectF(); setMode(Mode::None); updateCursor(); update(); return; }
    if (m_mode == Mode::PenDrag || m_penActive) { releaseAt(m_lastView, {}, m_button); return; }   // keep the placed point
    cancelInteraction();
}
void VectorCanvas::mouseDoubleClickEvent(QMouseEvent *e) {
    // For a tool that acts on every click, the second of two quick clicks
    // is one more click.
    static const QSet<QString> perClick{QStringLiteral("zoom"), QStringLiteral("eyedropper"), QStringLiteral("magicwand"), QStringLiteral("blob"),
        QStringLiteral("eraser"), QStringLiteral("brush"), QStringLiteral("calligraphy"), QStringLiteral("pencil"), QStringLiteral("livepaint"),
        QStringLiteral("livepaintselect"), QStringLiteral("shapebuilder"), QStringLiteral("measure"), QStringLiteral("symbolspray"), QStringLiteral("liquify"),
        QStringLiteral("addanchor"), QStringLiteral("deleteanchor"), QStringLiteral("scissors"), QStringLiteral("knife"), QStringLiteral("smooth"),
        QStringLiteral("lasso"), QStringLiteral("join"), QStringLiteral("hand")};
    if (m_backend && perClick.contains(m_backend->tool())) { mousePressEvent(e); return; }
    doubleClickAt(e->position(), e->modifiers()); e->accept();
}
void VectorCanvas::hoverMoveEvent(QHoverEvent *e) {
    m_pointer = viewToDoc(e->position());
    emit pointerChanged();
    trackIdlePointer(e->position());
    if (m_penActive || m_curveActive) {
        if (m_snapDirty) buildSnapper({});
        // The segment about to be placed runs from the last point: it can lock tangent or perpendicular to other artwork.
        if (m_penActive && !m_pen.subs.isEmpty() && !m_pen.subs.last().anchors.isEmpty()) m_penHover = snapFrom(m_pen.subs.last().anchors.last().p, m_pointer);
        else if (m_curveActive && !m_curve.isEmpty()) m_penHover = snapFrom(m_curve.last(), m_pointer);
        else m_penHover = snap(m_pointer);
        m_penHasHover = true; update();
    }
    if (m_backend && m_mode == Mode::None && m_backend->tool() == QLatin1String("gradient")) setCursor(gradientPartAt(e->position()) >= 0 || patternPartAt(e->position()) >= 0 ? Qt::PointingHandCursor : Qt::CrossCursor);
    if (m_backend && m_mode == Mode::None && m_backend->tool() == QLatin1String("envelope")) setCursor(envelopeHandleAt(e->position()) >= 0 || envelopeCornerAt(e->position()) >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    if (m_backend && m_mode == Mode::None && m_backend->tool() == QLatin1String("mesh")) setCursor(meshHandleAt(e->position()) >= 0 || meshCornerAt(e->position()) >= 0 ? Qt::PointingHandCursor : Qt::CrossCursor);
    if (m_backend && m_mode == Mode::None && m_backend->tool() == QLatin1String("artboard")) {
        int ai = -1;
        const int h = artboardHandleAt(e->position(), &ai);
        if (h < 0) ai = m_backend->document()->artboardAt(m_pointer);
        static const Qt::CursorShape shapes[8] = {Qt::SizeFDiagCursor, Qt::SizeVerCursor, Qt::SizeBDiagCursor, Qt::SizeHorCursor, Qt::SizeFDiagCursor, Qt::SizeVerCursor, Qt::SizeBDiagCursor, Qt::SizeHorCursor};
        setCursor(h >= 0 ? shapes[h] : ai >= 0 ? Qt::SizeAllCursor : Qt::CrossCursor);
        if (ai != m_abHover) { m_abHover = ai; update(); }
    }
    if (m_backend && (m_backend->tool() == QLatin1String("shapebuilder") || m_backend->tool() == QLatin1String("livepaint"))) {
        const int was = m_shapeHover;
        m_shapeHover = m_backend->shapeRegionAt(m_pointer);
        setCursor(m_shapeHover >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
        if (was != m_shapeHover) update();
    }
    if (m_backend && m_mode == Mode::None && (m_backend->tool() == QLatin1String("select") || m_backend->tool() == QLatin1String("node") || m_backend->tool() == QLatin1String("freetransform"))) {
        const int h = m_backend->tool() != QLatin1String("node") ? handleAt(e->position()) : -1;
        const int gi = h < 0 ? guideAt(e->position()) : -1;
        if (gi >= 0) setCursor(m_backend->document()->guides[gi].horizontal ? Qt::SplitVCursor : Qt::SplitHCursor);
        else if (h >= 8) setCursor(Qt::CrossCursor);
        else if (h == 0 || h == 4) setCursor(Qt::SizeFDiagCursor);
        else if (h == 2 || h == 6) setCursor(Qt::SizeBDiagCursor);
        else if (h == 1 || h == 5) setCursor(Qt::SizeVerCursor);
        else if (h == 3 || h == 7) setCursor(Qt::SizeHorCursor);
        else updateCursor();
    }
}

void VectorCanvas::wheelEvent(QWheelEvent *e) {
    const QPointF delta = e->pixelDelta().isNull() ? QPointF(e->angleDelta()) / 120.0 * 40 : QPointF(e->pixelDelta());
    if (e->modifiers() & Qt::ControlModifier) {
        const qreal steps = e->pixelDelta().isNull() ? e->angleDelta().y() / 120.0 : e->pixelDelta().y() / 40.0;
        zoomAt(m_zoom * std::pow(1.15, steps), e->position());
    } else if (e->modifiers() & Qt::ShiftModifier) {
        panBy(delta.y() != 0 ? delta.y() : delta.x(), 0);
    } else {
        panBy(delta.x(), delta.y());
    }
    e->accept();
}

void VectorCanvas::press(qreal x, qreal y, int mods, int button) { pressAt(QPointF(x, y), Qt::KeyboardModifiers(mods), Qt::MouseButton(button)); }
void VectorCanvas::move(qreal x, qreal y, int mods) { moveTo(QPointF(x, y), Qt::KeyboardModifiers(mods)); }
void VectorCanvas::release(qreal x, qreal y, int mods, int button) { releaseAt(QPointF(x, y), Qt::KeyboardModifiers(mods), Qt::MouseButton(button)); }
void VectorCanvas::doubleClick(qreal x, qreal y, int mods) { doubleClickAt(QPointF(x, y), Qt::KeyboardModifiers(mods)); }

void VectorCanvas::magicWandPress(const QPointF &docPoint, Qt::KeyboardModifiers mods) {
    const QStringList previous = m_backend->selectedIds();
    const QString hit = m_backend->hitTest(docPoint, kHitTol/m_zoom);
    Node *seed = m_backend->document()->find(hit);
    if (seed && !seed->hasOwnStyle()) {
        std::vector<Node *> children; seed->collect(children); seed = nullptr;
        for (auto it = children.rbegin(); it != children.rend(); ++it) {
            Node *n = *it;
            if (n->isShape() && n->effectivelyVisible() && !n->effectivelyLocked() && Geometry::hitTest(n, docPoint, kHitTol/m_zoom) && m_backend->document()->clipAllows(n, docPoint)) { seed = n; break; }
        }
    }
    if (!seed) { if (!(mods & (Qt::ShiftModifier | Qt::AltModifier))) m_backend->clearSelection(); return; }
    m_backend->selectIds({seed->id});
    m_backend->selectSame(QStringLiteral("fill-similar"));
    const QStringList matches = m_backend->selectedIds();
    QStringList result = matches;
    if (mods & Qt::AltModifier) { result = previous; for (const QString &id : matches) result.removeAll(id); }
    else if (mods & Qt::ShiftModifier) { result = previous; for (const QString &id : matches) if (!result.contains(id)) result.append(id); }
    m_backend->selectIds(result);
    m_backend->setStatus(tr("Magic Wand: %1 objects selected by similar fill colour").arg(result.size()));
    update();
}

void VectorCanvas::pointToolPress(const QPointF &v, Qt::KeyboardModifiers mods) {
    Q_UNUSED(mods);
    const QString tool = m_backend->tool();
    Document *doc = m_backend->document();
    const bool anchorsOnly = tool == QLatin1String("deleteanchor") || tool == QLatin1String("anchorconvert");
    std::vector<Node *> all; doc->root()->collect(all);
    Node *hit = nullptr; PathData path;
    int sub = -1, idx = -1; qreal parameter = 0;
    // Measure in view pixels, so transformed paths have the same hit tolerance.
    for (auto it = all.rbegin(); it != all.rend(); ++it) {
        Node *n = *it;
        if (!n->effectivelyVisible() || n->effectivelyLocked() || n->isLivePaintFace() || !doc->clipAllows(n, viewToDoc(v))) continue;
        if (n->type != NodeType::Path && n->type != NodeType::Rect && n->type != NodeType::Ellipse && n->type != NodeType::Line) continue;
        if (!n->worldTransform().isInvertible()) continue;
        PathData local = pointToolPath(n);
        PathData screen = local; screen.transform(n->worldTransform()*viewTransform());
        int candidateSub = -1, candidateIdx = -1; qreal t = 0, distance = kAnchor + 1;
        if (anchorsOnly) {
            for (int s = 0; s < screen.subs.size(); ++s) for (int i = 0; i < screen.subs[s].anchors.size(); ++i) {
                const qreal d = QLineF(screen.subs[s].anchors[i].p, v).length();
                if (d < distance) { distance = d; candidateSub = s; candidateIdx = i; }
            }
        } else distance = Geometry::nearestOnPath(screen, v, &candidateSub, &candidateIdx, &t);
        if (candidateSub < 0 || distance > (anchorsOnly ? kAnchor : kHitTol)) continue;
        hit = n; path = local; sub = candidateSub; idx = candidateIdx; parameter = t; break;
    }
    if (!hit) { m_backend->setStatus(anchorsOnly ? tr("Click an anchor point on an unlocked path.") : tr("Click the edge of an unlocked path.")); return; }
    NodeProps before = hit->props(), after = before;
    after.type = NodeType::Path; after.path = path;
    if (tool == QLatin1String("addanchor")) {
        const QTransform transform = hit->worldTransform()*viewTransform();
        for (const Anchor &a : path.subs[sub].anchors) if (QLineF(transform.map(a.p), v).length() <= kAnchor) { m_backend->setStatus(tr("An anchor already exists here.")); return; }
        after.path.insertAnchor(sub, idx, parameter);
        m_backend->commitProps(hit->id, before, after, tr("Add Anchor Point"));
        m_backend->selectIds({hit->id}); m_anchorNode = hit->id; m_anchors = {{hit->id, sub, idx+1}}; m_anchorIndexDirty = true; ++m_anchorGen;
    } else if (tool == QLatin1String("deleteanchor")) {
        after.path.removeAnchor(sub, idx);
        m_backend->selectIds({hit->id});
        if (after.path.anchorCount() == 0) m_backend->deleteSelection();
        else m_backend->commitProps(hit->id, before, after, tr("Delete Anchor Point"));
        clearAnchors();
    } else if (tool == QLatin1String("anchorconvert")) {
        m_backend->selectIds({hit->id}); m_anchorNode = hit->id; m_anchors = {{hit->id, sub, idx}}; m_anchorIndexDirty = true; ++m_anchorGen;
        m_anchorBefore.clear(); m_anchorBefore.insert(hit->id, before);
        m_dragStartPath.clear(); m_dragStartPath.insert(hit->id, path);
        m_anchorDragNodes.clear(); m_anchorDragIds.clear(); m_anchorTransformOnly = false; m_anchorDragDelta = {};
        m_dragSub = sub; m_dragIdx = idx;
        Anchor &a = after.path.subs[sub].anchors[idx]; a.in = a.out = a.p; a.type = Anchor::Corner;
        hit->setProps(after); setMode(Mode::ConvertAnchor);
    } else if (tool == QLatin1String("scissors")) {
        const SubPath &sp = path.subs[sub];
        const QTransform screen = hit->worldTransform()*viewTransform();
        if (QLineF(screen.map(sp.anchors[idx].p), v).length() <= kAnchor) parameter = 0;
        else if (QLineF(screen.map(sp.anchors[(idx+1)%sp.anchors.size()].p), v).length() <= kAnchor) parameter = 1;
        if (!sp.closed && ((idx == 0 && parameter <= 1e-6) || (idx == sp.anchors.size()-2 && parameter >= 1-1e-6))) { m_backend->setStatus(tr("Click inside a path to split it; this is already an endpoint.")); return; }
        QPointF cubic[4]; if (!path.segment(sub, idx, cubic)) return;
        const QPointF cut = hit->worldTransform().map(PathData::cubicAt(cubic, parameter));
        UndoStack *stack = doc->undoStack(); stack->beginMacro(tr("Scissors"));
        if (hit->type != NodeType::Path) m_backend->commitProps(hit->id, before, after, tr("Convert to Path"));
        m_backend->splitPathAt(hit->id, cut);
        stack->endMacro(); clearAnchors();
    }
    emit anchorsChanged(); update();
}

void VectorCanvas::pressAt(const QPointF &v, Qt::KeyboardModifiers mods, Qt::MouseButton button) {
    if (!m_backend) return;
    // Qt delivers further buttons to the grabbing gesture: they neither start
    // another gesture nor disturb the one in progress. A ruler guide drag is
    // not a canvas gesture and never receives a canvas release.
    if (m_mode != Mode::None && m_mode != Mode::NewGuide && button != m_button) return;
    // Selecting or picking up an object changes overlays, not artwork.
    // Actual content edits notify through the backend; raw point tools retain
    // the conservative invalidation used before live editing begins.
    if (m_backend->tool() != QLatin1String("select") && m_backend->tool() != QLatin1String("freetransform")) {
        m_localNodeChanges.clear(); m_committedTransforms.clear(); m_committedTranslation.reset(); m_pdfTransformOnly = false; m_sceneDirty = true;
    }
    m_pressView = m_lastView = v;
    m_pressDoc = viewToDoc(v);
    m_button = button;
    m_dragStarted = false;
    m_pressHit = false;
    m_pressToggled = false;
    m_handle = -1;
    const QString tool = m_backend->tool();
    const qreal tol = kHitTol / m_zoom;

    if (button == Qt::MiddleButton || m_space || tool == QLatin1String("hand")) { setMode(Mode::Pan); updateCursor(); return; }
    // A right-click on a guide, locked or not, asks for its menu.
    if (button == Qt::RightButton) {
        const int gi = guideAt(v, true);
        if (gi >= 0) { emit guideMenuRequested(m_backend->document()->guides[gi].id, v.x(), v.y()); return; }
        // Anywhere else it asks for the canvas menu. With the Selection tool
        // the object under the pointer is selected first, unless it already
        // is; a click on empty canvas keeps the selection.
        if (tool == QLatin1String("select")) {
            const QString id = m_backend->hitTest(m_pressDoc, tol);
            if (!id.isEmpty() && !m_backend->selectedIds().contains(id)) m_backend->select(id, false);
        }
        emit contextMenuRequested(v.x(), v.y());
        return;
    }
    if (button != Qt::LeftButton) return;

    if (tool == QLatin1String("zoom")) { setMode(Mode::Zoom); return; }

    // Moving a selection snaps its box, so point/construction targets are
    // unused. Handles still need the full point snapper. Build only after hit
    // testing determines the selection and gesture, rather than twice on press.
    const auto buildSelectionSnapper = [this](bool boxOnly) {
        QScopedValueRollback<bool> nodes(m_snapper.nodes, m_snapper.nodes && !boxOnly);
        QScopedValueRollback<bool> intersections(m_snapper.intersections, m_snapper.intersections && !boxOnly);
        QScopedValueRollback<bool> tangents(m_snapper.tangents, m_snapper.tangents && !boxOnly);
        QSet<QString> exclude;
        for (const QString &id : m_backend->selectedIds()) exclude.insert(id);
        buildSnapper(exclude);
    };
    // Other tools need point targets before their tool-specific hit testing.
    if (tool != QLatin1String("select")) {
        QSet<QString> ex;
        if (tool == QLatin1String("select") || tool == QLatin1String("freetransform")) for (const QString &id : m_backend->selectedIds()) ex.insert(id);
        else if (tool == QLatin1String("node")) for (const Node *n : nodePaths()) ex.insert(n->id);
        buildSnapper(ex);
    }
    m_pressBounds = QRectF();
    if (liveWidgetPress(tool, v, m_pressDoc, mods)) return;
    if (isPointTool(tool)) { pointToolPress(v, mods); return; }
    if (tool == QLatin1String("magicwand")) { magicWandPress(m_pressDoc, mods); return; }
    if (extraToolPress(tool, v, m_pressDoc, mods)) return;

    if (tool == QLatin1String("select") || tool == QLatin1String("node")) {
        const int h = (tool == QLatin1String("select") && m_backend->selectedCount() > 0) ? handleAt(v) : -1;
        const int gi = h < 0 ? guideAt(v) : -1;
        if (gi >= 0) {
            m_guideIndex = gi;
            m_guidesBefore = m_backend->document()->guides;
            buildGuideSnapper();
            setMode(Mode::DragGuide);
            emit guidesChanged();
            return;
        }
    }

    if (tool == QLatin1String("select")) {
        if (m_backend->selectedCount() > 0) {
            m_handle = handleAt(v);
            if (m_handle >= 8) { buildSelectionSnapper(false); m_pressBounds = m_backend->selectionBounds(); setMode(Mode::Rotate); m_backend->beginEdit(); return; }
            if (m_handle >= 0) {
                buildSelectionSnapper(false);
                // One area text: its handles change the frame, the type stays its size.
                const auto sel = m_backend->selectedNodes();
                if (sel.size() == 1 && sel.front()->type == NodeType::Text && sel.front()->text.kind == TextData::Area) {
                    m_frameNode = sel.front()->id; m_frameBefore = sel.front()->props();
                    setMode(Mode::TextFrame);
                    return;
                }
                m_pressBounds = m_backend->selectionBounds(); setMode(Mode::Scale); m_backend->beginEdit(); return;
            }
        }
        const QString id = m_backend->hitTest(m_pressDoc, tol);
        if (!id.isEmpty()) {
            m_pressHit = true;
            m_pressId = id;
            if (mods & Qt::ShiftModifier) { m_backend->select(id, true); m_pressToggled = true; }
            else if (!m_backend->selectedIds().contains(id)) m_backend->select(id, false);
            // The selection may have just changed: exclude it, then remember its box.
            buildSelectionSnapper(true);
            m_pressBounds = m_backend->selectionBounds();
            setMode(Mode::Move);
            return;
        }
        m_marquee = QRectF(m_pressDoc, m_pressDoc);
        setMode(Mode::Marquee);
        return;
    }

    if (tool == QLatin1String("node")) {
        QString hitNode; int s = -1, i = -1; bool in = false;
        // A live shape (rectangle, ellipse, star…) has no anchors of its own: when
        // the press lands on one that is selected, it becomes a path first, as the
        // Add Anchor and Scissors tools already do, and the press is undone if it
        // turns out not to be on an anchor or handle.
        if (!handleOfAnchorAt(v, &hitNode, &s, &i, &in) && !anchorAt(v, &hitNode, &s, &i)) {
            const QString over = m_backend->hitTest(m_pressDoc, tol, true);
            if (Node *live = over.isEmpty() ? nullptr : m_backend->document()->find(over); live && m_backend->selectedIds().contains(over)
                && live->hasOwnStyle() && live->type != NodeType::Path && live->type != NodeType::Text && live->type != NodeType::Image && !live->isUse()) {
                // Anchors sit on the outline: a press well inside the shape is
                // on none and converts nothing. A conversion that turns out
                // not to be wanted was never asked for, so it is taken out of
                // the history rather than left waiting in Redo.
                UndoStack *st = m_backend->document()->undoStack();
                const int before = st->index();
                StrokeStyle reach; reach.width = tol * 6; reach.cap = Qt::RoundCap; reach.join = Qt::RoundJoin;
                if (Geometry::strokeOutline(live->worldPath(), reach).contains(m_pressDoc)) {
                    m_backend->selectIds({over}); m_backend->convertToPath();
                    if (st->index() == before + 1 && !handleOfAnchorAt(v, &hitNode, &s, &i, &in) && !anchorAt(v, &hitNode, &s, &i)) {
                        m_ownUndo = true; m_backend->undo(); m_ownUndo = false;
                        if (st->index() == before && st->count() > before) { const_cast<QUndoCommand *>(st->command(before))->setObsolete(true); st->redo(); }
                    }
                }
            }
        }
        if (handleOfAnchorAt(v, &hitNode, &s, &i, &in)) {
            m_anchorNode = hitNode;
            snapshotAnchorNodes(true);
            m_dragSub = s; m_dragIdx = i; m_dragIn = in;
            setMode(Mode::DragHandle);
            return;
        }
        if (anchorAt(v, &hitNode, &s, &i)) {
            const AnchorRef key{hitNode, s, i};
            if (mods & Qt::ShiftModifier) { if (m_anchors.contains(key)) m_anchors.removeAll(key); else m_anchors.append(key); }
            else if (!m_anchors.contains(key)) { m_anchors.clear(); m_anchors.append(key); }
            m_anchorNode = hitNode;
            emit anchorsChanged();
            snapshotAnchorNodes();
            m_dragSub = s; m_dragIdx = i;
            setMode(Mode::DragAnchor);
            update();
            return;
        }
        const QString id = m_backend->hitTest(m_pressDoc, tol, true);
        if (!id.isEmpty()) {
            // Direct selection reaches inside groups: pick the leaf under the pointer.
            QString leaf = id;
            std::vector<Node *> all; m_backend->document()->find(id)->collect(all);
            for (auto it = all.rbegin(); it != all.rend(); ++it) if ((*it)->isShape() && !(*it)->isLivePaintFace() && Geometry::hitTest(*it, m_pressDoc, tol) && m_backend->document()->clipAllows(*it, m_pressDoc)) { leaf = (*it)->id; break; }
            // Shift adds the path to what is being edited; a plain click starts over with it.
            const bool add = mods & Qt::ShiftModifier;
            if (add) { if (!m_backend->selectedIds().contains(leaf)) m_backend->select(leaf, true); }
            else m_backend->select(leaf, false);
            // A symbol instance: the part under the pointer becomes the subject of the fill and stroke controls.
            if (const Node *ln = m_backend->document()->find(leaf); ln && ln->isUse()) {
                const QString part = m_backend->partAt(leaf, m_pressDoc, tol);
                if (!part.isEmpty()) m_backend->selectPart(leaf, part); else m_backend->clearPartSelection();
            }
            m_anchorNode = leaf;
            if (!add) m_anchors.clear();
            emit anchorsChanged();
            // Dragging a shape with the node tool moves it whole.
            m_pressHit = true; m_pressId = leaf;
            { QSet<QString> ex; for (const QString &sid : m_backend->selectedIds()) ex.insert(sid); buildSnapper(ex); }
            m_pressBounds = m_backend->selectionBounds();
            setMode(Mode::Move);
            return;
        }
        // Empty space: a marquee over anchors (Shift keeps what is selected).
        if (!(mods & Qt::ShiftModifier)) { m_backend->clearSelection(); clearAnchors(); }
        m_marquee = QRectF(m_pressDoc, m_pressDoc);
        setMode(Mode::Marquee);
        return;
    }

    if (tool == QLatin1String("pen")) {
        const QPointF d = (m_penActive && !m_pen.subs.isEmpty() && !m_pen.subs.last().anchors.isEmpty()) ? snapFrom(m_pen.subs.last().anchors.last().p, m_pressDoc) : snap(m_pressDoc);
        if (m_penActive && m_pen.anchorCount() >= 2) {
            const QPointF first = docToView(m_pen.subs.first().anchors.first().p);
            if (QLineF(first, v).length() <= kAnchor * 1.5) { penFinish(true); return; }
        }
        // Alt on the last anchor or its handle breaks the pair: the drag moves the
        // out-handle alone and the in-handle stays where it is.
        m_penBreak = false;
        if (m_penActive && (mods & Qt::AltModifier) && !m_pen.subs.isEmpty() && !m_pen.subs.last().anchors.isEmpty()) {
            const Anchor &last = m_pen.subs.last().anchors.last();
            if (QLineF(docToView(last.p), v).length() <= kAnchor * 1.5 || QLineF(docToView(last.out), v).length() <= kAnchor * 1.5) {
                m_penBreak = true; m_penHasHover = false;
                setMode(Mode::PenDrag);
                update();
                return;
            }
        }
        if (!m_penActive) { m_pen = PathData(); m_pen.subs.append(SubPath()); m_penActive = true; }
        m_pen.subs.last().anchors.append(Anchor::at(d));
        m_penHasHover = false;
        setMode(Mode::PenDrag);
        emit penChanged();
        update();
        return;
    }

    if (tool == QLatin1String("perspective")) { perspectivePress(v); return; }
    if (tool == QLatin1String("puppet")) { puppetPress(v,int(mods)); return; }
    if (tool == QLatin1String("gradient")) {
        if (freeformPress(v,int(mods))) return;
        // A pattern fill: the annotator moves, scales or rotates the tiling.
        auto beginPattern = [&](const Node *pn, int part) {
            QPointF centre;
            if (!patternTile(&m_patTile, &centre, nullptr)) return false;
            m_patNode = pn->id; m_patBefore = pn->props(); m_patStart = pn->style.fill.patternTransform; m_patCentreLocal = centre;
            m_pivotLabel.clear();
            setMode(part == 1 ? Mode::PatternScale : part == 2 ? Mode::PatternRotate : Mode::PatternMove);
            update();
            return true;
        };
        {
            const Node *pn = nullptr;
            if (patternTile(nullptr, nullptr, &pn)) {
                const int pp = patternPartAt(v);
                if (pp >= 0 && beginPattern(pn, pp)) return;
                if (pp < 0 && Geometry::hitTest(pn, m_pressDoc, tol) && beginPattern(pn, 0)) return;
            }
        }
        const int part = gradientPartAt(v);
        Node *n = m_backend->selectedNodes().empty() ? nullptr : m_backend->selectedNodes().front();
        if (part >= 0 && n) {
            m_gradNode = n->id; m_gradBefore = n->props(); m_gradPart = part;
            if (part >= 2) { m_backend->setSelectedStop(part - 2); setMode(Mode::GradientStopDrag); }
            else {
                const QVariantList l = m_backend->gradientLine(QStringLiteral("fill"));
                m_gradA = QPointF(l[0].toDouble(), l[1].toDouble()); m_gradB = QPointF(l[2].toDouble(), l[3].toDouble());
                setMode(Mode::GradientHandle);
            }
            update();
            return;
        }
        // Press on a shape: select it (a gradient fill is applied if it has none) and draw a new line.
        const QString id = m_backend->hitTest(m_pressDoc, tol);
        if (id.isEmpty()) { m_backend->clearSelection(); return; }
        QString leaf = id;
        std::vector<Node *> all; m_backend->document()->find(id)->collect(all);
        for (auto it = all.rbegin(); it != all.rend(); ++it) if ((*it)->isShape() && Geometry::hitTest(*it, m_pressDoc, tol) && m_backend->document()->clipAllows(*it, m_pressDoc)) { leaf = (*it)->id; break; }
        if (!m_backend->selectedIds().contains(leaf) || m_backend->selectedCount() != 1) m_backend->select(leaf, false);
        Node *shape = m_backend->document()->find(leaf);
        if (!shape || shape->type == NodeType::Line || shape->type == NodeType::Image) return;
        if (shape->style.fill.isPattern()) { const Node *pn = nullptr; if (patternTile(nullptr, nullptr, &pn) && beginPattern(pn, 0)) return; }
        if (shape->style.fill.isMesh()) return;   // the Mesh tool edits a mesh; the Gradient tool leaves it be
        if (m_backend->freeformActive()) { freeformPress(v,int(mods)); return; }
        if (!shape->style.fill.isGradient()) m_backend->setPaintKind(QStringLiteral("fill"), QStringLiteral("linear"));
        if (!shape->style.fill.isGradient()) return;
        m_gradNode = leaf; m_gradBefore = shape->props();
        m_gradA = m_gradB = snap(m_pressDoc);
        setMode(Mode::GradientDraw);
        update();
        return;
    }

    if (tool == QLatin1String("mesh")) {
        const Node *mn = nullptr; QTransform toDoc;
        if (meshOf(&mn, &toDoc)) {
            const int h = meshHandleAt(v);
            if (h >= 0) { m_meshNode = mn->id; m_meshBefore = mn->props(); m_meshHandle = h; m_meshToDoc = toDoc; setMode(Mode::MeshHandle); update(); return; }
            const int ci = meshCornerAt(v);
            if (ci >= 0) {
                if (mods & Qt::AltModifier) { m_backend->meshRemoveLines(mn->id, ci); update(); return; }
                m_backend->setSelectedMeshCorner(ci);
                m_meshNode = mn->id; m_meshBefore = mn->props(); m_meshToDoc = toDoc;
                setMode(Mode::MeshCorner); update(); return;
            }
            // Inside the mesh: a row and a column through the point (Shift: row only, Ctrl: column only).
            if ((Backend::meshTargetFor(mn) == QLatin1String("stroke") ? mn->style.stroke.paint : mn->style.fill).mesh.patchAt(toDoc.inverted().map(m_pressDoc), nullptr, nullptr)) {
                m_backend->meshAddLines(mn->id, m_pressDoc, !(mods & Qt::ControlModifier), !(mods & Qt::ShiftModifier));
                update(); return;
            }
        }
        const QString id = m_backend->hitTest(m_pressDoc, tol);
        if (id.isEmpty()) { m_backend->clearSelection(); update(); return; }
        QString leaf = id;
        std::vector<Node *> all; m_backend->document()->find(id)->collect(all);
        for (auto it = all.rbegin(); it != all.rend(); ++it) if ((*it)->isShape() && Geometry::hitTest(*it, m_pressDoc, tol) && m_backend->document()->clipAllows(*it, m_pressDoc)) { leaf = (*it)->id; break; }
        if (!m_backend->selectedIds().contains(leaf) || m_backend->selectedCount() != 1) m_backend->select(leaf, false);
        Node *shape = m_backend->document()->find(leaf);
        if (!shape || shape->type == NodeType::Line || shape->type == NodeType::Image || shape->type == NodeType::Use) return;
        if (!shape->style.fill.isMesh() && !shape->style.stroke.paint.isMesh()) m_backend->meshAt(leaf, m_pressDoc);
        update();
        return;
    }

    if (tool == QLatin1String("envelope")) {
        const Node *en = nullptr; int ei = -1; QTransform toDoc;
        if (envelopeOf(&en, &ei, nullptr, &toDoc)) {
            const int h = envelopeHandleAt(v);
            if (h >= 0) { m_envNode = en->id; m_envEffect = ei; m_envHandle = h; m_envBefore = en->props(); m_envToDoc = toDoc; setMode(Mode::EnvelopeHandle); update(); return; }
            const int ci = envelopeCornerAt(v);
            if (ci >= 0) { m_envCorner = ci; m_envNode = en->id; m_envEffect = ei; m_envBefore = en->props(); m_envToDoc = toDoc; setMode(Mode::EnvelopeCorner); update(); return; }
        }
        const QString id = m_backend->hitTest(m_pressDoc, tol);
        if (id.isEmpty()) { m_backend->clearSelection(); update(); return; }
        m_backend->select(id, false);
        m_envCorner = 0;
        if (Backend::envelopeIndex(m_backend->document()->find(id)) < 0) m_backend->setStatus(QStringLiteral("No envelope on this object yet: Object ▸ Envelope Distort ▸ Make with Mesh…"));
        update();
        return;
    }

    if (tool == QLatin1String("touchtype")) {
        Node *sel = m_backend->selectedNodes().size() == 1 ? m_backend->selectedNodes().front() : nullptr;
        Node *text = sel && sel->type == NodeType::Text ? sel : nullptr;
        if (text && text->id == m_touchNode && m_touchGlyph >= 0 && !(mods & Qt::AltModifier)) {
            const int part = touchPartAt(v);
            if (part >= 0) {
                Node *head = m_backend->textHead(text);
                m_touchBefore = head->props();
                m_touchStart = head->text.propsAt(m_touchGlyph);
                QPolygonF box; touchBox(text, m_touchGlyph, &box, &m_touchOrigin);
                if (part >= 1 && part <= 4 && box.size() >= 4) { m_touchCorner = box[part - 1]; m_touchAnchor = box[(part + 1) % 4]; }
                setMode(part == 0 ? Mode::TouchMove : part == 5 ? Mode::TouchRotate : Mode::TouchScale);
                update();
                return;
            }
        }
        // Pick a character: on any text under the pointer.
        const QString id = m_backend->hitTest(m_pressDoc, tol);
        Node *hit = id.isEmpty() ? nullptr : m_backend->document()->find(id);
        if (hit && hit->type != NodeType::Text) { std::vector<Node *> all; hit->collect(all); hit = nullptr; for (Node *c : all) if (c->type == NodeType::Text && Geometry::hitTest(c, m_pressDoc, tol)) { hit = c; break; } }
        if (!hit) { m_backend->clearSelection(); m_touchNode.clear(); m_touchGlyph = -1; update(); return; }
        const int g = glyphAt(hit, m_pressDoc);
        if (g < 0) { update(); return; }
        m_backend->select(hit->id, false);
        m_touchNode = hit->id; m_touchGlyph = g;
        Node *head = m_backend->textHead(hit);
        if (mods & Qt::AltModifier) {
            // Alt+click puts the character back where the font had it.
            const NodeProps before = head->props(); NodeProps after = before;
            after.text.applyRun(g, 1, {{QStringLiteral("dx"), QVariant()}, {QStringLiteral("dy"), QVariant()}, {QStringLiteral("glyphScale"), QVariant()}, {QStringLiteral("glyphRotate"), QVariant()}});
            if (after != before) m_backend->commitProps(head->id, before, after, QStringLiteral("Reset Character"));
            update();
            return;
        }
        m_touchBefore = head->props();
        m_touchStart = head->text.propsAt(g);
        QPolygonF box; touchBox(hit, g, &box, &m_touchOrigin);
        setMode(Mode::TouchMove);
        update();
        return;
    }

    if (tool == QLatin1String("livepaint")) {
        if(m_backend->livePaintEdges()) {
            const int edge=m_backend->livePaintEdgeAt(m_pressDoc,8/m_zoom);
            if(edge>=0){m_backend->paintLivePaintEdge(edge,mods&Qt::AltModifier);update();return;}
        }
        const int r = m_backend->shapeRegionAt(m_pressDoc);
        if (r >= 0 && !m_backend->livePaintEdges()) { if (mods & Qt::AltModifier) m_backend->sampleRegion(r); else m_backend->paintRegion(r); update(); return; }
        // Off the regions: pick the shapes to work on (Shift adds) and start again.
        const QString id = m_backend->hitTest(m_pressDoc, tol);
        if (id.isEmpty()) { m_backend->clearSelection(); m_backend->endShapeBuilder(); update(); return; }
        m_backend->select(id, mods & Qt::ShiftModifier);
        m_backend->endShapeBuilder();
        m_backend->beginShapeBuilder();
        update();
        return;
    }

    if (tool == QLatin1String("shapebuilder")) {
        m_shapePicked.clear();
        const int r = m_backend->shapeRegionAt(m_pressDoc);
        if (r >= 0) m_shapePicked << r;
        setMode(Mode::ShapeBuild);
        update();
        return;
    }

    if (tool == QLatin1String("pencil")) {
        beginStroke();
        setMode(Mode::Pencil);
        return;
    }

    if (tool == QLatin1String("curvature")) {
        const QPointF d = (m_curveActive && !m_curve.isEmpty()) ? snapFrom(m_curve.last(), m_pressDoc) : snap(m_pressDoc);
        if (m_curveActive && m_curve.size() >= 2 && QLineF(docToView(m_curve.first()), v).length() <= kAnchor * 1.5) { curvatureFinish(true); return; }
        if (!m_curveActive) { m_curve.clear(); m_curveCorner.clear(); m_curveActive = true; }
        m_curve << d;
        m_curveCorner << bool(mods & Qt::AltModifier);
        m_penHasHover = false;
        emit penChanged();
        update();
        return;
    }

    if (tool == QLatin1String("reshape")) {
        // Grab a selected path where the pointer is (the path under the
        // pointer when nothing is selected); a grab on a segment gets an
        // anchor there, so that point follows the pointer exactly.
        std::vector<Node *> paths = nodePaths();
        if (paths.empty()) {
            const QString hit = m_backend->hitTest(m_pressDoc, 6.0 / m_zoom);
            if (!hit.isEmpty()) { m_backend->selectIds({hit}); paths = nodePaths(); }
        }
        Node *best = nullptr; int bsub = -1, bidx = -1; qreal bt = 0, bdist = 1e18;
        for (Node *n : paths) {
            int sub, idx; qreal t;
            const qreal dist = pathViewDistance(n, v, &sub, &idx, &t);
            if (dist < bdist) { bdist = dist; best = n; bsub = sub; bidx = idx; bt = t; }
        }
        if (!best || bdist > kHitTol * 2) { m_backend->setStatus(tr("Reshape: press on a path and drag to pull it; Radius in the options bar sets how far the pull reaches")); return; }
        m_reshapeNode = best->id;
        m_reshapeBefore = best->props();
        PathData pd = best->path;
        if (bt > 0.02 && bt < 0.98) { pd.insertAnchor(bsub, bidx, bt); ++bidx; }
        else if (bt >= 0.98) bidx = (bidx + 1) % pd.subs[bsub].anchors.size();   // the segment's far end
        m_reshapeStart = pd;
        m_reshapeGrab = best->worldTransform().map(pd.subs[bsub].anchors[bidx].p);
        best->path = pd;
        setMode(Mode::Reshape);
        update();
        return;
    }
    if (tool == QLatin1String("smooth")) {
        // Works on the selected paths; with nothing selected, the path under
        // the pointer is selected first.
        bool any = false;
        for (const Node *n : m_backend->selectedNodes()) if (n->hasOwnStyle() || !n->isUse()) { any = true; break; }
        if (!any) {
            const QString hit = m_backend->hitTest(m_pressDoc, 6.0 / m_zoom);
            if (!hit.isEmpty()) m_backend->selectIds({hit});
            else { m_backend->setStatus(tr("Smooth: select a path, then drag along the anchors to smooth")); return; }
        }
        beginStroke();
        setMode(Mode::Smooth);
        return;
    }
    if (tool == QLatin1String("brush") || tool == QLatin1String("knife") || tool == QLatin1String("eraser") || tool == QLatin1String("blob") || tool == QLatin1String("calligraphy")) {
        beginStroke();
        setMode(tool == QLatin1String("brush") ? Mode::Brush : tool == QLatin1String("knife") ? Mode::Knife : tool == QLatin1String("eraser") ? Mode::Erase : tool == QLatin1String("blob") ? Mode::Blob : Mode::Calligraphy);
        return;
    }

    if (tool == QLatin1String("lasso")) {
        beginStroke();
        setMode(Mode::Lasso);
        return;
    }
    if (isPivotTool(tool)) {
        // Nothing selected: the object under the pointer becomes the subject.
        if (m_backend->selectedCount() == 0) { const QString id = m_backend->hitTest(m_pressDoc, tol); if (!id.isEmpty()) m_backend->select(id, false); }
        if (m_backend->selectedCount() == 0) { m_backend->setStatus(QStringLiteral("%1 tool: select something first, or click an object").arg(m_backend->toolLabel())); return; }
        m_pressBounds = m_backend->selectionBounds();
        m_pivotAtPress = m_backend->transformPivot();
        m_pivotCopy = mods & Qt::AltModifier;
        m_pivotLabel.clear();
        setMode(tool == QLatin1String("rotate") ? Mode::PivotRotate : tool == QLatin1String("scale") ? Mode::PivotScale : tool == QLatin1String("shear") ? Mode::PivotShear : Mode::PivotReflect);
        return;
    }
    if (tool == QLatin1String("freetransform")) {
        // One box for everything: handles scale, the zones outside the
        // corners rotate, Ctrl on a side handle shears, Ctrl on a corner (or
        // the Perspective / Distort modes) reshapes the box into a quad.
        if (m_backend->selectedCount() > 0) {
            m_handle = handleAt(v);
            if (m_handle >= 8) { m_pressBounds = m_backend->selectionBounds(); setMode(Mode::Rotate); m_backend->beginEdit(); return; }
            if (m_handle >= 0) {
                m_pressBounds = m_backend->selectionBounds();
                const bool corner = m_handle % 2 == 0, ctrl = mods & Qt::ControlModifier;
                const QString fm = m_backend->freeTransformMode();
                if (corner && (ctrl || fm != QLatin1String("free"))) {
                    const QRectF b = m_pressBounds;
                    m_distortFrom.clear();
                    m_distortFrom << b.topLeft() << b.topRight() << b.bottomRight() << b.bottomLeft();
                    m_distortTo = m_distortFrom;
                    m_distortPerspective = !ctrl && fm == QLatin1String("perspective");
                    setMode(Mode::Distort); m_backend->beginEdit(); return;
                }
                if (!corner && ctrl) { m_pivotLabel.clear(); setMode(Mode::FreeShear); m_backend->beginEdit(); return; }
                setMode(Mode::Scale); m_backend->beginEdit(); return;
            }
        }
        const QString id = m_backend->hitTest(m_pressDoc, tol);
        if (!id.isEmpty()) {
            m_pressHit = true;
            m_pressId = id;
            if (mods & Qt::ShiftModifier) { m_backend->select(id, true); m_pressToggled = true; }
            else if (!m_backend->selectedIds().contains(id)) m_backend->select(id, false);
            { QSet<QString> ex; for (const QString &sid : m_backend->selectedIds()) ex.insert(sid); buildSnapper(ex); }
            m_pressBounds = m_backend->selectionBounds();
            setMode(Mode::Move);
            return;
        }
        m_marquee = QRectF(m_pressDoc, m_pressDoc);
        setMode(Mode::Marquee);
        return;
    }
    if (tool == QLatin1String("measure")) {
        m_measureA = m_measureB = snap(m_pressDoc);
        m_measureShown = true;
        setMode(Mode::Measure);
        update();
        return;
    }

    if (tool == QLatin1String("width")) {
        // The stroked shape under the pointer; its selection follows.
        const QString id = m_backend->hitTest(m_pressDoc, tol * 3);
        Node *hit = id.isEmpty() ? nullptr : m_backend->document()->find(id);
        if (hit && !hit->hasOwnStyle()) { std::vector<Node *> all; hit->collect(all); hit = nullptr; for (auto it = all.rbegin(); it != all.rend(); ++it) if ((*it)->hasOwnStyle() && Geometry::hitTest(*it, m_pressDoc, tol * 3)) { hit = *it; break; } }
        if (!hit || hit->style.stroke.paint.kind == Paint::None || hit->style.stroke.width <= 0) { m_backend->setStatus(QStringLiteral("Width tool: drag on a stroked path to set its width there; Alt+click a point to remove it")); return; }
        m_backend->selectIds({hit->id});
        const QPainterPath local = hit->paintPath();
        const QPointF localPt = hit->worldTransform().inverted().map(m_pressDoc);
        QPointF nearest;
        const qreal t = Geometry::positionAlong(local, localPt, &nearest);
        m_widthNode = hit->id; m_widthBefore = hit->props();
        m_widthAnchor = hit->worldTransform().map(nearest);
        // Reuse a point within 2 % of the path, otherwise insert one in order.
        QList<QPointF> &prof = hit->style.stroke.profile;
        m_widthIndex = -1;
        for (int i = 0; i < prof.size(); ++i) if (std::abs(prof[i].x() - t) < 0.02) { m_widthIndex = i; break; }
        if (mods & Qt::AltModifier) {
            if (m_widthIndex >= 0) { prof.removeAt(m_widthIndex); m_backend->commitProps(hit->id, m_widthBefore, hit->props(), QStringLiteral("Remove Width Point")); }
            m_widthNode.clear(); update(); return;
        }
        if (m_widthIndex < 0) {
            const qreal f = hit->style.stroke.factorAt(t);
            int at = 0; while (at < prof.size() && prof[at].x() < t) ++at;
            prof.insert(at, QPointF(t, f));
            m_widthIndex = at;
        }
        setMode(Mode::WidthDrag);
        update();
        return;
    }

    if (tool == QLatin1String("eyedropper")) {
        // A picture is hit anywhere in its box but has no fill or stroke to give or take.
        const QString over = m_backend->hitTest(m_pressDoc, 3.0);
        const Node *top = over.isEmpty() ? nullptr : m_backend->document()->find(over);
        if (top && !top->hasOwnStyle()) { std::vector<Node *> all; m_backend->document()->find(over)->collect(all); top = nullptr; for (auto it = all.rbegin(); it != all.rend(); ++it) if ((*it)->hasOwnStyle() && Geometry::hitTest(*it, m_pressDoc, 3.0)) { top = *it; break; } }
        if (top && top->type == NodeType::Image) { m_backend->setStatus(QStringLiteral("Eyedropper: a picture has no fill or stroke to sample")); return; }
        if (mods & Qt::AltModifier) m_backend->applyAppearanceTo(m_pressDoc);
        else m_backend->sampleAppearance(m_pressDoc);
        return;
    }

    if (tool == QLatin1String("roundedrect") || isGridOrArc(tool) || tool == QLatin1String("rect") || tool == QLatin1String("ellipse") || tool == QLatin1String("line") || tool == QLatin1String("polygon") || tool == QLatin1String("star") || tool == QLatin1String("spiral") || tool == QLatin1String("arrow") || tool == QLatin1String("callout")) {
        m_perspectiveDraw=m_backend->perspectiveActive() && m_backend->perspectiveGrid().drawing;
        m_drawPlane=m_backend->perspectiveGrid();
        QPointF start=snap(m_pressDoc);
        if (m_perspectiveDraw && !m_drawPlane.unproject(start,&start)) { m_backend->setStatus(tr("Start drawing on the visible side of the perspective plane.")); return; }
        m_drawP1 = m_drawP2 = start;
        m_drawRect = QRectF(m_drawP1, m_drawP1);
        setMode(Mode::Draw);
        return;
    }

    if (tool == QLatin1String("text")) {
        m_perspectiveDraw=false;
        // On existing text: edit it. Elsewhere: a click places point text, a
        // drag draws an area text frame (decided on release).
        // Text inside a group is edited where it is: the group is not in the way.
        QString id = m_backend->hitTestText(m_pressDoc, tol);
        if (id.isEmpty()) id = m_backend->hitTest(m_pressDoc, tol);
        if (Node *hit = id.isEmpty() ? nullptr : m_backend->document()->find(id); hit && hit->type == NodeType::Text) {
            m_backend->select(id, false);
            emit textPlaced(id, false);
            return;
        }
        m_drawP1 = m_drawP2 = snap(m_pressDoc);
        m_drawRect = QRectF(m_drawP1, m_drawP1);
        setMode(Mode::Draw);
        return;
    }

    if (tool == QLatin1String("artboard")) {
        m_perspectiveDraw=false;
        // A handle resizes the board, its body moves it (a click without a
        // drag opens its editor on release), empty space draws a new one.
        int ai = -1;
        const int h = artboardHandleAt(v, &ai);
        if (h >= 0) {
            m_abIndex = ai; m_abHandle = h; m_abBefore = m_backend->document()->artboards[ai].rect;
            setMode(Mode::ArtboardResize);
            return;
        }
        ai = m_backend->document()->artboardAt(m_pressDoc);
        if (ai >= 0) {
            m_abIndex = ai; m_abHandle = -1; m_abBefore = m_backend->document()->artboards[ai].rect;
            setMode(Mode::ArtboardMove);
            return;
        }
        m_drawP1 = m_drawP2 = snap(m_pressDoc, true);
        setMode(Mode::ArtboardDraw);
        return;
    }
}

void VectorCanvas::moveTo(const QPointF &v, Qt::KeyboardModifiers mods) {
    if (!m_backend) return;
    // What one pointer move costs on the GUI thread: hit testing, the live
    // edit, and every signal the edit sends to the panels. Separate from the
    // render thread's preparation, which `lastPrepareMs` reports.
    QElapsedTimer pointerTimer; pointerTimer.start();
    struct Record {
        VectorCanvas *canvas; QElapsedTimer &timer;
        ~Record() { canvas->m_pointerMs = timer.nsecsElapsed() / 1e6; canvas->m_pointerDone = frameClock().nsecsElapsed(); }
    } record{this, pointerTimer};
    const bool localEdit = !m_sceneDirty || !m_localNodeChanges.isEmpty();
    // Some live tools change node fields before the backend commits an undo
    // command. Invalidate those explicitly; transient previews only redraw
    // their overlay. View transforms are part of the artwork cache key.
    switch (m_mode) {
    case Mode::None: case Mode::Pan: case Mode::Marquee: case Mode::Draw: case Mode::Move:
    case Mode::PenDrag: case Mode::ArtboardDraw: case Mode::Zoom:
    case Mode::DragGuide: case Mode::NewGuide: case Mode::Pencil:
    case Mode::ShapeBuild: case Mode::Brush: case Mode::Knife:
    case Mode::Erase: case Mode::Blob: case Mode::Smooth: case Mode::Calligraphy:
    case Mode::Lasso: case Mode::Measure:
    case Mode::Join: case Mode::Shaper: case Mode::SliceDraw: case Mode::SliceMove: case Mode::SliceResize: case Mode::GraphDraw: break;
    default:
        if (m_mode == Mode::DragAnchor && m_anchorTransformOnly) {
            m_localNodeChanges.clear(); m_committedTransforms.clear(); m_committedTranslation.reset();
            m_pdfTransformOnly = !m_sceneDirty || m_pdfTransformOnly;
            m_sceneDirty = true;
            break;
        }
        m_localNodeChanges.clear(); m_committedTransforms.clear(); m_committedTranslation.reset(); m_pdfTransformOnly = false; m_sceneDirty = true;
        if(localEdit) {
            if (m_mode == Mode::DragHandle || m_mode == Mode::ConvertAnchor)
                m_localNodeChanges = m_anchorNode.isEmpty() ? QStringList{} : QStringList{m_anchorNode};
            else if (m_mode == Mode::DragAnchor)
                m_localNodeChanges = m_anchorBefore.keys();
            else if(m_mode==Mode::MeshCorner || m_mode==Mode::MeshHandle) m_localNodeChanges={m_meshNode};
        }
        break;
    }
    m_pointer = viewToDoc(v);
    emit pointerChanged();
    const QPointF dView = v - m_lastView;
    m_lastView = v;
    const QPointF cur = viewToDoc(v);
    if (!m_dragStarted && QLineF(m_pressView, v).length() > kDragThreshold) m_dragStarted = true;

    switch (m_mode) {
    case Mode::Pan: panBy(dView.x(), dView.y()); break;
    case Mode::Move: {
        if (!m_dragStarted) break;
        if (!m_backend->editing()) {
            // The copy and the move that follows are one undo step.
            if (mods & Qt::AltModifier) { openCopyMacro(QStringLiteral("Move Copy")); m_backend->duplicateSelection(); }
            m_backend->beginEdit(mods & Qt::AltModifier);
        }
        QPointF d = cur - m_pressDoc;
        const bool lockY = (mods & Qt::ShiftModifier) && std::abs(d.x()) > std::abs(d.y());
        const bool lockX = (mods & Qt::ShiftModifier) && !lockY;
        if (lockY) d.setY(0);
        if (lockX) d.setX(0);
        // Snap the moving box (edges, centre, equal gaps), not the pointer.
        m_snapLines.clear();
        m_snapGaps.clear();
        if (!m_pressBounds.isNull()) {
            QList<SnapLine> lines;
            QList<SnapGap> gaps;
            const QPointF sd = m_snapper.snapRect(m_pressBounds.translated(d), &lines, &gaps);
            if (!lockX) { d.rx() += sd.x(); for (const SnapLine &l : lines) if (!l.horizontal) m_snapLines.append(l); for (const SnapGap &g : gaps) if (g.horizontal) m_snapGaps.append(g); }
            if (!lockY) { d.ry() += sd.y(); for (const SnapLine &l : lines) if (l.horizontal) m_snapLines.append(l); for (const SnapGap &g : gaps) if (!g.horizontal) m_snapGaps.append(g); }
        }
        m_backend->setEditTransform(QTransform::fromTranslate(d.x(), d.y()));
        break;
    }
    case Mode::Scale: {
        const QRectF b = m_pressBounds;
        if (b.width() <= 0 || b.height() <= 0) break;
        static const qreal fx[8] = {0, 0.5, 1, 1, 1, 0.5, 0, 0};
        static const qreal fy[8] = {0, 0, 0, 0.5, 1, 1, 1, 0.5};
        const bool centre = mods & Qt::AltModifier;
        const QPointF anchor = centre ? b.center() : QPointF(b.x() + b.width() * (1 - fx[m_handle]), b.y() + b.height() * (1 - fy[m_handle]));
        const QPointF handlePt(b.x() + b.width() * fx[m_handle], b.y() + b.height() * fy[m_handle]);
        const QPointF target = snap(handlePt + (cur - m_pressDoc));
        qreal sx = fx[m_handle] == 0.5 ? 1 : (target.x() - anchor.x()) / (handlePt.x() - anchor.x());
        qreal sy = fy[m_handle] == 0.5 ? 1 : (target.y() - anchor.y()) / (handlePt.y() - anchor.y());
        if (mods & Qt::ShiftModifier) { const qreal s = fx[m_handle] == 0.5 ? sy : fy[m_handle] == 0.5 ? sx : (std::abs(sx) > std::abs(sy) ? sx : sy); sx = fx[m_handle] == 0.5 ? s : s; sy = fy[m_handle] == 0.5 ? s : s; if (fx[m_handle] == 0.5) sx = std::abs(s); if (fy[m_handle] == 0.5) sy = std::abs(s); }
        if (!std::isfinite(sx) || std::abs(sx) < 1e-4) sx = 1e-4;
        if (!std::isfinite(sy) || std::abs(sy) < 1e-4) sy = 1e-4;
        const QTransform t = QTransform::fromTranslate(-anchor.x(), -anchor.y()) * QTransform::fromScale(sx, sy) * QTransform::fromTranslate(anchor.x(), anchor.y());
        m_backend->setEditTransform(t);
        break;
    }
    case Mode::WidthDrag: {
        Node *n = m_backend->document()->find(m_widthNode);
        if (!n || m_widthIndex < 0 || m_widthIndex >= n->style.stroke.profile.size()) break;
        // The pointer's distance from the path is the half-width there.
        const QTransform w = n->worldTransform();
        const qreal scale = std::max(std::hypot(w.m11(), w.m12()), std::hypot(w.m21(), w.m22()));
        const qreal half = QLineF(m_widthAnchor, cur).length() / std::max<qreal>(scale, 1e-6);
        qreal f = std::max<qreal>(0.05, 2 * half / std::max<qreal>(n->style.stroke.width, 0.01));
        if (mods & Qt::ShiftModifier) f = std::round(f * 4) / 4;
        n->style.stroke.profile[m_widthIndex].setY(f);
        update();
        break;
    }
    case Mode::TextFrame: {
        Node *n = m_backend->document()->find(m_frameNode);
        if (!n) break;
        static const qreal fx[8] = {0, 0.5, 1, 1, 1, 0.5, 0, 0};
        static const qreal fy[8] = {0, 0, 0, 0.5, 1, 1, 1, 0.5};
        // The drag in the frame's own space, so a rotated frame still resizes along its edges.
        const QTransform inv = n->worldTransform().inverted();
        const QPointF d = inv.map(snap(cur)) - inv.map(m_pressDoc);
        QRectF box = m_frameBefore.text.box;
        if (fx[m_handle] == 0) box.setLeft(std::min(box.right() - 4, box.left() + d.x()));
        else if (fx[m_handle] == 1) box.setRight(std::max(box.left() + 4, box.right() + d.x()));
        if (fy[m_handle] == 0) box.setTop(std::min(box.bottom() - 4, box.top() + d.y()));
        else if (fy[m_handle] == 1) box.setBottom(std::max(box.top() + 4, box.bottom() + d.y()));
        n->text.box = box;
        emit anchorsChanged();
        update();
        break;
    }
    case Mode::Rotate: {
        const QPointF c = m_pressBounds.center();
        const qreal a0 = std::atan2(m_pressDoc.y() - c.y(), m_pressDoc.x() - c.x());
        const qreal a1 = std::atan2(cur.y() - c.y(), cur.x() - c.x());
        qreal deg = qRadiansToDegrees(a1 - a0);
        if (mods & Qt::ShiftModifier) deg = std::round(deg / 15) * 15;
        QTransform t; t.translate(c.x(), c.y()); t.rotate(deg); t.translate(-c.x(), -c.y());
        m_backend->setEditTransform(t);
        break;
    }
    case Mode::PivotRotate:
    case Mode::PivotScale:
    case Mode::PivotShear:
    case Mode::PivotReflect: {
        if (!m_dragStarted) break;
        if (!m_backend->editing()) {
            // The drag has begun: a copy first when Alt was down, then the live edit.
            if (m_pivotCopy) { openCopyMacro(pivotModeLabel(m_mode) + QStringLiteral(" Copy")); const QPointF keep = m_pivotAtPress; m_backend->duplicateSelection(); m_backend->setTransformPivot(keep); }
            m_backend->beginEdit(m_pivotCopy);
        }
        const QPointF c = m_pivotAtPress;
        QTransform t;
        if (m_mode == Mode::PivotShear) {
            // The pressed point follows the pointer: a horizontal shear of dx over its height above the point, a vertical one of dy over its offset beside it.
            const QPointF d0 = m_pressDoc - c, d = cur - m_pressDoc;
            qreal shx = std::abs(d0.y()) > 4 ? d.x() / d0.y() : 0, shy = std::abs(d0.x()) > 4 ? d.y() / d0.x() : 0;
            if (mods & Qt::ShiftModifier) { if (std::abs(d.x()) >= std::abs(d.y())) shy = 0; else shx = 0; }   // one axis only
            const qreal lim = std::tan(qDegreesToRadians(89.0));
            shx = std::clamp(shx, -lim, lim); shy = std::clamp(shy, -lim, lim);
            t.translate(c.x(), c.y()); t.shear(shx, shy); t.translate(-c.x(), -c.y());
            const qreal ax = qRadiansToDegrees(std::atan(shx)), ay = qRadiansToDegrees(std::atan(shy));
            m_pivotLabel = std::abs(shy) < 1e-9 ? QStringLiteral("%1°").arg(formatNumber(ax, 1)) : std::abs(shx) < 1e-9 ? QStringLiteral("↕ %1°").arg(formatNumber(ay, 1)) : QStringLiteral("%1° ↕ %2°").arg(formatNumber(ax, 1), formatNumber(ay, 1));
        } else if (m_mode == Mode::PivotReflect) {
            // The axis runs through the point towards the pointer; Shift snaps it to 45°.
            qreal deg = qRadiansToDegrees(std::atan2(cur.y() - c.y(), cur.x() - c.x()));
            if (mods & Qt::ShiftModifier) deg = std::round(deg / 45) * 45;
            m_reflectAngle = deg;
            t.translate(c.x(), c.y()); t.rotate(deg); t.scale(1, -1); t.rotate(-deg); t.translate(-c.x(), -c.y());
            qreal shown = std::fmod(deg + 360, 180); if (shown > 90) shown -= 180;   // an axis has no direction
            m_pivotLabel = QStringLiteral("%1°").arg(formatNumber(shown, 1));
        } else if (m_mode == Mode::PivotRotate) {
            const qreal a0 = std::atan2(m_pressDoc.y() - c.y(), m_pressDoc.x() - c.x());
            const qreal a1 = std::atan2(cur.y() - c.y(), cur.x() - c.x());
            qreal deg = qRadiansToDegrees(a1 - a0);
            if (mods & Qt::ShiftModifier) deg = std::round(deg / 15) * 15;
            t.translate(c.x(), c.y()); t.rotate(deg); t.translate(-c.x(), -c.y());
            m_pivotLabel = QStringLiteral("%1°").arg(formatNumber(deg, 1));
        } else {
            const QPointF d0 = m_pressDoc - c, d1 = cur - c;
            const qreal r0 = std::hypot(d0.x(), d0.y());
            qreal sx = std::abs(d0.x()) > 4 ? d1.x() / d0.x() : 1, sy = std::abs(d0.y()) > 4 ? d1.y() / d0.y() : 1;
            if ((mods & Qt::ShiftModifier) && r0 > 1e-6) { const qreal s = (d1.x() * d0.x() + d1.y() * d0.y()) / (r0 * r0); sx = sy = s; }   // uniform: projection on the press ray
            if (!std::isfinite(sx) || std::abs(sx) < 1e-4) sx = 1e-4;
            if (!std::isfinite(sy) || std::abs(sy) < 1e-4) sy = 1e-4;
            t.translate(c.x(), c.y()); t.scale(sx, sy); t.translate(-c.x(), -c.y());
            m_pivotLabel = std::abs(sx - sy) < 1e-6 ? QStringLiteral("%1 %").arg(formatNumber(sx * 100, 1)) : QStringLiteral("%1 % × %2 %").arg(formatNumber(sx * 100, 1), formatNumber(sy * 100, 1));
        }
        m_backend->setEditTransform(t);
        update();
        break;
    }
    case Mode::FreeShear: {
        // The grabbed edge slides along itself about the opposite edge (Alt: about the centre).
        const QRectF b = m_pressBounds;
        if (b.width() <= 0 || b.height() <= 0) break;
        static const qreal fx[8] = {0, 0.5, 1, 1, 1, 0.5, 0, 0};
        static const qreal fy[8] = {0, 0, 0, 0.5, 1, 1, 1, 0.5};
        const QPointF handlePt(b.x() + b.width() * fx[m_handle], b.y() + b.height() * fy[m_handle]);
        const QPointF target = snap(handlePt + (cur - m_pressDoc));
        const bool centre = mods & Qt::AltModifier;
        const qreal lim = std::tan(qDegreesToRadians(89.0));
        QTransform t;
        if (fy[m_handle] != 0.5) {
            const qreal anchorY = centre ? b.center().y() : (fy[m_handle] == 0 ? b.bottom() : b.top());
            const qreal span = handlePt.y() - anchorY;
            const qreal shx = std::clamp(std::abs(span) > 1e-6 ? (target.x() - handlePt.x()) / span : 0.0, -lim, lim);
            t.translate(0, anchorY); t.shear(shx, 0); t.translate(0, -anchorY);
            m_pivotLabel = QStringLiteral("%1°").arg(formatNumber(qRadiansToDegrees(std::atan(shx)), 1));
        } else {
            const qreal anchorX = centre ? b.center().x() : (fx[m_handle] == 0 ? b.right() : b.left());
            const qreal span = handlePt.x() - anchorX;
            const qreal shy = std::clamp(std::abs(span) > 1e-6 ? (target.y() - handlePt.y()) / span : 0.0, -lim, lim);
            t.translate(anchorX, 0); t.shear(0, shy); t.translate(-anchorX, 0);
            m_pivotLabel = QStringLiteral("↕ %1°").arg(formatNumber(qRadiansToDegrees(std::atan(shy)), 1));
        }
        m_backend->setEditTransform(t);
        update();
        break;
    }
    case Mode::Distort: {
        if (m_distortFrom.size() != 4) break;
        const int k = m_handle / 2;   // handles 0, 2, 4, 6 are the corners clockwise from top-left
        const QPointF d = snap(m_distortFrom[k] + (cur - m_pressDoc)) - m_distortFrom[k];
        m_distortTo = m_distortFrom;
        m_distortTo[k] += d;
        if (m_distortPerspective) {
            // The corner's partner mirrors the move: along the same vertical
            // edge for a mostly-vertical drag, the same horizontal edge otherwise.
            if (std::abs(d.y()) >= std::abs(d.x())) m_distortTo[k == 0 ? 3 : k == 3 ? 0 : k == 1 ? 2 : 1] += QPointF(d.x(), -d.y());
            else m_distortTo[k == 0 ? 1 : k == 1 ? 0 : k == 2 ? 3 : 2] += QPointF(-d.x(), d.y());
        }
        QTransform t;
        if (QTransform::quadToQuad(m_distortFrom, m_distortTo, t)) m_backend->setEditTransform(t);
        update();
        break;
    }
    case Mode::PatternMove:
    case Mode::PatternScale:
    case Mode::PatternRotate: {
        Node *n = m_backend->document()->find(m_patNode);
        if (!n || !n->style.fill.isPattern()) break;
        const QTransform inv = n->worldTransform().inverted();
        const QPointF c = m_patCentreLocal;
        QTransform extra;
        if (m_mode == Mode::PatternMove) {
            QPointF d = cur - m_pressDoc;
            if (mods & Qt::ShiftModifier) { if (std::abs(d.x()) >= std::abs(d.y())) d.setY(0); else d.setX(0); }
            const QPointF dl = inv.map(d) - inv.map(QPointF(0, 0));
            extra = QTransform::fromTranslate(dl.x(), dl.y());
        } else if (m_mode == Mode::PatternScale) {
            const QPointF p0 = inv.map(m_pressDoc) - c, p1 = inv.map(cur) - c;
            const qreal r0 = std::hypot(p0.x(), p0.y());
            qreal f = r0 > 1e-6 ? std::hypot(p1.x(), p1.y()) / r0 : 1;
            if (mods & Qt::ShiftModifier) f = std::max<qreal>(0.1, std::round(f * 10) / 10);
            f = std::max<qreal>(f, 0.01);
            extra = QTransform::fromTranslate(-c.x(), -c.y()) * QTransform::fromScale(f, f) * QTransform::fromTranslate(c.x(), c.y());
            m_pivotLabel = QStringLiteral("%1 %").arg(formatNumber(f * 100, 1));
        } else {
            const QPointF p0 = inv.map(m_pressDoc) - c, p1 = inv.map(cur) - c;
            qreal deg = qRadiansToDegrees(std::atan2(p1.y(), p1.x()) - std::atan2(p0.y(), p0.x()));
            if (mods & Qt::ShiftModifier) deg = std::round(deg / 15) * 15;
            QTransform r; r.translate(c.x(), c.y()); r.rotate(deg); r.translate(-c.x(), -c.y());
            extra = r;
            m_pivotLabel = QStringLiteral("%1°").arg(formatNumber(deg, 1));
        }
        n->style.fill.patternTransform = m_patStart * extra;   // live, like the Width tool; committed on release
        update();
        break;
    }
    case Mode::Marquee: m_marquee = QRectF(m_pressDoc, cur).normalized(); update(); break;
    case Mode::Zoom: m_marquee = QRectF(m_pressDoc, cur).normalized(); update(); break;
    case Mode::Measure: {
        m_measureB = snap(cur);
        const QPointF d = m_measureB - m_measureA;
        qreal ang = qRadiansToDegrees(std::atan2(-d.y(), d.x())); if (ang < 0) ang += 360;
        m_backend->setMeasureInfo(QStringLiteral("%1 px   Δx %2   Δy %3   %4°").arg(formatNumber(std::hypot(d.x(), d.y()), 2), formatNumber(d.x(), 2), formatNumber(d.y(), 2), formatNumber(ang, 1)));
        update();
        break;
    }
    case Mode::Lasso:
    case Mode::Pencil:
    case Mode::Brush:
    case Mode::Calligraphy:
    case Mode::Knife:
    case Mode::Erase:
    case Mode::Blob:
    case Mode::Smooth: {
        // Freehand strokes can be steadied: the point taken lags the
        // pointer, ironing out the shakes; the release catches up.
        QPointF taken = cur;
        const bool freehand = m_mode == Mode::Pencil || m_mode == Mode::Brush || m_mode == Mode::Calligraphy || m_mode == Mode::Blob || m_mode == Mode::Erase;
        const qreal steady = freehand && m_backend ? m_backend->strokeStabilisation() : 0;
        if (steady > 0 && m_steadyLive) { m_steady += (cur - m_steady) * (1 - steady); taken = m_steady; }
        if (m_pencil.isEmpty() || QLineF(docToView(m_pencil.last()), docToView(taken)).length() >= 1.5) { m_pencil.append(taken); m_pencilPressure.append(m_pressure); m_pencilAngle.append(nibAngleNow()); }
        update();
        break;
    }
    case Mode::ShapeBuild: {
        const int r = m_backend->shapeRegionAt(cur);
        m_shapeHover = r;
        if (r >= 0 && !m_shapePicked.contains(r)) m_shapePicked << r;
        update();
        break;
    }
    case Mode::Reshape: {
        Node *n = m_backend->document()->find(m_reshapeNode);
        if (!n) break;
        // Every anchor within reach follows the pointer, fully at the grab
        // point and fading to nothing at the radius on a cosine, so the
        // pull stays smooth however few anchors the path has.
        const QPointF d = cur - m_pressDoc;
        const qreal R = std::max<qreal>(1, m_backend->reshapeRadius());
        const QTransform world = n->worldTransform(), inv = world.inverted();
        PathData pd = m_reshapeStart;
        for (SubPath &sp : pd.subs) for (Anchor &a : sp.anchors) {
            const qreal dist = QLineF(world.map(a.p), m_reshapeGrab).length();
            if (dist >= R) continue;
            const qreal w = 0.5 * (1 + std::cos(M_PI * dist / R));
            const QPointF dl = inv.map(d * w) - inv.map(QPointF(0, 0));
            a.p += dl; a.in += dl; a.out += dl;
        }
        n->path = pd;
        update();
        break;
    }
    case Mode::Liquify: case Mode::Join: case Mode::Shaper: case Mode::SymbolSpray:
    case Mode::SliceDraw: case Mode::SliceMove: case Mode::SliceResize:
    case Mode::PerspectiveMove: case Mode::GraphDraw:
    case Mode::LiveCornerDrag: case Mode::MirrorAxisDrag:
    case Mode::IntertwineZoneDrag: case Mode::DimensionHandleDrag: case Mode::FreeDistortDrag:
        extraToolMove(v, cur, mods);
        break;
    case Mode::ArtboardMove: {
        if (m_abIndex < 0 || m_abIndex >= m_backend->document()->artboards.size()) break;
        QPointF d = cur - m_pressDoc;
        if (mods & Qt::ShiftModifier) { if (std::abs(d.x()) >= std::abs(d.y())) d.setY(0); else d.setX(0); }
        const QPointF tl = snap(m_abBefore.topLeft() + d, true);
        QRectF r = m_abBefore; r.moveTopLeft(tl);
        m_backend->document()->artboards[m_abIndex].rect = r;
        update();
        break;
    }
    case Mode::ArtboardResize: {
        if (m_abIndex < 0 || m_abIndex >= m_backend->document()->artboards.size()) break;
        m_backend->document()->artboards[m_abIndex].rect = resizedRect(m_abBefore, m_abHandle, snap(cur, true), mods & Qt::ShiftModifier);
        update();
        break;
    }
    case Mode::Draw:
    case Mode::ArtboardDraw: {
        if (m_perspectiveDraw) { QPointF local; if (!m_drawPlane.unproject(snap(cur),&local)) break; m_drawP2=local; }
        else m_drawP2 = m_backend->tool() == QLatin1String("line") || m_backend->tool() == QLatin1String("arrow") ? snapFrom(m_drawP1, cur) : snap(cur, m_mode == Mode::ArtboardDraw);
        if (m_backend->tool() == QLatin1String("polygon") || m_backend->tool() == QLatin1String("star") || m_backend->tool() == QLatin1String("spiral") || m_backend->tool() == QLatin1String("arrow")) {
            m_drawRect = shapePreview(mods).bounds();
            update();
            break;
        }
        QPointF p1 = m_drawP1, p2 = m_drawP2;
        if (mods & Qt::ShiftModifier) {
            if (m_backend->tool() == QLatin1String("line")) {
                const QPointF d = p2 - p1;
                const qreal ang = std::round(std::atan2(d.y(), d.x()) / (M_PI / 4)) * (M_PI / 4);
                const qreal len = std::hypot(d.x(), d.y());
                p2 = p1 + QPointF(std::cos(ang) * len, std::sin(ang) * len);
            } else {
                const qreal s = std::max(std::abs(p2.x() - p1.x()), std::abs(p2.y() - p1.y()));
                p2 = QPointF(p1.x() + (p2.x() < p1.x() ? -s : s), p1.y() + (p2.y() < p1.y() ? -s : s));
            }
        }
        if (mods & Qt::AltModifier) { p1 = m_drawP1 - (p2 - m_drawP1); }
        m_drawRect = QRectF(p1, p2).normalized();
        m_drawP2 = p2; if (mods & Qt::AltModifier) m_drawRect = QRectF(p1, p2).normalized();
        update();
        break;
    }
    case Mode::DragAnchor: {
        Node *n = anchorNode();
        if (!n) break;
        QPointF d = cur - m_pressDoc;   // in document space; each path takes it into its own
        const PathData &startPath = m_dragStartPath.value(n->id);
        QTransform startWorld = n->worldTransform();
        if (m_anchorTransformOnly) {
            for (const AnchorDragNode &entry : m_anchorDragNodes)
                if (entry.id == n->id) { startWorld = entry.startTransform * entry.parentWorld; break; }
        }
        if (m_dragSub >= 0 && m_dragSub < startPath.subs.size() && m_dragIdx >= 0 && m_dragIdx < startPath.subs[m_dragSub].anchors.size()) {
            const QPointF start = startWorld.map(startPath.subs[m_dragSub].anchors[m_dragIdx].p);
            // The segment to the neighbouring anchor (the one before, else the one after) is what locks tangent or perpendicular.
            const SubPath &sp = startPath.subs[m_dragSub];
            const int nb = m_dragIdx > 0 ? m_dragIdx - 1 : (sp.anchors.size() > 1 ? 1 : -1);
            d = (nb >= 0 && m_anchors.size() == 1 ? snapFrom(startWorld.map(sp.anchors[nb].p), start + d) : snap(start + d)) - start;
        }
        if (m_anchorTransformOnly && !m_anchorDragNodes.empty()) {
            // Every dragged path has all its anchors selected and is eligible
            // for DrawingCache: translating its transform is pixel-identical to
            // shifting every anchor and avoids re-recording cached GPU artwork.
            m_anchorDragDelta = d;
            const QTransform docShift = QTransform::fromTranslate(d.x(), d.y());
            const auto nodes = m_backend->document()->findMany(m_anchorDragIds);
            QHash<QString, Node *> byId; byId.reserve(int(nodes.size()));
            for (Node *rn : nodes) byId.insert(rn->id, rn);
            for (const AnchorDragNode &entry : m_anchorDragNodes) {
                if (Node *rn = byId.value(entry.id))
                    rn->transform = entry.startTransform * entry.parentWorld * docShift * entry.parentWorldInv;
            }
            update();
            break;
        }
        const auto nodes = m_backend->document()->findMany(m_anchorDragIds);
        QHash<QString, Node *> byId; byId.reserve(int(nodes.size()));
        for (Node *rn : nodes) byId.insert(rn->id, rn);
        for (const AnchorDragNode &entry : m_anchorDragNodes) {
            Node *rn = byId.value(entry.id);
            if (!rn) continue;
            const auto startIt = m_dragStartPath.constFind(entry.id);
            if (startIt == m_dragStartPath.cend()) continue;
            PathData pd = startIt.value();
            const QPointF dl = entry.worldInv.map(d) - entry.worldInv.map(QPointF(0, 0));
            for (const auto &[sub, idx] : entry.anchors) {
                if (sub >= pd.subs.size() || idx >= pd.subs[sub].anchors.size()) continue;
                Anchor &a = pd.subs[sub].anchors[idx];
                a.p += dl; a.in += dl; a.out += dl;
            }
            rn->path = std::move(pd);
        }
        update();
        break;
    }
    case Mode::ConvertAnchor: {
        Node *n = anchorNode();
        if (!n || !m_dragStarted || !m_dragStartPath.contains(n->id)) break;
        PathData path = m_dragStartPath.value(n->id);
        Anchor &a = path.subs[m_dragSub].anchors[m_dragIdx];
        QPointF target = n->worldTransform().inverted().map(cur);
        if (mods & Qt::ShiftModifier) {
            const QPointF origin = n->worldTransform().map(a.p), d = cur-origin;
            const qreal angle = std::round(std::atan2(d.y(), d.x())/(M_PI/4))*(M_PI/4);
            const qreal length = std::hypot(d.x(), d.y());
            target = n->worldTransform().inverted().map(origin + QPointF(std::cos(angle)*length, std::sin(angle)*length));
        }
        a.out = target; a.in = a.p - (target-a.p); a.type = Anchor::Symmetric;
        n->path = path; update(); break;
    }
    case Mode::DragHandle: {
        Node *n = anchorNode();
        if (!n || !m_dragStartPath.contains(n->id)) break;
        const QTransform inv = n->worldTransform().inverted();
        PathData pd = m_dragStartPath.value(n->id);
        if (m_dragSub < 0 || m_dragSub >= pd.subs.size() || m_dragIdx < 0 || m_dragIdx >= pd.subs[m_dragSub].anchors.size()) break;
        Anchor &a = pd.subs[m_dragSub].anchors[m_dragIdx];
        const QPointF target = inv.map(snap(cur));
        QPointF &moving = m_dragIn ? a.in : a.out;
        QPointF &other = m_dragIn ? a.out : a.in;
        moving = target;
        if (mods & Qt::AltModifier) a.type = Anchor::Corner;
        else if (a.type == Anchor::Symmetric) other = a.p - (target - a.p);
        else if (a.type == Anchor::Smooth) {
            const qreal len = QLineF(a.p, other).length();
            const QPointF dir = target - a.p;
            const qreal dl = std::hypot(dir.x(), dir.y());
            if (dl > 1e-6 && len > 0) other = a.p - dir / dl * len;
        }
        n->path = pd;
        update();
        break;
    }
    case Mode::GradientDraw:
    case Mode::GradientHandle: {
        Node *n = m_backend->document()->find(m_gradNode);
        if (!n) break;
        QPointF pt = snap(cur);
        if (m_mode == Mode::GradientDraw) {
            if (!m_dragStarted) break;
            if (mods & Qt::ShiftModifier) { const QPointF d = pt - m_gradA; const qreal ang = std::round(std::atan2(d.y(), d.x()) / (M_PI / 4)) * (M_PI / 4); const qreal len = std::hypot(d.x(), d.y()); pt = m_gradA + QPointF(std::cos(ang) * len, std::sin(ang) * len); }
            m_gradB = pt;
        } else if (m_gradPart == 0) m_gradA = pt; else m_gradB = pt;
        n->setProps(m_gradBefore);
        Backend::applyGradientLine(n, true, m_gradA, m_gradB);
        update();
        break;
    }
    case Mode::EnvelopeCorner:
    case Mode::EnvelopeHandle: {
        Node *n = m_backend->document()->find(m_envNode);
        if (!n || !m_dragStarted || m_envEffect < 0 || m_envEffect >= n->style.effects.size()) break;
        n->setProps(m_envBefore);
        MeshGradient m = Effects::envelopeMesh(n->style.effects[m_envEffect]);
        if (!m.isValid()) break;
        const QTransform inv = m_envToDoc.inverted();
        if (m_mode == Mode::EnvelopeCorner) m.moveCorner(m_envCorner, inv.map(cur) - inv.map(m_pressDoc));
        else { const auto hs = m.handlesOf(m_envCorner); if (m_envHandle >= 0 && m_envHandle < hs.size()) m.setHandlePos(hs[m_envHandle], inv.map(cur)); }
        Effects::setEnvelopeMesh(n->style.effects[m_envEffect], m);
        update();
        break;
    }
    case Mode::TouchMove:
    case Mode::TouchScale:
    case Mode::TouchRotate: {
        Node *text = m_backend->document()->find(m_touchNode);
        if (!text || !m_dragStarted) break;
        Node *head = m_backend->textHead(text);
        head->setProps(m_touchBefore);
        QVariantMap props;
        const QTransform inv = text->worldTransform().inverted();
        if (m_mode == Mode::TouchMove) {
            const QPointF d = inv.map(cur) - inv.map(m_pressDoc);
            props.insert(QStringLiteral("dx"), m_touchStart.value(QStringLiteral("dx"), 0).toDouble() + d.x());
            props.insert(QStringLiteral("dy"), m_touchStart.value(QStringLiteral("dy"), 0).toDouble() + d.y());
        } else if (m_mode == Mode::TouchScale) {
            // The opposite corner stays put and the dragged corner follows the pointer
            // along the diagonal: the glyph scales about its baseline origin, so the
            // offset is adjusted to hold that corner still.
            const QPointF a = inv.map(m_touchAnchor), c = inv.map(m_touchCorner), p = inv.map(cur), o = inv.map(m_touchOrigin);
            const QPointF diag = c - a; const qreal len2 = QPointF::dotProduct(diag, diag);
            const qreal s0 = m_touchStart.value(QStringLiteral("glyphScale"), 1).toDouble();
            const qreal ratio = len2 > 1e-9 ? QPointF::dotProduct(p - a, diag) / len2 : 1;
            const qreal s = std::clamp<qreal>(s0 * ratio, 0.05, 50);
            const QPointF d0(m_touchStart.value(QStringLiteral("dx"), 0).toDouble(), m_touchStart.value(QStringLiteral("dy"), 0).toDouble());
            const QPointF held = a - o - d0, d = a - o - held * (s / s0);
            props.insert(QStringLiteral("glyphScale"), s);
            props.insert(QStringLiteral("dx"), d.x()); props.insert(QStringLiteral("dy"), d.y());
        } else {
            const qreal a0 = std::atan2(m_pressDoc.y() - m_touchOrigin.y(), m_pressDoc.x() - m_touchOrigin.x()), a1 = std::atan2(cur.y() - m_touchOrigin.y(), cur.x() - m_touchOrigin.x());
            qreal deg = m_touchStart.value(QStringLiteral("glyphRotate"), 0).toDouble() + qRadiansToDegrees(a1 - a0);
            if (mods & Qt::ShiftModifier) deg = std::round(deg / 15) * 15;
            props.insert(QStringLiteral("glyphRotate"), deg);
        }
        head->text.applyRun(m_touchGlyph, 1, props);
        update();
        break;
    }
    case Mode::PerspectiveHandle: perspectiveMove(cur); break;
    case Mode::PuppetPin: puppetMove(cur,int(mods)); break;
    case Mode::FreeformPoint: {
        Node *n=m_backend->document()->find(m_freeformNode);
        if (!n || !m_dragStarted) break;
        n->setProps(m_freeformBefore);
        Paint *p=Backend::freeformPaint(n,m_freeformPaint);
        if (!p || !p->isFreeform() || m_freeformIndex>=p->freeform.points.size()) break;
        const QTransform inverse=m_freeformToDoc.inverted();
        const QPointF delta=inverse.map(cur)-inverse.map(m_pressDoc);
        const QPointF pos=p->freeform.points[m_freeformIndex].pos+delta;
        if (!delta.isNull() && std::isfinite(pos.x()) && std::isfinite(pos.y()) && std::abs(pos.x())<=1e6 && std::abs(pos.y())<=1e6) { p->freeform.points[m_freeformIndex].pos=pos; p->ref.clear(); }
        update(); break;
    }
    case Mode::MeshCorner:
    case Mode::MeshHandle: {
        Node *n = m_backend->document()->find(m_meshNode);
        Paint *mp = n ? Backend::meshPaint(n) : nullptr;
        if (!mp || !mp->isMesh() || !m_dragStarted) break;
        const QTransform inv = m_meshToDoc.inverted();
        n->setProps(m_meshBefore);
        MeshGradient &m = Backend::meshPaint(n)->mesh;
        const int sel = m_backend->selectedMeshCorner();
        if (m_mode == Mode::MeshCorner) m.moveCorner(sel, inv.map(cur) - inv.map(m_pressDoc));
        else { const auto hs = m.handlesOf(sel); if (m_meshHandle >= 0 && m_meshHandle < hs.size()) m.setHandlePos(hs[m_meshHandle], inv.map(cur)); }
        update();
        break;
    }
    case Mode::GradientStopDrag: {
        Node *n = m_backend->document()->find(m_gradNode);
        if (!n || !m_dragStarted) break;
        n->setProps(m_gradBefore);
        QPointF a, b;
        if (!gradientLine(&a, &b)) break;
        const QPointF d = b - a;
        const qreal len2 = d.x() * d.x() + d.y() * d.y();
        const qreal t = len2 > 1e-9 ? std::clamp<qreal>(QPointF::dotProduct(v - a, d) / len2, 0, 1) : 0;
        const int i = m_gradPart - 2;
        PdfBlend::setGradientStopOffset(n->style.fill,i,t,m_backend->document()->defsXml);
        update();
        break;
    }
    case Mode::DragGuide: {
        QList<Guide> &gs = m_backend->document()->guides;
        if (m_guideIndex < 0 || m_guideIndex >= gs.size()) break;
        Guide &g = gs[m_guideIndex];
        g.pos = snapGuidePos(g.horizontal ? cur.y() : cur.x(), g.horizontal);
        emit guidesChanged();
        update();
        break;
    }
    case Mode::PenDrag: {
        if (!m_dragStarted) break;
        Anchor &a = m_pen.subs.last().anchors.last();
        a.out = snapFrom(a.p, cur);
        if (m_penBreak || (mods & Qt::AltModifier)) a.type = Anchor::Corner;   // a broken pair: the in-handle stays
        else { a.in = a.p - (a.out - a.p); a.type = Anchor::Symmetric; }
        update();
        break;
    }
    default: break;
    }
}

void VectorCanvas::releaseAt(const QPointF &v, Qt::KeyboardModifiers mods, Qt::MouseButton button) {
    // Only the button that started a gesture ends it.
    if (m_mode != Mode::None && m_mode != Mode::NewGuide && button != m_button) return;
    // A click or marquee that only selects changes overlays, not artwork:
    // the kept picture (and a background PDF preview) stays valid.
    if (!(m_backend && !m_backend->editing() && (m_mode == Mode::Marquee || m_mode == Mode::Move))) {
        m_localNodeChanges.clear(); m_committedTransforms.clear(); m_committedTranslation.reset(); m_pdfTransformOnly = false; m_sceneDirty = true;
    }
    if (!m_backend) { setMode(Mode::None); return; }
    const QPointF cur = viewToDoc(v);
    const Mode m = m_mode;
    const QPointer<Backend> controller = m_backend;
    setMode(Mode::None);
    // Signal handlers may close or replace the document controller.
    if (!m_backend || m_backend != controller) return;
    // A steadied stroke ends where the pointer is, not where the lag left it.
    if (m_steadyLive && m_backend && m_backend->strokeStabilisation() > 0 && (m == Mode::Pencil || m == Mode::Brush || m == Mode::Calligraphy || m == Mode::Blob || m == Mode::Erase) && !m_pencil.isEmpty() && m_pencil.last() != cur) {
        m_pencil.append(cur); m_pencilPressure.append(m_pressure); m_pencilAngle.append(nibAngleNow());
    }
    m_steadyLive = false;
    switch (m) {
    case Mode::Pan: updateCursor(); break;
    case Mode::Zoom: {
        // A dragged box fills the view; a click zooms in on its spot (Alt: out).
        const QRectF box = m_marquee; m_marquee = QRectF();
        if (m_dragStarted && box.width() * m_zoom > kDragThreshold && box.height() * m_zoom > kDragThreshold) fitRect(box, 0);
        else zoomAt(mods & Qt::AltModifier ? m_zoom / 1.5 : m_zoom * 1.5, v);
        break;
    }
    case Mode::Move:
        if (m_backend->editing()) m_backend->endEdit(QStringLiteral("Move"));
        else if (m_pressHit && !m_dragStarted && !m_pressToggled && !(mods & Qt::ShiftModifier)) m_backend->select(m_pressId, false);
        closeCopyMacro(false);
        break;
    case Mode::Scale: m_backend->endEdit(QStringLiteral("Scale")); updateCursor(); break;
    case Mode::FreeShear: m_backend->endEdit(QStringLiteral("Shear")); m_pivotLabel.clear(); updateCursor(); break;
    case Mode::PatternMove:
    case Mode::PatternScale:
    case Mode::PatternRotate: {
        if (Node *n = m_backend->document()->find(m_patNode)) {
            const NodeProps after = n->props();
            if (after != m_patBefore) m_backend->commitProps(m_patNode, m_patBefore, after, m == Mode::PatternMove ? QStringLiteral("Move Pattern") : m == Mode::PatternScale ? QStringLiteral("Scale Pattern") : QStringLiteral("Rotate Pattern"));
        }
        m_patNode.clear(); m_pivotLabel.clear();
        updateCursor(); update();
        break;
    }
    case Mode::Distort: {
        // The live projective preview cannot be saved: drop it and bake the real thing.
        const QPolygonF from = m_distortFrom, to = m_distortTo;
        const bool perspective = m_distortPerspective;
        m_distortFrom.clear(); m_distortTo.clear();
        if (m_backend->editing()) {
            m_backend->cancelEdit();
            if (from != to) m_backend->distortSelection(from, to, perspective ? QStringLiteral("Perspective Distort") : QStringLiteral("Free Distort"));
        }
        updateCursor(); update();
        break;
    }
    case Mode::WidthDrag: {
        if (Node *n = m_backend->document()->find(m_widthNode)) { const NodeProps after = n->props(); m_backend->commitProps(m_widthNode, m_widthBefore, after, QStringLiteral("Stroke Width Point")); }
        m_widthNode.clear(); m_widthIndex = -1;
        updateCursor();
        break;
    }
    case Mode::TextFrame: {
        if (Node *n = m_backend->document()->find(m_frameNode)) { const NodeProps after = n->props(); m_backend->commitProps(m_frameNode, m_frameBefore, after, QStringLiteral("Resize Frame")); }
        m_frameNode.clear();
        updateCursor();
        break;
    }
    case Mode::Rotate: m_backend->endEdit(QStringLiteral("Rotate")); updateCursor(); break;
    case Mode::Marquee:
        if (m_dragStarted && m_backend->tool() == QLatin1String("node")) {
            // Direct Selection: the anchors inside the box, from any path
            // that can be edited; those paths join the selection. With no
            // anchor inside, whole objects are picked as the arrow does.
            std::vector<Node *> all; m_backend->document()->root()->collect(all);
            QList<AnchorRef> found; QStringList nodes; QSet<QString> seenNodes;
            for (Node *n : all) {
                if (n->type != NodeType::Path || !n->effectivelyVisible() || n->effectivelyLocked()) continue;
                const QTransform t = n->worldTransform();
                for (int si = 0; si < n->path.subs.size(); ++si)
                    for (int ai = 0; ai < n->path.subs[si].anchors.size(); ++ai)
                        if (m_marquee.contains(t.map(n->path.subs[si].anchors[ai].p))) { found.append({n->id, si, ai}); if (!seenNodes.contains(n->id)) { seenNodes.insert(n->id); nodes << n->id; } }
            }
            if (found.isEmpty()) m_backend->selectInRect(m_marquee, mods & Qt::ShiftModifier);
            else {
                QStringList ids = mods & Qt::ShiftModifier ? m_backend->selectedIds() : QStringList();
                QSet<QString> seenIds(ids.cbegin(), ids.cend());
                for (const QString &id : nodes) if (!seenIds.contains(id)) { seenIds.insert(id); ids << id; }
                m_backend->selectIds(ids);
                if (!(mods & Qt::ShiftModifier)) m_anchors.clear();
                QSet<AnchorRef> seenAnchors(m_anchors.cbegin(), m_anchors.cend());
                for (const AnchorRef &r : found) if (!seenAnchors.contains(r)) { seenAnchors.insert(r); m_anchors.append(r); }
                m_anchorNode = nodes.first();
                emit anchorsChanged();
            }
        }
        else if (m_dragStarted) m_backend->selectInRect(m_marquee, mods & Qt::ShiftModifier);
        else if (!(mods & Qt::ShiftModifier)) m_backend->clearSelection();
        m_marquee = QRectF();
        update();
        break;
    case Mode::ShapeBuild: {
        const QList<int> picked = m_shapePicked;
        m_shapePicked.clear();
        // Alt erases the regions instead of merging them.
        if (!picked.isEmpty()) {
            const QStringList working = m_backend->selectedIds();
            m_backend->applyShapeBuilder(picked, mods & Qt::AltModifier);
            // The tool keeps working on its result: what it made plus what
            // is left of the shapes it started from stay selected, cut
            // into regions again for the next drag.
            if (m_backend->shapeRegionCount() == 0) {
                const QString said = m_backend->statusMessage();
                QStringList next = m_backend->selectedIds();
                for (const QString &id : working) if (!next.contains(id) && m_backend->document()->find(id)) next << id;
                m_backend->selectIds(next);
                if (m_backend->shapeRegionCount() == 0) m_backend->beginShapeBuilder();
                m_backend->setStatus(said);
            }
        }
        m_shapeHover = -1;
        update();
        break;
    }
    case Mode::Pencil: {
        QList<QPointF> pts = m_pencil;
        m_pencil.clear();
        if (pts.size() < 2 || !m_dragStarted) { update(); break; }
        const bool close = pts.size() >= 3 && QLineF(docToView(pts.first()), docToView(pts.last())).length() <= 8;
        PathData pd = PathData::fromPolyline(pts, close, m_backend->pencilSmoothing() / m_zoom, true);
        if (pd.anchorCount() < 2) { update(); break; }
        auto n = std::make_unique<Node>(NodeType::Path);
        n->path = pd;
        n->style = m_backend->defaultStyle();
        if (!close) n->style.fill = Paint::none();
        if (n->style.stroke.paint.kind == Paint::None && !close) { n->style.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13)); n->style.stroke.width = std::max<qreal>(1, n->style.stroke.width); }
        m_backend->addShape(std::move(n), QStringLiteral("Pencil Path"));
        break;
    }
    case Mode::Calligraphy: {
        QList<QPointF> pts = m_pencil;
        const QList<qreal> ps = strokePressures();
        const QList<qreal> as = strokeAngles();
        m_pencil.clear(); m_pencilPressure.clear();
        if (pts.size() < 2 || !m_dragStarted) { m_pencilAngle.clear(); update(); break; }
        m_backend->addCalligraphyStroke(pts, m_zoom, ps, as);
        m_pencilAngle.clear();
        update();
        break;
    }
    case Mode::Brush: {
        QList<QPointF> pts = m_pencil;
        const QList<qreal> ps = strokePressures();
        m_pencil.clear(); m_pencilPressure.clear();
        if (pts.size() < 2 || !m_dragStarted) { update(); break; }
        m_backend->addBrushStroke(pts, m_zoom, ps);
        update();
        break;
    }
    case Mode::Measure: { updateCursor(); update(); break; }
    case Mode::PivotRotate:
    case Mode::PivotScale:
    case Mode::PivotShear:
    case Mode::PivotReflect: {
        if (m_backend->editing()) {
            m_backend->endEdit(pivotModeLabel(m));
            closeCopyMacro(false);
        } else {
            closeCopyMacro(false);
            // A click moves the reference point; with Alt it opens the dialog too.
            m_backend->setTransformPivot(snap(m_pressDoc));
            if (mods & Qt::AltModifier) emit m_backend->transformDialogRequested(pivotModeLabel(m).toLower());
            else m_backend->setStatus(m == Mode::PivotRotate ? QStringLiteral("Reference point set — drag to rotate around it; Shift snaps to 15°; Alt+drag copies; Alt+click for the dialog")
                                    : m == Mode::PivotScale ? QStringLiteral("Reference point set — drag to scale from it; Shift keeps proportions; Alt+drag copies; Alt+click for the dialog")
                                    : m == Mode::PivotShear ? QStringLiteral("Reference point set — drag to shear about it; Shift keeps to one axis; Alt+drag copies; Alt+click for the dialog")
                                    : QStringLiteral("Reference point set — drag to set the axis through it; Shift snaps to 45°; Alt+drag copies; Alt+click for the dialog"));
        }
        m_pivotLabel.clear();
        updateCursor(); update();
        break;
    }
    case Mode::Lasso: {
        QList<QPointF> pts = m_pencil;
        m_pencil.clear();
        if (!m_dragStarted || pts.size() < 3) { if (!(mods & Qt::ShiftModifier)) m_backend->clearSelection(); update(); break; }
        QPainterPath lasso; lasso.moveTo(pts.first()); for (int i = 1; i < pts.size(); ++i) lasso.lineTo(pts[i]); lasso.closeSubpath();
        // Everything whose visible bounds lie inside the loop, at selection depth.
        QStringList ids = (mods & Qt::ShiftModifier) ? m_backend->selectedIds() : QStringList();
        QSet<QString> seen(ids.cbegin(), ids.cend());
        std::vector<Node *> all; m_backend->document()->root()->collect(all);
        for (Node *n : all) {
            if (!n->isShape() || !n->effectivelyVisible() || n->effectivelyLocked()) continue;
            const QRectF wb = Geometry::visualBounds(n);
            if (wb.isEmpty() || !lasso.contains(wb)) continue;
            // Group members select their group, as a click would.
            Node *top = n; while (top->parent && top->parent->type == NodeType::Group) top = top->parent;
            if (!seen.contains(top->id)) { seen.insert(top->id); ids << top->id; }
        }
        m_backend->selectIds(ids);
        update();
        break;
    }
    case Mode::Smooth: {
        const QList<QPointF> pts = m_pencil;
        m_pencil.clear();
        if (pts.isEmpty() || m_backend->smoothSelection(pts, kSmoothRadius / m_zoom, m_backend->pencilSmoothing() / m_zoom) == 0)
            m_backend->setStatus(tr("Smooth: drag along a selected path's anchors; Smoothing in the options bar sets how much"));
        update();
        break;
    }
    case Mode::Blob: {
        QList<QPointF> pts = m_pencil;
        QList<qreal> ps = strokePressures();
        m_pencil.clear(); m_pencilPressure.clear();
        if (pts.size() == 1) { pts << pts.first(); if (!ps.isEmpty()) ps << ps.first(); }   // a click is a dab
        if (m_backend->blobStroke(pts, m_zoom, ps).isEmpty())
            m_backend->setStatus(tr("Blob Brush: drag to paint a filled shape; it joins shapes that already wear its fill"));
        update();
        break;
    }
    case Mode::Erase: {
        const QList<QPointF> pts = m_pencil;
        const QList<qreal> ps = strokePressures();
        m_pencil.clear(); m_pencilPressure.clear();
        const int before = m_backend->document()->undoStack()->index();
        if (pts.size() >= 2) m_backend->erase(pts, m_backend->eraserWidth() / m_zoom, ps);
        if (m_backend->document()->undoStack()->index() == before)
            m_backend->setStatus(tr("Eraser: drag across a shape; with a selection it only erases from that."));
        update();
        break;
    }
    case Mode::Knife: {
        QList<QPointF> pts = m_pencil;
        m_pencil.clear();
        if (m_dragStarted && pts.size() >= 2) { m_backend->knifeCut(pts); update(); break; }
        // A click is the scissors: split the path under the pointer there.
        const qreal tol = kHitTol / m_zoom;
        const QString id = m_backend->hitTest(m_pressDoc, tol);
        Node *hit = id.isEmpty() ? nullptr : m_backend->document()->find(id);
        if (hit && !hit->hasOwnStyle()) { std::vector<Node *> all; hit->collect(all); hit = nullptr; for (auto it = all.rbegin(); it != all.rend(); ++it) if ((*it)->isShape() && Geometry::hitTest(*it, m_pressDoc, tol)) { hit = *it; break; } }
        if (!hit || hit->type == NodeType::Image || hit->type == NodeType::Use) { m_backend->setStatus(QStringLiteral("Scissors: click on a path, or drag through shapes to cut them")); update(); break; }
        if (hit->type != NodeType::Path) { m_backend->selectIds({hit->id}); m_backend->convertToPath(); }
        m_backend->splitPathAt(hit->id, m_pressDoc);
        update();
        break;
    }
    case Mode::Draw: {
        const QString tool = m_backend->tool();
        if (tool == QLatin1String("text")) {
            if (!m_dragStarted || m_drawRect.width() < 8 || m_drawRect.height() < 8) {
                m_drawRect = QRectF();
                m_backend->addTextAt(m_drawP1, QString());
            } else {
                const QRectF r = m_drawRect; m_drawRect = QRectF();
                m_backend->addAreaTextAt(r);
            }
            if (m_backend->selectedCount()) { m_backend->noteFreshText(m_backend->selectedIds().first()); emit textPlaced(m_backend->selectedIds().first(), true); }
            break;
        }
        if (isGridOrArc(tool)) {
            if (!m_dragStarted || QLineF(m_drawP1, m_drawP2).length() < 0.5) { m_drawRect = {}; break; }
            auto n = std::make_unique<Node>(NodeType::Path); n->path = shapePreview(mods);
            if (n->path.anchorCount() < 2) { m_drawRect = {}; break; }
            n->style = m_backend->defaultStyle(); n->style.fill = Paint::none();
            if (n->style.stroke.paint.kind == Paint::None) n->style.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13));
            n->style.stroke.width = std::max<qreal>(1, n->style.stroke.width);
            n->extraAttrs.insert(QStringLiteral("omavector:shape"), tool);
            const QString label = tool == QLatin1String("arc") ? tr("Draw Arc") : tool == QLatin1String("rectgrid") ? tr("Draw Rectangular Grid") : tr("Draw Polar Grid");
            if (projectDrawnNode(n.get())) m_backend->addShape(std::move(n), label);
            m_drawRect = {}; break;
        }
        if (tool == QLatin1String("polygon") || tool == QLatin1String("star") || tool == QLatin1String("spiral") || tool == QLatin1String("arrow") || tool == QLatin1String("callout")) {
            const QPointF d = m_drawP2 - m_drawP1;
            const bool tiny = tool == QLatin1String("callout") ? (m_drawRect.width() < 2 || m_drawRect.height() < 2) : std::hypot(d.x(), d.y()) < 1;
            if (tiny) { m_drawRect = QRectF(); update(); break; }
            auto n = std::make_unique<Node>(NodeType::Path);
            n->path = shapePreview(mods);
            if (n->path.anchorCount() < 2) { m_drawRect = QRectF(); update(); break; }
            n->style = m_backend->defaultStyle();
            n->extraAttrs.insert(QStringLiteral("omavector:shape"), tool);
            if (tool == QLatin1String("polygon") || tool == QLatin1String("star")) n->extraAttrs.insert(QStringLiteral("omavector:sides"), QString::number(tool == QLatin1String("star") ? m_backend->starPoints() : m_backend->polygonSides()));
            if (tool == QLatin1String("star")) n->extraAttrs.insert(QStringLiteral("omavector:ratio"), formatNumber(m_backend->starRatio(), 3));
            if (tool == QLatin1String("spiral")) {
                // A spiral is a stroke: no fill, a visible stroke.
                n->style.fill = Paint::none();
                if (n->style.stroke.paint.kind == Paint::None) { n->style.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13)); n->style.stroke.width = std::max<qreal>(1, n->style.stroke.width); }
                n->extraAttrs.insert(QStringLiteral("omavector:segments"), QString::number(m_backend->spiralSegments()));
                n->extraAttrs.insert(QStringLiteral("omavector:decay"), QString::number(m_backend->spiralDecay()));
            }
            const QString text = tool == QLatin1String("star") ? QStringLiteral("Draw Star") : tool == QLatin1String("polygon") ? QStringLiteral("Draw Polygon") : tool == QLatin1String("spiral") ? QStringLiteral("Draw Spiral") : tool == QLatin1String("arrow") ? QStringLiteral("Draw Arrow") : QStringLiteral("Draw Callout");
            if (projectDrawnNode(n.get())) m_backend->addShape(std::move(n), text);
            m_drawRect = QRectF();
            break;
        }
        const bool line = tool == QLatin1String("line");
        if ((line && QLineF(m_drawP1, m_drawP2).length() < 0.5) || (!line && (m_drawRect.width() < 0.5 || m_drawRect.height() < 0.5))) { m_drawRect = QRectF(); update(); break; }
        std::unique_ptr<Node> n;
        if (line) { n = std::make_unique<Node>(NodeType::Line); n->p1 = mods & Qt::AltModifier ? m_drawP1 * 2 - m_drawP2 : m_drawP1; n->p2 = m_drawP2; }   // Alt: out from the centre
        else { n = std::make_unique<Node>((tool == QLatin1String("rect") || tool == QLatin1String("roundedrect")) ? NodeType::Rect : NodeType::Ellipse); n->rect = m_drawRect; }
        n->style = m_backend->defaultStyle();
        if (tool == QLatin1String("roundedrect")) n->rx = n->ry = std::min(m_backend->roundedRectRadius(), std::min(m_drawRect.width(), m_drawRect.height())/2);
        if (line) n->style.fill = Paint::none();
        if (line && n->style.stroke.paint.kind == Paint::None) { n->style.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13)); n->style.stroke.width = std::max<qreal>(1, n->style.stroke.width); }
        if (projectDrawnNode(n.get())) m_backend->addShape(std::move(n), line ? QStringLiteral("Draw Line") : tool == QLatin1String("roundedrect") ? tr("Draw Rounded Rectangle") : tool == QLatin1String("rect") ? QStringLiteral("Draw Rectangle") : QStringLiteral("Draw Ellipse"));
        m_drawRect = QRectF();
        break;
    }
    case Mode::Reshape: {
        if (Node *n = m_backend->document()->find(m_reshapeNode)) {
            const NodeProps after = n->props();
            if (!m_dragStarted) n->setProps(m_reshapeBefore);   // a click adds nothing
            else m_backend->commitProps(n->id, m_reshapeBefore, after, QStringLiteral("Reshape"));
        }
        m_reshapeNode.clear();
        update();
        break;
    }
    case Mode::Liquify: case Mode::Join: case Mode::Shaper: case Mode::SymbolSpray:
    case Mode::SliceDraw: case Mode::SliceMove: case Mode::SliceResize:
    case Mode::PerspectiveMove: case Mode::GraphDraw:
    case Mode::LiveCornerDrag: case Mode::MirrorAxisDrag:
    case Mode::IntertwineZoneDrag: case Mode::DimensionHandleDrag: case Mode::FreeDistortDrag:
        extraToolRelease(m, v, viewToDoc(v), mods);
        break;
    case Mode::ArtboardMove:
    case Mode::ArtboardResize: {
        if (m_abIndex < 0 || m_abIndex >= m_backend->document()->artboards.size()) break;
        // The live rect was only a preview: put the board back and let the
        // command make the change, artwork and undo included. Alt leaves
        // the artwork where it is when moving.
        const QRectF r = m_backend->document()->artboards[m_abIndex].rect;
        m_backend->document()->artboards[m_abIndex].rect = m_abBefore;
        if (!m_dragStarted) { if (m == Mode::ArtboardMove) emit artboardClicked(m_abIndex); }
        else if (r != m_abBefore) {
            const bool ok = m == Mode::ArtboardMove ? m_backend->moveArtboard(m_abIndex, r.x(), r.y(), !(mods & Qt::AltModifier))
                                                     : m_backend->setArtboardGeometry(m_abIndex, r.x(), r.y(), r.width(), r.height(), false);
            if (!ok) m_backend->setStatus(tr("The artboard could not be changed with its artwork; finish any active edit and try again"));
        }
        m_abIndex = -1; m_abHandle = -1;
        update();
        break;
    }
    case Mode::ArtboardDraw: {
        if (m_drawRect.width() >= 8 && m_drawRect.height() >= 8) {
            m_backend->document()->undoStack()->beginMacro(QStringLiteral("New Artboard"));
            m_backend->addArtboard(m_drawRect.width(), m_drawRect.height());
            m_backend->setArtboardRect(m_backend->document()->artboards.size() - 1, m_drawRect.x(), m_drawRect.y(), m_drawRect.width(), m_drawRect.height());
            m_backend->document()->undoStack()->endMacro();
        }
        m_drawRect = QRectF();
        update();
        break;
    }
    case Mode::DragAnchor:
    case Mode::DragHandle:
    case Mode::ConvertAnchor: {
        commitAnchorNodes(m == Mode::ConvertAnchor ? tr("Convert Anchor Point") : m == Mode::DragAnchor ? QStringLiteral("Move Anchor") : QStringLiteral("Adjust Handle"));
        update();
        break;
    }
    case Mode::EnvelopeCorner:
    case Mode::EnvelopeHandle: {
        Node *n = m_backend->document()->find(m_envNode);
        if (!n) break;
        const NodeProps after = n->props();
        if (after != m_envBefore) m_backend->commitProps(n->id, m_envBefore, after, QStringLiteral("Envelope"));
        m_envHandle = -1;
        update();
        break;
    }
    case Mode::TouchMove:
    case Mode::TouchScale:
    case Mode::TouchRotate: {
        Node *text = m_backend->document()->find(m_touchNode);
        if (!text) break;
        Node *head = m_backend->textHead(text);
        const NodeProps after = head->props();
        if (after != m_touchBefore) m_backend->commitProps(head->id, m_touchBefore, after, QStringLiteral("Touch Type"));
        update();
        break;
    }
    case Mode::PerspectiveHandle: perspectiveFinish(); break;
    case Mode::PuppetPin: puppetFinish(); break;
    case Mode::FreeformPoint: {
        Node *n=m_backend->document()->find(m_freeformNode); if (!n) break;
        const NodeProps after=n->props();
        if (after!=m_freeformBefore) m_backend->commitProps(n->id,m_freeformBefore,after,QStringLiteral("Move Freeform Point"));
        update(); break;
    }
    case Mode::MeshCorner:
    case Mode::MeshHandle: {
        Node *n = m_backend->document()->find(m_meshNode);
        if (!n) break;
        const NodeProps after = n->props();
        if (after != m_meshBefore) m_backend->commitProps(n->id, m_meshBefore, after, m == Mode::MeshCorner ? QStringLiteral("Move Mesh Point") : QStringLiteral("Adjust Mesh Handle"));
        m_meshHandle = -1;
        update();
        break;
    }
    case Mode::GradientDraw:
    case Mode::GradientHandle:
    case Mode::GradientStopDrag: {
        Node *n = m_backend->document()->find(m_gradNode);
        if (!n) break;
        const NodeProps after = n->props();
        if (after != m_gradBefore) m_backend->commitProps(n->id, m_gradBefore, after, m == Mode::GradientStopDrag ? QStringLiteral("Move Stop") : QStringLiteral("Gradient"));
        m_gradPart = -1;
        update();
        break;
    }
    case Mode::DragGuide: {
        QList<Guide> after = m_backend->document()->guides;
        const bool outside = !boundingRect().contains(v);
        QString text = QStringLiteral("Move Guide");
        if (outside && m_guideIndex >= 0 && m_guideIndex < after.size()) { after.removeAt(m_guideIndex); text = QStringLiteral("Delete Guide"); }
        m_guideIndex = -1;
        m_backend->commitGuides(m_guidesBefore, after, text);
        emit guidesChanged();
        updateCursor();
        update();
        break;
    }
    case Mode::PenDrag: update(); break;
    default: break;
    }
    Q_UNUSED(cur);
}

void VectorCanvas::doubleClickAt(const QPointF &v, Qt::KeyboardModifiers) {
    m_localNodeChanges.clear(); m_committedTransforms.clear(); m_committedTranslation.reset(); m_pdfTransformOnly = false; m_sceneDirty = true;
    if (!m_backend) return;
    const QPointF d = viewToDoc(v);
    const QString tool = m_backend->tool();
    if (tool == QLatin1String("curvature") && m_curveActive) { if (!m_curve.isEmpty()) { m_curve.removeLast(); m_curveCorner.removeLast(); } curvatureFinish(false); return; }
    if (tool == QLatin1String("node")) {
        QString hitNode; int s, i;
        if (anchorAt(v, &hitNode, &s, &i)) {
            // Double-click an anchor toggles corner ↔ smooth.
            Node *n = m_backend->document()->find(hitNode);
            if (!n) return;
            m_anchorNode = hitNode;
            const NodeProps before = n->props();
            Anchor &a = n->path.subs[s].anchors[i];
            if (a.type == Anchor::Corner) {
                const int cnt = n->path.subs[s].anchors.size();
                const QPointF prev = n->path.subs[s].anchors[(i + cnt - 1) % cnt].p, next = n->path.subs[s].anchors[(i + 1) % cnt].p;
                QPointF dir = next - prev; const qreal l = std::hypot(dir.x(), dir.y());
                if (l > 1e-6) { dir /= l; const qreal len = std::min(QLineF(a.p, prev).length(), QLineF(a.p, next).length()) / 3; a.in = a.p - dir * len; a.out = a.p + dir * len; a.type = Anchor::Symmetric; }
            } else { a.in = a.out = a.p; a.type = Anchor::Corner; }
            const NodeProps after = n->props();
            m_backend->commitProps(n->id, before, after, QStringLiteral("Convert Anchor"));
            return;
        }
        // On a segment of any edited path: a new anchor there.
        for (Node *n : nodePaths()) {
            int sub, idx; qreal t;
            if (pathViewDistance(n, v, &sub, &idx, &t) > kHitTol * 2) continue;
            const NodeProps before = n->props();
            n->path.insertAnchor(sub, idx, t);
            const NodeProps after = n->props();
            m_backend->commitProps(n->id, before, after, QStringLiteral("Add Anchor"));
            m_anchorNode = n->id;
            m_anchors = {{n->id, sub, idx + 1}};
            emit anchorsChanged();
            return;
        }
        return;
    }
    if (tool == QLatin1String("gradient")) {
        QPointF a, b;
        if (!gradientLine(&a, &b)) return;
        const int part = gradientPartAt(v);
        if (part >= 2) { m_backend->removeStop(QStringLiteral("fill"), part - 2); return; }
        const QPointF dd = b - a;
        const qreal len2 = dd.x() * dd.x() + dd.y() * dd.y();
        if (len2 < 1e-9) return;
        const qreal t = QPointF::dotProduct(v - a, dd) / len2;
        const qreal dist = std::abs((v.x() - a.x()) * dd.y() - (v.y() - a.y()) * dd.x()) / std::sqrt(len2);
        if (t >= 0 && t <= 1 && dist <= kHitTol * 2) m_backend->addStop(QStringLiteral("fill"), t);
        return;
    }
    if (tool == QLatin1String("select")) {
        const QString id = m_backend->hitTest(d, kHitTol / m_zoom);
        if (id.isEmpty()) { m_backend->exitIsolation(); return; }
        Node *n = m_backend->document()->find(id);
        // Inside a group, a double-click on anything outside it leaves the group.
        if (const QString inside = m_backend->isolatedGroup(); n && !inside.isEmpty()) {
            const Node *group = m_backend->document()->find(inside);
            if (group && n != group && !group->isAncestorOf(n)) { m_backend->exitIsolation(); m_backend->select(id, false); update(); return; }
        }
        // A group: work inside it, with the object under the pointer selected.
        if (n && n->type == NodeType::Group && m_backend->isolateGroup(id)) {
            const QString inner = m_backend->hitTest(d, kHitTol / m_zoom);
            if (!inner.isEmpty() && inner != id) m_backend->select(inner, false);
            update();
            return;
        }
        if (n && n->type == NodeType::Use && !n->symbolRef.isEmpty()) { m_backend->select(id, false); m_backend->editSymbol(n->symbolRef); }
        else if (n && n->type == NodeType::Text) { m_backend->select(id, false); emit textPlaced(id, false); }
        else if (n && n->type == NodeType::Path) { m_backend->setTool(QStringLiteral("node")); m_backend->select(id, false); m_anchorNode = id; m_anchors.clear(); emit anchorsChanged(); update(); }
    }
}

// ── pen & anchors ───────────────────────────────────────────────────────

void VectorCanvas::penFinish(bool close) {
    if (!m_penActive) return;
    m_penActive = false;
    PathData pd = m_pen;
    m_pen = PathData();
    m_penHasHover = false;
    emit penChanged();
    if (pd.anchorCount() < 2) { update(); return; }
    pd.subs.last().closed = close;
    auto n = std::make_unique<Node>(NodeType::Path);
    n->path = pd;
    n->style = m_backend->defaultStyle();
    if (!close) n->style.fill = Paint::none();
    if (n->style.stroke.paint.kind == Paint::None && !close) { n->style.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13)); n->style.stroke.width = std::max<qreal>(1, n->style.stroke.width); }
    m_backend->addShape(std::move(n), QStringLiteral("Pen Path"));
    update();
}

// Slices: a dashed box and a tag with the name, like a web slice.
void VectorCanvas::drawSelfIntersections(OverlayPainter &p) {
    // A red cross wherever a selected path crosses itself.
    const QVariantList points = m_backend->selfIntersections();
    if (points.isEmpty()) return;
    QPen pen(QColor(0xE5, 0x39, 0x35), 2); pen.setCosmetic(true);
    p.setPen(pen); p.setBrush(Qt::NoBrush);
    for (const QVariant &v : points) {
        const QPointF c = docToView(v.toPointF());
        p.drawLine(c + QPointF(-5, -5), c + QPointF(5, 5));
        p.drawLine(c + QPointF(-5, 5), c + QPointF(5, -5));
        p.drawEllipse(c, 8, 8);
    }
}

void VectorCanvas::drawSlices(OverlayPainter &p) {
    const Document &doc = *m_backend->document();
    if (doc.slices.isEmpty()) return;
    p.save();
    QFont f(m_fontFamily); f.setPixelSize(10); p.setFont(f);
    const QColor c(0xF9, 0x73, 0x16);
    const bool sliceTool = m_backend->tool() == QLatin1String("slice");
    const int selIdx = sliceTool ? m_backend->selectedSliceIndex() : -1;
    for (int i = 0; i < doc.slices.size(); ++i) {
        const Slice &sl = doc.slices[i];
        const bool selected = (i == selIdx);
        const QPolygonF q = viewQuad(sl.rect); const QRectF r = q.boundingRect();
        QPen pen(selected ? m_accent : c, selected ? 1.5 : 1.0); pen.setCosmetic(true);
        if (!selected) pen.setStyle(Qt::DashLine);
        p.setPen(pen); p.setBrush(Qt::NoBrush);
        p.drawRect(r);
        const QString label = sl.name;
        const QRectF tag(r.left(), r.top() - 16, QFontMetricsF(f).horizontalAdvance(label) + 10, 14);
        p.setPen(Qt::NoPen); p.setBrush(selected ? m_accent : c);
        p.drawRoundedRect(tag, 3, 3);
        p.setPen(Qt::white);
        p.drawText(tag, Qt::AlignCenter, label);
        if (selected) {
            QPen hp(m_accent, 1); hp.setCosmetic(true);
            p.setPen(hp); p.setBrush(Qt::white);
            for (int h = 0; h < 8; ++h) p.drawRect(handleRect(h, sl.rect));
        }
    }
    p.restore();
}

// The profile points of the selected stroke: a bar across the path at
// each one, its ends where the outline is.
void VectorCanvas::drawWidthHandles(OverlayPainter &p) {
    if (!m_backend) return;
    for (Node *n : m_backend->selectedNodes()) {
        if (!n->hasOwnStyle() || n->style.stroke.paint.kind == Paint::None) continue;
        const QPainterPath local = n->paintPath();
        const qreal len = local.length();
        if (len <= 0) continue;
        const QTransform w = n->worldTransform();
        QPen pen(m_accent, 1.5); pen.setCosmetic(true);
        for (const QPointF &pt : n->style.stroke.profile) {
            const qreal pc = local.percentAtLength(std::clamp<qreal>(pt.x(), 0, 1) * len);
            const QPointF at = local.pointAtPercent(pc);
            const qreal a = qDegreesToRadians(local.angleAtPercent(pc));
            const QPointF nrm(std::sin(a), std::cos(a));
            const qreal h = n->style.stroke.width * pt.y() / 2;
            const QPointF l = docToView(w.map(at + nrm * h)), r = docToView(w.map(at - nrm * h));
            p.setPen(pen); p.setBrush(Qt::white);
            p.drawLine(l, r);
            p.drawEllipse(l, kAnchor / 2.0, kAnchor / 2.0);
            p.drawEllipse(r, kAnchor / 2.0, kAnchor / 2.0);
        }
    }
}

PathData VectorCanvas::curvaturePath(bool withHover, bool close) const {
    QList<QPointF> pts = m_curve;
    QList<bool> corner = m_curveCorner;
    if (withHover && m_penHasHover) { pts << m_penHover; corner << false; }
    SubPath sp;
    sp.closed = close;
    const int n = pts.size();
    for (int i = 0; i < n; ++i) {
        Anchor a = Anchor::at(pts[i]);
        if (!corner[i] && n >= 2) {
            const QPointF prev = i > 0 ? pts[i - 1] : (close ? pts[n - 1] : pts[i] - (pts[i + 1] - pts[i]));
            const QPointF next = i < n - 1 ? pts[i + 1] : (close ? pts[0] : pts[i] + (pts[i] - pts[i - 1]));
            // Catmull–Rom tangent, scaled to the shorter neighbour so a long
            // leg cannot drag a loop out of a short one.
            QPointF tan = (next - prev) * 0.5;
            const qreal lp = QLineF(pts[i], prev).length(), ln = QLineF(pts[i], next).length(), lt = std::hypot(tan.x(), tan.y());
            const qreal limit = std::min(lp, ln) * 0.75;
            if (lt > limit && lt > 0) tan *= limit / lt;
            a.out = pts[i] + tan / 3.0 * 2.0;
            a.in = pts[i] - tan / 3.0 * 2.0;
            a.type = Anchor::Smooth;
            if (i == 0 && !close) a.in = a.p;
            if (i == n - 1 && !close) a.out = a.p;
        }
        sp.anchors << a;
    }
    PathData pd;
    pd.subs << sp;
    return pd;
}

void VectorCanvas::curvatureFinish(bool close) {
    if (!m_curveActive) return;
    m_curveActive = false;
    PathData pd = curvaturePath(false, close);
    m_curve.clear(); m_curveCorner.clear(); m_penHasHover = false;
    emit penChanged();
    if (pd.anchorCount() < 2) { update(); return; }
    auto n = std::make_unique<Node>(NodeType::Path);
    n->path = pd;
    n->style = m_backend->defaultStyle();
    if (!close) n->style.fill = Paint::none();
    if (n->style.stroke.paint.kind == Paint::None && !close) { n->style.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13)); n->style.stroke.width = std::max<qreal>(1, n->style.stroke.width); }
    m_backend->addShape(std::move(n), QStringLiteral("Curvature Path"));
    update();
}

PathData VectorCanvas::brushOutline(const QList<QPointF> &raw) const { return m_backend ? m_backend->brushOutline(raw, m_zoom) : PathData(); }

void VectorCanvas::averageAnchors(const QString &axis) {
    if (!m_backend || m_anchors.size() < 2) return;
    // The average is taken where the anchors sit on the page, so anchors of
    // differently transformed paths meet at one point.
    QHash<QString, std::pair<const Node *, QTransform>> paths;
    for (const AnchorRef &r : m_anchors) paths.insert(r.node, {});
    for (const Node *n : m_backend->document()->findMany(paths.keys())) paths[n->id] = {n, n->worldTransform()};
    QPointF sum; int count = 0;
    for (const AnchorRef &r : m_anchors) {
        const auto path = paths.constFind(r.node);
        const Node *n = path.value().first;
        if (!n || n->type != NodeType::Path || r.sub >= n->path.subs.size() || r.idx >= n->path.subs[r.sub].anchors.size()) continue;
        sum += path.value().second.map(n->path.subs[r.sub].anchors[r.idx].p); ++count;
    }
    if (count < 2) return;
    const QPointF avg = sum / count;
    editAnchorNodes(QStringLiteral("Average"), [&](Node *n, const QList<std::pair<int, int>> &refs) {
        const QTransform world = n->worldTransform(), inv = world.inverted();
        for (const auto &[s, i] : refs) {
            if (s >= n->path.subs.size() || i >= n->path.subs[s].anchors.size()) continue;
            Anchor &a = n->path.subs[s].anchors[i];
            const QPointF wp = world.map(a.p);
            const QPointF target(axis == QLatin1String("v") ? wp.x() : avg.x(), axis == QLatin1String("h") ? wp.y() : avg.y());
            const QPointF d = inv.map(target) - a.p;
            a.p += d; a.in += d; a.out += d;
        }
    });
    emit anchorsChanged();
    update();
}

void VectorCanvas::finishPen() { if (m_curveActive) curvatureFinish(false); else penFinish(false); }
void VectorCanvas::cancelPen() { m_penActive = false; m_pen = PathData(); m_curveActive = false; m_curve.clear(); m_curveCorner.clear(); m_penHasHover = false; emit penChanged(); update(); }
void VectorCanvas::penDeleteLast() {
    if (m_curveActive) { if (!m_curve.isEmpty()) { m_curve.removeLast(); m_curveCorner.removeLast(); } if (m_curve.isEmpty()) cancelPen(); else { emit penChanged(); update(); } return; }
    if (!m_penActive) return;
    if (!m_pen.subs.isEmpty() && !m_pen.subs.last().anchors.isEmpty()) m_pen.subs.last().anchors.removeLast();
    if (m_pen.anchorCount() == 0) cancelPen(); else { emit penChanged(); update(); }
}

void VectorCanvas::deleteAnchors() {
    if (!m_backend || m_anchors.isEmpty()) return;
    // A path left with no anchor goes altogether, in the same undo step.
    QStringList emptied;
    UndoStack *st = m_backend->document()->undoStack();
    st->beginMacro(QStringLiteral("Delete Anchor"));
    editAnchorNodes(QStringLiteral("Delete Anchor"), [&](Node *n, const QList<std::pair<int, int>> &refs) {
        QList<std::pair<int, int>> sorted = refs;
        std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.first != b.first ? a.first > b.first : a.second > b.second; });
        const NodeProps before = n->props();
        for (const auto &[s, i] : sorted) n->path.removeAnchor(s, i);
        if (n->path.anchorCount() == 0) { n->setProps(before); emptied << n->id; }
    });
    m_anchors.clear();
    emit anchorsChanged();
    if (!emptied.isEmpty()) { m_backend->selectIds(emptied); m_backend->deleteSelection(); }
    st->endMacro();
}

void VectorCanvas::selectAllAnchors() {
    m_anchors.clear();
    for (const Node *n : nodePaths())
        for (int s = 0; s < n->path.subs.size(); ++s) for (int i = 0; i < n->path.subs[s].anchors.size(); ++i) m_anchors.append({n->id, s, i});
    emit anchorsChanged(); update();
}

void VectorCanvas::clearAnchors() { if (m_anchors.isEmpty() && m_anchorNode.isEmpty()) return; m_anchors.clear(); m_anchorNode.clear(); emit anchorsChanged(); update(); }

// An Alt-drag copy groups its Duplicate with the transform that follows.
// The group is closed on every way out of the gesture (undo and redo do
// nothing while one is open); a cancelled gesture takes its copies back out
// and leaves nothing of them in the history.
void VectorCanvas::openCopyMacro(const QString &label) {
    closeCopyMacro(false);
    UndoStack *st = m_backend->document()->undoStack();
    m_copyMacroStack = st; m_copyMacroIndex = st->index(); m_copyMacroOpen = true;
    st->beginMacro(label);
}
void VectorCanvas::closeCopyMacro(bool cancel) {
    if (!m_copyMacroOpen) return;
    m_copyMacroOpen = false;
    UndoStack *st = m_backend ? m_backend->document()->undoStack() : nullptr;
    if (!st || st != m_copyMacroStack) return;
    st->endMacro();
    if (!cancel || st->index() != m_copyMacroIndex + 1) return;
    m_ownUndo = true; m_backend->undo(); m_ownUndo = false;
    if (st->index() == m_copyMacroIndex && st->count() > m_copyMacroIndex) { const_cast<QUndoCommand *>(st->command(m_copyMacroIndex))->setObsolete(true); st->redo(); }
}

void VectorCanvas::cancelInteraction() {
    m_localNodeChanges.clear(); m_committedTransforms.clear(); m_committedTranslation.reset(); m_pdfTransformOnly = false; m_sceneDirty = true;
    if (penActive()) { cancelPen(); return; }
    if (!m_backend) { m_anchorBefore.clear(); m_pencil.clear(); m_steadyLive = false; setMode(Mode::None); update(); return; }
    const QPointer<Backend> controller = m_backend;
    if (m_backend->editing()) m_backend->cancelEdit();
    if (!m_backend || m_backend != controller) { setMode(Mode::None); update(); return; }
    closeCopyMacro(true);
    if (!m_backend || m_backend != controller) { setMode(Mode::None); update(); return; }
    if (m_mode == Mode::DragAnchor || m_mode == Mode::DragHandle || m_mode == Mode::ConvertAnchor) restoreAnchorNodes();
    if (m_mode == Mode::Reshape) { if (Node *n = m_backend->document()->find(m_reshapeNode)) n->setProps(m_reshapeBefore); m_reshapeNode.clear(); }
    if ((m_mode == Mode::ArtboardMove || m_mode == Mode::ArtboardResize) && m_abIndex >= 0 && m_abIndex < m_backend->document()->artboards.size()) { m_backend->document()->artboards[m_abIndex].rect = m_abBefore; m_abIndex = -1; }
    if (m_mode == Mode::DragGuide) { m_backend->document()->guides = m_guidesBefore; m_guideIndex = -1; emit guidesChanged(); }
    if (m_mode == Mode::GradientDraw || m_mode == Mode::GradientHandle || m_mode == Mode::GradientStopDrag) { if (Node *n = m_backend->document()->find(m_gradNode)) n->setProps(m_gradBefore); m_gradPart = -1; }
    if (m_mode == Mode::EnvelopeCorner || m_mode == Mode::EnvelopeHandle) { if (Node *n = m_backend->document()->find(m_envNode)) n->setProps(m_envBefore); m_envHandle = -1; }
    if (m_mode == Mode::TouchMove || m_mode == Mode::TouchScale || m_mode == Mode::TouchRotate) { if (Node *t = m_backend->document()->find(m_touchNode)) m_backend->textHead(t)->setProps(m_touchBefore); }
    if (m_mode == Mode::MeshCorner || m_mode == Mode::MeshHandle) { if (Node *n = m_backend->document()->find(m_meshNode)) n->setProps(m_meshBefore); m_meshHandle = -1; }
    if (m_mode == Mode::PerspectiveHandle) perspectiveFinish(true);
    if (m_mode == Mode::PuppetPin) puppetCancel();
    if (m_mode == Mode::FreeformPoint) { if (Node *n=m_backend->document()->find(m_freeformNode)) n->setProps(m_freeformBefore); }
    if (m_mode == Mode::WidthDrag) { if (Node *n = m_backend->document()->find(m_widthNode)) n->setProps(m_widthBefore); m_widthNode.clear(); m_widthIndex = -1; }
    if (m_mode == Mode::TextFrame) { if (Node *n = m_backend->document()->find(m_frameNode)) n->setProps(m_frameBefore); m_frameNode.clear(); emit anchorsChanged(); }
    if (m_mode == Mode::PatternMove || m_mode == Mode::PatternScale || m_mode == Mode::PatternRotate) { if (Node *n = m_backend->document()->find(m_patNode)) n->setProps(m_patBefore); m_patNode.clear(); m_pivotLabel.clear(); }
    extraToolCancel();
    m_marquee = QRectF(); m_drawRect = QRectF(); m_pencil.clear(); m_pencilPressure.clear(); m_pencilAngle.clear(); m_steadyLive = false;
    setMode(Mode::None);
    update();
}

void VectorCanvas::setAnchorType(const QString &type) {
    if (!m_backend || m_anchors.isEmpty()) return;
    editAnchorNodes(QStringLiteral("Convert Anchor"), [&](Node *n, const QList<std::pair<int, int>> &refs) {
    for (const auto &[s, i] : refs) {
        if (s >= n->path.subs.size() || i >= n->path.subs[s].anchors.size()) continue;
        Anchor &a = n->path.subs[s].anchors[i];
        const int cnt = n->path.subs[s].anchors.size();
        if (type == QLatin1String("corner")) { a.in = a.out = a.p; a.type = Anchor::Corner; continue; }
        if (!a.hasIn() && !a.hasOut()) {
            const QPointF prev = n->path.subs[s].anchors[(i + cnt - 1) % cnt].p, next = n->path.subs[s].anchors[(i + 1) % cnt].p;
            QPointF dir = next - prev; const qreal l = std::hypot(dir.x(), dir.y());
            if (l > 1e-6) { dir /= l; const qreal len = std::min(QLineF(a.p, prev).length(), QLineF(a.p, next).length()) / 3; a.in = a.p - dir * len; a.out = a.p + dir * len; }
        }
        if (type == QLatin1String("symmetric")) { a.type = Anchor::Symmetric; a.in = a.p - (a.out - a.p); }
        else a.type = Anchor::Smooth;
    }
    });
}

// ── painting ────────────────────────────────────────────────────────────

void VectorCanvas::prepareArtwork() {
    if (!m_backend) return;
    m_pdfPreview.refresh();
    const qreal dpr = std::max<qreal>(window() ? window()->devicePixelRatio() : 1.0, 1.0);
    const QSize px(std::max(1, int(std::ceil(width()*dpr))), std::max(1, int(std::ceil(height()*dpr))));
    if (!m_auditRequested && !m_sceneDirty && !m_pdfRefine && m_artworkSize == px && m_artworkDpr == dpr && m_frameView == viewTransform()
        && m_frameSkip == m_editingText && !qEnvironmentVariableIsSet("OMAVECTOR_CANVAS_DISABLE_CACHE")) return;
    updateLiveGesture();
    if (m_sceneDirty && !m_pdfTransformOnly && m_liveGeneration) m_liveDropCache = true;
    const bool committed=m_sceneDirty && !m_committedTransforms.isEmpty()
        && m_frameSkip==m_editingText && m_drawingCache.supportsLocalChanges();
    if(committed) {
        const auto &doc=*m_backend->document();
        const auto nodes = doc.findMany(m_committedTransforms);
        m_boundsCache.invalidateAncestorNodes(nodes);
        m_drawingCache.invalidateAncestorNodes(nodes);
        m_pdfPreview.retainGpuTransformNodes(nodes, m_committedTranslation);
    } else if (m_frameSkip != m_editingText || (m_sceneDirty && (!m_pdfTransformOnly || !m_liveSafe))) m_pdfPreview.clear();
    if (!committed && m_sceneDirty && (!m_pdfTransformOnly || !m_liveSafe)) {
        const auto &doc=*m_backend->document();
        if(m_drawingCache.invalidateLocalContent(doc,m_localNodeChanges))
            m_boundsCache.invalidateLocalContent(doc,m_localNodeChanges);
        else { m_boundsCache.reset(doc);m_drawingCache.reset(doc); }
    }
    m_localNodeChanges.clear();m_committedTransforms.clear(); m_committedTranslation.reset();
    m_transformCachesDirty |= m_sceneDirty && m_pdfTransformOnly && m_liveSafe;
    m_pdfTransformOnly = false;
    m_pdfRefine = false;
    m_artworkSize = px; m_artworkDpr = dpr; ++m_artworkRevision;
    // Upload batches and captured images may still own the previous pixels.
    // Reuse only an unshared allocation; painting must never detach and copy
    // obsolete frame contents or mutate an outstanding reader's image.
    m_recycledFrame = !qEnvironmentVariableIsSet("OMAVECTOR_NO_CPU_FRAME_REUSE") && m_frame.isDetached()
        ? std::move(m_frame) : QImage();
    m_frame = {}; m_displayFrame = {}; m_sceneDirty = false;
    m_frameView = viewTransform(); m_frameSkip = m_editingText;
    m_frameError = m_backend->colorError();
}
// A live canvas gesture only moves what the pointer holds, so every other
// layer in the document is still the one recorded on the previous frame. This
// works out whether that is true right now, and which nodes are excluded from
// it: the ones being dragged and every ancestor, whose layers contain them.
// Anything referring to a moved node by name — an instance, text on a path, a
// clip or a mask — changes without being one of them, so the whole gesture
// gives up on reuse rather than reason about it.
void VectorCanvas::updateLiveGesture() {
    const bool anchorTransform = m_mode == Mode::DragAnchor && m_anchorTransformOnly && !m_anchorDragIds.isEmpty();
    const bool editing = m_backend && (m_backend->editing() || anchorTransform) && !m_backend->document()->isolating()
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_LAYER_CACHE");
    const QStringList moving = editing ? (anchorTransform ? m_anchorDragIds : m_backend->editingIds()) : QStringList();
    if (moving == m_liveMovingIds && (!m_sceneDirty || m_pdfTransformOnly
        || (!m_committedTransforms.isEmpty() && m_drawingCache.supportsLocalChanges()))) return;
    m_liveMovingIds = moving;
    m_liveRoots = QSet<QString>(moving.cbegin(), moving.cend());
    m_liveDropCache = true;                  // whatever was kept belongs to the last one
    m_liveMoving.clear();
    if (moving.isEmpty()) { m_liveGeneration = 0; m_liveSafe = false; return; }
    const auto movingNodes = m_backend->document()->findMany(moving);
    for (const Node *movingNode : movingNodes) {
        for (const Node *n = movingNode; n; n = n->parent) {
            if (!n->id.isEmpty()) m_liveMoving.insert(n->id);
            if (n->isLivePaint()) for (const auto &face : n->children) if (face->isLivePaintFace()) m_liveMoving.insert(face->id);
        }
        m_liveMoving.insert(movingNode->id);
    }
    // Give up when a moved node is referred to by name: those references
    // repaint elsewhere in the document without the referrer moving.
    QSet<QString> movingSet(moving.cbegin(), moving.cend());
    // Moving a group also moves every descendant referenced outside it.
    for (Node *root : movingNodes) {
        std::vector<Node *> subtree; root->collect(subtree);
        for (const Node *n : subtree) movingSet.insert(n->id);
    }
    bool referenced = false;
    std::vector<Node *> all;
    m_backend->document()->root()->collect(all);
    for (const Node *n : all) {
        const auto names = {n->href, n->clipRef, n->maskRef, n->text.pathRef};
        for (const QString &ref : names) {
            QString id = ref;
            if (id.startsWith(QLatin1Char('#'))) id = id.mid(1);
            if (!id.isEmpty() && movingSet.contains(id) && !movingSet.contains(n->id)) { referenced = true; break; }
        }
        if (referenced) break;
    }
    m_liveSafe = !referenced;
    // Unique layer keys and transform invalidation protect simple native pages;
    // retain their GPU base so a changed region can be repaired in place.
    if (m_liveSafe && m_pdfTransformOnly && m_drawingCache.supportsLocalChanges()
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_PAGE_PATCH")) m_liveDropCache=false;
    static std::atomic<quint64> gesture{0};
    m_liveGeneration = m_liveSafe ? ++gesture : 0;
}

void VectorCanvas::paintScene(Painter &sp, bool exact) {
    if (!m_backend) return;
    // Once detached, only the private caches are painted. Avoid updating the
    // dormant live caches on every synchronization; refresh them if used again.
    if (!exact && m_transformCachesDirty) {
        const Document &doc = *m_backend->document();
        const auto nodes = doc.findMany(m_liveMovingIds);
        m_boundsCache.invalidateAncestorNodes(nodes);
        m_drawingCache.invalidateAncestorNodes(nodes);
        m_pdfPreview.retainGpuTransformNodes(nodes);
        m_transformCachesDirty = false;
    }
    // A gesture began or ended: nothing kept for the last one may be reused.
    if (!exact && m_liveDropCache) { if(qEnvironmentVariableIsSet("OMAVECTOR_TRACE_PAGE_PATCH"))qWarning()<<"PAGE-DROP"; sp.dropCachedLayers(); m_liveDropCache = false; }
    if (!m_frameError.isEmpty()) throw std::runtime_error(m_frameError.toStdString());
    const Document &doc = *m_backend->document();
    sp.setAntialias(m_backend->smoothPreview()); sp.setSmoothImages(m_backend->smoothPreview());
    RenderOptions opt = sceneOptions(exact);

        if (doc.isolating()) {
            // Symbol editing: the rest of the document stays visible as faded
            // context, the symbol's content is drawn live on top.
            RenderOptions context = opt;
            context.rootOverride = doc.baseRoot();
            context.skipId.clear();
            SceneRenderer::render(sp, doc, context);
            sp.save();
            sp.setOpacity(0.72);
            sp.fillRect(m_pixelArea.isEmpty() ? boundingRect() : QRectF(QPointF(), m_pixelArea.size()), QBrush(m_pasteboard));
            sp.restore();
            opt.drawArtboards = false;
            // A clipping path is a window, not a painted shape: show it as an
            // outline so the artwork it clips stays readable underneath. An
            // opacity mask paints, since its lightness is the point.
            if (m_backend->editingClipKind() == QLatin1String("clip")) opt.outline = true;
        }
    SceneRenderer::render(sp, doc, opt);

}
RenderOptions VectorCanvas::sceneOptions(bool exact) {
    const Document &doc = *m_backend->document();
    RenderOptions opt;
    // Pixel Preview paints the visible document pixels one to one.
    opt.view = m_pixelArea.isEmpty() ? viewTransform() : QTransform::fromTranslate(-m_pixelArea.left(), -m_pixelArea.top());
    // Interactive: pattern tiles and mesh gradients may be reused across a
    // range of magnifications rather than rasterized again every zoom step.
    opt.audit = exact ? nullptr : m_activeAudit;
    opt.approximateTextures = !exact;
    opt.cullToClip = !exact;
    opt.pdfPreview = exact ? nullptr : &m_pdfPreview;
    opt.boundsCache = exact ? nullptr : &m_boundsCache;
    opt.drawingCache = exact || qEnvironmentVariableIsSet("OMAVECTOR_NO_VECTOR_CACHE") ? nullptr : &m_drawingCache;
    opt.pdfNavigation = !exact && m_pdfNavigating;
    opt.pdfDraft = !exact && (m_backend->editing() || (m_mode == Mode::DragAnchor && m_anchorTransformOnly));
    if (!exact && m_liveSafe) opt.pdfTransformRoots = &m_liveMovingIds;
    if (!exact && m_liveSafe) opt.liveRoots = m_liveRoots;
    opt.liveGeneration = exact ? 0 : m_liveGeneration;
    opt.liveMoving = exact ? nullptr : &m_liveMoving;
    opt.outline = m_backend->outlineMode();
    opt.showPathGuides = m_backend->guidesVisible();
    opt.overprintPreview = m_backend->overprintPreview();
    if (m_backend->showSeparationsPreview()) {
        Backend *be = m_backend;
        opt.mapColor = [be](const QColor &c) { return be->mapSeparationColor(c); };
    }
    opt.outlineColor = m_accent;
    opt.baseDir = doc.resourceBaseDir();
    opt.skipId = m_editingText;
    return opt;
}
// Pixel Preview: the artwork as it rasterises at 100%. The visible document
// area is painted at one pixel per document unit on the whole-pixel grid an
// export uses, then drawn onto the view without smoothing, so each document
// pixel shows as a hard-edged block when zoomed in. Painted exactly (no
// preview caches or draft textures) because the point is to match the export.
// Returns false when the preview is off or the visible area is too large to
// hold at 1:1 (far zoomed out); the caller then paints the ordinary view.
bool VectorCanvas::paintPixelPreview(QImage &target, SceneRenderer::Engine engine) {
    if (!m_backend || !m_backend->pixelPreview()) return false;
    const QTransform view = viewTransform();
    const QRectF visible = view.inverted().mapRect(QRectF(0, 0, width(), height()));
    const QPoint from(qFloor(visible.left()), qFloor(visible.top()));
    const QRect area(from, QSize(qCeil(visible.right()) - from.x(), qCeil(visible.bottom()) - from.y()));
    constexpr qint64 maxPixels = 4 * 1024 * 1024;   // 64 MB of float pixels
    if (area.isEmpty() || qint64(area.width()) * area.height() > maxPixels) return false;
    QImage raster(area.size(), OmaColor::PaintFormat);
    if (raster.isNull()) return false;
    raster.fill(Qt::transparent);
    m_pixelArea = area;
    try { auto p = SceneRenderer::makePainter(raster, engine); paintScene(*p, true); }
    catch (...) { m_pixelArea = {}; throw; }
    m_pixelArea = {};
    QPainter painter(&target);
    painter.setCompositionMode(QPainter::CompositionMode_Source);
    // Zoomed out, the 100% pixels are averaged down; zoomed in, enlarged as blocks.
    painter.setRenderHint(QPainter::SmoothPixmapTransform, std::sqrt(std::abs(view.determinant())) < 1);
    painter.setTransform(view);
    painter.drawImage(QPointF(area.topLeft()), raster);
    return true;
}
void VectorCanvas::prepareFrame() {
    if (!m_backend) return;
    prepareArtwork();
    if (!m_frame.isNull()) return;
    try {
        if (m_recycledFrame.size() == m_artworkSize && m_recycledFrame.format() == OmaColor::PaintFormat
            && m_recycledFrame.isDetached()) {
            m_frame = std::move(m_recycledFrame); ++m_cpuFrameReuses;
        } else {
            m_recycledFrame = {}; // release a mismatched buffer before allocating
            m_frame = QImage(m_artworkSize, OmaColor::PaintFormat);
        }
        m_recycledFrame = {};
        if (m_frame.isNull()) throw std::runtime_error("Cannot allocate the canvas image");
        m_frame.setDevicePixelRatio(m_artworkDpr); m_frame.fill(Qt::transparent);
        const auto engine = SceneRenderer::engineFromName(m_backend->renderEngine());
        if (!paintPixelPreview(m_frame, engine)) { auto p = SceneRenderer::makePainter(m_frame, engine); paintScene(*p); }
        ++m_sceneRenders;
    } catch (const std::exception &e) {
        m_frameError = QString::fromUtf8(e.what()); m_frame = {}; m_displayFrame = {};
    }
}

void VectorCanvas::paintOverlays(OverlayPainter &p) {
    if (!m_backend) return;
    p.setRenderHint(QPainter::Antialiasing, m_backend->smoothPreview());
    p.setRenderHint(QPainter::SmoothPixmapTransform, m_backend->smoothPreview());
    if (!m_frameError.isEmpty()) {
        p.setPen(QColor(255, 190, 90)); p.drawText(boundingRect().adjusted(24, 24, -24, -24), Qt::AlignTop | Qt::TextWordWrap, tr("Colour preview unavailable: %1").arg(m_frameError));
    }
    if (m_backend->showGrid()) drawGrid(p);
    drawArtboardChrome(p);
    drawArtboardHandles(p); drawGuides(p); drawOverlays(p); ++m_overlayRenders;
}

namespace {
CanvasSurface::View viewFor(Backend *b) {
    const bool cmyk = b->proofMode() == QLatin1String("cmyk");
    return {b->document()->colorProfile, b->proofMode() == QLatin1String("gray"), b->proofMode() != QLatin1String("off") && b->gamutWarning(), cmyk, cmyk ? PrintColor::profilePath() : QString()};
}
}

void VectorCanvas::paintReference(QPainter *p) {
    p->fillRect(boundingRect(),m_pasteboard);if(!m_backend)return;
    const qreal dpr=p->device()->devicePixelRatioF();
    QImage image(QSize(qCeil(width()*dpr),qCeil(height()*dpr)),OmaColor::PaintFormat);
    image.setDevicePixelRatio(dpr);image.fill(Qt::transparent);
    {const auto engine = qEnvironmentVariable("OMAVECTOR_CANVAS_REFERENCE_ENGINE") == "skia" ? SceneRenderer::Engine::Skia : SceneRenderer::Engine::Qt;
     if(!paintPixelPreview(image,engine)){auto reference=SceneRenderer::makePainter(image,engine);paintScene(*reference,true);}}
    const auto view=viewFor(m_backend);
    auto display=OmaColor::display(image,OmaColor::linearSpace(view.workingSpace),view.grayscale?QStringLiteral("Grayscale"):QStringLiteral("Standard"),view.gamutWarning&&!view.cmyk).convertToFormat(QImage::Format_ARGB32_Premultiplied);
    if(view.cmyk)display=PrintColor::proof(display,view.gamutWarning).convertToFormat(QImage::Format_ARGB32_Premultiplied);
    display.setDevicePixelRatio(dpr);p->drawImage(QPointF(),display);
    QtPainter target(*p);OverlayPainter overlays(target);paintOverlays(overlays);
}

void VectorCanvas::paint(QPainter *p) {
    p->fillRect(boundingRect(), m_pasteboard);
    if (!m_backend) return;
    prepareFrame();
    const CanvasSurface::View view = viewFor(m_backend);
    try {
        if (!m_frame.isNull()) {
            if (m_displayKey != m_frame.cacheKey() || !(m_displayView == view) || m_displayFrame.isNull()) {
                m_displayFrame = OmaColor::display(m_frame, OmaColor::linearSpace(view.workingSpace), view.grayscale ? QStringLiteral("Grayscale") : QStringLiteral("Standard"), view.gamutWarning && !view.cmyk).convertToFormat(QImage::Format_ARGB32_Premultiplied);
                if (view.cmyk) m_displayFrame = PrintColor::proof(m_displayFrame, view.gamutWarning).convertToFormat(QImage::Format_ARGB32_Premultiplied);
                m_displayFrame.setDevicePixelRatio(m_frame.devicePixelRatio()); m_displayKey = m_frame.cacheKey(); m_displayView = view;
            }
            p->drawImage(QPointF(0, 0), m_displayFrame);
        }
    } catch (const std::exception &e) { m_frameError = QString::fromUtf8(e.what()); }
    { QtPainter target(*p); OverlayPainter overlays(target); paintOverlays(overlays); }
}

QSGNode *VectorCanvas::updatePaintNode(QSGNode *old, UpdatePaintNodeData *) {
    // Qt may synchronize dirty scene nodes inside hidden workspaces. Avoid
    // rendering their artwork or evicting the active canvas's VRAM caches.
    if (!isVisible() || width() <= 0 || height() <= 0 || !window()) { delete old; return nullptr; }
    // Everything between the pointer handler returning and this call: the
    // interface's own polish and binding work, and the wait for the render
    // thread. It belongs to neither the tools nor the canvas.
    if (m_pointerDone > 0) { m_syncDelayMs = (frameClock().nsecsElapsed() - m_pointerDone) / 1e6; m_pointerDone = 0; }
    QElapsedTimer timer; timer.start();
    const auto brushStart = Brushes::work();
    prepareArtwork();
    CanvasSurface::Artwork artwork;
    if (m_backend) {
        artwork.pixels = m_artworkSize; artwork.dpr = m_artworkDpr; artwork.revision = m_artworkRevision;
        // Pixel Preview is painted on the CPU at document resolution and the
        // frame uploaded; the GPU recording and detached scene stay out of it.
        const bool pixels = m_backend->pixelPreview();
        if (m_backend->renderEngine() == "skia" && !pixels) artwork.paint = [this](Painter &p) { paintScene(p); };
        artwork.cpuImage = [this]() { prepareFrame(); return m_frame; };
        if (m_liveSafe && m_frameError.isEmpty() && !m_auditRequested && !pixels) {
            artwork.detach = [this](CanvasScene &scene) {
                return scene.synchronize(*m_backend->document(), sceneOptions(false), m_liveMovingIds, m_backend->smoothPreview(), 8192, 4, boundingRect());
            };
        }
        artwork.completion = m_frameCompletion;
    }
    const qreal dpr = std::max<qreal>(window()->devicePixelRatio(), 1.0);
    // Diagnostic only: leaves the overlay pass out.
    // The frame counter still advances.
    const bool skipOverlays = Q_UNLIKELY(qEnvironmentVariableIsSet("OMAVECTOR_CANVAS_NO_OVERLAYS"));
    CanvasSurface::Overlays overlays;
    overlays.pixels = QSize(std::max(1, int(std::ceil(width()*dpr))), std::max(1, int(std::ceil(height()*dpr))));
    overlays.dpr = dpr;
    overlays.paint = [this, skipOverlays](Painter &target) {
        QElapsedTimer timer; timer.start();
        if (!skipOverlays) { OverlayPainter painter(target); paintOverlays(painter); }
        m_overlayMs = timer.nsecsElapsed() / 1e6; ++m_overlayRenders;
    };
    // Prepared only when the overlays cannot be recorded on the GPU.
    overlays.cpuImage = [this, skipOverlays, dpr]() {
        QElapsedTimer timer; timer.start();
        QImage image(QSize(std::max(1, int(std::ceil(width()*dpr))), std::max(1, int(std::ceil(height()*dpr)))), QImage::Format_ARGB32_Premultiplied);
        if (!image.isNull()) {
            image.setDevicePixelRatio(dpr); image.fill(Qt::transparent);
            if (!skipOverlays) { QPainter raster(&image); QtPainter target(raster); OverlayPainter painter(target); paintOverlays(painter); }
        }
        m_overlayMs = timer.nsecsElapsed() / 1e6; ++m_overlayRenders;
        return image;
    };
    CanvasSurface::View view;
    if (m_backend) view = viewFor(m_backend);
    RenderAudit audit;
    const bool capture = m_auditRequested;
    m_activeAudit = capture ? &audit : nullptr;
    QSGNode *result = nullptr;
    try { result = CanvasSurface::update(old, window(), artwork, overlays, m_pasteboard, QSizeF(width(), height()), view, m_surfaceStats); }
    catch (const std::exception &e) {
        m_frameError = QString::fromUtf8(e.what());
        result = CanvasSurface::update(old, window(), {}, overlays, m_pasteboard, QSizeF(width(), height()), view, m_surfaceStats);
    }
    // GPU artwork does not need a retained CPU frame allocation.
    m_recycledFrame = {};
    m_activeAudit = nullptr;
    const bool previewPending=m_pdfPreview.pending();
    const QString previewError=m_pdfPreview.error();
    if(previewPending)QMetaObject::invokeMethod(this,[this]{if(!m_pdfBackgroundTimer.isActive())m_pdfBackgroundTimer.start();},Qt::QueuedConnection);
    const QString status = m_surfaceStats.gpuArtwork
        ? m_surfaceStats.gpuOverlays ? tr("Canvas: Vulkan accelerated drawing, tools, compositing and effects")
                                     : tr("Canvas: Vulkan accelerated drawing, compositing and effects, CPU tools")
        : m_surfaceStats.gpuDisplay ? tr("Canvas: CPU drawing, Vulkan colour preview") : tr("Canvas: CPU rendering");
    QString detail = m_surfaceStats.fallbackReason.isEmpty() ? status : status + QStringLiteral(" — ") + m_surfaceStats.fallbackReason;
    if(previewPending)detail += tr(" — Preparing artwork preview…");
    if(!previewError.isEmpty())detail += tr(" — Preview unavailable: %1").arg(previewError);
    const QString failure=m_frameError.isEmpty()?previewError:m_frameError;
    const auto sequence=m_reportSequence;
    QMetaObject::invokeMethod(this, [this, detail, failure, sequence] {
        if(sequence!=m_reportSequence)return;
        if (m_renderingStatus != detail || m_previewError!=failure) {
            m_renderingStatus = detail; m_previewError=failure; emit renderingStatusChanged();
        }
    }, Qt::QueuedConnection);
    m_prepareMs = timer.nsecsElapsed() / 1e6;
    const Brushes::Work brushes = Brushes::work();
    m_brushMs = brushes.milliseconds - brushStart.milliseconds;
    m_brushExpansions = brushes.expansions - brushStart.expansions;
    if (capture && m_backend) {
        m_auditRequested = false;
        if (!m_surfaceStats.gpuArtwork) audit.cpu(view.cmyk ? tr("CPU full-canvas CMYK press proof") : tr("CPU full-canvas drawing: software renderer or GPU unavailable"));
        auto report = audit.result(); report["frameError"] = m_frameError; report["stats"] = renderingStats(); report["status"] = detail;
        report["documentId"] = m_backend->activeDocumentId(); report["version"] = m_backend->version();
        report["capturedAt"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
        report["limitations"] = tr("One frame, with current caches. Times measure CPU preparation, include child objects and audit overhead, and are not GPU execution times. Cached groups hide their individual children. GPU memory counters cover OmaVector canvas allocations, not all driver memory. Parsing, editing, geometry preparation, text shaping, image decoding, thumbnails and exports can still use the CPU.");
        const auto sequence = m_reportSequence;
        QMetaObject::invokeMethod(this, [this, report, sequence] {
            if (!m_backend || sequence != m_reportSequence || report.value("documentId").toString() != m_backend->activeDocumentId()) return;
            m_performanceReport = report; emit performanceReportChanged();
        }, Qt::QueuedConnection);
    }
    return result;
}

void VectorCanvas::paintOverlaysPublic(Painter &target) { OverlayPainter painter(target); paintOverlays(painter); }
void VectorCanvas::capturePerformanceReport() {
    if (!m_backend) return;
    ++m_reportSequence; m_performanceReport.clear(); m_auditRequested = true;
    emit performanceReportChanged(); update();
}
void VectorCanvas::copyPerformanceReport(const QString &graphicsStatus) {
    if (m_performanceReport.isEmpty()) return;
    auto report = m_performanceReport; report["graphics"] = graphicsStatus;
    QGuiApplication::clipboard()->setText(QString::fromUtf8(QJsonDocument::fromVariant(report).toJson(QJsonDocument::Indented)));
}
QVariantMap VectorCanvas::renderingStats() const {
    auto surface = m_surfaceStats;
    const auto completed = m_frameCompletion->read();
    const bool detached = m_surfaceStats.detachedPending && completed.revision == m_artworkRevision
        && completed.stats.detachedFrames;
    if (detached) surface = completed.stats;
    QVariantMap result{{"outlineCacheHits",qulonglong(m_outlineCacheHits)},
            {"outlineCacheBytes",qlonglong(m_outlineDrawing ? m_outlineDrawing->bytes() : 0)},
            {"sceneRenders", qulonglong(m_sceneRenders)}, {"overlayRenders", qulonglong(m_overlayRenders)},
            {"cpuFrameReuses", qulonglong(m_cpuFrameReuses)},
            {"pdfPreviewHits", qulonglong(m_pdfPreview.hits())}, {"pdfPreviewRenders", qulonglong(m_pdfPreview.renders())},
            {"pdfGpuGroups", qulonglong(m_pdfPreview.gpuGroups())},
            {"pdfGpuPatches", qulonglong(m_pdfPreview.gpuPatches())},
            {"pdfGpuMasks", qulonglong(m_pdfPreview.gpuMasks())}, {"pdfCpuMasks", qulonglong(m_pdfPreview.cpuMasks())},
            {"pdfPreviewPending",m_pdfPreview.pending()},{"pdfPreviewError",m_pdfPreview.error()},
            {"pdfPreviewCancellations",qulonglong(m_pdfPreview.cancellations())},
            {"pdfGpuCacheHits", qulonglong(m_pdfPreview.gpuHits())}, {"pdfGpuRefinements", qulonglong(m_pdfPreview.gpuRefinements())},
            {"gpuDisplay", surface.gpuDisplay}, {"gpuArtwork", surface.gpuArtwork},
            {"gpuSceneRenders", qulonglong(surface.gpuSceneRenders)},
            {"boundsCacheEntries", m_boundsCache.size()},
            {"vectorCacheEntries", m_drawingCache.size()}, {"vectorCacheBytes", m_drawingCache.bytes()},
            {"vectorCacheHits", QVariant::fromValue<qulonglong>(m_drawingCache.hits())},
            {"gpuAllocatedBytes", qulonglong(surface.gpuAllocatedBytes)}, {"gpuFrameBudgetBytes", qulonglong(surface.gpuFrameBudget)},
            {"gpuVectorTileHits", qulonglong(surface.gpuVectorTileHits)},
            {"gpuVectorTileBuilds", qulonglong(surface.gpuVectorTileBuilds)},
            {"gpuCacheBytes", qulonglong(surface.gpuCacheBytes)}, {"gpuCacheBudgetBytes", qulonglong(surface.gpuCacheBudget)},
            {"gpuLayerPasses", qulonglong(surface.gpuLayerPasses)}, {"gpuEffects", qulonglong(surface.gpuEffects)}, {"gpuLayerAllocMs", surface.gpuLayerAllocMs}, {"canvasFallbackReason", surface.fallbackReason}, {"sceneUploads", qulonglong(surface.sceneUploads)},
            {"cpuDisplayTransforms", qulonglong(surface.cpuTransforms)}, {"lastPrepareMs", m_prepareMs + surface.detachedPaintMs},
            {"lastSyncPrepareMs", m_prepareMs}, {"lastOverlayMs", m_overlayMs},
            {"gpuOverlays", surface.gpuOverlays}, {"overlayUploads", qulonglong(surface.overlayUploads)},
            {"detachedFrames", qulonglong(surface.detachedFrames)}, {"lastDetachedPaintMs", surface.detachedPaintMs},
            {"detachedPending", surface.detachedPending},
            {"detachedRenderThread", surface.detachedThread},
            {"lastBrushMs", m_brushMs + (detached ? completed.brushMs : 0)}, {"lastBrushExpansions", qulonglong(m_brushExpansions + (detached ? completed.brushExpansions : 0))}, {"lastPointerMs", m_pointerMs}, {"lastSyncDelayMs", m_syncDelayMs},
            {"overlayFallbackReason", surface.overlayFallbackReason}};
    if (detached) for (auto it = completed.artworkStats.cbegin(); it != completed.artworkStats.cend(); ++it)
        result[it.key()] = result.value(it.key()).toULongLong() + it.value().toULongLong();
    return result;
}

void VectorCanvas::drawGuides(OverlayPainter &p) {
    const Document &doc = *m_backend->document();
    const bool preview = m_mode == Mode::NewGuide && m_newGuideInside;
    if (!doc.guidesVisible && !preview) return;
    p.save();
    p.setRenderHint(QPainter::Antialiasing, false);
    QFont f(m_fontFamily); f.setPixelSize(10); p.setFont(f);
    auto line = [&](bool horizontal, qreal pos, bool active, const QColor &own = QColor(), bool locked = false) {
        QColor c = own.isValid() ? own : m_guideColor;
        if (own.isValid()) c.setAlphaF(active ? 1.0 : 0.8); else if (active) c.setAlpha(255);
        QPen pen(c, 1); pen.setCosmetic(true);
        if (locked) pen.setStyle(Qt::DashLine);   // a locked guide reads as pinned
        p.setPen(pen);
        const qreal at = std::round(horizontal ? docToView(QPointF(0, pos)).y() : docToView(QPointF(pos, 0)).x()) + 0.5;
        if (horizontal) p.drawLine(QPointF(0, at), QPointF(width(), at)); else p.drawLine(QPointF(at, 0), QPointF(at, height()));
        if (active) {
            const QString label = (horizontal ? QStringLiteral("y %1") : QStringLiteral("x %1")).arg(formatNumber(pos, 1));
            p.setPen(m_labelColor);
            if (horizontal) p.drawText(QPointF(6, at - 4), label); else p.drawText(QPointF(at + 5, 12), label);
        }
    };
    if (doc.guidesVisible) for (int i = 0; i < doc.guides.size(); ++i) line(doc.guides[i].horizontal, doc.guides[i].pos, i == m_guideIndex, doc.guides[i].color, doc.guides[i].locked || doc.guidesLocked);
    if (preview) line(m_newGuideH, m_newGuidePos, true);
    p.restore();
}

void VectorCanvas::drawSnapLines(OverlayPainter &p) {
    if ((m_snapLines.isEmpty() && m_snapGaps.isEmpty()) || m_mode == Mode::None) return;
    p.save();
    p.setRenderHint(QPainter::Antialiasing, false);
    QPen pen(m_accent, 1); pen.setCosmetic(true);
    p.setPen(pen); p.setBrush(Qt::NoBrush);
    const qreal pad = 12;   // view px past the joined extents
    QFont f(m_fontFamily); f.setPixelSize(10); p.setFont(f);
    const QFontMetricsF fm(f);
    auto tag = [&](const QPointF &at, const QString &text) {
        const QRectF box(at.x(), at.y(), fm.horizontalAdvance(text) + 8, 15);
        p.save();
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen); p.setBrush(QColor(0x0B, 0x0E, 0x13, 220)); p.drawRoundedRect(box, 3, 3);
        p.setPen(Qt::white); p.drawText(box, Qt::AlignCenter, text);
        p.restore();
    };
    // Equal gaps: a dimension line per gap, ticked at both ends, with the distance.
    for (const SnapGap &g : m_snapGaps) {
        if (g.horizontal) {
            const qreal y = std::round(docToView(QPointF(0, g.pos)).y()) + 0.5;
            const qreal x1 = docToView(QPointF(g.a, 0)).x(), x2 = docToView(QPointF(g.b, 0)).x();
            p.drawLine(QPointF(x1, y), QPointF(x2, y));
            p.drawLine(QPointF(x1 + 0.5, y - 5), QPointF(x1 + 0.5, y + 5)); p.drawLine(QPointF(x2 + 0.5, y - 5), QPointF(x2 + 0.5, y + 5));
            const QString t = formatNumber(g.value, 1);
            tag(QPointF((x1 + x2) / 2 - (fm.horizontalAdvance(t) + 8) / 2, y - 20), t);
        } else {
            const qreal x = std::round(docToView(QPointF(g.pos, 0)).x()) + 0.5;
            const qreal y1 = docToView(QPointF(0, g.a)).y(), y2 = docToView(QPointF(0, g.b)).y();
            p.drawLine(QPointF(x, y1), QPointF(x, y2));
            p.drawLine(QPointF(x - 5, y1 + 0.5), QPointF(x + 5, y1 + 0.5)); p.drawLine(QPointF(x - 5, y2 + 0.5), QPointF(x + 5, y2 + 0.5));
            const QString t = formatNumber(g.value, 1);
            tag(QPointF(x + 6, (y1 + y2) / 2 - 7), t);
        }
    }
    for (const SnapLine &l : m_snapLines) {
        if (l.kind == Snapper::FromGrid) continue;
        if (l.isRay) {
            // A tangent or perpendicular: the construction line from the
            // fixed end out past the touch point, a ring where it touches.
            const QPointF a = docToView(l.p1), b = docToView(l.p2), t = docToView(l.touch);
            const QPointF dir = b - a;
            const qreal len = std::hypot(dir.x(), dir.y());
            if (len < 1e-6) continue;
            const QPointF u = dir / len;
            const qreal reach = std::max(len, QLineF(a, t).length()) + 40;
            p.save();
            p.setRenderHint(QPainter::Antialiasing, true);
            p.drawLine(a - u * 20, a + u * reach);
            p.drawEllipse(t, 4, 4);
            p.restore();
            tag(t + QPointF(8, 8), l.kind == Snapper::FromTangent ? QStringLiteral("tangent") : QStringLiteral("perpendicular"));
            continue;
        }
        if (l.isPoint) {
            // An anchor or a crossing: a small diamond, and a word for which.
            const QPointF c = docToView(l.point);
            p.save();
            p.setRenderHint(QPainter::Antialiasing, true);
            QPolygonF d; d << c + QPointF(0, -5) << c + QPointF(5, 0) << c + QPointF(0, 5) << c + QPointF(-5, 0);
            p.drawPolygon(d);
            p.restore();
            tag(c + QPointF(8, 8), l.kind == Snapper::FromIntersection ? QStringLiteral("intersect") : QStringLiteral("anchor"));
            continue;
        }
        if (l.horizontal) {
            const qreal y = std::round(docToView(QPointF(0, l.pos)).y()) + 0.5;
            qreal x1 = docToView(QPointF(l.a, 0)).x() - pad, x2 = docToView(QPointF(l.b, 0)).x() + pad;
            if (l.kind == Snapper::FromGuide) { x1 = 0; x2 = width(); }
            x1 = std::max<qreal>(x1, 0); x2 = std::min<qreal>(x2, width());
            p.drawLine(QPointF(x1, y), QPointF(x2, y));
        } else {
            const qreal x = std::round(docToView(QPointF(l.pos, 0)).x()) + 0.5;
            qreal y1 = docToView(QPointF(0, l.a)).y() - pad, y2 = docToView(QPointF(0, l.b)).y() + pad;
            if (l.kind == Snapper::FromGuide) { y1 = 0; y2 = height(); }
            y1 = std::max<qreal>(y1, 0); y2 = std::min<qreal>(y2, height());
            p.drawLine(QPointF(x, y1), QPointF(x, y2));
        }
    }
    p.restore();
}

void VectorCanvas::drawGrid(OverlayPainter &p) {
    if (m_backend->perspectiveActive()) { drawPerspectiveGrid(p); return; }
    const qreal g = m_backend->gridSize();
    if (g * m_zoom < 6) return;
    p.save();
    p.setRenderHint(QPainter::Antialiasing, m_rotation != 0);
    const QColor own = m_backend->gridColor();
    QPen pen(own.isValid() ? own : m_gridColor, 1); pen.setCosmetic(true);
    p.setPen(pen);
    const QString kind = m_backend->gridKind();
    const QTransform vt = viewTransform();
    // The document rect the view shows, whatever its turn: lines are laid
    // out in document space and mapped, so the grid turns with the artwork.
    const QRectF vis = vt.inverted().map(QPolygonF(QRectF(0, 0, width(), height()))).boundingRect();
    // Grid metadata and script-driven views may be far outside a useful
    // drawing range. Never let a floating-point increment stop advancing.
    if (!std::isfinite(g) || !std::isfinite(vis.x()) || !std::isfinite(vis.y())
        || !std::isfinite(vis.width()) || !std::isfinite(vis.height())
        || std::max({std::abs(vis.left()),std::abs(vis.top()),std::abs(vis.right()),std::abs(vis.bottom())}) > 1e12) { p.restore(); return; }
    auto line = [&](const QPointF &a, const QPointF &b) {
        const auto from = vt.map(a), to = vt.map(b);
        if (m_rotation == 0 && (a.x() == b.x() || a.y() == b.y())) {
            // Snap upright grid lines to whole device pixels. Float rounding
            // at a document boundary otherwise places Qt and Ganesh hairlines
            // on opposite sides of the edge, changing their composited colour.
            const qreal dpr = window() ? window()->effectiveDevicePixelRatio() : 1;
            if (a.x() == b.x()) p.fillRect(QRectF(std::floor(from.x()*dpr)/dpr, std::min(from.y(),to.y()), 1/dpr, std::abs(to.y()-from.y())), pen.brush());
            else p.fillRect(QRectF(std::min(from.x(),to.x()), std::floor(from.y()*dpr)/dpr, std::abs(to.x()-from.x()), 1/dpr), pen.brush());
        } else p.drawLine(from, to);
    };
    if (kind == QLatin1String("iso")) {
        p.setRenderHint(QPainter::Antialiasing, true);
        const qreal t = std::tan(qDegreesToRadians(m_backend->gridAngle())), h = 2 * g * t;
        for (qreal x = std::floor(vis.left() / g) * g; x <= vis.right(); x += g) line(QPointF(x, vis.top()), QPointF(x, vis.bottom()));
        // y = ±t·x + k·h: the intercepts at the visible rect's sides bound k.
        for (int sign : {1, -1}) {
            const qreal c0 = vis.top() - sign * t * vis.left(), c1 = vis.top() - sign * t * vis.right(), c2 = vis.bottom() - sign * t * vis.left(), c3 = vis.bottom() - sign * t * vis.right();
            const qreal lo = std::min({c0, c1, c2, c3}), hi = std::max({c0, c1, c2, c3});
            for (qreal k = std::floor(lo / h); k * h <= hi; ++k) line(QPointF(vis.left(), sign * t * vis.left() + k * h), QPointF(vis.right(), sign * t * vis.right() + k * h));
        }
    } else if (kind == QLatin1String("polar")) {
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setBrush(Qt::NoBrush);
        const QPointF cd = m_backend->gridCenter(), c = docToView(cd);
        const qreal far = std::hypot(std::max(c.x(), width() - c.x()), std::max(c.y(), height() - c.y()));
        if (!std::isfinite(far) || far > 1e12) { p.restore(); return; }
        // Only rings crossing the viewport can contribute pixels. Starting
        // at zero could iterate billions of times for a distant grid origin.
        const QPointF nearest(std::clamp(c.x(),0.0,width()),std::clamp(c.y(),0.0,height()));
        const qreal step = g*m_zoom, first = std::max<qreal>(1,std::floor(QLineF(c,nearest).length()/step));
        for (int i=0;i<4096;++i) { const qreal r=(first+i)*step; if(r>far)break; p.drawEllipse(c,r,r); }
        const int n = std::max(m_backend->gridDivisions(), 2);
        for (int i = 0; i < n; ++i) { const qreal a = 2 * M_PI * i / n; line(cd, cd + QPointF(std::cos(a), std::sin(a)) * (far / m_zoom)); }
    } else {
        for (qreal x = std::floor(vis.left() / g) * g; x <= vis.right(); x += g) line(QPointF(x, vis.top()), QPointF(x, vis.bottom()));
        for (qreal y = std::floor(vis.top() / g) * g; y <= vis.bottom(); y += g) line(QPointF(vis.left(), y), QPointF(vis.right(), y));
    }
    p.restore();
}

void VectorCanvas::drawArtboardChrome(OverlayPainter &p) {
    p.save();
    p.setRenderHint(QPainter::Antialiasing, false);
    QFont f(m_fontFamily); f.setPixelSize(11);
    p.setFont(f);
    int i = 0;
    for (const Artboard &ab : m_backend->document()->artboards) {
        const QPolygonF q = viewQuad(ab.rect);
        p.setPen(QPen(QColor(0, 0, 0, 90), 1));
        p.setBrush(Qt::NoBrush);
        // Qt and Skia put an aliased one-pixel stroke on different pixel columns
        // (Qt's right and bottom edges land a pixel further out), so the frame of
        // an upright view is four whole-pixel fills, which both engines agree
        // on; the corners are left to the horizontal pair so nothing blends twice.
        // A rotated view has no columns to agree on, and keeps the stroked quad.
        const bool upright = q.size() >= 4 && qFuzzyCompare(q[0].y(), q[1].y()) && qFuzzyCompare(q[1].x(), q[2].x());
        if (upright) {
            const QRectF box = q.boundingRect();
            const qreal l = std::floor(box.left()), t = std::floor(box.top()), r = std::floor(box.right()), b = std::floor(box.bottom());
            const QBrush ink(QColor(0, 0, 0, 90));
            p.fillRect(QRectF(l, t, r - l + 1, 1), ink); p.fillRect(QRectF(l, b, r - l + 1, 1), ink);
            if (b - t > 1) { p.fillRect(QRectF(l, t + 1, 1, b - t - 1), ink); p.fillRect(QRectF(r, t + 1, 1, b - t - 1), ink); }
        } else p.drawPolygon(q);
        if (m_backend->showBleed()) {
            // Bleed outside in red, the safe margin inside in cyan, both dashed.
            if (ab.bleed > 0) { const qreal b = ab.bleed; QPen bp(QColor(0xE5, 0x39, 0x35, 200), 1, Qt::DashLine); bp.setCosmetic(true); p.setPen(bp); p.drawPolygon(viewQuad(ab.rect.adjusted(-b, -b, b, b))); }
            if (ab.margin > 0 && ab.margin * 2 < std::min(ab.rect.width(), ab.rect.height())) { const qreal m = ab.margin; QPen mp(QColor(0x22, 0xA8, 0xC9, 200), 1, Qt::DashLine); mp.setCosmetic(true); p.setPen(mp); p.drawPolygon(viewQuad(ab.rect.adjusted(m, m, -m, -m))); }
        }
        if (m_backend->showArtboardLabels()) {
            p.setPen(m_labelColor);
            const QPointF at = q.isEmpty() ? QPointF() : q.first();
            p.drawText(at + QPointF(0, -6), QStringLiteral("%1  %2").arg(++i, 2, 10, QLatin1Char('0')).arg(ab.name));
        } else ++i;
    }
    p.restore();
}

// The eight handles of a board, clockwise from the top-left corner.
static QPointF artboardHandlePoint(const QRectF &r, int h) {
    switch (h) {
    case 0: return r.topLeft(); case 1: return QPointF(r.center().x(), r.top()); case 2: return r.topRight(); case 3: return QPointF(r.right(), r.center().y());
    case 4: return r.bottomRight(); case 5: return QPointF(r.center().x(), r.bottom()); case 6: return r.bottomLeft(); default: return QPointF(r.left(), r.center().y());
    }
}

int VectorCanvas::artboardHandleAt(const QPointF &v, int *index) const {
    if (!m_backend) return -1;
    // The board under the pointer first, then the others, so a handle on a
    // small board sitting on a big one is still reachable.
    const QList<Artboard> &boards = m_backend->document()->artboards;
    QList<int> order; const int under = m_backend->document()->artboardAt(viewToDoc(v));
    if (under >= 0) order << under;
    for (int i = 0; i < boards.size(); ++i) if (i != under) order << i;
    for (int i : order) {
        for (int h = 0; h < 8; ++h) if (QLineF(docToView(artboardHandlePoint(boards[i].rect, h)), v).length() <= kHandle) { *index = i; return h; }
    }
    return -1;
}

QRectF VectorCanvas::resizedRect(const QRectF &before, int handle, const QPointF &to, bool keepAspect) {
    qreal l = before.left(), t = before.top(), r = before.right(), b = before.bottom();
    const bool west = handle == 0 || handle == 6 || handle == 7, east = handle == 2 || handle == 3 || handle == 4;
    const bool north = handle == 0 || handle == 1 || handle == 2, south = handle == 4 || handle == 5 || handle == 6;
    if (west) l = std::min(to.x(), r - 8); if (east) r = std::max(to.x(), l + 8);
    if (north) t = std::min(to.y(), b - 8); if (south) b = std::max(to.y(), t + 8);
    if (keepAspect && (west || east) && (north || south) && before.height() > 0) {
        // A corner with Shift keeps the board's proportions, the larger change leading.
        const qreal aspect = before.width() / before.height();
        qreal w = r - l, h = b - t;
        if (w / aspect >= h) h = w / aspect; else w = h * aspect;
        if (west) l = r - w; else r = l + w;
        if (north) t = b - h; else b = t + h;
    }
    return QRectF(QPointF(l, t), QPointF(r, b));
}

void VectorCanvas::drawArtboardHandles(OverlayPainter &p) {
    if (!m_backend || m_backend->tool() != QLatin1String("artboard")) return;
    const int idx = m_mode == Mode::ArtboardMove || m_mode == Mode::ArtboardResize ? m_abIndex : m_abHover;
    if (idx < 0 || idx >= m_backend->document()->artboards.size()) return;
    const QRectF board = m_backend->document()->artboards[idx].rect;
    const QPolygonF q = viewQuad(board); const QRectF r = q.boundingRect();
    QPen pen(m_accent, 1); pen.setCosmetic(true);
    p.setPen(pen); p.setBrush(Qt::NoBrush);
    p.drawPolygon(q);
    p.setBrush(Qt::white);
    for (int h = 0; h < 8; ++h) { const QPointF c = docToView(artboardHandlePoint(board, h)); p.drawRect(QRectF(c.x() - kHandle / 2, c.y() - kHandle / 2, kHandle, kHandle)); }
    if (m_mode == Mode::ArtboardMove || m_mode == Mode::ArtboardResize) {
        // What it is becoming, in document units.
        const QRectF d = m_backend->document()->artboards[idx].rect;
        const QString label = m_mode == Mode::ArtboardMove ? QStringLiteral("%1, %2").arg(std::round(d.x())).arg(std::round(d.y())) : QStringLiteral("%1 × %2").arg(std::round(d.width())).arg(std::round(d.height()));
        QFont f(m_fontFamily); f.setPixelSize(11); p.setFont(f);
        const QRectF tag(r.left(), r.bottom() + 6, 120, 18);
        p.setPen(Qt::NoPen); p.setBrush(QColor(0x0B, 0x0E, 0x13, 220)); p.drawRoundedRect(tag, 4, 4);
        p.setPen(Qt::white); p.drawText(tag, Qt::AlignCenter, label);
    }
}

void VectorCanvas::clearOutlineDrawing() {
    m_outlineDrawing.reset(); m_outlineIds.clear(); m_outlineWithPoints = false; m_outlineAnchorGen = 0; m_outlinePhases.clear(); m_outlineOffset={}; m_outlineCoverage={};
}

bool VectorCanvas::drawSelectionOutline(OverlayPainter &p, const std::vector<Node *> &nodes, bool includePoints, const AnchorIndex *anchors) {
    if (nodes.size()<32 || !p.canRecordDrawing() || qEnvironmentVariableIsSet("OMAVECTOR_NO_OUTLINE_CACHE")
        || qEnvironmentVariableIsSet("OMAVECTOR_NO_VECTOR_CACHE")
        || (includePoints && m_accent.alpha() != 255)) { clearOutlineDrawing(); return false; }
    const auto ids=m_backend->selectedIds();
    const bool anchorShift = m_mode == Mode::DragAnchor && m_anchorTransformOnly && m_anchorDragIds.size() == ids.size();
    if ((m_mode == Mode::DragAnchor && !anchorShift) || m_mode == Mode::DragHandle || m_mode == Mode::ConvertAnchor) {
        clearOutlineDrawing(); return false;
    }
    const auto view=viewTransform();
    const QRectF viewport(0,0,width(),height());
    const QPointF effectiveDocOffset = anchorShift ? m_outlineOffset + m_anchorDragDelta : m_outlineOffset;
    const QPointF offset=view.map(effectiveDocOffset)-m_outlineView.map(QPointF());
    const bool sameLinear=view.m11()==m_outlineView.m11() && view.m12()==m_outlineView.m12()
        && view.m21()==m_outlineView.m21() && view.m22()==m_outlineView.m22();
    const bool smooth = m_backend->smoothPreview();
    if (m_outlineDrawing && ids==m_outlineIds && sameLinear
        && m_outlineWithPoints == includePoints && (!includePoints || m_outlineAnchorGen == m_anchorGen)
        && m_outlineAccent == m_accent && m_outlineSmooth == smooth
        && m_outlineCoverage.translated(offset).contains(viewport)
        && p.drawDrawing(*m_outlineDrawing,m_outlineCoverage,offset,m_outlinePhases,m_pdfNavigating || anchorShift)) {
        ++m_outlineCacheHits; return true;
    }
    clearOutlineDrawing();
    if (!view.isAffine()) return false;
    constexpr qsizetype budget=48*1024*1024;
    const QRectF coverage=viewport.adjusted(-64,-64,64,64);
    const QRectF cullBox = includePoints ? coverage.adjusted(-64,-64,64,64) : coverage.adjusted(-8,-8,8,8);
    std::vector<const Node *> visible;
    qsizetype estimate=0;
    for (const auto *node:nodes) {
        // Keep text adornments and group geometry on their existing path.
        if (node->type!=NodeType::Path && node->type!=NodeType::Rect
            && node->type!=NodeType::Ellipse && node->type!=NodeType::Line) return false;
        const auto transform=node->worldTransform()*view;
        if (const auto *bounds=m_boundsCache.find(node); bounds
            && !transform.mapRect(*bounds).intersects(cullBox)) continue;
        estimate+=1024+qsizetype(node->path.anchorCount())*128;
        if (estimate>budget) return false;
        visible.push_back(node);
    }
    auto drawing=p.recordDrawing(coverage,[&](OverlayPainter &recording) {
        QScopedValueRollback<std::optional<QRectF>> clip(m_outlineRecordingClip,coverage);
        for (const auto *node:visible) drawNodeOverlay(recording,node,false);
        if (includePoints) {
            PointBatch batch;
            const bool pointsTool = isPointTool(m_backend->tool());
            for (const auto *node:visible) if (node->type == NodeType::Path || pointsTool) drawNodeOverlay(recording,node,true,anchors,OverlayPart::Points,&batch);
            drawPointBatch(recording,batch);
        }
    });
    if (!drawing || drawing->bytes()>budget) return false;
    m_outlineDrawing=std::move(drawing); m_outlineIds=ids; m_outlineWithPoints=includePoints; m_outlineAnchorGen=m_anchorGen;
    m_outlineAccent=m_accent; m_outlineSmooth=smooth; m_outlineView=view; m_outlineOffset=anchorShift ? -m_anchorDragDelta : QPointF(); m_outlineCoverage=coverage;
    return p.drawDrawing(*m_outlineDrawing,m_outlineCoverage,{},m_outlinePhases);
}

void VectorCanvas::drawNodeOverlay(OverlayPainter &p, const Node *n, bool full, const AnchorIndex *anchors, OverlayPart part, PointBatch *batch) {
    const QTransform t = n->worldTransform() * viewTransform();
    if (part == OverlayPart::Points) { drawNodePoints(p, n, t, anchors, batch); return; }
    // Ordinary selection outlines cannot contribute outside the viewport.
    // Keep point handles/text adornments conservative: their controls can
    // extend beyond the painted geometry. Reuse prepared local bounds only.
    if (!full && n->type!=NodeType::Text)
        if (const auto *bounds=m_boundsCache.find(n); bounds &&
            !t.mapRect(*bounds).intersects(m_outlineRecordingClip.value_or(QRectF(0,0,width(),height())).adjusted(-8,-8,8,8))) return;
    QPen outline(m_accent, 1); outline.setCosmetic(true);
    p.setPen(outline); p.setBrush(Qt::NoBrush);
    p.drawPath(t.map(n->localPath()));
    if (n->type == NodeType::Text && n->text.kind == TextData::Area) {
        // The frame, and a red mark when the story does not fit it.
        QPen frame(m_accent, 1, Qt::DashLine); frame.setCosmetic(true);
        p.setPen(frame);
        p.drawPolygon(t.map(QPolygonF(n->text.box)));
        if (n->textLayout().overflow) {
            const QPointF c = t.map(n->text.box.bottomRight());
            p.setPen(QPen(QColor(0xEF, 0x44, 0x44), 1)); p.setBrush(QColor(0xEF, 0x44, 0x44));
            p.drawRect(QRectF(c.x() - 4, c.y() - 4, 8, 8));
            p.setPen(Qt::NoPen); p.setBrush(Qt::white);
            p.drawRect(QRectF(c.x() - 3, c.y() - 0.5, 6, 1));
            p.setBrush(Qt::NoBrush);
        }
    } else if (n->type == NodeType::Text && n->text.kind == TextData::OnPath) {
        QPen guide(m_accent, 1, Qt::DotLine); guide.setCosmetic(true);
        p.setPen(guide);
        p.drawPath(t.map(n->textPathGeometry()));
    }
    if (full && part == OverlayPart::All) drawNodePoints(p, n, t, anchors, nullptr);
}

void VectorCanvas::drawNodePoints(OverlayPainter &p, const Node *n, const QTransform &t, const AnchorIndex *anchors, PointBatch *batch) {
    const bool convertible = n->type == NodeType::Rect || n->type == NodeType::Ellipse || n->type == NodeType::Line;
    if (n->type != NodeType::Path && !(convertible && isPointTool(m_backend->tool()))) return;
    PathData converted;
    const PathData &path = n->type == NodeType::Path ? n->path : (converted = pointToolPath(n));
    // Opaque markers are gathered and painted together as plain fills (see
    // drawPointBatch). A translucent accent keeps a fill and an outline each.
    PointBatch own;
    const bool solid = m_accent.alpha() == 255;
    if (solid && !batch) batch = &own;
    QPen outline(m_accent, 1); outline.setCosmetic(true);
    const QPen anchorPen(m_accent, 1);
    const QBrush selectedBrush(m_accent), unselectedBrush(Qt::white);
    // Look up this node's selected anchors once instead of hashing n->id per anchor.
    const QSet<quint64> *nodeAnchors = nullptr;
    bool allSelected = false;
    if (anchors && !anchors->isEmpty()) {
        const auto it = anchors->constFind(n->id);
        if (it != anchors->cend()) {
            nodeAnchors = &it.value();
            allSelected = nodeAnchors->size() == path.anchorCount();
        }
    }
    // Gathered marks that cannot reach the view (or the recording coverage) are left out.
    const QRectF seen = (m_outlineRecordingClip ? *m_outlineRecordingClip : QRectF(0, 0, width(), height())).adjusted(-8, -8, 8, 8);
    for (int s = 0; s < path.subs.size(); ++s) {
        const quint64 subHi = quint64(quint32(s)) << 32;
        const auto &subAnchors = path.subs[s].anchors;
        for (int i = 0; i < subAnchors.size(); ++i) {
            const Anchor &a = subAnchors[i];
            const bool sel = allSelected || (nodeAnchors && nodeAnchors->contains(subHi | quint32(i)));
            const QPointF c = t.map(a.p);
            if (sel && (a.hasIn() || a.hasOut())) {
                if (!solid) p.setPen(outline);
                for (const QPointF &h : {a.in, a.out}) {
                    if (h == a.p) continue;
                    const QPointF hv = t.map(h);
                    if (solid) {
                        if (QRectF(c, hv).normalized().adjusted(-1, -1, 1, 1).intersects(seen)) batch->lines.push_back(QLineF(c, hv));
                        if (seen.contains(hv)) batch->handles.push_back(hv);
                        continue;
                    }
                    p.drawLine(c, hv);
                    p.setBrush(unselectedBrush); p.drawEllipse(hv, 3, 3); p.setBrush(Qt::NoBrush);
                }
            }
            if (solid) {
                if (seen.contains(c)) (a.type == Anchor::Corner ? batch->squares : batch->rounds).push_back({c, sel});
                continue;
            }
            p.setPen(anchorPen);
            p.setBrush(sel ? selectedBrush : unselectedBrush);
            if (a.type == Anchor::Corner) p.drawRect(QRectF(c.x() - 3, c.y() - 3, 6, 6));
            else p.drawEllipse(c, 3.5, 3.5);
        }
    }
    if (batch == &own) drawPointBatch(p, own);
}

void VectorCanvas::drawPointBatch(OverlayPainter &p, const PointBatch &batch) {
    // Each kind of mark in one uninterrupted run: draws of one kind that
    // follow one another reach the graphics card as a single batch however
    // densely they overlap, where a fill and an outline per mark, between
    // the handle lines, cost one small draw each. An
    // opaque outlined mark is the whole shape in the
    // outline colour, then its white inside.
    const QBrush accent(m_accent), white(Qt::white);
    if (!batch.lines.empty()) {
        QPen outline(m_accent, 1); outline.setCosmetic(true);
        p.setPen(outline); p.setBrush(Qt::NoBrush);
        p.strokeLines(batch.lines);
    }
    // Handle dots carry a hairline outline: half a device pixel either side.
    const qreal hair = 0.5 / std::max<qreal>(p.devicePixelRatio(), 1);
    std::vector<OverlayPainter::Mark> marks;
    marks.reserve(2 * (batch.handles.size() + batch.squares.size() + batch.rounds.size()));
    const auto mark = [&](const QPointF &at, qreal radius, bool round, bool inside) {
        marks.push_back({QRectF(at.x() - radius, at.y() - radius, 2 * radius, 2 * radius), round, inside});
    };
    for (const QPointF &at : batch.handles) { mark(at, 3 + hair, true, false); mark(at, 3 - hair, true, true); }
    for (const auto &[at, selected] : batch.squares) { mark(at, 3.5, false, false); if (!selected) mark(at, 2.5, false, true); }
    for (const auto &[at, selected] : batch.rounds) { mark(at, 4, true, false); if (!selected) mark(at, 3, true, true); }
    p.fillMarks(marks, accent, white);
    p.setBrush(Qt::NoBrush);
}

void VectorCanvas::drawPen(OverlayPainter &p) {
    if (!m_penActive) return;
    const QTransform t = viewTransform();
    QPen pen(m_accent, 1); pen.setCosmetic(true);
    p.setPen(pen); p.setBrush(Qt::NoBrush);
    p.drawPath(t.map(m_pen.toPainterPath()));
    if (m_penHasHover && !m_pen.subs.isEmpty() && !m_pen.subs.last().anchors.isEmpty()) {
        const Anchor &last = m_pen.subs.last().anchors.last();
        QPainterPath seg; seg.moveTo(last.p);
        if (last.hasOut()) seg.cubicTo(last.out, m_penHover, m_penHover); else seg.lineTo(m_penHover);
        QPen dash(m_accent, 1, Qt::DashLine); dash.setCosmetic(true);
        p.setPen(dash); p.drawPath(t.map(seg)); p.setPen(pen);
    }
    for (const SubPath &s : m_pen.subs) for (int i = 0; i < s.anchors.size(); ++i) {
        const Anchor &a = s.anchors[i];
        const QPointF c = t.map(a.p);
        if (a.hasIn() || a.hasOut()) { p.drawLine(t.map(a.in), t.map(a.out)); p.setBrush(Qt::white); p.drawEllipse(t.map(a.in), 3, 3); p.drawEllipse(t.map(a.out), 3, 3); }
        p.setBrush(i == s.anchors.size() - 1 ? m_accent : QColor(Qt::white));
        p.drawRect(QRectF(c.x() - 3, c.y() - 3, 6, 6));
    }
}

void VectorCanvas::drawOverlays(OverlayPainter &p) {
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    const QString tool = m_backend->tool();
    const auto sel = m_backend->selectedNodes();
    if (!m_editingText.isEmpty()) { drawPen(p); p.restore(); return; }   // the inline editor owns the text's chrome
    if (!m_backend->tracePreview().isEmpty() && m_backend->tracePreviewVisible()) {
        // The trace as it would land, painted over the image in its colours.
        const QTransform vt = viewTransform();
        p.setPen(Qt::NoPen);
        for (const Backend::TracePreviewShape &s : m_backend->tracePreview()) { QPainterPath v = vt.map(s.path); v.setFillRule(Qt::OddEvenFill); p.setBrush(s.color); p.drawPath(v); }
    }
    if (!m_backend->pathfinderPreview().isEmpty()) {
        // A hovered Pathfinder button: the pieces it would make, as accent
        // outlines with a wash, and a hairline between pieces.
        const QTransform vt = viewTransform();
        QPen under(QColor(255, 255, 255, 230), 3.5); under.setCosmetic(true);
        QPen pen(m_accent, 1.5); pen.setCosmetic(true);
        QColor wash = m_accent; wash.setAlpha(40);
        for (const QPainterPath &pp : m_backend->pathfinderPreview()) {
            const QPainterPath v = vt.map(pp);
            p.setPen(Qt::NoPen); p.setBrush(wash); p.drawPath(v);
            p.setPen(under); p.setBrush(Qt::NoBrush); p.drawPath(v);
            p.setPen(pen); p.drawPath(v);
        }
    }
    if (!m_backend->keyObjectId().isEmpty()) {
        if (const Node *kn = m_backend->document()->find(m_backend->keyObjectId())) {
            const QRectF kb = kn->worldBounds();
            if (kb.isValid()) {
                const QRectF vr = viewTransform().mapRect(kb).adjusted(-3, -3, 3, 3);
                QPen kpen(m_accent, 3.0); kpen.setCosmetic(true);
                p.setPen(kpen); p.setBrush(Qt::NoBrush);
                p.drawRect(vr);
            }
        }
    }
    if (m_backend->globalEditActive()) {
        const QTransform vt = viewTransform();
        QPen gpen(QColor(0xF5, 0x9E, 0x0B, 220), 1.8, Qt::DashLine); gpen.setCosmetic(true);
        p.setPen(gpen); p.setBrush(Qt::NoBrush);
        for (const QString &mid : m_backend->globalEditMatchIds()) {
            if (const Node *mn = m_backend->document()->find(mid)) {
                const QRectF mb = mn->worldBounds();
                if (mb.isValid()) p.drawRect(vt.mapRect(mb).adjusted(-2, -2, 2, 2));
            }
        }
    }
    for (const Node *sn : sel) {
        if (sn && sn->isIntertwine()) {
            const QTransform wt = sn->worldTransform() * viewTransform();
            QPen zpen(QColor(0xEC, 0x48, 0x99, 220), 1.5, Qt::DashLine); zpen.setCosmetic(true);
            p.setPen(zpen); p.setBrush(QColor(0xEC, 0x48, 0x99, 28));
            for (const IntertwineZone &z : sn->intertwine.zones)
                p.drawPolygon(wt.map(QPolygonF(z.region)));
        }
    }
    if (!m_backend->editingPattern().isEmpty()) {
        // The tile being edited: what repeats is what lies inside this outline.
        const QPolygonF tile = m_backend->editingPatternTile();
        if (!tile.isEmpty()) {
            QPolygonF v; for (const QPointF &pt : tile) v << docToView(pt);
            // Draw dimmed surrounding tile outlines matching the active Brick/Hex/Grid arrangement.
            if (v.size() >= 4) {
                const QPointF ux = v[1] - v[0];
                const QPointF uy = v[3] - v[0];
                const QString tt = m_backend->editingPatternTileType();
                const qreal off = m_backend->editingPatternBrickOffset();
                QList<QPointF> neighborShifts;
                if (tt == QLatin1String("brick-row")) {
                    neighborShifts << ux << -ux << (uy + ux * off) << (uy + ux * (off - 1.0)) << (-uy + ux * off) << (-uy + ux * (off - 1.0));
                } else if (tt == QLatin1String("brick-col")) {
                    neighborShifts << uy << -uy << (ux + uy * off) << (ux + uy * (off - 1.0)) << (-ux + uy * off) << (-ux + uy * (off - 1.0));
                } else if (tt == QLatin1String("hex-row")) {
                    neighborShifts << ux << -ux << (uy * 0.75 + ux * 0.5) << (uy * 0.75 - ux * 0.5) << (-uy * 0.75 + ux * 0.5) << (-uy * 0.75 - ux * 0.5);
                } else if (tt == QLatin1String("hex-col")) {
                    neighborShifts << uy << -uy << (ux * 0.75 + uy * 0.5) << (ux * 0.75 - uy * 0.5) << (-ux * 0.75 + uy * 0.5) << (-ux * 0.75 - uy * 0.5);
                } else {
                    neighborShifts << ux << -ux << uy << -uy;
                }
                QColor dim = m_accent; dim.setAlpha(75);
                QPen dimPen(dim, 1.0, Qt::DotLine); dimPen.setCosmetic(true);
                p.setPen(dimPen); p.setBrush(Qt::NoBrush);
                for (const QPointF &sh : neighborShifts) p.drawPolygon(v.translated(sh));
            }
            QPen pen(m_accent, 1.5, Qt::DashLine); pen.setCosmetic(true);
            p.setPen(pen); p.setBrush(Qt::NoBrush);
            p.drawPolygon(v);
            QFont f(m_fontFamily); f.setPixelSize(11); p.setFont(f);
            const QString t = QStringLiteral("tile");
            const QRectF tag(v.first().x(), v.first().y() - 20, QFontMetricsF(f).horizontalAdvance(t) + 12, 18);
            p.setPen(Qt::NoPen); p.setBrush(QColor(0x0B, 0x0E, 0x13, 220)); p.drawRoundedRect(tag, 4, 4);
            p.setPen(Qt::white); p.drawText(tag, Qt::AlignCenter, t);
        }
    }
    if (!m_backend->selectedPart().isEmpty()) {
        // The chosen part of an instance: its outline, dashed, over the instance box.
        const QPainterPath po = viewTransform().map(m_backend->partOutline());
        if (!po.isEmpty()) {
            QPen under(QColor(0, 0, 0, 110), 3); under.setCosmetic(true);
            QPen pen(m_accent, 1.5, Qt::DashLine); pen.setCosmetic(true);
            p.setBrush(Qt::NoBrush);
            p.setPen(under); p.drawPath(po);
            p.setPen(pen); p.drawPath(po);
        }
    }
    if (tool == QLatin1String("node") || isPointTool(tool)) {
        // Every edited path shows its anchors; paths reached inside a
        // selected group are drawn too.
        // Membership is cached across frames while m_anchors is unchanged; the
        // ordered anchor list remains the source of interaction and editing order.
        const AnchorIndex &anchors = anchorIndex();
        // Outlines first, then every point on top of them: a point is never
        // hidden under a neighbouring outline, and the points of a dense
        // selection reach the painter as one uninterrupted run.
        const bool points = isPointTool(tool);
        std::vector<const Node *> inside;
        bool needScanInside = false;
        for (const Node *n : sel) {
            if (n->type == NodeType::Group || n->type == NodeType::Layer) { needScanInside = true; break; }
        }
        if (!needScanInside && !m_anchorNode.isEmpty()) {
            bool foundAnchor = false;
            for (const Node *n : sel) if (n->id == m_anchorNode) { foundAnchor = true; break; }
            if (!foundAnchor) needScanInside = true;
        }
        if (needScanInside) {
            const QStringList selIds = m_backend->selectedIds();
            const QSet<QString> selected(selIds.cbegin(), selIds.cend());
            for (const Node *n : nodePaths()) if (!selected.contains(n->id)) inside.push_back(n);
        }
        const bool cachedAll = inside.empty() && m_accent.alpha() == 255
            && drawSelectionOutline(p, sel, true, &anchors);
        if (!cachedAll) {
            const bool cachedOutlines = inside.empty() && drawSelectionOutline(p, sel);
            if (!cachedOutlines) {
                // Plain outlines are stroked a few hundred paths at a time; text
                // keeps its own frame and guide drawing.
                QPen outline(m_accent, 1); outline.setCosmetic(true);
                const QTransform view = viewTransform();
                const QRectF seen = QRectF(0, 0, width(), height()).adjusted(-8, -8, 8, 8);
                QPainterPath held; int count = 0;
                const auto flush = [&] {
                    if (!count) return;
                    p.setPen(outline); p.setBrush(Qt::NoBrush); p.drawPath(held);
                    held = QPainterPath(); count = 0;
                };
                const auto add = [&](const Node *n, bool cull) {
                    if (n->type == NodeType::Text) { flush(); drawNodeOverlay(p, n, !cull, nullptr, OverlayPart::Outline); return; }
                    const QTransform t = n->worldTransform() * view;
                    if (cull) if (const auto *bounds = m_boundsCache.find(n); bounds && !t.mapRect(*bounds).intersects(seen)) return;
                    held.addPath(t.map(n->localPath()));
                    if (++count == 256) flush();
                };
                for (const Node *n : sel) add(n, true);
                for (const Node *n : inside) add(n, false);
                flush();
            }
            PointBatch batch; PointBatch *gather = m_accent.alpha() == 255 ? &batch : nullptr;
            for (const Node *n : sel) if (n->type == NodeType::Path || points) drawNodeOverlay(p, n, true, &anchors, OverlayPart::Points, gather);
            for (const Node *n : inside) drawNodeOverlay(p, n, true, &anchors, OverlayPart::Points, gather);
            if (gather) drawPointBatch(p, batch);
        }
    } else if (!sel.empty() && !m_backend->editing()) {
        if (!drawSelectionOutline(p,sel)) for (const Node *n : sel) drawNodeOverlay(p, n, false);
    }
    const bool freeTransform = tool == QLatin1String("freetransform");
    if (!sel.empty() && m_mode == Mode::Distort && m_distortTo.size() == 4) {
        // The quad the box is becoming, with its corners.
        QPolygonF q; for (const QPointF &pt : m_distortTo) q << docToView(pt);
        QPen pen(m_accent, 1); pen.setCosmetic(true);
        p.setPen(pen); p.setBrush(Qt::NoBrush);
        p.drawPolygon(q);
        p.setBrush(Qt::white);
        for (const QPointF &c : q) p.drawRect(QRectF(c.x() - kHandle / 2, c.y() - kHandle / 2, kHandle, kHandle));
    } else if (!sel.empty() && (tool == QLatin1String("select") || freeTransform || m_backend->editing())) {
        const QRectF b = m_backend->selectionBounds();
        if (!b.isNull()) {
            p.setRenderHint(QPainter::Antialiasing, m_rotation != 0);
            QPen pen(m_accent, 1); pen.setCosmetic(true);
            p.setPen(pen); p.setBrush(Qt::NoBrush);
            if (m_rotation == 0) p.drawRect(viewTransform().mapRect(b)); else p.drawPolygon(viewQuad(b));
            if (tool == QLatin1String("select") || freeTransform) {
                p.setBrush(Qt::white);
                for (int i = 0; i < 8; ++i) p.drawRect(handleRect(i, b));
            }
            p.setRenderHint(QPainter::Antialiasing, true);
        }
    }
    if (m_mode == Mode::FreeShear && !m_pivotLabel.isEmpty()) {
        const QPointF v = m_lastView;
        QFont f(m_fontFamily); f.setPixelSize(11); p.setFont(f);
        const QRectF tag(v.x() + 12, v.y() + 12, QFontMetricsF(f).horizontalAdvance(m_pivotLabel) + 12, 18);
        p.setPen(Qt::NoPen); p.setBrush(QColor(0x0B, 0x0E, 0x13, 220)); p.drawRoundedRect(tag, 4, 4);
        p.setPen(Qt::white); p.drawText(tag, Qt::AlignCenter, m_pivotLabel);
    }
    if ((m_mode == Mode::Marquee || m_mode == Mode::Zoom) && m_dragStarted) {
        p.setPen(QPen(m_accent, 1)); p.setBrush(QColor(m_accent.red(), m_accent.green(), m_accent.blue(), 26));
        p.drawPolygon(viewQuad(m_marquee));
    }
    if ((m_mode == Mode::Draw || m_mode == Mode::ArtboardDraw) && !m_drawRect.isNull()) {
        QPen pen(m_accent, 1); pen.setCosmetic(true);
        p.setPen(pen); p.setBrush(QColor(m_accent.red(), m_accent.green(), m_accent.blue(), 26));
        const QTransform t = m_perspectiveDraw ? m_drawPlane.transform()*viewTransform() : viewTransform();
        if (tool == QLatin1String("line")) p.drawLine(t.map(QGuiApplication::keyboardModifiers() & Qt::AltModifier ? m_drawP1 * 2 - m_drawP2 : m_drawP1), t.map(m_drawP2));
        else if (tool == QLatin1String("roundedrect")) { QPainterPath e; const qreal radius = std::min(m_backend->roundedRectRadius(), std::min(m_drawRect.width(), m_drawRect.height())/2); e.addRoundedRect(m_drawRect, radius, radius); p.drawPath(t.map(e)); }
        else if (isGridOrArc(tool)) { p.setBrush(Qt::NoBrush); p.drawPath(t.map(shapePreview(QGuiApplication::keyboardModifiers()).toPainterPath())); }
        else if (tool == QLatin1String("ellipse")) { QPainterPath e; e.addEllipse(m_drawRect); p.drawPath(t.map(e)); }
        else if (tool == QLatin1String("polygon") || tool == QLatin1String("star") || tool == QLatin1String("spiral") || tool == QLatin1String("arrow") || tool == QLatin1String("callout")) p.drawPath(t.map(shapePreview(QGuiApplication::keyboardModifiers()).toPainterPath()));
        else p.drawPolygon(t.map(QPolygonF(m_drawRect)));
        QFont f(m_fontFamily); f.setPixelSize(10); p.setFont(f);
        p.setPen(m_labelColor);
        p.drawText(t.map(m_drawRect.bottomRight()) + QPointF(8, 14), QStringLiteral("%1 × %2").arg(formatNumber(m_drawRect.width(), 1), formatNumber(m_drawRect.height(), 1)));
    }
    if (isPivotTool(tool) && m_backend->selectedCount() > 0) {
        // The reference point, and the live readout while dragging.
        const bool live = inPivotMode();
        const QPointF c = docToView(live ? m_pivotAtPress : m_backend->transformPivot());
        QPen pen(m_accent, 1.5); pen.setCosmetic(true); p.setPen(pen); p.setBrush(Qt::NoBrush);
        p.drawEllipse(c, 5, 5);
        p.drawLine(c + QPointF(-9, 0), c + QPointF(9, 0)); p.drawLine(c + QPointF(0, -9), c + QPointF(0, 9));
        if (live && !m_pivotLabel.isEmpty()) {
            const QPointF v = m_lastView;
            pen.setStyle(Qt::DotLine); p.setPen(pen);
            if (m_mode == Mode::PivotReflect) {
                // The mirror axis, drawn right across the view.
                const QPointF d(std::cos(qDegreesToRadians(m_reflectAngle)), std::sin(qDegreesToRadians(m_reflectAngle)));
                const qreal L = width() + height();
                p.drawLine(c - d * L, c + d * L);
            } else p.drawLine(c, v);
            QFont f(m_fontFamily); f.setPixelSize(11); p.setFont(f);
            const QRectF tag(v.x() + 12, v.y() + 12, QFontMetricsF(f).horizontalAdvance(m_pivotLabel) + 12, 18);
            p.setPen(Qt::NoPen); p.setBrush(QColor(0x0B, 0x0E, 0x13, 220)); p.drawRoundedRect(tag, 4, 4);
            p.setPen(Qt::white); p.drawText(tag, Qt::AlignCenter, m_pivotLabel);
        }
    }
    if (m_measureShown && tool == QLatin1String("measure")) {
        const QPointF a = docToView(m_measureA), b = docToView(m_measureB);
        QPen pen(m_accent, 1.5); pen.setCosmetic(true); p.setPen(pen); p.setBrush(Qt::NoBrush);
        p.drawLine(a, b);
        p.drawEllipse(a, 3, 3); p.drawEllipse(b, 3, 3);
        pen.setStyle(Qt::DotLine); p.setPen(pen);
        p.drawLine(a, QPointF(b.x(), a.y())); p.drawLine(QPointF(b.x(), a.y()), b);
        QFont f(m_fontFamily); f.setPixelSize(11); p.setFont(f);
        const QString label = m_backend->measureInfo();
        const QRectF tag((a.x() + b.x()) / 2 + 8, (a.y() + b.y()) / 2 - 20, QFontMetricsF(f).horizontalAdvance(label) + 12, 18);
        p.setPen(Qt::NoPen); p.setBrush(QColor(0x0B, 0x0E, 0x13, 220)); p.drawRoundedRect(tag, 4, 4);
        p.setPen(Qt::white); p.drawText(tag, Qt::AlignCenter, label);
    }
    if (m_backend->tool() == QLatin1String("reshape")) {
        // The reach of the pull around the grab point (the pointer until then).
        QPen pen(m_accent, 1, Qt::DashLine); pen.setCosmetic(true);
        p.setPen(pen); p.setBrush(Qt::NoBrush);
        const qreal r = m_backend->reshapeRadius() * m_zoom;
        p.drawEllipse(m_mode == Mode::Reshape ? docToView(m_reshapeGrab) : m_lastView, r, r);
    }
    if (m_backend->tool() == QLatin1String("smooth")) {
        // The reach of the tool around the pointer, and the drag so far.
        QPen pen(m_accent, 1); pen.setCosmetic(true);
        p.setPen(pen); p.setBrush(Qt::NoBrush);
        if (m_mode == Mode::Smooth && m_pencil.size() > 1) {
            QPainterPath pp; pp.moveTo(m_pencil.first()); for (int i = 1; i < m_pencil.size(); ++i) pp.lineTo(m_pencil[i]);
            p.drawPath(viewTransform().map(pp));
        }
        p.drawEllipse(m_lastView, kSmoothRadius, kSmoothRadius);
    }
    if (m_backend->tool() == QLatin1String("calligraphy")) {
        // The nib as it is held, at the pointer, and the ink so far.
        QColor ink = m_backend->blobColor();
        QPen pen(ink, 2); pen.setCosmetic(true); pen.setCapStyle(Qt::RoundCap);
        p.setPen(pen); p.setBrush(Qt::NoBrush);
        const qreal rad = nibAngleNow() * M_PI / 180, h = m_backend->calligraphyWidth() / 2 * m_zoom;
        const QPointF nib(std::cos(rad) * h, std::sin(rad) * h);
        p.drawLine(m_lastView - nib, m_lastView + nib);
        if (m_mode == Mode::Calligraphy && m_pencil.size() > 1) {
            ink.setAlpha(150);
            p.setPen(Qt::NoPen); p.setBrush(ink);
            p.drawPath(viewTransform().map(m_backend->calligraphyOutline(m_pencil, m_zoom, strokePressures(), strokeAngles()).toPainterPath()));
        }
    }
    if (m_backend->tool() == QLatin1String("blob")) {
        // The ink as it will land: the nib under the pointer and the swept
        // path so far, in the blob colour.
        const qreal r = m_backend->blobWidth() / 2 * m_zoom;
        QColor ink = m_backend->blobColor();
        QPen pen(ink, 1); pen.setCosmetic(true);
        ink.setAlpha(150);
        p.setPen(pen); p.setBrush(ink);
        if (m_mode == Mode::Blob && m_pencil.size() > 1) p.drawPath(viewTransform().map(Backend::nibShape(m_pencil, m_backend->blobWidth(), strokePressures())));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(m_lastView, r, r);
    }
    if (m_backend->tool() == QLatin1String("eraser")) {
        // The nib under the pointer, and the swept path while erasing.
        const qreal r = m_backend->eraserWidth() / 2;
        QPen pen(m_accent, 1); pen.setCosmetic(true);
        p.setPen(pen); p.setBrush(QColor(m_accent.red(), m_accent.green(), m_accent.blue(), 26));
        if (m_mode == Mode::Erase && m_pencil.size() > 1) p.drawPath(viewTransform().map(Backend::nibShape(m_pencil, m_backend->eraserWidth() / m_zoom, strokePressures())));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(m_lastView, r, r);
    }
    if ((m_mode == Mode::Pencil || m_mode == Mode::Knife || m_mode == Mode::Lasso) && m_pencil.size() > 1) {
        QPen pen(m_accent, 1); pen.setCosmetic(true);
        if (m_mode == Mode::Knife || m_mode == Mode::Lasso) pen.setStyle(Qt::DashLine);
        p.setPen(pen); p.setBrush(Qt::NoBrush);
        QPainterPath pp; pp.moveTo(m_pencil.first()); for (int i = 1; i < m_pencil.size(); ++i) pp.lineTo(m_pencil[i]);
        p.drawPath(viewTransform().map(pp));
    }
    if (m_mode == Mode::Brush && m_pencil.size() > 1 && !m_backend->currentBrush().isEmpty()) {
        // With a brush chosen the centreline is what lands; show it as a thin line.
        QPen pen(m_accent, 1.5); pen.setCosmetic(true); p.setPen(pen); p.setBrush(Qt::NoBrush);
        QPainterPath line; line.moveTo(m_pencil.first()); for (int i = 1; i < m_pencil.size(); ++i) line.lineTo(m_pencil[i]);
        p.drawPath(viewTransform().map(line));
    } else if (m_mode == Mode::Brush && m_pencil.size() > 1) {
        // The outline as it will land, in the ink colour at half strength.
        const PathData pd = brushOutline(m_pencil);
        QColor ink = m_backend->defaultStyle().stroke.paint.kind != Paint::None ? m_backend->defaultStyle().stroke.paint.representative() : m_backend->defaultStyle().fill.representative();
        ink.setAlphaF(0.55);
        p.setPen(Qt::NoPen); p.setBrush(ink);
        p.drawPath(viewTransform().map(pd.toPainterPath()));
    }
    drawExtraToolOverlays(p);
    if (m_curveActive && !m_curve.isEmpty()) {
        QPen pen(m_accent, 1.5); pen.setCosmetic(true); p.setPen(pen); p.setBrush(Qt::NoBrush);
        p.drawPath(viewTransform().map(curvaturePath(true, false).toPainterPath()));
        for (const QPointF &c : m_curve) { const QPointF v = docToView(c); p.setBrush(Qt::white); p.drawEllipse(v, kAnchor / 2.0, kAnchor / 2.0); }
    }
    drawPen(p);
    if (m_backend->showSlices()) drawSlices(p);
    if (m_backend->showSelfIntersections()) drawSelfIntersections(p);
    if (tool == QLatin1String("width")) drawWidthHandles(p);
    if (tool == QLatin1String("gradient")) { drawGradientAnnotator(p); drawPatternAnnotator(p); drawFreeformAnnotator(p); }
    if (tool == QLatin1String("puppet")) drawPuppetAnnotator(p);
    if (tool == QLatin1String("mesh")) drawMeshAnnotator(p);
    if (tool == QLatin1String("touchtype")) drawTouchType(p);
    if (tool == QLatin1String("envelope")) { MeshGradient m; QTransform toDoc; if (envelopeOf(nullptr, nullptr, &m, &toDoc)) drawMeshGeometry(p, m, toDoc, m_envCorner, false); }
    if (tool == QLatin1String("shapebuilder") || tool == QLatin1String("livepaint")) drawShapeBuilder(p);
    drawSnapLines(p);
    p.restore();
}

// ── gradient preview ────────────────────────────────────────────────────

GradientPreview::GradientPreview(QQuickItem *parent) : PanelPaintedItem(parent) {
    setAntialiasing(true);
    connect(this, &GradientPreview::stopsChanged, this, [this] { update(); });
}

void GradientPreview::setStops(const QVariantList &s) { if (s == m_stops) return; m_stops = s; emit stopsChanged(); }

void GradientPreview::paint(QPainter *p) {
    const Measure measure(this);
    const QRectF r = boundingRect();
    QPainterPath clip; clip.addRoundedRect(r, m_radius, m_radius);
    p->setClipPath(clip);
    if (m_checker) {
        const int cell = 5;
        for (int y = 0; y < height(); y += cell) for (int x = 0; x < width(); x += cell)
            p->fillRect(QRect(x, y, cell, cell), ((x / cell + y / cell) % 2) ? QColor(0xC9, 0xCE, 0xD8) : QColor(0x8A, 0x8F, 0x98));
    }
    QLinearGradient g(r.left(), 0, r.right(), 0);
    for (const QVariant &v : m_stops) {
        const QVariantMap m = v.toMap();
        g.setColorAt(std::clamp<qreal>(m.value(QStringLiteral("offset")).toDouble(), 0, 1), OmaColor::linearColor(m.value(QStringLiteral("color")).value<QColor>(), m_workingSpace));
    }
    const qreal dpr = p->device()->devicePixelRatioF();
    QImage img(QSize(std::max(1, int(std::ceil(width() * dpr))), std::max(1, int(std::ceil(height() * dpr)))), OmaColor::PaintFormat); img.setDevicePixelRatio(dpr); img.fill(Qt::transparent);
    { QPainter sample(&img); sample.fillRect(r, g); }
    try { p->drawImage(r, OmaColor::display(img, OmaColor::linearSpace(m_workingSpace))); } catch (const std::exception &) {}
}

// ── pattern swatch ──────────────────────────────────────────────────────

PatternPreview::PatternPreview(QQuickItem *parent) : PanelPaintedItem(parent) {
    setAntialiasing(true);
    connect(this, &PatternPreview::changed, this, [this] { update(); });
}

void PatternPreview::setBackend(Backend *b) {
    if (b == m_backend) return;
    if (m_backend) disconnect(m_backend, nullptr, this, nullptr);
    m_backend = b;
    // A preset pattern does not depend on the document: artwork edits must
    // not repaint every preset swatch.
    const auto refresh = [this] { if (m_preset.isEmpty()) update(); };
    if (b) { connect(b, &Backend::structureChanged, this, refresh); connect(b, &Backend::sceneChanged, this, refresh); }
    emit changed();
}
void PatternPreview::setPatternId(const QString &id) { if (id == m_id) return; m_id = id; emit changed(); }
void PatternPreview::setPreset(const QString &p) { if (p == m_preset) return; m_preset = p; emit changed(); }

void PatternPreview::paint(QPainter *p) {
    const Measure measure(this);
    const QRectF r = boundingRect();
    QPainterPath clip; clip.addRoundedRect(r, m_radius, m_radius);
    p->setClipPath(clip);
    p->fillRect(r, Qt::white);
    PatternDef def;
    if (!m_preset.isEmpty()) def = Backend::presetPattern(m_preset);
    else if (m_backend && m_backend->document()->patterns.contains(m_id)) def = m_backend->document()->patterns.value(m_id);
    else { p->fillRect(r, QColor(0x80, 0x80, 0x80, 128)); return; }
    if (!def.content) return;
    // Draw the swatch as a rect filled with the pattern, through the same
    // path the canvas uses, so what you see is what you get.
    Node probe(NodeType::Rect);
    probe.rect = r;
    probe.style.fill.kind = Paint::Pattern;
    probe.style.fill.ref = QStringLiteral("__swatch");
    probe.style.stroke.paint = Paint::none();
    QMap<QString, PatternDef> table;
    table.insert(QStringLiteral("__swatch"), def);
    RenderOptions opt;
    opt.patterns = &table;
    p->setRenderHint(QPainter::Antialiasing, true);
    opt.doc = m_backend ? m_backend->document() : nullptr;
    if (opt.doc) { opt.clips = &opt.doc->clips; opt.baseDir = opt.doc->resourceBaseDir(); }
    const qreal dpr = p->device()->devicePixelRatioF();
    QImage img(QSize(std::max(1, int(std::ceil(width() * dpr))), std::max(1, int(std::ceil(height() * dpr)))), OmaColor::PaintFormat); img.setDevicePixelRatio(dpr); img.fill(Qt::transparent);
    try {
        { QPainter sample(&img); sample.setRenderHint(QPainter::Antialiasing); SceneRenderer::renderNode(sample, &probe, opt); }
        p->drawImage(r, OmaColor::display(img, OmaColor::linearSpace(opt.doc ? opt.doc->colorProfile : QStringLiteral("sRGB"))));
    } catch (const std::exception &) { p->fillRect(r, QColor(200, 70, 70)); }
}

// ── symbol swatch ───────────────────────────────────────────────────────

SymbolPreview::SymbolPreview(QQuickItem *parent) : PanelPaintedItem(parent) {
    setAntialiasing(true);
    connect(this, &SymbolPreview::changed, this, [this] { update(); });
}

void SymbolPreview::setBackend(Backend *b) {
    if (b == m_backend) return;
    if (m_backend) disconnect(m_backend, nullptr, this, nullptr);
    m_backend = b;
    if (m_backend) connect(m_backend, &Backend::structureChanged, this, [this] { update(); });
    if (m_backend) connect(m_backend, &Backend::sceneChanged, this, [this] { update(); });
    emit changed();
}
void SymbolPreview::setSymbolId(const QString &id) { if (id == m_id) return; m_id = id; emit changed(); }

void SymbolPreview::paint(QPainter *p) {
    const Measure measure(this);
    const QRectF r = boundingRect();
    QPainterPath clip; clip.addRoundedRect(r, m_radius, m_radius);
    p->setClipPath(clip);
    p->fillRect(r, m_background);
    const SymbolDef *d = m_backend ? m_backend->document()->symbolFor(m_id) : nullptr;
    if (!d) { p->fillRect(r, QColor(0x80, 0x80, 0x80, 128)); return; }
    const QRectF b = d->bounds();
    if (b.isEmpty()) return;
    const QRectF inner = r.adjusted(m_padding, m_padding, -m_padding, -m_padding);
    const qreal s = std::min(inner.width() / b.width(), inner.height() / b.height());
    const qreal dpr = p->device()->devicePixelRatioF();
    QImage img(QSize(std::max(1, int(std::ceil(width() * dpr))), std::max(1, int(std::ceil(height() * dpr)))), OmaColor::PaintFormat); img.setDevicePixelRatio(dpr); img.fill(Qt::transparent);
    RenderOptions opt; opt.doc = m_backend->document(); opt.clips = &opt.doc->clips; opt.patterns = &opt.doc->patterns;
    opt.baseDir = opt.doc->resourceBaseDir();
    try {
        { QPainter sample(&img); sample.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
          sample.translate(inner.center() - b.center() * s); sample.scale(s, s); sample.setTransform(d->content->transform, true);
          for (const auto &c : d->content->children) SceneRenderer::renderNode(sample, c.get(), opt); }
        p->drawImage(r, OmaColor::display(img, OmaColor::linearSpace(opt.doc->colorProfile)));
    } catch (const std::exception &) { p->fillRect(r, QColor(200, 70, 70)); }
}

// ── text outline pane ───────────────────────────────────────────────────

TextOutlinePreview::TextOutlinePreview(QQuickItem *parent) : PanelPaintedItem(parent) {
    setAntialiasing(true);
    connect(this, &TextOutlinePreview::changed, this, [this] { update(); });
}

void TextOutlinePreview::setBackend(Backend *b) {
    if (b == m_backend) return;
    if (m_backend) disconnect(m_backend, nullptr, this, nullptr);
    m_backend = b;
    if (m_backend) {
        connect(m_backend, &Backend::selectionChanged, this, [this] { update(); });
        connect(m_backend, &Backend::sceneChanged, this, [this] { update(); });
    }
    emit changed();
}

void TextOutlinePreview::paint(QPainter *p) {
    const Measure measure(this);
    const QRectF r = boundingRect();
    p->fillRect(r, m_background);
    // Fine grid.
    p->setPen(QPen(m_grid, 1));
    for (qreal x = 0; x < r.width(); x += 16) p->drawLine(QPointF(x, 0), QPointF(x, r.height()));
    for (qreal y = 0; y < r.height(); y += 16) p->drawLine(QPointF(0, y), QPointF(r.width(), y));
    const Node *n = nullptr;
    if (m_backend) for (Node *s : m_backend->selectedNodes()) { if (s->type == NodeType::Text) { n = s; break; } std::vector<Node *> all; s->collect(all); for (Node *c : all) if (c->type == NodeType::Text) { n = c; break; } if (n) break; }
    QFont lf(m_font); lf.setPixelSize(11); p->setFont(lf);
    if (!n || n->text.text.isEmpty()) {
        p->setPen(m_label);
        p->drawText(r, Qt::AlignCenter, QStringLiteral("Select a text object to see its outlines"));
        if (m_zoom != 1 || m_anchorCount != 0) { m_zoom = 1; m_anchorCount = 0; emit zoomChanged(); }
        return;
    }
    const TextLayoutResult lay = n->textLayout();
    const QPainterPath path = lay.outline;
    const QRectF b = path.controlPointRect();
    if (b.isEmpty()) return;
    const qreal pad = 36;
    const qreal s = std::min((r.width() - pad * 2) / b.width(), (r.height() - pad * 2) / b.height());
    QTransform t;
    t.translate(r.center().x() - b.center().x() * s, r.center().y() - b.center().y() * s);
    t.scale(s, s);
    const QPainterPath v = t.map(path);
    // Baselines.
    QPen base(m_accent, 1, Qt::DashLine); base.setCosmetic(true); p->setPen(base);
    for (const TextLine &line : lay.lines) {
        const QPointF a = t.map(line.origin), z = t.map(line.origin + QPointF(std::max<qreal>(line.width, 1), 0));
        p->drawLine(QPointF(std::min(a.x(), z.x()) - 12, a.y()), QPointF(std::max(a.x(), z.x()) + 12, a.y()));
    }
    // Ink, then the outline on top.
    QColor ink = m_ink; ink.setAlpha(28);
    p->setPen(Qt::NoPen); p->setBrush(ink); p->drawPath(v);
    QPen outline(m_ink, 1.2); outline.setCosmetic(true);
    p->setPen(outline); p->setBrush(Qt::NoBrush); p->drawPath(v);
    int anchors = 0;
    if (m_nodes) {
        const PathData pd = PathData::fromPainterPath(path);
        for (const SubPath &sp : pd.subs) {
            for (const Anchor &a : sp.anchors) {
                const QPointF c = t.map(a.p);
                ++anchors;
                if (anchors > 4000) break;
                p->setPen(QPen(m_accent, 1)); p->setBrush(m_background);
                if (a.type == Anchor::Corner) p->drawRect(QRectF(c.x() - 2.5, c.y() - 2.5, 5, 5)); else p->drawEllipse(c, 2.5, 2.5);
            }
        }
    }
    // Dimension labels: width along the bottom, height on the right.
    p->setPen(m_label); p->setBrush(Qt::NoBrush);
    const QRectF vb = v.controlPointRect();
    QPen dim(m_label, 1); dim.setCosmetic(true); p->setPen(dim);
    p->drawLine(QPointF(vb.left(), vb.bottom() + 14), QPointF(vb.right(), vb.bottom() + 14));
    p->drawLine(QPointF(vb.right() + 14, vb.top()), QPointF(vb.right() + 14, vb.bottom()));
    p->drawText(QRectF(vb.left(), vb.bottom() + 16, vb.width(), 16), Qt::AlignCenter, QStringLiteral("%1 px").arg(formatNumber(b.width(), 1)));
    p->save();
    p->translate(vb.right() + 30, vb.center().y());
    p->rotate(90);
    p->drawText(QRectF(-60, -14, 120, 16), Qt::AlignCenter, QStringLiteral("%1 px").arg(formatNumber(b.height(), 1)));
    p->restore();
    if (std::abs(m_zoom - s) > 1e-6 || m_anchorCount != anchors) { m_zoom = s; m_anchorCount = anchors; emit zoomChanged(); }
}

// ── ruler ───────────────────────────────────────────────────────────────

CanvasRuler::CanvasRuler(QQuickItem *parent) : PanelPaintedItem(parent) {
    setAntialiasing(false);
    setAcceptedMouseButtons(Qt::LeftButton);
    connect(this, &CanvasRuler::canvasChanged, this, [this] { update(); });
}

// Drag out of a ruler to pull a guide onto the canvas; double-click a ruler
// to drop one at that position along it.
void CanvasRuler::mousePressEvent(QMouseEvent *e) {
    if (!m_canvas) { e->ignore(); return; }
    m_dragging = true;
    m_canvas->guideDragBegin(!m_vertical);
    m_canvas->guideDragMove(mapToItem(m_canvas, e->position()));
    e->accept();
}
void CanvasRuler::mouseMoveEvent(QMouseEvent *e) {
    if (m_dragging && m_canvas) m_canvas->guideDragMove(mapToItem(m_canvas, e->position()));
    e->accept();
}
void CanvasRuler::mouseReleaseEvent(QMouseEvent *e) {
    if (m_dragging && m_canvas) m_canvas->guideDragEnd(mapToItem(m_canvas, e->position()));
    m_dragging = false;
    e->accept();
}
void CanvasRuler::mouseDoubleClickEvent(QMouseEvent *e) {
    if (!m_canvas) { e->ignore(); return; }
    m_dragging = false;
    m_canvas->cancelInteraction();
    m_canvas->addGuideAtView(m_vertical, mapToItem(m_canvas, e->position()));
    e->accept();
}

void CanvasRuler::setCanvas(VectorCanvas *c) {
    if (c == m_canvas) return;
    if (m_canvas) disconnect(m_canvas, nullptr, this, nullptr);
    m_canvas = c;
    if (c) {
        connect(c, &VectorCanvas::viewChanged, this, [this] { update(); });
        connect(c, &VectorCanvas::rulerChanged, this, [this] { update(); });
        connect(c, &VectorCanvas::pointerChanged, this, [this] { update(); });
        connect(c, &VectorCanvas::guidesChanged, this, [this] { update(); });
        connect(c, &VectorCanvas::styleChanged, this, [this] { update(); });
    }
    emit canvasChanged();
}

void CanvasRuler::paint(QPainter *p) {
    const Measure measure(this);
    p->fillRect(boundingRect(), m_bg);
    if (!m_canvas) return;
    const Backend *backend = m_canvas->backend();
    const qreal scale = backend ? backend->unitScale() : 1;
    const QPointF origin = backend ? backend->unitOrigin() : QPointF();
    const qreal z = m_canvas->zoom() * scale;
    const qreal pan = (m_vertical ? m_canvas->panY() : m_canvas->panX()) + (m_vertical ? origin.y() : origin.x()) * m_canvas->zoom();
    const qreal len = m_vertical ? height() : width();
    const qreal thick = m_vertical ? width() : height();
    // Step: 1/2/5 × 10^n document units giving ≥ 60 px between labels.
    const qreal magnitude = std::pow(10.0, std::floor(std::log10(60.0 / z)));
    const qreal wanted = 60.0 / z / magnitude;
    const qreal step = (wanted <= 1 ? 1 : wanted <= 2 ? 2 : wanted <= 5 ? 5 : 10) * magnitude;
    const qreal minor = step / 5;
    QFont f(m_font); f.setPixelSize(9); p->setFont(f);
    const qreal first = std::floor((0 - pan) / z / minor) * minor;
    for (qreal d = first; (d * z + pan) < len; d += minor) {
        const qreal v = d * z + pan;
        const bool major = std::abs(std::fmod(d, step)) < 1e-6 || std::abs(std::fmod(d, step) - step) < 1e-6;
        p->setPen(m_tick);
        const qreal tick = major ? thick : thick * 0.4;
        if (m_vertical) p->drawLine(QPointF(thick - tick, v), QPointF(thick, v));
        else p->drawLine(QPointF(v, thick - tick), QPointF(v, thick));
        if (major) {
            p->setPen(m_text);
            const QString label = formatNumber(std::abs(d) < step * 1e-6 ? 0 : d, std::clamp(int(-std::floor(std::log10(step))), 0, 6));
            if (m_vertical) { p->save(); p->translate(2, v - 3); p->rotate(-90); p->drawText(QPointF(0, 8), label); p->restore(); }
            else p->drawText(QPointF(v + 3, 9), label);
        }
    }
    // Guide markers along this ruler's axis
    if (m_canvas->backend() && m_canvas->backend()->document()->guidesVisible) {
        const Document &doc = *m_canvas->backend()->document();
        for (int i = 0; i < doc.guides.size(); ++i) {
            const Guide &g = doc.guides[i];
            if (g.horizontal != m_vertical) continue;
            const qreal at = std::round(g.pos * z + pan) + 0.5;
            QColor c = m_canvas->property("guideColor").value<QColor>(); c.setAlpha(i == m_canvas->guideDragIndex() ? 255 : 200);
            p->setPen(QPen(c, 1));
            if (m_vertical) p->drawLine(QPointF(0, at), QPointF(thick, at)); else p->drawLine(QPointF(at, 0), QPointF(at, thick));
        }
    }
    // Pointer marker
    const QPointF ptr = m_canvas->docToView(m_canvas->pointer());
    p->setPen(m_accent);
    if (m_vertical) p->drawLine(QPointF(0, ptr.y()), QPointF(thick, ptr.y()));
    else p->drawLine(QPointF(ptr.x(), 0), QPointF(ptr.x(), thick));
}
