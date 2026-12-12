#include "color/colorpipeline.h"
#include "exporter.h"
#include "aitext.h"
#include "liveobjects.h"
#include "renderer.h"
#include "printcolor.h"
#include "printpdf.h"
#include "aiprivate.h"
#include "pdfblend.h"
#include "effects.h"
#include "textlayout.h"
#include "svgio.h"
#include "brushes.h"
#include "geometry.h"
#include "svgfilters.h"
#include "documentsnapshot.h"
#include "readbudget.h"
#include "pngimage.h"
#include <QDebug>
#include <QSemaphore>
#include <QThread>
#include <QThreadPool>
#include <algorithm>
#include <memory>
#include <QFileInfo>
#include <QImageWriter>
#include <QMarginsF>
#include <QPageLayout>
#include <QPageSize>
#include <QPdfWriter>
#include <QBuffer>
#include <QSaveFile>
#include <QTemporaryFile>
#include <QDateTime>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFWriter.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <set>
#include <functional>
#include <QRegularExpression>
#include <QJsonDocument>
#include <QJsonObject>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>
#include <zlib.h>
#include <cmath>
#include <cstring>

QImage Exporter::renderArea(const Document &doc, const QRectF &area, qreal scale, const QColor &background, bool artboardBackgrounds) {
    const int w = std::max(1, int(std::lround(area.width() * scale)));
    const int h = std::max(1, int(std::lround(area.height() * scale)));
    QImage img(w, h, OmaColor::PaintFormat);
    img.fill(OmaColor::linearColor(background, doc.colorProfile));
    QPainter p(&img);
    RenderOptions opt;
    // The document is immutable for this synchronous render. Reuse its exact
    // bounds across component tiles, but never carry them into another export
    // after an edit. Dense imported groups otherwise repeat whole subtrees.
    SceneRenderer::BoundsCache bounds;
    bounds.reset(doc);opt.boundsCache=&bounds;
    opt.view = QTransform::fromScale(scale, scale);
    opt.view.translate(-area.x(), -area.y());
    opt.drawArtboards = artboardBackgrounds;
    opt.checkerboard = false;
    opt.baseDir = doc.resourceBaseDir();
    SceneRenderer::render(p, doc, opt);
    p.end();
    img.setColorSpace(OmaColor::iccSpace(OmaColor::linearSpace(doc.colorProfile)));
    return img;
}
QImage Exporter::renderOutput(const Document &doc, const QRectF &area, qreal scale, const QColor &background, bool artboardBackgrounds, const QString &from, const QString &to, const QString &format, qint64 stripPixels) {
    return renderStrips(doc, area, scale, background, artboardBackgrounds, stripPixels, [&](QImage working) { return working.isNull() ? working : encodable(OmaColor::output(working, from, to), format); });
}
QImage Exporter::renderStrips(const Document &doc, const QRectF &area, qreal scale, const QColor &background, bool artboardBackgrounds, qint64 stripPixels, const std::function<QImage(QImage)> &convert) {
    const int w = std::max(1, int(std::lround(area.width() * scale)));
    const int h = std::max(1, int(std::lround(area.height() * scale)));
    if (qint64(w) * h <= stripPixels) return convert(renderArea(doc, area, scale, background, artboardBackgrounds));
    const int rows = int(std::clamp<qint64>(stripPixels / w, 1, h));
    // The overlap grows with the scale, as an effect's reach does, up to the size of a strip.
    const int overlap = int(std::clamp<qint64>(qint64(std::ceil(160 * scale)), 64, std::max<qint64>(64, stripPixels / (2 * qint64(w)))));
    QImage out;
    for (int y = 0; y < h; y += rows) {
        const int n = std::min(rows, h - y);
        // Effects reach across a strip's edge: render some rows beyond it on
        // each side and keep only the strip's own.
        const int above = std::min(y, overlap), below = std::min(h - y - n, overlap);
        QImage padded = renderArea(doc, QRectF(area.x(), area.y() + (y - above) / scale, area.width(), (above + n + below) / scale), scale, background, artboardBackgrounds);
        if (padded.isNull() || padded.width() != w || padded.height() != above + n + below) return {};
        const QImage strip = convert(above || below ? padded.copy(0, above, w, n) : padded);
        padded = QImage();
        if (strip.isNull() || strip.width() != w || strip.height() != n) return {};
        if (out.isNull()) {
            out = QImage(w, h, strip.format());
            if (out.isNull()) return {};
            out.setColorSpace(strip.colorSpace());
        }
        if (strip.format() != out.format()) return {};
        const qsizetype line = std::min(strip.bytesPerLine(), out.bytesPerLine());
        for (int row = 0; row < n; ++row) std::memcpy(out.scanLine(y + row), strip.constScanLine(row), size_t(line));
    }
    return out;
}

bool Exporter::writeImage(const QImage &img, const QString &path, int quality, QString *error) {
    return writeEncodable(encodable(img, QFileInfo(path).suffix().toLower()), path, quality, error);
}
QImage Exporter::encodable(const QImage &img, const QString &fmt) {
    // Public callers may supply a linear working image or already encoded
    // output. Alpha is always flattened in linear light before JPEG encoding.
    QString sourceSpace = QStringLiteral("sRGB");
    for (const auto &space : OmaColor::workingSpaces()) {
        if (img.colorSpace() == OmaColor::iccSpace(space)) sourceSpace = space;
        if (img.colorSpace() == OmaColor::iccSpace(OmaColor::linearSpace(space))) sourceSpace = OmaColor::linearSpace(space);
    }
    const QString outputSpace = sourceSpace.startsWith(QLatin1String("Linear ")) ? sourceSpace.mid(7) : sourceSpace;
    QImage out = img;
    if (fmt == QLatin1String("jpg") || fmt == QLatin1String("jpeg")) {
        const auto linear = OmaColor::linearSpace(outputSpace);
        const QImage pixels = OmaColor::convert(img, sourceSpace, linear);
        QImage flat(img.size(), OmaColor::PaintFormat); flat.fill(Qt::white);
        { QPainter p(&flat); p.drawImage(0, 0, pixels); }
        out = OmaColor::output(flat, linear, outputSpace).convertToFormat(QImage::Format_RGB32);
    } else {
        out = (sourceSpace == outputSpace && img.format() == QImage::Format_RGBA32FPx4 && img.colorSpace() == OmaColor::iccSpace(outputSpace))
            ? img : OmaColor::output(img, sourceSpace, outputSpace);
        // PNG and TIFF keep 16 bits per channel; the others are 8-bit formats.
        if (fmt == QLatin1String("png") || fmt == QLatin1String("tif") || fmt == QLatin1String("tiff")) {
            if (out.format() == QImage::Format_RGBA32FPx4) {
                QImage converted(out.size(), QImage::Format_RGBA64);
                if (!converted.isNull()) {
                    converted.setColorSpace(out.colorSpace());
                    converted.setDevicePixelRatio(out.devicePixelRatio());
                    const int width = out.width(), height = out.height();
                    const uchar *const srcBase = out.constBits();
                    const qsizetype srcStride = out.bytesPerLine();
                    uchar *const dstBase = converted.bits();
                    const qsizetype dstStride = converted.bytesPerLine();
                    const auto quantize = [&](int y0, int y1) {
                        for (int y = y0; y < y1; ++y) {
                            const auto *src = reinterpret_cast<const float *>(srcBase + qsizetype(y) * srcStride);
                            auto *dst = reinterpret_cast<quint16 *>(dstBase + qsizetype(y) * dstStride);
                            for (int i = 0; i < width * 4; ++i) {
                                const float v = std::clamp(src[i], 0.f, 1.f);
                                dst[i] = quint16(v * 65535.f + 0.5f);
                            }
                        }
                    };
                    const qint64 area = qint64(width) * height;
                    const int workers = QThread::idealThreadCount() < 2 || area < 32 * 1024
                        ? 1 : std::min({std::clamp(QThread::idealThreadCount(), 1, 32), int(area / (16 * 1024)), height});
                    if (workers < 2) {
                        quantize(0, height);
                    } else {
                        static auto pool = [] {
                            auto p = std::make_unique<QThreadPool>();
                            p->setMaxThreadCount(std::clamp(QThread::idealThreadCount() - 1, 1, 31));
                            return p;
                        }();
                        QSemaphore done;
                        for (int b = 1; b < workers; ++b)
                            pool->start([&, b] { quantize(height * b / workers, height * (b + 1) / workers); done.release(); });
                        quantize(0, height / workers);
                        done.acquire(workers - 1);
                    }
                    out = std::move(converted);
                } else {
                    out = out.convertToFormat(QImage::Format_RGBA64);
                }
            } else if (out.format() != QImage::Format_RGBA64) {
                out = out.convertToFormat(QImage::Format_RGBA64);
            }
        } else {
            out = out.convertToFormat(QImage::Format_ARGB32);
        }
    }
    return out;
}
bool Exporter::writeEncodable(const QImage &out, const QString &path, int quality, QString *error) {
    if (out.isNull()) { if (error) *error = QStringLiteral("Not enough memory for this picture."); return false; }
    // Encode into a temporary file that replaces the destination only when
    // complete: a paused export kills its renderer mid-encode, and a resumed
    // one keeps whatever it finds staged.
    QSaveFile file(path);
    const QString fmt = QFileInfo(path).suffix().toLower();
    QImageWriter w(&file, fmt.toLatin1());
    if (quality >= 0) w.setQuality(quality);
    if (!file.open(QIODevice::WriteOnly)) { if (error) *error = file.errorString(); return false; }
    if (fmt == QLatin1String("png")) {
        const QByteArray bytes = fastPng(out, out.colorSpace().iccProfile(), false);
        if (!bytes.isEmpty()) {
            if (file.write(bytes) != bytes.size()) { if (error) *error = file.errorString(); return false; }
            if (!file.commit()) { if (error) *error = file.errorString(); return false; }
            return true;
        }
    }
    if (!w.write(out)) { if (error) *error = w.errorString(); return false; }
    if (!file.commit()) { if (error) *error = file.errorString(); return false; }
    return true;
}

// ── PDF ─────────────────────────────────────────────────────────────────


