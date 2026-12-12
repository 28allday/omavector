// A gradient mesh (SVG 2 <meshgradient>): a grid of Coons patches, with explicit tensor interiors for imported cubic
// Illustrator patches. Every corner carries a position and a colour, and
// every edge between two corners is a cubic with two handles, so pulling
// a point or a handle bends the colour with it. An edge may also pass
// through anchor points (Illustrator keeps a shape's own points on its mesh
// lines); it is then a chain of cubics, parameterised by length. Positions
// live in the paint's own space — the painted object's local space
// (userSpaceOnUse), through the paint's gradientTransform when it has one.
#pragma once
#include <array>
#include <QColor>
#include <QImage>
#include <QList>
#include <QMap>
#include <QPainterPath>
#include <QPointF>
#include <QRectF>
#include <QTransform>
#include <cstdint>
#include <vector>
#include <memory>
#include <functional>

struct MeshGradient {
    struct Corner {
        QPointF pos;
        QColor color = Qt::white;
        bool operator==(const Corner &o) const { return pos == o.pos && color == o.color; }
        bool operator!=(const Corner &o) const { return !(*this == o); }
    };
    struct Edge {
        QPointF h1, h2;   // the handle by the start corner, the one by the end corner
        // Anchor points along the edge, start to end, three points each: the
        // handle towards the start, the anchor, the handle towards the end.
        QList<QPointF> via = {};
        // A linked tangent keeps the opposite tangent at its corner collinear
        // when dragged. These are editing flags, not rational Bezier weights.
        bool smoothStart = false, smoothEnd = false;
        bool operator==(const Edge &o) const { return h1 == o.h1 && h2 == o.h2 && via == o.via && smoothStart == o.smoothStart && smoothEnd == o.smoothEnd; }
        bool operator!=(const Edge &o) const { return !(*this == o); }
    };
    // One handle, addressed for the annotator: which edge list, which edge, which end.
    struct Handle {
        bool horizontal = true;
        int edge = -1;
        bool first = true;
    };

    int rows = 0, cols = 0;      // patches; corners are (rows + 1) × (cols + 1)
    QList<Corner> corners;       // row-major
    QList<Edge> hEdges;          // (rows + 1) × cols: corner (r, c) → (r, c + 1)
    QList<Edge> vEdges;          // rows × (cols + 1): corner (r, c) → (r + 1, c)
    // SVG 2 type="bicubic", and every Illustrator mesh: colour follows a
    // smooth curve through the corners along each mesh line instead of
    // blending in straight lines between neighbours.
    bool bicubic = false;
    using Cubic = std::array<QPointF, 4>;
    using Tensor = std::array<QPointF, 16>; // row-major Bezier control net
    // Explicit interior controls belong to individual cubic patches. Missing
    // entries retain ordinary Coons geometry, including anchored edge chains.
    // Splitting a tensor retains its full net, not just zero original twists.
    QMap<int, std::array<QPointF, 4>> tensorInteriors;
    // One bounded immutable interpolation lattice; never a recursive history.
    // Current cells restrict its original parameter field independently of geometry.
    struct ColorDomain {
        int cell = 0;
        qreal u0 = 0, v0 = 0, u1 = 1, v1 = 1;
        bool operator==(const ColorDomain &) const = default;
    };
    struct ColorField;
    // Ordinary paints pay for one pointer only. The lattice, domains and
    // snapshot are allocated together only after a mesh is subdivided.
    std::shared_ptr<const ColorField> colorRoot;
    const MeshGradient &colorSource() const;
    void retainColorField();
    void rebuildColorField();
    void mapColors(const std::function<QColor(const QColor &, int)> &map);
    void refreshColorCorners();
    bool sameColorField(const MeshGradient &) const;
    QByteArray colorFieldData() const;
    void restoreColorField(const QByteArray &);
    bool cubicPatch(int r, int c) const;
    Tensor tensorPatch(int r, int c) const;
    bool makeZeroTwistTensor(int r, int c);
    // Conservative boundary and interior control-net bounds for rendering.
    QRectF patchBounds(int r, int c) const;

