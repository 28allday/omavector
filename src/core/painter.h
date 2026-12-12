// The paint seam the scene renderer draws through. One tree
// walk (renderer.cpp) paints via this interface; two implementations sit
// behind it: QtPainter over a QPainter (the deterministic reference,
// used for every offscreen thumbnail/export) and
// SkiaPainter over an SkSurface (the viewport). The vocabulary is the
// QPainter subset the renderer needs — brushes and pens stay Qt types
// because they already describe every paint the document has; the Skia
// side converts them to shaders and stroke paints.
#pragma once
#include "mesh.h"
#include <QRawFont>
#include <QBrush>
#include <QImage>
#include <QLineF>
#include <QGlyphRun>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QTransform>
#include <memory>
#include <functional>
#include <array>
#include <stdexcept>

// Only explicit GPU capability and budget refusals use this signal. The RGB
// page transaction may recover from it before committing any destination
// pixels; shader errors and device loss remain ordinary rendering failures.
class RgbBackdropUnavailable : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Hue, Saturation, Color and Luminosity have no QPainter composition mode.
// These unused raster-operation values carry them across the Painter seam:
// Skia and the PDF writer draw them, a QPainter falls back to Normal.
namespace BlendCarrier {
inline constexpr QPainter::CompositionMode Hue = QPainter::RasterOp_NotSourceAndNotDestination;
inline constexpr QPainter::CompositionMode Saturation = QPainter::RasterOp_NotSourceOrNotDestination;
inline constexpr QPainter::CompositionMode Color = QPainter::RasterOp_NotSourceXorDestination;
inline constexpr QPainter::CompositionMode Luminosity = QPainter::RasterOp_NotSourceAndDestination;
inline constexpr bool isNonSeparable(QPainter::CompositionMode mode) { return mode == Hue || mode == Saturation || mode == Color || mode == Luminosity; }
}

