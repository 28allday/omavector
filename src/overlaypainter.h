// The tool overlays — selection boxes, node handles, the pen preview, guides,
// the grid, the annotators, readout tags — are drawn through this rather than
// through a QPainter, so the same code paints the CPU overlay image and the
// Vulkan overlay texture. The vocabulary is the QPainter subset the overlays
// use, with QPainter's state and fill-then-stroke semantics; every call ends
// as a fill or a stroke on the `Painter` seam. Labels are rasterized once by
// Qt and cached as images, so both engines show the same hinted text.
#pragma once
#include <QBrush>
#include <QFont>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPolygonF>
#include <QTransform>
#include <vector>
#include <memory>
#include <QHash>
#include <functional>
#include "core/painter.h"

class PaintDrawing;
class OverlayPainter {
public:
    explicit OverlayPainter(Painter &target);
    ~OverlayPainter();

    void save();
    void restore();
    void setRenderHint(QPainter::RenderHint hint, bool on = true);
    void setPen(const QPen &pen);
    void setPen(const QColor &color) { setPen(QPen(color)); }
    void setPen(Qt::PenStyle style) { setPen(QPen(style)); }
    void setPen(Qt::GlobalColor color) { setPen(QPen(QColor(color))); }
    void setBrush(const QBrush &brush);
    void setBrush(const QColor &color) { setBrush(QBrush(color)); }
    void setBrush(Qt::BrushStyle style) { setBrush(QBrush(style)); }
    void setBrush(Qt::GlobalColor color) { setBrush(QBrush(QColor(color))); }
    void setFont(const QFont &font) { m_state.font = font; }
    void setOpacity(qreal opacity);
    void translate(const QPointF &offset);
    void rotate(qreal degrees);
    void setTransform(const QTransform &transform, bool combine = false);

    bool canRecordDrawing() const;
    std::unique_ptr<PaintDrawing> recordDrawing(const QRectF &bounds, const std::function<void(OverlayPainter &)> &draw);
    // phase -> (GPU layer key, last use); images share the ordinary layer LRU.
    using DrawingPhases = QHash<quint64,QPair<quint64,quint64>>;
    // `approximate`: while the view is moving, an unseen subpixel phase may
    // reuse the latest image resampled; the settled frame draws it exactly.
    bool drawDrawing(const PaintDrawing &drawing, const QRectF &bounds, const QPointF &offset, DrawingPhases &phases, bool approximate = false);

    void drawLine(const QPointF &a, const QPointF &b);
    void drawPath(const QPainterPath &path);
    void drawRect(const QRectF &rect);
    void drawRoundedRect(const QRectF &rect, qreal xRadius, qreal yRadius);
    void drawEllipse(const QRectF &rect);
    void drawEllipse(const QPointF &center, qreal xRadius, qreal yRadius);
    void drawPolygon(const QPolygonF &polygon);
    void drawText(const QPointF &baseline, const QString &text);
    void drawText(const QRectF &rect, int flags, const QString &text);
    void fillRect(const QRectF &rect, const QBrush &brush);
    // Small solid marks in order, with no outline whatever the current pen:
    // (box, round, second brush).
    using Mark = Painter::Mark;
    void fillMarks(const std::vector<Mark> &marks, const QBrush &first, const QBrush &second);
    void strokeLines(const std::vector<QLineF> &lines);
    qreal devicePixelRatio() const;

    // Bounded label cache, shared by every canvas on this thread.
    static void clearTextCache();
    static int textCacheSize();

private:
    void paint(const QPainterPath &path);
    struct State {
        QPen pen = QPen(Qt::black);
        QBrush brush = QBrush(Qt::NoBrush);
        QFont font;
        bool antialias = true;
    };
    Painter &m_target;
    bool m_exactStrokes;
    State m_state;
    std::vector<State> m_stack;
};
