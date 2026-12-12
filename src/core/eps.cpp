#include "color/colorpipeline.h"
// EPS export: a hand-written PostScript writer, Level 3, in the
// Illustrator 8 file format dialect so Illustrator reads it as native
// artwork: layers, solid fills, strokes, clips, linear and radial gradients,
// text and opaque images stay native objects. Supported plain-path patterns
// stay patterns. Blend modes, masks, meshes, translucent gradients and effects
// are flattened the way a print flattener does it: the object's region is
// rendered with everything beneath it and embedded as an opaque image at the
// chosen dpi, and the objects above it carry on as vectors.
#include "exporter.h"
#include "aitext.h"
#include "aiprivate.h"
#include "brushes.h"
#include "effects.h"
#include "geometry.h"
#include "liveobjects.h"
#include <cstdio>
#include <QElapsedTimer>
#include <functional>
#include "devicecmyk.h"
#include "renderer.h"
#include "printpdf.h"
#include "printcolor.h"
#include "pdfblend.h"
#include "pdfdevicen.h"
#include "textlayout.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRawFont>
#include <QScopedValueRollback>
#include <QSet>
#include <QDateTime>
#include <QFileInfo>
#include <QSaveFile>
#include <QColorSpace>
#include <QXmlStreamReader>
#include <QtEndian>
#include <QUuid>
#include <algorithm>
#include <cmath>

namespace {

QString num(qreal v, int precision = 3) {
    if (!std::isfinite(v)) v = 0;
    QString s = QString::number(v, 'f', precision);
    if (s.contains(QLatin1Char('.'))) { while (s.endsWith(QLatin1Char('0'))) s.chop(1); if (s.endsWith(QLatin1Char('.'))) s.chop(1); }
    if (s == QLatin1String("-0")) s = QStringLiteral("0");
    return s;
}
QString mat(const QTransform &t) {
    return QStringLiteral("[%1 %2 %3 %4 %5 %6]").arg(num(t.m11(), 8), num(t.m12(), 8), num(t.m21(), 8), num(t.m22(), 8), num(t.dx(), 8), num(t.dy(), 8));
}
// The document colour mode of the Illustrator 8 writer running on this
// thread. Illustrator decides a legacy file's mode by the colour operators
// it uses: k/K make a CMYK document, Xa/XA an RGB one.
thread_local bool t_cmykDocument = false;
thread_local bool t_nativeAi = false;
thread_local const PdfBlend::Colors *t_profileColors = nullptr;
thread_local QString t_profileSpace;
// A colour's inks alone, for a CMYK document.
QString cmykOnly(const QColor &c) {
    if (t_profileColors) {
        const auto ink=t_profileColors->fromPreview(c,t_profileSpace);
        return QStringLiteral("%1 %2 %3 %4").arg(num(ink[0],12),num(ink[1],12),num(ink[2],12),num(ink[3],12));
    }
    if (t_nativeAi) {
        // The public PDF and native editing stream must use the same press
        // conversion. Existing source ink operands bypass this conversion.
        const auto ink = PrintColor::toCmyk(c, QStringLiteral("sRGB"));
        return QStringLiteral("%1 %2 %3 %4").arg(num(ink.c, 4), num(ink.m, 4), num(ink.y, 4), num(ink.k, 4));
    }
    const auto ink = DeviceCmyk::fromRgb(std::clamp<qreal>(c.redF(), 0, 1), std::clamp<qreal>(c.greenF(), 0, 1), std::clamp<qreal>(c.blueF(), 0, 1));
    return QStringLiteral("%1 %2 %3 %4").arg(num(ink[0], 4), num(ink[1], 4), num(ink[2], 4), num(ink[3], 4));
}
// Illustrator 8 colour operators take CMYK and RGB together: the CMYK is a
// plain conversion of the RGB, which is what Illustrator uses in an RGB
// document.
QString cmykRgb(const QColor &c) {
    const qreal r = std::clamp<qreal>(c.redF(), 0, 1), g = std::clamp<qreal>(c.greenF(), 0, 1), b = std::clamp<qreal>(c.blueF(), 0, 1);
    const qreal k = 1 - std::max({r, g, b});
    const auto ink = [k](qreal v) { return k >= 1 - 1e-9 ? qreal(0) : (1 - v - k) / (1 - k); };
    return QStringLiteral("%1 %2 %3 %4 %5 %6 %7").arg(num(ink(r), 4), num(ink(g), 4), num(ink(b), 4), num(k, 4), num(r, 4), num(g, 4), num(b, 4));
}
// The PostScript name of a family this machine lacks, in the form the
// common families use (Illustrator finds its fonts by that name); other
// families get the family name with the usual style suffix.
QByteArray requestedPostScriptName(const QString &family, bool bold, bool italic) {
    struct Names { const char *family, *regular, *bold, *italic, *boldItalic; };
    static const Names known[] = {
        {"Arial", "ArialMT", "Arial-BoldMT", "Arial-ItalicMT", "Arial-BoldItalicMT"},
        {"Times New Roman", "TimesNewRomanPSMT", "TimesNewRomanPS-BoldMT", "TimesNewRomanPS-ItalicMT", "TimesNewRomanPS-BoldItalicMT"},
        {"Courier New", "CourierNewPSMT", "CourierNewPS-BoldMT", "CourierNewPS-ItalicMT", "CourierNewPS-BoldItalicMT"},
        {"Helvetica", "Helvetica", "Helvetica-Bold", "Helvetica-Oblique", "Helvetica-BoldOblique"},
        {"Helvetica Neue", "HelveticaNeue", "HelveticaNeue-Bold", "HelveticaNeue-Italic", "HelveticaNeue-BoldItalic"},
        {"Times", "Times-Roman", "Times-Bold", "Times-Italic", "Times-BoldItalic"},
        {"Courier", "Courier", "Courier-Bold", "Courier-Oblique", "Courier-BoldOblique"},
        {"Georgia", "Georgia", "Georgia-Bold", "Georgia-Italic", "Georgia-BoldItalic"},
        {"Verdana", "Verdana", "Verdana-Bold", "Verdana-Italic", "Verdana-BoldItalic"},
        {"Trebuchet MS", "TrebuchetMS", "TrebuchetMS-Bold", "TrebuchetMS-Italic", "Trebuchet-BoldItalic"},
        {"Myriad Pro", "MyriadPro-Regular", "MyriadPro-Bold", "MyriadPro-It", "MyriadPro-BoldIt"},
        {"Minion Pro", "MinionPro-Regular", "MinionPro-Bold", "MinionPro-It", "MinionPro-BoldIt"},
        {"Calibri", "Calibri", "Calibri-Bold", "Calibri-Italic", "Calibri-BoldItalic"},
        {"Cambria", "Cambria", "Cambria-Bold", "Cambria-Italic", "Cambria-BoldItalic"},
        {"Tahoma", "Tahoma", "Tahoma-Bold", "Tahoma", "Tahoma-Bold"},
        {"Futura", "Futura-Medium", "Futura-Bold", "Futura-MediumItalic", "Futura-CondensedExtraBold"},
        {"Gill Sans", "GillSans", "GillSans-Bold", "GillSans-Italic", "GillSans-BoldItalic"},
        {"Palatino", "Palatino-Roman", "Palatino-Bold", "Palatino-Italic", "Palatino-BoldItalic"},
        {"Comic Sans MS", "ComicSansMS", "ComicSansMS-Bold", "ComicSansMS", "ComicSansMS-Bold"},
        {"Impact", "Impact", "Impact", "Impact", "Impact"},
    };
    for (const Names &n : known)
        if (family.compare(QLatin1String(n.family), Qt::CaseInsensitive) == 0) return bold && italic ? n.boldItalic : bold ? n.bold : italic ? n.italic : n.regular;
    QString name = family; name.remove(QLatin1Char(' '));
    if (bold || italic) name += QStringLiteral("-") + (bold ? QStringLiteral("Bold") : QString()) + (italic ? QStringLiteral("Italic") : QString());
    return name.toLatin1();
}
// PostScript glyph names for the characters beyond ASCII that text objects
// can carry: Latin-1 and the usual typographic extras. A TZ encoding maps
// the byte codes used in the file to these names.
QByteArray glyphNameFor(ushort u) {
    static const QHash<ushort, QByteArray> names = [] {
        QHash<ushort, QByteArray> h;
        static const char *latin[] = {"space", "exclamdown", "cent", "sterling", "currency", "yen", "brokenbar", "section", "dieresis", "copyright", "ordfeminine", "guillemotleft", "logicalnot", "hyphen", "registered", "macron",
            "degree", "plusminus", "twosuperior", "threesuperior", "acute", "mu", "paragraph", "periodcentered", "cedilla", "onesuperior", "ordmasculine", "guillemotright", "onequarter", "onehalf", "threequarters", "questiondown",
            "Agrave", "Aacute", "Acircumflex", "Atilde", "Adieresis", "Aring", "AE", "Ccedilla", "Egrave", "Eacute", "Ecircumflex", "Edieresis", "Igrave", "Iacute", "Icircumflex", "Idieresis", "Eth", "Ntilde", "Ograve", "Oacute",
            "Ocircumflex", "Otilde", "Odieresis", "multiply", "Oslash", "Ugrave", "Uacute", "Ucircumflex", "Udieresis", "Yacute", "Thorn", "germandbls", "agrave", "aacute", "acircumflex", "atilde", "adieresis", "aring", "ae",
            "ccedilla", "egrave", "eacute", "ecircumflex", "edieresis", "igrave", "iacute", "icircumflex", "idieresis", "eth", "ntilde", "ograve", "oacute", "ocircumflex", "otilde", "odieresis", "divide", "oslash", "ugrave",
            "uacute", "ucircumflex", "udieresis", "yacute", "thorn", "ydieresis"};
        for (int i = 160; i <= 255; ++i) h.insert(ushort(i), latin[i - 160]);
        static const std::pair<ushort, const char *> extra[] = {{0x0152, "OE"}, {0x0153, "oe"}, {0x0160, "Scaron"}, {0x0161, "scaron"}, {0x0178, "Ydieresis"}, {0x017D, "Zcaron"}, {0x017E, "zcaron"}, {0x0192, "florin"},
            {0x02C6, "circumflex"}, {0x02DC, "tilde"}, {0x2013, "endash"}, {0x2014, "emdash"}, {0x2018, "quoteleft"}, {0x2019, "quoteright"}, {0x201A, "quotesinglbase"}, {0x201C, "quotedblleft"}, {0x201D, "quotedblright"},
            {0x201E, "quotedblbase"}, {0x2020, "dagger"}, {0x2021, "daggerdbl"}, {0x2022, "bullet"}, {0x2026, "ellipsis"}, {0x2030, "perthousand"}, {0x2039, "guilsinglleft"}, {0x203A, "guilsinglright"}, {0x20AC, "Euro"},
            {0x2122, "trademark"}, {0x2212, "minus"}, {0x2215, "fraction"}, {0xFB01, "fi"}, {0xFB02, "fl"}, {0x0131, "dotlessi"}, {0x0141, "Lslash"}, {0x0142, "lslash"}, {0x02D8, "breve"}, {0x02D9, "dotaccent"},
            {0x02DA, "ring"}, {0x02DB, "ogonek"}, {0x02DD, "hungarumlaut"}, {0x02C7, "caron"}};
        for (const auto &e : extra) h.insert(e.first, e.second);
        return h;
    }();
    return names.value(u);
}
QString colorOp(bool stroke) { return t_cmykDocument ? (stroke ? QStringLiteral(" K\n") : QStringLiteral(" k\n")) : (stroke ? QStringLiteral(" XA\n") : QStringLiteral(" Xa\n")); }
QString rgb(const QColor &c, bool stroke = false) { return (t_cmykDocument ? cmykOnly(c) : cmykRgb(c)) + colorOp(stroke); }
bool near(const QPointF &a, const QPointF &b) { return (a - b).manhattanLength() < 1e-6; }
// A PostScript string: parentheses and backslashes escaped, non-ASCII dropped
// (Illustrator 8 strings are single-byte in the platform encoding).
QString psString(const QString &text) {
    QString out;
    if (t_nativeAi) {
        // Modern Illustrator strings are UTF-8 bytes. Octal escapes keep the
        // editing program ASCII without dropping names or changing delimiters.
        for (const uchar byte:text.toUtf8()) {
            if (byte<32 || byte>126) out+=QLatin1Char('\\')+QString::number(byte,8).rightJustified(3,QLatin1Char('0'));
            else { if (byte=='\\' || byte=='(' || byte==')') out+=QLatin1Char('\\'); out+=QLatin1Char(byte); }
        }
        return out;
    }
    for (const QChar &ch : text) {
        if (ch == QLatin1Char('\r')) { out += QStringLiteral("\\r"); continue; }   // a line break in a text object
        if (ch.unicode() < 32 || ch.unicode() > 126) continue;
        if (ch == QLatin1Char('\\') || ch == QLatin1Char('(') || ch == QLatin1Char(')')) out += QLatin1Char('\\');
        out += ch;
    }
    return out;
}

// Illustrator's h/H operators mark masks. Ordinary paths close with f/s;
// h before f would turn otherwise opaque artwork into clipping.
// A compound path (several subpaths painted as one) is bracketed by *u/*U
// unless the caller brackets it itself.
QString pathOps(const QPainterPath &path, const QString &paint = {}, bool bracketCompound = true, int precision = 3, const QList<bool> &closedContours = {}, const QStringList &postfix = {}, bool clipping = false) {
    QString out; QPointF start; bool closed = false; int contour = -1;
    int subpaths = 0;
    for (int i=0; i<path.elementCount(); ++i) subpaths += path.elementAt(i).isMoveTo();
    const bool bracket = bracketCompound && !paint.isEmpty() && (subpaths > 1 || !postfix.isEmpty());
    if (bracket) out += QStringLiteral("*u\n");
    auto finish = [&] {
        if (contour >= 0 && contour < closedContours.size()) closed = closedContours[contour];
        if(clipping && contour==subpaths-1)out+=closed ? QStringLiteral("h\nW\n") : QStringLiteral("H\nW\n");
        if (paint == QLatin1String("f\n")) out += closed ? QStringLiteral("f\n") : QStringLiteral("F\n");
        else if (paint == QLatin1String("S\n")) out += closed ? QStringLiteral("s\n") : QStringLiteral("S\n");
        else if (paint == QLatin1String("b\n")) out += closed ? QStringLiteral("b\n") : QStringLiteral("B\n");
        else if (paint == QLatin1String("n\n")) out += closed ? QStringLiteral("n\n") : QStringLiteral("N\n");
        else out += paint;
        if (!paint.isEmpty() && contour >= 0) out += postfix.value(contour);
    };
    for (int i=0; i<path.elementCount(); ++i) {
        const auto e = path.elementAt(i);
        if (e.isMoveTo()) {
            if (i) finish();
            ++contour; start = QPointF(e); closed = false;
            out += QStringLiteral("%1 %2 m\n").arg(num(e.x,precision), num(e.y,precision));
        } else if (e.isLineTo()) {
            out += QStringLiteral("%1 %2 L\n").arg(num(e.x,precision), num(e.y,precision));
            closed = near(QPointF(e), start);
        } else if (e.isCurveTo() && i+2 < path.elementCount()) {
            const auto c2=path.elementAt(i+1), end=path.elementAt(i+2); i+=2;
            out += QStringLiteral("%1 %2 %3 %4 %5 %6 c\n").arg(num(e.x,precision),num(e.y,precision),num(c2.x,precision),num(c2.y,precision),num(end.x,precision),num(end.y,precision));
            closed = near(QPointF(end), start);
        }
    }
    finish();
    if (bracket) out += QStringLiteral("*U\n");
    return out;
}

bool imageOpaque(const QImage &img) {
    if (!img.hasAlphaChannel()) return true;
    const QImage a = img.convertToFormat(QImage::Format_ARGB32);
    for (int y = 0; y < a.height(); ++y) {
        const QRgb *row = reinterpret_cast<const QRgb *>(a.constScanLine(y));
        for (int x = 0; x < a.width(); ++x) if (qAlpha(row[x]) != 255) return false;
    }
    return true;
}

bool translucent(const Paint &p) {
    if (p.kind == Paint::None) return false;
    if (p.opacity < 0.999) return true;
    if (p.kind == Paint::Color) return p.color.alphaF() < 0.999;
    if (p.isGradient()) { for (const GradientStop &s : p.stops) if (s.color.alphaF() < 0.999) return true; }
    return false;
}
qreal uniformAlpha(const Paint &p) {
    qreal alpha = p.kind == Paint::Color ? p.color.alphaF() : 1;
    if (p.isGradient() && !p.stops.isEmpty()) {
        alpha = p.stops.first().color.alphaF();
        for (const auto &stop : p.stops) if (std::abs(stop.color.alphaF() - alpha) > 1e-6) return -1;
    }
    return p.opacity * alpha;
}
int nativeBlend(const QString &blend) {
    static const QStringList names = {QString(), "multiply", "screen", "overlay", "soft-light", "hard-light", "color-dodge", "color-burn", "darken", "lighten", "difference", "exclusion", "hue", "saturation", "color", "luminosity"};
    return blend == QLatin1String("normal") ? 0 : names.indexOf(blend);
}
thread_local QString t_nativeInstanceSpace;
QString nativeTransparencySpace(const Node *n, const Document &doc) {
    // Illustrator's native artwork composites document-space samples. Retain
    // live states only when that is also the source's compositing space.
    QString source;
    for (const Node *at = n; at; at = at->parent) {
        const auto group = QJsonDocument::fromJson(QByteArray::fromBase64(at->extraAttrs.value("omavector:pdf-group", at->extraAttrs.value("omavector:pdf-context")).toLatin1())).object();
        if (group.value("knockout").toBool()) return QStringLiteral("knockout");
        if (source.isEmpty()) source=group.value("space").toString();
        const QString space = at->extraAttrs.value("color-interpolation");
        if (source.isEmpty() && !space.isEmpty()) source=space==QLatin1String("sRGB") ? QStringLiteral("rgb") : space;
    }
    // Definition nodes have their own parent chain. Their unspecified colour
    // context is inherited from the instance being traversed on the page.
    if(source.isEmpty())source=t_nativeInstanceSpace;
    if(source.isEmpty())source=doc.rootAttrs.value("omavector:svg-compositing")==QLatin1String("sRGB") ? QStringLiteral("rgb") : QStringLiteral("linearRGB");
    return source;
}
bool nativeTransparency(const Node *n, const Document &doc) {
    if (!t_nativeAi || !n->style.extras.isEmpty() || !n->style.effects.isEmpty()) return false;
    const QString source=nativeTransparencySpace(n,doc);
    if(source==QLatin1String("knockout"))return false;
    const QString target=t_profileSpace.isEmpty() ? QStringLiteral("rgb") : t_profileSpace;
    if(source==target)return true;
    if(t_profileColors && t_profileColors->channels(target)!=3)return false;
    return source==target || PdfBlend::sameRgbSpace(source,target,doc.defsXml);
}

bool nativeImageSource(const Node *n,const PdfBlend::Colors &colors,const QString &space,PdfBlend::ProcessImage *result=nullptr) {
    const auto image=colors.processImage(n);
    if(!image.valid() || (image.channels!=1 && image.channels!=3 && image.channels!=4))return false;
    // XI uses the document's process profiles. Do not reinterpret another ICC
    // profile or reduce genuine 16-bit source samples to eight bits.
    if(image.channels==1) {
        if(image.space!="gray" || colors.channels(space)!=3)return false;
    } else if(image.space!=space &&
       !PdfBlend::sameRgbSpace(image.space,space,n->document() ? n->document()->defsXml : QString()))return false;
    for(int y=0;y<image.components.height();++y) {
        const auto row=reinterpret_cast<const QRgba64 *>(image.components.constScanLine(y));
        const auto alpha=reinterpret_cast<const quint16 *>(image.coverage.constScanLine(y));
        for(int x=0;x<image.components.width();++x) {
            const quint16 samples[]={row[x].red(),row[x].green(),row[x].blue(),row[x].alpha()};
            if(!image.graySamples.isNull()) {
                if(reinterpret_cast<const quint16 *>(image.graySamples.constScanLine(y))[x]%257 || (!image.grayAlpha && alpha[x]!=65535))return false;
            } else for(int c=0;c<image.channels;++c)if(samples[c]%257)return false;
            if(image.channels==1 && (samples[1] || samples[2] || samples[3]))return false;
            if(alpha[x]%257)return false;
        }
    }
    if(result)*result=image;
    return true;
}

QTransform gradientSpace(const Paint &p, const QRectF &bbox) {
    const QTransform units = p.objectBounds ? QTransform(std::max<qreal>(bbox.width(), 1e-6), 0, 0, std::max<qreal>(bbox.height(), 1e-6), bbox.x(), bbox.y()) : QTransform();
    return p.gradientTransform * units;
}
struct NativeGradientStop {
    GradientStop stop;
    PdfBlend::Components components;
    int sample = -1;
    double midpoint = 50;  // Illustrator's Midpoint to the next stop
    QString process;
    PdfBlend::Components processBase{};
    double tint = 1;
    int processChannels = 0;
    bool spot = false;
};
// A retained source is usable only while it still describes every current
// preview stop. Keep source channels paired with their offsets when sorting;
// converting the preview back to inks loses both precision and separations.
bool nativeGradientSource(const Paint &p, bool cmykDocument, QList<NativeGradientStop> *result = nullptr,
                          const PdfBlend::Colors *colors = nullptr, const QString &target = {}) {
    if (!p.isGradient() || p.stops.size() < 2 || p.stops.size() > 4096 || p.pdfSource.isEmpty()
        || p.pdfSource.size() > 8 * 1024 * 1024 || p.interpolation != QLatin1String("sRGB")) return false;
    const auto decoded = QByteArray::fromBase64Encoding(p.pdfSource.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded) return false;
    const auto data = QJsonDocument::fromJson(decoded.decoded).object();
    const auto samples = data.value("samples").toArray();
    const QString space = data.value("space").toString();
    if (data.contains("inkGradient")) {
        const PdfBlend::Colors fallback;
        const auto &sourceColors=colors ? *colors : fallback;
        const auto recipe=PdfBlend::readInkGradient(p,sourceColors);
        const int channels=cmykDocument ? 4 : 3;
        if (recipe.stops.isEmpty() || sourceColors.channels(recipe.space)!=channels
            || (!target.isEmpty() && recipe.space!=target && !(cmykDocument && recipe.space=="cmyk"))) return false;
        QList<NativeGradientStop> native;
        for (const auto &stop:recipe.stops) {
            // Native stop syntax carries one process colour or named spot.
            // General simultaneous ink mixtures retain the public PDF route.
            if (stop.name.isEmpty() && std::any_of(stop.inks.cbegin(),stop.inks.cend(),[](double tint){return tint!=0;})) return false;
            PdfBlend::Components composite=stop.process;
            for (int ink=0;ink<recipe.inks.size();++ink) for (int c=0;c<channels;++c)
                composite[c]=cmykDocument ? 1-(1-composite[c])*(1-stop.inks[ink]*recipe.inks[ink].base[c])
                    : composite[c]*(1-stop.inks[ink]*(1-recipe.inks[ink].base[c]));
            const auto rgb=sourceColors.convert(composite,recipe.space,QStringLiteral("rgb"),recipe.intent,recipe.bpc);
            const QColor preview=QColor::fromRgbF(std::clamp(rgb[0],0.,1.),std::clamp(rgb[1],0.,1.),std::clamp(rgb[2],0.,1.));
            // Native colour operands reconstruct the preview. A contradictory
            // authored snapshot must not silently change on native readback.
            if (preview.rgb()!=stop.color.rgb()) return false;
            NativeGradientStop entry;entry.stop={stop.offset,stop.color};entry.components=stop.process;
            entry.process=stop.name;entry.processBase=stop.base;entry.tint=stop.tint;
            entry.processChannels=channels;entry.spot=stop.spot;native.append(entry);
        }
        std::stable_sort(native.begin(),native.end(),[](const auto &a,const auto &b){return a.stop.offset<b.stop.offset;});
        if (native.first().stop.offset>0) {auto stop=native.first();stop.stop.offset=0;native.prepend(stop);}
        if (native.last().stop.offset<1) {auto stop=native.last();stop.stop.offset=1;native.append(stop);}
        if (native.size()>4096) return false;
        for (int i=1;i<native.size();++i) if (native[i].stop.offset-native[i-1].stop.offset<=1e-8) return false;
        if (result) *result=std::move(native);
        return true;
    }
    // The document's native colour model must agree. Otherwise Illustrator
    // may convert the gradient while opening it and discard the original inks.
    const bool profiled=colors && !target.isEmpty() && colors->hasSpace(space) && colors->channels(space)==(cmykDocument ? 4 : 3);
    const auto bindings=colors ? PdfBlend::processGradientStops(p,*colors) : QList<PdfBlend::ProcessStop>();
    const bool linked=!bindings.isEmpty() && std::all_of(bindings.cbegin(),bindings.cend(),[](const auto &stop){return !stop.name.isEmpty();});
    if (data.value("v").toInt() != 1 || data.contains("spot") || samples.size() != p.stops.size()
        || (!profiled && !linked && space != (cmykDocument ? QLatin1String("cmyk") : QLatin1String("rgb")))) return false;
    QList<NativeGradientStop> stops;
    for (int i = 0; i < p.stops.size(); ++i) {
        const auto &stop = p.stops[i]; const auto row = samples[i].toArray();
        const QColor saved(row.isEmpty() ? QString() : row[0].toString());
        if (!std::isfinite(stop.offset) || stop.offset < 0 || stop.offset > 1 || row.size() != 5
            || !saved.isValid() || saved.rgb() != stop.color.rgb()) return false;
        PdfBlend::Components components{};
        for (int channel = 0; channel < 4; ++channel) {
            const double value = row[channel + 1].toDouble(NAN);
            if (!std::isfinite(value) || value < 0 || value > 1) return false;
            components[channel] = value;
        }
        if (!cmykDocument && !linked && components[3] != 0) return false;
        if (result && profiled && space!=target && space!=QLatin1String("cmyk"))
            components=colors->convert(components,space,target,data.value("intent").toInt(1),data.value("bpc").toBool(true));
        stops.append({stop, components, i});
    }
    if (result && data.contains("aiStops")) {
        const auto authored=data.value("aiStops").toArray(),midpoints=data.value("aiMidpoints").toArray();QList<int> indexes;
        bool valid=authored.size()>=2 && authored.size()<=stops.size() && (midpoints.isEmpty() || midpoints.size()==authored.size());
        for(const auto &value:midpoints) valid &= value.isDouble() && PdfBlend::gradientMidpointExponent(value.toDouble())>0;
        for(const auto &value:authored) {
            const int index=value.toInt(-1);
            if(!value.isDouble() || value.toDouble()!=index || index<0 || index>=stops.size() || (!indexes.isEmpty() && index<=indexes.last())){valid=false;break;}
            indexes.append(index);
        }
        valid &= !indexes.isEmpty() && indexes.first()==0 && indexes.last()==stops.size()-1;
        // Authored ramps were validated in their source space above, including
        // mixed linked/ordinary stops. Profile conversion is nonlinear; it
        // must not turn those authored stops into hundreds of preview stops.
        // Other source ramps still need to describe every output tuple exactly.
        for(int i=1;valid && bindings.isEmpty() && i<indexes.size();++i) {
            const auto &a=stops[indexes[i-1]],&b=stops[indexes[i]];const double distance=b.stop.offset-a.stop.offset;
            if(distance<=0){valid=false;break;}
            // A Midpoint bends the authored interval; the preview stops the
            // reader sampled lie on that bend, not on a straight line.
            const double midpoint=midpoints.isEmpty() ? 50 : midpoints[i-1].toDouble();
            const double exponent=PdfBlend::gradientMidpointExponent(midpoint);
            for(int j=indexes[i-1]+1;valid && j<indexes[i];++j) {
                const double t=(stops[j].stop.offset-a.stop.offset)/distance,u=PdfBlend::gradientMidpointMix(t,exponent,PdfBlend::gradientMidpointReversed(midpoint));
                valid &= t>0 && t<1;
                for(int c=0;c<4;++c)valid &= std::abs(stops[j].components[c]-(a.components[c]*(1-u)+b.components[c]*u))<(exponent==1 ? 1e-10 : 1e-9);
            }
        }
        if(valid){
            QList<NativeGradientStop> original;
            for(int k=0;k<indexes.size();++k){original.append(stops[indexes[k]]);if(!midpoints.isEmpty())original.last().midpoint=midpoints[k].toDouble();}
            stops=std::move(original);
        }
    }
    if (result && colors) {
        for (auto &stop : stops) for (const auto &binding : bindings) {
            if (binding.sample != stop.sample || binding.name.isEmpty()) continue;
            stop.process=binding.name; stop.processBase=binding.base; stop.tint=binding.tint;stop.processChannels=binding.channels;
            if (!target.isEmpty() && space!=target && colors->channels(target)==binding.channels)
                stop.processBase=colors->convert(binding.base,space,target,data.value("intent").toInt(1),data.value("bpc").toBool(true));
        }
    }
    std::stable_sort(stops.begin(), stops.end(), [](const auto &a, const auto &b) { return a.stop.offset < b.stop.offset; });
    if (stops.first().stop.offset > 0) { auto start = stops.first(); start.stop.offset = 0; stops.prepend(start); }
    if (stops.last().stop.offset < 1) { auto end = stops.last(); end.stop.offset = 1; stops.append(end); }
    if (stops.size() > 4096) return false;
    // Duplicate and nearly coincident stops need separate hard-edge handling.
    // The private reader treats ramps within 1e-6 percent as duplicate entries.
    for (int i = 1; i < stops.size(); ++i)
        if (stops[i].stop.offset - stops[i - 1].stop.offset <= 1e-8) return false;
    if (result) *result = std::move(stops);
    return true;
}
// Retained native gradients carry alpha per authored stop. Xy carries only
// the paint/object opacity, avoiding either flattening or applying it twice.
qreal nativePaintAlpha(const Paint &paint) {
    if (t_nativeAi && paint.isGradient() && nativeGradientSource(paint,t_cmykDocument,nullptr,t_profileColors,t_profileSpace)) return paint.opacity;
    return uniformAlpha(paint);
}
// Padded gradients with an invertible affine placement. The radial circle
// remains in gradient space; its matrix also represents ellipses and shear.
bool nativeGradient(const Paint &p, const QRectF &bbox, const QTransform &toPage) {
    if (!p.isGradient() || p.stops.size() < 2 || (translucent(p) && !(t_nativeAi && nativePaintAlpha(p) >= 0)) || p.spread != Paint::Pad) return false;
    const QTransform t = gradientSpace(p, bbox) * toPage;
    if (!t.isAffine() || std::abs(t.determinant()) < 1e-12) return false;
    return p.kind == Paint::Linear || (p.radius > 0 && std::hypot(p.g2.x()-p.g1.x(),p.g2.y()-p.g1.y()) < p.radius);
}
// Paints PostScript can set directly: a colour, or a native gradient.
bool nativePaint(const Paint &p, const QRectF &bbox, const QTransform &toPage) {
    return p.kind == Paint::None || p.kind == Paint::Color || nativeGradient(p, bbox, toPage);
}

// A pattern tile of plain opaque paths can be an Illustrator 8 pattern
// (editable there); a tile with anything else still flattens.
bool plainTileNode(const Node *n, int &count) {
    if (!n->visible) return true;
    const Style &st = n->style;
    if (st.opacity < 1 || !st.blend.isEmpty() || !n->maskRef.isEmpty() || !n->clipRef.isEmpty() || !st.effects.isEmpty() || !st.extras.isEmpty()) return false;
    if (n->isContainer() && !n->isCompound()) {
        for (const auto &c : n->children) if (!plainTileNode(c.get(), count)) return false;
        return true;
    }
    if (!(n->type == NodeType::Path || n->type == NodeType::Rect || n->type == NodeType::Ellipse)) return false;
    if (!st.fillEffects.isEmpty() || !st.strokeEffects.isEmpty() || n->brush.isValid()) return false;
    if (!(st.fill.kind == Paint::None || (st.fill.kind == Paint::Color && st.fill.color.alpha() == 255))) return false;
    if (!(st.stroke.paint.kind == Paint::None || st.stroke.width <= 0 || (st.stroke.paint.kind == Paint::Color && st.stroke.paint.color.alpha() == 255 && !st.stroke.variable()))) return false;
    return ++count <= 64;
}
bool nativePatternPaint(const Paint &p, const Document &doc) {
    if (!p.isPattern() || p.opacity < 0.999) return false;
    const auto it = doc.patterns.constFind(p.ref);
    if (it == doc.patterns.constEnd() || !it->content) return false;
    // An Illustrator 8 pattern repeats on a plain grid; brick and hex tilings flatten.
    if (!it->tileType.isEmpty() && it->tileType != QLatin1String("grid")) return false;
    int count = 0;
    return plainTileNode(it->content.get(), count) && count > 0;
}

bool paintsBrush(const Node *n, const Document &doc) {
    return Brushes::available(n->brush, doc)
        && n->style.stroke.paint.kind != Paint::None && n->style.stroke.width > 0;
}

// Whether this node (its own properties, not its children's) has to go
// through the flattener. `world` is the node's parent space on the page.
bool treeNeedsFlatten(const Node *n, const Document &doc, const QString &baseDir, const QTransform &world);
bool needsFlatten(const Node *n, const Document &doc, const QString &baseDir, const QTransform &world) {
    const Style &st = n->style;
    const bool live = nativeTransparency(n, doc);
    if (!n->maskRef.isEmpty() || (st.opacity < 0.999 && !live) || (!st.blend.isEmpty() && (!live || nativeBlend(st.blend) < 0)) || Effects::anyRaster(st.effects)) return true;
    if (n->type == NodeType::Use) return n->tintAmount > 0 && n->tint.isValid();   // a tinted instance is recoloured pixels
    if (n->isContainer() && !n->isCompound()) return false;
    if (n->type == NodeType::Image) {
        const QImage &img = SceneRenderer::imageFor(n->href, baseDir);
        if(img.isNull())return true;
        if(imageOpaque(img))return false;
        if(!live)return true;
        if(t_profileColors)return !nativeImageSource(n,*t_profileColors,t_profileSpace);
        return !nativeImageSource(n,PdfBlend::Colors(doc.defsXml),QStringLiteral("rgb"));
    }
    const QTransform toPage = QTransform(n->transform) * world;
    const QRectF bbox = n->paintPath().boundingRect();
    auto bad = [&](const Paint &p) { return !(nativePaint(p, bbox, toPage) || nativePatternPaint(p, doc)) || (translucent(p) && !(live && nativePaintAlpha(p) >= 0)); };
    if (n->type != NodeType::Line && (bad(st.fill) || Effects::anyRaster(st.fillEffects))) return true;
    if (paintsBrush(n, doc)) {
        if (Effects::anyRaster(st.strokeEffects)) return true;
        // Repeated brushes accumulate antialiased coverage. PostScript
        // composites it in encoded RGB; use the linear compositor instead.
        if (Effects::copyTransforms(st.effects, SceneRenderer::visualLocalBounds(n)).size() > 1) return true;
        // The brush replaces the base stroke. Its artwork supplies the
        // paints and opacity; the stroke colour is only a colourisation key.
        for (const BrushPiece &piece : Brushes::pieces(n, doc))
            if (piece.artwork ? treeNeedsFlatten(piece.artwork.get(), doc, baseDir, toPage)
                              : (!nativePaint(piece.paint, piece.path.boundingRect(), toPage) || translucent(piece.paint) || piece.opacity < 0.999 || !piece.blend.isEmpty())) return true;
    } else if (st.stroke.width > 0 && (bad(st.stroke.paint) || Effects::anyRaster(st.strokeEffects))) return true;
    for (const AppearanceItem &it : st.extras) {
        if (!it.enabled) continue;
        if (it.kind == AppearanceItem::Fill ? bad(it.paint) : (it.stroke.width > 0 && bad(it.stroke.paint))) return true;
        if (!it.blend.isEmpty() || Effects::anyRaster(it.effects)) return true;
    }
    if (n->type == NodeType::Text && n->text.hasRuns()) for (const TextPiece &tp : n->textLayout().pieces) if (tp.color.isValid() && tp.color.alphaF() < 0.999) return true;
    return false;
}

// Does anything in this subtree (instances followed) need the flattener?
bool treeNeedsFlatten(const Node *n, const Document &doc, const QString &baseDir, const QTransform &world) {
    if (!n->visible || n->type == NodeType::Unknown) return false;
    if (needsFlatten(n, doc, baseDir, world)) return true;
    const QTransform inner = QTransform(n->transform) * world;
    for (const auto &c : n->children) if (treeNeedsFlatten(c.get(), doc, baseDir, inner)) return true;
    if (n->type == NodeType::Use) {
        UseDepthGuard guard;
        const Node *target = doc.useTarget(n);
        if (target && guard.ok) {
            const QTransform used = doc.useTransform(n) * inner;
            QScopedValueRollback<QString> context(t_nativeInstanceSpace,nativeTransparencySpace(n,doc));
            if (!n->symbolRef.isEmpty()) { for (const auto &c : target->children) if (treeNeedsFlatten(c.get(), doc, baseDir, used)) return true; }
            else if (treeNeedsFlatten(target, doc, baseDir, used)) return true;
        }
    }
    return false;
}

int countFlatten(const Node *n, const Document &doc, const QString &baseDir, const QTransform &world) {
    if (!n->visible || n->type == NodeType::Unknown) return 0;
    if (needsFlatten(n, doc, baseDir, world)) return 1;
    if (n->type == NodeType::Use) return treeNeedsFlatten(n, doc, baseDir, world) ? 1 : 0;
    const QTransform inner = QTransform(n->transform) * world;
    int c = 0;
    for (const auto &k : n->children) c += countFlatten(k.get(), doc, baseDir, inner);
    return c;
}

const ClipDef *clipFor(const Document &doc, const QString &ref) {
    if (ref.isEmpty()) return nullptr;
    auto it = doc.clips.constFind(ref);
    if (it == doc.clips.constEnd() || it->isMask || !it->content) return nullptr;
    return &it.value();
}

// The identifying colours Illustrator gives new layers, in its order.
const int kLayerColors[][3] = {{79, 128, 255}, {255, 79, 79}, {79, 255, 79}, {79, 79, 255}, {255, 255, 79}, {255, 79, 255}, {79, 255, 255}, {128, 128, 128},
                               {0, 0, 0}, {255, 128, 0}, {0, 128, 0}, {0, 128, 128}, {210, 180, 140}, {128, 64, 0}, {128, 0, 255}, {212, 175, 55}};

struct Writer {
    const Document &doc;
    PdfBlend::Colors colors;
    const Exporter::EpsOptions &opt;
    QRectF page, exportArea;
    QList<Artboard> nativeBoards;
    int nativeActive=0;
    QColor bg;
    QString baseDir;
    QString out;          // the script body: layers and objects
    QString setup;        // gradient definitions, in the order they were first used
    QString patternSetup; // pattern definitions
    QString symbolSetup;
    AiText::Writer nativeText;
    int symbolDepth = 0;
    QMap<QString,QString> symbolNames;
    QSet<QString> usedSymbolNames;
    QMap<QString, QString> patternNames;
    int patterns = 0;
    // Text objects name a font by its PostScript name; the rider defines a
    // Type 3 font of the characters each one used, so PostScript draws them.
    struct LiveFont {
        QRawFont font; QByteArray name;
        QHash<ushort, int> codes;       // character → byte code in the file
        QMap<int, ushort> byCode;       // byte code → character (the rider's glyphs)
        QMap<int, QByteArray> names;    // byte code → glyph name, for codes the TZ encoding sets
    };
    // The byte a character takes in this font's strings: ASCII as itself,
    // the rest in Mac Roman, which is how Illustrator reads the strings of
    // this format (it ignores the TZ pairs; PostScript and our reader use
    // them). -1 = not in Mac Roman or without a glyph name.
    static int macRomanCode(ushort u) {
        static const ushort high[128] = {0x00C4, 0x00C5, 0x00C7, 0x00C9, 0x00D1, 0x00D6, 0x00DC, 0x00E1, 0x00E0, 0x00E2, 0x00E4, 0x00E3, 0x00E5, 0x00E7, 0x00E9, 0x00E8, 0x00EA, 0x00EB, 0x00ED, 0x00EC, 0x00EE, 0x00EF, 0x00F1, 0x00F3, 0x00F2, 0x00F4, 0x00F6, 0x00F5, 0x00FA, 0x00F9, 0x00FB, 0x00FC,
            0x2020, 0x00B0, 0x00A2, 0x00A3, 0x00A7, 0x2022, 0x00B6, 0x00DF, 0x00AE, 0x00A9, 0x2122, 0x00B4, 0x00A8, 0x2260, 0x00C6, 0x00D8, 0x221E, 0x00B1, 0x2264, 0x2265, 0x00A5, 0x00B5, 0x2202, 0x2211, 0x220F, 0x03C0, 0x222B, 0x00AA, 0x00BA, 0x03A9, 0x00E6, 0x00F8,
            0x00BF, 0x00A1, 0x00AC, 0x221A, 0x0192, 0x2248, 0x2206, 0x00AB, 0x00BB, 0x2026, 0x00A0, 0x00C0, 0x00C3, 0x00D5, 0x0152, 0x0153, 0x2013, 0x2014, 0x201C, 0x201D, 0x2018, 0x2019, 0x00F7, 0x25CA, 0x00FF, 0x0178, 0x2044, 0x20AC, 0x2039, 0x203A, 0xFB01, 0xFB02,
            0x2021, 0x00B7, 0x201A, 0x201E, 0x2030, 0x00C2, 0x00CA, 0x00C1, 0x00CB, 0x00C8, 0x00CD, 0x00CE, 0x00CF, 0x00CC, 0x00D3, 0x00D4, 0xF8FF, 0x00D2, 0x00DA, 0x00DB, 0x00D9, 0x0131, 0x02C6, 0x02DC, 0x00AF, 0x02D8, 0x02D9, 0x02DA, 0x00B8, 0x02DD, 0x02DB, 0x02C7};
        if (u >= 32 && u <= 126) return u;
        for (int k = 0; k < 128; ++k) if (high[k] == u) return 128 + k;
        return -1;
    }
    int codeFor(LiveFont &live, QChar c) {
        const ushort u = c.unicode();
        if (const auto it = live.codes.constFind(u); it != live.codes.constEnd()) return *it;
        const int code = macRomanCode(u);
        if (code < 0) return -1;
        if (code > 126) { const QByteArray name = glyphNameFor(u); if (name.isEmpty()) return -1; live.names.insert(code, name); }
        live.codes.insert(u, code); live.byCode.insert(code, u);
        return code;
    }
    static bool encodable(const QString &text) {
        for (const QChar c : text) { const ushort u = c.unicode(); if (u == '\r' || u == '\n') continue; if (macRomanCode(u) < 0) return false; if (u > 126 && glyphNameFor(u).isEmpty()) return false; }
        return true;
    }
    // The string as the file carries it: codes from the font's encoding, octal for the bytes beyond ASCII.
    QString encodedText(LiveFont &live, const QString &text) {
        QString out;
        for (const QChar c : text) {
            if (c == QLatin1Char('\r') || c == QLatin1Char('\n')) { out += QStringLiteral("\\r"); continue; }   // a paragraph break
            const int code = codeFor(live, c);
            if (code < 0) { out += QLatin1Char(' '); continue; }
            if (code >= 32 && code <= 126) { if (code == '\\' || code == '(' || code == ')') out += QLatin1Char('\\'); out += QChar(code); }
            else out += QStringLiteral("\\%1").arg(code, 3, 8, QLatin1Char('0'));
        }
        return out;
    }
    QMap<QString, LiveFont> liveFonts;   // alias ("_Inter-Regular") → the face and its characters
    QHash<QString, QString> gradientNames;
    int gradients = 0;
    QTransform world;     // current CTM, document space
    int flattened = 0;
    qint64 flattenMs = 0;     // time spent rendering flattened regions
    qreal msPerMegapixel = 0; // how slowly this document renders (raster effects), from the renders so far
    bool coalesce = false;    // flattening is costly here: stretches of siblings become one raster
    const bool trace = qEnvironmentVariableIsSet("OMAVECTOR_EPS_TRACE");
    // OMAVECTOR_EPS_TRACE=<file> appends the flattener's decisions there.
    void traceLine(const QString &line) const {
        const QByteArray target = qgetenv("OMAVECTOR_EPS_TRACE");
        if (target.size() > 1 && target.startsWith('/')) { QFile f(QString::fromLocal8Bit(target)); if (f.open(QIODevice::Append)) { f.write(line.toUtf8()); f.write("\n"); } }
        else fprintf(stderr, "%s\n", qPrintable(line));
    }
    const bool linearLight;   // native gradients interpolate in linear light; PostScript and Illustrator in encoded colour

