#pragma once
#include <QColor>
#include <QImage>
#include <QList>
#include <QPointF>
#include <QTransform>
#include <array>

// Scattered colour points in paint space. The renderer converts colours to
// the working space before interpolation; Paint supplies units/transform.
struct FreeformGradient {
    static constexpr int MaxPoints = 64;
    struct Point {
        QPointF pos;
        QColor color = Qt::white;
        qreal spread = 1;
        bool operator==(const Point &p) const { return pos == p.pos && color == p.color && spread == p.spread; }
    };
    QList<Point> points;
    struct Line {
        int a = 0, b = 0;
        bool operator==(const Line &l) const { return a == l.a && b == l.b; }
    };
    QList<Line> lines; // connected colour segments; isolated points still contribute
    static constexpr int MaxLines = 64;
    bool isValid() const;
    std::array<float, 4> sample(QPointF pos) const; // premultiplied: no transparent-point colour fringes
    QColor colorAt(QPointF pos) const;
    void render(QImage &image, const QTransform &toImage) const;
    QString toJson() const;
    static FreeformGradient fromJson(const QString &json);
    QString fingerprint() const;
    bool operator==(const FreeformGradient &g) const { return points == g.points && lines == g.lines; }
    bool operator!=(const FreeformGradient &g) const { return !(*this == g); }
};
