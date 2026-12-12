// Live Paint's planar faces. Source numbers are local to a group, so copies
// and symbols need no document-wide reference remapping.
#pragma once
#include <QList>
#include <QPainterPath>
#include <QString>
class Node;
namespace LivePaint {
struct Source { int key = 0; QPainterPath path; };
struct Face { QPainterPath path; QString key; QList<int> sources; };
struct PaintEdge { QPainterPath path; QString key; int source=0; qreal start=0,end=0; };
struct Result { QList<Face> faces; QString error; QList<PaintEdge> edges; };
Result build(const QList<Source> &sources, qreal gap = 0);
const Result &regions(const Node *group);
const Node *owner(const Node *group, const Face &face);
QPainterPath facePath(const Node *face);
const Node *edgeOwner(const Node *group, const PaintEdge &edge);
QPainterPath boundaryPath(const Node *source);
}
struct LivePaintCache {
    QList<LivePaint::Source> sources;
    qreal gap = -1;
    LivePaint::Result result;
};
