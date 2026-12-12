#include "overlaypainter.h"
#include "core/painter.h"
#include <QFontMetricsF>
#include <QHash>
#include <QImage>
#include <QtMath>
#include <cmath>
#include <atomic>
#include <QScopedValueRollback>
#include <QScopeGuard>

namespace {
// Qt's raster engine dash patterns, in pen widths. Converting them here keeps
// a dashed marquee identical on both engines: the Skia side reads custom
// patterns only, and a custom pattern equal to Qt's predefined one draws the
// same dashes through QPainter.
QList<qreal> dashesFor(Qt::PenStyle style) {
    switch (style) {
    case Qt::DashLine: return {4, 2};
    case Qt::DotLine: return {1, 2};
    case Qt::DashDotLine: return {4, 2, 1, 2};
    case Qt::DashDotDotLine: return {4, 2, 1, 2, 1, 2};
    default: return {};
    }
}
QPen resolved(QPen pen) {
    const QList<qreal> dashes = dashesFor(pen.style());
    if (dashes.isEmpty()) return pen;
    pen.setDashPattern(dashes);   // implies Qt::CustomDashLine
    return pen;
}

// A label is the same few strings frame after frame. Rasterize each once with
// Qt, at the target's device pixel ratio, and blit the result.
struct LabelKey {
    QString text, font;
    QRgb color = 0;
    int dpr = 0;
    bool operator==(const LabelKey &o) const { return dpr == o.dpr && color == o.color && text == o.text && font == o.font; }
};
size_t qHash(const LabelKey &key, size_t seed = 0) {
    return qHashMulti(seed, key.text, key.font, key.color, key.dpr);
}
struct Label {
    QImage image;
    qreal ascent = 0;
    QSizeF size;   // logical
};
thread_local QHash<LabelKey, Label> labels;
constexpr int kLabelCacheLimit = 256;

const Label &labelFor(const QString &text, const QFont &font, const QColor &color, qreal dpr) {
    const LabelKey key{text, font.key(), color.rgba(), int(std::lround(dpr * 100))};
    if (const auto it = labels.constFind(key); it != labels.constEnd()) return *it;
    // A cache this size holds every readout and artboard label a canvas shows;
    // clearing wholesale keeps the policy obvious and the memory bounded.
    if (labels.size() >= kLabelCacheLimit) labels.clear();
    const QFontMetricsF metrics(font);
    Label label;
    label.ascent = metrics.ascent();
    label.size = QSizeF(metrics.horizontalAdvance(text) + 2, metrics.height() + 2);
    const QSize pixels(std::max(1, int(std::ceil(label.size.width() * dpr))), std::max(1, int(std::ceil(label.size.height() * dpr))));
    label.image = QImage(pixels, QImage::Format_ARGB32_Premultiplied);
    if (!label.image.isNull()) {
        label.image.setDevicePixelRatio(dpr);
        label.image.fill(Qt::transparent);
        QPainter painter(&label.image);
        painter.setFont(font);
        painter.setPen(color);
        painter.drawText(QPointF(1, label.ascent + 1), text);
    }
    return *labels.insert(key, label);
}
}

OverlayPainter::OverlayPainter(Painter &target) : m_target(target), m_exactStrokes(target.exactStrokes) {
    m_state.antialias = target.antialias();
    // Handles and guides keep QPainter's own strokes, pixel for pixel.
    m_target.exactStrokes = false;
}

OverlayPainter::~OverlayPainter() { m_target.exactStrokes = m_exactStrokes; }

void OverlayPainter::save() {
    m_stack.push_back(m_state);
    m_target.save();
}
void OverlayPainter::restore() {
    m_target.restore();
    if (m_stack.empty()) return;
    m_state = m_stack.back();
    m_stack.pop_back();
    m_target.setAntialias(m_state.antialias);
}
void OverlayPainter::setRenderHint(QPainter::RenderHint hint, bool on) {
    if (hint == QPainter::Antialiasing) { m_state.antialias = on; m_target.setAntialias(on); }
    else if (hint == QPainter::SmoothPixmapTransform) m_target.setSmoothImages(on);
}
void OverlayPainter::setPen(const QPen &pen) { m_state.pen = pen; }
void OverlayPainter::setBrush(const QBrush &brush) { m_state.brush = brush; }
void OverlayPainter::setOpacity(qreal opacity) { m_target.setOpacity(opacity); }
void OverlayPainter::translate(const QPointF &offset) { m_target.setTransform(QTransform::fromTranslate(offset.x(), offset.y()), true); }
void OverlayPainter::rotate(qreal degrees) {
    QTransform t; t.rotate(degrees);
    m_target.setTransform(t, true);
}
void OverlayPainter::setTransform(const QTransform &transform, bool combine) { m_target.setTransform(transform, combine); }

