#pragma once
#include "exporter.h"
#include "painter.h"
#include <QHash>
#include <QRawFont>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageObjectHelper.hh>

namespace PrintPdf {
// The press path writes named Separation spaces and per-paint overprint.
// These are ink instructions; the ordinary canvas is an RGB preview.
bool needed(const Document &doc, bool layers = true);
bool hasSourceGradients(const Document &doc, bool layers = true);
QStringList preflight(const Document &doc, const QByteArray &documentProfile = {}, bool layers = true);
// Self-contained ordinary-colour effects can become local CMYK images while
// the remaining vector artwork keeps its source inks and overprint.
bool hasProcessRaster(const Document &doc, bool layers = true);
// Uniform spot coverage and self-contained mixed-ink effects retain ink planes.
bool hasSpotRaster(const Document &doc, bool layers = true);
bool write(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &backgrounds, const QString &path,
           const Exporter::PdfOptions &options, QString *error);
// Composite RGB vector writer. Editable copies use encoded paints for Adobe's
// importer; native linear-light transparency is baked with its backdrop at
// options.dpi. Ordinary PDF uses the original linear blending representation.
bool writeComposite(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &backgrounds, const QString &path,
                    const Exporter::PdfOptions &options, QString *error);
bool writePages(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &backgrounds, const QString &path,
                const Exporter::PdfOptions &options, bool composite, QString *error);
// Opaque vector RGB copies retain supported Separation/DeviceN paints.
// Include hidden layers in eligibility when exporting optional content.
QByteArray nativeRgbProfile(const Document &, bool layers = true);
bool nativeRgbSupported(const Document &, bool layers = true, const QByteArray &documentProfile = {});
// An opaque copy made entirely of retained ink resources can keep an
// unprofiled CMYK page unprofiled. Converted/authored paints carry their own
// colour space and do not use this route.
bool unprofiledCmykCopySupported(const Document &, bool layers = true);
bool writeNativeRgb(const Document &, const QList<QRectF> &, const QList<QColor> &,
                    const QString &, const Exporter::PdfOptions &, QString *);
bool writePagesWithInks(const Document &, const QList<QRectF> &, const QList<QColor> &,
                        const QString &, const Exporter::PdfOptions &, bool, QString *, bool);
QStringList validate(const QString &path, bool pdfX4);
// Qt's PDF writer reduces each font to the glyphs drawn but names it as the
// whole font: gives every such subset its six-letter tag. `fonts` are the
// faces that were drawn (one embedded whole keeps its plain name).
void tagSubsetFonts(QPDF &pdf, const QList<QRawFont> &fonts);
// The face's PostScript name (name table id 6), as other applications look it up.
QByteArray fontPostScriptName(const QRawFont &font);
// Qt's writer draws each glyph run as one text block, in drawing order: gives
// run i's glyphs their ActualText (glyphRunActualText) where runs[i] has it.
// A page whose text blocks do not match the runs one to one is left as it is.
// Characters a font's own map cannot name, by font resource name and CID.
using GlyphCharacters = QHash<QString, QHash<int, QString>>;
// Marks the runs' text in the page. With `characters`, one-glyph characters
// are collected there for mapGlyphCharacters instead of becoming spans;
// without, the page's fonts are mapped at once.
void addActualText(QPDFPageObjectHelper &page, const QList<GlyphRunText> &runs, GlyphCharacters *characters = nullptr);
void mapGlyphCharacters(QPDFPageObjectHelper &page, const GlyphCharacters &characters);
// Normalize Qt-generated horizontal text for editors: real space mappings and
// one positioned TJ show per line instead of one independent show per glyph.
void prepareEditableText(QPDFPageObjectHelper &page);
struct Plate {
    QString name;
    QByteArray tiff;
};
// Ghostscript's RIP provides an independent separation proof of the actual
// output PDF. Runs inside the cancellable export worker.
QList<Plate> separations(const QString &pdfPath, qreal dpi, QString *error);
} // namespace PrintPdf