bool Exporter::pdfNeedsRaster(const Document &doc) { return pdfNeedsRaster(doc, doc.root()); }
bool Exporter::pdfNeedsRaster(const Document &doc, const Node *from) {
    auto paint = [](const Paint &p) {
        if (p.kind == Paint::None) return false;
        if (p.opacity < 1 || p.kind == Paint::Pattern || p.kind == Paint::Mesh || p.isFreeform()) return true;
        for (const auto &stop : p.stops) if (stop.color.alphaF() < 1) return true;
        return false;
    };
    QSet<const Node *> visited;
    std::function<bool(const Node *)> check = [&](const Node *n) {
        if (!n || !n->visible) return false;
        if (visited.contains(n)) return false;
        visited.insert(n);
        // A retained PDF group is itself no reason for pixels: isolated or not,
        // it looks the same as its children unless it knocks out (its own
        // opacity, blend and mask are checked below, its children in turn).
        if (n->extraAttrs.contains("omavector:pdf-group") || n->extraAttrs.contains("omavector:pdf-context")) {
            const QString encoded = n->extraAttrs.value("omavector:pdf-group", n->extraAttrs.value("omavector:pdf-context"));
            const auto meta = encoded.size() <= 4096 ? QJsonDocument::fromJson(QByteArray::fromBase64(encoded.toLatin1())).object() : QJsonObject();
            if (meta.isEmpty() || meta.value("knockout").toBool()) return true;
        }
        const auto &s = n->style;
        if (SvgFilters::forNode(n).active()) return true;
        if (n->brush.isValid() && s.stroke.paint.kind != Paint::None && s.stroke.width > 0) return true;
        for (const auto &override : n->overrides)
            if ((override.fill && paint(*override.fill)) || (override.stroke && paint(*override.stroke))) return true;
        if (n->type == NodeType::Image || !n->maskRef.isEmpty() || s.opacity < 1 || !s.blend.isEmpty() || Effects::anyRaster(s.effects) || paint(s.fill) || paint(s.stroke.paint) || Effects::anyRaster(s.fillEffects) || Effects::anyRaster(s.strokeEffects)) return true;
        for (const auto &e : s.extras) if (e.enabled && (paint(e.kind == AppearanceItem::Fill ? e.paint : e.stroke.paint) || !e.blend.isEmpty() || Effects::anyRaster(e.effects))) return true;
        if (n->type == NodeType::Text) for (const auto &run : n->textLayout().pieces) if (run.color.isValid() && run.color.alphaF() < 1) return true;
        if (n->type == NodeType::Use && check(doc.useTarget(n))) return true;
        for (const auto &child : n->children) if (check(child.get())) return true;
        return false;
    };
    return check(from);
}