bool OverlayPainter::canRecordDrawing() const {
    return m_target.hasGpuSurfaces() && m_target.hasVectorRecording();
}
std::unique_ptr<PaintDrawing> OverlayPainter::recordDrawing(const QRectF &bounds,
        const std::function<void(OverlayPainter &)> &draw) {
    if (!canRecordDrawing()) return {};
    return m_target.recordDrawing(bounds, [&](Painter &target) {
        OverlayPainter painter(target); painter.m_state = m_state;
        painter.setRenderHint(QPainter::Antialiasing, m_state.antialias);
        draw(painter);
    });
}
bool OverlayPainter::drawDrawing(const PaintDrawing &drawing, const QRectF &bounds,
        const QPointF &offset, DrawingPhases &phases, bool approximate) {
    const qreal dpr=m_target.devicePixelRatio();
    if (!std::isfinite(offset.x()*dpr) || !std::isfinite(offset.y()*dpr)
        || std::abs(offset.x()*dpr)>1e8 || std::abs(offset.y()*dpr)>1e8) return false;
    // Preserve fractional coverage at display scales such as 5/3. Coarser
    // phase rounding can cross an antialiasing threshold on dashed curves.
    constexpr qint64 precision=1048576;
    const auto phase=[](qint64 value) { return (value%precision+precision)%precision; };
    const qint64 x=qRound64(offset.x()*dpr*precision), y=qRound64(offset.y()*dpr*precision);
    const qint64 fx=phase(x), fy=phase(y);
    const auto identity=(quint64(fx)<<32)|quint64(fy);
    static std::atomic<quint64> serial{0x4f564f0000000000ULL}, used{0};
    auto entry=phases.find(identity);
    if (entry==phases.end() && approximate && !phases.isEmpty()) {
        // Until the view settles, the latest image moved by the subpixel
        // difference stands in; drawing every outline at a new phase is the
        // expensive part of a repeated edit. The settled frame is exact.
        auto latest=phases.cbegin();
        for (auto it=phases.cbegin();it!=phases.cend();++it) if (it->second>latest->second) latest=it;
        const qint64 lx=qint64(latest.key()>>32), ly=qint64(latest.key()&0xffffffffu);
        m_target.save();
        const bool smooth=m_target.smoothImages(); m_target.setSmoothImages(true);
        m_target.setTransform(QTransform::fromTranslate(qreal(x-lx)/precision/dpr,qreal(y-ly)/precision/dpr),true);
        const bool drawn=m_target.drawCachedLayer(latest->first);
        m_target.setSmoothImages(smooth); m_target.restore();
        if (drawn) return true;
    }
    if (entry==phases.end()) {
        if (phases.size()>=8) {
            auto oldest=phases.begin();
            for(auto it=phases.begin();it!=phases.end();++it) if(it->second<oldest->second) oldest=it;
            m_target.dropCachedLayer(oldest->first); phases.erase(oldest);
        }
        entry=phases.insert(identity,{++serial,++used});
    } else entry->second=++used;
    const auto key=entry->first;
    const QPointF integerOffset(qreal((x-fx)/precision)/dpr,qreal((y-fy)/precision)/dpr);
    const auto replay=[&] {
        m_target.save(); m_target.setTransform(QTransform::fromTranslate(integerOffset.x(),integerOffset.y()),true);
        const bool drawn=m_target.drawCachedLayer(key); m_target.restore(); return drawn;
    };
    if (replay()) return true;
    // Keep outline phases in the same LRU as artwork pages, so frequently
    // reused pages cannot be displaced by a separate high-priority tile pool.
    const QRect pixels=QTransform::fromScale(dpr,dpr).mapRect(bounds.adjusted(-2,-2,2,2)).toAlignedRect();
    if (!pixels.isEmpty() && pixels.width()<=16384 && pixels.height()<=16384
        && qint64(pixels.width())*pixels.height()<=8*1024*1024) {
        try {
            const QPointF origin(qreal(pixels.x())/dpr,qreal(pixels.y())/dpr);
            auto surface=m_target.makeSurface(pixels.size(),dpr);
            {
                auto painter=surface->painter(); painter->vectorTiles=false;
                painter->setAntialias(m_state.antialias); painter->setSmoothImages(true);
                painter->setTransform(QTransform::fromTranslate(qreal(fx)/precision/dpr-origin.x(),
                    qreal(fy)/precision/dpr-origin.y()));
                if (!painter->drawDrawing(drawing,false)) return false;
            }
            m_target.cacheLayer(key,*surface,origin);
            if (replay()) return true;
        } catch (const std::exception &) {
            // A cache allocation is optional; the original GPU commands are
            // still usable when another layer owns the remaining frame budget.
        }
    }
    m_target.save();
    const auto restore=qScopeGuard([&]{m_target.restore();});
    QScopedValueRollback<bool> tiles(m_target.vectorTiles,false);
    m_target.setTransform(QTransform::fromTranslate(offset.x(),offset.y()),true);
    return m_target.drawDrawing(drawing,false);
}

