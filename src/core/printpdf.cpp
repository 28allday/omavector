#include "geometry.h"
#include "printpdf.h"
#include <QXmlStreamReader>
#include "pdfdevicen.h"
#include "pdfblend.h"
#include "pdfmaskform.h"
#include "color/colorpipeline.h"
#include "effects.h"
#include "svgfilters.h"
#include "freeform.h"
#include "mesh.h"
#include "printcolor.h"
#include "readbudget.h"
#include "renderer.h"
#include "textlayout.h"
#include <QBuffer>
#include <QCryptographicHash>
#include <QColorTransform>
#include <QImageReader>
#include <QDateTime>
#include <QPageSize>
#include <QPainter>
#include <QPdfWriter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QCache>
#include <QDir>
#include <QFile>
#include <QPainterPathStroker>
#include <QProcess>
#include <QRawFont>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTemporaryFile>
#ifdef __linux__
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <cstdio>
#include <functional>
#include <lcms2.h>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFWriter.hh>
#include <qpdf/Pl_Discard.hh>
#include <qpdf/Pl_QPDFTokenizer.hh>
#include <qpdf/Pl_String.hh>
#include <set>
#include <stdexcept>

namespace {
using O = QPDFObjectHandle;
std::string num(qreal x) {
    if (!std::isfinite(x) || std::abs(x) > 1e9)
        throw std::runtime_error("Print geometry is outside the supported range.");
    return QString::number(x, 'f', 8).toStdString();
}
O array(std::initializer_list<qreal> values) {
    auto a = O::newArray();
    for (qreal v : values)
        a.appendItem(O::newReal(num(v)));
    return a;
}
std::string inkNumber(double value) { return QString::number(value,'f',12).toStdString(); }
O inkArray(const PdfBlend::Components &values) {
    auto result=O::newArray();for(double value:values)result.appendItem(O::newReal(inkNumber(value)));return result;
}
std::string matrix(const QTransform &t) {
    return num(t.m11()) + " " + num(t.m12()) + " " + num(t.m21()) + " " + num(t.m22()) + " " + num(t.dx()) + " " +
           num(t.dy()) + " cm\n";
}
std::string pathOps(const QPainterPath &path, const QList<bool> &closedContours = {}) {
    std::string s;
    QPointF start; int contour = -1;
    for (int i = 0; i < path.elementCount(); ++i) {
        const auto e = path.elementAt(i);
        if (e.isMoveTo()) {
            start = e; ++contour;
            s += num(e.x) + " " + num(e.y) + " m\n";
        } else if (e.isLineTo()) {
            const bool last = i + 1 == path.elementCount() || path.elementAt(i + 1).isMoveTo();
            if (last && (closedContours.isEmpty() ? QLineF(start, QPointF(e)).length() < 1e-8 : closedContours.value(contour)))
                s += "h\n";
            else
                s += num(e.x) + " " + num(e.y) + " l\n";
        } else if (e.type == QPainterPath::CurveToElement && i + 2 < path.elementCount()) {
            const auto b = path.elementAt(++i), c = path.elementAt(++i);
            s += num(e.x) + " " + num(e.y) + " " + num(b.x) + " " + num(b.y) + " " + num(c.x) + " " + num(c.y) + " c\n";
            if ((i + 1 == path.elementCount() || path.elementAt(i + 1).isMoveTo()) && !closedContours.isEmpty() && closedContours.value(contour)) s += "h\n";
        }
    }
    return s;
}
QList<const Paint *> paints(const Style &s) {
    QList<const Paint *> out{&s.fill, &s.stroke.paint};
    for (const auto &p : s.extras)
        if (p.enabled)
            out << &p.activePaint();
    return out;
}
void visit(const Document &doc, const std::function<void(const Node *)> &f, bool hiddenLayers = false) {
    // PDF optional content retains hidden layers. Eligibility must inspect
    // their paints too, while ordinary hidden groups remain unpainted.
    QSet<const Node *> seen;
    std::function<void(const Node *)> walk = [&](const Node *n) {
        if (!n || (!n->visible && !(hiddenLayers && n->type==NodeType::Layer)) || seen.contains(n))
            return;
        seen.insert(n);
        f(n);
        for (const auto &c : n->children)
            walk(c.get());
        if (n->type == NodeType::Use)
            walk(doc.useTarget(n));
        for (const Paint *p : paints(n->style))
            if (p->isPattern()) {
                const auto it = doc.patterns.constFind(p->ref);
                if (it != doc.patterns.constEnd())
                    walk(it->content.get());
            }
    };
    walk(doc.root());
}

const Paint *spotRasterCandidate(const Document &doc, const Node *node) {
    // Text runs can override the base paint; containers, images and instances
    // can also carry colours that the leaf style cannot prove uniform.
    const bool shape = node->type == NodeType::Rect || node->type == NodeType::Ellipse
        || node->type == NodeType::Path || node->type == NodeType::Line;
    if (!shape
        || SvgFilters::forNode(node).active()
        || node->brush.isValid() || !node->maskRef.isEmpty() || !node->style.blend.isEmpty()
        || !node->style.extras.isEmpty() || node->extraAttrs.contains("omavector:pdf-group")
        || node->extraAttrs.contains("omavector:pdf-context")) return nullptr;
    bool raster = false;
    for (const auto &list : {node->style.effects,node->style.fillEffects,node->style.strokeEffects})
        for (const auto &effect : list) if (effect.enabled) {
            if (effect.type != "blur" && effect.type != "feather") return nullptr;
            raster = true;
        }
    if (!raster) return nullptr;
    const Paint *ink = nullptr;
    for (const Paint *paint : paints(node->style)) {
        if (paint->kind == Paint::None) continue;
        const int index = doc.globalColorIndex(paint->global);
        if (paint->kind != Paint::Color || index < 0 || !doc.globalColors[index].spot || PdfDeviceN::paint(*paint).valid()) return nullptr;
        if (ink && (paint->global != ink->global || paint->inkTint != ink->inkTint
            || paint->overprint != ink->overprint || paint->overprintMode != ink->overprintMode)) return nullptr;
        ink = paint;
    }
    return ink;
}

// Press masks supported here are scalar vector fields. Their original Gray
// context is essential: a colour mask is not a grayscale preview of its inks.
bool scalarVectorMask(const Document &doc,const Node *owner) {
    if(!owner || owner->maskRef.isEmpty())return false;
    const auto found=doc.clips.constFind(owner->maskRef);
    if(found==doc.clips.cend() || !found->isMask || !found->content)return false;
    const auto &mask=*found;
    if(!PdfMaskForm::boundary(doc,mask))return false;
    const auto object=[](const QString &value) {
        if(value.size()>8192)return QJsonObject();
        return QJsonDocument::fromJson(QByteArray::fromBase64(value.toLatin1())).object();
    };
    const auto context=object(mask.extraAttrs.value("omavector:pdf-mask"));
    if(context.value("v").toDouble(-1)!=1 || context.value("space").toString()!="gray"
        || (!mask.alphaMask&&!mask.pdfLuminosity) || !std::isfinite(mask.luminosityBackdrop)
        || mask.luminosityBackdrop<0 || mask.luminosityBackdrop>1 || mask.maskTransfer.size()>4097)return false;
    if(mask.maskTransfer.size()==1)return false;
    for(double v:mask.maskTransfer)if(!std::isfinite(v)||v<0||v>1)return false;
    const auto backdrop=context.value("backdrop").toArray();if(backdrop.size()!=4)return false;
    for(int i=0;i<4;++i){const double v=backdrop[i].toDouble(NAN);if(!std::isfinite(v)||v<0||v>1||(i>0&&v!=0))return false;}
    if(!mask.alphaMask&&std::abs(backdrop[0].toDouble()-mask.luminosityBackdrop)>1./65535)return false;
    const auto affine=[](const QTransform &t){return t.isAffine()&&std::isfinite(t.m11())&&std::isfinite(t.m12())&&std::isfinite(t.m21())&&std::isfinite(t.m22())&&std::isfinite(t.dx())&&std::isfinite(t.dy());};
    if(!affine(mask.content->transform)||!std::isfinite(mask.region.x())||!std::isfinite(mask.region.y())||!std::isfinite(mask.region.width())||!std::isfinite(mask.region.height()))return false;
    int clipNodes=0;
    const auto clipShape=[&](const auto &self,const Node *node)->bool {
        if(!node||!node->visible)return true;if(++clipNodes>4096||!affine(node->transform))return false;
        if(!node->clipRef.isEmpty()||!node->maskRef.isEmpty()||(!node->isContainer()&&node->type!=NodeType::Path&&node->type!=NodeType::Rect&&node->type!=NodeType::Ellipse&&node->type!=NodeType::Line))return false;
        for(const auto &child:node->children)if(!self(self,child.get()))return false;return true;
    };
    const auto gray=[](const QColor &c){return c.isValid()&&c.redF()==c.greenF()&&c.redF()==c.blueF();};
    const auto scalarPaint=[&](const Paint &paint) {
        if(paint.kind==Paint::None)return true;
        if(paint.overprint || !paint.global.isEmpty() || (!paint.isGradient()&&paint.kind!=Paint::Color))return false;
        if(paint.isGradient() && (paint.spread!=Paint::Pad||paint.stops.size()<2||paint.stops.size()>4096
            ||!affine(paint.gradientTransform)||paint.interpolation!="sRGB"))return false;
        QList<QColor> previews;
        if(paint.kind==Paint::Color)previews.append(paint.inkColor());else for(const auto &s:paint.stops)previews.append(s.color);
        for(const auto &c:previews)if(!gray(c)||c.alphaF()!=previews.first().alphaF())return false;
        if(!paint.pdfSource.isEmpty()) {
            if(paint.pdfSource.size()>8*1024*1024)return false;
            const auto source=QJsonDocument::fromJson(QByteArray::fromBase64(paint.pdfSource.toLatin1())).object();
            if(source.value("v").toDouble(-1)!=1 || source.value("space").toString()!="gray"
                || source.contains("deviceN")||source.contains("spot")||source.contains("inkStops"))return false;
            const auto samples=source.value("samples").toArray();if(samples.size()!=previews.size())return false;
            for(int i=0;i<samples.size();++i){const auto a=samples[i].toArray();if(a.size()!=5||QColor(a[0].toString()).rgb()!=previews[i].rgb())return false;
                const double v=a[1].toDouble(NAN);if(!std::isfinite(v)||v<0||v>1||QColor::fromRgbF(v,v,v).rgb()!=previews[i].rgb())return false;
                for(int c=2;c<5;++c)if(a[c].toDouble(NAN)!=0)return false;}
        }
        return true;
    };
    QSet<const Node*> seen;
    const auto walk=[&](const auto &self,const Node *node)->bool {
        if(!node||!node->visible)return true;
        if(seen.contains(node)||seen.size()>=4096)return false;seen.insert(node);ReadBudget::checkpoint();
        if(!affine(node->transform) || !node->maskRef.isEmpty() || node->brush.isValid() || !node->overrides.isEmpty()
            || SvgFilters::forNode(node).active() || !node->style.blend.isEmpty() || !node->style.extras.isEmpty()
            || Effects::anyRaster(node->style.effects)||Effects::anyRaster(node->style.fillEffects)||Effects::anyRaster(node->style.strokeEffects))return false;
        if(!node->isContainer() && node->type!=NodeType::Path && node->type!=NodeType::Rect && node->type!=NodeType::Ellipse && node->type!=NodeType::Line)return false;
        for(const auto &key:{"omavector:pdf-group","omavector:pdf-context"})if(node->extraAttrs.contains(key)){
            const auto meta=object(node->extraAttrs.value(key));
            if(meta.value("v").toDouble(-1)!=1||meta.value("space").toString()!="gray"||!meta.value("isolated").toBool()||meta.value("knockout").toBool())return false;
        }
        if(!node->clipRef.isEmpty()){
            const auto clip=doc.clips.constFind(node->clipRef);if(clip==doc.clips.cend()||clip->isMask||!clip->content||!clipShape(clipShape,clip->content.get()))return false;
        }
        for(const auto *paint:paints(node->style))if(!scalarPaint(*paint))return false;
        for(const auto &child:node->children)if(!self(self,child.get()))return false;
        return true;
    };
    return walk(walk,mask.content.get());
}

bool inkRasterCandidate(const Document &doc, const Node *node) {
    const auto &s=node->style;
    bool required=(!node->maskRef.isEmpty()&&!scalarVectorMask(doc,node))||Effects::anyRaster(s.effects)||Effects::anyRaster(s.fillEffects)||Effects::anyRaster(s.strokeEffects);
    for(const auto &row:s.extras)required|=row.enabled&&Effects::anyRaster(row.effects);
    if(!required || !PdfBlend::inkAware(node,&doc))return false;
    QSet<const Node *> seen;
    const auto safe=[&](const auto &self,const Node *n)->bool {
        if(!n||!n->visible||seen.contains(n))return true;
        seen.insert(n);
        if(SvgFilters::forNode(n).active()||!n->style.blend.isEmpty()||n->extraAttrs.contains("omavector:pdf-group")||n->extraAttrs.contains("omavector:pdf-context"))return false;
        const auto effects=[](const QList<Effect> &list) {
            for(const auto &e:list)if(e.enabled&&Effects::isRaster(e.type)&&e.type!="blur"&&e.type!="feather"&&e.type!="drop-shadow"&&e.type!="inner-shadow"&&e.type!="outer-glow"&&e.type!="inner-glow")return false;
            return true;
        };
        if(!effects(n->style.effects)||!effects(n->style.fillEffects)||!effects(n->style.strokeEffects))return false;
        for(const auto &row:n->style.extras)if(row.enabled&&(!row.blend.isEmpty()||!effects(row.effects)))return false;
        for(const Paint *paint:paints(n->style)) {
            if(paint->overprint)return false;
            if(paint->isPattern()&&!self(self,doc.patterns.value(paint->ref).content.get()))return false;
        }
        for(const auto &child:n->children)if(!self(self,child.get()))return false;
        if(n->type==NodeType::Use&&!self(self,doc.useTarget(n)))return false;
        if(n->brush.isValid()&&!self(self,doc.symbols.value(n->brush.symbol).content.get()))return false;
        if(!n->maskRef.isEmpty()&&!self(self,doc.clips.value(n->maskRef).content.get()))return false;
        return true;
    };
    return safe(safe,node);
}

bool processRasterCandidate(const Document &doc, const Node *node) {
    const auto unsupported = [&](const Node *n) {
        const auto &s = n->style;
        if (SvgFilters::forNode(n).active()) return true;
        if ((!n->maskRef.isEmpty()&&!scalarVectorMask(doc,n)) || Effects::anyRaster(s.effects) || Effects::anyRaster(s.fillEffects)
            || Effects::anyRaster(s.strokeEffects)) return true;
        for (const auto &e : s.extras) if (e.enabled && Effects::anyRaster(e.effects)) return true;
        for (const Paint *p : paints(s)) if (p->kind != Paint::None && p->kind != Paint::Color && !p->isGradient() && !p->isMesh()) return true;
        return false;
    };
    bool required = unsupported(node);
    if (!required && node->type == NodeType::Use) {
        QSet<const Node *> seen;
        std::function<bool(const Node *)> needs = [&](const Node *n) {
            if (!n || !n->visible || seen.contains(n)) return false;
            seen.insert(n);
            if (unsupported(n)) return true;
            for (const auto &child : n->children) if (needs(child.get())) return true;
            return n->type == NodeType::Use && needs(doc.useTarget(n));
        };
        required = needs(doc.useTarget(node));
    }
    if (!required) return false;
    // Only self-contained process-colour artwork may be rasterized here.
    // Never discard an ink, overprint or a blend that needs an external
    // backdrop. Follow definition references as well as ordinary children.
    QSet<const Node *> seen;
    std::function<bool(const Node *)> safe = [&](const Node *n) {
        if (!n || !n->visible || seen.contains(n)) return true;
        seen.insert(n);
        if (PdfBlend::inkAware(n, &doc) || !n->style.blend.isEmpty()
            || n->extraAttrs.contains("omavector:pdf-group") || n->extraAttrs.contains("omavector:pdf-context")) return false;
        for (const auto &e : n->style.extras) if (e.enabled && !e.blend.isEmpty()) return false;
        for (const auto &child : n->children) if (!safe(child.get())) return false;
        if (n->type == NodeType::Use && !safe(doc.useTarget(n))) return false;
        if (n->brush.isValid() && !safe(doc.symbols.value(n->brush.symbol).content.get())) return false;
        if (!n->maskRef.isEmpty() && !safe(doc.clips.value(n->maskRef).content.get())) return false;
        for (const Paint *paint : paints(n->style)) if (paint->isPattern() && !safe(doc.patterns.value(paint->ref).content.get())) return false;
        return true;
    };
    return safe(node);
}
// PDF import keeps a Separation paint's ink and tints beside its RGB preview:
// one tint per gradient stop (a solid paint follows its swatch instead). They
// are used only while every stop still shows the colour it was imported with.
QJsonObject retainedSource(const QString &encoded, qsizetype limit) {
    if (encoded.isEmpty() || encoded.size() > limit) return {};
    const auto bytes = QByteArray::fromBase64Encoding(encoded.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    return bytes ? QJsonDocument::fromJson(bytes.decoded).object() : QJsonObject();
}
QList<double> retainedGraySamples(const Paint &paint) {
    const auto source=retainedSource(paint.pdfSource,8*1024*1024);
    if(source.value("v").toDouble(-1)!=1 || source.value("space").toString()!="gray"
        ||source.contains("deviceN")||source.contains("spot")||source.contains("inkStops"))return {};
    QList<QColor> previews;if(paint.kind==Paint::Color)previews.append(paint.inkColor());else for(const auto &s:paint.stops)previews.append(s.color);
    const auto samples=source.value("samples").toArray();if(samples.size()!=previews.size())return {};
    QList<double> values;for(int i=0;i<samples.size();++i){const auto a=samples[i].toArray();const double v=a.size()==5?a[1].toDouble(NAN):NAN;
        if(!std::isfinite(v)||v<0||v>1||QColor(a[0].toString()).rgb()!=previews[i].rgb()||QColor::fromRgbF(v,v,v).rgb()!=previews[i].rgb())return {};
        for(int c=2;c<5;++c)if(a[c].toDouble(NAN)!=0)return {};
        values.append(v);
    }return values;
}
bool separationTints(const Paint &p, QString *ink, QList<double> *tints) {
    QList<QColor> previews;
    if(p.isGradient())for(const auto &stop:p.stops)previews.append(stop.color);
    else if(p.isMesh())for(const auto &corner:p.mesh.colorSource().corners)previews.append(corner.color);
    if(previews.isEmpty() || previews.size()>65536)return false;
    const auto data=retainedSource(p.pdfSource,8*1024*1024);
    const auto samples=data.value("samples").toArray(),values=data.value("tints").toArray();
    const QString name=data.value("spot").toString();
    if(data.value("v").toDouble()!=1 || name.isEmpty() || samples.size()!=previews.size() || values.size()!=previews.size())return false;
    QList<double> out;
    for(int i=0;i<previews.size();++i){const auto row=samples[i].toArray();const QColor saved(row.isEmpty()?QString():row[0].toString()),now=previews[i];const double tint=values[i].toDouble(NAN);
        if(!saved.isValid() || saved.redF()!=now.redF() || saved.greenF()!=now.greenF() || saved.blueF()!=now.blueF() || !std::isfinite(tint) || tint<0 || tint>1)return false;out.append(tint);}
    *ink=name;*tints=out;return true;
}
// A Separation image: the tint plane (or a stencil's single tint) of one ink,
// kept while the image is still the preview it was imported with.
const QString SeparationImage = QStringLiteral("separation");
PdfDeviceN::ImageData processImage(const Node *node, const QSize &size, const QString &definitions) {
    if (size.isEmpty()) return {};
    const auto source=PdfBlend::Colors(definitions).processImage(node,size);
    if (!source.valid() || (source.channels!=1 && source.channels!=4)) return {};
    // DeviceGray is the inverse black plate. Retain it alongside CMYK
    // samples instead of converting its RGB preview into four process inks.
    // ICC gray is an appearance space and still needs colour conversion.
    if (source.channels==1 && (source.space!="gray" || !source.profile.isEmpty())) return {};
    PdfDeviceN::ImageData result; result.definition=QStringLiteral("rendered-inks"); result.names={"Cyan","Magenta","Yellow","Black"};
    for (int i=0; i<4; ++i) { QImage plane(size,QImage::Format_Grayscale16); if (plane.isNull()) throw std::runtime_error("Cannot allocate retained CMYK image channels."); result.planes.append(plane); }
    for (int y=0; y<size.height(); ++y) {
        const auto row=reinterpret_cast<const QRgba64 *>(source.components.constScanLine(y));
        for (int x=0; x<size.width(); ++x) {
            const auto p=source.channels==1 ? QRgba64::fromRgba64(0,0,0,65535-row[x].red()) : row[x];
            const quint16 values[]={p.red(),p.green(),p.blue(),p.alpha()};
            for (int i=0; i<4; ++i) reinterpret_cast<quint16 *>(result.planes[i].scanLine(y))[x]=values[i];
        }
    }
    return result;
}
PdfDeviceN::ImageData separationImage(const Node *node, const QSize &size, bool inkOnly = false) {
    if (!node || node->type != NodeType::Image || !node->href.startsWith("data:image/")) return {};
    const auto source = retainedSource(node->extraAttrs.value("omavector:pdf-image-source"), 128 * 1024 * 1024);
    const QString ink = source.value("spot").toString();
    if (source.value("v").toInt() != 1 || ink.isEmpty() || (size.isEmpty() && !inkOnly)) return {};
    const auto payload = QByteArray::fromBase64(node->href.mid(node->href.indexOf(',') + 1).toLatin1());
    if (source.value("preview").toString() != QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex())) return {};
    PdfDeviceN::ImageData out; out.definition = SeparationImage; out.names = {ink};
    if (inkOnly) return out;
    if (source.contains("tints")) {
        QByteArray bytes = QByteArray::fromBase64(source.value("tints").toString().toLatin1());
        QBuffer buffer(&bytes); buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer, "png");
        if (reader.size() != size || qint64(size.width()) * size.height() > 32 * 1024 * 1024) return {};
        const QImage plane = reader.read();
        if (plane.isNull()) return {};
        out.planes = {plane.convertToFormat(QImage::Format_Grayscale16)};
    } else {
        const double t = source.value("tint").toDouble(NAN);
        if (!std::isfinite(t) || t < 0 || t > 1) return {};
        out.solid = {t};
    }
    return out.valid() ? out : PdfDeviceN::ImageData();
}
// ── embedded fonts ─────────────────────────────────────────────────────
// What a run of glyphs spells, beside them (PDF 32000-1 §14.9.4).
std::string actualSpan(const QString &actual) {
    std::string hex = "FEFF";
    for (const QChar ch : actual) { char b[5]; std::snprintf(b, sizeof b, "%04X", unsigned(ch.unicode())); hex += b; }
    return "/Span <</ActualText <" + hex + ">>> BDC\n";
}
// Characters a font's own map cannot name, by font resource and CID: a glyph
// reached through an OpenType feature, or a ligature. These go into the
// font's ToUnicode map, which every reader honours, where ActualText spans
// keep the text in one piece only for readers that look at them.
using PrintPdf::GlyphCharacters;
std::string withActualText(const std::string &content, const QList<GlyphRunText> &runs, GlyphCharacters *characters);
// `maxp` numGlyphs, of the table itself (0 = unknown).
int glyphCount(const QByteArray &maxp) { return maxp.size() >= 6 ? (uchar(maxp[4]) << 8 | uchar(maxp[5])) : 0; }
// A TrueType/OpenType program's own table, from its table directory.
QByteArray sfntTable(const QByteArray &font, const char *tag) {
    if (font.size() < 12) return {};
    const auto u16 = [&](qsizetype at) { return at + 2 <= font.size() ? int(uchar(font[at]) << 8 | uchar(font[at + 1])) : 0; };
    const auto u32 = [&](qsizetype at) { return at + 4 <= font.size() ? quint32(u16(at)) << 16 | quint32(u16(at + 2)) : 0u; };
    for (int i = 0, n = u16(4); i < n; ++i) {
        const qsizetype record = 12 + 16 * qsizetype(i);
        if (record + 16 > font.size()) break;
        if (font.mid(record, 4) == QByteArray(tag, 4)) { const quint32 at = u32(record + 8), len = u32(record + 12); return at + qint64(len) <= font.size() ? font.mid(at, len) : QByteArray(); }
    }
    return {};
}
// One string of the face's name table, as ASCII.
QByteArray nameString(const QByteArray &table, int wanted) {
    const auto u16 = [&](qsizetype at) { return at + 2 <= table.size() ? int(uchar(table[at]) << 8 | uchar(table[at + 1])) : -1; };
    const int count = u16(2), strings = u16(4);
    for (int i = 0; i < count; ++i) {
        const qsizetype r = 6 + 12 * qsizetype(i);
        const int platform = u16(r), id = u16(r + 6), length = u16(r + 8), offset = u16(r + 10);
        if (id != wanted || length <= 0 || strings + offset + length > table.size()) continue;
        const QByteArray raw = table.mid(strings + offset, length);
        if (platform == 1) return raw;
        if (platform == 3 || platform == 0) { QByteArray out; for (qsizetype k = 1; k < raw.size(); k += 2) out += raw[k]; return out; }
    }
    return {};
}
// Qt's PDF writer can synthesize a second strike for an already-heavy static
// face. Bind its exact physical style without the redundant weight request.
// Only the PDF copy changes: document font matching and diagnostics keep the
// requested weight, and genuinely synthesized bold keeps its extra stroke.
QGlyphRun singleFontStrike(QGlyphRun run) {
    const auto raw=run.rawFont();
    if(raw.weight()<QFont::DemiBold || !raw.fontTable("fvar").isEmpty())return run;
    const auto os2=raw.fontTable("OS/2");
    const int designed=os2.size()>=6 ? (uchar(os2[4])<<8)|uchar(os2[5]) : 0;
    if(designed<raw.weight())return run;
    QFont font(raw.familyName());font.setStyleName(raw.styleName());font.setWeight(QFont::Normal);
    font.setPixelSize(std::max(1,qRound(raw.pixelSize())));font.setHintingPreference(QFont::PreferNoHinting);
    QRawFont candidate=QRawFont::fromFont(font);candidate.setPixelSize(raw.pixelSize());
    if(candidate.familyName()==raw.familyName() && candidate.fontTable("name")==raw.fontTable("name")
        && candidate.fontTable("glyf")==raw.fontTable("glyf") && candidate.fontTable("CFF ")==raw.fontTable("CFF "))run.setRawFont(candidate);
    return run;
}
// The face's PostScript name (name ID 6), which Qt's writer uses as BaseFont.
QByteArray postScriptName(const QRawFont &font) { return nameString(font.fontTable("name"), 6); }
// Qt names a variable font instance after the face with "_<value><axis>" per
// axis ("InterVariable_32opsz_900wght"). The font's own named instance at
// those axis values has a PostScript name another application can find
// installed ("Inter-Black"); empty when no named instance sits there.
QByteArray namedInstanceName(const QRawFont &font, const std::string &qtName) {
    static const QRegularExpression axisRx(QStringLiteral("_(-?[0-9.]+)([A-Za-z]{4})"));
    QHash<QByteArray, double> wanted;
    for (auto m = axisRx.globalMatch(QString::fromStdString(qtName)); m.hasNext();) { const auto g = m.next(); wanted.insert(g.captured(2).toLatin1(), g.captured(1).toDouble()); }
    const QByteArray fvar = font.fontTable("fvar"), names = font.fontTable("name");
    if (wanted.isEmpty() || fvar.size() < 16) return {};
    const auto u16 = [&](qsizetype at) { return at + 2 <= fvar.size() ? int(uchar(fvar[at]) << 8 | uchar(fvar[at + 1])) : -1; };
    const auto fixed = [&](qsizetype at) { return at + 4 <= fvar.size() ? double(qint32(quint32(uchar(fvar[at])) << 24 | quint32(uchar(fvar[at + 1])) << 16 | quint32(uchar(fvar[at + 2])) << 8 | quint32(uchar(fvar[at + 3])))) / 65536.0 : 0.0; };
    const int axesOffset = u16(4), axisCount = u16(8), axisSize = u16(10), instanceCount = u16(12), instanceSize = u16(14);
    if (axisCount <= 0 || axisCount > 64 || axisSize < 20 || instanceCount <= 0 || instanceCount > 4096 || instanceSize < axisCount * 4 + 4) return {};
    QList<QPair<QByteArray, double>> axes;   // tag, default
    for (int i = 0; i < axisCount; ++i) { const qsizetype a = axesOffset + qsizetype(i) * axisSize; axes << qMakePair(fvar.mid(a, 4), fixed(a + 8)); }
    for (int j = 0; j < instanceCount; ++j) {
        const qsizetype base = axesOffset + qsizetype(axisCount) * axisSize + qsizetype(j) * instanceSize;
        if (base + instanceSize > fvar.size()) break;
        // Optical size changes the design too; a different optical instance
        // cannot be labelled as the default static face.
        bool match = true;
        for (int i = 0; i < axisCount && match; ++i) match = std::abs(fixed(base + 4 + 4 * i) - wanted.value(axes[i].first, axes[i].second)) < 1e-4;
        if (!match) continue;
        // The typographic family and the instance's style name, joined as a
        // static face is named ("Inter-Black"): that is the face a system
        // with the static fonts has. The instance's own PostScript name
        // ("InterVariable-Black") exists only inside the variable file.
        QByteArray family = nameString(names, 16); if (family.isEmpty()) family = nameString(names, 1);
        // A variable file often calls its family "Inter Variable"; the static
        // faces are plain "Inter".
        static const QRegularExpression variable(QStringLiteral("\\s*(Variable|VF|Var)$"), QRegularExpression::CaseInsensitiveOption);
        family = QString::fromLatin1(family).remove(variable).toLatin1();
        const QByteArray style = nameString(names, u16(base));
        if (!family.isEmpty() && !style.isEmpty()) return family.simplified().replace(' ', "") + '-' + style.simplified().replace(' ', "");
        const int psNameId = instanceSize >= axisCount * 4 + 6 ? u16(base + 4 + 4 * axisCount) : 0;
        return psNameId > 0 && psNameId != 0xFFFF ? nameString(names, psNameId) : QByteArray();
    }
    return {};
}
PdfBlend::InkGradient sourceGradientRecipe(const Paint &paint,const PdfBlend::Colors &colors) {
    auto recipe=PdfBlend::readInkGradient(paint,colors);
    if (!recipe.stops.isEmpty()) return recipe;
    const auto stops=PdfBlend::processGradientStops(paint,colors);
    if (stops.isEmpty()) return {};
    const auto data=QJsonDocument::fromJson(QByteArray::fromBase64(paint.pdfSource.toLatin1())).object();
    recipe.space=data.value("space").toString();
    recipe.intent=data.value("intent").toInt(1);recipe.bpc=data.value("bpc").toBool(true);
    if ((data.contains("intent") && (!data.value("intent").isDouble() || data.value("intent").toDouble()!=recipe.intent))
        || recipe.intent<0 || recipe.intent>3 || (data.contains("bpc") && !data.value("bpc").isBool())) return {};
    const auto samples=data.value("samples").toArray();
    for (const auto &link:stops) {
        PdfBlend::SourceInkStop stop;
        stop.offset=paint.stops[link.sample].offset;stop.color=paint.stops[link.sample].color;
        const auto values=samples[link.sample].toArray();
        for (int k=0;k<4;++k) stop.process[k]=values[k+1].toDouble();
        recipe.stops.append(stop);
    }
    return recipe;
}
struct Context {
    QPDF pdf;
    const Document &doc;
    PdfBlend::Colors sourceColors;
    O resources = O::newDictionary();
    std::map<std::string, std::string> colors, states;
    int serial = 0;
    qint64 bytes = 0;
    // Composite artwork for editing elsewhere: RGB in the linear working
    // space, no inks or overprint, and whatever cannot stay vector rendered
    // object by object instead of refusing the page.
    bool composite = false;
    bool rgbInks = false;
    bool vectorMasks = false;
    std::unique_ptr<PdfBlend::Colors> exportColors;
    QString exportSpace;
    std::unique_ptr<PdfBlend::Colors> meshColors;
    QString meshSpace;
    O processSpace;
    O blendSpace; // the compositing space of transparency groups
    O paintSpace; // encoded colour samples, independent of the blending space
    qreal pixelsPerPoint = 1;   // the composite renderer's device pixels; the page stream scales them back
    // Pattern tiles kept as artwork: a form XObject a tiling pattern repeats. A
    // QBrush cannot carry one, so the brush holds a token image that finds it.
    // Text that stays text: Qt's PDF engine subsets and embeds the fonts, one
    // page a run, and each page comes back as a form in the run's place.
    // `actual` is what each glyph spells when the font's own character map
    // cannot say it (shaped scripts, ligatures): the form carries it as ActualText.
    struct TextRun { QGlyphRun run; QPointF origin; QTransform toDevice; QColor color; QSizeF pagePoints; O placeholder; GlyphRunText actual; int group = -1; };
    QList<TextRun> textRuns;
    bool embedText = false;
    struct Tile { std::string form; QSize pixels; QImage token; };
    QHash<QString, Tile> tiles;
    QHash<qint64, QString> tileTokens;
    // Native artwork composites in the linear working space, and is written in
    // it. An imported page was made to blend in its own encoded space, which
    // the canvas emulates: its copy is written in the document's authoring
    // space instead, or every translucent overlap would come out lighter.
    bool encoded = false;
    bool svgInterpolation = false;
    bool editorComposition = false;
    QString linearSpace, authoringSpace;
    QHash<quint64, QColor> encodedColors;
    QColorSpace rgbProfile;
    QColorTransform rgbTransform;
    // Layers as optional content groups: one per layer node, shared by every
    // page, in document order with sublayers nested under their parent.
    struct OptionalContent { O ocg; std::string property; bool visible = true, locked = false; std::vector<int> children; };
    std::vector<OptionalContent> layers; std::map<const void *, int> layerIndex; std::vector<int> layerOrder, layerStack;
    QColor paintColor(const QColor &linear) {
        if(rgbProfile.isValid())return rgbTransform.map(linear);
        if (!encoded) return linear;
        const QRgba64 q = linear.rgba64();
        const quint64 key = quint64(q);
        if (const auto it = encodedColors.constFind(key); it != encodedColors.constEnd()) return *it;
        QImage pixel(1, 1, QImage::Format_RGBA32FPx4);
        auto *v = reinterpret_cast<float *>(pixel.bits());
        v[0] = linear.redF(); v[1] = linear.greenF(); v[2] = linear.blueF(); v[3] = 1;
        QColor out = OmaColor::output(pixel, linearSpace, authoringSpace).convertToFormat(QImage::Format_RGBA32FPx4).pixelColor(0, 0);
        out.setAlphaF(linear.alphaF());
        if (encodedColors.size() > 200000) encodedColors.clear();
        return *encodedColors.insert(key, out);
    }
    explicit Context(const Document &d) : doc(d), sourceColors(d.defsXml) { pdf.emptyPDF(); }
    PdfDeviceN::PaintData inkPaint(const Paint &paint) const {
        auto retained=PdfDeviceN::paint(paint);
        if (retained.valid()) return retained;
        auto mixed=PdfBlend::gradientInkData(paint,sourceColors);
        if (mixed.valid()) return mixed;
        const auto recipe=sourceGradientRecipe(paint,sourceColors);
        if (recipe.stops.isEmpty()) return {};
        // Reuse the validated source descriptor without changing the document's
        // ordinary process-gradient metadata or authored swatch bindings.
        Paint carrier=paint;
        return PdfBlend::setInkGradient(carrier,recipe,sourceColors)
            ? PdfBlend::gradientInkData(carrier,sourceColors) : PdfDeviceN::PaintData();
    }
    std::string resource(const std::string &group, O object) {
        if (object.isStream())
            bytes += qint64(object.getStreamData()->getSize());
        if (bytes > (composite ? 1024ll : 256ll) * 1024 * 1024 || serial > (composite ? 1000000 : 100000))
            throw std::runtime_error(composite
                ? "Artwork resources exceed the 1 GiB / 1,000,000 resource budget. Export fewer pages or lower Raster dpi."
                : "Print resources exceed the 256 MiB / 100,000 resource budget. Export fewer pages.");
        auto map = resources.getKey(group);
        if (!map.isDictionary()) {
            map = O::newDictionary();
            resources.replaceKey(group, map);
        }
        const std::string name = "/OV" + std::to_string(++serial);
        map.replaceKey(name, object);
        return name;
    }
    std::string ink(const QString &name) {
        const std::string key = name.toStdString();
        if (colors.count(key))
            return colors[key];
        const int i = doc.globalColorIndex(name);
        if (i < 0 || !doc.globalColors[i].spot)
            return {};
        if (rgbInks) {
            // A sampled RGB alternate preserves the original ink's tint curve,
            // including ICC conversion. A plate remains one scalar tint.
            QJsonArray retained;
            QXmlStreamReader reader("<defs xmlns:omavector=\"https://omavector.app/ns\">"+doc.defsXml+"</defs>");
            int remaining=60;
            while (!reader.atEnd() && remaining>0) {
                reader.readNext();
                if (!reader.isStartElement() || reader.name()!=QLatin1String("pdf-ink") ||
                    reader.namespaceUri()!=QLatin1String("https://omavector.app/ns")) continue;
                --remaining;
                const QString encoded=reader.attributes().value("data").toString();
                if (encoded.size()>32768) continue;
                const auto data=QJsonDocument::fromJson(QByteArray::fromBase64(encoded.toLatin1())).object();
                if (data.value("v").toInt()!=1 || data.value("name").toString()!=name ||
                    QColor(data.value("base").toString())!=doc.globalColors[i].color) continue;
                auto samples=data.value("samples").toArray(); bool valid=samples.size()==257;
                for (const auto &sample:samples) {
                    const auto values=sample.toArray(); valid &= values.size()==3;
                    for (const auto &value:values) {const double n=value.toDouble(NAN);valid &= std::isfinite(n)&&n>=0&&n<=1;}
                }
                if (valid) retained=samples;
                break;
            }
            QByteArray bytes;
            for (int sample=0;sample<=256;++sample) {
                Paint tint=Paint::solid(doc.globalColors[i].color); tint.global=name;tint.inkTint=sample/256.;
                QColor preview=tint.inkColor();
                if (!retained.isEmpty()) {const auto values=retained[sample].toArray();preview=QColor::fromRgbF(values[0].toDouble(),values[1].toDouble(),values[2].toDouble());}
                const QColor rgb=paintColor(OmaColor::linearColor(preview,doc.colorProfile));
                for (double value:{double(rgb.redF()),double(rgb.greenF()),double(rgb.blueF())}) {
                    const auto n=quint16(std::lround(std::clamp(value,0.,1.)*65535));bytes.append(char(n>>8));bytes.append(char(n&255));
                }
            }
            auto fn=pdf.newStream(bytes.toStdString());auto dict=fn.getDict();
            dict.replaceKey("/FunctionType",O::newInteger(0));dict.replaceKey("/Domain",array({0,1}));
            dict.replaceKey("/Range",array({0,1,0,1,0,1}));dict.replaceKey("/Size",O::newArray({O::newInteger(257)}));
            dict.replaceKey("/BitsPerSample",O::newInteger(16));dict.replaceKey("/Order",O::newInteger(1));
            dict.replaceKey("/Encode",array({0,256}));dict.replaceKey("/Decode",array({0,1,0,1,0,1}));
            auto separation=O::newArray({O::newName("/Separation"),O::newName("/"+key),paintSpace,fn});
            return colors[key]=resource("/ColorSpace",separation);
        }
        auto c = PrintColor::toCmyk(doc.globalColors[i].color, doc.colorProfile);
        QColor retained;
        if (PdfBlend::spotCmyk(name, doc.globalColors[i].color, doc.defsXml, &retained))
            c = {retained.cyanF(), retained.magentaF(), retained.yellowF(), retained.blackF()};
        auto fn = O::newDictionary();
        fn.replaceKey("/FunctionType", O::newInteger(2));
        fn.replaceKey("/Domain", array({0, 1}));
        fn.replaceKey("/C0", array({0, 0, 0, 0}));
        fn.replaceKey("/C1", exportColors ? inkArray(exportColors->exportSpotComponents(name,doc.globalColors[i].color,exportSpace)) : array({c.c, c.m, c.y, c.k}));
        fn.replaceKey("/N", O::newInteger(1));
        auto space = O::newArray({O::newName("/Separation"), O::newName("/" + key), exportColors ? processSpace : O::newName("/DeviceCMYK"), fn});
        return colors[key] = resource("/ColorSpace", space);
    }
    QMap<QString,QString> deviceNDefinitions;
    QMap<QString,O> sourceSpaces;
    QByteArray pressSourceProfile;
    bool pressSourceSupported(const PdfDeviceN::PaintData &paint) const {
        if (pressSourceProfile.isEmpty() || !paint.process || paint.process->channels!=3
            || paint.process->space.startsWith("cal:") || paint.process->inkBases.isEmpty()
            || paint.process->inkBases.size()>25) return false;
        for (const auto &name:paint.names.mid(3))
            if (QStringList{"Cyan","Magenta","Yellow","Black"}.contains(name)) return false;
        return true;
    }
    QMap<QString,O> pressSourceSpaces;
    std::map<QString,std::shared_ptr<void>> pressSourceTransforms;
    QByteArray pressSourceDescriptor(const Paint &paint,const PdfDeviceN::PaintData &data) {
        const auto source=retainedSource(paint.pdfSource,8*1024*1024);
        // Source shadings double their geometric span so the authored endpoint
        // has a constant tail. Record the exact author-to-PDF parameter map.
        QJsonObject descriptor{{"v",1},{"alpha",QStringLiteral("external")},{"parameterScale",2}};
        for (const auto &key:{"space","intent","bpc","inkDefinitions","inkStops","aiStopOrder"})
            if (source.contains(key)) descriptor.insert(key,source.value(key));
        auto stops=descriptor.value("inkStops").toArray();
        for (int i=0;i<stops.size();++i) {
            auto stop=stops[i].toObject();auto color=stop.value("color").toArray();
            if (color.size()!=4) throw std::runtime_error("Invalid mixed gradient editing descriptor.");
            color[3]=1;stop["color"]=color;stops[i]=stop;
        }
        descriptor["inkStops"]=stops;
        const auto profile=sourceSpace(data).getArrayItem(2).getArrayItem(1).getStreamData();
        const QByteArray sourceProfile(reinterpret_cast<const char *>(profile->getBuffer()),profile->getSize());
        descriptor["sourceProfileSHA256"]=QString::fromLatin1(QCryptographicHash::hash(sourceProfile,QCryptographicHash::Sha256).toHex());
        descriptor["pressProfileSHA256"]=QString::fromLatin1(QCryptographicHash::hash(pressSourceProfile,QCryptographicHash::Sha256).toHex());
        const auto bytes=QJsonDocument(descriptor).toJson(QJsonDocument::Compact);
        // Use the ordinary component path for unusually large recipes;
        // the typed recovery descriptor has its own bounded import budget.
        return bytes.size()<=2*1024*1024 ? bytes : QByteArray();
    }
    PdfDeviceN::PaintData pressSourceInk(const PdfDeviceN::PaintData &paint) {
        const auto original=sourceSpace(paint); // validates the complete source descriptor
        if (!pressSourceSupported(paint))
            throw std::runtime_error("Missing RGB source-to-press colour conversion.");
        auto converted=paint;
        converted.definition=QStringLiteral("press-rgb-")+paint.definition;
        converted.names=QStringList{"Cyan","Magenta","Yellow","Black"}+paint.names.mid(3);
        for (const auto &name:paint.names.mid(3))
            if (QStringList{"Cyan","Magenta","Yellow","Black"}.contains(name))
                throw std::runtime_error("An RGB source ink conflicts with a physical process plate.");
        converted.names.append(QStringList{"None","None","None"});
        if (converted.names.size()>32)
            throw std::runtime_error("RGB mixed gradients with more than 25 spot inks exceed the PDF channel limit.");
        if (!pressSourceSpaces.contains(converted.definition)) {
            const int count=converted.names.size(),inputs=paint.names.size();
            const auto sourceFunction=original.getArrayItem(3).getStreamData();
            const std::string body(reinterpret_cast<const char *>(sourceFunction->getBuffer()),sourceFunction->getSize());
            if (body.size()<2 || body.front()!='{' || body.back()!='}')
                throw std::runtime_error("Invalid RGB source tint function.");
            // PDF 1.7, 8.6.6.5: /None components may carry extra inputs to the
            // alternate function without producing physical colourant plates.
            // Physical samples are CMYK + spots; auxiliary RGB preserves the
            // exact original source alternate, independently of press conversion.
            const std::string code="{ "+std::to_string(count)+" "+std::to_string(inputs)
                +" roll pop pop pop pop "+std::to_string(inputs)+" 3 roll "+body.substr(1,body.size()-2)+" }";
            auto function=pdf.newStream(code);auto fd=function.getDict();
            auto names=O::newArray(),domain=O::newArray();
            for (const auto &name:converted.names) {
                names.appendItem(O::newName('/'+name.toStdString()));
                domain.appendItem(O::newInteger(0));domain.appendItem(O::newInteger(1));
            }
            fd.replaceKey("/FunctionType",O::newInteger(4));fd.replaceKey("/Domain",domain);
            fd.replaceKey("/Range",array({0,1,0,1,0,1}));
            auto attrs=O::newDictionary();attrs.replaceKey("/Colorants",original.getArrayItem(4).getKey("/Colorants"));
            // Ordinary DeviceN: RGB is an alternate, never an NChannel process
            // family or additional spot inks.
            pressSourceSpaces.insert(converted.definition,O::newArray({O::newName("/DeviceN"),names,
                original.getArrayItem(2),function,attrs}));
        }
        // A press transform must really exist: the generic colour preview
        // helper may fall back to device arithmetic when an ICC lacks a table.
        const QString transformKey=paint.process->space+':'+QString::number(paint.process->intent)+':'+QString::number(paint.process->bpc);
        auto cached=pressSourceTransforms.find(transformKey);
        if (cached==pressSourceTransforms.end()) {
            using Profile=std::unique_ptr<void,decltype(&cmsCloseProfile)>;
            QByteArray sourceBytes;
            {
                // Use the exact tagged ICC, including the explicit Qt sRGB
                // profile emitted for device RGB. A fresh LCMS sRGB profile
                // has different absolute-colorimetric media-white semantics.
                const auto stream=original.getArrayItem(2).getArrayItem(1).getStreamData();
                sourceBytes=QByteArray(reinterpret_cast<const char *>(stream->getBuffer()),stream->getSize());
            }
            Profile source(cmsOpenProfileFromMem(sourceBytes.constData(),sourceBytes.size()),cmsCloseProfile);
            Profile target(cmsOpenProfileFromMem(pressSourceProfile.constData(),pressSourceProfile.size()),cmsCloseProfile);
            if (!source || !target || cmsGetColorSpace(target.get())!=cmsSigCmykData)
                throw std::runtime_error("Cannot open the mixed gradient source or press ICC profile.");
            auto transform=cmsCreateTransform(source.get(),TYPE_RGB_DBL,
                target.get(),TYPE_CMYK_DBL,paint.process->intent,
                cmsFLAGS_NOCACHE | (paint.process->bpc ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0));
            if (!transform) throw std::runtime_error("The press ICC profile cannot convert this mixed gradient source.");
            cached=pressSourceTransforms.emplace(transformKey,std::shared_ptr<void>(transform,cmsDeleteTransform)).first;
        }
        converted.samples.clear();
        for (const auto &sample:paint.samples) {
            PdfBlend::Components rgb{sample[0],sample[1],sample[2],0},cmyk{};
            cmsDoTransform(cached->second.get(),rgb.data(),cmyk.data(),1);
            QList<double> values;for (double value:cmyk) {
                if (!std::isfinite(value)) throw std::runtime_error("Invalid mixed gradient press ICC result.");
                values.append(std::clamp(value/100.,0.,1.));
            }
            values.append(sample.mid(3));values.append(sample.mid(0,3));converted.samples.append(values);
        }
        converted.process.reset();return converted;
    }
    O sourceSpace(const PdfDeviceN::PaintData &paint) {
        if (sourceSpaces.contains(paint.definition)) return sourceSpaces.value(paint.definition);
        auto space=PdfDeviceN::sourceSpace(pdf,paint);
        accountSourceProfile(paint.process->profile.size());
        if (space.getArrayItem(2).isNameAndEquals("/DeviceRGB")) {
            // A source RGB plane must not acquire the page's DefaultRGB.
            const auto bytes=QColorSpace(QColorSpace::SRgb).iccProfile();
            auto profile=pdf.newStream(bytes.toStdString());profile.getDict().replaceKey("/N",O::newInteger(3));
            auto rgb=O::newArray({O::newName("/ICCBased"),profile});space.setArrayItem(2,rgb);
            auto colorants=space.getArrayItem(4).getKey("/Colorants");
            for (const auto &key:colorants.getKeys()) colorants.getKey(key).setArrayItem(2,rgb);
            accountSourceProfile(bytes.size());
        }
        sourceSpaces.insert(paint.definition,space);return space;
    }
    void accountSourceProfile(qsizetype size) {
        bytes+=size;
        if (bytes>(composite ? 1024ll : 256ll)*1024*1024)
            throw std::runtime_error("Source colour profiles exceed the PDF resource budget.");
    }
    std::string sourceComponent(const PdfDeviceN::PaintData &paint,int plane) {
        const auto key=(paint.definition+":component:"+QString::number(plane)).toStdString();
        if (colors.count(key)) return colors[key];
        auto space=sourceSpace(paint);
        auto component=plane==0 ? space.getArrayItem(2) : space.getArrayItem(4).getKey("/Colorants").getKey('/'+paint.names[paint.process->channels+plane-1].toStdString());
        return colors[key]=resource("/ColorSpace",component);
    }
    QCache<qint64,PdfDeviceN::ImageData> inkImages{128*1024};
    QCache<qint64,PdfBlend::ProcessImage> processImages{160*1024};
    std::string deviceN(const PdfDeviceN::PaintData &paint) {
        if(!paint.valid())return {};
        const QString key=paint.definition+':'+QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(paint.names)).toJson(QJsonDocument::Compact));
        if (paint.process) {
            const auto cacheKey=key.toStdString();
            if (colors.count(cacheKey)) return colors[cacheKey];
            return colors[cacheKey]=resource("/ColorSpace",sourceSpace(paint));
        }
        if (pressSourceSpaces.contains(paint.definition)) {
            const auto cacheKey=key.toStdString();if (colors.count(cacheKey)) return colors[cacheKey];
            return colors[cacheKey]=resource("/ColorSpace",pressSourceSpaces.value(paint.definition));
        }
        if(paint.definition==QLatin1String("rendered-inks")) {
            const auto cacheKey=key.toStdString();if(colors.count(cacheKey))return colors[cacheKey];
            const int count=paint.names.size();
            if(count<4 || paint.names.mid(0,4)!=QStringList{"Cyan","Magenta","Yellow","Black"} || QSet<QString>(paint.names.cbegin(),paint.names.cend()).size()!=count)
                throw std::runtime_error("Invalid or duplicate named-ink effect channels");
            auto names=O::newArray(),domain=O::newArray();auto colorants=O::newDictionary();QList<PrintColor::Cmyk> equivalents;
            for(int i=0;i<count;++i) {
                names.appendItem(O::newName("/"+paint.names[i].toStdString()));domain.appendItem(O::newInteger(0));domain.appendItem(O::newInteger(1));
                if(i>=4) {
                    const auto name=ink(paint.names[i]);if(name.empty())throw std::runtime_error("An effect's named ink is missing");
                    colorants.replaceKey("/"+paint.names[i].toStdString(),resources.getKey("/ColorSpace").getKey(name));
                    equivalents.append(PrintColor::toCmyk(doc.globalColors[doc.globalColorIndex(paint.names[i])].color,doc.colorProfile));
                }
            }
            std::string code="{ ";
            for(int channel=0;channel<4;++channel) {
                code+=std::to_string(count-1)+" index ";
                for(int i=0;i<equivalents.size();++i) {
                    const auto &e=equivalents[i];const double values[]={e.c,e.m,e.y,e.k};
                    code+=std::to_string(count+channel-4-i)+" index "+num(values[channel])+" mul add ";
                }
                code+="dup 0 lt { pop 0 } if dup 1 gt { pop 1 } if ";
            }
            code+=std::to_string(count+4)+" 4 roll ";for(int i=0;i<count;++i)code+="pop ";code+="}";
            auto function=pdf.newStream(code);auto fd=function.getDict();fd.replaceKey("/FunctionType",O::newInteger(4));fd.replaceKey("/Domain",domain);fd.replaceKey("/Range",array({0,1,0,1,0,1,0,1}));
            auto attributes=O::newDictionary(),process=O::newDictionary();attributes.replaceKey("/Subtype",O::newName("/NChannel"));attributes.replaceKey("/Colorants",colorants);
            process.replaceKey("/ColorSpace",O::newName("/DeviceCMYK"));process.replaceKey("/Components",O::parse("[/Cyan /Magenta /Yellow /Black]"));attributes.replaceKey("/Process",process);
            return colors[cacheKey]=resource("/ColorSpace",O::newArray({O::newName("/DeviceN"),names,O::newName("/DeviceCMYK"),function,attributes}));
        }
        const auto encoded=deviceNDefinitions.value(paint.definition);
        if(encoded.isEmpty())throw std::runtime_error("A retained DeviceN colour resource is missing. Restore its definition or replace the paint before print export.");
        const auto cacheKey=key.toStdString();
        if(colors.count(cacheKey))return colors[cacheKey];
        return colors[cacheKey]=resource("/ColorSpace",PdfDeviceN::restore(pdf,encoded,paint.names));
    }
    std::string state(qreal opacity, bool overprint, QPainter::CompositionMode blend, int opm = 1, int intent = -1) {
        static const std::map<QPainter::CompositionMode, std::string> modes = {
            {QPainter::CompositionMode_SourceOver, "/Normal"},     {QPainter::CompositionMode_Multiply, "/Multiply"},
            {QPainter::CompositionMode_Screen, "/Screen"},         {QPainter::CompositionMode_Overlay, "/Overlay"},
            {QPainter::CompositionMode_Darken, "/Darken"},         {QPainter::CompositionMode_Lighten, "/Lighten"},
            {QPainter::CompositionMode_ColorDodge, "/ColorDodge"}, {QPainter::CompositionMode_ColorBurn, "/ColorBurn"},
            {QPainter::CompositionMode_HardLight, "/HardLight"},   {QPainter::CompositionMode_SoftLight, "/SoftLight"},
            {QPainter::CompositionMode_Difference, "/Difference"}, {QPainter::CompositionMode_Exclusion, "/Exclusion"},
            {BlendCarrier::Hue, "/Hue"},                           {BlendCarrier::Saturation, "/Saturation"},
            {BlendCarrier::Color, "/Color"},                       {BlendCarrier::Luminosity, "/Luminosity"}};
        const auto it = modes.find(blend);
        if (it == modes.end())
            throw std::runtime_error("This compositing operation is not supported by the print path.");
        if (composite && !rgbInks) { overprint = false; opm = 1; }
        const std::string key = num(opacity) + (overprint ? " OP" : " KO") + std::to_string(opm) + it->second + " RI" + std::to_string(intent);
        if (states.count(key))
            return states[key];
        auto gs = O::newDictionary();
        gs.replaceKey("/Type", O::newName("/ExtGState"));
        gs.replaceKey("/ca", O::newReal(num(opacity)));
        gs.replaceKey("/CA", O::newReal(num(opacity)));
        gs.replaceKey("/op", O::newBool(overprint));
        gs.replaceKey("/OP", O::newBool(overprint));
        gs.replaceKey("/OPM", O::newInteger(opm));
        gs.replaceKey("/BM", O::newName(it->second));
        static const char *intents[] = {"/Perceptual", "/RelativeColorimetric", "/Saturation", "/AbsoluteColorimetric"};
        if (intent >= 0 && intent < 4) gs.replaceKey("/RI", O::newName(intents[intent]));
        return states[key] = resource("/ExtGState", pdf.makeIndirectObject(gs));
    }
};
class PressPainter : public Painter {
  public:
    Context &c;
    std::string output;
    QSizeF size;
    struct State {
        QTransform transform;
        qreal opacity = 1;
        QPainter::CompositionMode blend = QPainter::CompositionMode_SourceOver;
        Paint paint;
        bool aa = true, smooth = true;
    } s;
    QList<State> stack;
    // Composite forms list only what they draw with: every form carrying every
    // resource made so far grows with the square of the object count.
    std::map<std::string, std::set<std::string>> used;
    bool root = false;   // the page's own stream, whose default space is points; every form's is device pixels
    std::string *sinkOutput = nullptr; std::map<std::string, std::set<std::string>> *sinkUsed = nullptr;   // a tile surface collects what its painter drew
    PressPainter(Context &context, QSizeF device) : c(context), size(device) {}
    ~PressPainter() override { if (sinkOutput) { *sinkOutput += output; for (const auto &[group, names] : used) (*sinkUsed)[group].insert(names.begin(), names.end()); } }
    std::string use(const std::string &group, const std::string &name) { used[group].insert(name); return name; }
    std::string state(qreal opacity, bool overprint, QPainter::CompositionMode blend, int opm = 1, int intent = -1) { return use("/ExtGState", c.state(opacity, overprint, blend, opm, intent)); }
    int retainedIntent() const {
        // Call only after validating the retained paint and selecting its
        // original colour resource. Converted previews have already applied
        // the source intent and must not apply it a second time.
        const auto data = retainedSource(s.paint.pdfSource, 8 * 1024 * 1024);
        const auto value = data.value("intent");
        if (value.isUndefined()) return 1; // legacy source metadata
        const int intent = value.toInt(-1);
        if (!value.isDouble() || value.toDouble() != intent || intent < 0 || intent > 3)
            throw std::runtime_error("A retained ink paint has an invalid rendering intent. Restore its source metadata before PDF export.");
        return intent;
    }
    // Inside a luminosity soft mask only luminance counts: DeviceGray keeps the
    // mask's numbers out of any colour conversion.
    bool gray = false;
    // Generated colour and opacity painters keep their samples separate.
    // The original paint and its validated source metadata remain unchanged.
    PdfDeviceN::PaintData sourceInk;
    QGradientStops sourceStops;
    QByteArray sourceDescriptor;
    int sourcePlane = -1;
    O sourceBlendSpace;
    bool sourceMask = false;
    std::array<float, 3> weights{.2125f, .7154f, .0721f};
    qreal luminance(const QColor &k) const { return std::clamp<qreal>(weights[0] * k.redF() + weights[1] * k.greenF() + weights[2] * k.blueF(), 0, 1); }
    std::string rgb(const QColor &linear, bool stroke) const {
        if (gray) return num(luminance(linear)) + (stroke ? " G\n" : " g\n");
        const QColor color = c.paintColor(linear);
        const auto v = [](float x) { return num(std::clamp(x, 0.f, 1.f)); };
        return v(color.redF()) + " " + v(color.greenF()) + " " + v(color.blueF()) + (stroke ? " RG\n" : " rg\n");
    }
    bool groupIsolated = true, groupKnockout = false;   // for the next group only
    void setGroupFlags(bool isolated, bool knockout) override { groupIsolated = isolated; groupKnockout = knockout; }
    void beginOptionalContent(const QString &name, bool visible, bool locked, const void *key) override {
        int index = -1;
        if (const auto it = c.layerIndex.find(key); it != c.layerIndex.end()) index = it->second;
        else {
            auto ocg = O::newDictionary();
            ocg.replaceKey("/Type", O::newName("/OCG"));
            ocg.replaceKey("/Name", O::newUnicodeString(name.isEmpty() ? std::string("Layer") : name.toStdString()));
            auto usage = O::newDictionary(), view = O::newDictionary(), print = O::newDictionary();
            view.replaceKey("/ViewState", O::newName(visible ? "/ON" : "/OFF"));
            print.replaceKey("/PrintState", O::newName(visible ? "/ON" : "/OFF"));
            usage.replaceKey("/View", view); usage.replaceKey("/Print", print);
            ocg.replaceKey("/Usage", usage);
            Context::OptionalContent layer; layer.ocg = c.pdf.makeIndirectObject(ocg); layer.visible = visible; layer.locked = locked;
            layer.property = c.resource("/Properties", layer.ocg);
            index = int(c.layers.size()); c.layers.push_back(layer); c.layerIndex[key] = index;
            if (c.layerStack.empty()) c.layerOrder.push_back(index); else c.layers[size_t(c.layerStack.back())].children.push_back(index);
        }
        c.layerStack.push_back(index);
        output += "/OC " + use("/Properties", c.layers[size_t(index)].property) + " BDC\n";
    }
    void endOptionalContent() override {
        if (c.layerStack.empty()) throw std::runtime_error("Unbalanced layer content.");
        c.layerStack.pop_back();
        output += "EMC\n";
    }
    O formFor(const PressPainter &child, O space, bool isolated = true, bool knockout = false) {
        auto resources = O::newDictionary();
        for (const auto &[group, names] : child.used) {
            auto map = O::newDictionary();
            for (const auto &name : names) map.replaceKey(name, c.resources.getKey(group).getKey(name));
            resources.replaceKey(group, map);
        }
        if (!resources.hasKey("/ColorSpace")) resources.replaceKey("/ColorSpace", O::newDictionary());
        if (!c.paintSpace.isNull()) resources.getKey("/ColorSpace").replaceKey("/DefaultRGB", c.paintSpace);
        auto form = c.pdf.newStream(child.output);
        auto d = form.getDict();
        d.replaceKey("/Type", O::newName("/XObject"));
        d.replaceKey("/Subtype", O::newName("/Form"));
        d.replaceKey("/BBox", array({0, 0, size.width(), size.height()}));
        d.replaceKey("/Resources", resources);
        auto group = O::newDictionary();
        group.replaceKey("/S", O::newName("/Transparency"));
        // Non-isolated forms inherit the backdrop's blend space (PDF 11.7.2).
        if (isolated) group.replaceKey("/CS", space);
        group.replaceKey("/I", O::newBool(isolated));
        if (knockout) group.replaceKey("/K", O::newBool(true));
        d.replaceKey("/Group", group);
        c.bytes += qint64(child.output.size());
        return form;
    }
    bool drawMasked(const SoftMask &soft, const std::function<void(Painter &)> &mask, qreal opacity, QPainter::CompositionMode blend,
                    const std::function<void(Painter &)> &content) override {
        if (!c.composite && !sourceMask && !c.vectorMasks) return false;
        PressPainter m(c, size);
        m.s.transform = s.transform; m.gray = !soft.alpha || !c.composite; m.weights = soft.weights;
        const bool retainBoundary=!c.composite && soft.formContent && soft.formBounds.isValid() && soft.formTransform.isInvertible();
        if(retainBoundary)soft.formContent(m);else mask(m);
        auto maskForm=formFor(m,m.gray?O::newName("/DeviceGray"):c.blendSpace);
        if(retainBoundary){maskForm.getDict().replaceKey("/BBox",array({soft.formBounds.left(),soft.formBounds.top(),soft.formBounds.right(),soft.formBounds.bottom()}));
            const auto &t=soft.formTransform;maskForm.getDict().replaceKey("/Matrix",array({t.m11(),t.m12(),t.m21(),t.m22(),t.dx(),t.dy()}));}
        auto definition = O::newDictionary();
        definition.replaceKey("/Type", O::newName("/Mask"));
        definition.replaceKey("/S", O::newName(soft.alpha ? "/Alpha" : "/Luminosity"));
        definition.replaceKey("/G", maskForm);
        if (!soft.alpha) definition.replaceKey("/BC", array({std::clamp<qreal>(soft.backdrop, 0, 1)}));
        if (soft.transfer.size() >= 2) {
            std::string samples;
            for (qreal v : soft.transfer) { const int x = int(std::lround(std::clamp<qreal>(v, 0, 1) * 65535)); samples += char(x >> 8); samples += char(x & 255); }
            auto fn = c.pdf.newStream(samples);
            auto fd = fn.getDict();
            fd.replaceKey("/FunctionType", O::newInteger(0)); fd.replaceKey("/Domain", array({0, 1})); fd.replaceKey("/Range", array({0, 1}));
            fd.replaceKey("/Size", O::newArray({O::newInteger(soft.transfer.size())})); fd.replaceKey("/BitsPerSample", O::newInteger(16));
            definition.replaceKey("/TR", fn);
        }
        auto gs = O::newDictionary();
        gs.replaceKey("/Type", O::newName("/ExtGState"));
        gs.replaceKey("/SMask", definition);
        PressPainter child(c, size);
        child.s.transform = s.transform; child.gray = gray; child.weights = weights;
        const bool isolated = groupIsolated, knockout = groupKnockout; groupIsolated = true; groupKnockout = false;
        content(child);
        const auto covered = use("/XObject", c.resource("/XObject", formFor(child, gray ? O::newName("/DeviceGray") : child.sourceBlendSpace.isNull() ? c.blendSpace : child.sourceBlendSpace, isolated, knockout)));
        output += "q\n" + use("/ExtGState", c.resource("/ExtGState", c.pdf.makeIndirectObject(gs))) + " gs\n"
                  + state(s.opacity * opacity, false, blend == QPainter::CompositionMode_SourceOver ? s.blend : blend) + " gs\n" + covered + " Do\nQ\n";
        return true;
    }
    void save() override {
        stack << s;
        output += "q\n";
    }
    void restore() override {
        if (stack.isEmpty())
            throw std::runtime_error("Unbalanced print state.");
        s = stack.takeLast();
        output += "Q\n";
    }
    QTransform transform() const override { return s.transform; }
    void setTransform(const QTransform &t, bool combine = false) override {
        s.transform = combine ? t * s.transform : t;
        if (!s.transform.isAffine())
            throw std::runtime_error("Expand projective object transforms before print export.");
    }
    qreal opacity() const override { return s.opacity; }
    void setOpacity(qreal o) override { s.opacity = std::clamp<qreal>(o, 0, 1); }
    void setBlend(QPainter::CompositionMode b) override { s.blend = b; }
    void setPrintPaint(const Paint &paint) override { s.paint = paint; }
    bool drawIsolated(const QRectF &, qreal opacity, QPainter::CompositionMode blend,
                      const std::function<void(Painter &)> &draw) override {
        PressPainter child(c, size);
        child.s.transform = s.transform; child.gray = gray; child.weights = weights;
        draw(child);
        const bool isolated = groupIsolated, knockout = groupKnockout; groupIsolated = true; groupKnockout = false;
        if (c.composite || gray) {
            const auto name = use("/XObject", c.resource("/XObject", formFor(child, gray ? O::newName("/DeviceGray") : c.blendSpace, isolated, knockout)));
            output += "q\n" + state(s.opacity * opacity, false, blend == QPainter::CompositionMode_SourceOver ? s.blend : blend) + " gs\n" + name + " Do\nQ\n";
            return true;
        }
        auto resources = O::newDictionary();
        for (const auto &key : c.resources.getKeys())
            resources.replaceKey(key, c.resources.getKey(key).shallowCopy());
        auto form = c.pdf.newStream(child.output);
        auto d = form.getDict();
        d.replaceKey("/Type", O::newName("/XObject"));
        d.replaceKey("/Subtype", O::newName("/Form"));
        d.replaceKey("/BBox", array({0, 0, size.width(), size.height()}));
        d.replaceKey("/Resources", resources);
        auto group = O::newDictionary();
        group.replaceKey("/S", O::newName("/Transparency"));
        if (isolated) group.replaceKey("/CS", c.exportColors ? c.processSpace : O::newName("/DeviceCMYK"));
        group.replaceKey("/I", O::newBool(isolated));
        if (knockout) group.replaceKey("/K", O::newBool(true));
        d.replaceKey("/Group", group);
        const auto name = use("/XObject", c.resource("/XObject", form));
        output += "q\n" +
                  state(s.opacity * opacity, false, blend == QPainter::CompositionMode_SourceOver ? s.blend : blend) +
                  " gs\n" + name + " Do\nQ\n";
        return true;
    }
    void clipRect(const QRectF &r) override {
        QPainterPath path;
        path.addRect(r);
        clipPath(path);
    }
    bool hasAntialiasedClip() const override { return true; }
    void clipPath(const QPainterPath &p) override {
        output += pathOps(s.transform.map(p)) + (p.fillRule() == Qt::OddEvenFill ? "W* n\n" : "W n\n");
    }
    void fillPath(const QPainterPath &path, const QBrush &brush) override {
        if (path.isEmpty() || brush.style() == Qt::NoBrush)
            return;
        if (!c.composite && !gray && s.paint.isMesh()) {
            fillPathWithMesh(path,s.paint.mesh,s.paint.gradientTransform);
            return;
        }
        const auto originalInk=(!c.composite || c.rgbInks) && !gray && sourceStops.isEmpty() ? c.inkPaint(s.paint) : PdfDeviceN::PaintData();
        if (originalInk.process) { sourceGradientFill(path,brush,originalInk); return; }
        if (c.composite && brush.style() == Qt::TexturePattern && c.tileTokens.contains(brush.textureImage().cacheKey())) { patternPaint(path, brush, nullptr); return; }
        if (c.composite && sourceStops.isEmpty()) if (const QBrush padded = unrolledSpread(brush, path); padded.style() != Qt::NoBrush) { fillPath(path, padded); return; }
        if (c.composite && sourceStops.isEmpty() && fadingGradient(brush)) { fadingFill(path, brush); return; }
        if (c.composite && sourceStops.isEmpty() && !vectorBrush(brush)) { rasterFill(path, brush); return; }
        if (brush.style() != Qt::SolidPattern && !brush.gradient())
            throw std::runtime_error("Print separations require solid or linear/radial gradient paints. Expand or "
                                     "convert textured artwork first.");
        output += "q\n" + matrix(s.transform);
        auto retained=sourceInk.valid() ? sourceInk : originalInk;
        const int intent=retained.valid()?retainedIntent():-1;
        std::string multi=retained.valid()?use("/ColorSpace",sourcePlane>=0 ? c.sourceComponent(retained,sourcePlane) : c.deviceN(retained)):std::string();
        if (sourcePlane>=0) {
            const int channels=retained.process->channels;
            for (auto &sample:retained.samples) sample=sourcePlane==0 ? sample.mid(0,channels) : QList<double>{sample[channels+sourcePlane-1]};
            retained.names=sourcePlane==0 ? retained.names.mid(0,channels) : QStringList{retained.names[channels+sourcePlane-1]};
        }
        // An imported Separation gradient keeps its ink: a single-colorant
        // shading in that ink's Separation space, a tint per stop.
        if ((!c.composite || c.rgbInks) && multi.empty() && brush.gradient()) {
            QString spot; QList<double> tints;
            if (separationTints(s.paint, &spot, &tints) && tints.size() == s.paint.stops.size())
                if (const auto space = c.ink(spot); !space.empty()) {
                    multi = use("/ColorSpace", space); retained.names = {spot}; retained.samples.clear();
                    for (double t : tints) retained.samples.append(QList<double>{t});
                }
        }
        const std::string space = !gray && (!c.composite || c.rgbInks) && s.paint.kind == Paint::Color ? use("/ColorSpace",c.ink(s.paint.global)) : std::string();
        if (brush.style() == Qt::SolidPattern) {
            const QColor color = brush.color();
            output += state(s.opacity * color.alphaF(), s.paint.overprint, s.blend, s.paint.overprintMode, intent) + " gs\n";
            if(gray) {const auto scalar=retainedGraySamples(s.paint);output+=num(scalar.isEmpty()?luminance(color):scalar.first())+" g\n";}
            else if(!multi.empty()) {
                output+=multi+" cs ";for(double value:retained.samples.first())output+=num(value)+" ";output+="scn\n";
            } else if (c.composite && !space.empty()) output += space+" cs "+num(s.paint.inkTint)+" scn\n";
            else if (c.composite) output += rgb(color, false);
            else if (!space.empty())
                output += space + " cs " + num(s.paint.inkTint) + " scn\n";
            else if(c.exportColors) {
                const auto values=c.exportColors->exportComponents(s.paint,c.exportSpace);
                for(double value:values)output+=inkNumber(value)+" ";output+="k\n";
            }
            else {
                const QColor k = color.toCmyk();
                output +=
                    num(k.cyanF()) + " " + num(k.magentaF()) + " " + num(k.yellowF()) + " " + num(k.blackF()) + " k\n";
            }
            output += pathOps(path) + (path.fillRule() == Qt::OddEvenFill ? "f*\n" : "f\n");
        } else {
            const QGradient *g = brush.gradient();
            if (g->spread() != QGradient::PadSpread ||
                (g->type() != QGradient::LinearGradient && g->type() != QGradient::RadialGradient))
                throw std::runtime_error("Print gradients currently need Pad spread and linear or radial geometry.");
            auto stops = sourceStops.isEmpty() ? g->stops() : sourceStops;
            if (!multi.empty() && sourceStops.isEmpty()) {
                // Display brushes may add stops to approximate colour-space
                // conversion. Ink samples belong to the source paint's stops;
                // use those positions and alphas with the retained values.
                stops.clear();
                for (const auto &stop:s.paint.stops) stops.append({stop.offset,stop.color});
            }
            auto process=!gray && c.exportColors && multi.empty() ? c.exportColors->exportGradientComponents(s.paint,c.exportSpace) : QList<QPair<qreal,PdfBlend::Components>>();
            if(!gray && c.exportColors && multi.empty()) {
                if(process.size()!=stops.size())throw std::runtime_error("The export gradient stops do not match their paints.");
                for(int i=0;i<process.size();++i)if(std::abs(process[i].first-stops[i].first)>1e-10)throw std::runtime_error("The export gradient positions do not match their paints.");
            }
            if (!c.composite && !c.exportColors && multi.empty()) {
                QList<QColor> originals;
                if (PdfBlend::sourceCmykColors(s.paint,&originals,c.doc.defsXml) && originals.size()==stops.size())
                    for (int i=0; i<stops.size(); ++i) stops[i].second=originals[i];
            }
            if (stops.isEmpty()) {
                output += "Q\n";
                return;
            }
            if (c.encoded && (s.paint.interpolation == QLatin1String("linearRGB")
                || (!c.svgInterpolation && s.paint.interpolation != QLatin1String("sRGB"))) && !gray && s.paint.pdfSource.isEmpty()) {
                // The canvas interpolates in linear light; PDF will in the encoded
                // space. Short segments make the two agree. A gradient kept from
                // an imported PDF already interpolates in its source space.
                QGradientStops fine;
                for (int i = 0; i + 1 < stops.size(); ++i) {
                    const auto &a = stops[i], &b = stops[i + 1];
                    const int pieces = std::clamp(int(std::ceil((b.first - a.first) * 24)), 1, 24);
                    for (int k = 0; k < pieces; ++k) {
                        const float t = float(k) / pieces;
                        fine.append({a.first + (b.first - a.first) * t, QColor::fromRgbF(a.second.redF() + (b.second.redF() - a.second.redF()) * t, a.second.greenF() + (b.second.greenF() - a.second.greenF()) * t,
                                                                                a.second.blueF() + (b.second.blueF() - a.second.blueF()) * t, a.second.alphaF())});
                    }
                }
                if (!stops.isEmpty()) fine.append(stops.last());
                stops = fine;
            }
            auto scalar=gray?retainedGraySamples(s.paint):QList<double>();
            if(!scalar.isEmpty()&&scalar.size()!=stops.size())throw std::runtime_error("Retained mask samples no longer match their gradient.");
            auto inkSamples=retained.samples;
            if(!multi.empty()&&inkSamples.size()!=stops.size())throw std::runtime_error("DeviceN gradient stops no longer match their retained ink samples.");
            if (stops.first().first > 0) {
                stops.prepend({0, stops.first().second});if(!scalar.isEmpty())scalar.prepend(scalar.first());if(!multi.empty())inkSamples.prepend(inkSamples.first());
                if(!process.isEmpty())process.prepend({0,process.first().second});
            }
            if (stops.last().first < 1) {
                stops.append({1, stops.last().second});if(!scalar.isEmpty())scalar.append(scalar.last());if(!multi.empty())inkSamples.append(inkSamples.last());
                if(!process.isEmpty())process.append({1,process.last().second});
            }
            // Illustrator keeps at most 256 stops of a shading and otherwise
            // shows only its end colours. An imported gradient that blends in
            // another space arrives as thousands of short pieces: drop the
            // stops a straight piece between their neighbours already gives,
            // within half a level, and widen that only if still too many.
            // Retained ink and process ramps keep the stops they were authored with.
            if (sourceStops.isEmpty() && scalar.isEmpty() && multi.empty() && process.isEmpty() && stops.size() > 193) {
                const auto encodedLevel = [](float v) { v = std::clamp(v, 0.f, 1.f); return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1 / 2.4f) - 0.055f; };
                const auto apart = [&](const QGradientStop &a, const QGradientStop &b, const QGradientStop &at) {
                    const float t = b.first > a.first ? float((at.first - a.first) / (b.first - a.first)) : 0;
                    float worst = std::abs(a.second.alphaF() + (b.second.alphaF() - a.second.alphaF()) * t - at.second.alphaF());
                    const float from[3] = {a.second.redF(), a.second.greenF(), a.second.blueF()}, to[3] = {b.second.redF(), b.second.greenF(), b.second.blueF()},
                                is[3] = {at.second.redF(), at.second.greenF(), at.second.blueF()};
                    for (int k = 0; k < 3; ++k) {
                        const float mixed = from[k] + (to[k] - from[k]) * t;
                        worst = std::max({worst, std::abs(mixed - is[k]), std::abs(encodedLevel(mixed) - encodedLevel(is[k]))});
                    }
                    return worst;
                };
                QList<int> keep;
                for (float tolerance = .5f / 255; ; tolerance *= 2) {
                    keep = {0};
                    for (int i = 0; i + 1 < stops.size();) {
                        int j = i + 1;
                        // A hard edge (two stops at one place) keeps both.
                        while (j + 1 < stops.size() && stops[j].first > stops[i].first && stops[j + 1].first > stops[j].first) {
                            bool fits = true;
                            for (int k = i + 1; k <= j && fits; ++k) fits = apart(stops[i], stops[j + 1], stops[k]) <= tolerance;
                            if (!fits) break;
                            ++j;
                        }
                        keep.append(j); i = j;
                    }
                    if (keep.size() <= 193 || tolerance > .05f) break;
                }
                if (keep.size() < stops.size()) {
                    QGradientStops thinned; thinned.reserve(keep.size());
                    for (int i : keep) thinned.append(stops[i]);
                    stops = thinned;
                }
            }
            // A constant interval after 1 makes a final hard stop explicit.
            // Extend the shading's parameter range and geometry together below:
            // some RIPs evaluate padding from just inside the shading endpoint.
            if (!sourceStops.isEmpty()) {
                stops.append({2,stops.last().second});
                if (!multi.empty()) inkSamples.append(inkSamples.last());
                // Keep the PDF parameter domain at [0,1]. Illustrator's PDF
                // importer otherwise stretches this ramp to the extended axis.
                for (auto &stop:stops) stop.first *= .5;
            }
            const qreal alpha = stops.first().second.alphaF();
            for (const auto &stop : stops)
                if (std::abs(stop.second.alphaF() - alpha) > 1e-5)
                    throw std::runtime_error("Varying gradient opacity needs conversion before print separations.");
            auto functions = O::newArray(), bounds = O::newArray(), encode = O::newArray();
            for (int i = 0; i + 1 < stops.size(); ++i) {
                if (stops[i + 1].first <= stops[i].first) {
                    if ((!sourceStops.isEmpty()||!scalar.isEmpty()) && stops[i + 1].first == stops[i].first) continue;
                    throw std::runtime_error("Coincident gradient stops need conversion before print separations.");
                }
                auto fn = O::newDictionary();
                fn.replaceKey("/FunctionType", O::newInteger(2));
                fn.replaceKey("/Domain", array({0, 1}));
                fn.replaceKey("/N", O::newInteger(1));
                auto color = [this](QColor k) {
                    if (gray) return array({luminance(k)});
                    if (c.composite) { k = c.paintColor(k); return array({std::clamp(k.redF(), 0.f, 1.f), std::clamp(k.greenF(), 0.f, 1.f), std::clamp(k.blueF(), 0.f, 1.f)}); }
                    k = k.toCmyk();
                    return array({k.cyanF(), k.magentaF(), k.yellowF(), k.blackF()});
                };
                auto inkValues=[](const QList<double> &values){auto a=O::newArray();for(double value:values)a.appendItem(O::newReal(num(value)));return a;};
                fn.replaceKey("/C0", !scalar.isEmpty()?array({scalar[i]}):!process.isEmpty()?inkArray(process[i].second):multi.empty()?color(stops[i].second):inkValues(inkSamples[i]));
                fn.replaceKey("/C1", !scalar.isEmpty()?array({scalar[i+1]}):!process.isEmpty()?inkArray(process[i+1].second):multi.empty()?color(stops[i+1].second):inkValues(inkSamples[i+1]));
                functions.appendItem(fn);
                if (functions.getArrayNItems()>1)
                    bounds.appendItem(O::newReal(num(stops[i].first)));
                encode.appendItem(O::newInteger(0));
                encode.appendItem(O::newInteger(1));
            }
            auto fn = O::newDictionary();
            fn.replaceKey("/FunctionType", O::newInteger(3));
            fn.replaceKey("/Domain", array({0, 1}));
            fn.replaceKey("/Functions", functions);
            fn.replaceKey("/Bounds", bounds);
            fn.replaceKey("/Encode", encode);
            auto shade = O::newDictionary();
            // A shading dictionary takes the colour space itself: resource
            // names resolve only inside content streams, and a name here makes
            // Illustrator refuse the whole file.
            shade.replaceKey("/ColorSpace", gray ? O::newName("/DeviceGray") : !multi.empty() ? c.resources.getKey("/ColorSpace").getKey(multi) : c.composite ? c.paintSpace : multi.empty() ? (c.exportColors ? c.processSpace : O::newName("/DeviceCMYK")) : c.resources.getKey("/ColorSpace").getKey(multi));
            shade.replaceKey("/Function", fn);
            shade.replaceKey("/Extend", O::newArray({O::newBool(true), O::newBool(true)}));
            // An axial shading under an affine map is an axial shading: its axis is
            // written where it lands, never under the brush's matrix. A bounding-box
            // gradient on a straight line has a box of no height, and that matrix is
            // all but singular — readers drop it and the gradient collapses.
            bool placed = false;
            if (g->type() == QGradient::LinearGradient) {
                const auto *l = static_cast<const QLinearGradient *>(g);
                shade.replaceKey("/ShadingType", O::newInteger(2));
                QPointF from = l->start(), to = l->finalStop();
                const QTransform t = brush.transform(); const QPointF d = to - from; const qreal dd = d.x() * d.x() + d.y() * d.y();
                if (!t.isIdentity() && t.isAffine() && dd > 0) {
                    const qreal det = t.m11() * t.m22() - t.m12() * t.m21();
                    // Gradient of the parameter in user space: inverse-transpose of the map, applied to the axis.
                    const QPointF rise((t.m22() * d.x() - t.m12() * d.y()) / (det * dd), (t.m11() * d.y() - t.m21() * d.x()) / (det * dd));
                    const qreal rr = rise.x() * rise.x() + rise.y() * rise.y();
                    // A ramp steeper than a twentieth of a unit is a hard edge to any eye, and
                    // an axis that short does not survive a reader's rounding.
                    if (std::isfinite(rr) && rr > 0) { from = t.map(from); to = from + rise * (std::max(1 / std::sqrt(rr), 0.05) / std::sqrt(rr)); placed = true; }
                }
                shade.replaceKey("/Coords", array({from.x(), from.y(), to.x(), to.y()}));
            } else {
                const auto *r = static_cast<const QRadialGradient *>(g);
                shade.replaceKey("/ShadingType", O::newInteger(3));
                shade.replaceKey("/Coords", array({r->focalPoint().x(), r->focalPoint().y(), r->focalRadius(),
                                                   r->center().x(), r->center().y(), r->radius()}));
            }
            if (!sourceStops.isEmpty()) {
                auto coordinates=shade.getKey("/Coords");
                const int half=coordinates.getArrayNItems()/2;
                for (int i=0;i<half;++i) coordinates.setArrayItem(half+i,
                    O::newReal(num(2*coordinates.getArrayItem(half+i).getNumericValue()-coordinates.getArrayItem(i).getNumericValue())));
                shade.replaceKey("/Domain",array({0,1}));
            }
            if (!sourceDescriptor.isEmpty() && !gray) {
                c.bytes+=sourceDescriptor.size();
                shade.replaceKey("/OmaVectorSourceInk",c.pdf.newStream(sourceDescriptor.toStdString()));
            }
            output += state(s.opacity * alpha, s.paint.overprint, s.blend, s.paint.overprintMode, intent) + " gs\n" + pathOps(path) +
                      (path.fillRule() == Qt::OddEvenFill ? "W* n\n" : "W n\n") + (placed ? std::string() : matrix(brush.transform())) +
                      use("/Shading", c.resource("/Shading", c.pdf.makeIndirectObject(shade))) + " sh\n";
        }
        output += "Q\n";
    }
    std::string strokeState(const QPen &pen) const {
        const qreal width = std::max<qreal>(pen.widthF(), 0);
        std::string out = num(width) + " w " + (pen.capStyle() == Qt::RoundCap ? "1" : pen.capStyle() == Qt::SquareCap ? "2" : "0") + " J "
                  + (pen.joinStyle() == Qt::RoundJoin ? "1" : pen.joinStyle() == Qt::BevelJoin ? "2" : "0") + " j "
                  // PDF and SVG limit the miter length over the width; Qt's own join limits the tip's distance from the corner, half of that.
                  + num(std::max<qreal>(1, pen.joinStyle() == Qt::MiterJoin ? pen.miterLimit() * 2 : pen.miterLimit())) + " M\n";
        if (pen.style() != Qt::SolidLine && width > 0) {
            out += "[";
            for (qreal d : pen.dashPattern()) out += num(d * width) + " ";
            out += "] " + num(pen.dashOffset() * width) + " d\n";
        }
        return out;
    }
    void strokePath(const QPainterPath &path, const QPen &pen, const QList<bool> &closedContours = {}) override {
        if (c.composite && !path.isEmpty() && pen.brush().style() == Qt::TexturePattern && c.tileTokens.contains(pen.brush().textureImage().cacheKey())) { patternPaint(path, pen.brush(), &pen, closedContours); return; }
        if (c.composite && pen.brush().style() == Qt::SolidPattern && !path.isEmpty()) {
            // A stroke that stays a stroke: width, caps, joins and dashes remain editable.
            const QColor color = pen.brush().color();
            const std::string ink=c.rgbInks && s.paint.kind==Paint::Color ? use("/ColorSpace",c.ink(s.paint.global)) : std::string();
            const auto retained=c.rgbInks && !gray ? PdfDeviceN::paint(s.paint) : PdfDeviceN::PaintData();
            std::string paint;
            if (retained.valid()) {
                paint=use("/ColorSpace",c.deviceN(retained))+" CS ";
                for (double value:retained.samples.first()) paint+=num(value)+" ";
                paint+="SCN\n";
            } else paint=ink.empty() ? rgb(color,true) : ink+" CS "+num(s.paint.inkTint)+" SCN\n";
            output += "q\n" + matrix(s.transform) + state(s.opacity * color.alphaF(), s.paint.overprint, s.blend,s.paint.overprintMode,retained.valid()?retainedIntent():-1) + " gs\n" + paint
                      + strokeState(pen) + pathOps(path,closedContours) + "S\nQ\n";
            return;
        }
        QPainterPathStroker stroke;
        stroke.setWidth(pen.widthF());
        stroke.setCapStyle(pen.capStyle());
        stroke.setJoinStyle(pen.joinStyle());
        stroke.setMiterLimit(pen.miterLimit());
        if (pen.style() != Qt::SolidLine) {
            stroke.setDashPattern(pen.dashPattern());
            stroke.setDashOffset(pen.dashOffset());
        }
        StrokeStyle style; style.width=pen.widthF(); style.cap=pen.capStyle(); style.join=pen.joinStyle(); style.miter=pen.miterLimit();
        if (pen.style()!=Qt::SolidLine) { for (qreal d:pen.dashPattern()) style.dash.append(d*style.width); style.dashOffset=pen.dashOffset()*style.width; }
        const auto outline = Geometry::hasOpenLoops(path,closedContours) ? Geometry::strokeOutline(path,style,closedContours) : stroke.createStroke(path);
        if (c.composite && pen.brush().gradient()) {
            QBrush brush = pen.brush();
            if (const auto padded = unrolledSpread(brush, outline); padded.style() != Qt::NoBrush) brush = padded;
            if (vectorBrush(brush) || fadingGradient(brush)) {
                // Shadings clipped to stroke outlines (including Type 2 pattern
                // strokes) have hard edges in common PDF readers. A vector alpha
                // mask keeps the native stroke's antialiased caps, joins, dashes
                // and glyph contours; the shading supplies colour, not coverage.
                SoftMask soft; soft.alpha = true;
                const QTransform at = s.transform;
                QPen coverage = pen; coverage.setBrush(Qt::white);
                const Paint sourcePaint=s.paint;
                drawMasked(soft, [&](Painter &m) { m.setTransform(at); m.strokePath(path, coverage, closedContours); }, 1, QPainter::CompositionMode_SourceOver,
                    [&](Painter &q) { q.setTransform(at); q.setPrintPaint(sourcePaint); q.fillRect(outline.controlPointRect().adjusted(-1, -1, 1, 1), brush); });
                return;
            }
        }
        fillPath(outline, pen.brush());
    }
    void drawImage(const QRectF &dest, const QImage &image) override {
        if (image.isNull() || dest.isEmpty())
            return;
        if (qint64(image.width()) * image.height() > 32 * 1024 * 1024)
            throw std::runtime_error("Print image exceeds the 32 megapixel limit.");
        if(!gray)if(const auto original=c.processImages.object(image.cacheKey())) {
            retainedProcessImage(dest,*original,image);return;
        }
        if (c.composite) { compositeImage(dest, image); return; }
        const auto retained=c.inkImages.object(image.cacheKey());
        // A Separation image is written in its ink's own space, one tint a pixel.
        const std::string separation=retained&&retained->definition==SeparationImage&&retained->names.size()==1?c.ink(retained->names.first()):std::string();
        const bool multi=retained&&retained->valid()&&(retained->definition!=SeparationImage||!separation.empty());
        const QImage rgb = image.convertToFormat(QImage::Format_ARGB32), ink = multi?QImage():c.exportColors?c.exportColors->exportCmykImage(rgb,c.exportSpace):PrintColor::cmykImage(rgb);
        QByteArray bytes, alpha;
        bytes.reserve(image.width()*image.height()*(multi?2*retained->names.size():4));
        alpha.reserve(image.width()*image.height());
        bool transparent = false;
        for (int y = 0; y < image.height(); ++y) {
            if(!multi)bytes.append(reinterpret_cast<const char *>(ink.constScanLine(y)), ink.width() * 4);
            for (int x = 0; x < image.width(); ++x) {
                if(multi)for(int i=0;i<retained->names.size();++i){const int value=int(std::lround(retained->tint(i,x,y)*65535));bytes.append(char(value>>8));bytes.append(char(value&255));}
                int a = qAlpha(rgb.pixel(x, y));
                alpha.append(char(a));
                transparent |= a < 255;
            }
        }
        auto im = c.pdf.newStream(bytes.toStdString());
        auto dict = im.getDict();
        dict.replaceKey("/Type", O::newName("/XObject"));
        dict.replaceKey("/Subtype", O::newName("/Image"));
        dict.replaceKey("/Width", O::newInteger(image.width()));
        dict.replaceKey("/Height", O::newInteger(image.height()));
        dict.replaceKey("/BitsPerComponent", O::newInteger(multi?16:8));
        if(multi && !separation.empty()) {
            dict.replaceKey("/ColorSpace",c.resources.getKey("/ColorSpace").getKey(separation));
        } else if(multi) {
            PdfDeviceN::PaintData resource;resource.definition=retained->definition;resource.names=retained->names;resource.samples.append(QList<double>());
            const auto name=c.deviceN(resource);dict.replaceKey("/ColorSpace",c.resources.getKey("/ColorSpace").getKey(name));
        } else dict.replaceKey("/ColorSpace", c.exportColors ? c.processSpace : O::newName("/DeviceCMYK"));
        dict.replaceKey("/Interpolate",O::newBool(s.smooth));
        if (transparent) {
            auto mask = c.pdf.newStream(alpha.toStdString());
            auto md = mask.getDict();
            md.replaceKey("/Type", O::newName("/XObject"));
            md.replaceKey("/Subtype", O::newName("/Image"));
            md.replaceKey("/Width", O::newInteger(image.width()));
            md.replaceKey("/Height", O::newInteger(image.height()));
            md.replaceKey("/BitsPerComponent", O::newInteger(8));
            md.replaceKey("/ColorSpace", O::newName("/DeviceGray"));
            dict.replaceKey("/SMask", mask);
        }
        output += "q\n" + state(s.opacity, s.paint.overprint, s.blend,s.paint.overprintMode) + " gs\n" +
                  matrix(QTransform(dest.width(), 0, 0, -dest.height(), dest.x(), dest.bottom()) * s.transform) +
                  use("/XObject", c.resource("/XObject", im)) + " Do\nQ\n";
    }
    void retainedProcessImage(const QRectF &dest,const PdfBlend::ProcessImage &image,const QImage &preview) {
        // Retained shape excludes a PDF image's soft-mask opacity. Export
        // the final preview alpha while preserving its original colour samples.
        const QImage opacity=preview.convertToFormat(QImage::Format_RGBA64);
        if(opacity.isNull())throw std::runtime_error("Cannot allocate retained image opacity.");
        const int w=image.components.width(),h=image.components.height();
        QByteArray samples,alpha; samples.reserve(w*h*image.channels*2);alpha.reserve(w*h*2);
        bool transparent=false;
        const auto append=[](QByteArray &bytes,quint16 value){bytes.append(char(value>>8));bytes.append(char(value&255));};
        for(int y=0;y<h;++y) {
            ReadBudget::checkpoint();
            const auto row=reinterpret_cast<const QRgba64 *>(image.components.constScanLine(y));
            const auto coverage=reinterpret_cast<const QRgba64 *>(opacity.constScanLine(y));
            for(int x=0;x<w;++x) {
                const quint16 values[]={row[x].red(),row[x].green(),row[x].blue(),row[x].alpha()};
                for(int i=0;i<image.channels;++i)append(samples,values[i]);
                append(alpha,coverage[x].alpha());transparent|=coverage[x].alpha()!=65535;
            }
        }
        const auto device=O::newName(image.channels==4 ? "/DeviceCMYK" : image.channels==1 ? "/DeviceGray" : "/DeviceRGB");
        O space=device;
        if(!image.profile.isEmpty()) {
            auto icc=c.pdf.newStream(image.profile.toStdString());
            icc.getDict().replaceKey("/N",O::newInteger(image.channels));icc.getDict().replaceKey("/Alternate",device);
            space=O::newArray({O::newName("/ICCBased"),icc});
        }
        const auto makeImage=[&](const QByteArray &bytes,const O &colorSpace) {
            auto stream=c.pdf.newStream(bytes.toStdString());auto dict=stream.getDict();
            dict.replaceKey("/Type",O::newName("/XObject"));dict.replaceKey("/Subtype",O::newName("/Image"));
            dict.replaceKey("/Width",O::newInteger(w));dict.replaceKey("/Height",O::newInteger(h));
            dict.replaceKey("/BitsPerComponent",O::newInteger(16));dict.replaceKey("/ColorSpace",colorSpace);
            dict.replaceKey("/Interpolate",O::newBool(s.smooth));
            return stream;
        };
        auto im=makeImage(samples,space);im.getDict().replaceKey("/Interpolate",O::newBool(s.smooth));
        if(transparent)im.getDict().replaceKey("/SMask",makeImage(alpha,O::newName("/DeviceGray")));
        output += "q\n" + state(s.opacity,s.paint.overprint,s.blend,s.paint.overprintMode) + " gs\n" +
                  matrix(QTransform(dest.width(),0,0,-dest.height(),dest.x(),dest.bottom())*s.transform) +
                  use("/XObject",c.resource("/XObject",im)) + " Do\nQ\n";
    }
    // Linear working-space pixels keep 16 bits a channel: eight would band the dark tones.
    void compositeImage(const QRectF &dest, const QImage &source) {
        QImage image = c.encoded && !gray ? OmaColor::output(source, c.linearSpace, c.authoringSpace) : source;
        if(c.rgbProfile.isValid() && !gray) {
            image=source;image.setColorSpace(OmaColor::iccSpace(c.linearSpace));
            image=image.convertedToColorSpace(c.rgbProfile);
        }
        const QImage pixels = image.convertToFormat(QImage::Format_RGBA64);
        if (pixels.isNull()) throw std::runtime_error("Cannot allocate artwork image pixels.");
        // Linear pixels need 16 bits a channel; display-encoded ones are what 8 bits were made for.
        const bool deep = gray || !c.encoded || c.rgbProfile.isValid();
        QByteArray bytes, alpha; bytes.resize(qsizetype(pixels.width()) * pixels.height() * (gray ? 2 : deep ? 6 : 3)); alpha.resize(qsizetype(pixels.width()) * pixels.height());
        char *out = bytes.data(), *mask = alpha.data(); bool transparent = false;
        for (int y = 0; y < pixels.height(); ++y) {
            const auto *row = reinterpret_cast<const QRgba64 *>(pixels.constScanLine(y));
            for (int x = 0; x < pixels.width(); ++x) {
                if (gray) { const auto v = quint16(std::lround(std::clamp<double>(weights[0] * row[x].red() + weights[1] * row[x].green() + weights[2] * row[x].blue(), 0, 65535))); *out++ = char(v >> 8); *out++ = char(v & 255); }
                else if (deep) for (quint16 v : {row[x].red(), row[x].green(), row[x].blue()}) { *out++ = char(v >> 8); *out++ = char(v & 255); }
                else for (quint8 v : {row[x].red8(), row[x].green8(), row[x].blue8()}) *out++ = char(v);
                const int a = row[x].alpha8(); *mask++ = char(a); transparent |= a < 255;
            }
        }
        auto im = c.pdf.newStream(bytes.toStdString());
        auto dict = im.getDict();
        dict.replaceKey("/Type", O::newName("/XObject")); dict.replaceKey("/Subtype", O::newName("/Image"));
        dict.replaceKey("/Width", O::newInteger(pixels.width())); dict.replaceKey("/Height", O::newInteger(pixels.height()));
        dict.replaceKey("/BitsPerComponent", O::newInteger(deep ? 16 : 8)); dict.replaceKey("/ColorSpace", gray ? O::newName("/DeviceGray") : c.paintSpace);
        dict.replaceKey("/Interpolate", O::newBool(s.smooth));
        if (transparent) {
            auto sm = c.pdf.newStream(alpha.toStdString());
            auto md = sm.getDict();
            md.replaceKey("/Type", O::newName("/XObject")); md.replaceKey("/Subtype", O::newName("/Image"));
            md.replaceKey("/Width", O::newInteger(pixels.width())); md.replaceKey("/Height", O::newInteger(pixels.height()));
            md.replaceKey("/BitsPerComponent", O::newInteger(8)); md.replaceKey("/ColorSpace", O::newName("/DeviceGray"));
            dict.replaceKey("/SMask", sm);
        }
        output += "q\n" + state(s.opacity, false, s.blend) + " gs\n" +
                  matrix(QTransform(dest.width(), 0, 0, -dest.height(), dest.x(), dest.bottom()) * s.transform) +
                  use("/XObject", c.resource("/XObject", im)) + " Do\nQ\n";
    }
    // Coons meshes use PDF type 6; explicit tensor interiors use type 7.
    // Illustrator preserves their appearance as a non-native shading object.
    bool hasMeshFill() const override { return true; }
    // A freeform gradient has no PDF counterpart, but its colour field is smooth: a
    // fine gradient mesh sampled from it is the same picture, and still an object
    // (Illustrator opens this as a non-native PDF shading).
    bool hasFreeformFill() const override { return c.composite; }
    void fillPathWithFreeform(const QPainterPath &path, const FreeformGradient &gradient, const QTransform &toLocal) override {
        bool invertible = false; const QTransform toPaint = toLocal.inverted(&invertible);
        if (path.isEmpty() || !gradient.isValid() || !invertible) return;
        const QRectF box = toPaint.mapRect(path.boundingRect()).adjusted(-1e-3, -1e-3, 1e-3, 1e-3);
        if (!(box.width() > 0) || !(box.height() > 0) || !std::isfinite(box.width() * box.height())) return;
        // As few cells as say the field: a cell's bilinear mix is checked against the
        // field at its centre and edge midpoints.
        MeshGradient mesh;
        for (int cells = 8; cells <= 32; cells *= 2) {
            mesh = MeshGradient::grid(box, cells, cells, Qt::white);
            for (auto &corner : mesh.corners) corner.color = gradient.colorAt(corner.pos);
            bool close = true;
            for (int r = 0; r < cells && close; ++r) for (int col = 0; col < cells && close; ++col) {
                const auto &a = mesh.corner(r, col), &b = mesh.corner(r, col + 1), &d = mesh.corner(r + 1, col), &e = mesh.corner(r + 1, col + 1);
                const std::pair<qreal, qreal> probes[] = {{.5, .5}, {.5, 0}, {0, .5}};
                for (const auto &[u, v] : probes) {
                    const QColor field = gradient.colorAt(a.pos + (b.pos - a.pos) * u + (d.pos - a.pos) * v);
                    const auto mix = [&](float p, float q, float m, float n) { return (1 - v) * ((1 - u) * p + u * q) + v * ((1 - u) * m + u * n); };
                    close &= std::abs(mix(a.color.redF(), b.color.redF(), d.color.redF(), e.color.redF()) - field.redF()) < 1.5 / 255
                          && std::abs(mix(a.color.greenF(), b.color.greenF(), d.color.greenF(), e.color.greenF()) - field.greenF()) < 1.5 / 255
                          && std::abs(mix(a.color.blueF(), b.color.blueF(), d.color.blueF(), e.color.blueF()) - field.blueF()) < 1.5 / 255
                          && std::abs(mix(a.color.alphaF(), b.color.alphaF(), d.color.alphaF(), e.color.alphaF()) - field.alphaF()) < 1.5 / 255;
                }
            }
            if (close) break;
        }
        fillPathWithMesh(path, mesh, toLocal);
    }
    void fillPathWithMesh(const QPainterPath &path, const MeshGradient &source, const QTransform &meshToLocal) override {
        if (path.isEmpty() || !source.isValid()) return;
        // A shading patch has bilinear colour: smooth colour and
        // anchor points on mesh lines are divided down to those first.
        const bool process = !c.composite && !gray;
        MeshGradient mesh = source, black;
        QList<MeshGradient> inkFields;std::string inkSpace;
        if(process) {
            const auto retained=PdfDeviceN::paint(s.paint);QList<QList<double>> samples;int channels=0;
            if(retained.valid()){samples=retained.samples;channels=retained.names.size();inkSpace=c.deviceN(retained);}
            else {QString name;QList<double> tints;if(separationTints(s.paint,&name,&tints)){inkSpace=c.ink(name);channels=1;for(double tint:tints)samples.append(QList<double>{tint});}}
            if(channels) {
                if(inkSpace.empty() || channels>32 || samples.size()!=s.paint.mesh.colorSource().corners.size())throw std::runtime_error("The original mesh ink resource is unavailable.");
                mesh=s.paint.mesh;
                for(int channel=0;channel<channels;++channel){MeshGradient field=mesh;field.mapColors([&](const QColor &color,int i){const double tint=samples[i][channel];return QColor::fromRgbF(tint,tint,tint,color.alphaF()*s.paint.opacity);});inkFields.append(field.flattened());}
                mesh.mapColors([&](const QColor &color,int){QColor mapped=color;mapped.setAlphaF(color.alphaF()*s.paint.opacity);return mapped;});
            } else {
                const auto metadata=retainedSource(s.paint.pdfSource,8*1024*1024);
                if(metadata.contains("spot") || metadata.contains("deviceN"))throw std::runtime_error("The retained mesh inks no longer match their source samples.");
            }
        }
        if (process && inkFields.isEmpty()) {
            // Convert each original corner before interpolation. In particular,
            // retained K-only samples must never pass through an RGB texture.
            if (!c.exportColors && !c.meshColors) {
                const auto profile=PrintColor::profileBytes();
                c.meshColors=std::make_unique<PdfBlend::Colors>(c.doc.defsXml+PdfBlend::profileDefinition(profile),c.doc.colorProfile);
                c.meshSpace=profile.isEmpty() ? QStringLiteral("cmyk") : PdfBlend::profileId(profile);
            }
            const auto values=c.exportColors ? c.exportColors->exportMeshComponents(s.paint,c.exportSpace)
                : c.meshColors->exportMeshComponents(s.paint,c.meshSpace);
            if (values.size()!=s.paint.mesh.colorSource().corners.size() || values.isEmpty())
                throw std::runtime_error("The print mesh samples do not match their paint.");
            mesh=s.paint.mesh; black=mesh;
            mesh.mapColors([&](const QColor &color,int i){const auto &v=values[i];return QColor::fromRgbF(v[0],v[1],v[2],color.alphaF()*s.paint.opacity);});
            black.mapColors([&](const QColor &color,int i){const auto &v=values[i];return QColor::fromRgbF(v[3],v[3],v[3],color.alphaF()*s.paint.opacity);});
            black=black.flattened();
        }
        mesh=mesh.flattened();
        if (c.encoded && !c.svgInterpolation && !gray) {
            // Encoding just the original corners would change the interpolation
            // from linear light to display RGB. Refine the same mesh surface
            // until its encoded bilinear colour field follows the original.
            // Keep the shading within the reader's 4,096-patch work budget.
            for (int pass = 0; pass < 6; ++pass) {
                QSet<int> rows, cols;
                for (int r = 0; r < mesh.rows; ++r) for (int col = 0; col < mesh.cols; ++col) {
                    const QColor a = c.paintColor(mesh.corner(r, col).color), b = c.paintColor(mesh.corner(r, col + 1).color);
                    const QColor d = c.paintColor(mesh.corner(r + 1, col).color), e = c.paintColor(mesh.corner(r + 1, col + 1).color);
                    bool close = true;
                    for (qreal u : {.25, .5, .75}) for (qreal v : {.25, .5, .75}) {
                        const QColor expected = c.paintColor(mesh.colorAt(r, col, u, v));
                        const auto mix = [u, v](qreal x, qreal y, qreal z, qreal w) { return (1-v)*((1-u)*x+u*y)+v*((1-u)*z+u*w); };
                        close &= std::abs(mix(a.redF(),b.redF(),d.redF(),e.redF())-expected.redF()) <= 1./255
                              && std::abs(mix(a.greenF(),b.greenF(),d.greenF(),e.greenF())-expected.greenF()) <= 1./255
                              && std::abs(mix(a.blueF(),b.blueF(),d.blueF(),e.blueF())-expected.blueF()) <= 1./255;
                    }
                    if (!close) { rows.insert(r); cols.insert(col); }
                }
                if (rows.isEmpty() || qint64(mesh.rows + rows.size()) * (mesh.cols + cols.size()) > 4096) break;
                for (int col = mesh.cols - 1; col >= 0; --col) if (cols.contains(col)) mesh.splitColumn(col, .5);
                for (int r = mesh.rows - 1; r >= 0; --r) if (rows.contains(r)) mesh.splitRow(r, .5);
            }
        }
        const qreal alpha = mesh.corners.first().color.alphaF();
        bool uniform = true;
        for (const auto &corner : mesh.corners) uniform &= std::abs(corner.color.alphaF() - alpha) < 1e-5;
        std::string opacityMask;
        if (process && !uniform) {
            // A matching vector gray shading supplies coverage independently
            // of the four process channels, including through transformations.
            auto coverage=mesh;
            for (auto &corner:coverage.corners) {
                const auto a=corner.color.alphaF();corner.color=QColor::fromRgbF(a,a,a);
            }
            PressPainter mask(c,size);mask.gray=true;mask.s.transform=s.transform;
            mask.fillPathWithMesh(path,coverage,meshToLocal);
            auto definition=O::newDictionary();
            definition.replaceKey("/S",O::newName("/Luminosity"));
            definition.replaceKey("/G",formFor(mask,O::newName("/DeviceGray")));
            definition.replaceKey("/BC",array({0}));
            auto gs=O::newDictionary();gs.replaceKey("/SMask",definition);
            opacityMask=use("/ExtGState",c.resource("/ExtGState",c.pdf.makeIndirectObject(gs)))+" gs\n";
        }
        output += "q\n" + opacityMask + matrix(s.transform);
        if (!uniform && !process) {
            // PDF shadings carry no opacity of their own: this mesh becomes pixels under the shape's clip.
            output += pathOps(path) + (path.fillRule() == Qt::OddEvenFill ? "W* n\n" : "W n\n");
            const QRect box = s.transform.mapRect(path.boundingRect()).adjusted(-1, -1, 1, 1).intersected(QRectF(QPointF(), size)).toAlignedRect();
            if (!box.isEmpty()) {
                if (qint64(box.width()) * box.height() > 32 * 1024 * 1024) throw std::runtime_error("A gradient mesh exceeds the 32 megapixel limit. Lower Raster dpi.");
                QImage pixels(box.size(), OmaColor::PaintFormat); pixels.fill(Qt::transparent);
                mesh.render(pixels, meshToLocal * s.transform * QTransform::fromTranslate(-box.x(), -box.y()));
                bool invertible = false; const QTransform back = s.transform.inverted(&invertible);
                if (invertible) { const QTransform before = s.transform; s.transform = QTransform(); output += matrix(back); compositeImage(QRectF(box), pixels); s.transform = before; }
            }
            output += "Q\n";
            return;
        }
        QRectF bounds = mesh.bounds().adjusted(-1, -1, 1, 1);
        const int components = gray ? 1 : !inkFields.isEmpty() ? inkFields.size() : process ? 4 : 3;
        std::string data;
        const bool tensor=!mesh.tensorInteriors.isEmpty();
        data.reserve(size_t(mesh.rows) * mesh.cols * (1 + (tensor?16:12) * 8 + 4 * components * 2));
        const auto coordinate = [&](qreal v, qreal low, qreal span) {
            const auto x = quint32(std::llround(std::clamp<qreal>((v - low) / span, 0, 1) * 4294967295.0));
            for (int shift = 24; shift >= 0; shift -= 8) data += char((x >> shift) & 255);
        };
        const auto point = [&](const QPointF &p) { coordinate(p.x(), bounds.left(), bounds.width()); coordinate(p.y(), bounds.top(), bounds.height()); };
        const auto sample = [&](qreal v) { const int x = int(std::lround(std::clamp<qreal>(v, 0, 1) * 65535)); data += char(x >> 8); data += char(x & 255); };
        const auto color = [&](int r, int col) {
            const auto &linear=mesh.corner(r,col).color;
            if (gray) { sample(luminance(linear)); return; }
            if(!inkFields.isEmpty()){for(const auto &field:inkFields)sample(field.corner(r,col).color.redF());return;}
            if (process) { sample(linear.redF());sample(linear.greenF());sample(linear.blueF());sample(black.corner(r,col).color.redF());return; }
            const QColor k = c.paintColor(linear); sample(k.redF()); sample(k.greenF()); sample(k.blueF());
        };
        for (int r = 0; r < mesh.rows; ++r) for (int col = 0; col < mesh.cols; ++col) {
            if (!col) ReadBudget::checkpoint();
            QPointF top[4], right[4], bottom[4], left[4];
            mesh.hEdgePoints(r, col, top); mesh.vEdgePoints(r, col + 1, right); mesh.hEdgePoints(r + 1, col, bottom); mesh.vEdgePoints(r, col, left);
            data += char(0);   // a patch of its own: no edge shared with the one before
            // Around the boundary from the top-left corner: top, right, bottom reversed, left reversed.
            for (const QPointF &p : {top[0], top[1], top[2], top[3], right[1], right[2], right[3], bottom[2], bottom[1], bottom[0], left[2], left[1]}) point(p);
            if(tensor) {
                const auto net=mesh.tensorPatch(r,col);
                for(int index:{5,6,10,9})point(net[index]);
            }
            color(r,col); color(r,col+1); color(r+1,col+1); color(r+1,col);
        }
        auto shade = c.pdf.newStream(data);
        auto d = shade.getDict();
        d.replaceKey("/ShadingType", O::newInteger(tensor?7:6));
        d.replaceKey("/ColorSpace", gray ? O::newName("/DeviceGray") : !inkFields.isEmpty() ? c.resources.getKey("/ColorSpace").getKey(inkSpace) : process ? (c.exportColors ? c.processSpace : O::newName("/DeviceCMYK")) : c.paintSpace);
        d.replaceKey("/BitsPerCoordinate", O::newInteger(32)); d.replaceKey("/BitsPerComponent", O::newInteger(16)); d.replaceKey("/BitsPerFlag", O::newInteger(8));
        auto decode = O::newArray();
        for (qreal v : {bounds.left(), bounds.right(), bounds.top(), bounds.bottom()}) decode.appendItem(O::newReal(num(v)));
        for (int i = 0; i < components; ++i) { decode.appendItem(O::newInteger(0)); decode.appendItem(O::newInteger(1)); }
        d.replaceKey("/Decode", decode);
        output += state(s.opacity * (uniform ? alpha : 1), process && s.paint.overprint, s.blend,s.paint.overprintMode) + " gs\n" + pathOps(path) + (path.fillRule() == Qt::OddEvenFill ? "W* n\n" : "W n\n")
                  + matrix(meshToLocal) + use("/Shading", c.resource("/Shading", shade)) + " sh\nQ\n";
    }
    // ── text as text ───────────────────────────────────────────────────────
    // Not inside a soft mask (luminance, not glyphs) or a pattern tile (its own
    // space), and not without end: past the budget, plain outlines.
    int lastTextRun = -1;
    size_t textEnd = 0;
    qreal textOpacity = 1;
    QPainter::CompositionMode textBlend = QPainter::CompositionMode_SourceOver;
    bool drawsText() const override { return c.composite && c.embedText && !gray && !sinkOutput && c.textRuns.size() < 20000; }
    void drawGlyphRun(const QGlyphRun &run, const QPointF &origin, const QColor &color, const QStringList &spelled) override {
        if (run.isEmpty()) return;
        const QTransform toDevice = s.transform * QTransform(1, 0, 0, -1, 0, size.height());
        // A run wholly off the page draws nothing, and must not bring its font along.
        if (!toDevice.mapRect(glyphRunInk(run).translated(origin)).intersects(QRectF(QPointF(0, 0), size))) return;
        Context::TextRun text{run, origin, toDevice, c.paintColor(color), size / c.pixelsPerPoint, O::newNull(), glyphRunActualText(run, spelled)};
        text.color.setAlphaF(1);
        const qreal opacity = s.opacity * color.alphaF();
        // Consecutive styled spans share a form and Qt page. A form per font
        // run creates a hard text-object boundary in both Adobe and our reader.
        // Any intervening paint/save/clip or opacity change ends the batch.
        const bool append = lastTextRun >= 0 && lastTextRun == c.textRuns.size()-1 && output.size() == textEnd
                            && opacity == textOpacity && s.blend == textBlend;
        if (append) {
            text.group = c.textRuns.last().group;
            text.placeholder = c.textRuns.last().placeholder;
        } else {
            text.group = c.textRuns.size();
            text.placeholder = c.pdf.makeIndirectObject(O::newNull());
            auto forms = c.resources.getKey("/XObject");
            if (!forms.isDictionary()) { forms = O::newDictionary(); c.resources.replaceKey("/XObject", forms); }
            const std::string name = "/OV" + std::to_string(++c.serial);
            forms.replaceKey(name, text.placeholder);
            // Qt's page is in points; the stream around it is in device pixels.
            output += "q\n" + state(opacity, false, s.blend) + " gs\n" + num(c.pixelsPerPoint) + " 0 0 " + num(c.pixelsPerPoint) + " 0 0 cm\n" + use("/XObject", name) + " Do\nQ\n";
        }
        lastTextRun = c.textRuns.size(); textEnd = output.size(); textOpacity = opacity; textBlend = s.blend;
        c.textRuns.append(text);
    }
    // ── tiles as tiling patterns ───────────────────────────────────────────
    class TileSurface final : public PaintSurface {
    public:
        Context &c; QSize pixels; bool gray; std::array<float, 3> weights; bool aa, smooth;
        std::string output; std::map<std::string, std::set<std::string>> used;
        TileSurface(Context &context, QSize size, const PressPainter &from) : c(context), pixels(size), gray(from.gray), weights(from.weights), aa(from.s.aa), smooth(from.s.smooth) {}
        std::unique_ptr<Painter> painter() override {
            auto p = std::make_unique<PressPainter>(c, QSizeF(pixels));
            p->gray = gray; p->weights = weights; p->s.aa = aa; p->s.smooth = smooth; p->sinkOutput = &output; p->sinkUsed = &used;
            return p;
        }
        void applyEffect(const Effect &, qreal) override { throw std::runtime_error("A pattern tile takes no raster effect of its own."); }
        void transferSrgb(bool) override { throw std::runtime_error("A vector pattern tile has no raster colour transfer."); }
        void maskToAlpha(const std::array<float, 4> &, float, const QList<qreal> &) override { throw std::runtime_error("A pattern tile is not a mask."); }
    };
    bool keepsTiles(QSize pixels) const override { return c.composite && !pixels.isEmpty(); }
    std::unique_ptr<PaintSurface> makeTileSurface(QSize pixels) const override {
        if (!c.composite) return Painter::makeTileSurface(pixels);
        return std::make_unique<TileSurface>(c, pixels, *this);
    }
    QBrush cachedTile(const QString &key) override {
        const auto it = c.tiles.constFind(key);
        return it == c.tiles.constEnd() ? QBrush() : QBrush(it->token);
    }
    QBrush cacheTile(const QString &key, const PaintSurface &surface) override {
        const auto *tile = dynamic_cast<const TileSurface *>(&surface);
        if (!c.composite || !tile) return {};
        auto resources = O::newDictionary();
        for (const auto &[group, names] : tile->used) {
            auto map = O::newDictionary();
            for (const auto &name : names) map.replaceKey(name, c.resources.getKey(group).getKey(name));
            resources.replaceKey(group, map);
        }
        if (!resources.hasKey("/ColorSpace")) resources.replaceKey("/ColorSpace", O::newDictionary());
        resources.getKey("/ColorSpace").replaceKey("/DefaultRGB", c.paintSpace);
        auto form = c.pdf.newStream(tile->output);
        auto d = form.getDict();
        d.replaceKey("/Type", O::newName("/XObject")); d.replaceKey("/Subtype", O::newName("/Form"));
        d.replaceKey("/BBox", array({0, 0, qreal(tile->pixels.width()), qreal(tile->pixels.height())}));
        d.replaceKey("/Resources", resources);
        Context::Tile kept{c.resource("/XObject", form), tile->pixels, QImage(1, 1, QImage::Format_ARGB32_Premultiplied)};
        kept.token.fill(Qt::transparent);
        c.tileTokens.insert(kept.token.cacheKey(), key);
        return QBrush(c.tiles.insert(key, kept)->token);
    }
    // Fills, or strokes with `pen`, in a tiling pattern that repeats the kept
    // tile. A pattern's matrix maps to the default space of the stream it is
    // used in, whatever the current matrix: points for the page itself, device
    // pixels for every form, which is where the page's leading scale goes.
    void patternPaint(const QPainterPath &path, const QBrush &brush, const QPen *pen, const QList<bool> &closedContours = {}) {
        const Context::Tile &tile = c.tiles[c.tileTokens.value(brush.textureImage().cacheKey())];
        auto pattern = c.pdf.newStream(tile.form + " Do\n");
        auto d = pattern.getDict();
        d.replaceKey("/Type", O::newName("/Pattern")); d.replaceKey("/PatternType", O::newInteger(1)); d.replaceKey("/PaintType", O::newInteger(1));
        d.replaceKey("/TilingType", O::newInteger(1));
        d.replaceKey("/BBox", array({0, 0, qreal(tile.pixels.width()), qreal(tile.pixels.height())}));
        d.replaceKey("/XStep", O::newReal(num(tile.pixels.width()))); d.replaceKey("/YStep", O::newReal(num(tile.pixels.height())));
        auto forms = O::newDictionary(); forms.replaceKey(tile.form, c.resources.getKey("/XObject").getKey(tile.form));
        auto resources = O::newDictionary(); resources.replaceKey("/XObject", forms);
        d.replaceKey("/Resources", resources);
        QTransform m = brush.transform() * s.transform;
        if (root) m = m * QTransform::fromScale(1 / c.pixelsPerPoint, 1 / c.pixelsPerPoint);
        d.replaceKey("/Matrix", array({m.m11(), m.m12(), m.m21(), m.m22(), m.dx(), m.dy()}));
        const std::string name = use("/Pattern", c.resource("/Pattern", pattern));
        output += "q\n" + matrix(s.transform) + state(s.opacity, false, s.blend) + " gs\n";
        if (pen) output += "/Pattern CS " + name + " SCN\n" + strokeState(*pen) + pathOps(path,closedContours) + "S\nQ\n";
        else output += "/Pattern cs " + name + " scn\n" + pathOps(path) + (path.fillRule() == Qt::OddEvenFill ? "f*\n" : "f\n") + "Q\n";
    }
    // ── gradients whose stops fade ─────────────────────────────────────────
    // PDF shadings carry no opacity, but a soft mask can: the gradient's colours
    // fill the shape opaquely under a luminosity mask shaded with its alphas,
    // which is also how Illustrator stores the same thing.
    static bool fadingGradient(const QBrush &brush) {
        const QGradient *g = brush.gradient();
        if (!g || g->spread() != QGradient::PadSpread || (g->type() != QGradient::LinearGradient && g->type() != QGradient::RadialGradient)) return false;
        const auto stops = g->stops();
        bool fades = false;
        for (int i = 0; i < stops.size(); ++i) {
            fades |= std::abs(stops[i].second.alphaF() - stops[0].second.alphaF()) > 1e-5;
            if (i && stops[i].first <= stops[i - 1].first) return false;
        }
        return fades;
    }
    void sourceGradientFill(const QPainterPath &path, const QBrush &brush, const PdfDeviceN::PaintData &data) {
        const auto *gradient=brush.gradient();
        if (!gradient || gradient->spread()!=QGradient::PadSpread ||
            (gradient->type()!=QGradient::LinearGradient && gradient->type()!=QGradient::RadialGradient))
            throw std::runtime_error("Source ink gradients require linear/radial Pad geometry.");
        auto authored=sourceGradientRecipe(s.paint,c.sourceColors).stops;
        if (authored.size()<2)
            throw std::runtime_error("The source ink gradient no longer matches its authored stops.");
        std::stable_sort(authored.begin(),authored.end(),[](const auto &a,const auto &b){return a.offset<b.offset;});
        auto ink=data;ink.samples.clear();
        QGradientStops colours,coverage;
        bool fades=false;
        const double first=authored.first().color.alphaF();
        const auto sample=[&](const PdfBlend::SourceInkStop &a,const PdfBlend::SourceInkStop &b,double t) {
            const double at=a.offset+(b.offset-a.offset)*t;
            const double alpha=a.color.alphaF()+(b.color.alphaF()-a.color.alphaF())*t;
            fades |= std::abs(alpha-first)>1e-5;
            QColor colour=a.color;colour.setAlphaF(1);colours.append({at,colour});
            coverage.append({at,QColor::fromRgbF(alpha,alpha,alpha,1)});
            QList<double> values;
            for (int k=0;k<ink.process->channels;++k) values.append(a.process[k]+(b.process[k]-a.process[k])*t);
            for (int k=0;k<a.inks.size();++k) values.append(a.inks[k]+(b.inks[k]-a.inks[k])*t);
            ink.samples.append(values);
        };
        // Export source components, not the hundreds of display-preview stops.
        // Bounded source-linear samples avoid coarse RIP shading approximation
        // and help importers that convert ICC endpoints before interpolation.
        // A 192-stop budget leaves room under Illustrator's 256-stop ceiling.
        // Large authored gradients retain all their original stops.
        const int extraSamples=std::max(0,192-int(authored.size()));
        for (int i=0;i+1<authored.size();++i) {
            const auto &a=authored[i],&b=authored[i+1];
            const int steps=1+int(std::floor(b.offset*extraSamples))-int(std::floor(a.offset*extraSamples));
            for (int j=0;j<steps;++j) sample(a,b,double(j)/steps);
        }
        sample(authored.last(),authored.last(),0);
        const bool rgbComponents=ink.process && ink.process->channels==3;
        const bool processOnly=ink.process && ink.process->inkBases.isEmpty();
        const QByteArray descriptor=c.pressSourceSupported(ink) ? c.pressSourceDescriptor(s.paint,ink) : QByteArray();
        const bool pressRgb=!descriptor.isEmpty();
        const int sourceIntent=ink.process->intent;
        if (pressRgb) ink=c.pressSourceInk(ink);
        const QTransform at=s.transform;const Paint original=s.paint;
        const auto drawColour=[&](PressPainter &child) {
            child.sourceInk=ink;child.sourceStops=colours;child.sourceDescriptor=descriptor;
            child.setTransform(at);child.setPrintPaint(original);
            if (processOnly) { child.sourcePlane=0;child.fillPath(path,brush);return; }
            if (!rgbComponents || pressRgb) { child.fillPath(path,brush);return; }
            // RIPs and Illustrator treat RGB names in NChannel as extra spot
            // inks. Keep the RGB process shading in its original colour space,
            // then multiply independent Separation tints in that same space.
            // The group's shared mask applies opacity once, after the mixture.
            child.sourceBlendSpace=c.sourceSpace(ink).getArrayItem(2);
            child.sourcePlane=0;child.fillPath(path,brush);
            // Multiply already preserves the other channels in this isolated
            // group. Overprint would reapply the previous spot's coverage when
            // the next Separation is painted.
            child.s.blend=QPainter::CompositionMode_Multiply;child.s.paint.overprint=false;
            for (int i=0;i<ink.process->inkBases.size();++i) {
                child.sourcePlane=i+1;child.fillPath(path,brush);
            }
        };
        if (!fades && rgbComponents && !processOnly && !pressRgb) {
            PressPainter child(c,size);drawColour(child);
            const auto name=use("/XObject",c.resource("/XObject",formFor(child,child.sourceBlendSpace)));
            output+="q\n"+state(s.opacity*first,s.paint.overprint,s.blend,s.paint.overprintMode,sourceIntent)+" gs\n"+name+" Do\nQ\n";
            return;
        }
        if (!fades) {
            sourceInk=ink;sourceStops=colours;sourceDescriptor=descriptor;
            const int previousPlane=sourcePlane;if (processOnly) sourcePlane=0;
            for (auto &stop:sourceStops) stop.second.setAlphaF(first);
            fillPath(path,brush);sourceInk={};sourceStops.clear();sourceDescriptor.clear();sourcePlane=previousPlane;return;
        }
        SoftMask mask;mask.weights={1/3.f,1/3.f,1/3.f};
        sourceMask=true;
        drawMasked(mask,[&](Painter &p) {
            auto &child=static_cast<PressPainter &>(p);child.sourceStops=coverage;
            child.setTransform(at);child.fillPath(path,brush);
        },1,QPainter::CompositionMode_SourceOver,[&](Painter &p) {
            drawColour(static_cast<PressPainter &>(p));
        });
        sourceMask=false;
    }
    void fadingFill(const QPainterPath &path, const QBrush &brush) {
        QGradient colours = *brush.gradient(), alphas = *brush.gradient();
        QGradientStops opaque, coverage;
        const QGradientStops stops = brush.gradient()->stops();
        for (int i = 0; i < stops.size(); ++i) {
            QColor k = stops[i].second; const float a = k.alphaF(); k.setAlphaF(1);
            opaque.append({stops[i].first, k}); coverage.append({stops[i].first, QColor::fromRgbF(a, a, a, 1)});
            if (i + 1 == stops.size()) break;
            // The canvas mixes stops premultiplied, so between two colours of different
            // opacity the hue leans to the more opaque one. A shading mixes the colours
            // alone; in-between stops carry the lean. The alphas stay a straight ramp.
            const QColor from = stops[i].second, to = stops[i + 1].second;
            const float a0 = from.alphaF(), a1 = to.alphaF();
            if (std::abs(a0 - a1) < 1e-5f || from.rgb() == to.rgb()) continue;
            constexpr int steps = 12;
            for (int j = 1; j < steps; ++j) {
                const float t = float(j) / steps, w0 = a0 * (1 - t), w1 = a1 * t, w = w0 + w1;
                if (w <= 1e-6f) continue;
                opaque.append({stops[i].first + (stops[i + 1].first - stops[i].first) * t,
                               QColor::fromRgbF((from.redF() * w0 + to.redF() * w1) / w, (from.greenF() * w0 + to.greenF() * w1) / w, (from.blueF() * w0 + to.blueF() * w1) / w, 1)});
            }
        }
        colours.setStops(opaque); alphas.setStops(coverage);
        QBrush colourBrush(colours), alphaBrush(alphas);
        colourBrush.setTransform(brush.transform()); alphaBrush.setTransform(brush.transform());
        SoftMask soft; soft.weights = {1 / 3.f, 1 / 3.f, 1 / 3.f};   // the mask is grey: any weights read its alpha back
        const QTransform at = s.transform; const qreal opacity = s.opacity; const auto blend = s.blend;
        s.opacity = 1; s.blend = QPainter::CompositionMode_SourceOver;
        const Paint none; const Paint before = s.paint; s.paint = none;
        drawMasked(soft, [&](Painter &m) { m.setTransform(at); m.fillPath(path, alphaBrush); }, opacity, blend,
                   [&](Painter &q) { q.setTransform(at); q.fillPath(path, colourBrush); });
        s.opacity = opacity; s.blend = blend; s.paint = before;
    }
    // ── gradients that repeat or reflect ───────────────────────────────────
    // A shading only pads. Over the shape it fills, a repeating gradient is a
    // padded one with its stops laid end to end for as many turns as the shape
    // spans, so it stays a gradient. No brush back = not one this can unroll.
    static QBrush unrolledSpread(const QBrush &brush, const QPainterPath &path) {
        const QGradient *g = brush.gradient();
        if (!g || g->spread() == QGradient::PadSpread || (g->type() != QGradient::LinearGradient && g->type() != QGradient::RadialGradient)) return {};
        QGradientStops source = g->stops();
        if (source.isEmpty()) return {};
        if (source.first().first > 0) source.prepend({0, source.first().second});
        if (source.last().first < 1) source.append({1, source.last().second});
        for (int i = 1; i < source.size(); ++i) if (source[i].first <= source[i - 1].first) return {};
        bool invertible = false; const QTransform toBrush = brush.transform().inverted(&invertible);
        if (!invertible) return {};
        const QRectF box = path.boundingRect();
        const QPointF corners[] = {toBrush.map(box.topLeft()), toBrush.map(box.topRight()), toBrush.map(box.bottomLeft()), toBrush.map(box.bottomRight())};
        int first = 0, last = 1;
        std::unique_ptr<QGradient> padded;
        if (g->type() == QGradient::LinearGradient) {
            const auto *l = static_cast<const QLinearGradient *>(g);
            const QPointF d = l->finalStop() - l->start(); const qreal dd = d.x() * d.x() + d.y() * d.y();
            if (dd <= 0) return {};
            qreal low = 0, high = 0;
            for (int i = 0; i < 4; ++i) { const qreal t = QPointF::dotProduct(corners[i] - l->start(), d) / dd; low = i ? std::min(low, t) : t; high = i ? std::max(high, t) : t; }
            if (!std::isfinite(low) || !std::isfinite(high) || high - low > 64) return {};
            first = int(std::floor(low)); last = std::max(first + 1, int(std::ceil(high)));
            padded = std::make_unique<QLinearGradient>(l->start() + d * first, l->start() + d * last);
        } else {
            const auto *r = static_cast<const QRadialGradient *>(g);
            if (r->focalPoint() != r->center() || r->focalRadius() > 0 || r->radius() <= 0) return {};
            qreal far = 0; for (const QPointF &corner : corners) far = std::max(far, QLineF(r->center(), corner).length());
            if (!std::isfinite(far) || far / r->radius() > 64) return {};
            last = std::max(1, int(std::ceil(far / r->radius())));
            padded = std::make_unique<QRadialGradient>(r->center(), r->radius() * last);
        }
        const int turns = last - first;
        QGradientStops stops;
        for (int turn = 0; turn < turns; ++turn) {
            const bool back = g->spread() == QGradient::ReflectSpread && ((first + turn) % 2 != 0);
            for (int i = 0; i < source.size(); ++i) {
                const auto &stop = source[back ? source.size() - 1 - i : i];
                // A repeat jumps back to the first colour: each turn ends a hair early to leave room for the jump.
                const qreal at = (turn + (back ? 1 - stop.first : stop.first) * (1 - 1e-4)) / turns;
                if (!stops.isEmpty() && at <= stops.last().first + 1e-9) { if (stops.last().second == stop.second) continue; return {}; }
                stops.append({at, stop.second});
            }
        }
        if (stops.last().first < 1) stops.append({1, stops.last().second});
        padded->setStops(stops); padded->setSpread(QGradient::PadSpread);
        QBrush out(*padded); out.setTransform(brush.transform());
        return out;
    }
    // What PDF paints as vector artwork here: a solid colour, or a pad-spread
    // linear or radial gradient whose stops share one opacity.
    static bool vectorBrush(const QBrush &brush) {
        if (brush.style() == Qt::SolidPattern) return true;
        const QGradient *g = brush.gradient();
        if (!g || g->spread() != QGradient::PadSpread || (g->type() != QGradient::LinearGradient && g->type() != QGradient::RadialGradient)) return false;
        const auto stops = g->stops();
        for (int i = 0; i < stops.size(); ++i) {
            if (std::abs(stops[i].second.alphaF() - stops[0].second.alphaF()) > 1e-5) return false;
            if (i && stops[i].first <= stops[i - 1].first) return false;
        }
        return true;
    }
    // Everything else (pattern, mesh and freeform textures, conical or
    // repeating gradients, fading stops) becomes pixels for this one shape.
    void rasterFill(const QPainterPath &path, const QBrush &brush) {
        const QRect box = s.transform.mapRect(path.boundingRect()).adjusted(-1, -1, 1, 1).intersected(QRectF(QPointF(), size)).toAlignedRect();
        if (box.isEmpty()) return;
        if (qint64(box.width()) * box.height() > 32 * 1024 * 1024) throw std::runtime_error("A textured shape exceeds the 32 megapixel limit. Lower Raster dpi.");
        QImage pixels(box.size(), OmaColor::PaintFormat);
        if (pixels.isNull()) throw std::runtime_error("Cannot allocate artwork image pixels.");
        pixels.fill(Qt::transparent);
        { const auto q = layer(pixels); q->setTransform(s.transform * QTransform::fromTranslate(-box.x(), -box.y())); q->fillPath(path, brush); }
        const QTransform before = s.transform; s.transform = QTransform();
        compositeImage(QRectF(box), pixels);
        s.transform = before;
    }
    void setAntialias(bool on) override { s.aa = on; }
    bool antialias() const override { return s.aa; }
    void setSmoothImages(bool on) override { s.smooth = on; }
    bool smoothImages() const override { return s.smooth; }
    QSizeF deviceSize() const override { return size; }
    qreal devicePixelRatio() const override { return 1; }
    std::unique_ptr<Painter> layer(QImage &target) const override {
        // The engine the application's own exports rasterize with.
        if (c.composite) { auto p = SceneRenderer::makePainter(target, SceneRenderer::defaultEngine()); p->setAntialias(s.aa); p->setSmoothImages(s.smooth); return p; }
        throw std::runtime_error("Rasterized pattern content cannot retain named inks. Convert it to ordinary vector "
                                 "artwork before print export.");
    }
    void blur(QImage &image, qreal sigma) const override {
        if (c.composite) { Effects::gaussianBlur(image, sigma); return; }
        throw std::runtime_error("Raster effects cannot retain named inks in this print path.");
    }
};
} // namespace

