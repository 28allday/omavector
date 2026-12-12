// Turning page-description graphics (PDF, PostScript) into editable SVG.
// Interpreters draw into an SvgBuilder in the page's own y-up user space;
// the builder writes SVG text that the ordinary SVG reader then turns into
// paths, text, images, gradients, patterns and clips. Nothing is flattened.
#pragma once
#include <QByteArray>
#include <QColor>
#include <QList>
#include <QMap>
#include <QPainterPath>
#include <QPair>
#include <QString>
#include <QSet>
#include <QTransform>
#include <memory>
#include <vector>

struct MeshGradient;

class SvgBuilder {
public:
    struct Gradient {
        QString source;
        bool radial = false;
        QPointF p0, p1;              // axial ends, or radial centres (p0 = focus/start circle, p1 = end circle)
        qreal r0 = 0, r1 = 0;
        QTransform matrix;           // gradient space → the drawing space
        bool extendStart = false, extendEnd = false;
        QList<QPair<qreal, QColor>> stops;   // offset 0..1, colour
        bool encoded = false;   // interpolate in encoded sRGB, as Illustrator does (SVG color-interpolation)
    };
    struct Stroke {
        qreal width = 1;
        int cap = 0;                 // 0 butt, 1 round, 2 square
        int join = 0;                // 0 miter, 1 round, 2 bevel
        qreal miter = 10;
        QList<qreal> dash;
        qreal dashOffset = 0;
    };
    struct Font {
        QString family;
        int weight = 400;
        bool italic = false;
    };

    // Definitions; each returns the paint reference ("url(#id)") or the id.
    QString addGradient(const Gradient &g);
    QString addMesh(const MeshGradient &mesh);
    SvgBuilder child() { SvgBuilder b; b.m_prefix = nextId(QStringLiteral("scope")) + QLatin1Char('_'); b.m_pathPrecision=m_pathPrecision; return b; }
    void setPathPrecision(int precision) { m_pathPrecision=precision; }
    QString addClip(const QPainterPath &path, const QTransform &ctm, bool evenOdd = false);
    // A tiling pattern: `content` is a fragment drawn with another builder
    // (see fragment()); the cell is `cell` in pattern space and `matrix`
    // maps pattern space to the drawing space.
    QString addPattern(const QString &content, const QString &defs, const QRectF &cell, const QTransform &matrix);
    QString addMask(const SvgBuilder &content, const QRectF &region, bool alpha, qreal backdrop, const QList<qreal> &transfer, const QString &source = {});
    // A symbol: `content` drawn with a child builder in the symbol's own
    // space (see fragment()); instances place it with a transform.
    QString addSymbol(const QString &content, const QString &defs, const QString &name = {});
    void useSymbol(const QString &id, const QTransform &ctm, qreal alpha = 1, const QString &blend = {}, const QString &attributes = {});

    // Structure. Groups are lazy: an empty one leaves nothing behind.
    int beginGroup(const QString &name = {}, const QString &clip = {}, qreal opacity = 1, const QString &blend = {}, bool layer = false, bool visible = true, bool locked = false, const QString &mask = {}, bool isolated = false, const QString &attributes = {});
    void endGroup(int id = -1);
    // Native artwork groups may be named after closing, even when empty.
    void endGroup(int id, bool preserveEmpty);
    // A group that was opened before its name was known (Illustrator layers).
    void renameGroup(int id, const QString &name);
    // Also accepts a markPosition bookmark for a standalone instance.
    void groupAppearance(int id, qreal opacity, const QString &blend, const QString &pdfGroup = {});
    void groupClip(int id, const QString &clip);
    void groupMask(int id, const QString &mask);
    // A private-format record can name artwork after its drawing operators.
    int markArtwork();
    // Retain the last text's own bookmark (after a hidden path baseline).
    int markTextArtwork();
    // Apply a recovered uniform case only to a completed, plain text group.
    // The original strings stay editable; unexpected artwork rejects it.
    bool legacyTextUppercase(int group, int expectedRuns);
    // Object appearance surrounds, rather than replaces, character paint.
    void textAppearance(int id, qreal opacity, const QString &blend, const QString &pdfGroup = {});
    bool nameArtwork(int id, const QString &name);
    // Tablet samples belong to one completed path, never a containing group.
    bool pathTabletData(int id, int channel, const QByteArray &hex);
    // Stable bookmarks survive postfix names and nested group attributes.
    int markPosition();
    // Turn one child path into a live SVG clipping boundary and move its
    // visible paint outside their clipping scope. Native fill-only masks paint
    // below the content; stroke-only masks paint above it.
    bool linkClipArtwork(int group, int start, int end, bool evenOdd, bool paintBelow, bool splitPaint);
    void addSpot(const QString &name, const QColor &color) { m_spots.insert(name, color); }
    void addProcessColor(const QString &name, const QColor &color);
    void mergeColors(const SvgBuilder &child);
    void setDocumentMetadata(const QString &metadata) { m_documentMetadata = metadata; }
    void appendDocumentMetadata(const QString &metadata) { m_documentMetadata += metadata; }

