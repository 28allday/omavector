#include "painter.h"
#include "effects.h"
#include "svgfilters.h"
#include "geometry.h"
#include "skiapath.h"
#include <QGlyphRun>
#include <QHash>
#include <QRawFont>
#include <QThreadPool>
#include <QSemaphore>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include "color/colorpipeline.h"

namespace {
// Independent image rows, with detached output storage acquired by the caller.
// A separate bounded pool cannot deadlock behind an export task in Qt's global
// pool. Worker callbacks contain only pixel arithmetic and never submit work.
template<class Work> void pageRows(int height,int width,const Work &work, qint64 minPixels = 262144) {
    if(qint64(height)*width<minPixels || QThread::idealThreadCount()<2) {work(0,height);return;}
    static auto pool=[] {
        auto result=std::make_unique<QThreadPool>();
        result->setMaxThreadCount(std::clamp(QThread::idealThreadCount()-1,1,31));
        return result;
    }();
    const int byWork=int(std::max<qint64>(1,qint64(height)*width/(64*1024)));
    const int count=std::min({std::clamp(QThread::idealThreadCount(),1,32),byWork,height});
    QSemaphore complete;
    for(int i=1;i<count;++i)pool->start([&,i]{work(height*i/count,height*(i+1)/count);complete.release();});
    work(0,height/count);complete.acquire(count-1);
}

class RasterSurface final : public PaintSurface {
public:
    RasterSurface(const Painter &engine, QSize size, qreal dpr, bool coverage) : engine(engine) {
        // Qt's rotated linear-gradient fast path corrupts RGBA32F spans
        // (including alpha) in Qt 6.11. Masks are bounded 0..1 data, so use
        // 16-bit integer coverage, including its nested layers. Artwork
        // keeps float precision; Skia's float gradient path is unaffected.
        const auto *qt = dynamic_cast<const QtPainter *>(&engine);
        const auto *target = qt ? dynamic_cast<const QImage *>(qt->painter().device()) : nullptr;
        const bool mask16 = qt && (coverage || (target && target->format() == QImage::Format_RGBA64_Premultiplied));
        image = QImage(size, mask16 ? QImage::Format_RGBA64_Premultiplied : OmaColor::PaintFormat);
        if (image.isNull()) throw std::runtime_error("Cannot allocate a canvas layer");
        image.setDevicePixelRatio(dpr); image.fill(Qt::transparent);
    }
    std::unique_ptr<Painter> painter() override { return engine.layer(image); }
    const QImage *rasterImage() const override { return &image; }
    void applyEffect(const Effect &effect, qreal scale) override {
        Effects::applyRaster(image, effect, scale, [this](QImage &img, qreal sigma) { engine.blur(img, sigma); });
    }
    void applyPreviewEffect(const Effect &effect, qreal scale) override {
        Effects::applyRaster(image, effect, scale, [this](QImage &img, qreal sigma) { engine.blurPreview(img, sigma); });
    }
    void applySvgFilter(const SvgFilters::Request &filter, const QTransform &matrix) override {
        image = SvgFilters::apply(image, filter, matrix);
    }
    void transferSrgb(bool linearize) override {
        image = OmaColor::toPaintFormat(OmaColor::convert(image, linearize ? "sRGB" : "Linear sRGB", linearize ? "Linear sRGB" : "sRGB"));
    }
    void maskToAlpha(const std::array<float, 4> &weights, float backdrop, const QList<qreal> &transfer) override {
        if (image.format() != OmaColor::PaintFormat) image = OmaColor::toPaintFormat(std::move(image));
        const int w = image.width(), h = image.height();
        uchar *base = image.bits();
        const qsizetype stride = image.bytesPerLine();
        pageRows(h, w, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                auto *row = reinterpret_cast<float *>(base + y * stride);
                for (int x = 0; x < w; ++x) {
                    float *p = row + 4*x;
                    float l = std::clamp(weights[0]*p[0] + weights[1]*p[1] + weights[2]*p[2] + weights[3]*p[3] + backdrop*(1-p[3]), 0.f, 1.f);
                    if (std::isnan(l)) l = 0.f;   // not a number: no coverage, and never an index into the table
                    if (transfer.size() >= 2) {
                        const float at = l * (transfer.size()-1);
                        const int i = std::min(int(at), int(transfer.size()-2));
                        l = std::clamp(float(transfer[i] + (at-i)*(transfer[i+1]-transfer[i])), 0.f, 1.f);
                    }
                    std::fill_n(p, 4, l);
                }
            }
        }, 64 * 1024);
    }
