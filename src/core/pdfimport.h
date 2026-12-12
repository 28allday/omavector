// Native PDF (and PDF-based Illustrator .ai) reader: interprets a page's
// content streams with QPDF and rebuilds it as editable SVG — paths keep
// their fills, strokes, dashes and clips; text stays text with its font
// name, size and matrix; axial and radial shadings become gradients,
// tiling patterns become patterns, images are embedded as pixels.
#pragma once
#include "importreport.h"
#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QMap>
#include <QHash>
class QPDF;
class QPDFObjectHandle;
class PdfFontProgram;
class SvgBuilder;
class QSizeF;

namespace PdfImport {
// Recover unambiguous single-character glyph mappings from a Type0 PDF font.
// Ligatures and ambiguous alternate glyphs cannot define a Unicode cmap.
QMap<quint32,quint32> unicodeGlyphs(QPDFObjectHandle font, const PdfFontProgram &program);
// The pair spacing a PDF's own text shows for each embedded font, keyed by
// PostScript name without its subset tag. A pair is two single characters
// (UCS-4, first << 32 | second) and its value the extra advance in em: a TJ
// adjustment between them, or 0 for neighbours in one string. Illustrator's
// PDF copy writes kerning this way, which a subset font program has lost.
// Only text without character spacing (tracking) or horizontal scaling
// teaches pairs; spaces never form one; a pair seen with two different
// spacings is dropped.
QMap<QByteArray, QHash<quint64, qreal>> textKerning(QPDF &pdf);
// True for a PDF header (also what a modern .ai file starts with).
bool looksLikePdf(const QByteArray &head);
// Pages in the file, 0 with `error` set when it cannot be opened.
int pageCount(const QString &path, QString *error = nullptr);
// The page (1-based) as SVG text in points; empty with `error` set on failure.
QString toSvg(const QString &path, int page, QString *error = nullptr, ImportReport *report = nullptr);
QString toSvg(const QByteArray &pdf, int page, QString *error = nullptr, const QString &title = {}, ImportReport *report = nullptr);
// Import a single embedded PDF as a scoped, editable symbol in y-up space.
// Its visible page starts at (0,0); size includes PDF rotation and UserUnit.
QString toSymbol(const QByteArray &pdf, SvgBuilder &owner, QSizeF *size, QString *error = nullptr, ImportReport *report = nullptr);
// All pages, including blank ones, for standalone document opening. The PDF
// is parsed once; no converter executable or Adobe installation is used.
QStringList allPages(const QByteArray &pdf, QString *error = nullptr, const QString &title = {}, ImportReport *report = nullptr);
}