bool Exporter::writePdf(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &pageBackgrounds, const QString &path, const PdfOptions &opt, QString *error) {
    if (pages.isEmpty()) { if (error) *error = QStringLiteral("nothing to put on a page"); return false; }
    const QString colorError = OmaColor::validate(doc.colorConfig, doc.colorProfile, doc.colorConfigHash);
    if (!colorError.isEmpty()) { if (error) *error = colorError; return false; }
    if (!std::isfinite(opt.dpi) || !std::isfinite(opt.bleed)) { if (error) *error = QStringLiteral("Invalid PDF resolution or bleed."); return false; }
    const bool layers=opt.layers && !opt.pdfX4;
    const bool press = PrintPdf::needed(doc,layers) || opt.pdfX4 || (!opt.documentProfile.isEmpty() && opt.documentProfile.mid(16,4)=="CMYK");
    // A normal copy of imported CMYK inks retains its authoring profile.
    // Selecting CMYK or PDF/X explicitly still requests the press condition.
    if (press && !opt.cmyk && !opt.pdfX4 && opt.documentProfile.isEmpty() && aiNativeCmykDocument(doc)) {
        PdfOptions retained = opt;
        // Untagged source inks must not acquire the default press condition
        // merely by saving a normal copy: aiNativeCmykProfile also supplies a
        // fallback press profile. Only original opaque ink resources
        // qualify here; converted paints and coloured backgrounds have
        // their own explicit source-space handling.
        const bool whiteBackgrounds=std::all_of(pageBackgrounds.cbegin(),pageBackgrounds.cend(),
            [](const QColor &color){return color==QColor(Qt::white);});
        if (!opt.artboardBackgrounds && whiteBackgrounds && PrintPdf::unprofiledCmykCopySupported(doc,opt.layers)) {
            retained.nativeCmykGroups = true;
            return PrintPdf::write(doc,pages,pageBackgrounds,path,retained,error);
        }
        retained.documentProfile = aiNativeCmykProfile(doc);
        if (!retained.documentProfile.isEmpty()) {
            retained.nativeCmykGroups = true;
            return writePdf(doc,pages,pageBackgrounds,path,retained,error);
        }
    }
    if (press && !opt.cmyk && !opt.pdfX4 && !aiNativeCmykDocument(doc) &&
        (opt.documentProfile.isEmpty() || opt.documentProfile.mid(16,4)=="RGB ") &&
        PrintPdf::nativeRgbSupported(doc,opt.layers,opt.documentProfile)) {
        PdfOptions rgb = opt;
        rgb.editable = true;
        if (rgb.documentProfile.isEmpty()) rgb.documentProfile = PrintPdf::nativeRgbProfile(doc,opt.layers);
        return PrintPdf::writeNativeRgb(doc,pages,pageBackgrounds,path,rgb,error);
    }
    if (press && !(opt.editable && !opt.pdfX4 && !PrintPdf::preflight(doc,opt.documentProfile,layers).isEmpty()))
        return PrintPdf::write(doc,pages,pageBackgrounds,path,opt,error);
    // Keep imported process inks and images on the native writer. Qt can
    // rasterize a clipped ICC-backed path or a complete image-bearing page,
    // losing K-only black through an RGB round trip. Preserve the
    // font-embedding route for text and conversion route for ordinary RGB.
    if (opt.cmyk) {
        bool retainedInks = false, retainedImages = false, meshes = false, text = false;
        const PdfBlend::Colors colors(doc.defsXml);
        QSet<const Node *> seen;
        std::function<void(const Node *)> scan = [&](const Node *n) {
            if (!n || !n->visible || seen.contains(n)) return;
            seen.insert(n); text |= n->type == NodeType::Text;
            if (n->type==NodeType::Image) {
                const auto source=colors.processImage(n);
                retainedImages |= source.valid() && (source.channels==4 ||
                    (source.channels==1 && source.space=="gray" && source.profile.isEmpty()));
            }
            const auto ink = [&](const Paint &p) { QColor c; retainedInks |= PdfBlend::sourceCmyk(p, &c, doc.defsXml); meshes |= p.isMesh(); };
            ink(n->style.fill); ink(n->style.stroke.paint);
            for (const auto &extra : n->style.extras) if (extra.enabled) ink(extra.activePaint());
            if (n->type == NodeType::Use) scan(doc.useTarget(n));
            for (const auto &child : n->children) scan(child.get());
        };
        scan(doc.root());
        if ((retainedImages || meshes || (retainedInks && !pdfNeedsRaster(doc))) && !(opt.embedFonts && text)
            && PrintPdf::preflight(doc,{},layers).isEmpty())
            return PrintPdf::write(doc,pages,pageBackgrounds,path,opt,error);
    }
    // Qt outlines gradient strokes before painting them. Keep their original
    // stroke geometry in the vector writer (including stroked glyph outlines).
    QSet<const Node *> strokeVisited;
    std::function<bool(const Node *)> gradientStroke = [&](const Node *n) {
        if (!n || !n->visible || strokeVisited.contains(n)) return false;
        strokeVisited.insert(n);
        if (n->style.stroke.width > 0 && n->style.stroke.paint.isGradient()) return true;
        for (const auto &e : n->style.extras) if (e.enabled && e.kind == AppearanceItem::Stroke && e.stroke.width > 0 && e.stroke.paint.isGradient()) return true;
        for (const auto &o : n->overrides) if (o.stroke && o.stroke->isGradient()) return true;
        if (n->type == NodeType::Use && gradientStroke(doc.useTarget(n))) return true;
        for (const auto &child : n->children) if (gradientStroke(child.get())) return true;
        return false;
    };
    const bool nativeStrokes = !opt.cmyk && gradientStroke(doc.root());
    // Every editable copy uses one consistent colour/text representation.
    // The page image remains the answer when the vector writer refuses.
    // Opaque artwork has nothing that depends on linear-light blending, so a
    // plain PDF of it takes the same encoded colour and text runs: applications
    // that ignore a linear profile (Illustrator among them) then show it right.
    const bool needsRaster = pdfNeedsRaster(doc);
    PdfOptions vector = opt;
    if (!opt.cmyk && !needsRaster) vector.editable = true;
    bool compositeRefused = false;
    if (nativeStrokes || (vector.editable && !opt.cmyk)) {
        QString refused;
        if (PrintPdf::writeComposite(doc,pages,pageBackgrounds,path,vector,&refused)) return true;
        compositeRefused = true;
        qWarning().noquote() << "Editable PDF artwork was not possible; writing the page as an image instead:" << refused;
    }
    QByteArray pdfBytes; QBuffer pdfBuffer(&pdfBytes); pdfBuffer.open(QIODevice::WriteOnly);
    QPdfWriter w(&pdfBuffer); w.setPdfVersion(QPagedPaintDevice::PdfVersion_1_6); w.setColorModel(opt.cmyk ? QPdfWriter::ColorModel::CMYK : QPdfWriter::ColorModel::RGB);
    w.setResolution(int(std::lround(std::clamp<qreal>(opt.dpi, 36, 2400))));
    w.setCreator(QStringLiteral("OmaVector"));
    if (!opt.title.isEmpty()) w.setTitle(opt.title);
    const auto bleedFor = [&](int i) { return std::max<qreal>(0, i < opt.pageBleeds.size() ? opt.pageBleeds[i] : opt.bleed); };
    for (qreal b : opt.pageBleeds) if (!std::isfinite(b)) { if (error) *error = QStringLiteral("Invalid PDF resolution or bleed."); return false; }
    const qreal marks = opt.cropMarks ? 24.0 : 0.0;          // points outside the bleed for the marks
    const qreal px = w.resolution() / 72.0;                   // device pixels per point
    bool flatten = compositeRefused || needsRaster;
    for (const QColor &bg : pageBackgrounds) if (bg.alphaF() > 0 && bg.alphaF() < 1) flatten = true;
    // The page image carries display-encoded samples in the document's own
    // profile, which reads correctly with or without colour management.
    const bool encodedFallback = !opt.cmyk && flatten;
    // Bound all retained page images, and reject bad dimensions before any
    // floating-point dimensions are converted to allocation sizes.
    double totalPixels = 0;
    for (int i = 0; i < pages.size(); ++i) {
        const QRectF &trim = pages[i];
        const qreal bleed = bleedFor(i);
        const double width = (trim.width() + bleed * 2) * px, height = (trim.height() + bleed * 2) * px;
        if (!std::isfinite(trim.x()) || !std::isfinite(trim.y()) || !std::isfinite(width) || !std::isfinite(height) || trim.isEmpty()) {
            if (error) *error = QStringLiteral("Invalid PDF page dimensions.");
            return false;
        }
        if (flatten) {
            totalPixels += std::max(1.0, std::round(width)) * std::max(1.0, std::round(height));
            if (totalPixels > double(MaxPdfPixels)) { if (error) *error = QStringLiteral("This PDF exceeds the 128 megapixel compositing budget. Lower Raster dpi or export fewer pages."); return false; }
        }
    }
    QList<QImage> pageImages;
    QList<QtPainter::GlyphRunLog> pageRuns;   // text drawn as text, page by page
    QPainter p;
    for (int i = 0; i < pages.size(); ++i) {
        const QRectF trim = pages[i];
        const qreal bleed = bleedFor(i), pad = bleed + marks;
        const QSizeF pageSize(trim.width() + pad * 2, trim.height() + pad * 2);
        w.setPageSize(QPageSize(pageSize, QPageSize::Point, QString(), QPageSize::ExactMatch));
        w.setPageMargins(QMarginsF(0, 0, 0, 0));
        if (i == 0) { if (!p.begin(&w)) { if (error) *error = QStringLiteral("cannot write %1").arg(path); return false; } }
        else w.newPage();
        p.setRenderHint(QPainter::Antialiasing, true);
        // The bleed box takes the page background; the artwork is drawn in
        // document space with the trim's top-left `pad` points in.
        const QRectF bleedBox(marks * px, marks * px, (trim.width() + bleed * 2) * px, (trim.height() + bleed * 2) * px);
        const QColor bg = i < pageBackgrounds.size() ? pageBackgrounds[i] : QColor(Qt::white);
        if (bg.alpha() > 0) p.fillRect(bleedBox, encodedFallback ? bg : OmaColor::linearColor(bg, doc.colorProfile));
        p.save();
        p.setClipRect(bleedBox);
        RenderOptions ro;
        ro.view = QTransform::fromScale(px, px);
        ro.view.translate(pad - trim.x(), pad - trim.y());
        ro.drawArtboards = opt.artboardBackgrounds;
        ro.checkerboard = false;
        ro.baseDir = doc.resourceBaseDir();
        ro.embedText = opt.embedFonts && !flatten;
        pageRuns.append(QtPainter::GlyphRunLog()); ro.glyphRunLog = &pageRuns.last();
        ro.cmykOutput = opt.cmyk;
        ro.pdfRendering = !flatten; // retained PDF groups stay vectors, as on the press path
        if (flatten) {
            const QRectF area = trim.adjusted(-bleed, -bleed, bleed, bleed);
            const auto onWhite = [](QImage &working) { QPainter background(&working); background.setCompositionMode(QPainter::CompositionMode_DestinationOver); background.fillRect(working.rect(), Qt::white); };
            if (opt.cmyk) {
                // Ink through the press profile: an 8-bit CMYK page image the writer keeps as DeviceCMYK.
                const QImage ink = renderStrips(doc, area, px, bg, opt.artboardBackgrounds, StripPixels, [&](QImage working) {
                    if (working.isNull()) return working;
                    onWhite(working); return PrintColor::cmykImage(OmaColor::output(working, OmaColor::linearSpace(doc.colorProfile), QStringLiteral("sRGB"))); });
                if (ink.isNull()) { if (error) *error = QStringLiteral("Cannot allocate PDF output pixels."); p.end(); return false; }
                pageImages << ink;
                p.drawImage(bleedBox, ink);
            } else {
            QImage pixels = renderStrips(doc, area, px, bg, opt.artboardBackgrounds, StripPixels, [&](QImage working) {
                if (working.isNull()) return working;
                onWhite(working); return (encodedFallback ? OmaColor::output(working, OmaColor::linearSpace(doc.colorProfile), doc.colorProfile) : working).convertToFormat(QImage::Format_RGBA64); });
            if (pixels.isNull()) { if (error) *error = QStringLiteral("Cannot allocate PDF output pixels."); p.end(); return false; }
            pageImages << pixels;
            p.drawImage(bleedBox, pixels);
            }
        } else { pageImages << QImage(); SceneRenderer::render(p, doc, ro); }
        p.restore();
        if (opt.cropMarks) {
            QPen pen(Qt::black, 0.25 * px);
            p.setPen(pen);
            const qreal gap = 4 * px, len = 14 * px;
            const qreal l = pad * px, t = pad * px, r = (pad + trim.width()) * px, b = (pad + trim.height()) * px;
            for (const qreal x : {l, r}) { p.drawLine(QPointF(x, t - bleed * px - gap), QPointF(x, t - bleed * px - gap - len)); p.drawLine(QPointF(x, b + bleed * px + gap), QPointF(x, b + bleed * px + gap + len)); }
            for (const qreal y : {t, b}) { p.drawLine(QPointF(l - bleed * px - gap, y), QPointF(l - bleed * px - gap - len, y)); p.drawLine(QPointF(r + bleed * px + gap, y), QPointF(r + bleed * px + gap + len, y)); }
        }
    }
    p.end();
    // Qt emits OutputIntent only for PDF/A or PDF/X. Set DefaultRGB in a
    // ordinary RGB PDF instead, including the linear raster fallback.
    try {
        QPDF pdf; pdf.processMemoryFile("OmaVector RGB output", pdfBytes.constData(), size_t(pdfBytes.size()));
        auto profile = pdf.newStream(OmaColor::iccSpace(encodedFallback ? doc.colorProfile : OmaColor::linearSpace(doc.colorProfile)).iccProfile().toStdString());
        profile.getDict().replaceKey("/N", QPDFObjectHandle::newInteger(3));
        profile.getDict().replaceKey("/Alternate", QPDFObjectHandle::newName("/DeviceRGB"));
        auto colorSpace = QPDFObjectHandle::newArray({QPDFObjectHandle::newName("/ICCBased"), profile});
        std::set<QPDFObjGen> seen;
        std::function<void(QPDFObjectHandle)> tag = [&](QPDFObjectHandle resources) {
            if (!resources.isDictionary()) return;
            auto spaces = resources.getKey("/ColorSpace");
            if (!spaces.isDictionary()) { spaces = QPDFObjectHandle::newDictionary(); resources.replaceKey("/ColorSpace", spaces); }
            spaces.replaceKey("/DefaultRGB", colorSpace);
            auto objects = resources.getKey("/XObject");
            if (objects.isDictionary()) for (const auto &key : objects.getKeys()) {
                auto object = objects.getKey(key);
                if (object.isStream() && seen.insert(object.getObjGen()).second) tag(object.getDict().getKey("/Resources"));
            }
        };
        QList<QRawFont> fonts;
        for (const auto &runs : pageRuns) for (const QRawFont &font : runs.fonts) if (!fonts.contains(font)) fonts << font;
        PrintPdf::tagSubsetFonts(pdf, fonts);
        int pageIndex = 0;
        for (auto &page : QPDFPageDocumentHelper(pdf).getAllPages()) {
            if (pageIndex < pageRuns.size()) PrintPdf::addActualText(page, pageRuns[pageIndex].actualText);
            if (opt.editable) PrintPdf::prepareEditableText(page);
            auto resources = page.getAttribute("/Resources", true);
            tag(resources);
            const QImage pixels = pageImages.value(pageIndex++);
            if (!pixels.isNull()) {
                // Qt writes 8-bit PDF image samples (and JPEG for CMYK). Replace
                // the flattened page with 16-bit samples, retaining dark-tone
                // precision, or with the lossless 8-bit ink samples.
                const bool inkPage = pixels.format() == QImage::Format_CMYK8888;
                QByteArray rgb; rgb.resize(pixels.width() * pixels.height() * (inkPage ? 4 : 6));
                char *dest = rgb.data();
                for (int y = 0; y < pixels.height(); ++y) {
                    if (inkPage) { std::memcpy(dest, pixels.constScanLine(y), size_t(pixels.width()) * 4); dest += pixels.width() * 4; continue; }
                    const auto *row = reinterpret_cast<const QRgba64 *>(pixels.constScanLine(y));
                    for (int x = 0; x < pixels.width(); ++x) for (quint16 c : {row[x].red(), row[x].green(), row[x].blue()}) { *dest++ = char(c >> 8); *dest++ = char(c & 255); }
                }
                auto objects = resources.getKey("/XObject");
                for (const auto &key : objects.getKeys()) {
                    auto object = objects.getKey(key);
                    if (!object.isStream() || !object.getDict().getKey("/Subtype").isNameAndEquals("/Image")) continue;
                    auto dict = object.getDict();
                    dict.replaceKey("/Width", QPDFObjectHandle::newInteger(pixels.width())); dict.replaceKey("/Height", QPDFObjectHandle::newInteger(pixels.height()));
                    dict.replaceKey("/BitsPerComponent", QPDFObjectHandle::newInteger(inkPage ? 8 : 16)); dict.replaceKey("/ColorSpace", inkPage ? QPDFObjectHandle::newName("/DeviceCMYK") : colorSpace);
                    dict.removeKey("/SMask"); dict.removeKey("/Mask"); dict.removeKey("/Decode");
                    object.replaceStreamData(rgb.toStdString(), QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull());
                }
            }
            auto group = QPDFObjectHandle::newDictionary(); group.replaceKey("/S", QPDFObjectHandle::newName("/Transparency"));
            group.replaceKey("/CS", opt.cmyk ? QPDFObjectHandle::newName("/DeviceCMYK") : colorSpace); group.replaceKey("/I", QPDFObjectHandle::newBool(true));
            page.getObjectHandle().replaceKey("/Group", group);
        }
        if (opt.cmyk) {
            // Name the press: the CMYK profile as the output intent, the way PDF/X does.
            const QByteArray press = PrintColor::profileBytes();
            if (!press.isEmpty()) {
                auto pressProfile = pdf.newStream(press.toStdString());
                pressProfile.getDict().replaceKey("/N", QPDFObjectHandle::newInteger(4));
                auto intent = QPDFObjectHandle::newDictionary();
                intent.replaceKey("/Type", QPDFObjectHandle::newName("/OutputIntent"));
                intent.replaceKey("/S", QPDFObjectHandle::newName("/GTS_PDFX"));
                intent.replaceKey("/OutputConditionIdentifier", QPDFObjectHandle::newString(PrintColor::profileName().toStdString()));
                intent.replaceKey("/Info", QPDFObjectHandle::newString(PrintColor::profileName().toStdString()));
                intent.replaceKey("/DestOutputProfile", pressProfile);
                pdf.getRoot().replaceKey("/OutputIntents", QPDFObjectHandle::newArray({intent}));
            }
        }
        QPDFWriter writer(pdf); writer.setOutputMemory(); writer.write(); const auto bytes = writer.getBufferSharedPointer();
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(reinterpret_cast<const char *>(bytes->getBuffer()), qint64(bytes->getSize())) != qint64(bytes->getSize()) || !file.commit()) { if (error) *error = file.errorString(); return false; }
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return false; }
    return true;
}