    bool isValid() const { return rows > 0 && cols > 0 && corners.size() == (rows + 1) * (cols + 1) && hEdges.size() == (rows + 1) * cols && vEdges.size() == rows * (cols + 1); }
    int cornerIndex(int r, int c) const { return r * (cols + 1) + c; }
    int hEdgeIndex(int r, int c) const { return r * cols + c; }
    int vEdgeIndex(int r, int c) const { return r * (cols + 1) + c; }
    Corner &corner(int r, int c) { return corners[cornerIndex(r, c)]; }
    const Corner &corner(int r, int c) const { return corners[cornerIndex(r, c)]; }
    // The four control points of an edge, start corner to end corner. An
    // edge through anchor points is a chain: these are its corners and
    // corner handles only, and the chain is the whole curve.
    void hEdgePoints(int r, int c, QPointF out[4]) const;
    void vEdgePoints(int r, int c, QPointF out[4]) const;
    QList<Cubic> hEdgeChain(int r, int c) const;
    QList<Cubic> vEdgeChain(int r, int c) const;
    bool hasAnchors() const;
    // One cubic close to a chain, keeping its ends and end directions.
    static Cubic fitChain(const QList<Cubic> &chain);
    // The same picture as bilinear-colour cubic patches without anchor
    // points, finely divided where needed: what a PDF shading can carry.
    MeshGradient flattened() const;

    // A regular grid over `box` with straight edges, every corner `color`.
    static MeshGradient grid(const QRectF &box, int rows, int cols, const QColor &color);

    // The outline of patch (r, c), clockwise from its top-left corner; the
    // outer boundary of the whole mesh; the bounds of every control point.
    QPainterPath patchPath(int r, int c) const;
    QPainterPath outline() const;
    QRectF bounds() const;
    // The patch under `p` (mesh space) and the parameters inside it.
    bool patchAt(const QPointF &p, int *r, int *c, qreal *u = nullptr, qreal *v = nullptr) const;
    // The Coons or explicit tensor point and colour at (u, v) in patch (r, c).
    QPointF pointAt(int r, int c, qreal u, qreal v) const;
    QColor colorAt(int r, int c, qreal u, qreal v) const;

    // Editing. A corner drags its attached handles along with it.
    void moveCorner(int index, const QPointF &delta);
    QList<Handle> handlesOf(int cornerIndex) const;
    QPointF handlePos(const Handle &h) const;
    void setHandlePos(const Handle &h, const QPointF &p);
    // Split every patch in column c at u / row r at v. Single-cubic patch
    // geometry is unchanged; new inner curves are exact iso-curves. The original
    // colour lattice is retained, including its context-dependent interpolation.
    void splitColumn(int c, qreal u);
    void splitRow(int r, qreal v);
    // Drop the grid line through corner row r / column c; the patches
    // either side merge and their inner curve is refitted.
    void removeRow(int r);
    void removeColumn(int c);
    void transform(const QTransform &t);
    QColor average() const;

    // The same surface as `render`, as triangles for an engine that can draw
    // them: positions in mesh space, premultiplied float colours, one chunk
    // per patch (so a chunk's indices stay within 16 bits) and patches with
    // nothing on `deviceClip` left out. `toDevice` only chooses how finely
    // each patch is divided and what is visible; it is not applied.
    struct Vertex {
        float x = 0, y = 0;
        float r = 0, g = 0, b = 0, a = 0;   // premultiplied
    };
    struct Patch {
        std::vector<Vertex> vertices;
        std::vector<uint16_t> indices;
    };
    // `cellPixels` is how far apart the divisions sit on the device. The
    // rasteriser needs about four, since it interpolates between them itself;
    // an engine that shades every pixel from the same vertices can take a much
    // coarser grid before the surface visibly flattens.
    // Opaque PDF shadings cover pixels touched by their boundary. Native
    // meshes retain their original centre-sampled coverage by default.
    // Conservative coverage uses the complete device transform, including
    // rotation/shear, and is ignored for meshes with translucent corners.
    enum class CoveragePass { All, Boundary, Interior };
    bool isOpaque() const;
    std::vector<Patch> tessellate(const QTransform &toDevice, const QRectF &deviceClip, qreal cellPixels = 4,
                                  bool conservativeCoverage = false, CoveragePass pass = CoveragePass::All) const;

    // Rasterise into `image` (premultiplied ARGB32, already cleared):
    // `toDevice` maps mesh space to image pixels. Pixels outside the mesh
    // are left alone.
    void render(QImage &image, const QTransform &toDevice, bool conservativeCoverage = false,
                CoveragePass pass = CoveragePass::All) const;
    // A cheap fingerprint for render caches.
    QString fingerprint() const;

    bool operator==(const MeshGradient &o) const { return rows == o.rows && cols == o.cols && corners == o.corners && hEdges == o.hEdges && vEdges == o.vEdges && bicubic == o.bicubic && tensorInteriors == o.tensorInteriors && sameColorField(o); }
    bool operator!=(const MeshGradient &o) const { return !(*this == o); }
};

struct MeshGradient::ColorField : MeshGradient {
    QList<ColorDomain> domains;
    // Sharing the corner array makes validation constant-time until a write.
    QList<Corner> binding;
};
