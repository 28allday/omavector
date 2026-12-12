#pragma once
#include <QPainterPath>
#include <QPointF>
#include <QTransform>

// Coordinates on a plane are measured at the front origin. Positive depth
// recedes toward a vanishing point; homogeneous division gives uniform
// world-space spacing, including on the ground shared by the two walls.
struct PerspectiveGrid {
    bool twoPoint = true, drawing = true;
    int plane = 0; // two point: left/right/ground; one point: front/side/ground
    QPointF origin = {400, 550};
    qreal horizon = 200, left = -100, right = 900;
    bool valid() const;
    QTransform transform(int which = -1) const;
    bool project(const QPointF &point, QPointF *result, int which = -1) const;
    bool unproject(const QPointF &point, QPointF *result, int which = -1) const;
    QPointF snap(const QPointF &point, qreal spacing) const;
    QPainterPath projectPath(const QPainterPath &path) const;
    bool operator==(const PerspectiveGrid &o) const {
        return twoPoint == o.twoPoint && drawing == o.drawing && plane == o.plane && origin == o.origin && horizon == o.horizon && left == o.left && right == o.right;
    }
};