namespace {
bool nativeCoordinate(const Document &doc, const QString &key, QPointF *point) {
    const auto text=doc.rootAttrs.value(key);
    if(text.isEmpty()) return false;
    const auto fields=text.split(' ',Qt::SkipEmptyParts);
    bool xOk=false,yOk=false;
    const double x=fields.value(0).toDouble(&xOk),y=fields.value(1).toDouble(&yOk);
    if(fields.size()!=2 || !xOk || !yOk || !std::isfinite(x) || !std::isfinite(y) || std::abs(x)>1e7 || std::abs(y)>1e7)
        throw std::runtime_error("Invalid Illustrator coordinate origin.");
    *point={x,y};return true;
}
}

QList<Artboard> Exporter::aiNativeArtboards(const Document &doc, const QList<QRectF> &pages, bool wholeDocument) {
    if(pages.isEmpty() || pages.size()>256) return {};
    for(const auto &page:pages) if(!page.isValid() || !std::isfinite(page.x()) || !std::isfinite(page.y()) || !std::isfinite(page.width()) || !std::isfinite(page.height())) return {};
    if(wholeDocument && pages.size()==1 && pages.first()==doc.artboardsBounds() && !doc.artboards.isEmpty()) return doc.artboards;
    QList<Artboard> boards;QSet<int> used;
    for(const auto &page:pages) {
        int found=-1;
        for(int i=0;i<doc.artboards.size();++i) if(!used.contains(i) && doc.artboards[i].rect==page) {found=i;break;}
        if(found>=0) {used.insert(found);boards.append(doc.artboards[found]);}
        else {
            if(pages.size()>1) return {};
            Artboard board;board.id=QStringLiteral("export-artboard");board.name=QStringLiteral("Artboard 1");board.rect=page;boards.append(board);
        }
    }
    return boards;
}

QRectF Exporter::aiNativeReferencePage(const Document &doc, const QList<Artboard> &boards) {
    QRectF page;for(const auto &board:boards)page=page.united(board.rect);
    QPointF origin;
    if(nativeCoordinate(doc,QStringLiteral("omavector:ai-coordinate-origin"),&origin)) page.moveTopLeft({-origin.x(),origin.y()-page.height()});
    return page;
}

QPointF Exporter::aiNativeCanvasOrigin(const Document &doc, const QRectF &page) {
    QPointF origin;
    if(nativeCoordinate(doc,QStringLiteral("omavector:ai-canvas-origin"),&origin))return origin;
    const qreal boxW=std::ceil(page.width()-1e-6),boxH=std::ceil(page.height()-1e-6);
    return {8191-boxW/2,8191+page.height()-boxH/2};
}

bool Exporter::aiNativePageOrigin(const Document &doc, QPointF *point) {
    const QString key=QStringLiteral("omavector:ai-page-origin");
    if(!doc.rootAttrs.contains(key))return false;
    if(!nativeCoordinate(doc,key,point))throw std::runtime_error("Invalid Illustrator page origin.");
    return true;
}

qreal Exporter::aiNativeCanvasScale(const Document &doc) {
    const QString key=QStringLiteral("omavector:ai-large-canvas-scale");
    if(!doc.rootAttrs.contains(key))return 1;
    bool ok=false;const double scale=doc.rootAttrs.value(key).trimmed().toDouble(&ok);
    if(!ok || (scale!=1 && scale!=10))throw std::runtime_error("Unsupported Illustrator large canvas scale.");
    return scale;
}

std::unique_ptr<Document> Exporter::aiNativeWorkingDocument(const Document &doc) {
    const qreal scale=aiNativeCanvasScale(doc);
    if(scale==1)return {};
    // Validate the physical offsets before reducing them to native units;
    // otherwise an export can exceed the reader's physical-coordinate bound.
    for(const auto &board:doc.artboards)
        if(!std::isfinite(board.rulerOrigin.x()) || !std::isfinite(board.rulerOrigin.y())
            || std::abs(board.rulerOrigin.x())>1e7 || std::abs(board.rulerOrigin.y())>1e7)
            throw std::runtime_error("Invalid Illustrator artboard ruler origin.");
    DocumentSnapshot snapshot(doc,{});
    while(!snapshot.step())ImportBudget::checkpoint();
    if(!snapshot.error().isEmpty())throw std::runtime_error(snapshot.error().toStdString());
    auto copy=snapshot.take();const QTransform inverse=QTransform::fromScale(1/scale,1/scale);
    // Definitions keep their local coordinates. Their placements, as well as
    // strokes and live text, inherit this one scene-space conversion.
    for(const auto &child:copy->root()->children)child->transform=child->transform*inverse;
    for(auto &board:copy->artboards) {
        board.rect=inverse.mapRect(board.rect);board.rulerOrigin/=scale;
        board.bleed/=scale;board.margin/=scale;
    }
    copy->rootAttrs.remove(QStringLiteral("omavector:ai-large-canvas-scale"));
    return copy;
}

