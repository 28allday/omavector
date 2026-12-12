// Text layout: the Unicode story in TextData is shaped and
// laid out at render time — point text line by line, area text wrapped
// into its frame, text on a path glyph by glyph along the curve. Qt does
// the shaping (HarfBuzz underneath), so OpenType features and variable
// axes set on the QFont reach the glyphs.
#pragma once
#include "node.h"
#include <QList>
#include <QGlyphRun>
#include <QPainterPath>
#include <QPointF>
#include <QRectF>
#include <QString>

struct TextTabSpan {
    QString text;
    QPointF origin;
    int start = -1;       // displayed line index; -1 is a generated leader
};

struct TextLine {
    QString text;         // the characters on this line, after case transform
    QPointF origin;       // baseline start in the text's local space
    qreal width = 0;      // advance width of the line
    int start = 0;        // index of the first character in the story
    bool hardBreak = true;   // starts a paragraph (a '\n' in the story, or the first line)
    int end = -1;           // area text: original story boundary after this line
    QList<int> sourceIndices; // area text: original index of each displayed character
    bool discretionaryHyphen = false;
    QList<TextTabSpan> tabSpans; // positioned SVG fallback for tabs and leaders
};

// One formatted piece of the outline when the story has runs: the glyphs
// of a run segment, and the colour it asked for (invalid = the text's fill).
struct TextPiece {
    QPainterPath path;
    QColor color;
    QString pdfSource;
};

// A run of shaped glyphs as the font reports them, with where its origin
// sits in local space and the colour it takes (invalid = the base fill).
// A PDF writer draws these instead of outlines, so the font travels with
// the file and the text stays text.
// `glyphText` is what each glyph spells (its cluster's characters on the
// cluster's first glyph, "" on the rest): a shaped glyph (an Arabic letter
// form, a ligature) does not say so by itself.
struct TextGlyphRunPiece {
    QGlyphRun run;
    QPointF origin;
    QColor color;
    QStringList glyphText;
    QString pdfSource;
    // Maps the run's origin, positions and font outlines to local geometry,
    // before the independent legacy whole-layout glyphTransform.
    QTransform transform;
};

// One placed character: its story index, its outline box (local space,
// after any Touch Type transform) and its baseline origin.
struct TextGlyph {
    int index = -1;
    QRectF box;
    QPointF origin;
    // Text on a path: the character's frame (its centre on the curve, turned
    // to the tangent) and what it spells; empty for other text.
    QTransform frame;
    QString cluster;
};

struct TextLayoutResult {
    QList<TextLine> lines;
    QList<TextGlyph> glyphs;
    QPainterPath outline;     // glyph outlines, local space, ready to paint
    QList<TextGlyphRunPiece> glyphRuns;   // the same glyphs as font runs, when every line could give them
    QTransform glyphTransform; // text scaling applied when drawing the unscaled font runs
    QPainterPath decorations; // underlines and strike-throughs alone (they are also in `outline`)
    QList<TextPiece> decorationPieces; // the same paths with their character ink
    bool embeddable = false;  // every glyph is in `glyphRuns`: a PDF may draw the text as text
    QList<TextPiece> pieces;  // empty unless the story has runs
    QRectF bounds;            // of the outline (plus the frame for area text)
    qreal ascent = 0, descent = 0, lineHeight = 0;
    bool overflow = false;    // area text: some of the story did not fit the frame
    int consumed = 0;         // story index after the last character that was placed (threading)
    QString unsupportedReason; // explicit refusal of an unsupported reference point layout
};

namespace TextLayout {
// Resolve a character colour override without reusing the base colour's
// retained channels. Imported run samples accompany their own preview.
Paint runPaint(const Paint &base, const QColor &color, const QString &source = {});
// Font availability changes invalidate both viewport and export-worker caches.
void clearCache();
// Editors can name a static face for a variable font's exact named instance.
// Intermediate/custom axes need outlines to avoid silent font substitution.
bool hasNamedFontInstance(const QFont &font);
// Empty for version-0 legacy text and admitted reference point layouts.
// Version 1 retains reference-em precision after all character scales reset.
// The model can retain other values; import/edit routes use this shared gate.
QString characterScaleProblem(const TextData &text);
// Touch Type: a run's dx/dy/glyphScale/
// glyphRotate move, scale and turn one character about its baseline origin.
bool hasTouch(const QVariantMap &props);
QTransform touchTransform(const QVariantMap &props, const QPointF &origin);
// `path` is the geometry an OnPath story follows, already in the text's
// local space (null for the other kinds).
// `storyStart` skips that many characters (a continuation frame).
// `wrapObstacles` are inflated obstacle outlines in the text's local space (Text Wrap).
TextLayoutResult layout(const TextData &t, const QPainterPath *path = nullptr, int storyStart = 0, const QList<QPainterPath> &wrapObstacles = {});
// Dictionary breaks only; an unavailable language leaves the word intact.
QString softHyphenated(const QString &word, const QString &language = QString());
// The story after text-transform.
QString displayText(const TextData &t);
qreal lineHeightFor(const TextData &t);
}