    Writer(const Document &d, const Exporter::EpsOptions &o, const QRectF &p, const QColor &b)
        : doc(d), colors(d.defsXml+(o.documentProfile.isEmpty() ? QString() : PdfBlend::profileDefinition(o.documentProfile)), d.colorProfile), opt(o), page(p), exportArea(p), bg(b), baseDir(d.resourceBaseDir()),
          linearLight(d.rootAttrs.value(QStringLiteral("omavector:svg-compositing")) != QLatin1String("sRGB")) {
        if(opt.nativeAi) {
            nativeText.prepare(doc);
            nativeBoards=opt.nativeArtboards.isEmpty() ? Exporter::aiNativeArtboards(doc,{p},opt.nativeWholeDocument) : opt.nativeArtboards;
            if(nativeBoards.isEmpty() || nativeBoards.size()>256) throw std::runtime_error("Invalid native artboard selection.");
            page=Exporter::aiNativeReferencePage(doc,nativeBoards);
            exportArea={};for(int i=0;i<nativeBoards.size();++i) {
                exportArea=exportArea.united(nativeBoards[i].rect);
                if(nativeBoards[i].id==doc.rootAttrs.value(QStringLiteral("omavector:ai-active-artboard"))) nativeActive=i;
            }
        }
        // Every flattened region renders the document again; a document of
        // large images must keep them decoded between those renders.
        SceneRenderer::setImageCacheBudget(1536 * 1024);
    }

    // A paint's colour operands: the ink colour it shows (tints included) as
    // RGB, and the CMYK it came from when a PDF import kept it, scaled by the
    // tint, so a CMYK document in Illustrator gets the inks back.
    QString inkOperands(const Paint &p) const {
        const QColor shown = p.inkColor();
        if (t_profileColors) {
            const auto values=colors.exportComponents(p,t_profileSpace);
            if(t_cmykDocument)return QStringLiteral("%1 %2 %3 %4").arg(num(values[0],12),num(values[1],12),num(values[2],12),num(values[3],12));
            return QStringLiteral("%1 %2 %3 %4").arg(cmykRgb(QColor::fromRgbF(values[0],values[1],values[2])).section(' ',0,3),
                num(values[0],12),num(values[1],12),num(values[2],12));
        }
        if (!p.pdfSource.isEmpty()) {
            const QJsonObject source = QJsonDocument::fromJson(QByteArray::fromBase64(p.pdfSource.toLatin1())).object();
            const QJsonArray samples = source.value(QStringLiteral("samples")).toArray();
            // DeviceCMYK or an ICC-based four-component space: both carry inks.
            const QString space = source.value(QStringLiteral("space")).toString();
            if ((colors.hasSpace(space) && colors.channels(space) == 4) && !samples.isEmpty() && samples.first().toArray().size() >= 5) {
                const QJsonArray v = samples.first().toArray();
                const qreal tint = PdfBlend::processBase(p,nullptr,nullptr,nullptr) ? 1 : std::clamp<qreal>(p.inkTint, 0, 1);
                const qreal c = v[1].toDouble() * tint, m = v[2].toDouble() * tint, y = v[3].toDouble() * tint, k = v[4].toDouble() * tint;
                // Illustrator shows a K-only ink as plain grey (K100 = black); OmaVector's
                // press preview of it is darker. Send the grey Illustrator would show; our
                // CMYK-mode reader restores the preview from the k/K operands.
                QColor rgb = shown;
                if (c < 1e-6 && m < 1e-6 && y < 1e-6 && k > 1e-6) rgb = QColor::fromRgbF(1 - k, 1 - k, 1 - k);
                if (t_cmykDocument) return QStringLiteral("%1 %2 %3 %4").arg(num(c, 4), num(m, 4), num(y, 4), num(k, 4));
                return QStringLiteral("%1 %2 %3 %4 %5 %6 %7").arg(num(c, 4), num(m, 4), num(y, 4), num(k, 4),
                                                               num(std::clamp<qreal>(rgb.redF(), 0, 1), 4), num(std::clamp<qreal>(rgb.greenF(), 0, 1), 4), num(std::clamp<qreal>(rgb.blueF(), 0, 1), 4));
            }
        }
        return t_cmykDocument ? cmykOnly(shown) : cmykRgb(shown);
    }
    mutable QHash<QString, std::pair<QColor, bool>> spotAlternates;
    mutable QHash<QString,QString> profiledSpotOperands;
    // Each named ink the script paints as its own separation, with its CMYK
    // equivalent, for the DSC header that RIPs and page layout read.
    mutable QMap<QString,QString> customColors;
    qreal nativeObjectAlpha=1;
    QString nativeObjectBlend;
    QString nativePaintState(const Paint &p) const {
        return opt.nativeAi ? QStringLiteral("%1 %2 0 0 0 Xy\n").arg(std::max(0,nativeBlend(nativeObjectBlend)))
            .arg(num(std::max<qreal>(0,nativePaintAlpha(p))*nativeObjectAlpha,6)) : QString();
    }
    QString paintOps(const Paint &p, bool stroke = false) const {
        const QString overprint = nativePaintState(p) + QStringLiteral("%1 %2\n").arg(p.overprint ? 1 : 0).arg(stroke ? QLatin1String("R") : QLatin1String("O"));
        const auto swatch = std::find_if(doc.globalColors.cbegin(), doc.globalColors.cend(), [&](const GlobalColor &g) {
            return g.name == p.global;
        });
        if (p.kind == Paint::Color && swatch != doc.globalColors.cend() && !swatch->spot && opt.nativeAi) {
            PdfBlend::Components base{};QString space;int channels=0;QString operands;
            if (PdfBlend::processBase(p,&base,&space,&channels) && colors.hasSpace(space) && colors.channels(space)==channels) {
                if (t_profileColors && space!=t_profileSpace && colors.channels(t_profileSpace)==channels)
                    base=colors.convert(base,space,t_profileSpace);
                if (channels==4) operands=QStringLiteral("%1 %2 %3 %4").arg(num(base[0],12),num(base[1],12),num(base[2],12),num(base[3],12));
                else operands=QStringLiteral("%1 %2 %3 %4").arg(cmykRgb(p.color).section(' ',0,3),num(base[0],12),num(base[1],12),num(base[2],12));
            } else { operands=inkOperands(Paint::solid(p.color));channels=t_cmykDocument?4:3; }
            return overprint+QStringLiteral("%1 (%2) %3 %4 %5\n").arg(operands,psString(p.global),num(1-std::clamp<qreal>(p.inkTint,0,1),12)).arg(channels==4?0:1).arg(stroke?"XK":"Xk");
        }
        if (p.kind == Paint::Color && swatch != doc.globalColors.cend() && swatch->spot) {
            // Illustrator's custom-colour operand is the *inverse* coverage.
            // Keep the base ink and tint separate, including in RGB documents.
            const QColor base = p.color;
            const QString key = p.global + QChar(0) + base.name(QColor::HexArgb);
            if (t_cmykDocument && t_profileColors) {
                if (!profiledSpotOperands.contains(key)) {
                    const auto values=colors.exportSpotComponents(p.global,base,t_profileSpace);
                    profiledSpotOperands.insert(key,QStringLiteral("%1 %2 %3 %4").arg(num(values[0],12),num(values[1],12),num(values[2],12),num(values[3],12)));
                }
                customColors.insert(psString(p.global),profiledSpotOperands.value(key));
                return overprint+QStringLiteral("%1 (%2) %3 %4\n").arg(profiledSpotOperands.value(key),psString(p.global),
                    num(1-std::clamp<qreal>(p.inkTint,0,1),12),stroke ? QLatin1String("X") : QLatin1String("x"));
            }
            if (!spotAlternates.contains(key)) {
                QColor retained;
                bool rgbAlternate = false;
                PdfBlend::spotCmyk(p.global, base, doc.defsXml, &retained, &rgbAlternate);
                spotAlternates.insert(key, {retained, rgbAlternate});
            }
            const auto alternate = spotAlternates.value(key);
            const QColor retained = alternate.first;
            if (retained.isValid() && !alternate.second)
                customColors.insert(psString(p.global), QStringLiteral("%1 %2 %3 %4").arg(num(retained.cyanF(), 6), num(retained.magentaF(), 6), num(retained.yellowF(), 6), num(retained.blackF(), 6)));
            else {
                // An RGB-defined ink: its press equivalent, as Illustrator lists it.
                const auto ink = PrintColor::toCmyk(base, QStringLiteral("sRGB"));
                customColors.insert(psString(p.global), QStringLiteral("%1 %2 %3 %4").arg(num(ink.c, 6), num(ink.m, 6), num(ink.y, 6), num(ink.k, 6)));
            }
            if (retained.isValid() && alternate.second && !t_cmykDocument) {
                const QString components = QStringLiteral("%1 %2 %3 %4 %5 %6 %7")
                    .arg(num(retained.cyanF(), 6), num(retained.magentaF(), 6), num(retained.yellowF(), 6), num(retained.blackF(), 6),
                         num(base.redF(), 6), num(base.greenF(), 6), num(base.blueF(), 6));
                return overprint + QStringLiteral("%1 (%2) %3 1 %4\n")
                    .arg(components, psString(p.global), num(1 - std::clamp<qreal>(p.inkTint, 0, 1), 6),
                         stroke ? QLatin1String("XX") : QLatin1String("Xx"));
            }
            if (retained.isValid())
                return overprint + QStringLiteral("%1 %2 %3 %4 (%5) %6 %7\n")
                    .arg(num(retained.cyanF(), 6), num(retained.magentaF(), 6), num(retained.yellowF(), 6), num(retained.blackF(), 6),
                         psString(p.global), num(1 - std::clamp<qreal>(p.inkTint, 0, 1), 6), stroke ? QLatin1String("X") : QLatin1String("x"));
            return overprint + QStringLiteral("%1 (%2) %3 1 %4\n")
                .arg(cmykRgb(base), psString(p.global), num(1 - std::clamp<qreal>(p.inkTint, 0, 1), 6),
                     stroke ? QLatin1String("XX") : QLatin1String("Xx"));
        }
        return overprint + inkOperands(p) + colorOp(stroke);
    }