private:
    const Painter &engine;
    QImage image;
};
}
void PaintSurface::applySvgFilter(const SvgFilters::Request &, const QTransform &) { throw std::runtime_error("SVG filters need an image layer"); }
std::unique_ptr<PaintSurface> Painter::makeSurface(QSize pixels, qreal dpr, bool coverage) const { return std::make_unique<RasterSurface>(*this, pixels, dpr, coverage); }
void Painter::drawSurface(const QPointF &at, const PaintSurface &surface) {
    const auto *image = surface.rasterImage();
    if (!image) throw std::runtime_error("Cannot composite a GPU layer with a CPU painter");
    drawImage(at, *image);
}

namespace {
std::array<float, 3> tableColor(const float *table, qsizetype stride, int edge, const float *pixel, bool linearInput) {
    std::array<float,3> at{},out{}; std::array<int,3> lo{};
    for(int k=0;k<3;++k){float c=std::clamp(pixel[k],0.f,1.f);at[k]=(linearInput?std::sqrt(c):c)*(edge-1);lo[k]=std::min(int(at[k]),edge-2);at[k]-=lo[k];}
    for(int b=0;b<2;++b)for(int g=0;g<2;++g)for(int rr=0;rr<2;++rr){
        const auto *sample=table+(lo[1]+g)*stride+4*(lo[0]+rr+(lo[2]+b)*edge);
        const float weight=(rr?at[0]:1-at[0])*(g?at[1]:1-at[1])*(b?at[2]:1-at[2]);
        for(int k=0;k<3;++k)out[k]+=sample[k]*weight;
    }return out;
}
auto pageConverter(const Painter::PageBlend &space) {
    const auto *toSource=reinterpret_cast<const float *>(space.toSource.constBits());
    const auto *toLinear=reinterpret_cast<const float *>(space.toLinear.constBits());
    const auto sourceStride=space.toSource.bytesPerLine()/sizeof(float), linearStride=space.toLinear.bytesPerLine()/sizeof(float);
    // Flat paper/background spans repeat identical input colours. Keep the
    // foreground, backdrop and result slots separate; their alternating
    // conversions must not evict each other. No quantisation or LUT changes.
    struct Converted { std::array<float,3> input{}, output{}; bool valid=false; };
    return [=, &space, converted=std::array<Converted,3>{}](const float *pixel, bool source, int slot) mutable {
        auto &entry=converted[slot];
        if(entry.valid && std::equal(entry.input.begin(),entry.input.end(),pixel))return entry.output;
        std::copy_n(pixel,3,entry.input.begin());entry.valid=true;
        if (!space.srgbTransfer) {
            entry.output=tableColor(source?toSource:toLinear,source?sourceStride:linearStride,space.edge,pixel,source);
            return entry.output;
        }
        std::array<float,3> out;
        const bool decode = (space.srgbTransfer > 0) == source;
        for (int k=0;k<3;++k) { const float v=std::clamp(pixel[k],0.f,1.f);
            out[k]=decode ? (v<=.04045f?v/12.92f:std::pow((v+.055f)/1.055f,2.4f)) : (v<=.0031308f?v*12.92f:1.055f*std::pow(v,1/2.4f)-.055f); }
        entry.output=out;return out;
    };
}
void composePageOver(const QImage &front,QImage &out,const Painter::PageBlend &space) {
    Q_ASSERT(front.format()==OmaColor::PaintFormat && out.format()==OmaColor::PaintFormat && front.size()==out.size());
    auto *output=out.bits();const auto outputStride=out.bytesPerLine();
    const auto *input=front.constBits();const auto inputStride=front.bytesPerLine();
    pageRows(out.height(),out.width(),[&](int first,int end) {
      auto convert=pageConverter(space);
      for(int y=first;y<end;++y){auto *dst=reinterpret_cast<float *>(output+y*outputStride);const auto *src=reinterpret_cast<const float *>(input+y*inputStride);
        for(int x=0;x<out.width();++x,dst+=4,src+=4){
            if(src[3]<=1e-8f)continue;
            // An opaque source replaces the backdrop completely. Keep both
            // colour conversions, but avoid unpremultiplying and converting
            // backdrop pixels that have zero contribution to the result.
            if(src[3]==1.f) {
                const auto fc=space.sourceComponents ? std::array<float,3>{src[0],src[1],src[2]} : convert(src,true,0);
                const auto linear=convert(fc.data(),false,2);
                std::copy(linear.begin(),linear.end(),dst);dst[3]=1.f;
                continue;
            }
            float f[3],b[3];for(int k=0;k<3;++k){f[k]=src[k]/src[3];b[k]=dst[3]>1e-8f?dst[k]/dst[3]:0;}
            const auto fc=space.sourceComponents ? std::array<float,3>{f[0],f[1],f[2]} : convert(f,true,0);
            const auto bc=convert(b,true,1);
            const float alpha=src[3]+dst[3]*(1-src[3]);float mixed[3];
            for(int k=0;k<3;++k)mixed[k]=(fc[k]*src[3]+bc[k]*dst[3]*(1-src[3]))/alpha;
            const auto linear=convert(mixed,false,2);
            for(int k=0;k<3;++k)dst[k]=linear[k]*alpha;dst[3]=alpha;
        }
      }
    });
}
// Accept ownership of temporary backdrop crops. Keeping a const reference
// here forces another full float-image copy when the output detaches.
QImage composePageImage(const QImage &foreground,QImage backdrop,const Painter::PageBlend &space,QPainter::CompositionMode mode) {
    if (mode != QPainter::CompositionMode_SourceOver) {
        auto map = [&](QImage image, bool source) {
            image=OmaColor::toPaintFormat(std::move(image));
            auto *bits=image.bits();const auto stride=image.bytesPerLine();
            pageRows(image.height(),image.width(),[&](int first,int end) {
              auto convert=pageConverter(space);
              for(int y=first;y<end;++y) { auto *p=reinterpret_cast<float *>(bits+y*stride);
                for(int x=0;x<image.width();++x,p+=4) if(p[3]>1e-8f) {
                    float straight[3];for(int k=0;k<3;++k)straight[k]=p[k]/p[3];
                    const auto c=convert(straight,source,source?0:2);for(int k=0;k<3;++k)p[k]=c[k]*p[3];
                }
              }
            });return image;
        };
        QImage mixed=map(backdrop,true), front=space.sourceComponents ? OmaColor::toPaintFormat(foreground) : map(foreground,true);
        // These are equal-sized pixel buffers, irrespective of any display
        // DPR inherited by the backdrop crop. Mix one pixel into one pixel,
        // then restore the output metadata for callers that retain it.
        const auto dpr=mixed.devicePixelRatio();mixed.setDevicePixelRatio(1);front.setDevicePixelRatio(1);
        { QtPainter painter(mixed); painter.setBlend(mode); painter.drawImage(QPointF(),front); }
        mixed=map(mixed,false);mixed.setDevicePixelRatio(dpr);
        const auto original=OmaColor::toPaintFormat(backdrop);
        for(int y=0;y<mixed.height();++y) {auto *d=reinterpret_cast<float *>(mixed.scanLine(y));const auto *s=reinterpret_cast<const float *>(front.constScanLine(y));const auto *b=reinterpret_cast<const float *>(original.constScanLine(y));
            for(int x=0;x<mixed.width();++x,d+=4,s+=4,b+=4)if(s[3]<=1e-8f)std::copy_n(b,4,d);}
        return mixed;
    }
    QImage out=OmaColor::toPaintFormat(std::move(backdrop));const auto front=OmaColor::toPaintFormat(foreground);
    composePageOver(front,out,space);return out;
}
}
void Painter::composePageSourceOver(const QImage &front,QImage &out,const PageBlend &space) {
    composePageOver(front,out,space);
}
QImage Painter::composePage(const QImage &foreground,const QImage &backdrop,const PageBlend &space,QPainter::CompositionMode mode) {
    return composePageImage(foreground,backdrop,space,mode);
}
bool Painter::drawPageImage(QImage &target,const QRectF &destination,const QImage &image,QPainter::CompositionMode mode) {
    if(!pageBlend.active()||image.isNull())return false;
    const auto dpr=devicePixelRatio();const auto world=transform()*QTransform::fromScale(dpr,dpr);
    const auto bounds=world.mapRect(destination).toAlignedRect().intersected(target.rect());if(bounds.isEmpty())return true;
    // At one source pixel per device pixel, Qt's image draw only places the
    // pixels. Reuse their storage when the engine can prove the exact clip and
    // non-aliasing destination. Table composition also erases the signed-zero
    // difference between Source sampling and SourceOver onto transparency.
    if (!qEnvironmentVariableIsSet("OMAVECTOR_NO_CPU_PAGE_VIEW") && !pageBlend.srgbTransfer
        && mode==QPainter::CompositionMode_SourceOver && opacity()==1
        && image.format()==OmaColor::PaintFormat && world.type()<=QTransform::TxScale
        && world.m11()>0 && world.m22()>0
        && world.m11()*destination.width()/image.width()==1
        && world.m22()*destination.height()/image.height()==1) {
        const auto at=world.map(destination.topLeft())-QPointF(bounds.topLeft());
        // Qt's translation blit rounds with qRound. Its scaled-image span
        // path uses floor(v+.5), even when the resulting pixel scale is one.
        // Work in the same cropped foreground coordinates as that draw.
        const auto round=[&](qreal v){return world.type()<=QTransform::TxTranslate?qRound(v):int(std::floor(v+.5));};
        if (std::isfinite(at.x()) && std::isfinite(at.y())
            && at.x()>std::numeric_limits<int>::min()+1. && at.y()>std::numeric_limits<int>::min()+1.
            && at.x()<std::numeric_limits<int>::max()-image.width()-qreal(bounds.x())
            && at.y()<std::numeric_limits<int>::max()-image.height()-qreal(bounds.y())) {
            const QRect placed(bounds.topLeft()+QPoint(round(at.x()),round(at.y())),image.size());
            if(composePageTarget(image,placed,mode)) {
                if(qEnvironmentVariableIsSet("OMAVECTOR_TRACE_CPU_PAGE_VIEW"))qWarning("CPU-PAGE-VIEW");
                return true;
            }
        }
    }
    QImage front(bounds.size(),OmaColor::PaintFormat);front.fill(Qt::transparent);
    // The temporary foreground starts transparent. Source sampling avoids a
    // second SourceOver operation before the actual page composition. Its
    // signed zeroes are equivalent through the table interpolator; the exact
    // sRGB transfer path can preserve their signs, so retains SourceOver.
    const bool sourceSample=!pageBlend.srgbTransfer && mode==QPainter::CompositionMode_SourceOver
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_CPU_PAGE_SOURCE");
    {QPainter p(&front);p.setRenderHint(QPainter::SmoothPixmapTransform,smoothImages());p.setOpacity(opacity());
        if(sourceSample)p.setCompositionMode(QPainter::CompositionMode_Source);
        p.setTransform(world*QTransform::fromTranslate(-bounds.x(),-bounds.y()));p.drawImage(destination,image);}
    if(sourceSample && qEnvironmentVariableIsSet("OMAVECTOR_TRACE_CPU_PAGE_SOURCE"))qWarning("CPU-PAGE-SOURCE");
    if (composePageTarget(front,bounds,mode)) return true;
    const auto result=composePageImage(front,target.copy(bounds),pageBlend,mode);
    if(drawPageResult(bounds.topLeft(),result))return true;
    const auto saved=pageBlend;pageBlend={};save();setTransform(QTransform());setOpacity(1);setBlend(QPainter::CompositionMode_Source);
    drawImage(QRectF(bounds.x()/dpr,bounds.y()/dpr,bounds.width()/dpr,bounds.height()/dpr),result);restore();pageBlend=saved;return true;
}
QtPainter::QtPainter(QPainter &p) : m_p(&p) {}
QtPainter::QtPainter(QImage &target) : m_own(std::make_unique<QPainter>(&target)), m_p(m_own.get()) {}
QtPainter::~QtPainter() { if (m_own && m_own->isActive()) m_own->end(); }

