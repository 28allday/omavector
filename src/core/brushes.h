// Brushes: a symbol painted along a path (pattern, scatter
// and art brush types). The symbol's content is prepared as
// styled paths or hierarchical artwork, then scattered as copies,
// stretched over the path (art) or repeated tile by tile (pattern), the last two bent so
// the artwork's x runs along the path and its y sits across it. The same
// pieces feed the renderer and Expand Brush.
#pragma once
#include "document.h"
#include <QList>
#include <QPainterPath>
#include <functional>

struct BrushPiece {
    QPainterPath path;     // in the brushed node's local space
    Paint paint;
    qreal opacity = 1;
    QString blend;
    QString name;
    // Complex artwork retains its grouping. Bent artwork contains paths
    // and embedded samples for paints/coverage that need nonlinear pixels.
    std::shared_ptr<Node> artwork;
    QMap<QString, ClipDef> clips; // detached, bent vector coverage for this tile
    QMap<QString, PatternDef> patterns; // colourized tiles, shared by scatter copies
};

namespace Brushes {
// A source symbol and the definitions it references, cloned under fresh
// ids. Used by library transfers; the caller commits the maps together.
struct Artwork {
    QString symbol;
    QMap<QString, SymbolDef> symbols;
    QMap<QString, PatternDef> patterns;
    QMap<QString, ClipDef> clips;
};
Artwork copyArtwork(const Document &source, const QString &symbol, const std::function<QString(const QString &)> &nextId);
// Canonical SVG for comparing complete presets across remapped documents.
QString presetSignature(const Document &doc, const BrushSpec &brush);
bool kindValid(const QString &kind);
inline bool isProcedural(const QString &kind) { return kind == QLatin1String("bristle"); }
inline bool available(const BrushSpec &brush, const Document &doc) {
    return brush.isValid() && (isProcedural(brush.kind) || doc.symbols.contains(brush.symbol));
}
// The artwork a brushed node paints, in its own local space (empty when the
// node has no brush, the symbol is missing or the path has no length).
QList<BrushPiece> pieces(const Node *n, const Document &doc, qreal deviceScale = 1);
QRectF bounds(const Node *n, const Document &doc);
bool hasRasterArtwork(const Node *n, const Document &doc);
// Detached artwork and any definitions needed to keep its original
// paint/coverage coordinates. The caller commits the definitions with the
// replacement nodes in one undo step. Raster artwork is handled by the caller.
struct Expansion {
    std::vector<std::unique_ptr<Node>> nodes;
    QMap<QString, ClipDef> clips;
    QMap<QString, PatternDef> patterns;
};
Expansion expand(const Node *n, const Document &doc, const std::function<QString(const QString &)> &nextId);
void clearCache();
// Expanding a brush is the expensive part of drawing one, and editing the
// route it follows makes the cached expansion stale. These count the misses
// and their cost so a frame can say whether it paid for one.
// Bumped whenever cached pieces are dropped, since their nodes are freed and
// new ones can land on the same addresses.
quint64 cacheGeneration();
struct Work { quint64 expansions = 0, hits = 0; double milliseconds = 0; };
Work work();
void resetWork();
}