struct Effect;
namespace SvgFilters { struct Request; }
struct Paint;
struct MeshGradient;
struct FreeformGradient;
class PaintSurface;
// A temporary budget allowance, not a snapshot. Its owner releases it before
// the actual presentation or on unwinding an uncommitted page transaction.
class PaintReservation {
public:
    virtual ~PaintReservation() = default;
};
// Immutable vector commands, never a rasterized preview or a GPU-context owner.
class PaintDrawing {
public:
    virtual ~PaintDrawing() = default;
    virtual qsizetype bytes() const = 0;
};
class Painter {
public:
    virtual ~Painter() = default;
    struct PageBlend {
        QImage toSource, toLinear; int edge = 65;
        // SVG uses the exact transfer function: +1 blends encoded pixels in
        // linear sRGB, -1 blends linear pixels in encoded sRGB.
        int srgbTransfer = 0;
        // The retained GPU SVG page can keep its encoded source components;
        // filter those before the final conversion to the canvas colour space.
        bool sourceComponents = false;
        bool active() const { return srgbTransfer || !toSource.isNull(); }
    };
    PageBlend pageBlend; // scoped by the PDF page renderer; never inherited by inner layers
    // Source-component hue/saturation can amplify tiny channel differences.
    // Keep those GPU groups and their intermediate layers at full precision.
    bool preciseComponents = false;
    // Scoped to the native RGB backdrop route, including every intermediate
    // isolated surface. Component and ordinary SVG layers use their
    // own allocation/composition path.
    bool rgbBackdropComponents = false;
    // Recorded drawings may be drawn from retained raster tiles. A painter
    // redrawing one clipped piece of a page replays the vectors instead.
    bool vectorTiles = true;
    // Artwork strokes curves through Skia's exact outline: Qt's stroker runs
    // curved strokes thin. Interface overlays keep QPainter's own.
    bool exactStrokes = true;
    // CPU equivalent of the GPU page shader, including the actual destination
    // and its alpha. Both inputs and the result use linear working-space RGB.
    static QImage composePage(const QImage &foreground, const QImage &backdrop, const PageBlend &, QPainter::CompositionMode = QPainter::CompositionMode_SourceOver);
    bool drawPageImage(QImage &target, const QRectF &destination, const QImage &image, QPainter::CompositionMode = QPainter::CompositionMode_SourceOver);
    // State stack: transform, opacity, blend, clip and hints.
    virtual void save() = 0;
    virtual void restore() = 0;
    // The world transform (document → logical device pixels; the device
    // pixel ratio is applied underneath and never shows here).
    virtual QTransform transform() const = 0;
    // combine: the new transform applies BEFORE the current one (points go
    // through `t` first), as QPainter::setTransform(t, true) does.
    virtual void setTransform(const QTransform &t, bool combine = false) = 0;
    virtual qreal opacity() const = 0;
    virtual void setOpacity(qreal o) = 0;
    virtual void setBlend(QPainter::CompositionMode mode) = 0;
    // Intersects the clip with a rectangle in the current transform.
    virtual void clipRect(const QRectF &r) = 0;
    // True when the engine clips to a path with antialiased edges. QPainter's
    // clip is aliased, so the Qt engine builds a coverage layer instead
    // (renderer.cpp); an engine that answers true clips in place, sparing a
    // clipped shape its own layer.
    virtual bool hasAntialiasedClip() const { return false; }
    virtual bool hasGpuSurfaces() const { return false; }
    virtual bool hasPreciseGpuSurfaces() const { return false; }
    enum class ComponentPass { Colour, ContributionAlpha };
    enum class RgbGroupBlend { Normal, Multiply, Screen };
    virtual bool supportsRgbBackdropGroups() const { return false; }
    virtual std::unique_ptr<PaintReservation> reserveRgbBackdropPresentation() const { return {}; }
    // Bounds are logical device coordinates. The callback paints bare content
    // with the inherited transform and neutral opacity/blend. ContributionAlpha
    // must disable nested backdrop passes and track child alpha independently.
    // A false return leaves the destination untouched and requires page fallback.
    virtual bool drawRgbBackdropGroup(const QRectF &, qreal, RgbGroupBlend,
        const std::function<void(Painter &, ComponentPass)> &) { return false; }
    // Intersects the clip with a path in the current transform. Only defined
    // for engines that answer true above.
    virtual void clipPath(const QPainterPath &) {}
    // True when the engine draws a gradient mesh as geometry. The others
    // rasterize the mesh into an image and fill with it (renderer.cpp), which
    // has to be redone whenever the magnification changes.
    virtual bool hasMeshFill() const { return false; }
    // Fills `path` with `mesh`, whose positions are in mesh space and reach
    // this painter's space through `meshToLocal`. Colours are the ones the
    // caller has already converted to the working space. Only defined for
    // engines that answer true above.
    virtual void fillPathWithMesh(const QPainterPath &, const MeshGradient &, const QTransform &) {}
    // The same, answering false when this paint could not be drawn as
    // geometry (its tessellation does not fit the engine's budget even culled
    // and coarsened) and nothing was drawn; the caller then fills this one
    // paint with the rasterised mesh texture instead.
    virtual bool tryFillPathWithMesh(const QPainterPath &path, const MeshGradient &mesh, const QTransform &meshToLocal,
                                     bool conservativeCoverage = false, MeshGradient::CoveragePass pass = MeshGradient::CoveragePass::All) {
        Q_UNUSED(conservativeCoverage); Q_UNUSED(pass);
        fillPathWithMesh(path, mesh, meshToLocal); return true;
    }
    virtual bool hasFreeformFill() const { return false; }
    virtual void fillPathWithFreeform(const QPainterPath &, const FreeformGradient &, const QTransform &) {}