    // Drawing. Paths are in their own user space with `ctm` mapping them to
    // the drawing space; `paint` is a colour name or a url() reference.
    void fillPath(const QPainterPath &path, const QTransform &ctm, const QString &paint, bool evenOdd, qreal alpha, const QString &blend = {}, const QString &print = {}, const QSet<int> &closedContours = {}, bool mergeStroke = false);
    void strokePath(const QPainterPath &path, const QTransform &ctm, const QString &paint, const Stroke &stroke, qreal alpha, const QString &blend = {}, const QString &print = {}, const QSet<int> &closedContours = {}, bool mergeFill = false);
    void fillStrokePath(const QPainterPath &path, const QTransform &ctm, const QString &fill, bool evenOdd, const QString &strokePaint, const Stroke &stroke, qreal alpha, const QString &blend = {}, const QString &attributes = {}, const QSet<int> &closedContours = {});
    // An image filling the unit square (y up: (0,0) bottom-left) under `unitToSpace`.
    void image(const QByteArray &data, const QString &mime, const QTransform &unitToSpace, qreal alpha, bool interpolate = true, const QString &source = {}, const QString &print = {}, const QString &blend = {});
    // A run of text. `matrix` maps text space (origin on the baseline,
    // one unit per user unit) to the drawing space; `size` is the font size.
    void text(const QString &s, const QTransform &matrix, qreal size, const Font &font, const QString &paint, qreal alpha, qreal letterSpacing = 0, const QString &print = {});
    // Area text: the story (paragraphs separated by '\n') laid out in a frame given in page space (y up); align = left|center|right|justify.
    void areaText(const QString &s, const QRectF &pageBox, qreal size, const Font &font, const QString &paint, const QString &align, qreal alpha, const QString &print = {});
    // One line whose stretches differ in font, size, colour or tracking: each
    // piece runs from its `start` to the next piece's, the first sets the
    // text's own style and the rest become <tspan>s that follow on.
    struct TextPiece { int start = 0; qreal size = 0; Font font; QString paint; qreal letterSpacing = 0; qreal baselineShift = 0; QString decoration; QString pdfSource; QMap<QString,int> features; };
    void text(const QString &s, const QTransform &matrix, const QList<TextPiece> &pieces, qreal alpha, const QString &print = {});
    void areaText(const QString &s, const QRectF &pageBox, const QList<TextPiece> &pieces, const QString &align, qreal alpha, const QString &attributes = {});
    void pathText(const QString &s, const QPainterPath &path, const QList<TextPiece> &pieces, qreal offset = 0, const QString &attributes = {});

    // The finished document: `box` is the visible page in drawing space
    // (y up); the output is box.width × box.height with y flipped for SVG.
    QString finish(const QRectF &box, const QString &title = {}, const QString &attributes = {}, qreal outputScale = 1) const;
    // The drawn content and definitions alone (for patterns and forms).
    QString fragment() const;
    QString defs() const { return m_defs; }
    void addDefinitions(const QString &xml) { m_defs+=xml; }
    bool isEmpty() const { return m_body.isEmpty(); }

    static QString objectAttributes(bool visible, bool locked);
    static QString number(qreal v);
    // Explicit close operators are not exposed by QPainterPath element iteration.
    // closedContours contains the final element index of each closed subpath.
    static QString pathData(const QPainterPath &p, int precision = 3, const QSet<int> &closedContours = {});
    static QString matrix(const QTransform &t);
    static QString colorName(const QColor &c);   // "#rrggbb"

private:
    struct Group { QString open; bool emitted = false; int id = 0; };
    void flushGroups();
    void groupAttributes(int id, const QString &attributes);
    QString nextId(const QString &prefix);
    QString m_defs, m_body, m_prefix;
    QPainterPath m_lastFillPath;
    QTransform m_lastFillTransform;
    qsizetype m_lastFillStart = -1, m_lastFillEnd = -1;
    int m_lastFillGroup = -1;
    std::vector<Group> m_groups;
    QMap<int, qsizetype> m_groupPositions;
    QMap<int, int> m_textAppearanceGroups;
    int m_ids = 0, m_groupId = 0;
    int m_pathPrecision = 3;
    QMap<QString, QColor> m_spots;
    QMap<QString, QColor> m_processColors;
    QHash<QString, QString> m_clipCache;
    qsizetype m_clipCacheChars = 0;
    QString m_documentMetadata;
};
