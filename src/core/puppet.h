#pragma once
#include <QList>
#include <QMap>
#include <QPainterPath>
#include <QPointF>
#include <QString>

// Pin-controlled rigid moving least squares in the object's local space.
// Completed stages preserve the picture when pins are added or removed
// after posing. The source geometry is never baked by a pin edit.
struct PuppetWarp {
    static constexpr int MaxPins = 32;
    static constexpr int MaxStages = 16;
    struct Pin {
        QPointF rest, pos, home;
        qreal rotation = 0, depth = 0;
        bool operator==(const Pin &p) const {
            return rest == p.rest && pos == p.pos && home == p.home && rotation == p.rotation && depth == p.depth;
        }
    };
    using Stage = QList<Pin>;
    QList<Stage> stages;
    Stage pins;
    bool valid = true;
    bool isValid() const;
    bool isIdentity() const;
    QPointF map(const QPointF &point) const;
    qreal depthAt(const QPointF &point) const;
    QPointF inverse(const QPointF &point, bool *ok) const;
    QPainterPath mapPath(const QPainterPath &path) const;
    bool addPin(const QPointF &position);
    bool removePin(int index);
    void reset();
    QMap<QString, qreal> parameters() const;
    static PuppetWarp fromParameters(const QMap<QString, qreal> &params);
    static bool finitePoint(const QPointF &p);

  private:
    bool freeze();
};