    // Layers that survive between frames. While a canvas gesture is live the
    // only thing changing is what is being dragged, so a layer whose content
    // and device position are both unchanged can be drawn again instead of
    // recorded again — the expensive part of a layer being the render pass it
    // needs, not its pixels. `key` identifies the content and the position
    // together; the renderer only offers one when it can prove neither moved.
    virtual bool drawCachedLayer(quint64 key) { return false; }
    virtual void cacheLayer(quint64 key, const PaintSurface &, const QPointF &at) {}
    virtual void dropCachedLayer(quint64 key) {}
    virtual void dropCachedLayers() {}
    // Repeating tiles (pattern paints) kept in the painter's memory domain. An
    // engine that answers true draws a tile into a surface of its own and
    // keeps the texture on the graphics card; the brush it hands back stands
    // for that texture and only means something to a painter on the same
    // device. Everything else rasterises an image and fills with it
    // (renderer.cpp). A brush without a texture says the tile is not kept.
    virtual bool keepsTiles(QSize) const { return false; }
    virtual QBrush cachedTile(const QString &) { return {}; }
    virtual QBrush cacheTile(const QString &, const PaintSurface &) { return {}; }
    // The surface a tile is drawn into before cacheTile() takes it. A vector
    // export engine answers with one that records the tile's artwork, so the
    // tile becomes a tiling pattern instead of pixels.
    virtual std::unique_ptr<PaintSurface> makeTileSurface(QSize pixels) const { return makeSurface(pixels, 1); }
    // Record local vector coordinates; replay inherits the current matrix/clip.
    // `instance` names the placement being replayed (the <use> chain), so one
    // recording drawn by several instances keeps per-placement navigation state.
    virtual bool hasVectorRecording() const { return false; }
    virtual std::unique_ptr<PaintDrawing> recordDrawing(const QRectF &, const std::function<void(Painter &)> &) { return {}; }
    virtual bool drawDrawing(const PaintDrawing &, bool = false, quint64 /*instance*/ = 0) { return false; }
    virtual void setPrintPaint(const Paint &) {} // semantic ink metadata for press exporters
    // Vector export engines can retain isolated groups as transparency forms.
    virtual bool drawIsolated(const QRectF &, qreal, QPainter::CompositionMode, const std::function<void(Painter &)> &) { return false; }
    // The next group is not isolated from its backdrop, or knocks out: PDF says both natively.
    virtual void setGroupFlags(bool /*isolated*/, bool /*knockout*/) {}
    // Vector export engines can mark a layer's artwork as optional content (a
    // PDF layer, which Illustrator reads back as a layer). `key` identifies the
    // layer across pages; a hidden layer is written too, with its state.
    virtual void beginOptionalContent(const QString & /*name*/, bool /*visible*/, bool /*locked*/, const void * /*key*/) {}
    virtual void endOptionalContent() {}
    // Vector export engines can keep a mask as a soft mask instead of pixels:
    // `mask` draws the mask's own artwork, whose luminance (by `weights`, over
    // `backdrop`, through the sampled `transfer`) or alpha becomes coverage of
    // what `content` draws. Both arrive in this painter's device space.
    struct SoftMask { bool alpha = false; std::array<float, 3> weights{.2125f, .7154f, .0721f}; qreal backdrop = 0; QList<qreal> transfer;
        // Optional exact PDF mask-form boundary. Ordinary painters keep the
        // supplied clipped body; vector PDF writers may use this equivalent
        // body in local form coordinates, with that one validated clip moved
        // to the form BBox/Matrix.
        QRectF formBounds; QTransform formTransform;
        std::function<void(Painter &)> formContent;
    };
    virtual bool drawMasked(const SoftMask &, const std::function<void(Painter &)> &, qreal, QPainter::CompositionMode,
                            const std::function<void(Painter &)> &) { return false; }
    // Optional rectangle primitive, preserving separate fill-then-stroke draws.
    // False leaves the target untouched so the caller can use its exact path.
    virtual bool tryDrawRect(const QRectF &, const QBrush &, const QPen &) { return false; }
    // Optional run of small solid marks, painted in order, under the same
    // contract: each is a filled rectangle or the ellipse inside it, in one
    // of two brushes.
    struct Mark { QRectF box; bool round = false; bool second = false; };
    virtual bool tryFillMarks(const std::vector<Mark> &, const QBrush &, const QBrush &) { return false; }
    // Optional run of plain line segments with the same pen (handle lines).
    virtual bool tryStrokeLines(const std::vector<QLineF> &, const QPen &) { return false; }
    virtual void fillPath(const QPainterPath &path, const QBrush &brush) = 0;
    // Text as text (PDF): a painter that says so takes glyph runs and
    // carries the font along; every other painter gets outlines. `glyphText`
    // is what each glyph spells, for writers that keep text searchable.
    virtual bool drawsText() const { return false; }
    virtual void drawGlyphRun(const QGlyphRun &, const QPointF &, const QColor &, const QStringList &) {}
    virtual void strokePath(const QPainterPath &path, const QPen &pen, const QList<bool> &closedContours = {}) = 0;
    // Paints an image into a rectangle of the current space; the image's
    // own device pixel ratio does not matter here, the rect does.
    virtual void drawImage(const QRectF &dest, const QImage &img) = 0;
    // Source RGB components and preview alpha, transformed when sampled on
    // the GPU. A null component image uses the preview's own RGB channels.
    // A null table in a precise group means components already use its space.
    virtual bool drawComponentImage(const QRectF &, const QImage &, const QImage &, const QImage &, int) { return false; }
    virtual void setAntialias(bool on) = 0;
    virtual bool antialias() const = 0;
    virtual void setSmoothImages(bool on) = 0;
    virtual bool smoothImages() const = 0;
    // The target's size in logical pixels and its device pixel ratio.
    virtual QSizeF deviceSize() const = 0;
    virtual QRectF clipBounds() const { return QRectF(QPointF(), deviceSize()); }
    virtual qreal devicePixelRatio() const = 0;
    // A painter of the same kind over `target` (an offscreen layer),
    // carrying this painter's hints. The caller owns the image and keeps
    // it alive while the layer painter lives.
    virtual std::unique_ptr<Painter> layer(QImage &target) const = 0;
    // Gaussian-blurs a premultiplied layer in place with this engine's
    // blur (sigma in pixels): the raster effects run through it.
    virtual void blur(QImage &img, qreal sigmaPx) const = 0;
    // Optional preview acceleration; exact drawing keeps the engine's blur.
    virtual void blurPreview(QImage &img, qreal sigmaPx) const { blur(img, sigmaPx); }
    virtual std::unique_ptr<PaintSurface> makeSurface(QSize pixels, qreal dpr, bool coverage = false) const;
    virtual void drawSurface(const QPointF &at, const PaintSurface &surface);