QByteArray PrintPdf::fontPostScriptName(const QRawFont &font) { return postScriptName(font); }


bool PrintPdf::hasSourceGradients(const Document &doc, bool layers) {
    const PdfBlend::Colors colors(doc.defsXml);bool found=false;
    visit(doc,[&](const Node *node) {
        for (const Paint *paint:paints(node->style))
            if (!found) found=PdfBlend::gradientInkData(*paint,colors).valid();
    },layers);
    return found;
}
bool PrintPdf::needed(const Document &doc, bool layers) {
    bool found = hasSourceGradients(doc,layers);
    // Imported RGB overprint paints replace all process components. They
    // must not, on their own, convert an RGB copy into a CMYK press job.
    // Named inks, process CMYK and newly authored overprint still use the
    // ink-preserving writer. Only verified current RGB samples qualify.
    std::unique_ptr<PdfBlend::Colors> sourceColors;
    const auto pressOverprint = [&](const Paint &paint) {
        if (!paint.overprint) return false;
        if (!paint.global.isEmpty() || paint.pdfSource.isEmpty() || paint.pdfSource.size() > 8 * 1024 * 1024) return true;
        const auto bytes = QByteArray::fromBase64Encoding(paint.pdfSource.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
        if (!bytes) return true;
        const auto data = QJsonDocument::fromJson(bytes.decoded).object();
        if (data.value("v").toDouble(-1) != 1 || data.contains("spot") || data.contains("deviceN") || data.contains("tints")) return true;
        const QString space = data.value("space").toString();
        if (!sourceColors) sourceColors = std::make_unique<PdfBlend::Colors>(doc.defsXml);
        if (!sourceColors->hasSpace(space) || sourceColors->channels(space) != 3) return true;
        QList<QColor> previews;
        if (paint.kind == Paint::Color) previews.append(paint.inkColor());
        else if (paint.isGradient()) for (const auto &stop : paint.stops) previews.append(stop.color);
        else if (paint.isMesh()) for (const auto &corner : paint.mesh.colorSource().corners) previews.append(corner.color);
        else if (paint.isFreeform()) for (const auto &point : paint.freeform.points) previews.append(point.color);
        const auto samples = data.value("samples").toArray();
        if (previews.isEmpty() || previews.size() > 4096 || samples.size() != previews.size()) return true;
        for (qsizetype i = 0; i < previews.size(); ++i) {
            const auto row = samples[i].toArray();
            const QColor saved(row.isEmpty() ? QString() : row[0].toString());
            if (row.size() != 5 || !saved.isValid() || saved.rgb() != previews[i].rgb()) return true;
            for (int channel = 1; channel <= 4; ++channel) {
                const double value = row[channel].toDouble(NAN);
                if (!std::isfinite(value) || value < 0 || value > 1 || (channel == 4 && value != 0)) return true;
            }
        }
        return false;
    };

    visit(doc, [&](const Node *n) {
        found|=PdfDeviceN::image(n).valid();
        if (!found && n->type == NodeType::Image && n->extraAttrs.contains("omavector:pdf-image-source")) {
            const int ink = doc.globalColorIndex(separationImage(n, {}, true).names.value(0));
            found |= ink >= 0 && doc.globalColors[ink].spot;
        }
        for (const Paint *p : paints(n->style)) {
            const int i = doc.globalColorIndex(p->global);
            QString spot; QList<double> tints;
            const int separation = separationTints(*p, &spot, &tints) ? doc.globalColorIndex(spot) : -1;
            found |= PdfDeviceN::paint(*p).valid() || pressOverprint(*p) || (p->kind == Paint::Color && i >= 0 && doc.globalColors[i].spot)
                || (separation >= 0 && doc.globalColors[separation].spot);
        }
        for (const auto &o : n->overrides)
            for (const auto *p : {o.fill ? &*o.fill : nullptr, o.stroke ? &*o.stroke : nullptr})
                if (p) {
                    const int i = doc.globalColorIndex(p->global);
                    found |= PdfDeviceN::paint(*p).valid() || pressOverprint(*p) || (i >= 0 && doc.globalColors[i].spot);
                }
    },layers);
    return found;
}
QStringList PrintPdf::preflight(const Document &doc,const QByteArray &documentProfile, bool layers) {
    QStringList errors;
    const auto profile=documentProfile.isEmpty() ? PrintColor::profileBytes() : documentProfile;
    const QString target=PdfBlend::profileId(profile);
    const PdfBlend::Colors colors(doc.defsXml+PdfBlend::profileDefinition(profile));
    const int targetChannels=colors.hasSpace(target) ? colors.channels(target) : 0;
    const auto matchesTarget=[&](const QString &space) {
        return (targetChannels==4 && space=="cmyk") || ((targetChannels==3 || targetChannels==4) && space==target)
            || (targetChannels==3 && PdfBlend::sameRgbSpace(space,target,doc.defsXml+PdfBlend::profileDefinition(profile)));
    };
    for (const auto &g : doc.globalColors)
        if (g.spot &&
            (g.name == QLatin1String("All") || g.name == QLatin1String("None") || g.name.toUtf8().size() > 127))
            errors << QStringLiteral("Spot names must fit 127 UTF-8 bytes and cannot be All or None.");
    // Raster storage does not imply transparency: an opaque imported image
    // can carry exact process inks through an RGB page without compositing.
    QHash<const Node *,bool> blendCache;
    std::function<bool(const Node *)> blends;
    const auto transparentPaint=[&](const Paint &paint) {
        if (paint.kind==Paint::None) return false;
        if (paint.opacity<1 || (paint.kind==Paint::Color && paint.inkColor().alphaF()<1)) return true;
        for (const auto &stop:paint.stops) if (stop.color.alphaF()<1) return true;
        for (const auto &corner:paint.mesh.corners) if (corner.color.alphaF()<1) return true;
        for (const auto &point:paint.freeform.points) if (point.color.alphaF()<1) return true;
        if (paint.isPattern()) { const auto pattern=doc.patterns.constFind(paint.ref); if (pattern!=doc.patterns.cend() && blends(pattern->content.get())) return true; }
        return false;
    };
    blends=[&](const Node *node) {
        if (!node || (!node->visible && !(layers && node->type==NodeType::Layer))) return false;
        if (blendCache.contains(node)) return blendCache.value(node);
        blendCache.insert(node,true); // a malformed cyclic reference is not a proof of opacity
        const auto &style=node->style;
        if (style.opacity<1 || !style.blend.isEmpty() || !node->maskRef.isEmpty() || SvgFilters::forNode(node).active()
            || Effects::anyRaster(style.effects) || Effects::anyRaster(style.fillEffects) || Effects::anyRaster(style.strokeEffects)) return true;
        for (const Paint *paint:paints(style)) if (transparentPaint(*paint)) return true;
        for (const auto &extra:style.extras) if (extra.enabled && (!extra.blend.isEmpty() || Effects::anyRaster(extra.effects))) return true;
        for (const auto &override:node->overrides) if ((override.fill && transparentPaint(*override.fill)) || (override.stroke && transparentPaint(*override.stroke))) return true;
        if (node->type==NodeType::Image) {
            const QImage image=SceneRenderer::imageFor(node->href,doc.resourceBaseDir(),QStringLiteral("sRGB"));
            if (image.isNull()) return true;
            if (image.hasAlphaChannel()) for (int y=0; y<image.height(); ++y) {
                if (!(y%128)) ReadBudget::checkpoint();
                for (int x=0; x<image.width(); ++x) if (image.pixelColor(x,y).alphaF()<1) return true;
            }
        }
        if (node->type==NodeType::Text) for (const auto &piece:node->textLayout().pieces) if (piece.color.isValid() && piece.color.alphaF()<1) return true;
        if (node->type==NodeType::Use && blends(doc.useTarget(node))) return true;
        if (node->brush.isValid() && blends(doc.symbols.value(node->brush.symbol).content.get())) return true;
        for (const auto &child:node->children) if (blends(child.get())) return true;
        blendCache.insert(node,false); return false;
    };
    visit(doc, [&](const Node *n) {
        const bool processRaster = processRasterCandidate(doc, n) || spotRasterCandidate(doc, n) || inkRasterCandidate(doc,n);
        if (!processRaster && (SvgFilters::forNode(n).active() || (!n->maskRef.isEmpty()&&!scalarVectorMask(doc,n)) || Effects::anyRaster(n->style.effects) || Effects::anyRaster(n->style.fillEffects) ||
            Effects::anyRaster(n->style.strokeEffects)))
            errors << QStringLiteral("%1: masks and raster effects need conversion before print separations.")
                          .arg(n->displayName());
        const QString group=n->extraAttrs.value("omavector:pdf-group",n->extraAttrs.value("omavector:pdf-context"));
        const auto meta=group.size()<=4096?QJsonDocument::fromJson(QByteArray::fromBase64(group.toLatin1())).object():QJsonObject();
        // A group's own blending space only matters to transparency inside it:
        // an imported page of opaque DeviceCMYK paint prints as it is.
        const auto blendsInside=[&]{if(!n->isContainer())return blends(n);for(const auto &child:n->children)if(blends(child.get()))return true;return false;};
        // Knockout only changes objects that blend or overprint: opaque
        // ordinary paint replaces what lies below it either way.
        const auto overprintsInside=[&] {
            QSet<const Node *> seen;std::vector<const Node *> pending{n};
            while(!pending.empty()) {
                const Node *node=pending.back();pending.pop_back();
                if(!node || seen.contains(node))continue;seen.insert(node);
                for(const Paint *paint:paints(node->style))if(paint->kind!=Paint::None && paint->overprint)return true;
                for(const auto &override:node->overrides)if((override.fill && override.fill->overprint) || (override.stroke && override.stroke->overprint))return true;
                for(const auto &child:node->children)pending.push_back(child.get());
                if(node->type==NodeType::Use)pending.push_back(doc.useTarget(node));
                if(node->brush.isValid())pending.push_back(doc.symbols.value(node->brush.symbol).content.get());
            }
            return false;
        };
        // The SVG root marker selects its canvas colour space. Like a native
        // RGB document, it may still print using the document's named inks.
        const bool svgPage = n == doc.root() && n->extraAttrs.value("omavector:svg-page") == QLatin1String("1");
        if(!svgPage && ((meta.value("knockout").toBool() && (blendsInside() || overprintsInside())) || (!meta.isEmpty()&&!meta.value("isolated").toBool()&&(n->style.opacity<1||!n->style.blend.isEmpty())) ||
           (meta.value("isolated").toBool()&&!meta.value("space").toString().isEmpty()&&
            !matchesTarget(meta.value("space").toString())&&blendsInside())))
            errors << QStringLiteral("%1: this imported transparency group needs conversion before print separations.").arg(n->displayName());
        for (const auto &e : n->style.extras)
            if (!processRaster && e.enabled && Effects::anyRaster(e.effects))
                errors << QStringLiteral("%1: appearance raster effects need conversion before print separations.")
                              .arg(n->displayName());
        for (const Paint *p : paints(n->style))
            if (!processRaster && p->kind != Paint::None && p->kind != Paint::Color && !p->isGradient() && !p->isMesh())
                errors << QStringLiteral("%1: textured paints need conversion before print separations.")
                              .arg(n->displayName());
    },layers);
    errors.removeDuplicates();
    return errors;
}

bool PrintPdf::hasProcessRaster(const Document &doc, bool layers) {
    bool found = false;
    visit(doc, [&](const Node *n) { if (!found) found = processRasterCandidate(doc, n); },layers);
    return found;
}
bool PrintPdf::hasSpotRaster(const Document &doc, bool layers) {
    bool found = false;
    visit(doc, [&](const Node *n) { if (!found) found = spotRasterCandidate(doc,n) || inkRasterCandidate(doc,n); },layers);
    return found;
}

bool PrintPdf::write(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &backgrounds,
                     const QString &path, const Exporter::PdfOptions &options, QString *error) {
    return writePages(doc, pages, backgrounds, path, options, false, error);
}
bool PrintPdf::writeComposite(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &backgrounds,
                              const QString &path, const Exporter::PdfOptions &options, QString *error) {
    return writePages(doc, pages, backgrounds, path, options, true, error);
}
bool PrintPdf::writePages(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &backgrounds,
                          const QString &path, const Exporter::PdfOptions &options, bool composite, QString *error) {
    return writePagesWithInks(doc,pages,backgrounds,path,options,composite,error,false);
}
bool PrintPdf::unprofiledCmykCopySupported(const Document &doc, bool layers) {
    if (!preflight(doc,{},layers).isEmpty()) return false;
    bool supported=true, hasPaint=false, hasCmykGroup=false;
    const auto definitions=PdfDeviceN::definitions(doc.defsXml);
    visit(doc,[&](const Node *node) {
        const auto &style=node->style;
        if (node->brush.isValid() || !node->overrides.isEmpty() || node->tintAmount>0 || !node->maskRef.isEmpty()
            || style.opacity<1 || !style.blend.isEmpty() || SvgFilters::forNode(node).active()
            || !style.effects.isEmpty() || !style.fillEffects.isEmpty() || !style.strokeEffects.isEmpty()) supported=false;
        const auto encoded=node->extraAttrs.value("omavector:pdf-group",node->extraAttrs.value("omavector:pdf-context"));
        if (!encoded.isEmpty()) {
            const auto group=retainedSource(encoded,4096);
            const auto space=group.value("space").toString();
            if (group.isEmpty() || (!space.isEmpty() && space!="cmyk")) supported=false;
            hasCmykGroup |= space=="cmyk";
        }
        // Container defaults are inherited styles, not painted backgrounds.
        // A styled container appearance or instance needs a separate proof
        // that every generated paint keeps its original ink samples.
        if (node->isContainer()) { if (!style.extras.isEmpty()) supported=false; return; }
        if (node->type!=NodeType::Rect && node->type!=NodeType::Ellipse && node->type!=NodeType::Path && node->type!=NodeType::Line) {
            supported=false; return;
        }
        for (const auto &extra:style.extras)
            if (extra.enabled && (!extra.effects.isEmpty() || !extra.blend.isEmpty())) supported=false;
        for (const Paint *paint:paints(style)) {
            if (paint->kind==Paint::None) continue;
            const auto data=PdfDeviceN::paint(*paint);
            if (!data.valid() || !definitions.contains(data.definition) || paint->opacity<1) { supported=false; continue; }
            hasPaint=true;
            if (paint->kind==Paint::Color) { if (paint->inkColor().alphaF()<1) supported=false; }
            else if (paint->isGradient()) {
                if (paint->spread!=Paint::Pad || paint->stops.size()<2) supported=false;
                for (int i=0;i<paint->stops.size();++i) {
                    const auto &stop=paint->stops[i];
                    if (stop.color.alphaF()<1 || !std::isfinite(stop.offset) || stop.offset<0 || stop.offset>1
                        || (i && stop.offset<=paint->stops[i-1].offset)) supported=false;
                }
            } else supported=false;
        }
    },layers);
    return supported && hasPaint && hasCmykGroup;
}
QByteArray PrintPdf::nativeRgbProfile(const Document &doc,bool layers) {
    // A mixed paint's ICC is not automatically the page's blend condition.
    // Adopt only an explicit retained whole-page RGB profile here.
    const PdfBlend::Colors colors(doc.defsXml);
    for (const Node *node=doc.root();node;node=node->childCount()==1 ? node->child(0) : nullptr) {
        if (node->extraAttrs.value("omavector:pdf-page")!="1") continue;
        const auto encoded=node->extraAttrs.value("omavector:pdf-group");
        if (encoded.size()>4096) continue;
        const auto group=QJsonDocument::fromJson(QByteArray::fromBase64(encoded.toLatin1())).object();
        const auto space=group.value("space").toString();
        if (space=="rgb") return QColorSpace(QColorSpace::SRgb).iccProfile();
        if (colors.hasSpace(space) && colors.channels(space)==3) return colors.profileBytes(space);
    }
    return hasSourceGradients(doc,layers) ? QByteArray() : Exporter::aiNativeRgbProfile(doc);
}
bool PrintPdf::nativeRgbSupported(const Document &doc, bool layers,const QByteArray &documentProfile) {
    const auto profile=documentProfile.isEmpty() ? nativeRgbProfile(doc,layers) : documentProfile;
    if (!profile.isEmpty() && (profile.mid(16,4)!="RGB " || !QColorSpace::fromIccProfile(profile).isValid())) return false;
    if (!preflight(doc,profile,layers).isEmpty()) return false;
    const auto target=profile.isEmpty() ? QString() : PdfBlend::profileId(profile);
    bool supported = true, hasRetained = false, retainedGroupsRgb = true;
    const auto definitions=PdfDeviceN::definitions(doc.defsXml);
    const PdfBlend::Colors sourceColors(doc.defsXml);
    QHash<QString,bool> retainedSpaces;
    const auto spotResource=[&](const PdfDeviceN::PaintData &data) {
        for (const auto &name:data.names)
            if (QStringList{"Cyan","Magenta","Yellow","Black"}.contains(name)) return false;
        if (retainedSpaces.contains(data.definition)) return retainedSpaces.value(data.definition);
        bool valid=false;
        try {
            QPDF pdf;pdf.emptyPDF();
            auto space=PdfDeviceN::restore(pdf,definitions.value(data.definition),data.names);
            const auto attrs=space.getArrayNItems()==5 ? space.getArrayItem(4) : O::newNull();
            // This path carries independent spot tints. Natural process
            // components are not handled by it.
            if (!attrs.isDictionary() || attrs.getKey("/Process").isNull()) {
                auto alternate=space.getArrayItem(2);
                // A spot's alternate colour does not select the page's
                // process space. Retain CMYK alternates on RGB pages too:
                // imposing a press output intent changes their appearance.
                valid=alternate.isNameAndEquals("/DeviceRGB") || alternate.isNameAndEquals("/DeviceCMYK");
                if (alternate.isArray() && alternate.getArrayNItems()==2) {
                    const auto family=alternate.getArrayItem(0);
                    valid=family.isNameAndEquals("/CalRGB");
                    if (family.isNameAndEquals("/ICCBased")) {
                        auto profile=alternate.getArrayItem(1);
                        if (profile.isStream() && profile.getDict().getKey("/N").isInteger()) {
                            const auto channels=profile.getDict().getKey("/N").getIntValue();
                            const auto bytes=profile.getStreamData();
                            const QByteArray profileBytes(reinterpret_cast<const char*>(bytes->getBuffer()),bytes->getSize());
                            if (channels==3)
                                valid=profileBytes.mid(16,4)=="RGB " && QColorSpace::fromIccProfile(profileBytes).isValid();
                            else if (channels==4 && profileBytes.mid(16,4)=="CMYK") {
                                const auto id=PdfBlend::profileId(profileBytes);
                                const PdfBlend::Colors colors(PdfBlend::profileDefinition(profileBytes));
                                valid=colors.hasSpace(id) && colors.channels(id)==4;
                            }
                        }
                    }
                }
            }
        } catch (const std::exception &) { valid=false; }
        retainedSpaces.insert(data.definition,valid);return valid;
    };
    const auto paint = [&](const Paint &p) {
        if (p.kind == Paint::None) return;
        const bool source=!sourceGradientRecipe(p,sourceColors).stops.isEmpty();
        const auto retained=PdfDeviceN::paint(p);
        hasRetained |= retained.valid();
        if ((p.kind != Paint::Color && !p.isGradient()) || p.opacity < 1 ||
            (retained.valid() && !spotResource(retained))) { supported = false; return; }
        if (retained.valid() && p.isGradient()) {
            if (p.spread!=Paint::Pad || p.stops.size()<2) supported=false;
            for (int i=1;i<p.stops.size();++i)
                if (p.stops[i].offset<=p.stops[i-1].offset) supported=false;
        }
        if (p.kind == Paint::Color && p.inkColor().alphaF() < 1) supported = false;
        for (const auto &stop : p.stops) if (!source && stop.color.alphaF() < 1) supported = false;
        if (source && p.spread!=Paint::Pad) supported=false;
        QString name = p.global;
        QList<double> tints;
        if (p.isGradient()) separationTints(p, &name, &tints);
        const int ink = doc.globalColorIndex(name);
        // RGB process overprint cannot stand in for CMYK component masks.
        if (p.overprint && (ink < 0 || !doc.globalColors[ink].spot)) supported = false;
    };
    visit(doc, [&](const Node *n) {
        const auto &s = n->style;
        const auto encoded=n->extraAttrs.value("omavector:pdf-group",n->extraAttrs.value("omavector:pdf-context"));
        if (!encoded.isEmpty()) {
            const auto meta=encoded.size()<=4096 ? QJsonDocument::fromJson(QByteArray::fromBase64(encoded.toLatin1())).object() : QJsonObject();
            const auto space=meta.value("space").toString();
            if (meta.isEmpty() || (!space.isEmpty() && space!="rgb" && space!=target)) retainedGroupsRgb=false;
        }
        // The RGB composite renderer can rasterize these constructs. Their
        // ink planes are not handled here: use the ordinary press path.
        if (n->type == NodeType::Image || n->type == NodeType::Text || n->brush.isValid() ||
            !n->overrides.isEmpty() || n->tintAmount > 0 || !n->maskRef.isEmpty() ||
            s.opacity < 1 || !s.blend.isEmpty() || SvgFilters::forNode(n).active() ||
            !s.effects.isEmpty() || !s.fillEffects.isEmpty() || !s.strokeEffects.isEmpty())
            supported = false;
        for (const Paint *p : paints(s)) paint(*p);
        for (const auto &extra : s.extras)
            if (extra.enabled && (!extra.effects.isEmpty() || !extra.blend.isEmpty())) supported = false;
    },layers);
    return supported && (!hasRetained || retainedGroupsRgb);
}
bool PrintPdf::writeNativeRgb(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &backgrounds,
                              const QString &path, const Exporter::PdfOptions &options, QString *error) {
    auto rgb=options;
    if (rgb.documentProfile.isEmpty()) rgb.documentProfile=nativeRgbProfile(doc,options.layers);
    if (!nativeRgbSupported(doc,options.layers,rgb.documentProfile)) {
        if (error) *error = QStringLiteral("These named inks require the press PDF writer.");
        return false;
    }
    return writePagesWithInks(doc,pages,backgrounds,path,rgb,true,error,true);
}
bool PrintPdf::writePagesWithInks(const Document &doc, const QList<QRectF> &pages, const QList<QColor> &backgrounds,
                                const QString &path, const Exporter::PdfOptions &options, bool composite, QString *error, bool rgbInks) {
    try {
        const bool layers=options.layers && !options.pdfX4;
        auto errors = rgbInks ? preflight(doc,options.documentProfile,layers) : composite ? QStringList() : preflight(doc,options.documentProfile,layers);
        if (!errors.isEmpty())
            throw std::runtime_error(errors.join('\n').toStdString());
        if (pages.isEmpty())
            throw std::runtime_error("No print pages were selected.");
        const QByteArray profile = composite ? QByteArray() : options.documentProfile.isEmpty() ? PrintColor::profileBytes() : options.documentProfile;
        if (options.pdfX4 && profile.isEmpty())
            throw std::runtime_error("PDF/X-4 needs a CMYK press ICC profile. Choose it in Colour Settings.");
        Context c(doc);
        c.composite = composite; c.rgbInks=rgbInks;
        if(!composite)visit(doc,[&](const Node *node){c.vectorMasks|=scalarVectorMask(doc,node);},layers);
        O outputProfile;
        if (!composite && !options.nativeCmykGroups && !profile.isEmpty()) {
            c.pressSourceProfile=profile;
        }
        if(!composite && !options.documentProfile.isEmpty()) {
            c.exportSpace=PdfBlend::profileId(profile);
            c.exportColors=std::make_unique<PdfBlend::Colors>(doc.defsXml+PdfBlend::profileDefinition(profile));
            if(!c.exportColors->hasSpace(c.exportSpace) || c.exportColors->channels(c.exportSpace)!=4)
                throw std::runtime_error("Invalid CMYK export profile.");
            outputProfile=c.pdf.newStream(profile.toStdString());outputProfile.getDict().replaceKey("/N",O::newInteger(4));
            outputProfile.getDict().replaceKey("/Alternate",O::newName("/DeviceCMYK"));
            c.processSpace=O::newArray({O::newName("/ICCBased"),outputProfile});
            auto spaces=O::newDictionary();spaces.replaceKey("/DefaultCMYK",c.processSpace);c.resources.replaceKey("/ColorSpace",spaces);
        }
        // The renderer works in device pixels at the raster resolution, so the
        // few objects that must become pixels do so at that resolution; the
        // page's first operator scales the lot back to points.
        const qreal k = composite ? std::clamp<qreal>(options.dpi, 36, 1200) / 72 : 1;
        if (composite) {
            c.linearSpace = OmaColor::linearSpace(doc.colorProfile); c.authoringSpace = doc.colorProfile;
            bool imported = false;
            visit(doc, [&](const Node *n) { imported |= n->extraAttrs.value("omavector:pdf-page") == QLatin1String("1"); });
            c.encoded = options.editable || imported;
            c.svgInterpolation = doc.rootAttrs.value("omavector:svg-compositing") == QLatin1String("sRGB");
            c.editorComposition = options.editable && (c.svgInterpolation || !imported || SceneRenderer::hasSvgLinearComposition(doc));
            const auto space = [&](const QString &name) {
                auto working = c.pdf.newStream(OmaColor::iccSpace(name).iccProfile().toStdString());
                working.getDict().replaceKey("/N", O::newInteger(3));
                working.getDict().replaceKey("/Alternate", O::newName("/DeviceRGB"));
                return O::newArray({O::newName("/ICCBased"), working});
            };
            c.blendSpace = space(imported ? c.authoringSpace : c.linearSpace);
            c.paintSpace = c.encoded ? space(c.authoringSpace) : c.blendSpace;
            if(!options.documentProfile.isEmpty()) {
                // An eligible native RGB copy must use the same ICC samples
                // and blend space in its public PDF and editing program.
                // Convert each paint/image before tagging it; changing only
                // DefaultRGB would reinterpret the existing encoded samples.
                c.rgbProfile=QColorSpace::fromIccProfile(options.documentProfile);
                if(!c.rgbProfile.isValid() || options.documentProfile.mid(16,4)!="RGB ")
                    throw std::runtime_error("Invalid RGB export profile.");
                c.rgbTransform=OmaColor::iccSpace(c.linearSpace).transformationToColorSpace(c.rgbProfile);
                auto icc=c.pdf.newStream(options.documentProfile.toStdString());
                icc.getDict().replaceKey("/N",O::newInteger(3));icc.getDict().replaceKey("/Alternate",O::newName("/DeviceRGB"));
                c.paintSpace=O::newArray({O::newName("/ICCBased"),icc});c.blendSpace=c.paintSpace;
                c.encoded=true;c.editorComposition=false;
            }
            auto spaces = O::newDictionary();
            spaces.replaceKey("/DefaultRGB", c.paintSpace);
            c.resources.replaceKey("/ColorSpace", spaces);
        }
        if (!composite) c.blendSpace=c.exportColors ? c.processSpace : O::newName("/DeviceCMYK");
        if (!composite || rgbInks) c.deviceNDefinitions=PdfDeviceN::definitions(doc.defsXml);
        QPDFPageDocumentHelper helper(c.pdf);
        for (int i = 0; i < pages.size(); ++i) {
            const QRectF trim = pages[i];
            const qreal bleed =
                            std::max<qreal>(0, i < options.pageBleeds.size() ? options.pageBleeds[i] : options.bleed),
                        marks = options.cropMarks ? 24 : 0, pad = bleed + marks;
            if (trim.isEmpty() || !std::isfinite(bleed))
                throw std::runtime_error("Invalid print page dimensions.");
            const QSizeF size(trim.width() + pad * 2, trim.height() + pad * 2);
            if(options.nativePageScale!=1 && options.nativePageScale!=10)
                throw std::runtime_error("Invalid native PDF page scale.");
            // Only the temporary PDF of an eligible native AI copy opts in.
            // writeAi subsequently divides boxes/content and sets UserUnit;
            // rendering here keeps physical DPI and all allocation budgets.
            if (size.width() > 14400*options.nativePageScale || size.height() > 14400*options.nativePageScale)
                throw std::runtime_error("Print pages must fit the PDF 200-inch page limit.");
            PressPainter p(c, size * k);
            p.root = true; c.pixelsPerPoint = k;
            const QTransform flip = QTransform(1, 0, 0, -1, 0, size.height()) * QTransform::fromScale(k, k);
            p.setTransform(flip);
            p.save();
            p.clipRect(QRectF(marks, marks, size.width() - 2 * marks, size.height() - 2 * marks));
            const QColor background = backgrounds.value(i, Qt::white);
            if(c.exportColors)p.setPrintPaint(Paint::solid(background));
            if (!composite || background.alpha() > 0)
            p.fillRect(QRectF(marks, marks, size.width() - 2 * marks, size.height() - 2 * marks),
                       QBrush(composite ? OmaColor::linearColor(background, doc.colorProfile) : PrintColor::cmykColor(background, doc.colorProfile)));
            // (the painter encodes the linear background with everything else)
            RenderOptions ro;
            ro.view = QTransform::fromTranslate(pad - trim.x(), pad - trim.y()) * flip;
            ro.drawArtboards = options.artboardBackgrounds;
            ro.checkerboard = false;
            ro.cmykOutput = !composite;
            ro.pdfRendering = true; // Preserve source vectors/inks instead of rasterizing retained PDF groups.
            ro.sourceGroups = composite || options.nativeCmykGroups;
            ro.sourceGroupFlagsOnly = options.nativeCmykGroups && !composite;
            ro.layerContent = layers;
            ro.embedText = composite && options.embedFonts; c.embedText = ro.embedText;
            ro.editableText = options.editable;
            if (c.editorComposition) {
                // Illustrator imports RGB transparency in its document space,
                // not in the PDF's linear ICC group space. Bake just the regions
                // that depend on that blend, with their existing backdrop.
                // Opaque paths, text, meshes and opaque pattern tiles stay vector.
                ro.replaceNode = [&](Painter &target, const Node *node) {
                    QSet<const Node *> seen;
                    std::function<bool(const Node *, bool)> needs;
                    const auto paintNeeds = [&](const Paint &paint) {
                        if (paint.kind == Paint::None) return false;
                        if (!sourceGradientRecipe(paint,c.sourceColors).stops.isEmpty()) return false;
                        if (paint.opacity < 1 || paint.color.alphaF() < 1) return true;
                        for (const auto &stop : paint.stops) if (stop.color.alphaF() < 1) return true;
                        for (const auto &corner : paint.mesh.corners) if (corner.color.alphaF() < 1) return true;
                        for (const auto &point : paint.freeform.points) if (point.color.alphaF() < 1) return true;
                        if (paint.kind == Paint::Pattern) {
                            const auto tile = doc.patterns.constFind(paint.ref);
                            if (tile != doc.patterns.constEnd() && tile->content && needs(tile->content.get(), true)) return true;
                        }
                        return false;
                    };
                    needs = [&](const Node *n, bool descend) {
                        if (!n || !n->visible || seen.contains(n)) return false;
                        seen.insert(n);
                        if (SvgFilters::forNode(n).active()) return true;
                        if (!n->isContainer() && c.svgInterpolation && SceneRenderer::svgInterpolation(n) == QLatin1String("linearRGB")) return true;
                        const auto &s = n->style;
                        if (s.opacity < 1 || !s.blend.isEmpty() || !n->maskRef.isEmpty() || Effects::anyRaster(s.effects)
                            || Effects::anyRaster(s.fillEffects) || Effects::anyRaster(s.strokeEffects)
                            || paintNeeds(s.fill) || paintNeeds(s.stroke.paint)) return true;
                        for (const auto &e : s.extras) if (e.enabled && (!e.blend.isEmpty() || Effects::anyRaster(e.effects) || paintNeeds(e.activePaint()))) return true;
                        if (n->type == NodeType::Image && SceneRenderer::imageFor(n->href, doc.resourceBaseDir(), doc.colorProfile).hasAlphaChannel()) return true;
                        if (n->type == NodeType::Text) for (const auto &piece : n->textLayout().pieces) if (piece.color.isValid() && piece.color.alphaF() < 1) return true;
                        for (const auto &override : n->overrides) if ((override.fill && paintNeeds(*override.fill)) || (override.stroke && paintNeeds(*override.stroke))) return true;
                        if (n->type == NodeType::Use && needs(doc.useTarget(n), true)) return true;
                        if (n->brush.isValid()) { const auto symbol = doc.symbols.constFind(n->brush.symbol); if (symbol != doc.symbols.constEnd() && symbol->content && needs(symbol->content.get(), true)) return true; }
                        if (descend || Effects::copyTransforms(s.effects, SceneRenderer::visualLocalBounds(n)).size() > 1) for (const auto &child : n->children) if (needs(child.get(), true)) return true;
                        return false;
                    };
                    if (!needs(node, false)) return false;
                    QRectF region = node->worldTransform().mapRect(SceneRenderer::visualLocalBounds(node)).adjusted(-1, -1, 1, 1).intersected(trim.adjusted(-bleed, -bleed, bleed, bleed));
                    if (region.isEmpty()) return true;
                    const QRect pixels = QTransform::fromScale(k, k).mapRect(region).toAlignedRect();
                    if (pixels.width() > 32768 || pixels.height() > 32768 || qint64(pixels.width()) * pixels.height() > 32 * 1024 * 1024)
                        throw std::runtime_error("An Illustrator compositing region exceeds 32 megapixels. Lower Raster dpi.");
                    region = QRectF(pixels.x()/k, pixels.y()/k, pixels.width()/k, pixels.height()/k);
                    QImage image(pixels.size(), OmaColor::PaintFormat);
                    if (image.isNull()) throw std::runtime_error("Cannot allocate the Illustrator compositing region.");
                    image.fill(OmaColor::linearColor(background, doc.colorProfile));
                    { QPainter reference(&image); RenderOptions exact;
                        exact.view = QTransform::fromScale(k, k); exact.view.translate(-region.x(), -region.y());
                        exact.drawArtboards = options.artboardBackgrounds; exact.checkerboard = false; exact.baseDir = doc.resourceBaseDir();
                        bool stopped = false; exact.stopAfter = node; exact.stopFlag = &stopped;
                        SceneRenderer::render(reference, doc, exact);
                    }
                    target.save(); target.setTransform(ro.view); target.setOpacity(1); target.setBlend(QPainter::CompositionMode_SourceOver);
                    target.drawImage(region, image); target.restore();
                    return true;
                };
            }
            const PdfBlend::Colors imageColors(doc.defsXml);
            ro.mapImage=[&](const Node *node,const QImage &image) {
                // Preserve original process channels for composite output and
                // explicitly profiled native AI artwork. Untagged press output
                // uses the ink-plane conversion below.
                if(composite || c.exportColors) {
                    auto source=imageColors.processImage(node,image.size());
                    if(source.valid()) {
                        if(!c.processImages.insert(image.cacheKey(),new PdfBlend::ProcessImage(source),std::max(1,int((source.bytes()+1023)/1024))))
                            throw std::runtime_error("Retained process images exceed the print image budget.");
                    } else c.processImages.remove(image.cacheKey());
                }
                if(composite)return image;
                auto data=PdfDeviceN::image(node,image.size());
                if(!data.valid())data=separationImage(node,image.size());
                if(!data.valid())data=processImage(node,image.size(),doc.defsXml);
                if(data.valid()) { if (!c.inkImages.insert(image.cacheKey(),new PdfDeviceN::ImageData(data),std::max(1,int((data.bytes()+1023)/1024))))
                    throw std::runtime_error("Retained image inks exceed the print image budget."); }
                else c.inkImages.remove(image.cacheKey());
                return image;
            };
            if (!composite) ro.replaceNode = [&](Painter &target, const Node *node) {
                const Paint *spot = spotRasterCandidate(doc,node);
                const bool plates=!spot&&inkRasterCandidate(doc,node);
                if (!spot && !plates && !processRasterCandidate(doc, node)) return false;
                const qreal scale = std::clamp<qreal>(options.dpi, 36, 1200) / 72;
                // PDF device coordinates run upwards. Evaluate effects in the
                // same downward Y coordinates as the canvas, then flip the
                // finished image back. Otherwise a positive shadow dy rises.
                const QTransform unflip = QTransform::fromScale(1, -1);
                const QTransform rasterView = target.transform() * unflip;
                const QTransform placement = node->transform * rasterView;
                const QRect pixels = QTransform::fromScale(scale, scale).mapRect(
                    placement.mapRect(SceneRenderer::visualLocalBounds(node))).adjusted(-2,-2,2,2).toAlignedRect();
                if (pixels.isEmpty()) return true;
                if (pixels.width() > 32768 || pixels.height() > 32768 || qint64(pixels.width()) * pixels.height() > 32 * 1024 * 1024)
                    throw std::runtime_error("A print effect exceeds 32 megapixels. Lower Raster dpi.");
                QImage image(pixels.size(), OmaColor::PaintFormat);
                if (image.isNull()) throw std::runtime_error("Cannot allocate print effect pixels.");
                image.fill(Qt::transparent);
                RenderOptions exact; exact.doc = &doc; exact.clips = &doc.clips; exact.patterns = &doc.patterns;
                exact.baseDir = doc.resourceBaseDir(); exact.drawArtboards = false; exact.checkerboard = false;
                PdfDeviceN::ImageData inks;
                if(plates) {
                    inks=PdfBlend::renderInkImage(node,exact,rasterView*QTransform::fromScale(scale,scale)*QTransform::fromTranslate(-pixels.x(),-pixels.y()),pixels.size(),&image);
                } else {
                    auto painter = SceneRenderer::makePainter(image, SceneRenderer::defaultEngine());
                    painter->setAntialias(true); painter->setSmoothImages(true);
                    painter->setTransform(rasterView * QTransform::fromScale(scale,scale)
                        * QTransform::fromTranslate(-pixels.x(),-pixels.y()));
                    SceneRenderer::renderNode(*painter, node, exact);
                }
                // The press image encoder takes display-encoded sRGB and
                // converts just these pixels to CMYK, retaining their alpha.
                if(!plates)image = OmaColor::output(image, OmaColor::linearSpace(doc.colorProfile), QStringLiteral("sRGB"));
                if(plates && !c.inkImages.insert(image.cacheKey(),new PdfDeviceN::ImageData(inks),std::max(1,int((inks.bytes()+1023)/1024))))
                    throw std::runtime_error("Cannot retain the named-ink effect planes");
                if (spot) {
                    auto *data = new PdfDeviceN::ImageData;
                    data->definition = SeparationImage; data->names = {spot->global}; data->solid = {spot->inkTint};
                    c.inkImages.insert(image.cacheKey(),data,1);
                }
                target.save(); target.setTransform(unflip); target.setPrintPaint(spot ? *spot : Paint());
                target.drawImage(QRectF(pixels.x()/scale,pixels.y()/scale,pixels.width()/scale,pixels.height()/scale),image);
                target.restore();
                return true;
            };
            ro.baseDir = doc.resourceBaseDir();
            SceneRenderer::render(p, doc, ro);
            p.restore();
            if (options.cropMarks) {
                p.setTransform(flip);
                p.setPrintPaint(Paint());
                const QPen pen(composite ? QColor(Qt::black) : QColor::fromCmykF(0, 0, 0, 1), .25);
                for (qreal x : {pad, size.width() - pad})
                    for (qreal y : {marks, size.height() - marks}) {
                        QPainterPath line;
                        line.moveTo(x, y + (y == marks ? -4 : 4));
                        line.lineTo(x, y + (y == marks ? -18 : 18));
                        p.strokePath(line, pen);
                    }
                for (qreal y : {pad, size.height() - pad})
                    for (qreal x : {marks, size.width() - marks}) {
                        QPainterPath line;
                        line.moveTo(x + (x == marks ? -4 : 4), y);
                        line.lineTo(x + (x == marks ? -18 : 18), y);
                        p.strokePath(line, pen);
                    }
            }
            auto page = O::newDictionary();
            page.replaceKey("/Type", O::newName("/Page"));
            page.replaceKey("/MediaBox", array({0, 0, size.width(), size.height()}));
            page.replaceKey("/TrimBox", array({pad, pad, size.width() - pad, size.height() - pad}));
            page.replaceKey("/BleedBox", array({marks, marks, size.width() - marks, size.height() - marks}));
            page.replaceKey("/Resources", c.resources);
            if (composite) p.output = num(1 / k) + " 0 0 " + num(1 / k) + " 0 0 cm\n" + p.output;
            page.replaceKey("/Contents", c.pdf.newStream(p.output));
            c.bytes += qint64(p.output.size());
            if (c.bytes > (composite ? 1024ll : 256ll) * 1024 * 1024)
                throw std::runtime_error(composite ? "Artwork content exceeds the 1 GiB budget." : "Print content exceeds the 256 MiB budget.");
            auto group = O::newDictionary();
            group.replaceKey("/S", O::newName("/Transparency"));
            group.replaceKey("/CS", composite ? c.blendSpace : c.exportColors ? c.processSpace : O::newName("/DeviceCMYK"));
            page.replaceKey("/Group", group);
            helper.addPage(c.pdf.makeIndirectObject(page), false);
        }
        if (!c.layers.empty()) {
            auto all = O::newArray(), on = O::newArray(), off = O::newArray(), locked = O::newArray();
            for (const auto &layer : c.layers) {
                all.appendItem(layer.ocg); (layer.visible ? on : off).appendItem(layer.ocg);
                if (layer.locked) locked.appendItem(layer.ocg);
            }
            // The order array nests a layer's sublayers in the array after it.
            std::function<O(const std::vector<int> &)> order = [&](const std::vector<int> &indices) {
                auto array = O::newArray();
                for (int i : indices) {
                    const auto &layer = c.layers[size_t(i)];
                    array.appendItem(layer.ocg);
                    if (!layer.children.empty()) array.appendItem(order(layer.children));
                }
                return array;
            };
            auto config = O::newDictionary();
            config.replaceKey("/Name", O::newUnicodeString("Layers"));
            config.replaceKey("/BaseState", O::newName("/ON"));
            config.replaceKey("/Order", order(c.layerOrder));
            if (on.getArrayNItems()) config.replaceKey("/ON", on);
            if (off.getArrayNItems()) config.replaceKey("/OFF", off);
            if (locked.getArrayNItems()) config.replaceKey("/Locked", locked);
            auto properties = O::newDictionary();
            properties.replaceKey("/OCGs", all); properties.replaceKey("/D", config);
            c.pdf.getRoot().replaceKey("/OCProperties", properties);
        }
        // An ICC source space describes the artwork; an output intent asks
        // viewers to simulate a press. Adding the latter to an editing copy
        // changes even opaque spot tints in independent PDF viewers.
        if (!profile.isEmpty() && (!options.nativeCmykGroups || options.pdfX4)) {
            auto icc = c.exportColors ? outputProfile : c.pdf.newStream(profile.toStdString());
            icc.getDict().replaceKey("/N", O::newInteger(4));
            auto intent = O::newDictionary();
            intent.replaceKey("/Type", O::newName("/OutputIntent"));
            intent.replaceKey("/S", O::newName("/GTS_PDFX"));
            intent.replaceKey("/OutputConditionIdentifier",
                              O::newUnicodeString(c.exportColors ? c.exportSpace.toStdString() : PrintColor::profileName().toStdString()));
            intent.replaceKey("/Info", O::newUnicodeString(c.exportColors ? "Retained Illustrator document profile" : PrintColor::profileName().toStdString()));
            intent.replaceKey("/DestOutputProfile", icc);
            c.pdf.getRoot().replaceKey("/OutputIntents", O::newArray({intent}));
        }
        QPDF textPdf; QByteArray textBytes;   // outlives the copies made from it
        if (!c.textRuns.isEmpty()) {
            QBuffer buffer(&textBytes); buffer.open(QIODevice::WriteOnly);
            {
                QPdfWriter writer(&buffer);
                writer.setPdfVersion(QPagedPaintDevice::PdfVersion_1_6);
                writer.setResolution(int(std::lround(72 * c.pixelsPerPoint)));
                writer.setPageMargins(QMarginsF(0, 0, 0, 0));
                QPainter qp; bool first = true; int previousGroup = -1;
                for (const auto &text : c.textRuns) {
                    if (text.group != previousGroup) {
                        writer.setPageSize(QPageSize(text.pagePoints, QPageSize::Point, QString(), QPageSize::ExactMatch));
                        writer.setPageMargins(QMarginsF(0, 0, 0, 0));
                        if (first) { if (!qp.begin(&writer)) throw std::runtime_error("Cannot write the text of this copy."); first = false; } else writer.newPage();
                        previousGroup = text.group;
                    }
                    qp.setTransform(text.toDevice); qp.setPen(text.color); qp.setBrush(Qt::NoBrush);
                    qp.drawGlyphRun(text.origin, singleFontStrike(text.run));
                }
                qp.end();
            }
            if (const auto dump = qgetenv("OMAVECTOR_DEBUG_TEXT_PDF"); !dump.isEmpty()) { QFile f(QString::fromLocal8Bit(dump)); if (f.open(QIODevice::WriteOnly)) f.write(textBytes); }
            textPdf.processMemoryFile("OmaVector text", textBytes.constData(), size_t(textBytes.size()));
            QList<QRawFont> fonts;
            for (const auto &text : c.textRuns) if (!fonts.contains(text.run.rawFont())) fonts << text.run.rawFont();
            PrintPdf::tagSubsetFonts(textPdf, fonts);
            c.pdf.setImmediateCopyFrom(true);   // a page's form has a generated stream: take its bytes now, not at write time
            auto textPages = QPDFPageDocumentHelper(textPdf).getAllPages();
            int groups = 0;
            for (int i=0; i<c.textRuns.size(); ++i) groups += c.textRuns[i].group == i;
            if (int(textPages.size()) != groups) throw std::runtime_error("The text of this copy could not be embedded.");
            // Every group's characters first: the fonts are shared, and a copy
            // taken for one form would miss what a later page adds.
            GlyphCharacters characters;
            { int pageIndex = 0;
              for (int i = 0; i < c.textRuns.size();) {
                  int end = i + 1;
                  while (end < c.textRuns.size() && c.textRuns[end].group == i) ++end;
                  QList<GlyphRunText> actual;
                  for (int j=i; j<end; ++j) actual << c.textRuns[j].actual;
                  PrintPdf::addActualText(textPages[size_t(pageIndex++)], actual, &characters);
                  i = end;
              } }
            // Each page lists only the fonts it uses; an entry already present is not repeated.
            for (auto &page : textPages) PrintPdf::mapGlyphCharacters(page, characters);
            int pageIndex = 0;
            for (int i = 0; i < c.textRuns.size();) {
                int end = i + 1;
                while (end < c.textRuns.size() && c.textRuns[end].group == i) ++end;
                // The page's own bytes and a copy of its resources (the embedded fonts), as a form.
                auto &page = textPages[size_t(pageIndex++)];
                if (options.editable) PrintPdf::prepareEditableText(page);
                std::string content;
                for (auto &stream : page.getPageContents()) { const auto data = stream.getStreamData(qpdf_dl_generalized); content.append(reinterpret_cast<const char *>(data->getBuffer()), data->getSize()); content += "\n"; }
                auto form = c.pdf.newStream(content);
                form.getDict().replaceKey("/Type", O::newName("/XObject")); form.getDict().replaceKey("/Subtype", O::newName("/Form"));
                form.getDict().replaceKey("/BBox", array({0, 0, c.textRuns[i].pagePoints.width(), c.textRuns[i].pagePoints.height()}));
                auto foreign = page.getAttribute("/Resources", false);
                auto resources = foreign.isDictionary() ? c.pdf.copyForeignObject(foreign.isIndirect() ? foreign : textPdf.makeIndirectObject(foreign)) : O::newDictionary();
                form.getDict().replaceKey("/Resources", resources);
                c.bytes += qint64(content.size());
                auto spaces = resources.getKey("/ColorSpace");
                if (!spaces.isDictionary()) { spaces = O::newDictionary(); resources.replaceKey("/ColorSpace", spaces); }
                spaces.replaceKey("/DefaultRGB", c.paintSpace);   // Qt wrote DeviceRGB numbers that are in this space
                c.pdf.swapObjects(c.textRuns[i].placeholder.getObjGen(), form.getObjGen());   // a stream is always indirect: trade places with the placeholder
                i = end;
            }
        }
        auto info = O::newDictionary();
        info.replaceKey("/Title", O::newUnicodeString(options.title.toStdString()));
        info.replaceKey("/Creator", O::newString("OmaVector"));
        info.replaceKey("/Trapped", O::newName("/False"));
        const std::string date = QDateTime::currentDateTimeUtc().toString("'D:'yyyyMMddHHmmss'Z'").toStdString();
        info.replaceKey("/CreationDate", O::newString(date));
        info.replaceKey("/ModDate", O::newString(date));
        if (options.pdfX4) {
            info.replaceKey("/GTS_PDFXVersion", O::newString("PDF/X-4"));
            const std::string xml = "<?xpacket begin='\xEF\xBB\xBF' id='W5M0MpCehiHzreSzNTczkc9d'?><x:xmpmeta "
                                    "xmlns:x='adobe:ns:meta/'><rdf:RDF "
                                    "xmlns:rdf='http://www.w3.org/1999/02/22-rdf-syntax-ns#'><rdf:Description "
                                    "rdf:about='' xmlns:pdfxid='http://www.npes.org/pdfx/ns/id/' "
                                    "pdfxid:GTS_PDFXVersion='PDF/X-4'/></rdf:RDF></x:xmpmeta><?xpacket end='w'?>";
            auto metadata = c.pdf.newStream(xml);
            metadata.getDict().replaceKey("/Type", O::newName("/Metadata"));
            metadata.getDict().replaceKey("/Subtype", O::newName("/XML"));
            c.pdf.getRoot().replaceKey("/Metadata", metadata);
        }
        c.pdf.getTrailer().replaceKey("/Info", c.pdf.makeIndirectObject(info));
        QPDFWriter writer(c.pdf);
        writer.forcePDFVersion("1.6");
        writer.setOutputMemory();
        writer.write();
        const auto data = writer.getBufferSharedPointer();
        QTemporaryFile temp;
        if (!temp.open() ||
            temp.write(reinterpret_cast<const char *>(data->getBuffer()), qint64(data->getSize())) !=
                qint64(data->getSize()) ||
            !temp.flush())
            throw std::runtime_error("Cannot stage the print PDF.");
        const auto failures = validate(temp.fileName(), options.pdfX4);
        if (!failures.isEmpty())
            throw std::runtime_error(failures.join('\n').toStdString());
        QSaveFile out(path);
        if (!out.open(QIODevice::WriteOnly) ||
            out.write(reinterpret_cast<const char *>(data->getBuffer()), qint64(data->getSize())) !=
                qint64(data->getSize()) ||
            !out.commit())
            throw std::runtime_error(out.errorString().toStdString());
        return true;
    } catch (const std::exception &e) {
        if (error)
            *error = QString::fromUtf8(e.what());
        return false;
    }
}

// A subset carries six capitals and '+' before its name (PDF 32000-1
// §9.6.4), taken from the subset program itself: the same glyphs
// of the same font always get the same tag. A font embedded whole (every
// glyph of the face) keeps its plain name.
void PrintPdf::tagSubsetFonts(QPDF &pdf, const QList<QRawFont> &fonts) {
    QHash<QByteArray, int> faces;   // PostScript name → glyphs in the whole face
    QHash<QByteArray, QRawFont> byName;
    for (const QRawFont &font : fonts) { faces.insert(postScriptName(font), glyphCount(font.fontTable("maxp"))); byName.insert(postScriptName(font), font); }
    for (auto font : pdf.getAllObjects()) {
        if (!font.isDictionary() || !font.getKey("/Type").isNameAndEquals("/Font") || !font.getKey("/Subtype").isNameAndEquals("/Type0")) continue;
        auto kids = font.getKey("/DescendantFonts");
        if (!kids.isArray() || kids.getArrayNItems() < 1) continue;
        auto cid = kids.getArrayItem(0), descriptor = cid.getKey("/FontDescriptor");
        if (!cid.isDictionary() || !descriptor.isDictionary() || !cid.getKey("/BaseFont").isName()) continue;
        O program = descriptor.getKey("/FontFile2");
        if (!program.isStream()) program = descriptor.getKey("/FontFile3");
        if (!program.isStream()) continue;
        const auto untagged = [](const std::string &n) { return n.size() > 7 && n[6] == '+' && std::all_of(n.begin(), n.begin() + 6, [](char ch) { return ch >= 'A' && ch <= 'Z'; }) ? n.substr(7) : n; };
        const std::string name = cid.getKey("/BaseFont").getName().substr(1);
        if (untagged(name) != name) continue;
        // A variable instance takes its named instance's name, so an
        // application with that static face installed uses it for editing.
        std::string instance;
        if (const auto axis = name.find('_'); axis != std::string::npos) {
            const auto face = byName.constFind(QByteArray::fromStdString(name.substr(0, axis)));
            if (face != byName.cend()) instance = namedInstanceName(face.value(), name).toStdString();
        }
        const auto data = program.getStreamData(qpdf_dl_generalized);
        const QByteArray bytes(reinterpret_cast<const char *>(data->getBuffer()), qsizetype(data->getSize()));
        const int whole = faces.value(QByteArray::fromStdString(name)), kept = glyphCount(sfntTable(bytes, "maxp"));
        if (whole > 0 && kept >= whole) continue;
        const QByteArray hash = QCryptographicHash::hash(QByteArray::fromStdString(name) + '\0' + bytes, QCryptographicHash::Sha256);
        std::string tag;
        for (int k = 0; k < 6; ++k) tag += char('A' + uchar(hash[k]) % 26);
        // (Qt names the descriptor's FontName with a tag of its own that says
        // nothing about the glyphs: this one replaces it.)
        const auto tagged = [&](O dict, const char *key) {
            if (!dict.getKey(key).isName()) return;
            std::string value = untagged(dict.getKey(key).getName().substr(1));
            if (!instance.empty() && value.compare(0, name.size(), name) == 0) value = instance + value.substr(name.size());
            dict.replaceKey(key, O::newName("/" + tag + "+" + value));
        };
        tagged(font, "/BaseFont"); tagged(cid, "/BaseFont"); tagged(descriptor, "/FontName");
    }
}

namespace {
// Qt's writer draws glyph run b as text block b (BT … ET), one show (Tj)
// per glyph. Each show goes into a span that says what its glyph spells
// (with the rest of its cluster, when the run asks for that); a block
// whose shows do not match its glyphs keeps Qt's own mapping.
class TextShows final : public QPDFObjectHandle::TokenFilter {
public:
    const QList<GlyphRunText> *runs = nullptr;
    std::vector<qsizetype> shows;   // per block, from a counting pass
    bool counting = true;
    GlyphCharacters *characters = nullptr;   // when set, one-glyph characters go here instead of into spans
    void handleToken(const QPDFTokenizer::Token &token) override {
        if (token.getType() != QPDFTokenizer::tt_word) { pending.push_back(token); return; }
        const std::string &op = token.getValue();
        const bool show = op == "Tj" || op == "TJ" || op == "'" || op == "\"";
        if (op == "Tf") for (const auto &t : pending) if (t.getType() == QPDFTokenizer::tt_name) font = QString::fromStdString(t.getValue());
        if (op == "BT") {
            ++block; next = 0;
            text = !counting && block < qsizetype(runs->size()) && !(*runs)[block].isEmpty() ? &(*runs)[block] : nullptr;
            if (text && (block >= qsizetype(shows.size()) || shows[size_t(block)] != text->glyphs.size())) text = nullptr;
            if (counting) shows.push_back(0);
            // In a left-to-right run, a glyph that spells its characters by
            // itself needs no span: they go into the font's map. A cluster of
            // several glyphs (a fraction, a decomposed letter) keeps its span.
            mapped = text && characters && text->clusters;
        }
        if (show && counting && block >= 0 && block < qsizetype(shows.size())) ++shows[size_t(block)];
        if (show && text && next < text->glyphs.size()) {
            const QString &glyph = text->glyphs[next++];
            if (mapped && !glyph.isEmpty() && (next >= text->glyphs.size() || !text->glyphs[next].isEmpty())) {
                if (open) { write("\nEMC\n"); open = false; }
                for (const auto &t : pending) if (t.getType() == QPDFTokenizer::tt_string && t.getValue().size() == 2) {
                    const std::string &v = t.getValue();
                    (*characters)[font].insert(int(uchar(v[0])) << 8 | int(uchar(v[1])), glyph);
                }
                flush(); writeToken(token);
                return;
            }
            if (!(open && text->clusters && glyph.isEmpty())) { if (open) write("\nEMC\n"); write(actualSpan(glyph)); open = true; }
            flush(); writeToken(token);
            if (!text->clusters) { write("\nEMC"); open = false; }
            return;
        }
        if (op == "ET" && open) { write("\nEMC\n"); open = false; }
        flush(); writeToken(token);
        if (op == "ET") text = nullptr;
    }
    void handleEOF() override { flush(); }
    qsizetype blocks() const { return block + 1; }
private:
    std::vector<QPDFTokenizer::Token> pending;
    qsizetype block = -1, next = 0;
    const GlyphRunText *text = nullptr;
    bool open = false, mapped = false;
    QString font;
    void flush() { for (const auto &t : pending) writeToken(t); pending.clear(); }
};
// `content` with the runs' ActualText, or unchanged when its text blocks are not those runs.
std::string withActualText(const std::string &content, const QList<GlyphRunText> &runs, GlyphCharacters *characters) {
    if (std::all_of(runs.cbegin(), runs.cend(), [](const GlyphRunText &t) { return t.isEmpty(); })) return content;
    TextShows filter; filter.runs = &runs;
    std::string out;
    { Pl_Discard discard; Pl_QPDFTokenizer count("OmaVector text", &filter, &discard); count.write(reinterpret_cast<const unsigned char *>(content.data()), content.size()); count.finish(); }
    if (filter.blocks() != runs.size()) return content;
    TextShows rewrite; rewrite.runs = &runs; rewrite.shows = filter.shows; rewrite.counting = false; rewrite.characters = characters;
    Pl_String sink("OmaVector text", nullptr, out);
    Pl_QPDFTokenizer tokens("OmaVector text", &rewrite, &sink);
    tokens.write(reinterpret_cast<const unsigned char *>(content.data()), content.size()); tokens.finish();
    return out;
}
}
void PrintPdf::addActualText(QPDFPageObjectHelper &page, const QList<GlyphRunText> &runs, GlyphCharacters *characters) {
    if (std::all_of(runs.cbegin(), runs.cend(), [](const GlyphRunText &t) { return t.isEmpty(); })) return;
    std::string content;
    for (auto &stream : page.getPageContents()) { const auto data = stream.getStreamData(qpdf_dl_generalized); content.append(reinterpret_cast<const char *>(data->getBuffer()), data->getSize()); content += "\n"; }
    GlyphCharacters own;
    const std::string rewritten = withActualText(content, runs, characters ? characters : &own);
    if (rewritten != content) page.getObjectHandle().replaceKey("/Contents", page.getObjectHandle().getQPDF().newStream(rewritten));
    if (!characters) mapGlyphCharacters(page, own);
}

void PrintPdf::mapGlyphCharacters(QPDFPageObjectHelper &page, const GlyphCharacters &characters) {
    // The characters of feature and ligature glyphs join each font's
    // ToUnicode map as bfchar entries, a hundred to a section as the format
    // allows. The pages of one text document share their fonts, so this runs
    // with the characters of every page, before the fonts are copied.
    auto fonts = page.getAttribute("/Resources", false).getKey("/Font");
    if (!fonts.isDictionary()) return;
    for (auto it = characters.cbegin(); it != characters.cend(); ++it) {
        auto font = fonts.getKey(it.key().toStdString());
        auto cmap = font.isDictionary() ? font.getKey("/ToUnicode") : O::newNull();
        if (!cmap.isStream()) continue;
        const auto data = cmap.getStreamData();
        std::string mapping(reinterpret_cast<const char *>(data->getBuffer()), data->getSize());
        const auto end = mapping.rfind("endcmap");
        if (end == std::string::npos) continue;
        QStringList entries;
        for (auto glyph = it->cbegin(); glyph != it->cend(); ++glyph) {
            QString hex;
            for (const QChar ch : glyph.value()) hex += QStringLiteral("%1").arg(uint(ch.unicode()), 4, 16, QLatin1Char('0')).toUpper();
            const QString entry = QStringLiteral("<%1> <%2>").arg(glyph.key(), 4, 16, QLatin1Char('0')).toUpper().arg(hex);
            if (mapping.find(entry.toStdString()) == std::string::npos) entries << entry;
        }
        if (entries.isEmpty()) continue;
        std::string added;
        for (qsizetype i = 0; i < entries.size(); i += 100) {
            const QStringList section = entries.mid(i, 100);
            added += std::to_string(section.size()) + " beginbfchar\n" + section.join(QLatin1Char('\n')).toStdString() + "\nendbfchar\n";
        }
        mapping.insert(end, added);
        cmap.replaceStreamData(mapping, O::newNull(), O::newNull());
    }
}

void PrintPdf::prepareEditableText(QPDFPageObjectHelper &page) {
    // Only generated Qt text is accepted by this deliberately narrow grammar.
    // Leave shaped/marked text and any unfamiliar text state untouched.
    auto resources = page.getAttribute("/Resources", false);
    auto fonts = resources.getKey("/Font");
    if (!fonts.isDictionary()) return;
    QHash<QString, QHash<int, double>> widths;
    QHash<QString, double> defaults;
    for (const auto &key : fonts.getKeys()) {
        auto font = fonts.getKey(key);
        if (!font.getKey("/Encoding").isNameAndEquals("/Identity-H")) continue;
        auto descendants = font.getKey("/DescendantFonts");
        if (!descendants.isArray() || descendants.getArrayNItems() != 1) continue;
        auto cid = descendants.getArrayItem(0), values = cid.getKey("/W");
        const QString name = QString::fromStdString(key);
        defaults[name] = cid.getKey("/DW").isNumber() ? cid.getKey("/DW").getNumericValue() : 1000;
        auto &table = widths[name];
        if (values.isArray()) for (int i = 0; i + 1 < values.getArrayNItems();) {
            const int first = values.getArrayItem(i++).getIntValueAsInt();
            auto next = values.getArrayItem(i++);
            if (next.isArray()) {
                for (int j = 0; j < next.getArrayNItems(); ++j) table[first + j] = next.getArrayItem(j).getNumericValue();
            } else if (next.isInteger() && i < values.getArrayNItems()) {
                const double width = values.getArrayItem(i++).getNumericValue();
                for (int code = first; code <= next.getIntValue() && code < 65536; ++code) table[code] = width;
            }
        }
        // Qt assigns the space glyph its lowest Unicode alias, U+0009. A tab
        // is positioning, not the character drawn by that glyph. Correct only
        // destination values in Qt's bfrange arrays, never source character IDs.
        auto cmap = font.getKey("/ToUnicode");
        if (cmap.isStream()) {
            const auto data = cmap.getStreamData();
            QString mapping = QString::fromLatin1(reinterpret_cast<const char *>(data->getBuffer()), qsizetype(data->getSize()));
            const QRegularExpression arrays(QStringLiteral("\\[[^\\]]*\\]"));
            auto matches = arrays.globalMatch(mapping);
            QList<QRegularExpressionMatch> edits;
            while (matches.hasNext()) edits << matches.next();
            for (auto it = edits.crbegin(); it != edits.crend(); ++it) {
                QString value = it->captured(); value.replace(QStringLiteral("<0009>"), QStringLiteral("<0020>"));
                mapping.replace(it->capturedStart(), it->capturedLength(), value);
            }
            cmap.replaceStreamData(mapping.toLatin1().toStdString(), O::newNull(), O::newNull());
        }
    }
    std::string bytes;
    for (auto stream : page.getPageContents()) { const auto data = stream.getStreamData(); bytes.append(reinterpret_cast<const char *>(data->getBuffer()), data->getSize()); bytes += '\n'; }
    QString content = QString::fromLatin1(bytes.data(), qsizetype(bytes.size()));
    // Qt wraps a run it has no characters for in an empty ActualText span,
    // which says nothing and keeps the run from joining its line.
    static const QRegularExpression emptySpan(QStringLiteral("/Span << /ActualText <> >> BDC\\s*((?:(?!EMC).)*?)\\s*EMC\\s*"), QRegularExpression::DotMatchesEverythingOption);
    content.replace(emptySpan, QStringLiteral("\\1\n"));
    const QString number = QStringLiteral("[-+0-9.eE]+");
    // One block may hold several lines, each set by its own Tm; every line's
    // shows become one array.
    const QRegularExpression block(QStringLiteral("BT\\s+(\\/F[0-9]+)\\s+(%1)\\s+Tf\\s+((?:(?:%1\\s+){6}Tm\\s+(?:(?:%1)\\s+(?:%1)\\s+Td\\s+<[0-9A-Fa-f]{4}>\\s+Tj\\s*)+)+)ET").arg(number));
    const QRegularExpression line(QStringLiteral("((?:%1\\s+){6}Tm\\s+)((?:(?:%1)\\s+(?:%1)\\s+Td\\s+<[0-9A-Fa-f]{4}>\\s+Tj\\s*)+)").arg(number));
    const QRegularExpression show(QStringLiteral("(%1)\\s+(%1)\\s+Td\\s+<([0-9A-Fa-f]{4})>\\s+Tj\\s*").arg(number));
    auto matches = block.globalMatch(content); QList<QRegularExpressionMatch> edits;
    while (matches.hasNext()) edits << matches.next();
    for (auto it = edits.crbegin(); it != edits.crend(); ++it) {
        const QString name = it->captured(1); const double size = it->captured(2).toDouble();
        if (!widths.contains(name) || !std::isfinite(size) || size <= 0) continue;
        QString lines;
        for (auto rows = line.globalMatch(it->captured(3)); rows.hasNext();) {
            const auto row = rows.next();
            auto shows = show.globalMatch(row.captured(2)); QList<QRegularExpressionMatch> glyphs;
            bool horizontal = true;
            while (shows.hasNext()) { auto g = shows.next(); if (!glyphs.isEmpty() && g.captured(2).toDouble() != 0) horizontal = false; glyphs << g; }
            if (!horizontal || glyphs.size() < 2) { lines += row.captured(); continue; }
            QList<double> adjustments;
            for (int i = 1; i < glyphs.size(); ++i) {
                const int previous = glyphs[i - 1].captured(3).toInt(nullptr, 16);
                adjustments << widths[name].value(previous, defaults[name]) - glyphs[i].captured(1).toDouble() * 1000 / size;
            }
            // Letter spacing moves every glyph by the same amount. Written as
            // character spacing, it comes back as tracking; left in the array,
            // Illustrator reads each gap as a new text object.
            double spacing = 0;
            if (adjustments.size() >= 2 && std::all_of(adjustments.cbegin(), adjustments.cend(), [](double a) { return a <= -20; }))
                spacing = *std::max_element(adjustments.cbegin(), adjustments.cend());   // wider than the font sets
            else if (adjustments.size() >= 2 && std::all_of(adjustments.cbegin(), adjustments.cend(), [](double a) { return a >= 20; }))
                spacing = *std::min_element(adjustments.cbegin(), adjustments.cend());   // tighter
            QString joined = row.captured(1) + glyphs[0].captured(1) + ' ' + glyphs[0].captured(2) + QStringLiteral(" Td\n");
            if (spacing != 0) joined += QString::fromStdString(num(-spacing * size / 1000)) + QStringLiteral(" Tc\n");
            joined += QLatin1Char('[');
            for (int i = 0; i < glyphs.size(); ++i) {
                if (i) joined += QString::fromStdString(num(adjustments[i - 1] - spacing)) + ' ';
                joined += '<' + glyphs[i].captured(3) + QStringLiteral("> ");
            }
            joined += QStringLiteral("] TJ\n");
            if (spacing != 0) joined += QStringLiteral("0 Tc\n");
            lines += joined;
        }
        content.replace(it->capturedStart(3), it->capturedLength(3), lines);
    }
    page.getObjectHandle().replaceKey("/Contents", page.getObjectHandle().getQPDF().newStream(content.toLatin1().toStdString()));
}

QStringList PrintPdf::validate(const QString &path, bool pdfX4) {
    QStringList errors;
    try {
        QPDF pdf;
        pdf.processFile(path.toLocal8Bit().constData());
        if (pdf.isEncrypted())
            errors << QStringLiteral("Print PDF must not be encrypted.");
        const auto pages = QPDFPageDocumentHelper(pdf).getAllPages();
        if (pages.empty())
            errors << QStringLiteral("Print PDF has no pages.");
        for (auto page : pages) {
            auto box = page.getAttribute("/MediaBox", false), trim = page.getAttribute("/TrimBox", false),
                 bleed = page.getAttribute("/BleedBox", false);
            auto rect = [](O a) {
                if (!a.isArray() || a.getArrayNItems() != 4)
                    return QRectF();
                return QRectF(QPointF(a.getArrayItem(0).getNumericValue(), a.getArrayItem(1).getNumericValue()),
                              QPointF(a.getArrayItem(2).getNumericValue(), a.getArrayItem(3).getNumericValue()));
            };
            if (rect(box).isEmpty() || rect(trim).isEmpty() || !rect(box).contains(rect(bleed)) ||
                !rect(bleed).contains(rect(trim)))
                errors << QStringLiteral("Invalid or inconsistent MediaBox, BleedBox and TrimBox.");
            if (page.getObjectHandle().hasKey("/Annots"))
                errors << QStringLiteral("Print PDF contains annotations.");
        }
        if (pdfX4) {
            auto intents = pdf.getRoot().getKey("/OutputIntents");
            if (!intents.isArray() || intents.getArrayNItems() != 1 ||
                !intents.getArrayItem(0).getKey("/DestOutputProfile").isStream() ||
                !intents.getArrayItem(0).getKey("/S").isNameAndEquals("/GTS_PDFX"))
                errors << QStringLiteral("PDF/X-4 requires one embedded press output intent.");
            if (!pdf.getRoot().getKey("/Metadata").isStream() ||
                pdf.getTrailer().getKey("/Info").getKey("/GTS_PDFXVersion").getStringValue() != "PDF/X-4")
                errors << QStringLiteral("PDF/X-4 identification metadata is missing.");
            const auto trapped = pdf.getTrailer().getKey("/Info").getKey("/Trapped");
            if (!trapped.isNameAndEquals("/True") && !trapped.isNameAndEquals("/False"))
                errors << QStringLiteral("PDF/X trapping status must be True or False.");
            if (intents.isArray() && intents.getArrayNItems() == 1) {
                auto intent = intents.getArrayItem(0), profile = intent.getKey("/DestOutputProfile");
                if (intent.getKey("/OutputConditionIdentifier").getUTF8Value().empty())
                    errors << QStringLiteral("The press output condition is not identified.");
                if (profile.isStream()) {
                    const auto bytes = profile.getStreamData();
                    if (profile.getDict().getKey("/N").getIntValue() != 4 || bytes->getSize() < 128 ||
                        std::string(reinterpret_cast<const char *>(bytes->getBuffer() + 16), 4) != "CMYK" ||
                        std::string(reinterpret_cast<const char *>(bytes->getBuffer() + 36), 4) != "acsp")
                        errors << QStringLiteral("The output intent does not contain a CMYK ICC profile.");
                }
            }
            std::set<QPDFObjGen> visited;
            int objects = 0;
            std::function<void(O, int)> inspect = [&](O object, int depth) {
                if (++objects > 200000 || depth > 64)
                    throw std::runtime_error("PDF/X checks exceeded the document complexity budget.");
                if (object.isIndirect() && !visited.insert(object.getObjGen()).second)
                    return;
                if (object.isArray()) {
                    for (auto value : object.getArrayAsVector())
                        inspect(value, depth + 1);
                    return;
                }
                if (object.isStream())
                    object = object.getDict();
                if (!object.isDictionary())
                    return;
                for (const std::string key : {"/JavaScript", "/JS", "/AcroForm", "/XFA", "/EmbeddedFiles",
                                              "/OpenAction", "/AA", "/OPI", "/Ref", "/TR"})
                    if (object.hasKey(key))
                        errors
                            << QStringLiteral(
                                   "PDF/X contains unsupported interactive, external or transfer-function data (%1).")
                                   .arg(QString::fromStdString(key));
                if (object.hasKey("/TR2") && !object.getKey("/TR2").isNameAndEquals("/Default"))
                    errors << QStringLiteral("PDF/X contains a non-default transfer function.");
                auto filter = object.getKey("/Filter");
                if (filter.isNameAndEquals("/LZWDecode") ||
                    (filter.isArray() && filter.unparse().find("/LZWDecode") != std::string::npos))
                    errors << QStringLiteral("PDF/X does not permit LZW compression.");
                if (object.getKey("/Type").isNameAndEquals("/Font") &&
                    !object.getKey("/Subtype").isNameAndEquals("/Type0") &&
                    !object.getKey("/Subtype").isNameAndEquals("/Type3")) {
                    auto descriptor = object.getKey("/FontDescriptor");
                    if (!descriptor.getKey("/FontFile").isStream() && !descriptor.getKey("/FontFile2").isStream() &&
                        !descriptor.getKey("/FontFile3").isStream())
                        errors << QStringLiteral("PDF/X contains a font without embedded font data.");
                }
                for (const auto &key : object.getKeys())
                    inspect(object.getKey(key), depth + 1);
            };
            inspect(pdf.getRoot(), 0);
        }
        if (!pdf.getWarnings().empty())
            errors << QStringLiteral("The PDF parser reported structural warnings.");
    } catch (const std::exception &e) {
        errors << QString::fromUtf8(e.what());
    }
    errors.removeDuplicates();
    return errors;
}

QList<PrintPdf::Plate> PrintPdf::separations(const QString &pdfPath, qreal dpi, QString *error) {
    const QString gs = QStandardPaths::findExecutable(QStringLiteral("gs"));
    if (gs.isEmpty()) {
        if (error)
            *error = QStringLiteral("Ink plate proofs need Ghostscript (gs).");
        return {};
    }
    if (!std::isfinite(dpi) || dpi < 36 || dpi > 600) {
        if (error)
            *error = QStringLiteral("Ink plate proofs support 36–600 dpi.");
        return {};
    }
    try {
        QPDF pdf;
        pdf.processFile(pdfPath.toLocal8Bit().constData());
        QSet<QString> inks;
        std::set<QPDFObjGen> visited;int budget=100000;
        std::function<void(O,int)> inspect=[&](O object,int depth) {
            if(object.isIndirect()&&!visited.insert(object.getObjGen()).second)return;
            if(depth>64||--budget<0)throw std::runtime_error("Ink plate resource inspection exceeds its nesting or object limit.");
            if(object.isArray()) {
                if(object.getArrayNItems()>=2) {
                    const auto family=object.getArrayItem(0);auto names=object.getArrayItem(1);
                    if(family.isNameAndEquals("/Separation")&&names.isName())inks.insert(QString::fromStdString(names.getName()));
                    if(family.isNameAndEquals("/DeviceN")&&names.isArray())for(int i=0;i<names.getArrayNItems();++i)if(names.getArrayItem(i).isName())inks.insert(QString::fromStdString(names.getArrayItem(i).getName()));
                }
                for(int i=0;i<object.getArrayNItems();++i)inspect(object.getArrayItem(i),depth+1);
            } else if(object.isDictionary()||object.isStream()) {
                const auto dict=object.isStream()?object.getDict():object;
                const bool function=dict.getKey("/FunctionType").isInteger();
                for(const auto &key:dict.getKeys()) {
                    if(key=="/Parent")continue;
                    // Dense gradient/tint functions contain numeric tables,
                    // not colourants. Keep the resource budget for resource
                    // traversal; still inspect any other dictionary entries.
                    if(function && (key=="/Functions" || key=="/Bounds" || key=="/Encode" || key=="/Decode" ||
                        key=="/Domain" || key=="/Range" || key=="/C0" || key=="/C1" || key=="/Size"))continue;
                    inspect(dict.getKey(key),depth+1);
                }
            }
        };
        for(auto object:pdf.getAllObjects())inspect(object,0);
        for(const auto &name:{"/None","/All","/Cyan","/Magenta","/Yellow","/Black"})inks.remove(name);
        double pixels = 0;
        for (auto page : QPDFPageDocumentHelper(pdf).getAllPages()) {
            auto box = page.getMediaBox();
            if (!box.isArray() || box.getArrayNItems() != 4)
                throw std::runtime_error("Invalid PDF page bounds.");
            const double width = box.getArrayItem(2).getNumericValue() - box.getArrayItem(0).getNumericValue(),
                         height = box.getArrayItem(3).getNumericValue() - box.getArrayItem(1).getNumericValue();
            if (!std::isfinite(width) || !std::isfinite(height) || width <= 0 || height <= 0)
                throw std::runtime_error("Invalid PDF page bounds.");
            pixels += std::ceil(width * dpi / 72) * std::ceil(height * dpi / 72);
        }
        if (inks.size() > 32 || !std::isfinite(pixels) || pixels * (8 + inks.size()) > 256 * 1024 * 1024)
            throw std::runtime_error(
                "Ink plate proof exceeds the 256 MiB raster budget. Lower the dpi or select fewer pages.");
    } catch (const std::exception &e) {
        if (error)
            *error = QString::fromUtf8(e.what());
        return {};
    }
    QTemporaryDir dir;
    if (!dir.isValid()) {
        if (error)
            *error = QStringLiteral("Cannot create a plate proof folder.");
        return {};
    }
    QProcess process;
    process.setWorkingDirectory(dir.path());
#ifdef __linux__
    const pid_t parent = getpid();
    process.setChildProcessModifier([parent] {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent)
            _exit(125);
        struct rlimit limit{256 * 1024 * 1024, 256 * 1024 * 1024};
        setrlimit(RLIMIT_FSIZE, &limit);
    });
#endif
    process.start(gs, {QStringLiteral("-q"), QStringLiteral("-dSAFER"), QStringLiteral("-dBATCH"),
                       QStringLiteral("-dNOPAUSE"), QStringLiteral("-sDEVICE=tiffsep"), QStringLiteral("-dMaxSpots=32"),
                       QStringLiteral("-r%1").arg(dpi), QStringLiteral("-sOutputFile=plate-%03d.tif"),
                       QFileInfo(pdfPath).absoluteFilePath()});
    if (!process.waitForStarted(5000) || !process.waitForFinished(120000) ||
        process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        process.kill();
        process.waitForFinished(2000);
        if (error)
            *error = QStringLiteral("Ink plate proof failed: %1")
                         .arg(QString::fromUtf8(process.readAllStandardError()).right(2000));
        return {};
    }
    QList<Plate> plates;
    qint64 total = 0;
    const auto entries = QDir(dir.path()).entryInfoList({QStringLiteral("plate-*.tif")}, QDir::Files, QDir::Name);
    if (entries.size() > 4095) {
        if (error)
            *error = QStringLiteral("Too many plate proof files.");
        return {};
    }
    for (const auto &entry : entries) {
        total += entry.size();
        if (entry.isSymLink() || total > 256 * 1024 * 1024) {
            if (error)
                *error = QStringLiteral(
                    "Ink plate proof exceeds the 256 MiB output budget. Lower the dpi or select fewer pages.");
            return {};
        }
        QFile file(entry.filePath());
        if (!file.open(QIODevice::ReadOnly)) {
            if (error)
                *error = file.errorString();
            return {};
        }
        plates << Plate{entry.fileName(), file.readAll()};
    }
    if (plates.isEmpty() && error)
        *error = QStringLiteral("The RIP produced no plate proof files.");
    return plates;
}
