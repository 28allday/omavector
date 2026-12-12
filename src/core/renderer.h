// The scene renderer: one walk of the Document that paints through the
// Painter seam (painter.h). Behind the seam sit two engines: QPainter —
// the deterministic reference, used for every
// thumbnail and export — and Skia, the viewport's engine
// when the tree was built with it. RenderOptions is the same for both.
#pragma once
#include "document.h"
#include "painter.h"
#include "renderaudit.h"
#include <QPainter>
#include <QSet>
#include <QCache>
#include <span>

namespace PdfBlend { class PreviewCache; }

namespace SceneRenderer {
QString svgInterpolation(const Node *);
bool hasSvgLinearComposition(const Document &);
// Only registered, stable document nodes may be retained. Posed/temporary
// clones can reuse pointer addresses within a frame and must never enter it.
class DrawingCache {
public:
    struct Recording {
        QString id;
        int first = -1, end = -1;
        std::shared_ptr<PaintDrawing> drawing;
        QList<QTransform> transforms;
        QTransform delta;
    };
    QList<Recording> recordings() const;
    void restore(const Document &doc, const QList<Recording> &recordings);
    void reset(const Document &doc);
    void invalidateAncestors(const Document &doc, const QStringList &moving);
    // Resolved nodes belong to this cache's document and are only borrowed for this call.
    void invalidateAncestorNodes(std::span<const Node *const> moving);
    bool invalidateLocalContent(const Document &doc, const QStringList &changed);
    bool supportsLocalChanges() const { return m_localChangesSafe; }
    static constexpr qint64 RecordingBudget = 48 * 1024 * 1024;
    bool eligible(const Node *node) const { return m_eligible.contains(node); }
    bool canBatch(const Node *node) const { return m_batchContainers.contains(node); }
    qint64 estimatedBytes(const Node *node) const { return m_estimated.value(node, RecordingBudget + 1); }
    QList<QPair<int,int>> batchRanges(const Node *, const QSet<QString> &moving, const QSet<QString> &roots);
    QRectF batchBounds(const Node *, int first, int end);
    const PaintDrawing *find(const Node *node, int first = -1, int end = -1, QTransform *delta = nullptr) const;
    void insert(const Node *node, std::unique_ptr<PaintDrawing> drawing, int first = -1, int end = -1);
    int size() const { return m_drawings.size(); }
    qint64 bytes() const { return qint64(m_drawings.totalCost()) * 1024; }
    quint64 hits() const { return m_hits; }
private:
    QSet<const Node *> m_eligible, m_batchContainers;
    QHash<const Node *, qint64> m_estimated;
    struct BatchPlan {
        QSet<QString> moving, roots;
        QList<QPair<int,int>> ranges;
        QHash<QPair<int,int>,QRectF> bounds;
    };
    QHash<const Node *, BatchPlan> m_batches;
    using Key = QPair<const Node *, QPair<int, int>>;
    QCache<Key, Recording> m_drawings{64 * 1024}; // KiB; shared immutable commands; render-thread replay only
    mutable quint64 m_hits = 0;
    bool m_localChangesSafe = false;
};
class BoundsCache {
public:
    void clear() { m_nodes.clear(); m_bounds.clear(); }
    void reset(const Document &doc);
    // Only for unchanged geometry in a verified transform snapshot. Keys
    // belong to the private copy; no source pointers are retained.
    void inheritNode(const BoundsCache &source, const Node *original, const Node *copy);
    void invalidateAncestors(const Document &doc, const QStringList &moving);
    // Resolved nodes belong to this cache's document and are only borrowed for this call.
    void invalidateAncestorNodes(std::span<const Node *const> moving);
    void invalidateLocalContent(const Document &doc, const QStringList &changed);
    const QRectF *find(const Node *node) const;
    void insert(const Node *node, const QRectF &bounds);
    int size() const { return m_bounds.size(); }
private:
    QSet<const Node *> m_nodes;
    QHash<const Node *, QRectF> m_bounds;
};
}
struct RenderOptions {
    RenderAudit *audit = nullptr; // one synchronous frame only; never copy into a worker
    SceneRenderer::DrawingCache *drawingCache = nullptr; // canvas-owned; exact exports leave null
    SceneRenderer::BoundsCache *boundsCache = nullptr; // valid only for the current immutable geometry
    QTransform view;                 // document → device
    bool outline = false;            // wireframe mode
    bool embedText = false;          // draw text as glyph runs where the painter takes them (PDF fonts)
    bool editableText = false;       // custom variable instances must not substitute an unrelated editor font
    QtPainter::GlyphRunLog *glyphRunLog = nullptr; // embedText into a QPainter: the runs drawn, for the PDF writer
    bool cmykOutput = false;         // solid colours and gradient stops become press CMYK (PDF in CMYK)
    QColor outlineColor = QColor(0x27, 0xC2, 0xFF);
    bool drawArtboards = true;       // artboard backgrounds
    bool checkerboard = true;        // for transparent artboards
    bool showPathGuides = false;     // canvas only: draw isGuide nodes as cyan non-printing wireframes
    bool overprintPreview = false; // view-only process and spot ink simulation
    QString pdfComponentSpace; // GPU source-component cache namespace; empty outside that pass
    bool svgRendering = false; // ordinary artwork in the source SVG encoded RGB pass
    bool pdfRendering = false; // internal recursion guard for PDF component passes
    // Scoped to a preflighted RGB page. ContributionAlpha repeats geometry on
    // transparent pixels, without recursively creating another pair of passes.
    bool pdfGpuBackdrop = false;
    bool pdfGpuAlphaOnly = false;
    bool pdfGpuKnockout = false; // inherited by groups without explicit PDF metadata
    bool pdfGpuSvgContext = false;
    MeshGradient::CoveragePass pdfMeshPass = MeshGradient::CoveragePass::All;
    const Node *pdfGpuPageRoot = nullptr;
    bool sourceGroups = false; // vector export: a retained PDF group keeps its own isolated and knockout flags
    bool sourceGroupFlagsOnly = false; // annotate existing layers without adding layers for retained metadata
    bool sourceSvgContext = true; // sourceGroups only: inherited SVG versus native/PDF group semantics
    bool layerContent = false; // vector export: every layer is marked as optional content, hidden ones written as hidden
    const Node *forceVisible = nullptr; // the hidden layer being written under layerContent
    std::function<Paint(const Paint &)> mapPaint;
    std::function<QColor(const QColor &)> mapColor;
    std::function<QImage(const Node *, const QImage &)> mapImage;
    std::function<void(Painter &, const Node *, const QImage &, const QRectF &)> drawImage;
    // Export-only replacement of an entire node before its transforms/effects.
    // Returning true means the callback painted it, including its children.
    std::function<bool(Painter &, const Node *)> replaceNode;
    bool colorData = false;          // masks/coverage bypass colour conversion
    // The viewport may rasterize pattern tiles and mesh gradients at a
    // quantized scale and let the painter minify them, so a zoom reuses one
    // raster over a range of magnifications instead of making a new one every
    // frame. Exports and thumbnails leave this off and
    // rasterize at exactly the scale they draw at.
    bool approximateTextures = false;
    PdfBlend::PreviewCache *pdfPreview = nullptr; // canvas-owned; exports leave null
    bool pdfNavigation = false;      // reuse current resolution until navigation settles
    bool pdfDraft = false;           // bounded preview during a live document edit
    const QStringList *pdfTransformRoots = nullptr; // whole groups whose contents stay unchanged
    QString baseDir;                 // resolves relative image hrefs
    QString skipId;                  // a node drawn by someone else (inline text editing)
    const QMap<QString, ClipDef> *clips = nullptr;   // resolves clip-path/mask refs; render() sets it
    const QMap<QString, PatternDef> *patterns = nullptr;   // resolves pattern paints; render() sets it
    const Document *doc = nullptr;   // resolves <use> instances (symbols and clones); render() sets it
    const Node *rootOverride = nullptr;   // draw this tree's children instead of doc.root() (isolation context)
    // Stop once this node has been painted (the EPS flattener renders
    // "everything up to here"); `stopFlag` is set when that happens.
    const Node *stopAfter = nullptr;
    bool *stopFlag = nullptr;
    // Export flattening renders a small region of a large document many
    // times: skip every node whose bounds miss the painter's clip.
    bool cullToClip = false;
    // Live canvas gesture: `liveGeneration` is non-zero only while the sole
    // thing changing in the document is what the pointer is dragging, and it
    // changes whenever anything else could have. `liveMoving` holds the ids
    // being dragged and every ancestor of one, so a subtree outside it is
    // known to be unchanged and its layer can be drawn again rather than
    // recorded again.
    quint64 liveGeneration = 0;
    const QSet<QString> *liveMoving = nullptr;
    QSet<QString> liveRoots; // constant-time membership for large selections
    // The <use> instances being painted, hashed outermost first; 0 outside
    // any. An element's recording is replayed once per clone of it.
    quint64 instance = 0;
    // A symbol instance's tint, carried down into its content (see Node::tint).
    QColor tint;
    qreal tintAmount = 0;
    // The instance's per-part overrides, applied to the content by part id.
    const QMap<QString, NodeProps::PartOverride> *overrides = nullptr;
    // Same live boundary, different paint phase; geometry is never copied or mutated.
    const Node *paintPhaseNode = nullptr;
    bool strokePhase = false;
    // True while recording children into an already-cached offscreen GPU layer,
    // so descendants do not allocate duplicate cached snapshots of their own.
    bool insideCachedLayer = false;
};