    QTransform pageTransform() const { return world * QTransform(1, 0, 0, -1, -page.x(), page.bottom()); }

    // ── gradients ──
    // The stops Illustrator and PostScript interpolate between, in encoded
    // colour: a linear-light ramp is sampled so its mid-tones survive.
    QList<GradientStop> encodedStops(const Paint &p) const {
        QList<GradientStop> ordered = p.stops;
        std::stable_sort(ordered.begin(), ordered.end(), [](const GradientStop &a, const GradientStop &b) { return a.offset < b.offset; });
        for (GradientStop &s : ordered) s.offset = std::clamp<qreal>(s.offset, 0, 1);
        const bool linear = linearLight ? p.interpolation != QLatin1String("sRGB") : p.interpolation == QLatin1String("linearRGB");
        QList<GradientStop> result;
        if (!linear) result = ordered;
        else {
            const QString space = OmaColor::linearSpace(doc.colorProfile);
            const auto encode = [&](const QColor &lin) {
                QImage pixel(1, 1, QImage::Format_RGBA32FPx4);
                auto *v = reinterpret_cast<float *>(pixel.bits());
                v[0] = float(lin.redF()); v[1] = float(lin.greenF()); v[2] = float(lin.blueF()); v[3] = 1;
                return OmaColor::output(pixel, space, doc.colorProfile).convertToFormat(QImage::Format_RGBA32FPx4).pixelColor(0, 0);
            };
            const int segments = std::clamp(48 / std::max(1, int(ordered.size()) - 1), 2, 8);
            for (int i = 0; i + 1 < ordered.size(); ++i) {
                const GradientStop &a = ordered[i], &b = ordered[i + 1];
                result.append(a);
                if (b.offset - a.offset < 1e-6) continue;
                const QColor la = OmaColor::linearColor(a.color, doc.colorProfile), lb = OmaColor::linearColor(b.color, doc.colorProfile);
                for (int j = 1; j < segments; ++j) {
                    const qreal t = qreal(j) / segments;
                    const QColor mixed = QColor::fromRgbF(std::clamp<qreal>(la.redF() + (lb.redF() - la.redF()) * t, 0, 1), std::clamp<qreal>(la.greenF() + (lb.greenF() - la.greenF()) * t, 0, 1), std::clamp<qreal>(la.blueF() + (lb.blueF() - la.blueF()) * t, 0, 1));
                    result.append({a.offset + (b.offset - a.offset) * t, encode(mixed)});
                }
            }
            result.append(ordered.last());
        }
        // A stitching function needs strictly increasing bounds: a hard edge
        // (two stops at one offset) is a very short ramp.
        for (int i = 1; i < result.size(); ++i) if (result[i].offset <= result[i - 1].offset) result[i].offset = std::min<qreal>(result[i - 1].offset + 1e-4, 1);
        // Padded ends: the first and last colours extend to the ramp's ends.
        if (result.first().offset > 1e-6) result.prepend({0, result.first().color});
        if (result.last().offset < 1 - 1e-6) result.append({1, result.last().color});
        for (GradientStop &s : result) s.color.setAlphaF(1);
        return result;
    }
    // The setup-section definition of this gradient's colours, shared by
    // every object painted with it.
    QString gradientName(const Paint &p) {
        QList<NativeGradientStop> source;
        const bool retained = (opt.nativeAi || !opt.documentProfile.isEmpty()) && nativeGradientSource(p,t_cmykDocument,&source,t_profileColors,t_profileSpace);
        QList<GradientStop> stops;
        if (retained) for (const auto &s : source) stops.append(s.stop);
        else stops = encodedStops(p);
        QString key = p.kind == Paint::Radial ? QStringLiteral("r") : QStringLiteral("l");
        if (retained) {
            key += t_cmykDocument ? QStringLiteral("|source-cmyk") : QStringLiteral("|source-rgb");
            for (const auto &s : source) {
                key += QLatin1Char('|') + num(s.stop.offset, 12) + QLatin1Char(':') + num(s.stop.color.alphaF(),12) + (s.spot ? QStringLiteral("|spot") : QStringLiteral("|process"));
                for (double value : s.components) key += QLatin1Char(':') + num(value, 12);
                if (!s.process.isEmpty()) {
                    key += QStringLiteral("|process:%1:%2:%3").arg(s.process,num(s.tint,12)).arg(s.processChannels);
                    for (double value : s.processBase) key += QLatin1Char(':') + num(value,12);
                }
            }
        } else for (const GradientStop &s : stops) key += QStringLiteral("|%1:%2").arg(num(s.offset, 5), s.color.name());
        if (const auto it = gradientNames.constFind(key); it != gradientNames.constEnd()) return *it;
        const QString name = QStringLiteral("OV Gradient %1").arg(++gradients);
        setup += QStringLiteral("%AI5_BeginGradient: (%1)\n(%1) %2 %3 Bd\n[\n").arg(name).arg(p.kind == Paint::Radial ? 1 : 0).arg(stops.size());
        // Illustrator 8 lists a linear ramp's stops last first and a radial
        // ramp's first first; it reads them back in that order.
        const bool radial = p.kind == Paint::Radial;
        for (int k = 0; k < stops.size(); ++k) {
            const int i = radial ? k : stops.size() - 1 - k;
            if (retained) {
                const auto &entry=source[i];
                if (opt.nativeAi && !entry.process.isEmpty()) {
                    const auto &c=entry.processBase;
                    const QString channels=entry.processChannels==4
                        ? QStringLiteral("%1 %2 %3 %4").arg(num(c[0],12),num(c[1],12),num(c[2],12),num(c[3],12))
                        : QStringLiteral("%1 %2 %3 %4").arg(cmykRgb(QColor::fromRgbF(c[0],c[1],c[2])).section(' ',0,3),num(c[0],12),num(c[1],12),num(c[2],12));
                    const QString kind=entry.spot ? (entry.processChannels==4 ? QStringLiteral("3") : QStringLiteral("1 4"))
                        : QStringLiteral("%1 5").arg(entry.processChannels==4 ? 0 : 1);
                    const QString alpha=entry.stop.color.alphaF()<1 ? QStringLiteral(" %1 6").arg(num(entry.stop.color.alphaF(),12)) : QString();
                    setup += QStringLiteral("%1 (%2) %3 %4%5 %6 %7 %_Bs\n")
                        .arg(channels,psString(entry.process),num(1-entry.tint,12),kind,alpha,num(source[i].midpoint,6),num(stops[i].offset*100,12));
                    continue;
                }
                const auto &c = source[i].components;
                const QString channels = t_cmykDocument
                    ? QStringLiteral("%1 %2 %3 %4").arg(num(c[0], 12), num(c[1], 12), num(c[2], 12), num(c[3], 12))
                    : QStringLiteral("%1 %2 %3 %4").arg(cmykRgb(QColor::fromRgbF(c[0], c[1], c[2])).section(QLatin1Char(' '), 0, 3),
                                                         num(c[0], 12), num(c[1], 12), num(c[2], 12));
                const QString alpha=opt.nativeAi && source[i].stop.color.alphaF()<1
                    ? QStringLiteral(" %1 6").arg(num(source[i].stop.color.alphaF(),12)) : QString();
                setup += QStringLiteral("%1 %2%3 %4 %5 %_Bs\n").arg(channels).arg(t_cmykDocument ? 1 : 2).arg(alpha,num(source[i].midpoint,6),num(stops[i].offset * 100, 12));
            } else setup += t_cmykDocument ? QStringLiteral("%1 1 50 %2 %_Bs\n").arg(cmykOnly(stops[i].color), num(stops[i].offset * 100, 3))
                                    : QStringLiteral("%1 2 50 %2 %_Bs\n").arg(t_profileColors ? inkOperands(Paint::solid(stops[i].color)) : cmykRgb(stops[i].color), num(stops[i].offset * 100, 3));
        }
        setup += QStringLiteral("BD\n%AI5_EndGradient\n");
        gradientNames.insert(key, name);
        return name;
    }
    // ── patterns ──
    // The tile's paths in pattern space (y up): one pattern layer per path
    // with its colours in the layer's colour string.
    void patternLeaves(const Node *n, const QTransform &toPattern, QString &layers) {
        if (!n->visible) return;
        const QTransform t = QTransform(n->transform) * toPattern;
        if (n->isContainer() && !n->isCompound()) { for (const auto &c : n->children) patternLeaves(c.get(), t, layers); return; }
        const Style &st = n->style;
        const bool fill = st.fill.kind == Paint::Color, stroke = st.stroke.paint.kind == Paint::Color && st.stroke.width > 0;
        if (!fill && !stroke) return;
        const Paint fillPaint = fill ? st.fill : st.stroke.paint, strokePaint = stroke ? st.stroke.paint : st.fill;
        layers += QStringLiteral("(0 O 0 R %1\n %2\n) @\n(\n%AI6_BeginPatternLayer\n").arg(paintOps(fillPaint).trimmed(), paintOps(strokePaint, true).trimmed());
        const StrokeStyle &ss = st.stroke;
        const qreal scale = std::hypot(t.m11(), t.m12());
        const int cap = ss.cap == Qt::RoundCap ? 1 : ss.cap == Qt::SquareCap ? 2 : 0, join = ss.join == Qt::RoundJoin ? 1 : ss.join == Qt::BevelJoin ? 2 : 0;
        layers += QStringLiteral("%1 J %2 j %3 w %4 M []0 d\n").arg(cap).arg(join).arg(num(stroke ? ss.width * scale : 1), num(std::max<qreal>(ss.miter, 1)));
        QList<bool> closedContours;
        const QPainterPath path = n->paintPath(&closedContours);
        layers += path.fillRule() == Qt::OddEvenFill ? QStringLiteral("1 XR\n") : QStringLiteral("0 XR\n");
        layers += pathOps(t.map(path), fill && stroke ? QStringLiteral("b\n") : fill ? QStringLiteral("f\n") : QStringLiteral("S\n"), false, 3, closedContours);
        layers += QStringLiteral("%AI6_EndPatternLayer\n) &\n");
    }
    // The setup-section definition of a pattern as painted on `bbox`, and the
    // matrix taking pattern space to the page.
    QString patternName(const Paint &paint, const QRectF &bbox, QTransform *toPage) {
        const PatternDef &def = *doc.patterns.constFind(paint.ref);
        const QRectF tile = def.tileRect(bbox);
        const QTransform content = def.contentTransform(bbox);
        const QTransform flip(1, 0, 0, -1, 0, 0);   // pattern space is y up
        // Illustrator rebases a pattern cell to its lower-left corner. Keep
        // the definition at zero and carry the tile origin in its instance
        // matrix, so Illustrator and PostScript use the same phase.
        *toPage = flip * QTransform::fromTranslate(tile.x(), tile.y() + tile.height())
                      * def.patternTransform * paint.patternTransform * pageTransform();
        QString key = paint.ref;
        for (qreal v : {tile.x(), tile.y(), tile.width(), tile.height(), content.m11(), content.m12(), content.m21(), content.m22(), content.dx(), content.dy()}) key += QStringLiteral("|%1").arg(num(v, 4));
        if (const auto it = patternNames.constFind(key); it != patternNames.constEnd()) return *it;
        const QString name = QStringLiteral("OV Pattern %1").arg(++patterns);
        const QRectF box(0, 0, tile.width(), tile.height());
        QString layers;
        patternLeaves(def.content.get(), content * flip * QTransform::fromTranslate(0, tile.height()), layers);
        patternSetup += QStringLiteral("%AI5_Begin_NonPrinting\nNp\n%AI3_BeginPattern: (%1)\n(%1) %2 %3 %4 %5 [\n%AI3_Tile\n%6] E\n%AI3_EndPattern\n%AI5_End_NonPrinting--\n")
                            .arg(name, num(box.left()), num(box.top()), num(box.right()), num(box.bottom()), layers);
        patternNames.insert(key, name);
        return name;
    }
    void fillPattern(const QPainterPath &path, const Paint &paint, const QRectF &bbox, const QList<bool> &closedContours = {}, const QStringList &names = {}) {
        QTransform m;
        const QString name = patternName(paint, bbox, &m);
        // Illustrator reads the fill rule after the pattern operator (as it
        // writes it); before it, the object is dropped.
        out += QStringLiteral("(%1) 0 0 1 1 0 0 0 0 0 [%2 %3 %4 %5 %6 %7] p\n").arg(name, num(m.m11()), num(m.m12()), num(m.m21()), num(m.m22()), num(m.dx()), num(m.dy()));
        out += path.fillRule() == Qt::OddEvenFill ? QStringLiteral("1 XR\n") : QStringLiteral("0 XR\n");
        out += pathOps(pageTransform().map(path), QStringLiteral("f\n"), true, 3, closedContours, names);
        ++paints;
    }

    void gradientInstance(const QPainterPath &pagePath, const Paint &authoredPaint, const QRectF &bbox,
                          const StrokeStyle *strokeStyle = nullptr, const QList<bool> &closedContours = {}) {
        const bool stroke=strokeStyle!=nullptr;
        Paint paint=authoredPaint;
        if(paint.kind==Paint::Radial && paint.objectBounds &&
            ((bbox.height()<1e-6 && bbox.width()>=1e-6) || (bbox.width()<1e-6 && bbox.height()>=1e-6))) {
            // Straight-line bounds have one zero dimension. Use the canvas's
            // projected circle rather than a nearly singular ellipse, which
            // would pad almost the entire stroke with the final stop.
            const QBrush brush=paint.brush(bbox);
            const auto *radial=static_cast<const QRadialGradient *>(brush.gradient());
            paint.g1=radial->center();paint.g2=radial->focalPoint();paint.radius=radial->radius();
            paint.objectBounds=false;paint.gradientTransform=brush.transform();
        }
        const QTransform t = gradientSpace(paint, bbox) * pageTransform();
        const QString name = gradientName(paint);
        out += stroke ? QStringLiteral("1 Bb\n") : QStringLiteral("Bb\n");
        if (paint.kind == Paint::Radial) {
            const QPointF centre = t.map(paint.g1), focal = t.map(paint.g2);
            const QPointF delta = paint.g2-paint.g1;
            const qreal fraction = std::hypot(delta.x(),delta.y())/paint.radius;
            qreal angle = fraction > 1e-12 ? std::atan2(delta.y(),delta.x())*180/M_PI : 0;
            QPointF origin = paint.g1;
            qreal extent = paint.radius;
            QTransform placement=t;
            if (opt.nativeAi) {
                // Bg describes the authoring axes with page Y reversed.
                // Normalisation uses the path before that authoring transform;
                // Bm below carries the resolved circle-to-page placement.
                const QTransform linear(t.m11(),t.m12(),t.m21(),t.m22(),0,0);
                const QTransform flip=QTransform::fromScale(1,-1);
                const QTransform undo=linear.inverted();
                QPainterPath localPath=undo.map(pagePath);
                if(stroke) {
                    // Adobe expands the untransformed centreline with the
                    // page stroke width, after removing the gradient axes.
                    // Transforming the finished outline changes this bound.
                    StrokeStyle solid=*strokeStyle;solid.dash.clear();solid.dashOffset=0;
                    solid.width*=std::hypot(world.m11(),world.m12());
                    localPath=Geometry::strokeOutline(localPath,solid,closedContours);
                }
                const QRectF bounds = localPath.boundingRect();
                const QPointF localCentre=undo.map(centre);
                const qreal w = std::max<qreal>(bounds.width(), 1e-9), h = std::max<qreal>(bounds.height(), 1e-9);
                origin = QPointF((localCentre.x() - bounds.center().x()) / w, (localCentre.y() - bounds.center().y()) / h);
                const qreal scale = std::hypot(w * (origin.x() - .5), h * (origin.y() - .5)) / std::sqrt(2.0);
                extent /= std::max<qreal>(scale, 1e-9);
                placement=linear*flip;
                angle=-angle;
            }
            const QPointF d=focal-centre;
            out += QStringLiteral("%1 %2 %3 %4 Bh\n").arg(num(d.x(),9),num(d.y(),9),num(angle,9),num(fraction,12));
            out += QStringLiteral("1 (%1) %2 %3 0 %4 %5 Bg\n").arg(name,num(origin.x(),12),num(origin.y(),12),num(extent,12),mat(placement).mid(1).chopped(1));
            if(opt.nativeAi) {
                const QTransform resolved(t.m11()*paint.radius,t.m12()*paint.radius,t.m21()*paint.radius,t.m22()*paint.radius,centre.x(),centre.y());
                out+=mat(resolved).mid(1).chopped(1)+QStringLiteral(" Bm\n");
            }
        } else {
            const QPointF start = t.map(paint.g1), end = t.map(paint.g2);
            const QPointF d = end - start;
            const qreal length = std::hypot(d.x(), d.y());
            const qreal angle = length > 1e-9 ? std::atan2(d.y(), d.x()) * 180 / M_PI : 0;
            QPointF origin = start;
            qreal extent = std::max<qreal>(length, 1e-3);
            if (opt.nativeAi) {
                // Rotate into the gradient axis before normalising against
                // the path bounds. The perpendicular origin is immaterial.
                QTransform axis; axis.rotate(-angle);
                const QRectF bounds = axis.map(pagePath).boundingRect();
                const qreal width = std::max<qreal>(bounds.width(), 1e-9);
                origin = QPointF((axis.map(start).x() - bounds.left()) / width, 0);
                extent /= width;
            }
            out += QStringLiteral("1 (%1) %2 %3 %4 %5 1 0 0 1 0 0 Bg\n").arg(name, num(origin.x(), 9), num(origin.y(), 9), num(angle, 9), num(extent, 9));
        }
    }

    // A gradient instance around `path` (already in page space), in the
    // native form: the geometry on the page, then the path filled.
    void fillGradient(const QPainterPath &pagePath, const Paint &paint, const QRectF &bbox, bool stroke = false, const QList<bool> &closedContours = {}, const QStringList &names = {}) {
        out += QStringLiteral("%1 O\n").arg(paint.overprint ? 1 : 0);
        int subpaths = 0;
        for (int i = 0; i < pagePath.elementCount(); ++i) subpaths += pagePath.elementAt(i).isMoveTo();
        // Illustrator 8 writes the path first, then Bb/Bg and the paint. In a
        // compound path every subpath is painted and the instance operators
        // surround the last one.
        const bool compound = subpaths > 1 || namedContours(names);
        QPainterPath last = pagePath;
        if (compound) {
            out += QStringLiteral("*u\n");
            QPainterPath head; last = QPainterPath(); int n = 0;
            for (int i = 0; i < pagePath.elementCount(); ++i) {
                const auto e = pagePath.elementAt(i);
                if (e.isMoveTo()) ++n;
                QPainterPath &dst = n == subpaths ? last : head;
                if (e.isMoveTo()) dst.moveTo(e);
                else if (e.isLineTo()) dst.lineTo(e);
                else if (e.isCurveTo() && i + 2 < pagePath.elementCount()) { dst.cubicTo(e, pagePath.elementAt(i + 1), pagePath.elementAt(i + 2)); i += 2; }
            }
            if (!head.isEmpty()) out += pathOps(head, stroke ? QStringLiteral("b\n") : QStringLiteral("f\n"), false, 3, closedContours.mid(0,subpaths-1), names.mid(0,subpaths-1));
            out += pathOps(last, QString(), false);
        } else out += pathOps(pagePath, QString(), false);
        ++paints;
        if(nativeClippingPath)out+=closedContours.value(subpaths-1) ? QStringLiteral("h\nW\n") : QStringLiteral("H\nW\n");
        gradientInstance(pagePath,paint,bbox);
        // B leaves an open stroked contour open; b closes a closed contour.
        // The gradient operators surround the final contour of a compound.
        const QString terminal = pathOps(last, stroke ? QStringLiteral("b\n") : QStringLiteral("f\n"), false, 3, closedContours.mid(subpaths-1)).right(2);
        out += terminal;
        out += stroke ? (terminal == QLatin1String("b\n") ? QStringLiteral("2 BB\n") : QStringLiteral("1 BB\n")) : QStringLiteral("0 BB\n");
        out += artworkNameRecord(names.value(subpaths-1));
        if (compound) out += QStringLiteral("*U\n");
    }

    void fillPath(const QPainterPath &path, const Paint &paint, const QRectF &bbox, const QList<bool> &closedContours = {}, const QStringList &names = {}) {
        if (paint.kind == Paint::None || path.isEmpty()) return;
        out += nativePaintState(paint);
        if (paint.isPattern() && nativePatternPaint(paint, doc)) { fillPattern(path, paint, bbox, closedContours, names); return; }
        out += path.fillRule() == Qt::OddEvenFill ? QStringLiteral("1 XR\n") : QStringLiteral("0 XR\n");
        if (paint.isGradient() && nativeGradient(paint, bbox, world)) { fillGradient(pageTransform().map(path), paint, bbox, false, closedContours, names); return; }
        // Other compositing paints are handled by flatten().
        out += paint.kind == Paint::Color ? paintOps(paint) : rgb(QColor(0x80, 0x80, 0x80));
        out += pathOps(pageTransform().map(path), QStringLiteral("f\n"), true, 3, closedContours, names);
        ++paints;
    }