namespace {
// The non-separable blend functions of PDF 32000-1 §11.3.5.3 (the ones CSS
// mix-blend-mode names hue, saturation, color and luminosity).
struct Rgb { float r, g, b; };
float lum(const Rgb &c) { return 0.3f * c.r + 0.59f * c.g + 0.11f * c.b; }
Rgb clipColor(Rgb c) {
    const float l = lum(c), low = std::min({c.r, c.g, c.b}), high = std::max({c.r, c.g, c.b});
    if (low < 0) { const float d = l - low; c = {l + (c.r - l) * l / d, l + (c.g - l) * l / d, l + (c.b - l) * l / d}; }
    if (high > 1) { const float d = high - l; c = {l + (c.r - l) * (1 - l) / d, l + (c.g - l) * (1 - l) / d, l + (c.b - l) * (1 - l) / d}; }
    return c;
}
Rgb setLum(const Rgb &c, float l) { const float d = l - lum(c); return clipColor({c.r + d, c.g + d, c.b + d}); }
float sat(const Rgb &c) { return std::max({c.r, c.g, c.b}) - std::min({c.r, c.g, c.b}); }
Rgb setSat(Rgb c, float s) {
    float *v[3] = {&c.r, &c.g, &c.b};
    std::sort(v, v + 3, [](const float *a, const float *b) { return *a < *b; });
    if (*v[2] > *v[0]) { *v[1] = (*v[1] - *v[0]) * s / (*v[2] - *v[0]); *v[2] = s; }
    else *v[1] = *v[2] = 0;
    *v[0] = 0;
    return c;
}
Rgb blendNonSeparable(QPainter::CompositionMode mode, const Rgb &backdrop, const Rgb &source) {
    if (mode == BlendCarrier::Hue) return setLum(setSat(source, sat(backdrop)), lum(backdrop));
    if (mode == BlendCarrier::Saturation) return setLum(setSat(backdrop, sat(source)), lum(backdrop));
    if (mode == BlendCarrier::Color) return setLum(source, lum(backdrop));
    return setLum(backdrop, lum(source));   // Luminosity
}
}