QString Exporter::aiNativeFallbackReason(const Document &doc, const QList<QRectF> &pages, const PdfOptions &opt, const QString &nativeColorSpace, const QByteArray &nativeProfile) {
    try {
        const qreal scale=aiNativeCanvasScale(doc);
        if(auto copy=aiNativeWorkingDocument(doc)) {
            const QTransform inverse=QTransform::fromScale(1/scale,1/scale);QList<QRectF> reduced;
            for(const auto &page:pages)reduced.append(inverse.mapRect(page));
            return aiNativeFallbackReason(*copy,reduced,opt,nativeColorSpace,nativeProfile);
        }
    }catch(const std::exception &) {return QStringLiteral("invalid or unsupported native canvas scale");}
    const QString textResources = AiText::documentFallbackReason(doc);
    if (!textResources.isEmpty()) return textResources;
    const auto boards=aiNativeArtboards(doc,pages,opt.nativeWholeDocument);
    if(boards.isEmpty() || boards.size()>256) return QStringLiteral("empty or unmatched export artboards");
    QRectF reference;QPointF origin;
    try {reference=aiNativeReferencePage(doc,boards);origin=aiNativeCanvasOrigin(doc,reference);QPointF pageOrigin;aiNativePageOrigin(doc,&pageOrigin);}
    catch(const std::exception &) {return QStringLiteral("invalid native coordinate origins");}
    // The native writer uses the standard canvas. Preserve imported origins
    // only while all selected artboards fit in that canvas.
    if(reference.width()>14400 || reference.height()>14400) return QStringLiteral("large artboards");
    const QString canvas=doc.rootAttrs.value(QStringLiteral("omavector:ai-canvas-size"));
    if(!canvas.isEmpty() && canvas!=QLatin1String("16383")) return QStringLiteral("a nonstandard native canvas");
    for(const auto &board:boards) {
        if(!board.rect.isValid() || !std::isfinite(board.rect.x()) || !std::isfinite(board.rect.y()) || !std::isfinite(board.rect.width()) || !std::isfinite(board.rect.height()))
            return QStringLiteral("invalid artboard bounds");
        const QRectF internal=board.rect.translated(origin.x()-reference.x(),origin.y()-reference.bottom());
        if(internal.left()<0 || internal.top()<0 || internal.right()>16383 || internal.bottom()>16383) return QStringLiteral("artboards outside the native canvas");
        const QPointF ruler=internal.topLeft()+board.rulerOrigin;
        if(!std::isfinite(board.rulerOrigin.x()) || !std::isfinite(board.rulerOrigin.y()) || std::abs(board.rulerOrigin.x())>1e7 || std::abs(board.rulerOrigin.y())>1e7
            || !std::isfinite(ruler.x()) || !std::isfinite(ruler.y()) || std::abs(ruler.x())>1e7 || std::abs(ruler.y())>1e7)
            return QStringLiteral("invalid artboard ruler origins");
        if(!std::isfinite(board.rulerPAR) || board.rulerPAR<.1 || board.rulerPAR>10)
            return QStringLiteral("invalid artboard ruler pixel aspect ratios");
        if(board.displayMark>2147483647U)return QStringLiteral("invalid artboard display marks");
    }
    if (opt.pdfX4 || opt.cropMarks || opt.bleed != 0 ||
        std::any_of(opt.pageBleeds.cbegin(), opt.pageBleeds.cend(), [](qreal b) { return b != 0; }))
        return QStringLiteral("print page settings");
    if (doc.colorProfile != QLatin1String("sRGB"))
        return QStringLiteral("the document colour profile");

    // Definitions and instances are written natively, including nested
    // symbols, transformed instances and group opacity.
    constexpr bool kNativeAiSymbols = true;
    const auto explicitColors=std::make_unique<PdfBlend::Colors>(doc.defsXml+(nativeProfile.isEmpty() ? QString() : PdfBlend::profileDefinition(nativeProfile)));
    const bool cmykDocument = nativeColorSpace.isEmpty() ? opt.cmyk || aiNativeCmykDocument(doc) : explicitColors->channels(nativeColorSpace)==4;
    const QByteArray profile=nativeColorSpace.isEmpty() ? (cmykDocument ? aiNativeCmykProfile(doc) : aiNativeRgbProfile(doc)) : nativeProfile;
    if(cmykDocument && profile.isEmpty())return QStringLiteral("a missing CMYK document profile");
    if (!cmykDocument && PrintPdf::needed(doc) && !PrintPdf::nativeRgbSupported(doc))
        return QStringLiteral("named inks requiring the press PDF writer");
    const QString space=nativeColorSpace.isEmpty() ? (profile.isEmpty() ? QStringLiteral("rgb") : PdfBlend::profileId(profile)) : nativeColorSpace;
    const auto nativeColors=std::make_unique<PdfBlend::Colors>(doc.defsXml+(profile.isEmpty() ? QString() : PdfBlend::profileDefinition(profile)));
    if(!nativeColors->hasSpace(space) || nativeColors->channels(space)!=(cmykDocument ? 4 : 3))return QStringLiteral("an invalid native document colour space");
    bool uses = false;
    bool transparency = false;
    int expansions = 0;
    int textStories = 0;
    qsizetype textUnits = 0;
    QString reason;
    QSet<const Node *> active;
    std::function<void(const Node *, int, int)> check = [&](const Node *n, int depth, int useDepth) {
        if (!reason.isEmpty()) return;
        if (!n) { reason = QStringLiteral("a missing artwork reference"); return; }
        if (depth > 512 || useDepth > 16 || ++expansions > 100000 || active.contains(n)) {
            reason = QStringLiteral("cyclic or deeply nested artwork references"); return;
        }
        active.insert(n);
        transparency |= n->style.opacity < 1 || !n->style.blend.isEmpty() || !n->maskRef.isEmpty();
        const auto finish = [&] { active.remove(n); };
        if (n->type == NodeType::Text && opt.embedFonts) {
            if (useDepth > 0) reason = QStringLiteral("text in shared artwork definitions");
            else if (++textStories > 1024 || (textUnits += n->text.text.size()) > 1024*1024)
                reason = QStringLiteral("large native text resource tables");
            else reason = AiText::fallbackReason(*n, doc, cmykDocument,nativeColors.get(),space);
        }
        if (reason.isEmpty() && (!n->overrides.isEmpty() || (n->tintAmount > 0 && n->tint.isValid())))
            reason = QStringLiteral("symbol appearance overrides");
        else if (SvgFilters::forNode(n).active()) reason = QStringLiteral("SVG filter effects");
        else if (n->type == NodeType::Image && !n->extraAttrs.value(QStringLiteral("omavector:pdf-image-source")).isEmpty() && !aiNativeImageSourceSupported(n,*nativeColors,space))
            reason = QStringLiteral("original image colour components");
        else if(n->type==NodeType::Image && n->extraAttrs.value(QStringLiteral("omavector:pdf-image-source")).isEmpty() && !cmykDocument && !PdfBlend::sameRgbSpace(space,QStringLiteral("rgb"),doc.defsXml+(profile.isEmpty() ? QString() : PdfBlend::profileDefinition(profile))))
            reason=QStringLiteral("image conversion into the RGB document profile");
        // Referenced symbol content has its definition's parent chain, not
        // the instance's. Do not lose a knockout ancestor at that boundary.
        for (const auto &key : {QStringLiteral("omavector:pdf-group"), QStringLiteral("omavector:pdf-context")}) {
            const QString encoded = n->extraAttrs.value(key);
            if (encoded.isEmpty()) continue;
            const auto group = encoded.size() <= 4096 ? QJsonDocument::fromJson(QByteArray::fromBase64(encoded.toLatin1())).object() : QJsonObject();
            if (group.isEmpty()) reason = QStringLiteral("unsupported transparency group metadata");
            else if (group.value(QStringLiteral("knockout")).toBool()) reason = QStringLiteral("knockout transparency groups");
        }
        const auto paint = [&](const Paint &p) {
            if (cmykDocument && p.overprint && p.overprintMode!=1)
                reason=QStringLiteral("a nonstandard native CMYK overprint mode");
            if (p.kind != Paint::None) {
                transparency |= p.opacity < 1 || (p.kind == Paint::Color && p.color.alphaF() < 1);
                for (const auto &stop : p.stops) transparency |= stop.color.alphaF() < 1;
            }
            if (p.isMesh() || p.isFreeform() || p.isPattern()) reason = QStringLiteral("mesh, freeform or pattern paint");
            else if (p.isGradient() && !p.pdfSource.isEmpty() && !aiNativeGradientSourceSupported(p,cmykDocument,nativeColors.get(),space))
                reason = QStringLiteral("original gradient colour components");
            else if(p.isGradient() && !cmykDocument && !profile.isEmpty()) {
                const auto source=QJsonDocument::fromJson(QByteArray::fromBase64(p.pdfSource.toLatin1())).object();
                const QString from=p.pdfSource.isEmpty() ? QStringLiteral("rgb") : source.value("space").toString();
                if(from!=space && !PdfBlend::sameRgbSpace(from,space,doc.defsXml+PdfBlend::profileDefinition(profile)))
                    reason=QStringLiteral("gradient conversion into the RGB document profile");
            }
        };
        if (reason.isEmpty()) {
            paint(n->style.fill); paint(n->style.stroke.paint);
            for (const auto &row : n->style.extras) if (row.enabled) {
                transparency |= !row.blend.isEmpty();
                paint(row.activePaint());
            }
        }
        if (reason.isEmpty() && n->type == NodeType::Use) {
            uses = true;
            check(doc.useTarget(n), depth + 1, useDepth + 1);
        }
        // Brushes can hide text, effects and symbols outside the page tree.
        if (reason.isEmpty() && n->brush.isValid() && n->style.stroke.paint.kind != Paint::None && n->style.stroke.width > 0) {
            const auto *symbol = doc.symbolFor(n->brush.symbol);
            check(symbol ? symbol->content.get() : nullptr, depth + 1, useDepth + 1);
        }
        if (reason.isEmpty()) for (const auto &child : n->children) check(child.get(), depth + 1, useDepth);
        finish();
    };
    check(doc.root(), 0, 0);
    if (!reason.isEmpty()) return reason;
    // Both representations must retain the source compositing condition.
    // needsFlatten below also checks the ancestors of each live state.
    if (transparency && cmykDocument && !PrintPdf::preflight(doc,profile).isEmpty())
        return QStringLiteral("transparency in a CMYK copy");
    if (uses && !kNativeAiSymbols) return QStringLiteral("shared symbol artwork");
    if (aiNativeNeedsFlatten(doc, pages.first(),profile))
        return transparency && cmykDocument ? QStringLiteral("transparency in a CMYK copy")
                                           : QStringLiteral("transparency, masks or effects that need appearance conversion");
    return {};
}

bool Exporter::writeAi(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &backgrounds,
                       const QString &path, const PdfOptions &opt, QString *error) {
    try {
        const bool cmyk=opt.cmyk || aiNativeCmykDocument(doc);
        const QByteArray profile=cmyk ? aiNativeCmykProfile(doc) : aiNativeRgbProfile(doc);
        const QString space=profile.isEmpty() ? QStringLiteral("rgb") : PdfBlend::profileId(profile);
        // Keep the richer public PDF representation when the editing stream
        // cannot retain the document's supported vectors or appearance.
        if (!aiNativeFallbackReason(doc, pages, opt, space, profile).isEmpty())
            return writePdf(doc, pages, backgrounds, path, opt, error);
        QTemporaryFile temporary;
        if (!temporary.open()) { if (error) *error = temporary.errorString(); return false; }
        temporary.close();
        const auto boards=aiNativeArtboards(doc,pages,opt.nativeWholeDocument);
        QList<QRectF> printablePages;QList<QColor> printableBackgrounds;
        for(int i=0;i<boards.size();++i) {printablePages.append(boards[i].rect);printableBackgrounds.append(backgrounds.value(pages.size()==1 ? 0 : i,Qt::white));}
        PdfOptions printable=opt;printable.cmyk=cmyk;
        printable.documentProfile=profile;
        printable.nativeCmykGroups=cmyk;
        printable.nativePageScale=aiNativeCanvasScale(doc);
        const bool written=!cmyk && PrintPdf::needed(doc)
            ? PrintPdf::writeNativeRgb(doc,printablePages,printableBackgrounds,temporary.fileName(),printable,error)
            : writePdf(doc,printablePages,printableBackgrounds,temporary.fileName(),printable,error);
        if (!written) return false;
        EpsOptions editing;
        editing.dpi = opt.dpi; editing.title = opt.title; editing.artboardBackgrounds = opt.artboardBackgrounds;
        editing.liveText = opt.embedFonts; editing.colorMode = cmyk ? 1 : 2; editing.nativeAi = true; editing.documentProfile=profile;
        editing.nativeArtboards=boards;editing.nativeBackgrounds=printableBackgrounds;editing.nativeWholeDocument=opt.nativeWholeDocument;
        const QByteArray program = epsText(doc, pages.first(), backgrounds.value(0, Qt::white), editing).toLatin1();
        if (program.size() > 512LL * 1024 * 1024) throw std::runtime_error("Illustrator editing data exceeds 512 MiB. Lower Raster dpi.");
        QPDF pdf; pdf.processFile(temporary.fileName().toLocal8Bit().constData());
        using O = QPDFObjectHandle;
        O data = O::newDictionary();
        data.replaceKey("/CreatorVersion", O::newInteger(24));
        data.replaceKey("/ContainerVersion", O::newInteger(12));
        data.replaceKey("/RoundtripVersion", O::newInteger(24));
        const int blocks = int((program.size() + 65535) / 65536);
        data.replaceKey("/NumBlock", O::newInteger(blocks));
        for (int i=0; i<blocks; ++i)
            data.replaceKey("/AIPrivateData" + std::to_string(i+1), pdf.newStream(program.mid(i*65536,65536).toStdString()));
        data.replaceKey("/AIMetaData", pdf.newStream(program.left(program.indexOf("%%EndComments") + 13).toStdString()));
        // The printable PDF keeps only glyphs used on its pages. Native
        // editing must retain every glyph and shaping table we received, so
        // a subsequent edit can still use characters absent from this copy.
        const auto programs=AiPrivate::fontPrograms(doc);
        if(!programs.isEmpty()) {
            auto originals=O::newDictionary();
            for(auto it=programs.cbegin();it!=programs.cend();++it)originals.replaceKey('/'+it.key().toStdString(),pdf.newStream(it.value().toStdString()));
            data.replaceKey("/OmaVectorFontPrograms",originals);
        }
        O illustrator = O::newDictionary(); illustrator.replaceKey("/Private", data);
        illustrator.replaceKey("/LastModified", O::newString(QDateTime::currentDateTimeUtc().toString("'D:'yyyyMMddHHmmss'Z'").toStdString()));
        O pieces = O::newDictionary(); pieces.replaceKey("/Illustrator", illustrator);
        for(auto helper:QPDFPageDocumentHelper(pdf).getAllPages()) {
        auto page = helper.getObjectHandle();
        const qreal canvasScale=aiNativeCanvasScale(doc);
        if(canvasScale!=1) {
            // Render the public copy in physical points first, preserving its
            // requested raster resolution and existing allocation budgets.
            // Then express that same appearance in the PDF page's UserUnit.
            std::string content="q\n"+QStringLiteral("%1 0 0 %1 0 0 cm\n").arg(QString::number(1/canvasScale,'g',17)).toStdString();
            for(auto stream:helper.getPageContents()) {const auto bytes=stream.getStreamData();content.append(reinterpret_cast<const char *>(bytes->getBuffer()),bytes->getSize());content+='\n';}
            content+="Q\n";page.replaceKey("/Contents",pdf.newStream(content));
            for(const char *key:{"/MediaBox","/CropBox","/BleedBox","/TrimBox","/ArtBox"}) {
                auto box=helper.getAttribute(key,true);
                if(!box.isArray())continue;
                if(box.getArrayNItems()!=4)throw std::runtime_error("Invalid public Illustrator page box.");
                std::vector<O> values;
                for(int i=0;i<4;++i) {
                    const auto value=box.getArrayItem(i);
                    if(!value.isNumber())throw std::runtime_error("Invalid public Illustrator page box.");
                    values.push_back(O::newReal(value.getNumericValue()/canvasScale,12));
                }
                page.replaceKey(key,O::newArray(values));
            }
            page.replaceKey("/UserUnit",O::newReal(canvasScale,0));
        }
        if(!cmyk && !profile.isEmpty()) {
            // Resolve the page background and artwork inside an explicit RGB
            // group. Some PDF viewers otherwise composite the page against
            // their display space before honouring its ICC blend space.
            std::string content;
            for(auto stream:helper.getPageContents()) {const auto bytes=stream.getStreamData();content.append(reinterpret_cast<const char *>(bytes->getBuffer()),bytes->getSize());content+='\n';}
            auto form=pdf.newStream(content),dictionary=form.getDict();
            dictionary.replaceKey("/Type",O::newName("/XObject"));dictionary.replaceKey("/Subtype",O::newName("/Form"));
            dictionary.replaceKey("/BBox",helper.getAttribute("/MediaBox",true));dictionary.replaceKey("/Resources",helper.getAttribute("/Resources",true));
            auto group=page.getKey("/Group").shallowCopy();group.replaceKey("/I",O::newBool(true));dictionary.replaceKey("/Group",group);
            auto resources=O::newDictionary(),objects=O::newDictionary();objects.replaceKey("/OVPublicAppearance",form);
            resources.replaceKey("/XObject",objects);resources.replaceKey("/ColorSpace",helper.getAttribute("/Resources",true).getKey("/ColorSpace"));
            page.replaceKey("/Resources",resources);page.replaceKey("/Contents",pdf.newStream("q\n/OVPublicAppearance Do\nQ\n"));
        }
        page.replaceKey("/PieceInfo", pieces);
        page.replaceKey("/LastModified", illustrator.getKey("/LastModified"));
        }
        QPDFWriter writer(pdf); writer.setOutputMemory(); writer.write(); const auto bytes = writer.getBufferSharedPointer();
        QSaveFile output(path);
        if (!output.open(QIODevice::WriteOnly) || output.write(reinterpret_cast<const char *>(bytes->getBuffer()), qint64(bytes->getSize())) != qint64(bytes->getSize()) || !output.commit()) {
            if (error) *error = output.errorString(); return false;
        }
        return true;
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return false; }
}