    // A stroke the dialect's stroke operators can draw: a flat colour under a
    // uniform scale and rotation (anything else is outlined and filled).
    bool nativeStroke(const StrokeStyle &ss, const QRectF &bbox) const {
        if (ss.variable() || (ss.paint.kind != Paint::Color && !(opt.nativeAi && nativeGradient(ss.paint,bbox,world)))) return false;
        // A native record cannot carry a radial stroke's focal point. A
        // filled vector outline keeps that appearance.
        if(ss.paint.kind==Paint::Radial && ss.paint.g1!=ss.paint.g2)return false;
        const qreal scale = std::hypot(world.m11(), world.m12()), other = std::hypot(world.m21(), world.m22());
        return world.isAffine() && std::abs(scale - other) <= 1e-6 && std::abs(world.m11()*world.m21()+world.m12()*world.m22()) <= 1e-6;
    }
    QString strokeState(const StrokeStyle &ss) const {
        const qreal scale = std::hypot(world.m11(), world.m12());
        const int cap = ss.cap == Qt::RoundCap ? 1 : ss.cap == Qt::SquareCap ? 2 : 0;
        const int join = ss.join == Qt::RoundJoin ? 1 : ss.join == Qt::BevelJoin ? 2 : 0;
        QString state = ss.paint.isGradient() ? nativePaintState(ss.paint)+QStringLiteral("%1 R\n").arg(ss.paint.overprint ? 1 : 0) : paintOps(ss.paint, true);
        state += QStringLiteral("%1 w %2 J %3 j %4 M\n").arg(num(ss.width * scale)).arg(cap).arg(join).arg(num(std::max<qreal>(ss.miter, 1)));
        if (ss.dash.isEmpty()) state += QStringLiteral("[] 0 d\n");
        else {
            QStringList d; for (qreal v : ss.dash) d << num(std::max<qreal>(v, 0.01) * scale);
            if (d.size() % 2) d << d;
            state += QStringLiteral("[%1] %2 d\n").arg(d.join(QLatin1Char(' ')), num(ss.dashOffset * scale));
        }
        return state;
    }

    void strokePath(const QPainterPath &path, const StrokeStyle &ss, const QRectF &bbox, const QList<bool> &closedContours = {}, const QStringList &names = {}) {
        if (ss.paint.kind == Paint::None || ss.width <= 0 || path.isEmpty()) return;
        if (ss.variable()) { fillPath(Geometry::variableStrokeOutline(path, ss), ss.paint, bbox); return; }
        if (!nativeStroke(ss,bbox)) {
            QPainterPath outline=Geometry::strokeOutline(path,ss,closedContours);
            // Remove the retraced joins left by stroke expansion. Adobe can
            // antialias those zero-area folds as seams along a compound hole.
            if(ss.paint.kind==Paint::Radial && ss.paint.g1!=ss.paint.g2)outline=Geometry::simplified(outline);
            fillPath(outline,ss.paint,bbox);return;
        }
        if (ss.paint.isGradient()) { strokeGradient(path,ss,bbox,nullptr,closedContours,names); return; }
        out += strokeState(ss);
        out += pathOps(pageTransform().map(path), QStringLiteral("S\n"), true, 3, closedContours, names);
        ++paints;
    }

    void strokeGradient(const QPainterPath &path, const StrokeStyle &ss, const QRectF &bbox, const Paint *fill = nullptr, const QList<bool> &closedContours = {}, const QStringList &names = {}) {
        if (fill) out += fill->isGradient() ? nativePaintState(*fill)+QStringLiteral("%1 O\n").arg(fill->overprint ? 1 : 0) : paintOps(*fill);
        out += strokeState(ss);
        out += path.fillRule()==Qt::OddEvenFill ? QStringLiteral("1 XR\n") : QStringLiteral("0 XR\n");
        const QPainterPath pagePath=pageTransform().map(path);
        const QString paint=fill ? QStringLiteral("b\n") : QStringLiteral("S\n");
        int subpaths=0;for (int i=0;i<pagePath.elementCount();++i) subpaths+=pagePath.elementAt(i).isMoveTo();
        const bool compound=subpaths>1 || namedContours(names);
        QPainterPath last=pagePath;
        if (compound) {
            out+=QStringLiteral("*u\n");QPainterPath head;last={};int n=0;
            for (int i=0;i<pagePath.elementCount();++i) {
                const auto e=pagePath.elementAt(i);if(e.isMoveTo())++n;
                QPainterPath &dst=n==subpaths ? last : head;
                if(e.isMoveTo())dst.moveTo(e);
                else if(e.isLineTo())dst.lineTo(e);
                else if(e.isCurveTo() && i+2<pagePath.elementCount()){dst.cubicTo(e,pagePath.elementAt(i+1),pagePath.elementAt(i+2));i+=2;}
            }
            if (!head.isEmpty()) out+=pathOps(head,paint,false,12,closedContours.mid(0,subpaths-1),names.mid(0,subpaths-1));
        }
        out+=pathOps(last,QString(),false,12);++paints;
        if(nativeClippingPath)out+=closedContours.value(subpaths-1) ? QStringLiteral("h\nW\n") : QStringLiteral("H\nW\n");
        const QString terminal=pathOps(last,paint,false,3,closedContours.mid(subpaths-1)).right(2);
        const QString end=terminal==QLatin1String("b\n") || terminal==QLatin1String("s\n") ? QStringLiteral("2 BB\n") : QStringLiteral("1 BB\n");
        if(fill && fill->isGradient()){gradientInstance(pagePath,*fill,bbox);out+=end;}
        StrokeStyle solid=ss;solid.dash.clear();solid.dashOffset=0;
        const QPainterPath gradientPath=ss.paint.kind==Paint::Radial ? pagePath : pageTransform().map(Geometry::strokeOutline(path,solid,closedContours));
        gradientInstance(gradientPath,ss.paint,bbox,&ss,closedContours);
        out+=terminal+end;
        out+=artworkNameRecord(names.value(subpaths-1));
        if(compound)out+=QStringLiteral("*U\n");
    }

    // A filled and stroked path is one object in Illustrator (b/B), as in the file.
    void fillAndStroke(const QPainterPath &path, const Paint &fill, const StrokeStyle &ss, const QRectF &bbox, const QList<bool> &closedContours = {}, const QStringList &names = {}) {
        if (ss.paint.isGradient()) { strokeGradient(path,ss,bbox,&fill,closedContours,names); return; }
        out += path.fillRule() == Qt::OddEvenFill ? QStringLiteral("1 XR\n") : QStringLiteral("0 XR\n");
        if (fill.isGradient()) {
            out += strokeState(ss) + nativePaintState(fill);
            fillGradient(pageTransform().map(path), fill, bbox, true, closedContours, names);
            return;
        }
        out += paintOps(fill);
        out += strokeState(ss);
        out += pathOps(pageTransform().map(path), QStringLiteral("b\n"), true, 3, closedContours, names);
        ++paints;
    }

    // ── images ──
    // `rect` is in the current user space; the data goes top row first.
    void image(const QImage &src, const QRectF &rect, const Node *node=nullptr) {
        if (src.isNull() || rect.isEmpty()) return;
        const QImage img = src.convertToFormat(QImage::Format_RGB888);
        const int w = img.width(), h = img.height();
        QByteArray raw;
        int channels=3; bool alpha=false, tinted=false, nativeGray=false;
        PdfBlend::ProcessImage retained;
        if(node && nativeImageSource(node,colors,t_profileSpace.isEmpty() ? QStringLiteral("rgb") : t_profileSpace,&retained) && retained.components.size()==img.size()) {
            // Printable EPS keeps the verified 8-bit palette components;
            // only the native editing section needs the original XC index.
            nativeGray=opt.nativeAi && !retained.graySamples.isNull();tinted=nativeGray && retained.grayTintChannels;
            channels=nativeGray ? 1 : retained.channels;alpha=nativeGray && retained.grayAlpha;
            if(opt.nativeAi)for(int y=0;y<h;++y) {
                const auto coverage=reinterpret_cast<const quint16 *>(retained.coverage.constScanLine(y));
                for(int x=0;x<w;++x)alpha|=coverage[x]!=65535;
            }
            raw.reserve(w*h*(channels+int(alpha)));QByteArray coveragePlane;if(alpha)coveragePlane.reserve(w*h);
            for(int y=0;y<h;++y) {
                const auto row=reinterpret_cast<const QRgba64 *>(retained.components.constScanLine(y));
                const auto coverage=reinterpret_cast<const quint16 *>(retained.coverage.constScanLine(y));
                for(int x=0;x<w;++x) {
                    const quint16 samples[]={row[x].red(),row[x].green(),row[x].blue(),row[x].alpha()};
                    if(nativeGray)raw.append(char(reinterpret_cast<const quint16 *>(retained.graySamples.constScanLine(y))[x]/257));
                    else for(int c=0;c<channels;++c)raw.append(char(samples[c]/257));
                    if(alpha)coveragePlane.append(char(coverage[x]/257));
                }
            }
            // Modern XI stores coverage after all colour samples. Illustrator
            // drops alpha from the older hexadecimal AI8 raster representation.
            raw.append(coveragePlane);
        } else {
            raw.reserve(w*h*3);
            for (int y = 0; y < h; ++y) raw.append(reinterpret_cast<const char *>(img.constScanLine(y)), w * 3);
        }
        // AI8's raster matrix starts at the top left, with the image extending
        // down its negative Y axis. Explicit XH/F finishes the native object.
        const QTransform placement = QTransform(rect.width()/w, 0, 0, -rect.height()/h, rect.x(), rect.y()) * pageTransform();
        QString data = QStringLiteral("XI\n");
        if(alpha || tinted)data+=QString::fromLatin1(raw)+QLatin1Char('\n');
        else for (qsizetype offset = 0; offset < raw.size(); offset += 30)
            data += QLatin1Char('%') + QString::fromLatin1(raw.mid(offset, 30).toHex().toUpper()) + QLatin1Char('\n');
        // Written as Illustrator 8 writes an embedded image (its reader takes
        // nothing else): an empty file link, the matrix spaced as its own tokens.
        const QString m = QStringLiteral("[ %1 %2 %3 %4 %5 %6 ]").arg(num(placement.m11(), 8), num(placement.m12(), 8), num(placement.m21(), 8), num(placement.m22(), 8), num(placement.dx(), 8), num(placement.dy(), 8));
        if (opt.nativeAi) out += QStringLiteral("%1 %2 0 0 %3 Xy\n").arg(std::max(0,nativeBlend(nativeObjectBlend))).arg(num(nativeObjectAlpha,6)).arg(int(alpha));
        // Modern grayscale/alpha uses flag 16. XC's one-channel index plane
        // uses mask type 2, even when its tint has three or four components.
        const QString rasterFlags=tinted ? QStringLiteral("%1 %2 1 2 4 4 0 0").arg(int(alpha)).arg(alpha ? 16 : 0) : alpha ? QStringLiteral("1 %1 1 0 4 4 0 0").arg(channels==4 ? 18 : channels==3 ? 17 : 16) : QStringLiteral("0 0 0 0");
        QString sourceSpace;
        if(tinted) {
            QString tintOperands;
            for(int c=0;c<retained.grayTintChannels;++c)tintOperands+=QString::number(retained.grayTint[c],'g',17)+QLatin1Char(' ');
            // F applies the current fill to a colourized raster. Adobe drops
            // the tint on reopening if only the XC declaration is written.
            out+=QStringLiteral("0 O\n")+(retained.grayTintChannels==4 ? tintOperands+QStringLiteral("k\n") : retained.grayTintChannels==1 ? tintOperands+QStringLiteral("g\n") : QStringLiteral("0 0 0 0 ")+tintOperands+QStringLiteral("Xa\n"));
            sourceSpace=tintOperands;
            sourceSpace+=retained.grayTintChannels==4 ? QStringLiteral("/DeviceCMYK XC\n") : retained.grayTintChannels==1 ? QStringLiteral("/DeviceGray XC\n") : QStringLiteral("/DeviceRGB XC\n");
        } else if(opt.nativeAi && (alpha || channels==1)) {
            if(channels==1 && opt.nativeAi)out+=QStringLiteral("0 O\n0 g\n");
            sourceSpace=channels==4 ? QStringLiteral("/DeviceCMYK XN\n") : channels==3 ? QStringLiteral("/DeviceRGB XN\n") : QStringLiteral("/DeviceGray XN\n");
        }
        out += QStringLiteral("%AI5_File:\n%AI5_BeginRaster\n() 0 XG\n%7%1 %2 %3 %8 Xh\n%1 0 0 %2 %3 %2 %3 8 %5 %6\n%%BeginData: %4\n")
                   .arg(m).arg(w).arg(h).arg(data.size()).arg(channels).arg(rasterFlags).arg(sourceSpace).arg(tinted ? 2 : 0);
        out += data + QStringLiteral("%%EndData\nXH\n%AI5_EndRaster\nF\n");
        ++paints;
    }

    // ── the flattener ──
    // Renders everything up to and including `n` over the region the node
    // paints, and places it in page space; later objects draw over it.
    QRectF flattenRegion(const Node *n) const {
        const QTransform nodeWorld = QTransform(n->transform) * world;
        QRectF region = nodeWorld.mapRect(SceneRenderer::visualLocalBounds(n));
        if (const ClipDef *clip = clipFor(doc, n->clipRef)) {
            QTransform cs = nodeWorld;
            if (clip->objectBounds) { const QRectF bb = n->localPath().controlPointRect(); cs = QTransform(bb.width(), 0, 0, bb.height(), bb.x(), bb.y()) * nodeWorld; }
            region = region.intersected(cs.map(clip->unitedPath()).controlPointRect());
        }
        return region.intersected(page);
    }
    void flatten(const Node *n) { flattenRun({n}); }
    // Consecutive siblings that all need flattening become one raster: the
    // picture is the same (each would have carried everything beneath it),
    // the file is far smaller and the document is rendered once per run.
    void flattenRun(const std::vector<const Node *> &nodes) {
        QElapsedTimer timer; timer.start();
        QRectF region;
        for (const Node *n : nodes) region = region.united(flattenRegion(n));
        const Node *n = nodes.back();
        if (region.isEmpty()) return;
        // Raster dpi, held to a pixel budget so a page-sized region does not
        // become a hundred-megabyte image.
        qreal scale = std::clamp<qreal>(opt.dpi, 36, 2400) / 72.0;
        // Artwork that renders slowly (heavy raster effects) gets a smaller
        // budget, so that the whole export stays within reach: a render
        // should take about twenty seconds at most.
        const qreal budget = msPerMegapixel > 0 ? std::clamp<qreal>(20000.0 / msPerMegapixel * 1e6, 0.75e6, 6e6) : 6e6;
        if (region.width() * region.height() * scale * scale > budget) scale = std::max<qreal>(0.5, std::sqrt(budget / (region.width() * region.height())));
        // Align to the page's pixel grid. Rounding only the image size
        // stretches the rendered pixels back into a fractional region,
        // shifting edges and pattern tiles against the surrounding vectors.
        const qreal left = std::floor((region.left() - page.left()) * scale);
        const qreal top = std::floor((region.top() - page.top()) * scale);
        const qreal right = std::ceil((region.right() - page.left()) * scale);
        const qreal bottom = std::ceil((region.bottom() - page.top()) * scale);
        const int w = std::max(1, int(right - left));
        const int h = std::max(1, int(bottom - top));
        region = QRectF(page.left() + left / scale, page.top() + top / scale, w / scale, h / scale);
        QImage img(w, h, OmaColor::PaintFormat);
        img.fill(OmaColor::linearColor(bg.alpha() > 0 ? bg : QColor(Qt::white), doc.colorProfile));
        {
            QPainter p(&img);
            RenderOptions ro;
            ro.view = QTransform::fromScale(scale, scale);
            ro.view.translate(-region.x(), -region.y());
            ro.drawArtboards = opt.artboardBackgrounds;
            ro.checkerboard = false;
            ro.baseDir = baseDir;
            bool stopped = false;
            ro.stopAfter = n;
            ro.stopFlag = &stopped;
            ro.cullToClip = true;
            SceneRenderer::render(p, doc, ro);
            p.setCompositionMode(QPainter::CompositionMode_DestinationOver);
            p.resetTransform(); p.fillRect(img.rect(), Qt::white);
        }
        const QTransform saved = world; world = QTransform();
        image(OmaColor::output(img, OmaColor::linearSpace(doc.colorProfile), doc.colorProfile), region);
        world = saved;
        ++flattened;
        const qint64 ms = timer.elapsed(); flattenMs += ms;
        if (ms > 15000 || flattenMs > 60000) coalesce = true;
        const qreal rate = ms / std::max<qreal>(w * qreal(h) / 1e6, 0.05);
        msPerMegapixel = msPerMegapixel > 0 ? (msPerMegapixel + rate) / 2 : rate;
        if (trace) traceLine(QStringLiteral("eps flatten: %1 node(s) %2 region %3x%4 at %5x%6 px in %7 ms%8").arg(nodes.size()).arg(n->id).arg(region.width(), 0, 'f', 0).arg(region.height(), 0, 'f', 0).arg(w).arg(h).arg(ms).arg(coalesce ? QStringLiteral(" (coalescing)") : QString()));
    }

    // ── the tree ──
    QHash<QString,int> artworkNameCounts;
    QString artworkNameRecord(const QString &name) {
        if(!opt.nativeAi || name.isEmpty())return {};
        if(name.size()>4096)throw std::runtime_error("Illustrator artwork names cannot exceed 4096 characters.");
        QString uid;
        // XMLUID uses bare underscores for spaces and escaped UTF-16 units
        // for literal underscores, punctuation and supplementary characters.
        for(qsizetype i=0;i<name.size();++i) {
            const QChar c=name[i];
            if(c.isHighSurrogate()) {if(++i>=name.size() || !name[i].isLowSurrogate())throw std::runtime_error("Invalid Illustrator artwork name surrogate.");}
            else if(c.isLowSurrogate() || c.unicode()==0xfffe || c.unicode()==0xffff || (c.unicode()<32 && c!='\t' && c!='\n' && c!='\r'))
                throw std::runtime_error("Invalid XML character in Illustrator artwork name.");
        }
        for(QChar c:name)uid+=c==' ' ? QStringLiteral("_") : QStringLiteral("_x%1_").arg(int(c.unicode()),2,16,QLatin1Char('0')).toUpper().replace("_X","_x");
        const int occurrence=++artworkNameCounts[name];
        if(occurrence>1)uid+=QStringLiteral("_%1_").arg(occurrence-1,50,10,QLatin1Char('0'));
        return QStringLiteral("%_/ArtDictionary :\n%_/XMLUID : (%1) ; (AI10_ArtUID) ,\n%_;\n%_\n").arg(uid);
    }
    void artworkName(const QString &name) { out += artworkNameRecord(name); }
    QString pathOps(const QPainterPath &path, const QString &paint = {}, bool bracketCompound = true, int precision = 3,
                    const QList<bool> &closedContours = {}, const QStringList &names = {}) {
        QStringList postfix;
        if (opt.nativeAi && std::any_of(names.cbegin(), names.cend(), [](const QString &name) { return !name.isEmpty(); }))
            for (const QString &name : names) postfix.append(artworkNameRecord(name));
        return ::pathOps(path, paint, bracketCompound, precision, closedContours, postfix, nativeClippingPath && bracketCompound && !paint.isEmpty());
    }
    bool namedContours(const QStringList &names) const {
        return opt.nativeAi && std::any_of(names.cbegin(), names.cend(), [](const QString &name) { return !name.isEmpty(); });
    }
    bool nativeClippingPath=false;
    const Node *paintedClip(const Node *n) const {
        if(!opt.nativeAi || (n->type!=NodeType::Group && n->type!=NodeType::Layer) || n->isCompound() || n->children.size()!=2)return nullptr;
        const bool below=n->children[0]->type==NodeType::Path;
        const Node *content=n->children[below ? 1 : 0].get(),*mask=n->children[below ? 0 : 1].get();
        // Native clipping fills paint below content and strokes above it.
        // Ordinary SVG top-filled masks must retain their explicit paint order.
        if(!n->paintedClipMask() && (below ? mask->style.stroke.paint.kind!=Paint::None : mask->style.fill.kind!=Paint::None))return nullptr;
        const auto &style=content->style;
        if(content->type!=NodeType::Group || !content->name.isEmpty() || !content->transform.isIdentity()
            || !content->visible || content->locked || !content->maskRef.isEmpty() || style.opacity!=1
            || (!style.blend.isEmpty() && style.blend!=QLatin1String("normal")) || !style.effects.isEmpty()
            || !style.extras.isEmpty() || !style.fillEffects.isEmpty() || !style.strokeEffects.isEmpty())return nullptr;
        const ClipDef *clip=clipFor(doc,content->clipRef);
        if(!clip || clip->isMask || clip->objectBounds || !clip->content || !clip->content->transform.isIdentity()
            || clip->content->children.size()!=1)return nullptr;
        const Node *use=clip->content->children[0].get();
        if(use->type!=NodeType::Use || !use->symbolRef.isEmpty() || !use->transform.isIdentity()
            || !use->rect.topLeft().isNull() || !use->visible || doc.useTarget(use)!=mask)return nullptr;
        const QString rule=use->extraAttrs.value(QStringLiteral("clip-rule"));
        if(!n->paintedClipMask() && rule!=(mask->style.fillRule==Qt::OddEvenFill ? QLatin1String("evenodd") : QLatin1String("nonzero")))return nullptr;
        const auto &st=mask->style;
        if(mask->type!=NodeType::Path || !mask->clipRef.isEmpty() || !mask->maskRef.isEmpty()
            || !st.effects.isEmpty() || !st.fillEffects.isEmpty() || !st.strokeEffects.isEmpty()
            || !st.extras.isEmpty() || mask->brush.isValid() || mask->paintPath().isEmpty())return nullptr;
        const QTransform maskWorld=mask->transform*world;
        if(needsFlatten(mask,doc,baseDir,world)
            || (!singleNativeShape(mask,&maskWorld) && (st.fill.kind!=Paint::None || st.stroke.paint.kind!=Paint::None)))return nullptr;
        return mask;
    }
    // Illustrator layers may contain groups, but groups cannot contain layers.
    // Promote ordinary layer ancestors; inside clips, copies and symbols,
    // preserve the artwork as named groups instead of writing invalid nesting.
    int nativeGroupDepth=0;
    QHash<const Node *,bool> layerContainers;
    bool containsLayers(const Node *n) {
        if(!n || n->isCompound() || !n->isContainer())return false;
        if(layerContainers.contains(n))return layerContainers.value(n);
        bool found=false;
        for(const auto &child:n->children)if(child->type==NodeType::Layer || containsLayers(child.get())){found=true;break;}
        layerContainers.insert(n,found);return found;
    }

    void node(const Node *n, bool forceVisible = false) {
        if (opt.nativeAi && !forceVisible && nativeGroupDepth==0 && symbolDepth==0 && (n->type==NodeType::Layer || containsLayers(n))) { layer(n); return; }
        if ((!n->visible && !forceVisible && !opt.nativeAi) || n->type == NodeType::Unknown) return;
        // q…Q is a clipping group in the dialect (Illustrator expects its mask
        // path inside), so it wraps clipped nodes only; u/U isolates the rest.
        const ClipDef *clip = clipFor(doc, n->clipRef);
        if (clip) {
            out += QStringLiteral("q\n");
            ++nativeGroupDepth;
            QTransform cs = n->transform;
            if (clip->objectBounds) { const QRectF bb=n->localPath().controlPointRect(); cs=QTransform(bb.width(),0,0,bb.height(),bb.x(),bb.y())*cs; }
            const QPainterPath boundary=clip->unitedPath();
            // Generic clips also need their own winding rule: a preceding
            // object's fill must not decide whether this boundary has holes.
            out += boundary.fillRule()==Qt::OddEvenFill ? QStringLiteral("1 XR\n") : QStringLiteral("0 XR\n");
            out += pathOps((cs * pageTransform()).map(boundary), QStringLiteral("h\nW\nn\n"));
        }
        if (opt.nativeAi)
            out += QStringLiteral("%1 A\n%2 Xw\n").arg(n->locked ? 1 : 0).arg(n->visible || forceVisible ? 0 : 1);
        // If later edits exceed the native painted-mask shape vocabulary,
        // flatten the complete phased group, never serialize its storage order
        // (content then mask) as if that were its visual paint order.
        if ((n->paintedClipMask() && !paintedClip(n)) || needsFlatten(n, doc, baseDir, world)
            || (n->type == NodeType::Use && treeNeedsFlatten(n, doc, baseDir, world))) flatten(n);
        else body(n);
        if (opt.nativeAi) out += QStringLiteral("0 A\n0 Xw\n");
        if (clip) { out += QStringLiteral("Q\n"); --nativeGroupDepth; }
        artworkName(n->name);
    }

    void children(const Node *n) {
        const QList<QTransform> copies = Effects::copyTransforms(n->style.effects, SceneRenderer::visualLocalBounds(n));
        for (const QTransform &t : copies) {
            const bool copy = copies.size() > 1 || !t.isIdentity();
            if (copy) { out += QStringLiteral("u\n"); ++nativeGroupDepth; }
            const QTransform inner = world;
            world = t * world;
            siblings(n->children);
            world = inner;
            if (copy) { out += QStringLiteral("U\n"); --nativeGroupDepth; }
        }
    }