bool QtPainter::drawNonSeparable(const QRectF &local, const std::function<void(QPainter &)> &draw) {
    if (!BlendCarrier::isNonSeparable(m_blend)) return false;
    auto *target = dynamic_cast<QImage *>(m_p->device());
    if (!target || target->format() != OmaColor::PaintFormat) return false;   // nothing to read the backdrop from: Normal
    const qreal dpr = devicePixelRatio();
    const QTransform world = transform() * QTransform::fromScale(dpr, dpr);
    const QRect bounds = world.mapRect(local).adjusted(-2, -2, 2, 2).toAlignedRect().intersected(target->rect());
    if (bounds.isEmpty()) return true;
    QImage front(bounds.size(), OmaColor::PaintFormat);
    if (front.isNull()) return false;
    front.fill(Qt::transparent);
    {
        QPainter q(&front);
        q.setRenderHints(m_p->renderHints());
        q.setOpacity(m_p->opacity());
        q.setTransform(world * QTransform::fromTranslate(-bounds.x(), -bounds.y()));
        if (m_p->hasClipping()) q.setClipPath(m_p->clipPath());
        draw(q);
    }
    QImage back = target->copy(bounds);
    for (int y = 0; y < bounds.height(); ++y) {
        const float *s = reinterpret_cast<const float *>(front.constScanLine(y));
        float *b = reinterpret_cast<float *>(back.scanLine(y));
        for (int x = 0; x < bounds.width(); ++x, s += 4, b += 4) {
            const float as = s[3], ab = b[3];
            if (as <= 0) continue;
            if (ab <= 0) { b[0] = s[0]; b[1] = s[1]; b[2] = s[2]; b[3] = as; continue; }
            const Rgb cs{s[0] / as, s[1] / as, s[2] / as}, cb{b[0] / ab, b[1] / ab, b[2] / ab};
            const Rgb mixed = blendNonSeparable(m_blend, cb, cs);
            // Source over backdrop, with the blended colour where both cover.
            b[0] = as * (1 - ab) * cs.r + as * ab * mixed.r + (1 - as) * ab * cb.r;
            b[1] = as * (1 - ab) * cs.g + as * ab * mixed.g + (1 - as) * ab * cb.g;
            b[2] = as * (1 - ab) * cs.b + as * ab * mixed.b + (1 - as) * ab * cb.b;
            b[3] = as + ab - as * ab;
        }
    }
    m_p->save();
    m_p->resetTransform(); m_p->setClipping(false); m_p->setOpacity(1); m_p->setCompositionMode(QPainter::CompositionMode_Source);
    m_p->drawImage(QRectF(bounds.x() / dpr, bounds.y() / dpr, bounds.width() / dpr, bounds.height() / dpr), back);
    m_p->restore();
    return true;
}

