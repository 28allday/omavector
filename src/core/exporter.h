// Raster, SVG and PDF export. Everything renders through the
// one SceneRenderer, so a PDF page, a PNG and the canvas agree.
#pragma once
#include <functional>
#include "document.h"
#include <QImage>
#include <QList>
#include <QRectF>
namespace PdfBlend { class Colors; }

namespace Exporter {
// Renders `area` (document space) at `scale`. Background transparent when
// `background` has zero alpha. Artboard fills are drawn unless
// `artboardBackgrounds` is false.
QImage renderArea(const Document &doc, const QRectF &area, qreal scale, const QColor &background, bool artboardBackgrounds = true);
// The largest picture an export may produce, the most flattened page pixels
// one PDF may hold, and the size above which a picture is rendered in strips.
// Each keeps the largest single block of memory under 2 GiB.
constexpr qint64 MaxOutputPixels = 192LL * 1024 * 1024, MaxPdfPixels = 128LL * 1024 * 1024, StripPixels = 16LL * 1024 * 1024;
constexpr int MaxOutputSide = 32768;
// renderArea in strips: each strip is handed to `convert` in the working
// format and the converted strips are joined, so only one strip is held in
// the working format at a time. Null when memory runs out.
QImage renderStrips(const Document &doc, const QRectF &area, qreal scale, const QColor &background, bool artboardBackgrounds, qint64 stripPixels, const std::function<QImage(QImage)> &convert);
// renderArea, the output colour conversion (`from` → `to`) and `encodable`
// for the file `format`, in strips when large. Write it with writeEncodable.
QImage renderOutput(const Document &doc, const QRectF &area, qreal scale, const QColor &background, bool artboardBackgrounds, const QString &from, const QString &to, const QString &format, qint64 stripPixels = StripPixels);
// The pixels a picture file of `format` (png, jpg, …) stores for `img`, and
// the writer for them; writeImage is the two together.
QImage encodable(const QImage &img, const QString &format);
bool writeEncodable(const QImage &pixels, const QString &path, int quality, QString *error);
bool writeImage(const QImage &img, const QString &path, int quality, QString *error);
bool pdfNeedsRaster(const Document &doc);
bool pdfNeedsRaster(const Document &doc, const Node *from);   // that subtree only

// PDF: one page per rect, one document unit = one point. Opaque vector
// artwork stays vector; compositing/brushes use linear page pixels at `dpi`.
// `bleed` grows every page on all sides; crop marks sit outside the bleed.
struct PdfOptions {
    qreal dpi = 300;
    qreal bleed = 0;
    QList<qreal> pageBleeds;   // per page, when set: each artboard's own bleed
    bool embedFonts = true;    // text as text with the fonts subset into the file; false outlines every glyph
    bool pdfX4 = false;        // press output with embedded ICC and checked PDF/X-4 structure
    bool cmyk = false;         // DeviceCMYK through the press profile (PrintColor), named as the output intent
    bool cropMarks = false;
    // An Illustrator-compatible copy retains supported vectors and text; native
    // linear-light blend regions are baked with their backdrop. Incompatible
    // separations artwork is written as composite colour.
    bool editable = false;
    bool artboardBackgrounds = false;   // a whole-document page paints each artboard's own colour
    bool layers = true;        // layers as optional content, which Illustrator and Acrobat show as layers (not on the PDF/X-4 path)
    QString title;
    // Internal source profile for an AI copy or a retained-colour PDF.
    QByteArray documentProfile;
    // Retained CMYK copies preserve source groups and ICC samples without
    // imposing a press output intent. Explicit print exports keep their policy.
    bool nativeCmykGroups = false;
    bool nativeWholeDocument = true;
    // Internal temporary PDF, rendered in physical points before writeAi
    // packs its page coordinates into this UserUnit. Ordinary PDF stays 1.
    qreal nativePageScale = 1;
};
bool writePdf(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &pageBackgrounds, const QString &path, const PdfOptions &opt, QString *error);
// Empty means this copy can keep native Illustrator editing structure. The
// writer and export preview share this decision, including referenced artwork.
QString aiNativeFallbackReason(const Document &doc, const QList<QRectF> &pages, const PdfOptions &opt,
                               const QString &nativeColorSpace = {}, const QByteArray &nativeProfile = {});
// Shared native document geometry for AI and EPS editing programs.
QList<Artboard> aiNativeArtboards(const Document &doc, const QList<QRectF> &pages, bool wholeDocument = true);
QRectF aiNativeReferencePage(const Document &doc, const QList<Artboard> &boards);
QPointF aiNativeCanvasOrigin(const Document &doc, const QRectF &reference);
// Page tiling origin is independent of artwork and artboard coordinates.
bool aiNativePageOrigin(const Document &doc, QPointF *point);
// Document geometry is always in physical points. Native large-canvas files
// use reduced editing coordinates; their preserved origins use those units.
qreal aiNativeCanvasScale(const Document &doc);
// A value snapshot in native units, or null when no conversion is required.
// Its scale attribute is removed so the conversion cannot be applied twice.
std::unique_ptr<Document> aiNativeWorkingDocument(const Document &doc);
bool writeAi(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &pageBackgrounds, const QString &path, const PdfOptions &opt, QString *error);

// EPS (core/eps.cpp): one file per area, one document unit = one point,
// Illustrator-compatible printable PostScript. Supported artwork also carries
// a modern editing section for text stories and document structure.
// Solid fills, strokes, brush artwork, clips, outlined text and opaque images stay native. Gradients, transparency,
// blend modes, masks, patterns and raster effects become regions at `dpi`.
struct EpsOptions {
    qreal dpi = 300;
    QString title;
    bool artboardBackgrounds = true;
    // Plain text as Illustrator text objects (editable there; a Type 3 font
    // of the glyphs used draws it for PostScript); off = outlines.
    bool liveText = true;
    // The Illustrator 8 document's colour mode: 0 follows the artwork (CMYK
    // when its paints came from CMYK inks), 1 CMYK, 2 RGB.
    int colorMode = 0;
    // Internal Illustrator editing program, also embedded in modern EPS copies.
    bool nativeAi = false;
    qreal nativeCanvasScale = 1; // internal header value after coordinate conversion
    // Internal shared colour policy for a modern EPS's print/editing copies.
    QByteArray documentProfile;
    bool nativeWholeDocument = true;
    QList<Artboard> nativeArtboards;
    QList<QColor> nativeBackgrounds;
};
bool writeEps(const Document &doc, const QRectF &page, const QColor &background, const QString &path, const EpsOptions &opt, QString *error);
QString epsText(const Document &doc, const QRectF &page, const QColor &background, const EpsOptions &opt, int *flattened = nullptr);
// How many objects the flattener would rasterise (for the export checks).
int epsFlattenCount(const Document &doc);
// Named inks some of whose artwork the printable EPS paints in process colour.
QStringList epsProcessSpots(const Document &doc);
// Uses the native writer's actual flattening rules, including hidden artwork.
bool aiNativeNeedsFlatten(const Document &doc, const QRectF &page, const QByteArray &profile = {});
// Retained gradient channels are native-editable only when the EPS writer
// validates their exact tuples and the source matches the document model.
bool aiNativeGradientSourceSupported(const Paint &paint, bool cmykDocument,
                                    const PdfBlend::Colors *colors = nullptr, const QString &space = {});
bool aiNativeCmykDocument(const Document &doc);
QByteArray aiNativeCmykProfile(const Document &doc);
QByteArray aiNativeRgbProfile(const Document &doc);
bool aiNativeImageSourceSupported(const Node *, const PdfBlend::Colors &, const QString &space);

// SVG export bakes live brushes and Boolean results into portable artwork.
// Native Save/Save a Copy use SvgIo directly and retain their editable sources.
struct SvgOptions {
    QString outputPath;
    bool outlineText = false;
    bool minify = false;
    bool portableAppearance = true;
};
QString svgText(const Document &doc, const SvgOptions &opt, QString *error = nullptr);
// gzip (RFC 1952) for .svgz.
QByteArray gzip(const QByteArray &data, QString *error);
QByteArray gunzip(const QByteArray &data, QString *error);   // gzip or zlib-wrapped
}