    // A shape whose only reason to flatten is its opacity, lying over one
    // flat colour, is the same picture as an opaque shape in the blended
    // colour, and that stays a path Illustrator can edit.
    // A plain solid-filled leaf, as the blended-colour rewrite needs it.
    static bool plainSolidLeaf(const Node *c, bool opaque = true) {
        const Style &st = c->style;
        return (c->type == NodeType::Path || c->type == NodeType::Rect || c->type == NodeType::Ellipse) && c->visible
            && (!opaque || st.opacity >= 1) && st.blend.isEmpty() && c->maskRef.isEmpty() && c->clipRef.isEmpty() && st.effects.isEmpty() && st.fillEffects.isEmpty() && st.strokeEffects.isEmpty() && st.extras.isEmpty()
            && st.fill.kind == Paint::Color && st.stroke.paint.kind == Paint::None && st.fill.color.alpha() == 255 && c->brush.isValid() == false;
    }
    // `n` is a translucent leaf, or a translucent group of plain leaves (a
    // PDF transparency group): inside the group its children are opaque, so
    // each one shows as its own colour blended once with what lies beneath.
    static bool translucentSolid(const Node *n) {
        const Style &st = n->style;
        if (n->type == NodeType::Image || n->type == NodeType::Use || n->type == NodeType::Text || n->type == NodeType::Unknown) return false;
        if (st.opacity >= 1 || st.opacity <= 0 || !st.blend.isEmpty() || !n->maskRef.isEmpty() || !n->clipRef.isEmpty() || !st.effects.isEmpty() || !st.fillEffects.isEmpty() || !st.strokeEffects.isEmpty() || !st.extras.isEmpty()) return false;
        if (n->isContainer()) {
            if (n->isCompound() || n->childCount() == 0 || n->childCount() > 64) return false;
            for (const auto &c : n->children) if (!plainSolidLeaf(c.get())) return false;
            return true;
        }
        return plainSolidLeaf(n, false);
    }
    // Whether the picture beneath `n` over `region`, with `hidden` not drawn,
    // is one flat colour; that colour in linear light.
    bool probeFlat(const Node *n, const QRectF &region, const std::vector<const Node *> &hidden, QColor *colour) const {
        if (region.isEmpty()) return false;
        const int w = std::clamp(int(std::ceil(region.width() / 4)), 4, 64), h = std::clamp(int(std::ceil(region.height() / 4)), 4, 64);
        QImage img(w, h, OmaColor::PaintFormat);
        img.fill(OmaColor::linearColor(bg.alpha() > 0 ? bg : QColor(Qt::white), doc.colorProfile));
        {
            QPainter p(&img);
            RenderOptions ro;
            ro.view = QTransform::fromScale(w / region.width(), h / region.height());
            ro.view.translate(-region.x(), -region.y());
            ro.drawArtboards = opt.artboardBackgrounds; ro.checkerboard = false; ro.baseDir = baseDir; ro.cullToClip = true;
            bool stopped = false; ro.stopAfter = n; ro.stopFlag = &stopped;
            std::vector<Node *> shown;
            for (const Node *c : hidden) { Node *m = const_cast<Node *>(c); if (m->visible) { m->visible = false; shown.push_back(m); } }
            SceneRenderer::render(p, doc, ro);
            for (Node *m : shown) m->visible = true;
            p.setCompositionMode(QPainter::CompositionMode_DestinationOver);
            p.resetTransform(); p.fillRect(img.rect(), Qt::white);
        }
        const QImage probe = img.convertToFormat(QImage::Format_RGBA32FPx4);
        const auto *first = reinterpret_cast<const float *>(probe.constScanLine(0));
        for (int y = 0; y < h; ++y) {
            const auto *row = reinterpret_cast<const float *>(probe.constScanLine(y));
            for (int x = 0; x < w; ++x) for (int k = 0; k < 3; ++k) if (std::abs(row[x * 4 + k] - first[k]) > 0.004f) {
                if (trace) {
                    QStringList ids; for (const Node *c : hidden) ids << c->id;
                    traceLine(QStringLiteral("eps probe: %1 region %2,%3 %4x%5 not flat at %6,%7; hidden %8").arg(n->id).arg(region.x(), 0, 'f', 1).arg(region.y(), 0, 'f', 1).arg(region.width(), 0, 'f', 1).arg(region.height(), 0, 'f', 1).arg(x).arg(y).arg(ids.join(QLatin1Char(' '))));
                }
                return false;
            }
        }
        *colour = QColor::fromRgbF(std::clamp(first[0], 0.0f, 1.0f), std::clamp(first[1], 0.0f, 1.0f), std::clamp(first[2], 0.0f, 1.0f));
        return true;
    }
    bool solidOverFlat(const Node *n, QColor *backdrop) {
        if (!translucentSolid(n)) return false;
        const QTransform nodeWorld = QTransform(n->transform) * world;
        return probeFlat(n, nodeWorld.mapRect(SceneRenderer::visualLocalBounds(n)).intersected(page), {n}, backdrop);
    }

    // ── planar flattening ──
    // A translucent shape over several flat colours is the same picture as
    // one opaque piece per colour region, each in its blended colour: the
    // way Illustrator's own flattener keeps transparency as paths. The
    // shapes beneath are gathered in paint order, the probe confirms nothing
    // else paints there, and the pieces come from path intersection.
    struct Backdrop { QPainterPath path; QColor colour; };   // page space, encoded colour
    struct Piece { QPainterPath path; QColor colour; };
    struct PlanarPlan { const Node *node = nullptr; bool ok = false; std::vector<Piece> pieces; };
    PlanarPlan planarCache;
    static bool plainOpaqueLeaf(const Node *c) {
        const Style &st = c->style;
        if (!(c->type == NodeType::Path || c->type == NodeType::Rect || c->type == NodeType::Ellipse) || !c->visible) return false;
        if (st.opacity < 1 || !st.blend.isEmpty() || !c->maskRef.isEmpty() || !c->clipRef.isEmpty() || !st.effects.isEmpty() || !st.fillEffects.isEmpty() || !st.strokeEffects.isEmpty() || !st.extras.isEmpty() || c->brush.isValid()) return false;
        if (!(st.fill.kind == Paint::None || (st.fill.kind == Paint::Color && st.fill.color.alpha() == 255))) return false;
        if (!(st.stroke.paint.kind == Paint::None || st.stroke.width <= 0 || (st.stroke.paint.kind == Paint::Color && st.stroke.paint.color.alpha() == 255 && !st.stroke.variable()))) return false;
        return st.fill.kind == Paint::Color || (st.stroke.paint.kind == Paint::Color && st.stroke.width > 0);
    }
    // Gathers what is painted before `stop` under `region`. Returns false as
    // soon as something there is not a plain opaque shape.
    mutable QString backdropRefusal;
    // `clipDoc` is the ancestors' clipping in page space (empty = none);
    // `chainBlock` names what makes an ancestor more than a plain group.
    bool gatherBackdrop(const Node *parent, const QTransform &toDoc, const char *chainBlock, const QPainterPath &clipDoc, const Node *stop, const QRectF &region, std::vector<Backdrop> &shapes, std::vector<const Node *> &hidden, bool &reached) const {
        auto refuse = [&](const Node *c, const char *why) { backdropRefusal = QStringLiteral("%1 (%2) %3").arg(c->id).arg(int(c->type)).arg(QLatin1String(why)); return false; };
        auto clipped = [&](const QPainterPath &shape) { return clipDoc.isEmpty() ? shape : shape.intersected(clipDoc); };
        for (const auto &child : parent->children) {
            const Node *c = child.get();
            if (c == stop) { reached = true; return true; }
            if (!c->visible || c->type == NodeType::Unknown) continue;
            const QTransform t = QTransform(c->transform) * toDoc;
            if (!t.mapRect(SceneRenderer::visualLocalBounds(c)).intersects(region)) {
                // Out of the way, unless the stop lies inside it.
                bool holdsStop = false;
                for (const Node *a = stop; a && !holdsStop; a = a->parent) holdsStop = a == c;
                if (!holdsStop) continue;
            }
            if (c->isContainer() && !c->isCompound()) {
                const Style &st = c->style;
                const char *block = chainBlock ? chainBlock : st.opacity < 1 ? "under a group that fades" : !st.blend.isEmpty() ? "under a group that blends" : !c->maskRef.isEmpty() ? "under a masked group"
                                  : !st.effects.isEmpty() || !st.extras.isEmpty() ? "under a group with effects" : nullptr;
                QPainterPath inner = clipDoc;
                if (!block && !c->clipRef.isEmpty()) {
                    // A clipped group: what lies in it shows through its clip.
                    const ClipDef *clip = clipFor(doc, c->clipRef);
                    if (!clip || clip->isMask) block = "under a masked group";
                    else {
                        QTransform cs = t;
                        if (clip->objectBounds) { const QRectF bb = c->localPath().controlPointRect(); cs = QTransform(bb.width(), 0, 0, bb.height(), bb.x(), bb.y()) * t; }
                        const QPainterPath clipPath = cs.map(clip->unitedPath());
                        if (clipPath.elementCount() > 3000) block = "under a clip with too many anchors";
                        else inner = clipDoc.isEmpty() ? clipPath : clipDoc.intersected(clipPath);
                    }
                }
                if (!gatherBackdrop(c, t, block, inner, stop, region, shapes, hidden, reached)) return false;
                if (reached) return true;
                continue;
            }
            if (chainBlock) return refuse(c, chainBlock);
            // Plain text beneath is its outline in its fill colour.
            if (c->type == NodeType::Text) {
                const Style &st = c->style;
                if (st.opacity < 1 || !st.blend.isEmpty() || !c->maskRef.isEmpty() || !c->clipRef.isEmpty() || !st.effects.isEmpty() || !st.fillEffects.isEmpty() || !st.extras.isEmpty()
                    || st.fill.kind != Paint::Color || st.fill.color.alpha() != 255 || (st.stroke.paint.kind != Paint::None && st.stroke.width > 0)) return refuse(c, "text that is not plain");
                const QPainterPath outline = c->textLayout().outline;
                if (outline.elementCount() > 6000) return refuse(c, "text with too many anchors");
                if (const QPainterPath shape = clipped(t.map(outline)); !shape.isEmpty()) shapes.push_back({shape, st.fill.color});
                hidden.push_back(c);
                if (shapes.size() > 48) return refuse(c, "too many shapes beneath");
                continue;
            }
            if (!plainOpaqueLeaf(c)) return refuse(c, c->type == NodeType::Image ? "an image" : c->type == NodeType::Use ? "an instance" : c->style.fill.isGradient() || c->style.stroke.paint.isGradient() ? "a gradient" : c->style.fill.isPattern() ? "a pattern" : c->isCompound() ? "a compound path" : "not a plain opaque shape");
            const QPainterPath local = c->paintPath();
            if (local.elementCount() > 3000) return refuse(c, "too many anchors");
            const Style &st = c->style;
            auto fillShape = [&] { if (st.fill.kind == Paint::Color) if (const QPainterPath shape = clipped(t.map(local)); !shape.isEmpty()) shapes.push_back({shape, st.fill.color}); };
            auto strokeShape = [&] { if (st.stroke.paint.kind == Paint::Color && st.stroke.width > 0) if (const QPainterPath shape = clipped(t.map(Geometry::strokeOutline(local, st.stroke))); !shape.isEmpty()) shapes.push_back({shape, st.stroke.paint.color}); };
            if (st.strokeBelow) { strokeShape(); fillShape(); } else { fillShape(); strokeShape(); }
            hidden.push_back(c);
            if (shapes.size() > 48) return refuse(c, "too many shapes beneath");
        }
        return true;
    }
    const PlanarPlan &planarPlan(const Node *n) {
        if (planarCache.node == n) return planarCache;
        planarCache = PlanarPlan(); planarCache.node = n;
        auto giveUp = [&](const char *why) -> const PlanarPlan & { if (trace) traceLine(QStringLiteral("eps planar: %1 gives up: %2").arg(n->id, QLatin1String(why))); return planarCache; };
        if (!translucentSolid(n)) return giveUp("not a translucent solid");
        const QTransform nodeWorld = QTransform(n->transform) * world;
        const QRectF region = nodeWorld.mapRect(SceneRenderer::visualLocalBounds(n)).intersected(page);
        if (region.isEmpty()) return giveUp("off the page");
        std::vector<Backdrop> shapes; std::vector<const Node *> hidden; bool reached = false;
        backdropRefusal.clear();
        if (!gatherBackdrop(doc.root(), QTransform(), nullptr, QPainterPath(), n, region, shapes, hidden, reached)) return giveUp(qPrintable(QStringLiteral("beneath it: ") + backdropRefusal));
        if (!reached) return giveUp("node not found");
        if (shapes.empty()) return giveUp("nothing beneath (solidOverFlat's case)");
        hidden.push_back(n);
        QColor ground;
        if (!probeFlat(n, region, hidden, &ground)) return giveUp("the rest beneath is not flat");
        const qreal opacity = n->style.opacity;
        std::vector<std::pair<QPainterPath, QColor>> sources;   // page space, own colour
        if (n->isContainer()) for (const auto &c : n->children) sources.push_back({(QTransform(c->transform) * nodeWorld).map(c->paintPath()), c->style.fill.color});
        else sources.push_back({nodeWorld.map(n->paintPath()), n->style.fill.color});
        for (const auto &s : sources) {
            if (s.first.elementCount() > 3000) return giveUp("too many anchors");
            QPainterPath remaining = s.first;
            for (auto it = shapes.rbegin(); it != shapes.rend() && !remaining.isEmpty(); ++it) {
                if (!remaining.controlPointRect().intersects(it->path.controlPointRect())) continue;
                const QPainterPath piece = remaining.intersected(it->path);
                if (piece.isEmpty()) continue;
                planarCache.pieces.push_back({piece, blendedOver(s.second, opacity, OmaColor::linearColor(it->colour, doc.colorProfile), n)});
                remaining = remaining.subtracted(it->path);
                if (planarCache.pieces.size() > 400) return giveUp("too many pieces");
            }
            if (!remaining.isEmpty()) planarCache.pieces.push_back({remaining, blendedOver(s.second, opacity, ground, n)});
        }
        planarCache.ok = !planarCache.pieces.empty();
        if (trace) traceLine(QStringLiteral("eps planar: %1 -> %2 pieces over %3 shapes").arg(n->id).arg(planarCache.pieces.size()).arg(shapes.size()));
        return planarCache;
    }
    bool planarShape(const Node *n) {
        const PlanarPlan &plan = planarPlan(n);
        if (!plan.ok) return false;
        const QTransform saved = world; world = QTransform();
        if (plan.pieces.size() > 1) out += QStringLiteral("u\n");
        for (const Piece &piece : plan.pieces) fillPath(piece.path, Paint::solid(piece.colour), piece.path.controlPointRect());
        if (plan.pieces.size() > 1) out += QStringLiteral("U\n");
        world = saved;
        return true;
    }
    // The colour a solid shows at `opacity` over the linear-light backdrop, encoded.
    QColor blendedOver(const QColor &colour, qreal opacity, const QColor &backdrop, const Node *node) const {
        bool encoded = !linearLight;
        for (const Node *at = node; at; at = at->parent) {
            const QString space = at->extraAttrs.value(QStringLiteral("color-interpolation"));
            if (space == QLatin1String("sRGB") || space == QLatin1String("linearRGB")) { encoded = space == QLatin1String("sRGB"); break; }
            const auto group = QJsonDocument::fromJson(QByteArray::fromBase64(at->extraAttrs.value(QStringLiteral("omavector:pdf-group")).toLatin1())).object();
            if (group.value("space").toString() == QLatin1String("rgb")) { encoded = true; break; }
        }
        if (encoded) {
            QImage pixel(1, 1, QImage::Format_RGBA32FPx4); pixel.setPixelColor(0, 0, backdrop);
            const QColor back = OmaColor::output(pixel, OmaColor::linearSpace(doc.colorProfile), doc.colorProfile).pixelColor(0, 0);
            return QColor::fromRgbF(colour.redF() * opacity + back.redF() * (1 - opacity),
                colour.greenF() * opacity + back.greenF() * (1 - opacity), colour.blueF() * opacity + back.blueF() * (1 - opacity));
        }
        const QColor lin = OmaColor::linearColor(colour, doc.colorProfile);
        QImage pixel(1, 1, QImage::Format_RGBA32FPx4);
        auto *v = reinterpret_cast<float *>(pixel.bits());
        v[0] = float(lin.redF() * opacity + backdrop.redF() * (1 - opacity)); v[1] = float(lin.greenF() * opacity + backdrop.greenF() * (1 - opacity)); v[2] = float(lin.blueF() * opacity + backdrop.blueF() * (1 - opacity)); v[3] = 1;
        return OmaColor::output(pixel, OmaColor::linearSpace(doc.colorProfile), doc.colorProfile).convertToFormat(QImage::Format_RGBA32FPx4).pixelColor(0, 0);
    }
    void solidShape(const Node *n, const QColor &backdrop) {
        const QTransform saved = world;
        world = QTransform(n->transform) * world;
        const qreal opacity = n->style.opacity;
        if (n->isContainer()) {
            if (n->childCount() > 1) out += QStringLiteral("u\n");
            for (const auto &c : n->children) {
                const QTransform inner = world; world = QTransform(c->transform) * world;
                fillPath(c->paintPath(), Paint::solid(blendedOver(c->style.fill.color, opacity, backdrop, n)), c->paintPath().boundingRect());
                world = inner;
            }
            if (n->childCount() > 1) out += QStringLiteral("U\n");
        } else fillPath(n->paintPath(), Paint::solid(blendedOver(n->style.fill.color, opacity, backdrop, n)), n->paintPath().boundingRect());
        world = saved;
    }
    // The children of a container in order, consecutive flattened ones as one raster.
    void siblings(const std::vector<std::unique_ptr<Node>> &children) {
        std::vector<const Node *> v; v.reserve(children.size());
        for (const auto &c : children) v.push_back(c.get());
        siblings(v);
    }
    void siblings(const std::vector<const Node *> &children) {
        auto flat = [&](const Node *c) { return !(opt.nativeAi && c->type == NodeType::Layer) && c->visible && c->type != NodeType::Unknown && (needsFlatten(c, doc, baseDir, world) || (c->type == NodeType::Use && treeNeedsFlatten(c, doc, baseDir, world))); };
        for (size_t i = 0; i < children.size();) {
            // Heavy effects have a substantial fixed cost per traversal, even
            // at low dpi. Once measured, composite the remaining siblings in
            // one pass if any of their descendants require flattening. Keeping
            // only direct flattened siblings together misses nested PDF groups.
            if (coalesce && !opt.nativeAi && std::any_of(children.begin() + i, children.end(), [&](const Node *c) {
                    return c->visible && treeNeedsFlatten(c, doc, baseDir, world);
                })) {
                std::vector<const Node *> remainder(children.begin() + i, children.end());
                flattenRun(remainder);
                break;
            }
            const Node *c = children[i];
            if (!flat(c)) { node(c); ++i; continue; }
            QColor blended;
            if (solidOverFlat(c, &blended)) { solidShape(c, blended); ++i; continue; }
            if (planarShape(c)) { ++i; continue; }
            std::vector<const Node *> run;
            for (; i < children.size() && flat(children[i]); ++i) {
                const Node *d = children[i];
                QColor c2;
                if (!run.empty() && (solidOverFlat(d, &c2) || planarPlan(d).ok)) break;
                run.push_back(d);
            }
            // Costly flattening (effects-heavy artwork): the plain objects
            // between this stretch of flattened siblings and the next ones
            // become pixels too, so the document is rendered once for the
            // stretch rather than once for every object in it.
            if (coalesce && !opt.nativeAi) {
                size_t j = i; int gap = 0;
                while (j < children.size() && gap <= 12) {
                    if (flat(children[j])) { for (; i <= j; ++i) run.push_back(children[i]); gap = 0; }
                    else ++gap;
                    ++j;
                }
            }
            if (run.size() == 1) node(run.front()); else flattenRun(run);
        }
    }

    bool singleNativeShape(const Node *n, const QTransform *paintWorld = nullptr) const {
        if(!opt.nativeAi || !(n->type==NodeType::Path || n->type==NodeType::Rect || n->type==NodeType::Ellipse || n->type==NodeType::Line))return false;
        const auto &s=n->style;
        if(!s.effects.isEmpty() || !s.fillEffects.isEmpty() || !s.strokeEffects.isEmpty() || !s.extras.isEmpty() || n->brush.isValid() || n->paintPath().isEmpty())return false;
        const bool fill=n->type!=NodeType::Line && s.fill.kind!=Paint::None,stroke=s.stroke.paint.kind!=Paint::None && s.stroke.width>0;
        if(stroke && !nativeStroke(s.stroke,n->paintPath().boundingRect()))return false;
        if(fill && stroke)return !s.strokeBelow && (s.fill.kind==Paint::Color || nativeGradient(s.fill,n->paintPath().boundingRect(),paintWorld ? *paintWorld : world))
            && std::abs(uniformAlpha(s.fill)-1)<1e-6 && std::abs(uniformAlpha(s.stroke.paint)-1)<1e-6;
        return stroke || (fill && (s.fill.kind==Paint::Color || s.fill.isGradient())) || (nativeClippingPath && !fill && !stroke);
    }
    void body(const Node *n) {
        const QTransform saved = world;
        world = QTransform(n->transform) * world;
        const Node *clipArtwork=paintedClip(n);
        const auto clipCopies=clipArtwork ? Effects::copyTransforms(n->style.effects,SceneRenderer::visualLocalBounds(n)) : QList<QTransform>{};
        const bool singleClip=clipArtwork && clipCopies.size()==1;
        // Native symbols carry their own flags and appearance. Expanded SVG
        // clones still need a group around their multiple drawing operators.
        const bool nativeInstance=opt.nativeAi && n->type==NodeType::Use && !n->symbolRef.isEmpty();
        const bool group = !nativeInstance && (n->isContainer() || n->type == NodeType::Use || (opt.nativeAi && (n->style.opacity < 1 || !n->style.blend.isEmpty()) && n->type!=NodeType::Image && !singleNativeShape(n)));
        const qreal previousAlpha=nativeObjectAlpha;const QString previousBlend=nativeObjectBlend;
        nativeObjectAlpha=group ? 1 : n->style.opacity;nativeObjectBlend=group ? QString() : n->style.blend;
        if (group) {
            ++nativeGroupDepth;
            out += singleClip ? QStringLiteral("q\n") : QStringLiteral("u\n");
            // A/Xw describe the next object. The parent group captures its
            // own flags at u; its children keep their independent flags.
            if (opt.nativeAi) out += QStringLiteral("0 A\n0 Xw\n");
        }
        if(clipArtwork) {
            for(const QTransform &copy:clipCopies) {
                if(!singleClip){out+=QStringLiteral("q\n");++nativeGroupDepth;}
                const QTransform savedWorld=world;world=copy*world;
                children(n->children[n->children.front().get()==clipArtwork ? 1 : 0].get());
                const bool previousClip=nativeClippingPath;
                nativeClippingPath=true;node(clipArtwork);nativeClippingPath=previousClip;
                world=savedWorld;
                if(!singleClip){out+=QStringLiteral("Q\n");--nativeGroupDepth;}
            }
        } else if (n->isContainer() && !n->isCompound()) {
            children(n);
        } else if (n->type == NodeType::Use) {
            const Node *target = doc.useTarget(n);
            UseDepthGuard guard;
            if (target && guard.ok) {
                const QTransform ut = doc.useTransform(n);
                if (opt.nativeAi && !n->symbolRef.isEmpty()) {
                    QString name=symbolNames.value(n->symbolRef);
                    if (name.isEmpty()) {
                        name=target->name.isEmpty() ? n->symbolRef : target->name;
                        const QString base=name; int suffix=2;
                        while (usedSymbolNames.contains(name)) name=base+QStringLiteral(" %1").arg(suffix++);
                        symbolNames.insert(n->symbolRef,name); usedSymbolNames.insert(name);
                        const QString savedOut=out; out.clear(); const QTransform savedWorld=world;
                        // Definitions have their own origin; the instance
                        // matrix carries all page and placement transforms.
                        world=QTransform(1,0,0,-1,page.x(),page.bottom());
                        QScopedValueRollback<QString> context(t_nativeInstanceSpace,nativeTransparencySpace(n,doc));
                        ++symbolDepth;
                        // Reuse an imported definition's unchanged container.
                        // Named/styled groups and new SVG content remain artwork
                        // inside a native container; never flatten them away.
                        const Node *root=target->children.size()==1 ? target->children.front().get() : nullptr;
                        const bool reuseRoot=root && root->type==NodeType::Group && !root->isCompound()
                            && root->extraAttrs.value(QStringLiteral("omavector:ai-symbol-root"))==QLatin1String("true")
                            && root->name.isEmpty() && root->visible && !root->locked && root->transform.isIdentity()
                            && root->style.opacity==1 && root->style.blend.isEmpty() && root->clipRef.isEmpty() && root->maskRef.isEmpty()
                            && root->style.effects.isEmpty() && root->style.extras.isEmpty() && !paintedClip(root);
                        if(!reuseRoot)out+=QStringLiteral("u\n");
                        for (const auto &child:target->children) node(child.get());
                        if(!reuseRoot)out+=QStringLiteral("U\n");
                        out+=QStringLiteral("%_/ArtDictionary :\n%_5 /Int (AI13PatternRegistrationType) ,\n%_;\n9 () XW\n");
                        --symbolDepth;
                        symbolSetup+=QStringLiteral("%AI5_Begin_NonPrinting\nNp\n%AI14_BeginSymbol\n(%1)\n0 A\n0 Xw\n0 Ae\n%2%AI10_EndSymbol\n%AI5_End_NonPrinting--\n").arg(psString(name),out);
                        out=savedOut; world=savedWorld;
                    }
                    QTransform placement=ut*pageTransform();
                    if (symbolDepth) {
                        // Nested instances use Illustrator canvas coordinates,
                        // even though the enclosing definition's paths are local.
                        const QPointF origin=nativeRulerOrigin();
                        placement*=QTransform(1,0,0,-1,-origin.x(),origin.y());
                    }
                    out+=QStringLiteral("/SymbolInstance :\n(%1) /SymbolRef ,\n%2 %3 %4 %5 %6 %7 /RTransformMatrix\n;\n")
                        .arg(psString(name),num(placement.m11(),8),num(placement.m12(),8),num(placement.m21(),8),num(placement.m22(),8),num(placement.dx(),8),num(placement.dy(),8));
                    const bool appearance=nativeObjectAlpha<1 || !nativeObjectBlend.isEmpty();
                    if(appearance)
                        out+=QStringLiteral("%1 %2 0 2 0 Xy\n0 0 Xd\n")
                            .arg(std::max(0,nativeBlend(nativeObjectBlend))).arg(num(nativeObjectAlpha,6));
                    out+=appearance ? QStringLiteral("6 () XW\n0 1 0 0 0 Xy\n") : QStringLiteral("9 () XW\n");
                } else {
                out += QStringLiteral("u\n");
                const QTransform inner = world;
                world = ut * world;
                if (!n->symbolRef.isEmpty()) for (const auto &c : target->children) node(c.get());
                else node(target);
                world = inner;
                out += QStringLiteral("U\n");
                }
            }
        } else if (n->type == NodeType::Image) {
            image(SceneRenderer::imageFor(n->href, baseDir, doc.colorProfile), n->rect,n);
        } else {
            shape(n);
        }
        world = saved;
        if (group) {
            --nativeGroupDepth;
            out += singleClip ? QStringLiteral("Q\n") : QStringLiteral("U\n");
            if (opt.nativeAi && (n->style.opacity < 1 || !n->style.blend.isEmpty()))
                out += QStringLiteral("%1 %2 0 2 0 Xy\n0 0 Xd\n6 () XW\n0 1 0 0 0 Xy\n")
                    .arg(std::max(0, nativeBlend(n->style.blend))).arg(num(n->style.opacity, 6));
        }
        nativeObjectAlpha=previousAlpha;nativeObjectBlend=previousBlend;
    }