void QtPainter::save() { m_p->save(); m_blendStack << m_blend; }
void QtPainter::restore() { m_p->restore(); if (!m_blendStack.isEmpty()) m_blend = m_blendStack.takeLast(); }
QTransform QtPainter::transform() const { return m_p->worldTransform(); }
void QtPainter::setTransform(const QTransform &t, bool combine) { m_p->setWorldTransform(t, combine); }
qreal QtPainter::opacity() const { return m_p->opacity(); }
void QtPainter::setOpacity(qreal o) { m_p->setOpacity(o); }
void QtPainter::setBlend(QPainter::CompositionMode mode) {
    m_blend = mode;
    m_p->setCompositionMode(BlendCarrier::isNonSeparable(mode) ? QPainter::CompositionMode_SourceOver : mode);
}
void QtPainter::clipRect(const QRectF &r) { m_p->setClipRect(r, Qt::IntersectClip); }
void QtPainter::fillPath(const QPainterPath &path, const QBrush &brush) {
    if (drawNonSeparable(path.boundingRect(), [&](QPainter &q) { q.fillPath(path, brush); })) return;
    m_p->fillPath(path, brush);
}
QRectF glyphRunInk(const QGlyphRun &run) {
    const QRawFont raw = run.rawFont();
    const QList<quint32> glyphs = run.glyphIndexes();
    const QList<QPointF> at = run.positions();
    QRectF ink;
    for (qsizetype i = 0; i < glyphs.size() && i < at.size(); ++i) ink |= raw.boundingRect(glyphs[i]).translated(at[i]);
    return ink;
}
namespace {
// Qt's ToUnicode map gives a glyph the lowest character that reaches it.
// A Kangxi radical is drawn with its ideograph's glyph and sorts before it:
// the ideographs that one could stand in for.
const QHash<char16_t, char16_t> &radicals() {
    static const QHash<char16_t, char16_t> table = [] {
        QHash<char16_t, char16_t> out;
        for (char16_t u = 0x2E80; u <= 0x2FDF; ++u) { const QString d = QChar(u).decomposition(); if (d.size() == 1) out.insert(d[0].unicode(), u); }
        return out;
    }();
    return table;
}
}
namespace {
// The character Qt's ToUnicode map names for a glyph: the lowest one whose
// nominal glyph it is. One pass over the Basic Multilingual Plane per font.
char16_t lowestCharacter(const QRawFont &raw, quint32 glyph) {
    thread_local QHash<QString, QHash<quint32, char16_t>> fonts;
    const QString key = raw.familyName() + QLatin1Char('|') + raw.styleName() + QLatin1Char('|') + QString::number(raw.weight())
        + QLatin1Char('|') + QString::number(int(raw.style())) + QLatin1Char('|') + QString::number(qHash(raw.fontTable("head")));
    auto it = fonts.find(key);
    if (it == fonts.end()) {
        if (fonts.size() > 64) fonts.clear();
        QList<QChar> characters; characters.reserve(0x10000 - 0x800);
        // Control characters are left out: a tab is drawn with the space's
        // glyph, and a space must still read back as a space.
        for (uint u = 0x20; u < 0x10000; ++u) if ((u < 0x7F || u > 0x9F) && (u < 0xD800 || u > 0xDFFF)) characters.append(QChar(u));
        QList<quint32> indexes(characters.size(), 0); int count = int(indexes.size());
        QHash<quint32, char16_t> lowest;
        if (raw.glyphIndexesForChars(characters.constData(), int(characters.size()), indexes.data(), &count))
            for (int i = 0; i < count && i < characters.size(); ++i)
                if (indexes[i] && !lowest.contains(indexes[i])) lowest.insert(indexes[i], characters[i].unicode());
        it = fonts.insert(key, lowest);
    }
    return it->value(glyph, 0);
}
}
GlyphRunText glyphRunActualText(const QGlyphRun &run, const QStringList &glyphText) {
    const QList<quint32> glyphs = run.glyphIndexes();
    if (glyphText.size() != glyphs.size()) return {};
    // A run that spells nothing of its own (a second drawing of the same
    // characters) has nothing to say; the font's map applies.
    if (std::all_of(glyphText.cbegin(), glyphText.cend(), [](const QString &g) { return g.isEmpty(); })) return {};
    const QRawFont raw = run.rawFont();
    for (qsizetype i = 0; i < glyphs.size(); ++i) {
        const QString &chars = glyphText[i];
        const auto readsBack = [&] {
            if (chars.size() != 1 || raw.glyphIndexesForString(chars) != QList<quint32>{glyphs[i]}) return false;
            const auto radical = radicals().constFind(chars[0].unicode());
            if (radical != radicals().constEnd() && raw.glyphIndexesForString(QString(QChar(*radical))) == QList<quint32>{glyphs[i]}) return false;
            // Any other glyph two characters share: a closing quotation mark
            // drawn with the glyph of U+02EE would be read back as that.
            return lowestCharacter(raw, glyphs[i]) == chars[0].unicode();
        };
        if (readsBack()) continue;
        if (!run.isRightToLeft()) return {glyphText, true};
        // Poppler (pdftotext, Evince, Okular) sets out a right-to-left span's
        // characters left to right and then reads the line from the right,
        // unless every one is a right-to-left letter; and it reads a span
        // over several right-to-left glyphs out of order. So each glyph has
        // its own span, and a letter with its combining mark goes in that
        // order, so it reads back logically.
        GlyphRunText out{glyphText, false};
        for (QString &text : out.glyphs) {
            const QList<uint> points = text.toUcs4();
            if (points.size() < 2 || std::all_of(points.cbegin(), points.cend(), [](uint u) { const auto d = QChar::direction(u); return d == QChar::DirR || d == QChar::DirAL; })) continue;
            QList<uint> reversed(points.crbegin(), points.crend());
            text = QString::fromUcs4(reversed.constData(), reversed.size());
        }
        return out;
    }
    return {};
}
void QtPainter::drawGlyphRun(const QGlyphRun &run, const QPointF &origin, const QColor &color, const QStringList &glyphText) {
    // A run wholly outside the page (and its clip) draws nothing, and must not
    // bring its font into the file.
    if (const QPaintDevice *device = m_p->device()) {
        QRectF visible(0, 0, device->width(), device->height());
        if (m_p->hasClipping()) visible &= m_p->worldTransform().mapRect(m_p->clipBoundingRect());
        if (!m_p->worldTransform().mapRect(glyphRunInk(run).translated(origin)).intersects(visible)) return;
    }
    if (!drawNonSeparable(glyphRunInk(run).translated(origin), [&](QPainter &q) { q.setPen(color); q.setBrush(Qt::NoBrush); q.drawGlyphRun(origin, run); })) {
        m_p->save(); m_p->setPen(color); m_p->setBrush(Qt::NoBrush); m_p->drawGlyphRun(origin, run); m_p->restore();
    }
    if (m_runs) { m_runs->actualText << glyphRunActualText(run, glyphText); if (!m_runs->fonts.contains(run.rawFont())) m_runs->fonts << run.rawFont(); }
}
void QtPainter::strokePath(const QPainterPath &path, const QPen &pen, const QList<bool> &closedContours) {
    // Qt's stroker offsets curves through chords: a curved stroke comes out
    // about 4% thin, worse when it is a pixel wide. Skia's outline is exact
    // and is what the canvas draws. Vector targets keep real strokes.
    const bool raster=m_p->device() && m_p->device()->devType()==QInternal::Image;
    bool curved=false;
    for (int i=0; exactStrokes && raster && i<path.elementCount() && !curved; ++i) curved=path.elementAt(i).type==QPainterPath::CurveToElement;
    if ((pen.style()==Qt::CustomDashLine || curved || Geometry::hasOpenLoops(path,closedContours)) && !pen.isCosmetic() && pen.widthF()>0) {
        StrokeStyle stroke; stroke.width=pen.widthF(); stroke.cap=pen.capStyle(); stroke.join=pen.joinStyle(); stroke.miter=pen.miterLimit();
        for (qreal v:pen.dashPattern()) stroke.dash.append(v*stroke.width);
        stroke.dashOffset=pen.dashOffset()*stroke.width;
        if (curved && SkiaPath::available()) {
            bool ok=false; const QPainterPath outline=SkiaPath::strokeOutline(path,stroke,&ok,closedContours);
            if (ok) { fillPath(outline,pen.brush()); return; }
        }
        fillPath(Geometry::strokeOutline(path,stroke,closedContours),pen.brush());
        return;
    }
    const qreal reach = std::max<qreal>(1, pen.widthF()) * std::max<qreal>(1, pen.miterLimit());
    if (drawNonSeparable(path.boundingRect().adjusted(-reach, -reach, reach, reach), [&](QPainter &q) { q.strokePath(path, pen); })) return;
    m_p->strokePath(path, pen);
}
void QtPainter::drawImage(const QRectF &dest, const QImage &img) {
    if(auto *target=dynamic_cast<QImage *>(m_p->device()))if(drawPageImage(*target,dest,img,m_blend))return;
    if (drawNonSeparable(dest, [&](QPainter &q) { q.drawImage(dest, img); })) return;
    m_p->drawImage(dest, img);
}
void QtPainter::setAntialias(bool on) { m_p->setRenderHint(QPainter::Antialiasing, on); m_p->setRenderHint(QPainter::TextAntialiasing, on); }
bool QtPainter::antialias() const { return m_p->testRenderHint(QPainter::Antialiasing); }
void QtPainter::setSmoothImages(bool on) { m_p->setRenderHint(QPainter::SmoothPixmapTransform, on); }
bool QtPainter::smoothImages() const { return m_p->testRenderHint(QPainter::SmoothPixmapTransform); }
QSizeF QtPainter::deviceSize() const {
    const qreal dpr = devicePixelRatio();
    return QSizeF(m_p->device()->width() / dpr, m_p->device()->height() / dpr);
}
qreal QtPainter::devicePixelRatio() const { return std::max<qreal>(m_p->device()->devicePixelRatio(), 1.0); }
std::unique_ptr<Painter> QtPainter::layer(QImage &target) const {
    auto lp = std::make_unique<QtPainter>(target);
    lp->setAntialias(antialias());
    lp->setSmoothImages(smoothImages());
    lp->exactStrokes = exactStrokes;
    return lp;
}
void QtPainter::blur(QImage &img, qreal sigmaPx) const { Effects::gaussianBlur(img, sigmaPx); }