namespace SceneRenderer {
enum class Engine { Qt, Skia };
bool hasSkia();                       // the Skia engine was built in
Engine defaultEngine();               // Skia when built in, else Qt
Engine engineFromName(const QString &name);   // "skia" | "qt"
QString engineName(Engine e);
// A painter of the chosen engine over an image (Skia falls back to Qt
// when it is not built in). Supports RGBA32F and ARGB32 premultiplied targets.
std::unique_ptr<Painter> makePainter(QImage &target, Engine e);

void render(Painter &p, const Document &doc, const RenderOptions &opt);
void renderNode(Painter &p, const Node *n, const RenderOptions &opt);
void renderArtboard(Painter &p, const Artboard &ab, const RenderOptions &opt);
// The same through a QPainter (the reference engine).
void render(QPainter &p, const Document &doc, const RenderOptions &opt);
void renderNode(QPainter &p, const Node *n, const RenderOptions &opt);
// Paints the document into an image with the chosen engine.
void renderImage(QImage &target, const Document &doc, const RenderOptions &opt, Engine e, bool antialias = true, bool smoothImages = true);

QPainter::CompositionMode blendMode(const QString &css);
const QImage &imageFor(const QString &href, const QString &baseDir, const QString &workingSpace = {});
// The picture to sample for an image drawn into `dest` (local units) through
// the painter's transform. Drawn smoothly at under a quarter of its own
// resolution, an image is averaged down by powers of two to the level with
// 2-4 texels per device pixel (a mipmap level): bilinear sampling alone skips
// pixels there and turns fine detail (halftone dots, textures) into moire.
// Nearest-neighbour images and anything drawn at a quarter size or more come
// back unchanged. `keep` caches the level for images that outlive one draw.
QImage reducedImage(const QImage &img, const QRectF &dest, const Painter &p, bool keep = true);
void prepareImages(const Document &doc); // cancellable import-thread decoding; bounded shared immutable pixels
QString imageColorError(const QString &href, const QString &baseDir, const QString &workingSpace);
void clearImageCache();
void clearTileCache();
// Decoded-image cache for this thread, in KiB (export writers raise it).
void setImageCacheBudget(int kib);
// Bounds of everything a node paints in its own local space (before its
// transform): strokes and live effects included, children united.
QRectF visualLocalBounds(const Node *n);
// Offscreen layers over a pixel budget (16 MP in the viewport, 64 MP for
// export) are made at a reduced resolution: layerResolution() is that factor
// of the device resolution (1 within budget), layerPixels() the surface size,
// and compositeLayer() draws the finished layer over its device box.
// Keep offscreen texel centres on the same physical grid as their destination.
QRectF pixelAlignedBounds(const QRectF &bounds, qreal dpr);
qreal layerResolution(const QRectF &box, qreal dpr, const RenderOptions &opt, bool preciseComponents = false);
QSize layerPixels(const QRectF &box, qreal dpr, qreal factor);
void compositeLayer(Painter &p, const QRectF &box, qreal factor, const PaintSurface &layer);
}