    int paints = 0;   // paint operators written so far (groups wrap more than one)

    // ── text objects ──
    // Plain text (one face, no runs, ASCII) stays text: Illustrator edits it
    // and lays it out again with the named font. PostScript draws it with the
    // rider's Type 3 copy of the glyphs, so the picture is the same.
    bool textObject(const Node *n) const {
        if (n->type != NodeType::Text || !opt.liveText) return false;
        const TextData &t = n->text;
        if (t.kind == TextData::OnPath || t.vertical || t.hasRuns() || t.usesReferencePointLayout() || !t.svgPositions.isEmpty() || !t.decoration.isEmpty() || t.text.trimmed().isEmpty()) return false;
        const Style &st = n->style;
        if (st.fill.kind != Paint::Color || st.stroke.paint.kind != Paint::None || !st.fillEffects.isEmpty() || !st.extras.isEmpty()) return false;
        const TextLayoutResult &layout = n->textLayout();
        if (!layout.embeddable || layout.glyphRuns.isEmpty() || layout.lines.isEmpty()) return false;
        const QRawFont font = layout.glyphRuns.first().run.rawFont();
        for (const TextGlyphRunPiece &piece : layout.glyphRuns) if (piece.run.rawFont() != font) return false;
        for (const TextLine &line : layout.lines) if (!encodable(line.text)) return false;
        return !PrintPdf::fontPostScriptName(font).isEmpty();
    }
    void writeTextObject(const Node *n) {
        const TextData &t = n->text;
        const TextLayoutResult &layout = n->textLayout();
        const QRawFont font = layout.glyphRuns.first().run.rawFont();
        QByteArray psName = PrintPdf::fontPostScriptName(font);
        // A substitute face stands in for a family this machine lacks: name
        // the family that was asked for, in PostScript style, so a machine
        // that has it (Illustrator's, usually) uses it; the rider still draws
        // with the substitute.
        if (!t.family.isEmpty() && font.familyName().compare(t.family, Qt::CaseInsensitive) != 0 && !font.familyName().startsWith(t.family, Qt::CaseInsensitive))
            psName = requestedPostScriptName(t.family, t.weight >= 600, t.italic);
        psName.replace(' ', '-'); psName.replace('(', '-'); psName.replace(')', '-'); psName.replace('/', '-');
        const QString alias = QStringLiteral("_") + QString::fromLatin1(psName);
        LiveFont &live = liveFonts[alias]; live.font = font; live.name = psName;
        QStringList lines;
        for (const TextLine &line : layout.lines) lines << line.text;
        // The anchor of the first line: Illustrator aligns every line to it.
        const TextLine &first = layout.lines.first();
        const QString align = t.kind == TextData::Area ? t.align : (t.anchor == QLatin1String("middle") ? QStringLiteral("center") : t.anchor == QLatin1String("end") ? QStringLiteral("right") : QStringLiteral("left"));
        const int ta = align == QLatin1String("center") ? 1 : align == QLatin1String("right") ? 2 : 0;
        const QPointF anchor(first.origin.x() + (ta == 1 ? first.width / 2 : ta == 2 ? first.width : 0), first.origin.y());
        // Text space: x right, y up, origin at the anchor → page. A uniform
        // scale in that matrix (imported PDF text is a 1 pt font scaled up)
        // goes into the size: Illustrator draws nothing for a 1 pt font.
        QTransform m = QTransform(1, 0, 0, -1, anchor.x(), anchor.y()) * pageTransform();   // pageTransform() includes `world`
        const qreal scale = std::sqrt(std::abs(m.determinant()));
        qreal size = t.size, leading = layout.lines.size() > 1 ? layout.lines[1].origin.y() - first.origin.y() : (t.lineHeight > 0 ? t.lineHeight : t.size * 1.2);
        qreal ascent = layout.ascent, descent = std::abs(layout.descent), shift = t.baselineShift;
        if (scale > 1e-6 && std::abs(scale - 1) > 1e-6) {
            size *= scale; leading *= scale; ascent *= scale; descent *= scale; shift *= scale;
            m = QTransform(m.m11() / scale, m.m12() / scale, m.m21() / scale, m.m22() / scale, m.dx(), m.dy());
        }
        out += QStringLiteral("0 To\n%1 %2 %3 %4 %5 %6 0 Tp\nTP\n0 Tr\n0 O\n").arg(num(m.m11()), num(m.m12()), num(m.m21()), num(m.m22()), num(m.dx()), num(m.dy()));
        out += paintOps(n->style.fill);
        out += QStringLiteral("0 XR\n/%1 %2 %3 %4 Tf\n%5 %6 Tz\n%7 Tt\n%8 0 Tl\n%9 Ts\n%10 Ta\n")
                   .arg(alias, num(size), num(ascent), num(-descent), num(t.scaleX), num(t.scaleY), num(size > 0 ? t.letterSpacing * scale / size * 1000 : 0), num(leading), num(shift)).arg(ta);
        out += QStringLiteral("(%1) Tx\nTO\n").arg(encodedText(live, lines.join(QLatin1Char('\r'))));
        ++paints;
    }
    // Area text in an upright frame: Illustrator lays the story out in the
    // frame again (justified paragraphs included); PostScript wraps it greedily.
    bool areaTextObject(const Node *n) const {
        if (n->type != NodeType::Text || !opt.liveText) return false;
        const TextData &t = n->text;
        if (t.kind != TextData::Area || t.vertical || t.hasRuns() || !t.decoration.isEmpty() || !t.svgPositions.isEmpty() || t.box.isEmpty() || t.text.trimmed().isEmpty()) return false;
        if (!t.linkNext.isEmpty() || !t.linkPrev.isEmpty() || t.indentLeft != 0 || t.indentRight != 0 || t.indentFirst != 0) return false;
        const Style &st = n->style;
        if (st.fill.kind != Paint::Color || st.stroke.paint.kind != Paint::None || !st.fillEffects.isEmpty() || !st.extras.isEmpty()) return false;
        const QTransform m = pageTransform();   // includes `world`, which already carries the node's transform
        if (std::abs(m.m11() - 1) > 1e-6 || std::abs(m.m22() + 1) > 1e-6 || std::abs(m.m12()) > 1e-6 || std::abs(m.m21()) > 1e-6) return false;
        if (!encodable(t.text)) return false;
        // Justified lines give up their glyph runs; the frame only needs its face.
        return !PrintPdf::fontPostScriptName(areaFont(n)).isEmpty();
    }
    QRawFont areaFont(const Node *n) const {
        const TextLayoutResult &layout = n->textLayout();
        if (!layout.glyphRuns.isEmpty()) return layout.glyphRuns.first().run.rawFont();
        QFont f = n->text.font(); f.setPixelSize(std::max(1, qRound(n->text.size)));
        return QRawFont::fromFont(f);
    }
    void writeAreaText(const Node *n) {
        const TextData &t = n->text;
        const TextLayoutResult &layout = n->textLayout();
        const QRawFont font = areaFont(n);
        const QString alias = fontAlias(font, t.family, t.weight, t.italic);
        LiveFont &live = liveFonts[alias];
        const QRectF box = pageTransform().mapRect(t.box);   // page space, y up
        const int ta = t.align == QLatin1String("center") ? 1 : t.align == QLatin1String("right") ? 2 : t.align == QLatin1String("justify") ? 3 : 0;
        const qreal leading = t.lineHeight > 0 ? t.lineHeight : t.size * 1.2;
        QString story = t.text; story.replace(QLatin1Char('\n'), QLatin1Char('\r'));
        // The frame path ends with n: Illustrator cannot open the file without it.
        out += QStringLiteral("1 To\n1 0 0 1 0 0 0 Tp\n%1 %2 m\n%3 %2 L\n%3 %4 L\n%1 %4 L\n%1 %2 L\nn\nTP\n0 Tr\n0 O\n").arg(num(box.left()), num(box.bottom()), num(box.right()), num(box.top()));
        out += paintOps(n->style.fill);
        out += QStringLiteral("0 XR\n/%1 %2 %3 %4 Tf\n%5 %6 Tz\n%7 Tt\n%8 %9 Tl\n0 Ts\n%10 Ta\n")
                   .arg(alias, num(t.size), num(layout.ascent > 0 ? layout.ascent : font.ascent()), num(-std::abs(layout.descent > 0 ? layout.descent : font.descent())), num(t.scaleX), num(t.scaleY), num(t.size > 0 ? t.letterSpacing / t.size * 1000 : 0), num(leading), num(t.spaceBefore + t.spaceAfter)).arg(ta);
        out += QStringLiteral("(%1) Tx\nTO\n").arg(encodedText(live, story));
        ++paints;
    }
    // Text on a path: the Illustrator 8 format places each character as
    // point text turned to the curve, and the characters stay editable
    // text there.
    bool pathTextFragments(const Node *n) const {
        if (n->type != NodeType::Text || !opt.liveText) return false;
        const TextData &t = n->text;
        if (t.kind != TextData::OnPath || t.vertical || t.hasRuns() || !t.decoration.isEmpty() || t.text.trimmed().isEmpty()) return false;
        const Style &st = n->style;
        if (st.fill.kind != Paint::Color || st.stroke.paint.kind != Paint::None || !st.fillEffects.isEmpty() || !st.extras.isEmpty()) return false;
        const TextLayoutResult &layout = n->textLayout();
        auto no = [&](const char *why) { if (trace) traceLine(QStringLiteral("eps path text: %1 not as fragments: %2").arg(n->id, QLatin1String(why))); return false; };
        if (layout.glyphs.isEmpty() || layout.glyphs.size() > 2000) return no("no placed glyphs");
        for (const TextGlyph &g : layout.glyphs) if (g.cluster.isEmpty() || !encodable(g.cluster)) return no("a character without a frame or outside the encoding");
        if (PrintPdf::fontPostScriptName(areaFont(n)).isEmpty()) return no("font without a PostScript name");
        return true;
    }
    void writePathTextFragments(const Node *n) {
        const TextData &t = n->text;
        const TextLayoutResult &layout = n->textLayout();
        const QRawFont font = areaFont(n);
        const QString alias = fontAlias(font, t.family, t.weight, t.italic);
        LiveFont &live = liveFonts[alias];
        const qreal ascent0 = layout.ascent > 0 ? layout.ascent : font.ascent(), descent0 = std::abs(layout.descent > 0 ? layout.descent : font.descent());
        out += QStringLiteral("u\n");
        for (const TextGlyph &g : layout.glyphs) {
            if (g.cluster.trimmed().isEmpty()) continue;
            // Text space (x right, y up, origin on the baseline under the
            // character's centre) → the character's frame → the page.
            QTransform m = QTransform(1, 0, 0, -1, 0, -t.baselineShift) * g.frame * pageTransform();
            const qreal scale = std::sqrt(std::abs(m.determinant()));
            qreal size = t.size, ascent = ascent0, descent = descent0;
            if (scale > 1e-6 && std::abs(scale - 1) > 1e-6) { size *= scale; ascent *= scale; descent *= scale; m = QTransform(m.m11() / scale, m.m12() / scale, m.m21() / scale, m.m22() / scale, m.dx(), m.dy()); }
            out += QStringLiteral("0 To\n%1 %2 %3 %4 %5 %6 0 Tp\nTP\n0 Tr\n0 O\n").arg(num(m.m11()), num(m.m12()), num(m.m21()), num(m.m22()), num(m.dx()), num(m.dy()));
            out += paintOps(n->style.fill);
            out += QStringLiteral("0 XR\n/%1 %2 %3 %4 Tf\n%5 %6 Tz\n0 Tt\n%7 0 Tl\n0 Ts\n1 Ta\n").arg(alias, num(size), num(ascent), num(-descent), num(t.scaleX), num(t.scaleY), num(size * 1.2));
            out += QStringLiteral("(%1) Tx\nTO\n").arg(encodedText(live, g.cluster));
            ++paints;
        }
        out += QStringLiteral("U\n");
    }
    // Text with mixed formatting or decorations: one text object per shaped
    // run, as the Illustrator 8 format has it, with underlines and strike-throughs as
    // paths of their own.
    bool textRuns(const Node *n) const {
        if (n->type != NodeType::Text || !opt.liveText) return false;
        const TextData &t = n->text;
        if (t.kind == TextData::OnPath || t.vertical || !t.svgPositions.isEmpty() || t.text.trimmed().isEmpty()) return false;
        if (!t.hasRuns() && t.decoration.isEmpty() && !t.usesReferencePointLayout()) return false;   // plain text is one object
        const Style &st = n->style;
        if (st.fill.kind != Paint::Color || st.stroke.paint.kind != Paint::None || !st.fillEffects.isEmpty() || !st.extras.isEmpty()) return false;
        const TextLayoutResult &layout = n->textLayout();
        if (!layout.embeddable || layout.glyphRuns.isEmpty()) return false;
        for (const TextGlyphRunPiece &piece : layout.glyphRuns) {
            for (const QString &g : piece.glyphText) if (!encodable(g)) return false;
            if (PrintPdf::fontPostScriptName(piece.run.rawFont()).isEmpty()) return false;
            if (t.usesReferencePointLayout()) {
                // This live EPS route uses the named font's character map.
                // Shaped ligatures/contextual glyphs need the public outline
                // fallback; private native text still retains the story.
                const auto ids = piece.run.glyphIndexes();
                if (ids.size() != piece.glyphText.size() || ids.size() != piece.run.positions().size()) return false;
                for (qsizetype i = 0; i < ids.size(); ++i) {
                    const QString &spelling = piece.glyphText[i];
                    const auto mapped = piece.run.rawFont().glyphIndexesForString(spelling);
                    if (spelling.size() != 1 || mapped.size() != 1 || mapped.first() != ids[i]) return false;
                }
            }
        }
        return true;
    }
    QString fontAlias(const QRawFont &font, const QString &requestedFamily, int weight, bool italic) {
        QByteArray psName = PrintPdf::fontPostScriptName(font);
        if (!requestedFamily.isEmpty() && font.familyName().compare(requestedFamily, Qt::CaseInsensitive) != 0 && !font.familyName().startsWith(requestedFamily, Qt::CaseInsensitive))
            psName = requestedPostScriptName(requestedFamily, weight >= 600, italic);
        psName.replace(' ', '-'); psName.replace('(', '-'); psName.replace(')', '-'); psName.replace('/', '-');
        const QString alias = QStringLiteral("_") + QString::fromLatin1(psName);
        LiveFont &live = liveFonts[alias]; live.font = font; live.name = psName;
        return alias;
    }
    void writeTextRuns(const Node *n) {
        const TextData &t = n->text;
        const TextLayoutResult &layout = n->textLayout();
        if (!layout.decorations.isEmpty()) {
            out += paintOps(n->style.fill);
            out += QStringLiteral("0 XR\n");
            out += pathOps(pageTransform().map(layout.decorations), QStringLiteral("f\n"));
            ++paints;
        }
        // A run's family may be the story's or one of its runs'; a face that
        // matches none of them stood in for a missing font.
        QStringList families{t.family};
        for (const TextRun &run : t.runs) if (run.props.contains(QStringLiteral("family"))) families << run.props.value(QStringLiteral("family")).toString();
        for (const TextGlyphRunPiece &piece : layout.glyphRuns) {
            QString text; for (const QString &g : piece.glyphText) text += g;
            if (text.trimmed().isEmpty() || piece.run.positions().isEmpty()) continue;
            const QRawFont font = piece.run.rawFont();
            QString requested;
            for (const QString &family : families) if (font.familyName().compare(family, Qt::CaseInsensitive) == 0 || font.familyName().startsWith(family, Qt::CaseInsensitive)) { requested.clear(); break; } else requested = t.family;
            const QString alias = fontAlias(font, requested, font.weight(), font.style() != QFont::StyleNormal);
            LiveFont &live = liveFonts[alias];
            if (t.usesReferencePointLayout()) {
                // Keep each shaped position. Re-emitting one concatenated
                // Tx string would discard kerning, tracking and item gaps.
                const auto positions = piece.run.positions();
                for (qsizetype i = 0; i < positions.size(); ++i) {
                    const QPointF at = piece.origin + positions[i];
                    QTransform m = QTransform(1, 0, 0, -1, at.x(), at.y()) * piece.transform * layout.glyphTransform * pageTransform();
                    const qreal scale = std::sqrt(std::abs(m.determinant()));
                    qreal size = font.pixelSize(), ascent = font.ascent(), descent = std::abs(font.descent());
                    if (scale > 1e-12 && std::abs(scale - 1) > 1e-12) {
                        size *= scale; ascent *= scale; descent *= scale;
                        m = QTransform(m.m11() / scale, m.m12() / scale, m.m21() / scale, m.m22() / scale, m.dx(), m.dy());
                    }
                    out += QStringLiteral("0 To\n%1 %2 %3 %4 %5 %6 0 Tp\nTP\n0 Tr\n0 O\n").arg(num(m.m11()), num(m.m12()), num(m.m21()), num(m.m22()), num(m.dx()), num(m.dy()));
                    out += paintOps(TextLayout::runPaint(n->style.fill,piece.color,piece.pdfSource));
                    out += QStringLiteral("0 XR\n/%1 %2 %3 %4 Tf\n100 100 Tz\n0 Tt\n%5 0 Tl\n0 Ts\n0 Ta\n(%6) Tx\nTO\n").arg(alias, num(size), num(ascent), num(-descent), num(size * 1.2), encodedText(live, piece.glyphText[i]));
                    ++paints;
                }
                continue;
            }
            const QPointF at = piece.origin + piece.run.positions().first();
            QTransform m = QTransform(1, 0, 0, -1, at.x(), at.y()) * layout.glyphTransform * pageTransform();
            const qreal scale = std::sqrt(std::abs(m.determinant()));
            qreal size = font.pixelSize(), ascent = font.ascent(), descent = std::abs(font.descent());
            if (scale > 1e-6 && std::abs(scale - 1) > 1e-6) {
                size *= scale; ascent *= scale; descent *= scale;
                m = QTransform(m.m11() / scale, m.m12() / scale, m.m21() / scale, m.m22() / scale, m.dx(), m.dy());
            }
            out += QStringLiteral("0 To\n%1 %2 %3 %4 %5 %6 0 Tp\nTP\n0 Tr\n0 O\n").arg(num(m.m11()), num(m.m12()), num(m.m21()), num(m.m22()), num(m.dx()), num(m.dy()));
            out += paintOps(TextLayout::runPaint(n->style.fill,piece.color,piece.pdfSource));
            out += QStringLiteral("0 XR\n/%1 %2 %3 %4 Tf\n100 100 Tz\n0 Tt\n%5 0 Tl\n0 Ts\n0 Ta\n(%6) Tx\nTO\n").arg(alias, num(size), num(ascent), num(-descent), num(size * 1.2), encodedText(live, text));
            ++paints;
        }
    }
    // The rider: one Type 3 font per face, holding the glyphs the text used,
    // under the alias the text objects name. Illustrator skips the rider and
    // takes the font from the alias; PostScript interpreters draw with it.
    QString riderText() const {
        if (liveFonts.isEmpty()) return {};
        QString rider = QStringLiteral("%AI3_BeginRider\n");
        for (auto it = liveFonts.cbegin(); it != liveFonts.cend(); ++it) {
            QRawFont face = it->font; face.setPixelSize(1000);
            rider += QStringLiteral("%%BeginFont: %1\n/%2 12 dict dup begin\n/FontType 3 def /FontMatrix [0.001 0 0 0.001 0 0] def /FontBBox [-1000 -1000 3000 2000] def\n"
                                    "/Encoding 256 array 0 1 255 {1 index exch /.notdef put} for def\n/CharProcs %3 dict def\nCharProcs /.notdef {0 0 setcharwidth} put\n")
                         .arg(QString::fromLatin1(it->name), it.key()).arg(it->byCode.size() + 1);
            for (auto code = it->byCode.cbegin(); code != it->byCode.cend(); ++code) {
                const int c = code.key();
                const QList<quint32> indexes = face.glyphIndexesForString(QString(QChar(code.value())));
                const quint32 glyph = indexes.value(0);
                const qreal advance = face.advancesForGlyphIndexes(QList<quint32>{glyph}).value(0).x();
                QString proc = QStringLiteral("%1 0 setcharwidth").arg(num(advance, 1));
                const QPainterPath path = glyph ? face.pathForGlyph(glyph) : QPainterPath();
                for (int i = 0; i < path.elementCount(); ++i) {
                    const auto e = path.elementAt(i);
                    if (e.isMoveTo()) proc += QStringLiteral(" %1 %2 moveto").arg(num(e.x, 1), num(-e.y, 1));
                    else if (e.isLineTo()) proc += QStringLiteral(" %1 %2 lineto").arg(num(e.x, 1), num(-e.y, 1));
                    else if (e.isCurveTo() && i + 2 < path.elementCount()) {
                        const auto c2 = path.elementAt(i + 1), end = path.elementAt(i + 2); i += 2;
                        proc += QStringLiteral(" %1 %2 %3 %4 %5 %6 curveto").arg(num(e.x, 1), num(-e.y, 1), num(c2.x, 1), num(-c2.y, 1), num(end.x, 1), num(-end.y, 1));
                    }
                }
                if (path.elementCount()) proc += QStringLiteral(" closepath fill");
                rider += QStringLiteral("Encoding %1 /c%1 put CharProcs /c%1 {%2} put\n").arg(c).arg(proc);
            }
            rider += QStringLiteral("/BuildGlyph {exch begin CharProcs exch 2 copy known not {pop /.notdef} if get exec end} def\n"
                                    "/BuildChar {1 index /Encoding get exch get 1 index /BuildGlyph get exec} def\nend definefont pop\n%%EndFont\n");
        }
        return rider + QStringLiteral("%AI3_EndRider\n");
    }
    // The encodings the text objects' bytes beyond ASCII rely on, as TZ
    // re-encodings of the named fonts (Illustrator reads them back by name).
    QString encodingText() const {
        QString text;
        for (auto it = liveFonts.cbegin(); it != liveFonts.cend(); ++it) {
            if (it->names.isEmpty()) continue;
            QString pairs; int previous = -2;
            for (auto n = it->names.cbegin(); n != it->names.cend(); ++n) {
                if (n.key() != previous + 1) pairs += (pairs.isEmpty() ? QString() : QStringLiteral(" ")) + QString::number(n.key());
                pairs += QLatin1Char('/') + QString::fromLatin1(n.value());
                previous = n.key();
            }
            text += QStringLiteral("%AI3_BeginEncoding: %1 %2\n[%3\n/%1/%2 0 0 0 TZ\n%AI3_EndEncoding AdobeType\n").arg(it.key(), QString::fromLatin1(it->name), pairs);
        }
        return text;
    }