// ── SVG choices ─────────────────────────────────────────────────────────

namespace {
// Complex brush appearances keep their complete coverage as a bounded image.
// Simple brushes below remain ordinary vector stamps (including tile defs).
std::unique_ptr<Node> portableBrushImage(const Node *source, Document &doc) {
    auto node = source->clone(); node->transform = {}; node->style.blend.clear();
    node->visible = true;
    Node holder(NodeType::Group); holder.owner = &doc; holder.appendChild(std::move(node));
    QRectF area = SceneRenderer::visualLocalBounds(holder.child(0)).adjusted(-1, -1, 1, 1);
    if (!area.isValid() || area.isEmpty()) return {};
    if (!std::isfinite(area.x()) || !std::isfinite(area.y()) || !std::isfinite(area.width()*area.height()))
        throw std::runtime_error("Brush export bounds are not finite.");
    const qreal scale = std::min<qreal>(2, std::sqrt(16. * 1024 * 1024 / (area.width() * area.height())));
    const QRect pixels = QTransform::fromScale(scale, scale).mapRect(area).toAlignedRect();
    if (pixels.width() > 16384 || pixels.height() > 16384) throw std::runtime_error("Brush export exceeds the image size limit.");
    area = QRectF(pixels.x()/scale, pixels.y()/scale, pixels.width()/scale, pixels.height()/scale);
    QImage image(pixels.size(), OmaColor::PaintFormat);
    if (image.isNull()) throw std::runtime_error("Cannot allocate brush export image.");
    image.fill(Qt::transparent);
    { QPainter painter(&image); RenderOptions render;
      render.view = QTransform::fromScale(scale, scale); render.view.translate(-area.x(), -area.y());
      render.drawArtboards = false; render.checkerboard = false; render.rootOverride = &holder;
      render.baseDir = doc.resourceBaseDir(); SceneRenderer::render(painter, doc, render); }
    image = OmaColor::output(image, OmaColor::linearSpace(doc.colorProfile), "sRGB").convertToFormat(QImage::Format_RGBA64);
    image.setColorSpace(OmaColor::iccSpace("sRGB"));
    QByteArray bytes; QBuffer buffer(&bytes); buffer.open(QIODevice::WriteOnly);
    if (!image.save(&buffer, "PNG")) throw std::runtime_error("Cannot encode brush export image.");
    auto result = std::make_unique<Node>(NodeType::Image);
    result->id = source->id; result->name = source->name; result->visible = source->visible;
    result->transform = source->transform; result->style.blend = source->style.blend;
    result->rect = area; result->href = "data:image/png;base64," + QString::fromLatin1(bytes.toBase64());
    result->style.fill = Paint::none(); result->style.stroke.paint = Paint::none();
    return result;
}
void outlinePortableText(Node *node, Document &doc) {
    const auto layout = node->textLayout();
    if (!layout.pieces.isEmpty()) {
        const Style style = node->style;
        if (!style.effects.isEmpty() || !style.fillEffects.isEmpty() || !style.strokeEffects.isEmpty() || !style.extras.isEmpty()
            || style.fill.kind != Paint::Color || style.stroke.paint.kind != Paint::None) {
            if (auto image = portableBrushImage(node, doc)) { node->setProps(image->props()); node->children.clear(); }
            return;
        }
        const QString story = node->text.text;
        node->type = NodeType::Group; node->text = {}; node->style.fill = Paint::none(); node->innerXml.clear();
        node->extraAttrs.remove("__textsig"); node->extraAttrs["omavector:outlined-text"] = story;
        for (const auto &piece : layout.pieces) {
            auto path = std::make_unique<Node>(NodeType::Path); path->path = PathData::fromPainterPath(piece.path);
            path->style.fill = TextLayout::runPaint(style.fill,piece.color,piece.pdfSource);
            node->appendChild(std::move(path));
        }
    } else {
        node->path = PathData::fromPainterPath(layout.outline); node->type = NodeType::Path;
        node->extraAttrs["omavector:outlined-text"] = node->text.text;
        node->text = {}; node->innerXml.clear(); node->extraAttrs.remove("__textsig");
    }
}
void portableTree(Node *node, Document &doc, qint64 instances = 1) {
    if (SvgFilters::forNode(node).active()) {
        if (auto image = portableBrushImage(node, doc)) { node->setProps(image->props()); node->children.clear(); }
    }
    if (node->type == NodeType::Text) {
        bool exact = node->text.letterSpacing < 0 || !node->text.axes.isEmpty() || !node->text.svgPositions.isEmpty();
        for (const auto &run : node->text.runs) exact |= run.props.value("tracking").toDouble() < 0;
        if (exact) outlinePortableText(node, doc);
    }
    // Illustrator drops opacity on SVG use elements. A group carries the
    // same isolated coverage while the child remains a shared instance.
    if (node->type == NodeType::Use && node->style.opacity < 1) {
        auto instance = node->clone(); instance->id = doc.nextId("instance");
        instance->style.opacity = 1;
        NodeProps group; group.type = NodeType::Group; group.id = node->id;
        group.name = node->name; group.visible = node->visible;
        group.style.opacity = node->style.opacity;
        node->setProps(group); node->children.clear(); node->appendChild(std::move(instance));
    }
    if (node->isCompound()) {
        node->path = PathData::fromPainterPath(node->localPath());
        node->children.clear(); node->compound.clear(); node->type = NodeType::Path;
    }
    if (node->type == NodeType::Rect && node->hasCustomCorners()) {
        node->path = PathData::fromPainterPath(node->localPath());
        node->cornerRadii = {0, 0, 0, 0}; node->cornerStyle.clear(); node->rx = node->ry = 0;
        node->type = NodeType::Path;
    }
    // Copies take fresh ids from the document, and nested repeats share one
    // budget, as they do on the canvas.
    instances *= LiveObjects::materialise(node, doc, instances);
    if (node->brush.isValid()) {
        const auto &style = node->style;
        const auto *clip = doc.clipFor(node, false), *mask = doc.clipFor(node, true);
        const bool simple = style.effects.isEmpty() && style.fillEffects.isEmpty() && style.strokeEffects.isEmpty()
            && style.extras.isEmpty() && (style.fill.kind == Paint::None || style.fill.kind == Paint::Color)
            && !(clip && clip->objectBounds) && !(mask && (mask->objectBounds || mask->regionObjectBounds));
        if (!simple) {
            if (auto result = portableBrushImage(node, doc)) { node->setProps(result->props()); node->children.clear(); }
        } else if (Brushes::available(node->brush, doc)) {
            auto fill = node->clone(); fill->id = doc.nextId("fill"); fill->transform = {};
            fill->brush = {}; fill->style.stroke.paint = Paint::none(); fill->style.opacity = 1; fill->style.blend.clear();
            fill->clipRef.clear(); fill->maskRef.clear(); fill->visible = true;
            Brushes::Expansion brush;
            if (style.stroke.paint.kind != Paint::None && style.stroke.width > 0)
                brush = Brushes::expand(node, doc, [&](const QString &prefix) { return doc.nextId(prefix); });
            doc.clips.insert(brush.clips); doc.patterns.insert(brush.patterns);
            const bool below = style.strokeBelow;
            const auto opacity = style.opacity; const auto blend = style.blend;
            node->children.clear(); node->type = NodeType::Group; node->brush = {}; node->style = Style();
            node->style.opacity = opacity; node->style.blend = blend;
            const bool hasFill = fill->type != NodeType::Line && fill->style.fill.kind != Paint::None;
            if (hasFill && !below) node->appendChild(std::move(fill));
            for (auto &piece : brush.nodes) node->appendChild(std::move(piece));
            if (hasFill && below) node->appendChild(std::move(fill));
        } else node->brush = {}; // Missing source already draws the ordinary stroke.
    }
    for (const auto &child : node->children) portableTree(child.get(), doc, instances);
}

void portableGradient(Paint &paint, const Document &doc) {
    if (paint.isGradient() && paint.interpolation.isEmpty() && paint.pdfSource.isEmpty()
        && doc.rootAttrs.value("omavector:svg-compositing") != QLatin1String("sRGB")) paint.interpolation = QStringLiteral("linearRGB");
    if (paint.isGradient() && paint.interpolation == QLatin1String("linearRGB")) {
        paint.stops = paint.sampledStops();
        paint.interpolation = QStringLiteral("sRGB");
    }
}

void portableCompositing(Document &doc) {
    const bool encoded=doc.rootAttrs.value("omavector:svg-compositing")==QLatin1String("sRGB");
    if (encoded && !SceneRenderer::hasSvgLinearComposition(doc)) return;
    if (!Exporter::pdfNeedsRaster(doc)) return;
    const auto paintNeeds=[&](const Paint &paint) {
        if(paint.kind==Paint::None)return false;
        if(paint.opacity<1 || paint.color.alphaF()<1)return true;
        for(const auto &stop:paint.stops)if(stop.color.alphaF()<1)return true;
        for(const auto &corner:paint.mesh.corners)if(corner.color.alphaF()<1)return true;
        for(const auto &point:paint.freeform.points)if(point.color.alphaF()<1)return true;
        return paint.isPattern() && doc.patterns.contains(paint.ref)
            && Exporter::pdfNeedsRaster(doc,doc.patterns.value(paint.ref).content.get());
    };
    const auto needs=[&](const Node *n) {
        const auto &s=n->style;
        if(s.opacity<1 || !s.blend.isEmpty() || !n->maskRef.isEmpty() || SvgFilters::forNode(n).active()
            || (!n->clipRef.isEmpty() && Exporter::pdfNeedsRaster(doc,n))
            || Effects::anyRaster(s.effects) || Effects::anyRaster(s.fillEffects) || Effects::anyRaster(s.strokeEffects)
            || paintNeeds(s.fill) || paintNeeds(s.stroke.paint))return true;
        for(const auto &item:s.extras)if(item.enabled && (paintNeeds(item.activePaint())||!item.blend.isEmpty()||Effects::anyRaster(item.effects)))return true;
        if(n->type==NodeType::Use && doc.useTarget(n) && Exporter::pdfNeedsRaster(doc,doc.useTarget(n)))return true;
        if(n->type==NodeType::Text)for(const auto &piece:n->textLayout().pieces)if(piece.color.isValid()&&piece.color.alphaF()<1)return true;
        if(n->type==NodeType::Image) {
            const auto image=SceneRenderer::imageFor(n->href,doc.resourceBaseDir()).convertToFormat(QImage::Format_RGBA64);
            for(int y=0;y<image.height();++y) {ReadBudget::checkpoint();const auto *row=reinterpret_cast<const QRgba64 *>(image.constScanLine(y));
                for(int x=0;x<image.width();++x)if(row[x].alpha()<65535)return true;}
        }
        return false;
    };
    // Render every selected region against the same untouched source. Replacing
    // a parent also captures its opacity/mask once; its children are not visited.
    std::vector<std::pair<Node *,NodeProps>> replacements;
    const auto walk=[&](const auto &self,Node *node)->void {
        if(!node->visible)return;
        if(node!=doc.root() && needs(node)) {
            QRectF area=node->worldTransform().mapRect(SceneRenderer::visualLocalBounds(node)).adjusted(-1,-1,1,1);
            if(!area.isValid()||area.isEmpty())return;
            if(!std::isfinite(area.width()*area.height()))throw std::runtime_error("Invalid SVG compositing bounds");
            const qreal scale=std::min<qreal>(2,std::sqrt(16.*1024*1024/(area.width()*area.height())));
            const QRect box=QTransform::fromScale(scale,scale).mapRect(area).toAlignedRect();
            if(box.width()>16384||box.height()>16384)throw std::runtime_error("SVG compositing exceeds the image size limit");
            area=QRectF(box.x()/scale,box.y()/scale,box.width()/scale,box.height()/scale);
            QImage pixels(box.size(),OmaColor::PaintFormat);if(pixels.isNull())throw std::runtime_error("Cannot allocate SVG compositing pixels");pixels.fill(Qt::transparent);
            { QPainter painter(&pixels);RenderOptions render;render.view=QTransform::fromScale(scale,scale);render.view.translate(-area.x(),-area.y());
              render.drawArtboards=true;render.checkerboard=false;render.baseDir=doc.resourceBaseDir();bool stopped=false;render.stopAfter=node;render.stopFlag=&stopped;
              SceneRenderer::render(painter,doc,render); }
            pixels=OmaColor::output(pixels,OmaColor::linearSpace(doc.colorProfile),"sRGB").convertToFormat(QImage::Format_RGBA64);pixels.setColorSpace(OmaColor::iccSpace("sRGB"));
            QByteArray bytes;QBuffer buffer(&bytes);buffer.open(QIODevice::WriteOnly);
            if(!pixels.save(&buffer,"PNG"))throw std::runtime_error("Cannot encode SVG compositing appearance");
            bool invertible=true;const auto parent=node->parent?node->parent->worldTransform().inverted(&invertible):QTransform();
            if(!invertible)throw std::runtime_error("Cannot place SVG compositing appearance in a singular group");
            NodeProps image;image.type=NodeType::Image;image.id=node->id;image.name=node->name;image.rect=area;image.transform=parent;
            image.href="data:image/png;base64,"+QString::fromLatin1(bytes.toBase64());image.style.fill=Paint::none();
            replacements.emplace_back(node,std::move(image));return;
        }
        for(const auto &child:node->children)self(self,child.get());
    };
    walk(walk,doc.root());
    for(auto &[node,props]:replacements){node->setProps(props);node->children.clear();}
}

// Illustrator re-anchors SVG pattern swatches to its internal canvas. Shared
// tile instances express the same lattice without relying on that origin.
struct PortablePatterns {
    Document &doc;
    std::vector<Node *> &roots;
    QMap<QString, QString> tiles;
    int instances = 0;