void OverlayPainter::paint(const QPainterPath &path) {
    if (path.isEmpty()) return;
    if (m_state.brush.style() != Qt::NoBrush) m_target.fillPath(path, m_state.brush);
    if (m_state.pen.style() != Qt::NoPen) m_target.strokePath(path, resolved(m_state.pen));
}
void OverlayPainter::drawLine(const QPointF &a, const QPointF &b) {
    if (m_state.pen.style() == Qt::NoPen) return;
    QPainterPath path; path.moveTo(a); path.lineTo(b);
    m_target.strokePath(path, resolved(m_state.pen));
}
void OverlayPainter::drawPath(const QPainterPath &path) { paint(path); }
void OverlayPainter::drawRect(const QRectF &rect) {
    if (m_target.tryDrawRect(rect, m_state.brush, m_state.pen)) return;
    QPainterPath path; path.addRect(rect); paint(path);
}
void OverlayPainter::drawRoundedRect(const QRectF &rect, qreal xRadius, qreal yRadius) {
    QPainterPath path; path.addRoundedRect(rect, xRadius, yRadius); paint(path);
}
void OverlayPainter::drawEllipse(const QRectF &rect) { QPainterPath path; path.addEllipse(rect); paint(path); }
void OverlayPainter::drawEllipse(const QPointF &center, qreal xRadius, qreal yRadius) {
    QPainterPath path; path.addEllipse(center, xRadius, yRadius); paint(path);
}
void OverlayPainter::drawPolygon(const QPolygonF &polygon) {
    if (polygon.isEmpty()) return;
    QPainterPath path; path.addPolygon(polygon); path.closeSubpath(); paint(path);
}
void OverlayPainter::fillMarks(const std::vector<Mark> &marks, const QBrush &first, const QBrush &second) {
    if (marks.empty()) return;
    if (m_target.tryFillMarks(marks, first, second)) return;
    for (const Mark &mark : marks) {
        QPainterPath path;
        if (mark.round) path.addEllipse(mark.box); else path.addRect(mark.box);
        m_target.fillPath(path, mark.second ? second : first);
    }
}
void OverlayPainter::strokeLines(const std::vector<QLineF> &lines) {
    if (lines.empty() || m_state.pen.style() == Qt::NoPen) return;
    const QPen pen = resolved(m_state.pen);
    if (m_target.tryStrokeLines(lines, pen)) return;
    QPainterPath path; int held = 0;
    for (const QLineF &line : lines) {
        path.moveTo(line.p1()); path.lineTo(line.p2());
        if (++held == 1024) { m_target.strokePath(path, pen); path = QPainterPath(); held = 0; }
    }
    if (held) m_target.strokePath(path, pen);
}
qreal OverlayPainter::devicePixelRatio() const { return m_target.devicePixelRatio(); }
void OverlayPainter::fillRect(const QRectF &rect, const QBrush &brush) {
    QPainterPath path; path.addRect(rect); m_target.fillPath(path, brush);
}

void OverlayPainter::drawText(const QPointF &baseline, const QString &text) {
    if (text.isEmpty() || m_state.pen.style() == Qt::NoPen) return;
    const qreal dpr = m_target.devicePixelRatio();
    const Label &label = labelFor(text, m_state.font, m_state.pen.color(), dpr);
    if (label.image.isNull()) return;
    QPointF at(baseline.x() - 1, baseline.y() - label.ascent - 1);
    // Land the rasterized label on whole device pixels when nothing rotates or
    // scales it, so the glyphs stay as crisp as Qt drew them.
    const QTransform world = m_target.transform();
    if (world.type() <= QTransform::TxTranslate && dpr > 0) {
        const QPointF device = world.map(at) * dpr;
        const QPointF snapped(std::round(device.x()) / dpr, std::round(device.y()) / dpr);
        at += snapped - world.map(at);
    }
    m_target.drawImage(QRectF(at, label.size), label.image);
}
void OverlayPainter::drawText(const QRectF &rect, int flags, const QString &text) {
    if (text.isEmpty() || m_state.pen.style() == Qt::NoPen) return;
    const QFontMetricsF metrics(m_state.font);
    const qreal width = metrics.horizontalAdvance(text);
    qreal x = rect.left();
    if (flags & Qt::AlignHCenter) x = rect.center().x() - width / 2;
    else if (flags & Qt::AlignRight) x = rect.right() - width;
    qreal baseline = rect.top() + metrics.ascent();
    if (flags & Qt::AlignVCenter) baseline = rect.center().y() - metrics.height() / 2 + metrics.ascent();
    else if (flags & Qt::AlignBottom) baseline = rect.bottom() - metrics.descent();
    drawText(QPointF(x, baseline), text);
}

void OverlayPainter::clearTextCache() { labels.clear(); }
int OverlayPainter::textCacheSize() { return labels.size(); }
