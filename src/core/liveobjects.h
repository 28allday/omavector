#pragma once
#include "node.h"
#include <QList>
#include <QMap>
#include <QPainterPath>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <QTransform>
#include <array>
#include <memory>
#include <vector>

struct PathData;
struct RepeatSpec;
struct BlendSpec;
class Node;
class Document;

struct LiveCornerHandle {
    int sub = -1;       // -1 for Rect corners (idx = 0..3: TL, TR, BR, BL)
    int idx = 0;        // anchor index in subpath, or 0..3 for Rect
    QPointF vertex;     // local coordinates of the sharp corner
    QPointF bisector;   // unit vector pointing inward along the angle bisector
    qreal radius = 0;
    qreal maxRadius = 0;
    qreal halfAngle = 0; // radians, 0..pi/2
    QString style;      // "", "round", "inverted", "chamfer"
};

namespace LiveCorners {
// Build a QPainterPath with per-anchor round / inverted-round / chamfer corners.
QPainterPath applyToPath(const PathData &path, QList<bool> *closedContours = nullptr, QStringList *contourNames = nullptr);
// Build a QPainterPath for a Rect with per-corner radii [TL, TR, BR, BL] and style.
QPainterPath applyToRect(const QRectF &rect, const std::array<qreal, 4> &radii, const QString &style);
// Enumerate editable corner handles in node-local coordinates for a Path or Rect.
QList<LiveCornerHandle> handlesFor(const Node *node);
// Encode / decode Rect per-corner attribute ("tl,tr,br,bl[:style]").
QString encodeRectCorners(const std::array<qreal, 4> &radii, const QString &style);
bool decodeRectCorners(const QString &text, std::array<qreal, 4> &radii, QString &style);
// Cycle style: round -> inverted -> chamfer -> round.
QString nextStyle(const QString &style);
} // namespace LiveCorners

namespace LiveRepeat {
QRectF sourceBounds(const Node *group);
// Nested repeats multiply. A repeat whose copies would take the running
// total along its chain of repeat ancestors past this draws its source only.
constexpr int kInstanceBudget = 20000;
// The copies this group asks for on its own, before the budget.
int instanceCount(const Node *group);
QList<QTransform> transforms(const Node *group, const QRectF *precomputedSourceBounds = nullptr);
// Half-plane clip path in group local space for mirror clipHalf mode.
QPainterPath mirrorClipPath(const Node *group, const QRectF &sourceBounds);
QPointF mirrorAxisPoint(const Node *group, const QRectF &sourceBounds);
// Materialize all repeated copies into concrete cloned child nodes. A mirror
// that clips its half needs a clip definition: it is added to `clips` (the
// caller stores the map) and each copy becomes a group that refers to it.
std::vector<std::unique_ptr<Node>> expandChildren(const Node *group, Document *doc, QMap<QString, ClipDef> *clips = nullptr);
QString encode(const RepeatSpec &spec);
bool decode(const QString &text, RepeatSpec &spec);
} // namespace LiveRepeat

struct LiveBlendCache {
    quint64 key = 0;
    QList<NodeProps> keyProps;   // the key shapes the copies were built from
    std::shared_ptr<Node> generated;
};

namespace LiveBlend {
// Build or return cached concrete Group containing endpoints + interpolated step nodes in group local space.
std::shared_ptr<Node> generated(const Node *group);
// Materialize blend endpoints + steps as standalone child nodes (with fresh IDs).
std::vector<std::unique_ptr<Node>> expandChildren(const Node *group, Document *doc);
QString encode(const BlendSpec &spec);
bool decode(const QString &text, BlendSpec &spec);
} // namespace LiveBlend

// Writers that walk the tree themselves see only what a live object stores.
namespace LiveObjects {
// Replace a Live Blend's or Live Repeat's children with its concrete copies
// and clear the live state. `above` is the number of copies the enclosing
// repeats have already made; the result is how many this repeat added (1 when
// it is not a repeat or went over LiveRepeat::kInstanceBudget).
qint64 materialise(Node *node, Document &doc, qint64 above = 1);
// Remove every path guide. One that still carries text stays as a hidden,
// ordinary path so the text keeps its baseline.
void dropGuides(Document &doc);
// True when the page tree or a symbol holds a Live Repeat, Live Blend or path guide.
bool needsExpansion(const Document &doc);
// A private copy with those materialised and the guides gone. Null when the
// document cannot be copied.
std::unique_ptr<Document> expandedCopy(const Document &doc);
} // namespace LiveObjects