    void fillRect(const QRectF &r, const QBrush &b) { QPainterPath p; p.addRect(r); fillPath(p, b); }
    // Blits an image at its logical size (pixels / its device pixel ratio).
    void drawImage(const QPointF &at, const QImage &img) { drawImage(QRectF(at, img.deviceIndependentSize()), img); }
protected:
    // The engine may compose directly only when it proves the target storage
    // and exact device clip. Foreground pixels already include the transform
    // and opacity. False leaves the target untouched for the ordinary path.
    virtual bool composePageTarget(const QImage &, const QRect &, QPainter::CompositionMode) { return false; }
    // A composed page is already sampled in device pixels. Engines can place
    // it at that integer position, retaining the current clip without a
    // logical-coordinate/DPR round trip that would resample those pixels.
    virtual bool drawPageResult(const QPoint &, const QImage &) { return false; }
    // Equal-sized, non-overlapping float images; output can be a strided view.
    static void composePageSourceOver(const QImage &, QImage &, const PageBlend &);
};

// A compositing layer stays in the painter's memory domain. GPU effects and
// masks operate on textures; exports and the fallback use floating-point images.
class PaintSurface {
public:
    virtual ~PaintSurface() = default;
    virtual std::unique_ptr<Painter> painter() = 0;
    virtual void applyEffect(const Effect &, qreal scale) = 0;
    virtual void applyPreviewEffect(const Effect &effect, qreal scale) { applyEffect(effect, scale); }
    virtual void applySvgFilter(const SvgFilters::Request &, const QTransform &);
    // Transfer straight RGB between encoded sRGB and linear light, retaining alpha.
    virtual void transferSrgb(bool linearize) = 0;
    // Weighted premultiplied colour/alpha, optional opaque luminosity
    // backdrop, then a uniformly sampled scalar transfer function.
    virtual void maskToAlpha(const std::array<float, 4> &weights, float backdrop = 0, const QList<qreal> &transfer = {}) = 0;
    // A sampled RGB transform. The atlas is edge*edge by edge (R+B*edge, G).
    // An optional opaque backdrop is composed before the colour transform.
    virtual bool mapCmyk(const PaintSurface &, const QImage &, int, const std::array<float, 4> *backdrop = nullptr) { Q_UNUSED(backdrop); return false; }
    virtual bool mapRgb(const QImage &, int edge, const std::array<float, 3> *backdrop = nullptr) { Q_UNUSED(edge); Q_UNUSED(backdrop); return false; }
    // Normal PDF knockout contribution: old*(1-geometric coverage)+source.
    // Coverage is independent of paint/node opacity. Offset is in device pixels.
    virtual bool knockout(const PaintSurface &, const PaintSurface &, const QPoint &) { return false; }
    virtual const QImage *rasterImage() const { return nullptr; }
    // Opt-in diagnostic readback; ordinary rendering never reads the GPU
    // surface back. The transform maps document coordinates into logical surface pixels.
    virtual void debugComponentSamples(const QString &, const QTransform &) const {}
    // Do the CPU half of what was drawn so far (a GPU backend tessellates and
    // uploads when it flushes), so a caller timing its drawing sees that cost.
    // Nothing is submitted; the frame's own submission still carries it.
    virtual void prepareCommands() {}
};