    QString clip(const QPainterPath &path) {
        ClipDef def; def.content = std::make_shared<Node>(NodeType::Group);
        auto shape = std::make_unique<Node>(NodeType::Path);
        shape->path = PathData::fromPainterPath(path); shape->style.fillRule = path.fillRule();
        def.content->appendChild(std::move(shape));
        const QString id = doc.nextId("tileClip"); doc.clips.insert(id, def); return id;
    }
    std::unique_ptr<Node> paint(const Paint &paint, const QPainterPath &path, const QRectF &bbox) {
        const auto it = doc.patterns.constFind(paint.ref);
        if (it == doc.patterns.cend() || !it->content) return {};
        const PatternDef &def = *it;
        // The lattice below is a plain grid. A brick or hex tiling keeps the
        // canvas picture through the image fallback instead.
        if (!def.tileType.isEmpty() && def.tileType != QLatin1String("grid")) return {};
        const QRectF tile = def.tileRect(bbox);
        if (!(tile.width() > 0 && tile.height() > 0)) return std::make_unique<Node>(NodeType::Group);
        const QTransform matrix = def.patternTransform * paint.patternTransform;
        bool valid = false; const QTransform inverse = matrix.inverted(&valid);
        if (!valid || !matrix.isAffine()) return {};
        const QRectF area = inverse.mapRect(path.boundingRect());
        const qreal x0 = std::floor((area.left()-tile.x())/tile.width()), x1 = std::ceil((area.right()-tile.x())/tile.width());
        const qreal y0 = std::floor((area.top()-tile.y())/tile.height()), y1 = std::ceil((area.bottom()-tile.y())/tile.height());
        const qreal count = (x1-x0)*(y1-y0);
        if (!std::isfinite(count) || count < 0 || count > 20000-instances || std::abs(x0)>1e9 || std::abs(y0)>1e9) return {};
        const QTransform content = def.content->transform * def.contentTransform(bbox);
        const QString key = paint.ref + '|' + QString::number(tile.width(), 'g', 17) + '|' + QString::number(tile.height(), 'g', 17)
            + '|' + SvgIo::transformToSvg(content, 12);
        QString symbol = tiles.value(key);
        if (symbol.isEmpty()) {
            if (tiles.size() >= 1024) return {};
            SymbolDef shared; shared.content = std::make_shared<Node>(NodeType::Group); shared.content->owner = &doc;
            QPainterPath box; box.addRect(QRectF(QPointF(), tile.size()));
            auto tileGroup = std::make_unique<Node>(NodeType::Group); tileGroup->clipRef = clip(box);
            auto artwork = def.content->clone(); artwork->transform = content;
            // The pattern renderer applies the container transform and paints
            // its children; presentation inheritance is already in each child.
            artwork->style = Style(); artwork->clipRef.clear(); artwork->maskRef.clear();
            std::vector<Node *> all{artwork.get()}; artwork->collect(all);
            for (Node *n : all) n->id.clear();
            tileGroup->appendChild(std::move(artwork)); shared.content->appendChild(std::move(tileGroup));
            symbol = doc.nextId("patternTile"); doc.symbols.insert(symbol, shared); tiles.insert(key, symbol);
            roots.push_back(shared.content.get());
        }
        auto group = std::make_unique<Node>(NodeType::Group); group->owner = &doc;
        group->clipRef = clip(path); group->style.opacity = paint.opacity;
        for (qint64 y=qint64(y0); y<qint64(y1); ++y) for (qint64 x=qint64(x0); x<qint64(x1); ++x) {
            auto use = std::make_unique<Node>(NodeType::Use); use->symbolRef = symbol;
            use->transform = QTransform::fromTranslate(tile.x()+x*tile.width(), tile.y()+y*tile.height()) * matrix;
            group->appendChild(std::move(use)); ++instances;
        }
        return group;
    }
    void walk(Node *node) {
        const Style style = node->style;
        const bool leaf = node->type == NodeType::Rect || node->type == NodeType::Ellipse || node->type == NodeType::Path
            || node->type == NodeType::Line || node->type == NodeType::Text;
        if (leaf && (style.fill.isPattern() || style.stroke.paint.isPattern())) {
            const auto *clipDef = doc.clipFor(node, false), *mask = doc.clipFor(node, true);
            bool simple = node->type != NodeType::Group && node->type != NodeType::Layer && node->type != NodeType::Use
                && style.effects.isEmpty() && style.fillEffects.isEmpty() && style.strokeEffects.isEmpty() && style.extras.isEmpty()
                && !node->brush.isValid() && !style.stroke.variable() && !style.stroke.hasMarkers()
                && !(clipDef && clipDef->objectBounds) && !(mask && (mask->objectBounds || mask->regionObjectBounds))
                && !(node->type == NodeType::Text && node->text.hasRuns());
            const QPainterPath path = node->paintPath();
            std::unique_ptr<Node> fill, stroke;
            if (simple) {
                const auto row = [&](bool isStroke) -> std::unique_ptr<Node> {
                    const Paint &p = isStroke ? style.stroke.paint : style.fill;
                    if (p.kind == Paint::None || (!isStroke && node->type == NodeType::Line)) return std::make_unique<Node>(NodeType::Group);
                    if (p.isPattern()) return paint(p, isStroke ? Geometry::strokeOutline(path, style.stroke) : path, path.boundingRect());
                    auto copy = node->clone(); copy->id.clear(); copy->transform = {}; copy->style.opacity = 1; copy->style.blend.clear();
                    copy->clipRef.clear(); copy->maskRef.clear();
                    if (isStroke) copy->style.fill = Paint::none(); else copy->style.stroke.paint = Paint::none();
                    return copy;
                };
                fill = row(false); stroke = row(true); simple = fill && stroke;
            }
            if (simple) {
                NodeProps group; group.type = NodeType::Group; group.id = node->id; group.name = node->name; group.visible = node->visible;
                group.transform = node->transform; group.style.opacity = style.opacity; group.style.blend = style.blend;
                group.clipRef = node->clipRef; group.maskRef = node->maskRef;
                node->setProps(group); node->children.clear();
                node->appendChild(style.strokeBelow ? std::move(stroke) : std::move(fill));
                node->appendChild(style.strokeBelow ? std::move(fill) : std::move(stroke));
            } else if (auto image = portableBrushImage(node, doc)) { node->setProps(image->props()); node->children.clear(); }
        }
        for (const auto &child : node->children) walk(child.get());
    }
};
}

