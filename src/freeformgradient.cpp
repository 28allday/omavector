#include "backend.h"
#include "macrorecorder.h"
#include <algorithm>
#include <cmath>

QString Backend::freeformTarget() const {
    if (currentPaintFor(m_freeformTarget).isFreeform())
        return m_freeformTarget;
    if (currentPaintFor(QStringLiteral("fill")).isFreeform())
        return QStringLiteral("fill");
    if (currentPaintFor(QStringLiteral("stroke")).isFreeform())
        return QStringLiteral("stroke");
    return m_freeformTarget;
}
bool Backend::freeformActive() const {
    return currentPaintFor(freeformTarget()).isFreeform();
}
int Backend::selectedFreeformPoint() const {
    const Paint p = currentPaintFor(freeformTarget());
    return std::clamp(m_selectedFreeform, 0, std::max(0, int(p.freeform.points.size()) - 1));
}
void Backend::setSelectedFreeformPoint(int index) {
    index = std::clamp(index, 0, FreeformGradient::MaxPoints - 1);
    if (index == m_selectedFreeform)
        return;
    m_selectedFreeform = index;
    emit appearanceChanged();
    emit sceneChanged();
}
void Backend::editFreeform(const QString &target) {
    m_freeformTarget = target;
    setTool(QStringLiteral("gradient"));
    emit appearanceChanged();
    emit sceneChanged();
    setStatus(tr("Freeform gradient: click to add; drag to move; Shift+click connects points; Alt+click removes"));
}
void Backend::makeFreeform(const QString &target) {
    CommandScope recording(this, QStringLiteral("makeFreeform"), {target});
    mutatePaint(
        target,
        [&](Paint &p) {
            if (p.isFreeform())
                return;
            const QColor base = p.kind == Paint::None ? QColor(QStringLiteral("#548BD4")) : p.representative();
            QColor a = base, b = base.lighter(145), c = base.darker(145);
            if (p.isGradient() && !p.stops.isEmpty()) {
                a = p.stops.first().color;
                b = p.stops.last().color;
                c = p.stops[p.stops.size() / 2].color;
            }
            const qreal opacity = p.kind == Paint::None ? 1 : p.opacity;
            p = Paint();
            p.kind = Paint::Freeform;
            p.opacity = opacity;
            p.freeform.points = {{{.2, .2}, a, 1}, {{.8, .25}, b, 1}, {{.5, .8}, c, 1}};
        },
        tr("Freeform Gradient"));
    m_selectedFreeform = 0;
    editFreeform(target);
}
void Backend::addFreeformPoint(const QString &target, qreal x, qreal y) {
    CommandScope recording(this, QStringLiteral("addFreeformPoint"), {target, x, y});
    if (!std::isfinite(x) || !std::isfinite(y) || std::abs(x) > 1e6 || std::abs(y) > 1e6)
        return;
    const Paint original = currentPaintFor(target);
    if (!original.isFreeform() || !original.freeform.isValid())
        return;
    if (original.freeform.points.size() >= FreeformGradient::MaxPoints) {
        setStatus(tr("A freeform gradient can contain up to 64 colour points"));
        return;
    }
    const QColor color =
        original.freeform.points[std::clamp(m_selectedFreeform, 0, int(original.freeform.points.size()) - 1)].color;
    mutatePaint(
        target,
        [&](Paint &p) {
            if (p.isFreeform() && p.freeform.isValid() && p.freeform.points.size() < FreeformGradient::MaxPoints) {
                const int from = std::clamp(m_selectedFreeform, 0, int(p.freeform.points.size()) - 1);
                p.freeform.points << FreeformGradient::Point{{x, y}, color, 1};
                if (m_freeformLineMode && p.freeform.lines.size() < FreeformGradient::MaxLines)
                    p.freeform.lines << FreeformGradient::Line{from, int(p.freeform.points.size()) - 1};
                p.ref.clear();
            }
        },
        tr("Add Freeform Point"));
    m_freeformTarget = target;
    m_selectedFreeform = original.freeform.points.size();
    emit appearanceChanged();
    emit sceneChanged();
}
void Backend::removeFreeformPoint(const QString &target, int index) {
    CommandScope recording(this, QStringLiteral("removeFreeformPoint"), {target, index});
    mutatePaint(
        target,
        [&](Paint &p) {
            if (p.isFreeform() && p.freeform.points.size() > 1 && index >= 0 && index < p.freeform.points.size()) {
                p.freeform.points.removeAt(index);
                p.freeform.lines.removeIf([&](const auto &l) { return l.a == index || l.b == index; });
                for (auto &l : p.freeform.lines) {
                    if (l.a > index)
                        --l.a;
                    if (l.b > index)
                        --l.b;
                }
                p.ref.clear();
            }
        },
        tr("Remove Freeform Point"));
    m_selectedFreeform = std::max(0, index - 1);
    emit appearanceChanged();
    emit sceneChanged();
}
void Backend::connectFreeformPoints(const QString &target, int a, int b) {
    CommandScope recording(this, QStringLiteral("connectFreeformPoints"), {target, a, b});
    mutatePaint(
        target,
        [&](Paint &p) {
            if (!p.isFreeform() || !p.freeform.isValid() || a < 0 || b < 0 || a == b || a >= p.freeform.points.size() ||
                b >= p.freeform.points.size() || p.freeform.lines.size() >= FreeformGradient::MaxLines)
                return;
            for (const auto &l : p.freeform.lines)
                if ((l.a == a && l.b == b) || (l.a == b && l.b == a))
                    return;
            p.freeform.lines << FreeformGradient::Line{a, b};
            p.ref.clear();
        },
        tr("Connect Freeform Points"));
}
void Backend::disconnectFreeformPoint(const QString &target, int index) {
    CommandScope recording(this, QStringLiteral("disconnectFreeformPoint"), {target, index});
    mutatePaint(
        target,
        [&](Paint &p) {
            if (p.isFreeform() &&
                p.freeform.lines.removeIf([&](const auto &l) { return l.a == index || l.b == index; }))
                p.ref.clear();
        },
        tr("Disconnect Freeform Point"));
}
void Backend::setFreeformPointPosition(const QString &target, int index, qreal x, qreal y) {
    CommandScope recording(this, QStringLiteral("setFreeformPointPosition"), {target, index, x, y});
    if (!std::isfinite(x) || !std::isfinite(y) || std::abs(x) > 1e6 || std::abs(y) > 1e6)
        return;
    mutatePaint(
        target,
        [&](Paint &p) {
            if (p.isFreeform() && index >= 0 && index < p.freeform.points.size() &&
                p.freeform.points[index].pos != QPointF(x, y)) {
                p.freeform.points[index].pos = {x, y};
                p.ref.clear();
            }
        },
        tr("Move Freeform Point"));
}
void Backend::setFreeformPointColor(const QString &target, int index, const QColor &color, bool keepAlpha) {
    CommandScope recording(this, QStringLiteral("setFreeformPointColor"), {target, index, color, keepAlpha});
    if (!color.isValid())
        return;
    mutatePaint(
        target,
        [&](Paint &p) {
            if (p.isFreeform() && index >= 0 && index < p.freeform.points.size()) {
                QColor c = color;
                if (keepAlpha)
                    c.setAlphaF(p.freeform.points[index].color.alphaF());
                if (c != p.freeform.points[index].color) {
                    p.freeform.points[index].color = c;
                    p.ref.clear();
                }
            }
        },
        tr("Freeform Point Colour"));
}
void Backend::setFreeformPointSpread(const QString &target, int index, qreal spread) {
    CommandScope recording(this, QStringLiteral("setFreeformPointSpread"), {target, index, spread});
    if (!std::isfinite(spread))
        return;
    spread = std::clamp(spread, qreal(.05), qreal(4));
    mutatePaint(
        target,
        [&](Paint &p) {
            if (p.isFreeform() && index >= 0 && index < p.freeform.points.size() &&
                p.freeform.points[index].spread != spread) {
                p.freeform.points[index].spread = spread;
                p.ref.clear();
            }
        },
        tr("Freeform Point Spread"));
}
