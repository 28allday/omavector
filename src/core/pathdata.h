// Editable path model: subpaths of anchors with in/out Bézier handles.
// This is the document's idea of a path — SVG `d` and QPainterPath are
// both derived from it, never the other way round while editing.
#pragma once
#include <QList>
#include <QPainterPath>
#include <QPointF>
#include <QString>
#include <QStringList>

struct Anchor {
    enum Type { Corner, Smooth, Symmetric };
    QPointF p;
    QPointF in;    // absolute position of the incoming handle
    QPointF out;   // absolute position of the outgoing handle
    Type type = Corner;
    qreal cornerRadius = 0; // Live Corner radius (0 = sharp)
    QString cornerStyle;    // "", "round", "inverted", "chamfer"
    bool hasIn() const { return in != p; }
    bool hasOut() const { return out != p; }
    static Anchor at(const QPointF &pt) { Anchor a; a.p = a.in = a.out = pt; return a; }
};

struct SubPath {
    QList<Anchor> anchors;
    bool closed = false;
    QString name; // The contour's own name, separate from its compound object.
};

struct PathData {
    QList<SubPath> subs;

    bool isEmpty() const;
    int anchorCount() const;
    // Optional flags follow the QPainterPath move elements, including open loops.
    QPainterPath toPainterPath(QList<bool> *closedContours = nullptr, QStringList *contourNames = nullptr) const;
    static PathData fromPainterPath(const QPainterPath &pp, const QList<bool> &closedContours = {});

    // SVG path data. parse() accepts every command in SVG 1.1 (absolute and
    // relative, arcs converted to cubics); toSvg() writes M/L/C/Z only.
    static PathData parse(const QString &d, bool *ok = nullptr);
    QString toSvg(int precision = 3) const;
    QString subpathNamesData() const;
    bool readSubpathNamesData(const QString &data);
    bool hasLiveCorners() const;
    QString cornersData() const;
    bool readCornersData(const QString &data);

    void translate(const QPointF &d);
    void transform(const QTransform &t);
    QRectF bounds() const { return toPainterPath().controlPointRect(); }
    void reverse();
    // Segment index (subpath, anchor) → the cubic leaving that anchor, or
    // false when the anchor is the last of an open subpath.
    bool segment(int sub, int idx, QPointF out[4]) const;
    // Point on the cubic segment at t in [0,1].
    static QPointF cubicAt(const QPointF c[4], qreal t);
    // Splits the segment leaving (sub, idx) at t, inserting an anchor whose
    // handles keep the curve shape.
    void insertAnchor(int sub, int idx, qreal t);
    void removeAnchor(int sub, int idx);

    // Shape builders (closed, corner anchors). rotation in degrees, 0 = a
    // vertex straight up.
    static PathData polygon(const QPointF &centre, qreal radius, int sides, qreal rotation = 0);
    static PathData star(const QPointF &centre, qreal outerRadius, qreal innerRadius, int points, qreal rotation = 0);
    // A spiral of `segments` quarter turns from `radius` inwards, the
    // radius shrinking by `decay` (0..1) every full turn; an arrow from
    // tail to tip (head length/width and shaft width in units); a speech
    // callout: a rounded box with a tail to `tail`.
    static PathData spiral(const QPointF &centre, qreal radius, int segments, qreal decay, qreal rotation = 0);
    static PathData arrow(const QPointF &tail, const QPointF &tip, qreal headLength, qreal headWidth, qreal shaft);
    static PathData callout(const QRectF &box, const QPointF &tail, qreal radius);
    // Editable open arc and compound grids. Grid counts are bounded to keep drawing responsive.
    static PathData arc(const QPointF &start, const QPointF &end, qreal bend = 1);
    static PathData rectangularGrid(const QRectF &box, int rows, int columns);
    static PathData polarGrid(const QRectF &box, int rings, int spokes);
    // Freehand: simplify a polyline (Douglas–Peucker, `tolerance` in the
    // points' units) and fit smooth anchors through what is left.
    static PathData fromPolyline(const QList<QPointF> &points, bool closed, qreal tolerance, bool smooth = true);
};

QString formatNumber(qreal v, int precision = 3);

// Worker snapshots must preserve small coordinates; ordinary SVG output keeps
// its existing compact formatting. The override is local to the calling thread.
class ScopedFullPrecision {
public:
    ScopedFullPrecision();
    ~ScopedFullPrecision();
    ScopedFullPrecision(const ScopedFullPrecision &) = delete;
private:
    bool m_previous;
};