namespace {
// Illustrator places a mask in page coordinates: it ignores every transform
// above the masked object, so under a flipped or moved layer the mask lands
// somewhere else and the object vanishes. For each such object the export
// cancels the transforms above it on a wrapper that carries the mask, and
// restores them just inside. The mask itself is copied into page coordinates.
// Other readers get the same picture; the open document is not touched.
void portableMasks(Document &doc) {
    std::vector<Node *> nodes; doc.root()->collect(nodes);
    for (Node *node : nodes) {
        Node *parent = node->parent;
        if (node->maskRef.isEmpty() || !parent) continue;
        const auto def = doc.clips.constFind(node->maskRef);
        if (def == doc.clips.constEnd() || !def->isMask || !def->content || def->objectBounds || !def->content->transform.isIdentity()) continue;
        const QTransform outer = parent->worldTransform();
        bool invertible = false; const QTransform back = outer.inverted(&invertible);
        if (outer.isIdentity() || !outer.isAffine() || !invertible) continue;
        const QTransform whole = node->transform * outer;
        ClipDef placed = def->deepCopy();
        auto moved = std::make_unique<Node>(NodeType::Group); moved->owner = &doc; moved->transform = whole;
        while (placed.content->childCount()) moved->appendChild(placed.content->takeChild(0));
        { std::vector<Node *> inside{moved.get()}; moved->collect(inside); for (Node *n : inside) n->id.clear(); }
        placed.content->appendChild(std::move(moved));
        placed.region = whole.mapRect(def->hasRegion && !def->regionObjectBounds ? def->region : def->regionRect(SceneRenderer::visualLocalBounds(node)));
        placed.hasRegion = true; placed.regionObjectBounds = false;
        const QString id = doc.nextId("placedMask"); doc.clips.insert(id, placed);
        const int index = node->indexInParent();
        auto self = parent->takeChild(index);
        auto wrapper = std::make_unique<Node>(NodeType::Group); wrapper->owner = &doc; wrapper->id = doc.nextId("masked");
        wrapper->transform = back; wrapper->maskRef = id;
        wrapper->style.blend = self->style.blend; self->style.blend.clear(); self->maskRef.clear();
        auto restored = std::make_unique<Node>(NodeType::Group); restored->owner = &doc; restored->id = doc.nextId("masked"); restored->transform = outer;
        restored->appendChild(std::move(self)); wrapper->appendChild(std::move(restored));
        parent->insertChild(index, std::move(wrapper));
    }
}
}

QString Exporter::svgText(const Document &doc, const SvgOptions &opt, QString *error) {
    try {
    QString svg;
    if (opt.portableAppearance || opt.outlineText) {
        DocumentSnapshot snapshot(doc, {});
        while (!snapshot.step()) {}
        if (!snapshot.error().isEmpty()) throw std::runtime_error(snapshot.error().toStdString());
        auto copy = snapshot.take();
        if (opt.portableAppearance) {
            portableCompositing(*copy);
            // The snapshot owns every definition, so expansion cannot alter the
            // editable document or another export's symbol/pattern sources.
            std::vector<Node *> roots{copy->root()};
            for (const auto &def : copy->symbols) if (def.content) roots.push_back(def.content.get());
            for (const auto &def : copy->patterns) if (def.content) roots.push_back(def.content.get());
            for (const auto &def : copy->clips) if (def.content) roots.push_back(def.content.get());
            for (auto *root : roots) portableTree(root, *copy);
            // Path guides are a drawing aid: they stay in the editable file only.
            LiveObjects::dropGuides(*copy);
            for (auto *root : roots) {
                std::vector<Node *> nodes; root->collect(nodes);
                for (auto *node : nodes) {
                    portableGradient(node->style.fill, *copy); portableGradient(node->style.stroke.paint, *copy);
                    for (auto &item : node->style.extras) portableGradient(item.activePaint(), *copy);
                }
            }
            for (auto &paint : copy->gradients) portableGradient(paint, *copy);
            std::vector<Node *> patternRoots{copy->root()};
            for (const auto &def : copy->symbols) if (def.content) patternRoots.push_back(def.content.get());
            for (const auto &def : copy->patterns) if (def.content) patternRoots.push_back(def.content.get());
            for (const auto &def : copy->clips) if (def.content && def.isMask) patternRoots.push_back(def.content.get());
            PortablePatterns patterns{*copy, patternRoots, {}, 0};
            for (size_t i=0; i<patternRoots.size(); ++i) patterns.walk(patternRoots[i]);
            for (const auto &def : copy->symbols) if (def.content) roots.push_back(def.content.get());
            // Illustrator sizes a viewBox symbol from its first instance and
            // ignores later use width/height. Express our complete mapping in
            // the instance transform, including nested definitions, before
            // removing any viewBox. The editable source remains untouched.
            QSet<Node *> seen;
            for (auto *root : roots) {
                std::vector<Node *> all; root->collect(all);
                for (Node *node : all) if (!seen.contains(node)) {
                    seen.insert(node);
                    if (node->type != NodeType::Use || node->symbolRef.isEmpty()) continue;
                    node->transform = copy->useTransform(node) * node->transform;
                    node->rect = {};
                }
            }
            for (auto it = copy->symbols.begin(); it != copy->symbols.end(); ++it) it->viewBox = {};
            portableMasks(*copy);
        }
        if (opt.outlineText) {
            std::vector<Node *> all; copy->root()->collect(all);
            for (const auto &def : copy->symbols) if (def.content) def.content->collect(all);
            for (const auto &def : copy->patterns) if (def.content) def.content->collect(all);
            for (const auto &def : copy->clips) if (def.content) def.content->collect(all);
            for (Node *n : all) {
                if (n->type != NodeType::Text) continue;
                if (n->name.isEmpty()) n->name = QStringLiteral("Text");
                outlinePortableText(n, *copy);
            }
        }
        svg = SvgIo::write(*copy, opt.outputPath);
    } else svg = SvgIo::write(doc, opt.outputPath);
    if (opt.minify) {
        // Text-span separators and xml:space content are artwork, not XML
        // indentation. Tokenize so minification cannot join words together.
        QString compact;
        QXmlStreamReader reader(svg); QXmlStreamWriter writer(&compact);
        QList<bool> preserve{false}; int textDepth = 0;
        while (!reader.atEnd()) {
            ReadBudget::checkpoint(); reader.readNext();
            if (reader.isStartElement()) {
                const auto space = reader.attributes().value(QStringLiteral("http://www.w3.org/XML/1998/namespace"), QStringLiteral("space"));
                preserve << (space == QLatin1String("preserve") ? true : space == QLatin1String("default") ? false : preserve.last());
                if (reader.name() == QLatin1String("text")) ++textDepth;
            }
            if (!(reader.isWhitespace() && !reader.isCDATA() && !textDepth && !preserve.last())) writer.writeCurrentToken(reader);
            if (reader.isEndElement()) {
                if (reader.name() == QLatin1String("text")) --textDepth;
                if (preserve.size() > 1) preserve.removeLast();
            }
        }
        if (!reader.hasError()) svg = compact.trimmed();
    }
    return svg;
    } catch (const std::exception &e) {
        if (error) *error = QString::fromUtf8(e.what());
        return {};
    }
}

QByteArray Exporter::gzip(const QByteArray &data, QString *error) {
    z_stream zs{};
    if (deflateInit2(&zs, Z_BEST_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) { if (error) *error = QStringLiteral("zlib init failed"); return {}; }
    QByteArray out;
    out.resize(int(deflateBound(&zs, uLong(data.size()))));
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.constData()));
    zs.avail_in = uInt(data.size());
    zs.next_out = reinterpret_cast<Bytef *>(out.data());
    zs.avail_out = uInt(out.size());
    const int rc = deflate(&zs, Z_FINISH);
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) { if (error) *error = QStringLiteral("zlib deflate failed"); return {}; }
    out.resize(int(zs.total_out));
    return out;
}

QByteArray Exporter::gunzip(const QByteArray &data, QString *error) {
    z_stream zs{};
    if (inflateInit2(&zs, 15 + 32) != Z_OK) { if (error) *error = QStringLiteral("zlib init failed"); return {}; }   // +32: gzip or zlib header, detected
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.constData()));
    zs.avail_in = uInt(data.size());
    QByteArray out;
    QByteArray chunk(1 << 16, Qt::Uninitialized);
    int rc = Z_OK;
    while (rc != Z_STREAM_END) {
        zs.next_out = reinterpret_cast<Bytef *>(chunk.data());
        zs.avail_out = uInt(chunk.size());
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END) { inflateEnd(&zs); if (error) *error = QStringLiteral("zlib inflate failed"); return {}; }
        out.append(chunk.constData(), chunk.size() - int(zs.avail_out));
        if (out.size() > (256 << 20)) { inflateEnd(&zs); if (error) *error = QStringLiteral("compressed SVG too large"); return {}; }
    }
    inflateEnd(&zs);
    return out;
}
