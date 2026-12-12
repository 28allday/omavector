// Native Illustrator text models. Complete defaults and independent UndoFree
// resources remain intact; editable frames are allocated from document nodes.
#pragma once
#include <QPointF>
#include <QRectF>
#include <QStringList>
#include <QTransform>
#include <array>
#include <memory>

class Node;
class Document;
namespace PdfBlend { class Colors; }
namespace AiText {
// Each native Boolean field is a separate switch. Adobe couples both tags for discretionary ligatures and
// swashes; a single native switch cannot encode contradictory tag values.
struct OpenTypeFlag {
    const char *field;
    const char *tag;
    const char *pairedTag;
    int defaultValue;
};
inline constexpr std::array<OpenTypeFlag, 10> openTypeFlags{{
    {"18", "liga", "", 1}, {"19", "dlig", "hlig", 0},
    {"20", "clig", "", 1}, {"23", "frac", "", 0},
    {"24", "ordn", "", 0}, {"25", "swsh", "cswh", 0},
    {"26", "titl", "", 0}, {"27", "calt", "", 1},
    {"28", "salt", "", 0}, {"29", "ornm", "", 0}
}};
// Illustrator spaces type on a curve as if measured along a line raised
// this share of the font's cap height (TextData::pathSpacing), at any size. The
// stored Spacing value (/4) is separate from it.
inline constexpr double pathSpacingCapHeight = 0.2405;
// Check retained document resources even when no visible text is exported.
// Empty means the inventory and its document-wide text constraints are safe.
QString documentFallbackReason(const Document &document);
// Empty means this node can be represented without discarding text properties.
QString fallbackReason(const Node &node, const Document &document, bool cmyk,
                       const PdfBlend::Colors *colors = nullptr, const QString &space = {});
class Writer {
public:
    Writer();
    ~Writer();
    Writer(const Writer &) = delete;
    Writer &operator=(const Writer &) = delete;
    // Preserve the document inventory, including unused paragraph resources,
    // before allocating any story-local references.
    void prepare(const Document &document);
    // world includes the node's transform, in document coordinates. A failure
    // throws before the enclosing QSaveFile can publish a partial export.
    QString add(const Node &node, const Document &document, const QTransform &world,
                const QRectF &page, const QPointF &rulerOrigin,
                const PdfBlend::Colors *colors = nullptr, const QString &space = {});
    QString setup(const QPointF &rulerOrigin) const;
    QStringList fonts() const;
private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
}