    void shape(const Node *n) {
        if (opt.nativeAi && opt.liveText && n->type == NodeType::Text) {
            out += nativeText.add(*n, doc, world, page, nativeRulerOrigin(),t_profileColors,t_profileSpace);
            ++paints;
            return;
        }
        const Style &st = n->style;
        QList<bool> closedContours;
        QStringList contourNames;
        const QPainterPath path = n->paintPath(&closedContours, &contourNames);
        if(nativeClippingPath)out+=path.fillRule()==Qt::OddEvenFill ? QStringLiteral("1 XR\n") : QStringLiteral("0 XR\n");
        if(nativeClippingPath && st.fill.kind==Paint::None && (st.stroke.paint.kind==Paint::None || st.stroke.width<=0)) {
            out+=pathOps(pageTransform().map(path),QStringLiteral("n\n"),true,3,closedContours,contourNames);++paints;return;
        }
        const QRectF bbox = path.boundingRect();
        QList<TextPiece> pieces;
        if (n->type == NodeType::Text && n->text.hasRuns()) pieces = n->textLayout().pieces;
        auto contoursWith = [&](const QList<Effect> &fx) {
            for (const auto &effect : fx) if (effect.enabled && Effects::isPath(effect.type)) return QList<bool>{};
            return closedContours;
        };
        auto namesWith = [&](const QList<Effect> &fx) {
            for (const auto &effect : fx) if (effect.enabled && Effects::isPath(effect.type)) return QStringList{};
            return contourNames;
        };
        auto fillWith = [&](const Paint &paint, const QList<Effect> &fx) {
            if (n->type == NodeType::Line || paint.kind == Paint::None) return;
            if (!pieces.isEmpty() && &paint == &st.fill) {
                for (const TextPiece &tp : pieces) fillPath(Effects::pathWithEffects(Effects::pathWithEffects(tp.path, st.effects), fx), TextLayout::runPaint(paint,tp.color,tp.pdfSource), bbox);
            } else fillPath(Effects::pathWithEffects(path, fx), paint, bbox, contoursWith(fx), namesWith(fx));
        };
        const bool brushed = paintsBrush(n, doc);
        auto strokeWith = [&](const StrokeStyle &ss, const QList<Effect> &fx) {
            if (brushed && &ss == &st.stroke) {
                for (const BrushPiece &piece : Brushes::pieces(n, doc))
                    if (piece.artwork) node(piece.artwork.get());
                    else fillPath(piece.path, piece.paint, piece.path.boundingRect());
            } else strokePath(Effects::pathWithEffects(path, fx), ss, bbox, contoursWith(fx), namesWith(fx));
        };
        const QList<QTransform> copies = Effects::copyTransforms(st.effects, bbox);
        const bool area = areaTextObject(n), live = !area && textObject(n), runs = !area && !live && textRuns(n), onPath = !area && !live && !runs && pathTextFragments(n);
        if (trace && n->type == NodeType::Text) traceLine(QStringLiteral("eps text: %1 kind %2 runs %3 -> %4").arg(n->id).arg(int(n->text.kind)).arg(n->text.hasRuns()).arg(area ? QStringLiteral("area") : live ? QStringLiteral("live") : runs ? QStringLiteral("runs") : onPath ? QStringLiteral("onPath") : QStringLiteral("outlined")));
        for (const QTransform &t : copies) {
            const QString before = out; out.clear();
            const QTransform inner = world;
            world = t * world;
            const int first = paints;
            // Separate paint alpha composites twice where fill and stroke
            // overlap. A single Illustrator object alpha cannot represent it.
            const bool oneObject = (!opt.nativeAi || (std::abs(uniformAlpha(st.fill)-1)<1e-6 && std::abs(uniformAlpha(st.stroke.paint)-1)<1e-6)) && !area && !live && !runs && !onPath && pieces.isEmpty() && !brushed && n->type != NodeType::Line && !st.strokeBelow && !path.isEmpty()
                && (st.fill.kind == Paint::Color || nativeGradient(st.fill,bbox,world)) && st.stroke.paint.kind != Paint::None && st.stroke.width > 0
                && st.fillEffects.isEmpty() && st.strokeEffects.isEmpty() && nativeStroke(st.stroke,bbox);
            if (area) writeAreaText(n);
            else if (live) writeTextObject(n);
            else if (runs) writeTextRuns(n);
            else if (onPath) writePathTextFragments(n);
            else if (oneObject) fillAndStroke(path, st.fill, st.stroke, bbox, closedContours, contourNames);
            else if (st.strokeBelow) { strokeWith(st.stroke, st.strokeEffects); fillWith(st.fill, st.fillEffects); }
            else { fillWith(st.fill, st.fillEffects); strokeWith(st.stroke, st.strokeEffects); }
            for (const AppearanceItem &it : st.extras) {
                if (!it.enabled) continue;
                if (it.kind == AppearanceItem::Fill) fillWith(it.paint, it.effects); else strokeWith(it.stroke, it.effects);
            }
            world = inner;
            const QString piece = out; out = before;
            // Several paints of one object stay together as a group.
            if (paints - first > 1) out += QStringLiteral("u\n") + piece + QStringLiteral("U\n");
            else out += piece;
        }
    }

    // ── layers ──
    // One Illustrator layer per layer of the document, hidden and locked ones
    // included (a hidden layer is written as a hidden layer, not left out).
    // Legacy EPS uses groups for sublayers. Native AI keeps nested layers.
    int layerCount = 0;
    void beginLayer(const QString &name, bool visible, bool locked, bool printing = true) {
        const auto &color = kLayerColors[layerCount % int(sizeof(kLayerColors) / sizeof(kLayerColors[0]))];
        // visible preview enabled printing dimmed hasMultiLayerMasks 1 colorIndex red green blue 0 50 (as Illustrator writes it)
        out += QStringLiteral("%AI5_BeginLayer\n%1 1 %2 %8 0 0 1 %3 %4 %5 %6 0 50 Lb\n(%7) Ln\n")
                   .arg(visible ? 1 : 0).arg(locked ? 0 : 1).arg(layerCount % 27).arg(color[0]).arg(color[1]).arg(color[2])
                   .arg(psString(name.isEmpty() ? QStringLiteral("Layer %1").arg(layerCount + 1) : name)).arg(printing ? 1 : 0);
        ++layerCount;
    }
    void endLayer() { out += QStringLiteral("LB\n%AI5_EndLayer--\n"); }
    void layer(const Node *n) {
        beginLayer(n->name, n->visible, n->locked,n->extraAttrs.value("omavector:nonprinting")!=QLatin1String("true"));
        // The layer's own clip, effects or flattening need the full node
        // treatment, which leaves its artwork in one group; a plain layer's
        // children are the layer's objects.
        const bool plain = n->clipRef.isEmpty() && !paintedClip(n) && !needsFlatten(n, doc, baseDir, world)
            && ((n->style.opacity >= 1 && n->style.blend.isEmpty()) || nativeTransparency(n,doc))
            && Effects::copyTransforms(n->style.effects, SceneRenderer::visualLocalBounds(n)).size() == 1;
        if (plain) {
            const QTransform saved = world;
            world = QTransform(n->transform) * world;
            siblings(n->children);
            world = saved;
            if (opt.nativeAi && (n->style.opacity<1 || !n->style.blend.isEmpty()))
                out += QStringLiteral("%1 %2 0 2 0 Xy\n0 0 Xd\n7 () XW\n0 1 0 0 0 Xy\n")
                    .arg(std::max(0,nativeBlend(n->style.blend))).arg(num(n->style.opacity,6));
        } else node(n, true);
        endLayer();
    }

    // Whether the artwork's solid paints came from CMYK inks (a PDF-based
    // Illustrator file or a press PDF), which makes a CMYK document.
    bool artworkIsCmyk() const {
        for(const Node *n=doc.root();n;n=n->childCount()==1 ? n->child(0) : nullptr) {
            if(n->extraAttrs.value("omavector:pdf-page")!=QLatin1String("1"))continue;
            const auto encoded=n->extraAttrs.value("omavector:pdf-group");if(encoded.size()>4096)continue;
            const auto group=QJsonDocument::fromJson(QByteArray::fromBase64(encoded.toLatin1())).object();const auto space=group.value("space").toString();
            if(colors.hasSpace(space))return colors.channels(space)==4;
        }
        int inks = 0, other = 0;
        std::function<void(const Node *)> walk = [&](const Node *n) {
            auto count = [&](const Paint &p) {
                if (p.kind != Paint::Color && !p.isGradient()) return;
                if (!p.pdfSource.isEmpty()) {
                    const QJsonObject source = QJsonDocument::fromJson(QByteArray::fromBase64(p.pdfSource.toLatin1())).object();
                    const QJsonArray samples = source.value(QStringLiteral("samples")).toArray();
                    const QString space = source.value(QStringLiteral("space")).toString();
                    if (colors.hasSpace(space) && colors.channels(space) == 4 && !samples.isEmpty() && samples.first().toArray().size() >= 5) { ++inks; return; }
                }
                ++other;
            };
            if (!n->isContainer() || n->isCompound()) {
                if(n->type==NodeType::Image) {
                    const auto image=colors.processImage(n);
                    if(image.valid() && image.channels==4)++inks;else ++other;
                } else {count(n->style.fill); if (n->style.stroke.width > 0) count(n->style.stroke.paint);}
            }
            for (const auto &c : n->children) walk(c.get());
        };
        walk(doc.root());
        return inks > 0 && inks >= other;
    }
    struct ColorModeScope {
        bool previous, previousNative;
        const PdfBlend::Colors *previousColors;QString previousSpace;
        ColorModeScope(bool cmyk, bool native, const PdfBlend::Colors *colors=nullptr, const QString &space={})
            : previous(t_cmykDocument), previousNative(t_nativeAi), previousColors(t_profileColors), previousSpace(t_profileSpace) {
            t_cmykDocument=cmyk;t_nativeAi=native;t_profileColors=colors;t_profileSpace=space;
        }
        ~ColorModeScope() { t_cmykDocument=previous;t_nativeAi=previousNative;t_profileColors=previousColors;t_profileSpace=previousSpace; }
    };
    QPointF nativeRulerOrigin() const { return Exporter::aiNativeCanvasOrigin(doc,page); }
    QString nativeDocumentData() const {
        const QPointF origin=nativeRulerOrigin();
        // Artboards and text/symbol instances share one native coordinate
        // system. Keep that system independent of the public PDF page boxes.
        QString data=QStringLiteral("%AI9_BeginDocumentData\n%_/Document :\n%_/Dictionary :\n%_16383 /Int (AIDocumentCanvasSize) ,\n%_/Array :\n");
        for(const auto &board:nativeBoards) {
            if(!std::isfinite(board.rulerPAR) || board.rulerPAR<.1 || board.rulerPAR>10 || board.displayMark>2147483647U)
                throw std::runtime_error("Invalid Illustrator artboard display settings.");
            const QPointF p1(board.rect.left()-page.left(),page.bottom()-board.rect.top());
            const QPointF p2(board.rect.right()-page.left(),page.bottom()-board.rect.bottom());
            data+=QStringLiteral(
                "%_/Dictionary :\n%_0 /Bool (IsArtboardDefaultName) ,\n%_0 /Bool (IsArtboardSelected) ,\n%_0 /Bool (IsArtboardLocked) ,\n"
                "%_/FillStyle : 0 1 0 0 0 Xy\n%_0 J 0 j 1 w 10 M []0 d\n%_0 XR\n%_0 0 Xd\n%_/Def ;\n%_ (EachArtboardColor) ,\n"
                "%_%1 %2 /RealPointRelToROrigin\n%_ (PositionPoint1) ,\n%_%3 %4 /RealPointRelToROrigin\n%_ (PositionPoint2) ,\n"
                "%_%9 /Real (PAR) ,\n%_(%5) /UnicodeString (Name) ,\n%_%10 /Int (DisplayMark) ,\n"
                "%_%6 %7 /RealPoint\n%_ (RulerOrigin) ,\n%_(%8) /String (ArtboardUUID) ,\n%_; ,\n")
                .arg(num(p1.x(),12),num(p1.y(),12),num(p2.x(),12),num(p2.y(),12),psString(board.name),
                     num(origin.x()+p1.x()+board.rulerOrigin.x(),12),num(origin.y()-p1.y()+board.rulerOrigin.y(),12),QUuid::createUuid().toString(QUuid::WithoutBraces))
                .arg(QString::number(board.rulerPAR,'g',17),QString::number(board.displayMark));
        }
        data+=QStringLiteral("%_; (ArtboardArray) ,\n%_%1 /Int (CropAreaActive) ,\n%_; /Recorded ,\n%_/Dictionary :\n%_; /NotRecorded ,\n%_;\n%AI9_EndDocumentData\n").arg(nativeActive);
        if (!opt.documentProfile.isEmpty()) {
            QByteArray encoded,row;
            auto append=[&](char c){row+=c;if(row.size()==100){encoded+='%'+row+'\n';row.clear();}};
            for(qsizetype at=0;at<opt.documentProfile.size();at+=4){
                const int n=int(std::min<qsizetype>(4,opt.documentProfile.size()-at));quint32 word=0;
                for(int i=0;i<4;++i)word=(word<<8)|(i<n ? uchar(opt.documentProfile[at+i]) : 0);
                if(!word && n==4)append('z');else{char digits[5];for(int i=4;i>=0;--i){digits[i]=char('!'+word%85);word/=85;}for(int i=0;i<n+1;++i)append(digits[i]);}
            }
            if(!row.isEmpty())encoded+='%'+row+'\n';
            const QString profile=QStringLiteral("%_/Binary : /ASCII85Decode ,\n")+QString::fromLatin1(encoded)+
                QStringLiteral("%~>\n%_; (AI12 Document Profile Data) ,\n%_%1 /Int (AI12 Document Profile Size) ,\n").arg(opt.documentProfile.size());
            // The document profile belongs outside undo-recorded data: in
            // Recorded it would be ambiguous beside a NotRecorded profile.
            data.insert(data.indexOf("%_; /NotRecorded"),profile);
        }
        return data;
    }
    QString run() {
        const bool cmyk=opt.colorMode==1 || (opt.colorMode==0 && artworkIsCmyk());
        if (!opt.documentProfile.isEmpty() && (opt.documentProfile.size()<128 || opt.documentProfile.size()>16*1024*1024 ||
            qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(opt.documentProfile.constData()))!=quint32(opt.documentProfile.size()) ||
            opt.documentProfile.mid(36,4)!="acsp" || opt.documentProfile.mid(16,4)!=(cmyk ? "CMYK" : "RGB ") ||
            !colors.hasSpace(PdfBlend::profileId(opt.documentProfile)) || colors.channels(PdfBlend::profileId(opt.documentProfile))!=(cmyk ? 4 : 3)))
            throw std::runtime_error("Invalid EPS document profile.");
        ColorModeScope mode(cmyk,opt.nativeAi,!opt.documentProfile.isEmpty() ? &colors : nullptr,
                            opt.documentProfile.isEmpty() ? QString() : PdfBlend::profileId(opt.documentProfile));
        const qreal W = page.width(), H = page.height();
        const qreal boxW = std::ceil(W - 1e-6), boxH = std::ceil(H - 1e-6);
        QString ascii = psString(opt.title);
        world = QTransform();
        // Artboard colours and an export background are objects of their own
        // layer, as a white page needs nothing drawn.
        QString backgrounds;
        {
            const QString savedOut = out; out.clear();
            if(opt.nativeAi) {
                for(int i=0;i<nativeBoards.size();++i) {
                    const QColor background=opt.nativeBackgrounds.value(i,bg);
                    if(background.alpha()>0 && background!=QColor(Qt::white)) {QPainterPath path;path.addRect(nativeBoards[i].rect);fillPath(path,Paint::solid(background),nativeBoards[i].rect);}
                }
            } else {
                const QPainterPath pageRect = [&] { QPainterPath p; p.addRect(page); return p; }();
                if (bg.alpha() > 0 && bg != QColor(Qt::white)) fillPath(pageRect, Paint::solid(bg), page);
            }
            if (opt.artboardBackgrounds) for (const Artboard &ab : doc.artboards) {
                if (ab.transparent || !ab.rect.intersects(exportArea) || ab.background == QColor(Qt::white)) continue;
                QPainterPath r; r.addRect(ab.rect);
                fillPath(r, Paint::solid(ab.background), ab.rect);
            }
            backgrounds = out; out = savedOut;
        }
        if (!backgrounds.isEmpty()) { beginLayer(QStringLiteral("Artboards"), true, true); out += backgrounds; endLayer(); }
        // Objects outside any layer share a layer of their own.
        std::vector<const Node *> loose;
        auto flushLoose = [&] { if (loose.empty()) return; beginLayer(QStringLiteral("Artwork"), true, false); siblings(loose); endLayer(); loose.clear(); };
        // A lone root layer holding nothing but layers (an imported page,
        // possibly through its page group) is a wrapper: its layers are the
        // file's layers, Illustrator 8 having no sublayers.
        auto plain = [](const Node *n) {
            return (n->type == NodeType::Layer || n->type == NodeType::Group) && n->childCount() > 0 && n->visible && !n->locked && n->clipRef.isEmpty() && n->maskRef.isEmpty()
                && n->style.opacity >= 1 && n->style.blend.isEmpty() && n->style.effects.isEmpty();
        };
        auto layersOf = [&](const Node *n, QTransform *wrappers) -> const Node * {
            if (doc.root()->childCount() != 1) return nullptr;
            bool pageWrapper=false;
            for (; n && plain(n); n = n->child(0)) {
                *wrappers = QTransform(n->transform) * *wrappers;
                pageWrapper |= n->extraAttrs.value("omavector:pdf-page")==QLatin1String("1");
                if (std::all_of(n->children.cbegin(), n->children.cend(), [](const auto &c) { return c->type == NodeType::Layer; }))
                    return !opt.nativeAi || pageWrapper ? n : nullptr;
                if (n->childCount() != 1) return nullptr;
            }
            return nullptr;
        };
        for (const auto &c : doc.root()->children) {
            if (c->type == NodeType::Layer) {
                flushLoose();
                QTransform wrappers = world;
                if (const Node *holder = layersOf(c.get(), &wrappers)) {
                    const QTransform saved = world;
                    world = wrappers;
                    for (const auto &sub : holder->children) layer(sub.get());
                    world = saved;
                } else layer(c.get());
            } else loose.push_back(c.get());
        }
        flushLoose();
        if (layerCount == 0) { beginLayer(QStringLiteral("Artwork"), true, false); endLayer(); }