// Glyph runs a PDF writer takes as text. The ink box of a run, in the
// space its positions are in (null for blanks).
QRectF glyphRunInk(const QGlyphRun &run);
// What each glyph spells, when a PDF reader could not read it back from the
// glyphs: the writer's ToUnicode map reaches a glyph only through the
// font's own character map, which a shaped form or a ligature defeats.
// Empty when every glyph is the plain glyph of its own single character.
// `clusters`: a glyph without text of its own shares the span before it, so
// a cluster's text covers all of its glyphs (left to right runs only).
struct GlyphRunText { QStringList glyphs; bool clusters = false; bool isEmpty() const { return glyphs.isEmpty(); } };
GlyphRunText glyphRunActualText(const QGlyphRun &run, const QStringList &glyphText);

// The reference: forwards to a QPainter. Wraps one the caller owns, or
// owns one over an image (layers).
class QtPainter : public Painter {
public:
    explicit QtPainter(QPainter &p);
    explicit QtPainter(QImage &target);
    ~QtPainter() override;
    QPainter &painter() { return *m_p; }
    const QPainter &painter() const { return *m_p; }
    void setDrawsText(bool on) { m_text = on; }
    // What went to the QPainter as glyph runs, for the PDF writer's second pass.
    struct GlyphRunLog { QList<GlyphRunText> actualText; QList<QRawFont> fonts; };   // per run in order: glyphRunActualText; each font once
    void setGlyphRunLog(GlyphRunLog *log) { m_runs = log; }
    bool drawsText() const override { return m_text; }
    void drawGlyphRun(const QGlyphRun &run, const QPointF &origin, const QColor &color, const QStringList &glyphText) override;
    void save() override;
    void restore() override;
    QTransform transform() const override;
    void setTransform(const QTransform &t, bool combine) override;
    qreal opacity() const override;
    void setOpacity(qreal o) override;
    void setBlend(QPainter::CompositionMode mode) override;
    void clipRect(const QRectF &r) override;
    void fillPath(const QPainterPath &path, const QBrush &brush) override;
    void strokePath(const QPainterPath &path, const QPen &pen, const QList<bool> &closedContours = {}) override;
    void drawImage(const QRectF &dest, const QImage &img) override;
    using Painter::drawImage;
    void setAntialias(bool on) override;
    bool antialias() const override;
    void setSmoothImages(bool on) override;
    bool smoothImages() const override;
    QSizeF deviceSize() const override;
    qreal devicePixelRatio() const override;
    std::unique_ptr<Painter> layer(QImage &target) const override;
    void blur(QImage &img, qreal sigmaPx) const override;
private:
    // Draws through the non-separable blend in force, if there is one and the
    // device has pixels to blend with. `local` bounds the drawing.
    bool drawNonSeparable(const QRectF &local, const std::function<void(QPainter &)> &draw);
    std::unique_ptr<QPainter> m_own;
    bool m_text = false;
    GlyphRunLog *m_runs = nullptr;
    QPainter *m_p = nullptr;
    QPainter::CompositionMode m_blend = QPainter::CompositionMode_SourceOver;
    QList<QPainter::CompositionMode> m_blendStack;   // follows save()/restore()
};