        QString header;
        header += QStringLiteral("%!PS-Adobe-3.0 EPSF-3.0\n");
        header += QStringLiteral("%%BoundingBox: 0 0 %1 %2\n").arg(int(boxW)).arg(int(boxH));
        header += QStringLiteral("%%HiResBoundingBox: 0 0 %1 %2\n").arg(num(W), num(H));
        header += QStringLiteral("%%Creator: OmaVector (Adobe Illustrator(R) 8.0 compatible)\n");
        // Adobe anchors the template against the integer EPS bounding box;
        // compensate for its rounding while retaining fractional artboard sizes.
        header += QStringLiteral("%AI5_FileFormat 4.0\n%AI3_ColorUsage: Color\n%AI7_ImageSettings: 0\n%AI3_TemplateBox: %1 %2 %1 %2\n%AI3_DocumentPreview: None\n%AI5_ArtSize: %3 %4\n%AI5_RulerUnits: 2\n%AI5_ArtFlags: 0 0 0 1 0 0 1 0 0\n").arg(num(boxW/2+.5), num(H-boxH/2-.5), num(W), num(H));
        header += t_cmykDocument ? QStringLiteral("%%CMYKProcessColor: 1 1 1 1 ([Registration])\n") : QStringLiteral("%%RGBProcessColor: 0 0 0 ([Registration])\n");
        header += QStringLiteral("%AI5_NumLayers: %1\n").arg(layerCount);
        if (!ascii.isEmpty()) header += QStringLiteral("%%Title: %1\n").arg(ascii);
        if (!liveFonts.isEmpty() || !nativeText.fonts().isEmpty()) {
            QStringList names = nativeText.fonts(); for (const LiveFont &f : liveFonts) names << QString::fromLatin1(f.name);
            names.removeDuplicates();
            header += QStringLiteral("%%DocumentFonts: %1\n%%DocumentNeededFonts: %1\n").arg(names.join(QLatin1Char(' ')));
        }
        header += QStringLiteral("%%CreationDate: %1\n").arg(QDateTime::currentDateTime().toString(Qt::ISODate));
        header += QStringLiteral("%%LanguageLevel: 3\n%%DocumentData: Clean7Bit\n%%Pages: 1\n");
        // The plates a separating RIP makes: every process ink (a composite
        // RGB page converts to all four) and each named ink painted above.
        header += QStringLiteral("%%DocumentProcessColors: Cyan Magenta Yellow Black\n");
        for (auto it = customColors.cbegin(); it != customColors.cend(); ++it)
            header += QStringLiteral("%1 (%2)\n").arg(it == customColors.cbegin() ? QStringLiteral("%%DocumentCustomColors:") : QStringLiteral("%%+"), it.key());
        for (auto it = customColors.cbegin(); it != customColors.cend(); ++it)
            header += QStringLiteral("%1 %2 (%3)\n").arg(it == customColors.cbegin() ? QStringLiteral("%%CMYKCustomColor:") : QStringLiteral("%%+"), it.value(), it.key());
        header += QStringLiteral("%%EndComments\n");
        // Independently implemented subset of the published Illustrator EPS
        // operators. No << >> dictionary syntax anywhere: Illustrator's own
        // reader of this dialect takes '<' as a hex string and drops the file.
        // Coordinates are baked so both native import and PostScript
        // execution see identical geometry (Illustrator does not execute cm).
        // Gradient definitions are read back from the setup section and
        // painted as Level 3 shadings.
        header += QString::fromLatin1(R"PS(%%BeginProlog
/m {moveto} bind def /L {lineto} bind def /c {curveto} bind def /h {closepath} bind def
/ovrule 0 def /ovcompound false def /ovstroke false def /ovboth false def /ovclip false def /ovingrad false def /ovhidden false def
/XR {/ovrule exch def} bind def
/ovfill {ovhidden {newpath} {ovsetfill ovrule 0 eq {fill} {eofill} ifelse} ifelse} bind def
/ovpaint {ovingrad {ovgradfill /ovingrad false def} {ovfill} ifelse} bind def
/f {closepath ovcompound not {ovpaint} if} bind def
/F {ovcompound not {ovpaint} if} bind def
/S {ovcompound {/ovstroke true def} {ovhidden {newpath} {ovsetstroke stroke} ifelse} ifelse} bind def
/s {closepath S} bind def
/B {ovcompound {/ovstroke true def /ovboth true def} {ovhidden {newpath} {gsave ovpaint grestore ovsetstroke stroke} ifelse} ifelse} bind def
/b {closepath B} bind def
/*u {/ovcompound true def /ovstroke false def /ovboth false def /ovclip false def newpath} bind def
/*U {/ovcompound false def ovclip {clip newpath} {ovboth {ovhidden {newpath} {gsave ovpaint grestore ovsetstroke stroke} ifelse} {ovstroke {ovhidden {newpath} {ovsetstroke stroke} ifelse} {ovpaint} ifelse} ifelse} ifelse} bind def
/n {ovcompound ovtmode 0 ne or not {newpath} if} bind def /W {ovcompound {/ovclip true def} {clip} ifelse} bind def
/q {gsave} bind def /Q {grestore} bind def /u {gsave} bind def /U {grestore} bind def
/w {setlinewidth} bind def /J {setlinecap} bind def /j {setlinejoin} bind def
/M {setmiterlimit} bind def /d {setdash} bind def
/ovfr 0 def /ovfg 0 def /ovfb 0 def /ovsr 0 def /ovsg 0 def /ovsb 0 def
/ovfillpat null def /ovfspot null def /ovsspot null def /ovfo false def /ovso false def
/Xa {/ovfb exch def /ovfg exch def /ovfr exch def 4 {pop} repeat /ovfillpat null def /ovfspot null def} bind def
/XA {/ovsb exch def /ovsg exch def /ovsr exch def 4 {pop} repeat /ovsspot null def} bind def
/ovcmyk {/ovkk exch def 1 exch sub 1 ovkk sub mul 3 1 roll 1 exch sub 1 ovkk sub mul 3 1 roll 1 exch sub 1 ovkk sub mul 3 1 roll} bind def
/k {ovcmyk /ovfb exch def /ovfg exch def /ovfr exch def /ovfillpat null def /ovfspot null def} bind def
/K {ovcmyk /ovsb exch def /ovsg exch def /ovsr exch def /ovsspot null def} bind def
/ovcustom {/ovtype exch def 1 exch sub /ovtint exch def /ovname exch cvn def
  ovtype 1 eq {
    /ovb exch def /ovg exch def /ovr exch def 4 {pop} repeat
    [/Separation ovname /DeviceRGB [ /dup load 1 ovr sub /mul load /neg load 1 /add load /exch load /dup load 1 ovg sub /mul load /neg load 1 /add load /exch load 1 ovb sub /mul load /neg load 1 /add load ] cvx]
  } {
    /ovk exch def /ovy exch def /ovm exch def /ovc exch def
    [/Separation ovname /DeviceCMYK [ /dup load ovc /mul load /exch load /dup load ovm /mul load /exch load /dup load ovy /mul load /exch load ovk /mul load ] cvx]
  } ifelse} bind def
/Xx {ovcustom /ovfspot exch def /ovftint ovtint def /ovfillpat null def} bind def
/XX {ovcustom /ovsspot exch def /ovstint ovtint def} bind def
/x {0 Xx} bind def /X {0 XX} bind def
/ovsetfill {ovfo setoverprint ovfillpat null ne {ovfillpat setpattern} {ovfspot null ne {ovfspot setcolorspace ovftint setcolor} {ovfr ovfg ovfb setrgbcolor} ifelse} ifelse} bind def
/ovsetstroke {ovso setoverprint ovsspot null ne {ovsspot setcolorspace ovstint setcolor} {ovsr ovsg ovsb setrgbcolor} ifelse} bind def
/ovpats 32 dict def
/O {0 ne /ovfo exch def} bind def /R {0 ne /ovso exch def} bind def
/@ {} def /& {} def /Np {} def
/E {/ovlayers exch def /ovury exch def /ovurx exch def /ovlly exch def /ovllx exch def /ovpname exch def
  ovpats ovpname 10 dict dup begin
    /PatternType 1 def /PaintType 1 def /TilingType 1 def
    /BBox [ovllx ovlly ovurx ovury] def /XStep ovurx ovllx sub def /YStep ovury ovlly sub def
    /ovlayers ovlayers def /ovbox [ovllx ovlly ovurx ovury] def
    /PaintProc {dup /ovbox get /ovbox exch def /ovlayers get /ovlayers exch def /ovcompound false def /ovhidden false def
      0 2 ovlayers length 1 sub {/ovi exch def ovlayers ovi get cvx exec ovlayers ovi 1 add get cvx exec} for} def
  end put} bind def
/_ {ovbox aload pop /ovy2 exch def /ovx2 exch def /ovy1 exch def /ovx1 exch def newpath ovx1 ovy1 moveto ovx2 ovy1 lineto ovx2 ovy2 lineto ovx1 ovy2 lineto closepath ovsetfill fill} bind def
/p {/ovpm exch def 9 {pop} repeat /ovpn exch def ovpats ovpn known {ovpats ovpn get ovpm makepattern /ovfillpat exch def} {/ovfillpat null def} ifelse} bind def
/P {11 {pop} repeat} bind def
/ovtm [1 0 0 1 0 0] def /ovts 12 def /ovtt 0 def /ovtl 14 def /ovtpl 0 def /ovta 0 def /ovtsx 1 def /ovtsy 1 def /ovtr 0 def /ovtasc 10 def
/ovtmode 0 def /ovbox [0 0 0 0] def /ovbuf 4096 string def /ovlen 0 def
/To {/ovtmode exch def} bind def /TO {/ovtmode 0 def} bind def /Tr {pop} bind def /Ts {/ovtr exch def} bind def
/TP {ovtmode 0 ne {pathbbox 4 array astore /ovbox exch def} if newpath} bind def
/TZ {cleartomark} bind def /TE {cleartomark} bind def
/Tp {pop 6 array astore /ovtm exch def} bind def
/Tf {pop /ovtasc exch def /ovts exch def findfont ovts scalefont setfont} bind def
/Tz {100 div /ovtsy exch def 100 div /ovtsx exch def} bind def
/Tt {/ovtt exch def} bind def /Tl {/ovtpl exch def /ovtl exch def} bind def /Ta {/ovta exch def} bind def
/ovshow {dup stringwidth pop 1 index length ovtt 1000 div ovts mul mul add
  ovta 1 eq {-2 div} {ovta 2 eq {neg} {pop 0} ifelse} ifelse 0 moveto ovtt 1000 div ovts mul 0 3 -1 roll ashow} bind def
/ovshowline {/ovlast exch def /ovbl ovbox 0 get def /ovbr ovbox 2 get def /ovw ovbr ovbl sub def
  ovbuf 0 ovlen getinterval /ovl exch def
  ovta 3 ge ovlast not ovta 4 eq or and ovl length 0 gt and
    {0 ovl {32 eq {1 add} if} forall /ovsp exch def ovbl ovy moveto
     ovsp 0 gt {ovw ovl stringwidth pop sub ovsp div 0 32 ovl widthshow} {ovl show} ifelse}
    {ovl stringwidth pop /ovlw exch def
     ovta 1 eq {ovbl ovw ovlw sub 2 div add} {ovta 2 eq {ovbr ovlw sub} {ovbl} ifelse} ifelse ovy moveto ovl show} ifelse
  /ovy ovy ovtl sub def /ovlen 0 def} bind def
/ovaddword {/ovwd exch def
  ovlen 0 gt {ovbuf 0 ovlen getinterval stringwidth pop ( ) stringwidth pop add ovwd stringwidth pop add ovbox 2 get ovbox 0 get sub gt {false ovshowline} if} if
  ovlen 0 gt {ovbuf ovlen ( ) putinterval /ovlen ovlen 1 add def} if
  ovlen ovwd length add 4096 le {ovbuf ovlen ovwd putinterval /ovlen ovlen ovwd length add def} if} bind def
/ovpara {/ovlen 0 def {dup ( ) search {ovaddword pop exch pop} {pop ovaddword exit} ifelse} loop true ovshowline /ovy ovy ovtpl sub def} bind def
/ovareashow {/ovy ovbox 3 get ovtasc sub def {dup (\r) search {ovpara pop exch pop} {pop ovpara exit} ifelse} loop} bind def
/Tx {gsave ovtm concat ovtsx ovtsy scale 0 ovtr translate ovsetfill
  ovtmode 1 eq {ovareashow} {{dup (\r) search {ovshow pop exch pop 0 ovtl neg translate} {pop ovshow exit} ifelse} loop} ifelse grestore} bind def
/Lb {12 {pop} repeat 0 eq /ovhidden exch def} bind def /Ln {pop} bind def /LB {/ovhidden false def} bind def
/A {pop} bind def /Xh {4 {pop} repeat} bind def /XH {} bind def /XG {pop pop} bind def
/XI {pop pop pop pop /ic exch def /ib exch def /ih exch def /iw exch def
  4 {pop} repeat /im exch def /remaining iw ih mul ic mul def
  gsave ovhidden {nulldevice} if im concat iw ih ib [1 0 0 -1 0 0]
  {/count remaining 60000 min def /remaining remaining count sub def
   currentfile count string readhexstring pop} false ic colorimage grestore} bind def
/ovgrads 64 dict def
/Bn {pop} bind def
/Bd {/ovgn exch def /ovgt exch def /ovgname exch def
  mark {currentfile token not {exit} if
    dup type /nametype eq {dup /BD eq {pop exit} if pop}
    {dup type /integertype eq 1 index type /realtype eq or not {pop} if} ifelse} loop
  ] /ovnums exch def
  /ovst ovgn array def
  /ovstride ovnums length ovgn idiv def
  0 1 ovgn 1 sub {/ovk exch def /ovbase ovk ovstride mul def
    ovst ovk ovstride 7 eq {
      /ovkk 1 ovnums ovbase 3 add get sub def
      [1 ovnums ovbase get sub ovkk mul 1 ovnums ovbase 1 add get sub ovkk mul 1 ovnums ovbase 2 add get sub ovkk mul ovnums ovbase 6 add get 100 div]
    } {[ovnums ovbase 4 add get ovnums ovbase 5 add get ovnums ovbase 6 add get ovnums ovbase 9 add get 100 div]} ifelse put} for
  ovgn 1 gt {ovst 0 get 3 get ovst ovgn 1 sub get 3 get gt {/ovst [ovgn 1 sub -1 0 {ovst exch get} for] def} if} if
  ovgrads ovgname [ovgt ovst] put} bind def
/BD {} def
/Bb {/ovingrad true def /ovhset false def} bind def
/BB {pop} bind def
/Bh {/ovhlen exch def /ovhang exch def pop pop /ovhset true def} bind def
/Bg {/ovty exch def /ovtx exch def /ovd exch def /ovc exch def /ovb exch def /ova exch def
  /ovlen exch def /ovang exch def /ovy exch def /ovx exch def /ovgname exch def pop} bind def
/Bm {6 {pop} repeat} bind def /Bc {6 {pop} repeat} bind def /Xm {6 {pop} repeat} bind def
/ovgradfill {gsave ovrule 0 eq {clip} {eoclip} ifelse newpath
  [ova ovb ovc ovd ovtx ovty] concat
  ovgrads ovgname known ovhidden not and {
    ovgrads ovgname get /ovg exch def /ovs ovg 1 get def /ovn ovs length def
    /ovfn [0 1 ovn 2 sub {/ovi exch def
      5 dict dup begin /FunctionType 2 def /Domain [0 1] def /C0 [ovs ovi get 0 3 getinterval aload pop] def /C1 [ovs ovi 1 add get 0 3 getinterval aload pop] def /N 1 def end} for] def
    /ovbd [1 1 ovn 2 sub {ovs exch get 3 get} for] def
    /oven [ovn 1 sub {0 1} repeat] def
    /ovfun ovn 2 eq {ovfn 0 get} {5 dict dup begin /FunctionType 3 def /Domain [0 1] def /Functions ovfn def /Bounds ovbd def /Encode oven def end} ifelse def
    ovg 0 get 0 eq {
      5 dict dup begin /ShadingType 2 def /ColorSpace /DeviceRGB def /Coords [ovx ovy ovx ovang cos ovlen mul add ovy ovang sin ovlen mul add] def /Extend [true true] def /Function ovfun def end shfill
    } {
      /ovhx ovhset {ovhang cos ovhlen mul ovlen mul} {0} ifelse def /ovhy ovhset {ovhang sin ovhlen mul ovlen mul} {0} ifelse def
      5 dict dup begin /ShadingType 3 def /ColorSpace /DeviceRGB def /Coords [ovx ovhx add ovy ovhy add 0 ovx ovy ovlen] def /Extend [true true] def /Function ovfun def end shfill
    } ifelse
  } if
  grestore newpath} bind def
%%EndProlog
%%BeginSetup
)PS");
        if (t_cmykDocument && !opt.documentProfile.isEmpty()) {
            // The printable copy must send the same four inks as the editing
            // stream. Converting k/K and gradient samples to RGB before
            // painting would lose the original separations.
            header.insert(header.indexOf("%%EndProlog"),QStringLiteral(R"PS(
/ovfc 0 def /ovfm 0 def /ovfy 0 def /ovfk 1 def
/setoverprintmode where {pop true setoverprintmode} if
/ovsc 0 def /ovsm 0 def /ovsy 0 def /ovsk 1 def
/k {/ovfk exch def /ovfy exch def /ovfm exch def /ovfc exch def /ovfillpat null def /ovfspot null def} bind def
/K {/ovsk exch def /ovsy exch def /ovsm exch def /ovsc exch def /ovsspot null def} bind def
/O {0 ne /ovfo exch def} bind def /R {0 ne /ovso exch def} bind def
/ovsetfill {ovfo setoverprint ovfillpat null ne {ovfillpat setpattern} {ovfspot null ne {ovfspot setcolorspace ovftint setcolor} {ovfc ovfm ovfy ovfk setcmykcolor} ifelse} ifelse} bind def
/ovsetstroke {ovso setoverprint ovsspot null ne {ovsspot setcolorspace ovstint setcolor} {ovsc ovsm ovsy ovsk setcmykcolor} ifelse} bind def
)PS"));
            const QString begin="    ovst ovk ovstride 7 eq {", end="} ifelse put} for";
            const qsizetype at=header.indexOf(begin), stop=header.indexOf(end,at);
            if(at<0 || stop<0) throw std::runtime_error("Missing EPS gradient print procedure.");
            header.replace(at,stop+end.size()-at,
                "    ovst ovk [ovnums ovbase 4 getinterval aload pop ovnums ovbase 6 add get 100 div] put} for");
            header.replace("ovst 0 get 3 get ovst ovgn 1 sub get 3 get","ovst 0 get 4 get ovst ovgn 1 sub get 4 get");
            header.replace("0 3 getinterval aload pop","0 4 getinterval aload pop");
            header.replace("ovs exch get 3 get","ovs exch get 4 get");
            header.replace("/ColorSpace /DeviceRGB def","/ColorSpace /DeviceCMYK def");
            header.replace("/ovgradfill {gsave ovrule","/ovgradfill {gsave ovfo setoverprint ovrule");
        }
        header += riderText();
        header += encodingText();
        if (gradients > 0) header += QStringLiteral("%1 Bn\n").arg(gradients) + setup;
        header += patternSetup;
        header += symbolSetup;
        if (opt.nativeAi) {
            header+=nativeDocumentData();
            header+=nativeText.setup(nativeRulerOrigin());
        }
        header += QStringLiteral("%%EndSetup\n");
        if (opt.nativeAi) {
            if(opt.nativeCanvasScale!=1 && opt.nativeCanvasScale!=10)throw std::runtime_error("Unsupported Illustrator large canvas scale.");
            header.replace("Adobe Illustrator(R) 8.0 compatible", "Adobe Illustrator(R) 24.0 compatible");
            header.replace("%AI5_FileFormat 4.0", "%AI5_FileFormat 14.0");
            header.replace(QStringLiteral("%AI5_ArtSize: %1 %2").arg(num(W),num(H)),"%%Canvassize: 16383\n%AI5_ArtSize: 14400 14400");
            const QPointF origin=nativeRulerOrigin();
            const QRectF active=nativeBoards[nativeActive].rect;
            const QString oldTemplate=QStringLiteral("%AI3_TemplateBox: %1 %2 %1 %2").arg(num(boxW/2+.5),num(H-boxH/2-.5));
            const QString nativeTemplate=QStringLiteral("%AI3_TemplateBox: %1 %2 %1 %2").arg(num(8191.5-origin.x(),12),num(origin.y()-8191.5,12));
            const QString crop=QStringLiteral("%AI3_Cropmarks: %1 %2 %3 %4\n").arg(num(active.left()-page.left(),12),num(page.bottom()-active.bottom(),12),num(active.right()-page.left(),12),num(page.bottom()-active.top(),12));
            header.replace(oldTemplate,crop+nativeTemplate);
            QPointF pageOrigin;
            if(Exporter::aiNativePageOrigin(doc,&pageOrigin))
                header.replace("%%EndComments",QStringLiteral("%%PageOrigin:%1 %2\n%%EndComments").arg(QString::number(pageOrigin.x(),'g',17),QString::number(pageOrigin.y(),'g',17)));
            header.replace("%%EndComments", QStringLiteral("%AI9_ColorModel: %1\n%%EndComments").arg(t_cmykDocument ? 2 : 1));
            if(opt.nativeCanvasScale!=1)
                header.replace("%%EndComments",QStringLiteral("%AI24_LargeCanvasScale: %1\n%%EndComments").arg(QString::number(opt.nativeCanvasScale,'g',17)));
        }
        return header + out + QStringLiteral("%%PageTrailer\nshowpage\n%%Trailer\n%%EOF\n");
    }
};

QByteArray documentProfile(const Document &doc,int channels) {
    const auto definitions=PdfBlend::profileDefinitions(doc.defsXml);
    const PdfBlend::Colors colors(doc.defsXml);
    QMap<QString,QByteArray> profiles;
    for(auto it=definitions.cbegin();it!=definitions.cend();++it) {
        if(!colors.hasSpace(it.key()) || colors.channels(it.key())!=channels)continue;
        QXmlStreamReader reader("<defs xmlns:omavector=\"https://omavector.app/ns\">"+it.value()+"</defs>");
        while(!reader.atEnd()) {
            reader.readNext();if(reader.isStartElement() && reader.namespaceUri()==QLatin1String("https://omavector.app/ns") && reader.name()==QLatin1String("pdf-space"))
                profiles.insert(it.key(),QByteArray::fromBase64(reader.attributes().value("data").toString().toLatin1()));
        }
    }
    // A retained whole-page profile is the document's authoring condition.
    // Nested artwork from another profile is converted into that condition.
    for(const Node *n=doc.root();n;n=n->childCount()==1 ? n->child(0) : nullptr) {
        if(n->extraAttrs.value("omavector:pdf-page")!=QLatin1String("1"))continue;
        const auto encoded=n->extraAttrs.value("omavector:pdf-group");
        if(encoded.size()>4096)continue;
        const auto group=QJsonDocument::fromJson(QByteArray::fromBase64(encoded.toLatin1())).object();
        const auto found=profiles.constFind(group.value("space").toString());
        if(found!=profiles.cend())return *found;
    }
    QSet<QString> used;QSet<const Node *> visited;std::vector<const Node *> pending{doc.root()};
    while(!pending.empty()) {
        const Node *n=pending.back();pending.pop_back();
        if(!n || visited.contains(n))continue;
        if(visited.size()>=100000)throw std::runtime_error("EPS profile selection exceeds its artwork limit.");
        visited.insert(n);
        auto paint=[&](const Paint &p){if(p.pdfSource.size()>8*1024*1024)return;const auto data=QJsonDocument::fromJson(QByteArray::fromBase64(p.pdfSource.toLatin1())).object();const auto space=data.value("space").toString();if(profiles.contains(space))used.insert(space);};
        paint(n->style.fill);paint(n->style.stroke.paint);for(const auto &row:n->style.extras)if(row.enabled)paint(row.activePaint());
        if(n->type==NodeType::Image) {const auto image=colors.processImage(n);if(image.valid() && profiles.contains(image.space))used.insert(image.space);}
        for(const auto &c:n->children)pending.push_back(c.get());if(n->type==NodeType::Use)pending.push_back(doc.useTarget(n));
        if(n->brush.isValid()){const auto *s=doc.symbolFor(n->brush.symbol);if(s)pending.push_back(s->content.get());}
    }
    if(used.size()==1)return profiles.value(*used.cbegin());
    return channels==4 ? PrintColor::profileBytes() : QByteArray();
}

} // namespace

QString Exporter::epsText(const Document &doc, const QRectF &page, const QColor &background, const EpsOptions &opt, int *flattened) {
    // The writer walks the tree itself. Give it the copies a Live Repeat or
    // Live Blend draws, and no path guides.
    if(LiveObjects::needsExpansion(doc)) {
        if(auto copy=LiveObjects::expandedCopy(doc)) return epsText(*copy,page,background,opt,flattened);
    }
    if(opt.nativeAi) {
        const qreal scale=aiNativeCanvasScale(doc);
        if(auto copy=aiNativeWorkingDocument(doc)) {
            const QTransform inverse=QTransform::fromScale(1/scale,1/scale);EpsOptions reduced=opt;reduced.nativeCanvasScale=scale;
            for(auto &board:reduced.nativeArtboards) {
                if(!std::isfinite(board.rulerOrigin.x()) || !std::isfinite(board.rulerOrigin.y())
                    || std::abs(board.rulerOrigin.x())>1e7 || std::abs(board.rulerOrigin.y())>1e7)
                    throw std::runtime_error("Invalid Illustrator artboard ruler origin.");
                board.rect=inverse.mapRect(board.rect);board.rulerOrigin/=scale;
                board.bleed/=scale;board.margin/=scale;
            }
            return epsText(*copy,inverse.mapRect(page),background,reduced,flattened);
        }
    }
    Writer w(doc, opt, page, background);
    const QString text = w.run();
    if (flattened) *flattened = w.flattened;
    return text;
}

bool Exporter::writeEps(const Document &doc, const QRectF &page, const QColor &background, const QString &path, const EpsOptions &opt, QString *error) {
    if (page.isEmpty()) { if (error) *error = QStringLiteral("nothing to export"); return false; }
    try {
        PdfOptions eligibility; eligibility.embedFonts=opt.liveText;eligibility.nativeWholeDocument=opt.nativeWholeDocument;
        const bool cmyk=opt.colorMode==1 || (opt.colorMode==0 && Writer(doc,opt,page,background).artworkIsCmyk());
        eligibility.cmyk=cmyk;
        eligibility.artboardBackgrounds=opt.artboardBackgrounds;
        const QByteArray profile=!opt.nativeAi ? documentProfile(doc,cmyk ? 4 : 3) : QByteArray();
        const QString space=profile.isEmpty() ? QStringLiteral("rgb") : PdfBlend::profileId(profile);
        const bool modern=!opt.nativeAi && (!cmyk || !profile.isEmpty()) && aiNativeFallbackReason(doc,{page},eligibility,space,profile).isEmpty();
        EpsOptions printable=opt;
        // Printable RGB PostScript uses display-encoded RGB. Only the native
        // editing section interprets operands in its retained document ICC.
        if(modern){printable.colorMode=cmyk ? 1 : 2;if(cmyk)printable.documentProfile=profile;}
        QByteArray bytes = epsText(doc,page,background,printable).toLatin1();
        const auto retainFonts=[&](QByteArray program) {
            const auto section=AiPrivate::fontSection(doc);if(section.isEmpty())return program;
            const QByteArray setup="\n%%EndSetup\n";const auto at=program.indexOf(setup);
            if(at<0)throw std::runtime_error("Missing native EPS font resource boundary.");
            program.insert(at+setup.size(),section);return program;
        };
        if(opt.nativeAi)bytes=retainFonts(bytes);
        if (modern) {
            EpsOptions editing=printable; editing.nativeAi=true;editing.documentProfile=profile;
            const QByteArray section=AiPrivate::epsSection(retainFonts(epsText(doc,page,background,editing).toLatin1()));
            const qsizetype headerEnd=bytes.indexOf("%%EndComments");
            QByteArray header=bytes.left(headerEnd);
            header.replace("Adobe Illustrator(R) 8.0 compatible","Adobe Illustrator(R) 24.0 compatible");
            header.replace("%AI5_FileFormat 4.0","%AI5_FileFormat 14.0");
            bytes.replace(0,headerEnd,header);
            bytes.insert(bytes.indexOf('\n')+1,"%%AI8_CreatorVersion: 24.0.0\n%AI9_PrintingDataBegin\n");
            bytes+=section;
        }
        QSaveFile f(path);
        if (!f.open(QIODevice::WriteOnly) || f.write(bytes)!=bytes.size() || !f.commit()) { if (error) *error=f.errorString(); return false; }
        return true;
    } catch (const std::exception &e) { if (error) *error=QString::fromUtf8(e.what()); return false; }
}

bool Exporter::aiNativeCmykDocument(const Document &doc) {
    return Writer(doc,EpsOptions{},QRectF(),Qt::white).artworkIsCmyk();
}
QByteArray Exporter::aiNativeCmykProfile(const Document &doc) {
    return documentProfile(doc,4);
}
QByteArray Exporter::aiNativeRgbProfile(const Document &doc) {
    return documentProfile(doc,3);
}

int Exporter::epsFlattenCount(const Document &doc) {
    const QString baseDir = doc.resourceBaseDir();
    int c = 0;
    for (const auto &k : doc.root()->children) c += countFlatten(k.get(), doc, baseDir, QTransform());
    return c;
}

QStringList Exporter::epsProcessSpots(const Document &doc) {
    // The printable script keeps a named ink only as a solid fill or stroke
    // outside the flattener; any other use (flattened pixels, a gradient
    // ramp, a DeviceN mixture, a brush) prints in process colour.
    QSet<QString> spots, lost;
    for (const GlobalColor &g : doc.globalColors) if (g.spot) spots.insert(g.name);
    if (spots.isEmpty()) return {};
    const QString baseDir = doc.resourceBaseDir();
    QSet<const Node *> active;
    std::function<void(const Node *, const QTransform &, bool, int)> walk = [&](const Node *n, const QTransform &world, bool flat, int depth) {
        if (!n || !n->visible || n->type == NodeType::Unknown || depth > 128 || active.contains(n)) return;
        flat = flat || needsFlatten(n, doc, baseDir, world) || (n->type == NodeType::Use && treeNeedsFlatten(n, doc, baseDir, world));
        const QTransform inner = QTransform(n->transform) * world;
        auto use = [&](const Paint &p, bool solid) {
            if (p.kind == Paint::None) return;
            // A retained mixture is written as its named swatch alone.
            QStringList names = PdfDeviceN::paint(p).names + PdfBlend::processGradientNames(p, doc.defsXml);
            if (p.kind == Paint::Color && solid && !flat && spots.contains(p.global)) names.removeAll(p.global);
            else if (p.kind == Paint::Color) names << p.global;
            for (const QString &name : names) if (spots.contains(name)) lost.insert(name);
            if (p.isPattern()) if (const auto it = doc.patterns.constFind(p.ref); it != doc.patterns.constEnd() && it->content)
                walk(it->content.get(), inner, flat || !nativePatternPaint(p, doc), depth + 1);
        };
        use(n->style.fill, n->type != NodeType::Line);
        if (n->style.stroke.width > 0) use(n->style.stroke.paint, !paintsBrush(n, doc));
        for (const AppearanceItem &row : n->style.extras) if (row.enabled) use(row.activePaint(), true);
        for (const auto &part : n->overrides) { if (part.fill) use(*part.fill, false); if (part.stroke) use(*part.stroke, false); }
        for (const QString &name : PdfDeviceN::image(n).names) if (spots.contains(name)) lost.insert(name);
        active.insert(n);
        for (const auto &c : n->children) walk(c.get(), inner, flat, depth + 1);
        if (n->type == NodeType::Use) walk(doc.useTarget(n), doc.useTransform(n) * inner, flat, depth + 1);
        if (paintsBrush(n, doc)) if (const auto *symbol = doc.symbolFor(n->brush.symbol)) walk(symbol->content.get(), inner, true, depth + 1);
        active.remove(n);
    };
    walk(doc.root(), QTransform(), false, 0);
    QStringList out;
    for (const GlobalColor &g : doc.globalColors) if (lost.contains(g.name)) out << g.name;
    return out;
}

bool Exporter::aiNativeGradientSourceSupported(const Paint &paint, bool cmykDocument, const PdfBlend::Colors *colors, const QString &space) {
    return nativeGradientSource(paint,cmykDocument,nullptr,colors,space);
}
bool Exporter::aiNativeImageSourceSupported(const Node *node,const PdfBlend::Colors &colors,const QString &space) {
    return nativeImageSource(node,colors,space);
}

bool Exporter::aiNativeNeedsFlatten(const Document &doc, const QRectF &page,const QByteArray &profile) {
    Q_UNUSED(page);
    const PdfBlend::Colors colors(doc.defsXml+(profile.isEmpty() ? QString() : PdfBlend::profileDefinition(profile)));
    Writer::ColorModeScope mode(!profile.isEmpty() && colors.channels(PdfBlend::profileId(profile))==4,true,&colors,profile.isEmpty() ? QStringLiteral("rgb") : PdfBlend::profileId(profile));
    const QString baseDir = doc.resourceBaseDir();
    QSet<const Node *> active;
    std::function<bool(const Node *, const QTransform &, int)> check =
        [&](const Node *n, const QTransform &world, int depth) {
        if (!n || depth > 128 || active.contains(n)) return true;
        // Hidden native layers are retained for editing, so their artwork
        // must meet the same requirements as visible layers.
        if (needsFlatten(n, doc, baseDir, world)) return true;
        active.insert(n);
        const QTransform inner = QTransform(n->transform) * world;
        bool flatten = false;
        for (const auto &child : n->children)
            if (check(child.get(), inner, depth + 1)) { flatten = true; break; }
        if (!flatten && n->type == NodeType::Use) {
            QScopedValueRollback<QString> context(t_nativeInstanceSpace,nativeTransparencySpace(n,doc));
            const Node *target = doc.useTarget(n);
            const QTransform used = doc.useTransform(n) * inner;
            flatten = !target;
            if (target && !n->symbolRef.isEmpty()) {
                if (active.contains(target)) flatten = true;
                else {
                    active.insert(target);
                    for (const auto &child : target->children)
                        if (check(child.get(), used, depth + 1)) { flatten = true; break; }
                    active.remove(target);
                }
            } else if (target) flatten = check(target, used, depth + 1);
        }
        active.remove(n);
        return flatten;
    };
    return check(doc.root(), QTransform(), 0);
}
