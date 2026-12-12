#include "color/colorpipeline.h"
#include "skiapainter.h"
#include <QtGui/private/qbezier_p.h>
#include <QtGui/private/qoutlinemapper_p.h>
#include "mesh.h"
#include "freeform.h"
#include "effects.h"
#include "skiapath.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <QCache>
#include <QHash>
#include <QSet>
#include <QDataStream>
#include <QThreadPool>
#include <QSemaphore>
#include <mutex>
#include <functional>
#include <exception>
#ifdef HAVE_SKIA_VULKAN
#include "skiagpusurface.h"
#endif

#ifdef HAVE_SKIA
#include "include/core/SkBlendMode.h"
#include "include/core/SkPicture.h"
#include "include/core/SkPictureRecorder.h"
#include "include/core/SkBBHFactory.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkColorFilter.h"
#include "include/core/SkImage.h"
#include "include/core/SkGraphics.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPath.h"
#include "include/core/SkPathBuilder.h"
#include "include/core/SkPixmap.h"
#include "include/core/SkSamplingOptions.h"
#include "include/core/SkShader.h"
#include "include/core/SkSpan.h"
#include "include/core/SkSurface.h"
#include "include/core/SkTileMode.h"
#include "include/effects/SkDashPathEffect.h"
#include "include/effects/SkGradient.h"
#include "include/effects/SkImageFilters.h"
#include "include/effects/SkRuntimeEffect.h"
#include "include/core/SkBlender.h"
#include "include/core/SkData.h"
#include "include/core/SkMesh.h"
#include "include/gpu/ganesh/SkMeshGanesh.h"
#include "include/gpu/ganesh/GrDirectContext.h"
#include "include/gpu/ganesh/GrRecordingContext.h"
#include <QDebug>
#include <vector>

namespace {

// Qt's row-vector convention (x' = m11 x + m21 y + m31) laid into Skia's
// column form.
SkMatrix toSk(const QTransform &t) {
    return SkMatrix::MakeAll(t.m11(), t.m21(), t.m31(),
                             t.m12(), t.m22(), t.m32(),
                             t.m13(), t.m23(), t.m33());
}
SkRect toSk(const QRectF &r) { return SkRect::MakeXYWH(r.x(), r.y(), r.width(), r.height()); }
SkPoint toSk(const QPointF &p) { return SkPoint::Make(p.x(), p.y()); }
SkColor4f toSk(const QColor &c) { return SkColor4f{float(c.redF()), float(c.greenF()), float(c.blueF()), float(c.alphaF())}; }

SkBlendMode toSk(QPainter::CompositionMode m) {
    switch (m) {
    case QPainter::CompositionMode_Multiply: return SkBlendMode::kMultiply;
    case QPainter::CompositionMode_Screen: return SkBlendMode::kScreen;
    case QPainter::CompositionMode_Overlay: return SkBlendMode::kOverlay;
    case QPainter::CompositionMode_Darken: return SkBlendMode::kDarken;
    case QPainter::CompositionMode_Lighten: return SkBlendMode::kLighten;
    case QPainter::CompositionMode_ColorDodge: return SkBlendMode::kColorDodge;
    case QPainter::CompositionMode_ColorBurn: return SkBlendMode::kColorBurn;
    case QPainter::CompositionMode_HardLight: return SkBlendMode::kHardLight;
    case QPainter::CompositionMode_SoftLight: return SkBlendMode::kSoftLight;
    case QPainter::CompositionMode_Difference: return SkBlendMode::kDifference;
    case QPainter::CompositionMode_Exclusion: return SkBlendMode::kExclusion;
    case BlendCarrier::Hue: return SkBlendMode::kHue;
    case BlendCarrier::Saturation: return SkBlendMode::kSaturation;
    case BlendCarrier::Color: return SkBlendMode::kColor;
    case BlendCarrier::Luminosity: return SkBlendMode::kLuminosity;
    case QPainter::CompositionMode_DestinationIn: return SkBlendMode::kDstIn;
    case QPainter::CompositionMode_DestinationOut: return SkBlendMode::kDstOut;
    case QPainter::CompositionMode_SourceIn: return SkBlendMode::kSrcIn;
    case QPainter::CompositionMode_Source: return SkBlendMode::kSrc;
    case QPainter::CompositionMode_Clear: return SkBlendMode::kClear;
    default: return SkBlendMode::kSrcOver;
    }
}

SkTileMode toSk(QGradient::Spread s) {
    return s == QGradient::ReflectSpread ? SkTileMode::kMirror : s == QGradient::RepeatSpread ? SkTileMode::kRepeat : SkTileMode::kClamp;
}

void componentBlend(SkPaint &paint, SkBlendMode mode, bool precise) {
    const int index=mode==SkBlendMode::kHue?0:mode==SkBlendMode::kSaturation?1:mode==SkBlendMode::kColor?2:mode==SkBlendMode::kLuminosity?3:-1;
    if(!precise || index<0){paint.setBlendMode(mode);return;}
    // Skia's ordinary HSL blender uses a half-float saturation epsilon.
    // In retained ICC components even a small chroma can define a vivid hue;
    // use the PDF arithmetic at full precision, without that approximation.
    static const auto effect=SkRuntimeEffect::MakeForBlender(SkString(R"(
        uniform int mode;
        float lum(float3 c) { return dot(c,float3(.30,.59,.11)); }
        float sat(float3 c) { return max(max(c.r,c.g),c.b)-min(min(c.r,c.g),c.b); }
        float3 setSat(float3 c,float s) {
            float lo=min(min(c.r,c.g),c.b),hi=max(max(c.r,c.g),c.b);
            return hi>lo?(c-lo)*s/(hi-lo):float3(0);
        }
        float3 setLum(float3 c,float l) {
            c+=l-lum(c);
            float lo=min(min(c.r,c.g),c.b),hi=max(max(c.r,c.g),c.b);
            if(lo<0)c=l+(c-l)*l/(l-lo);
            if(hi>1)c=l+(c-l)*(1-l)/(hi-l);
            return c;
        }
        float4 main(float4 src,float4 dst) {
            float3 s=src.a>0?src.rgb/src.a:float3(0);
            float3 b=dst.a>0?dst.rgb/dst.a:float3(0);
            float3 mixed=mode==0?setLum(setSat(s,sat(b)),lum(b)):
                         mode==1?setLum(setSat(b,sat(s)),lum(b)):
                         mode==2?setLum(s,lum(b)):setLum(b,lum(s));
            return float4(src.rgb*(1-dst.a)+dst.rgb*(1-src.a)+mixed*(src.a*dst.a),
                          src.a+dst.a-src.a*dst.a);
        }
    )")).effect;
    if(!effect)throw std::runtime_error("Cannot prepare precise PDF RGB blending");
    static const auto blenders=[] {
        std::array<sk_sp<SkBlender>,4> result;
        for(int i=0;i<4;++i){SkRuntimeBlendBuilder builder(effect);builder.uniform("mode")=i;result[i]=builder.makeBlender();}
        return result;
    }();
    if(!blenders[index])throw std::runtime_error("Cannot create precise PDF RGB blender");
    paint.setBlender(blenders[index]);
}

// Share QImage pixels with Skia and retain them through deferred GPU uploads.
// Convert only formats that Skia cannot read directly. Stable image identities
// allow Ganesh to reuse the uploaded texture across scene repaints.
sk_sp<SkImage> wrapImage(const QImage &img, QImage &keep, bool gpu = false, bool precise = false) {
    static thread_local QCache<QPair<qint64, int>, sk_sp<SkImage>> cache(256 * 1024);
    const QPair<qint64, int> key{img.cacheKey(), int(gpu)+2*int(precise)};
    if (auto *hit = cache.object(key)) return *hit;
    keep = img;
    // Stock Ganesh's Vulkan backend cannot sample RGBA32F. Its implicit fallback
    // would quantize/clamp to RGBA8, losing linear and out-of-gamut values.
    // Convert once to the supported floating-point texture format instead.
    // Precise PDF groups have already checked the patched backend capability.
    if (gpu && !precise && (keep.format() == QImage::Format_RGBA32FPx4_Premultiplied || keep.format() == QImage::Format_RGBA32FPx4 || keep.format()==QImage::Format_RGBX32FPx4))
        keep = keep.convertToFormat(QImage::Format_RGBA16FPx4_Premultiplied);
    SkAlphaType at = kPremul_SkAlphaType;
    SkColorType ct = kBGRA_8888_SkColorType;
    switch (keep.format()) {
    case QImage::Format_RGBX16FPx4: ct = kRGBA_F16_SkColorType; at = kOpaque_SkAlphaType; break;
    case QImage::Format_RGBX32FPx4: ct = kRGBA_F32_SkColorType; at = kOpaque_SkAlphaType; break;
    case QImage::Format_RGBA16FPx4_Premultiplied: ct = kRGBA_F16_SkColorType; break;
    case QImage::Format_RGBA16FPx4: ct = kRGBA_F16_SkColorType; at = kUnpremul_SkAlphaType; break;
    case QImage::Format_RGBA32FPx4_Premultiplied: ct = kRGBA_F32_SkColorType; break;
    case QImage::Format_RGBA32FPx4: ct = kRGBA_F32_SkColorType; at = kUnpremul_SkAlphaType; break;
    case QImage::Format_ARGB32_Premultiplied: break;
    case QImage::Format_ARGB32: at = kUnpremul_SkAlphaType; break;
    case QImage::Format_RGB32: at = kOpaque_SkAlphaType; break;
    default: keep = keep.convertToFormat(QImage::Format_ARGB32_Premultiplied); break;
    }
    if (keep.isNull()) return nullptr;
    const SkImageInfo info = SkImageInfo::Make(keep.width(), keep.height(), ct, at);
    SkPixmap pm(info, keep.constBits(), keep.bytesPerLine());
    // Deferred Vulkan draws retain the implicitly shared pixel storage until
    // Skia has uploaded it. A stable image identity also reuses texture uploads.
    auto result = SkImages::RasterFromPixmap(pm, [](const void *, void *ctx) { delete static_cast<QImage *>(ctx); }, new QImage(keep));
    if (result) cache.insert(key, new sk_sp<SkImage>(result), std::max<qint64>(1, keep.sizeInBytes()/1024));
    return result;
}

#ifdef HAVE_SKIA_VULKAN
// Pattern tiles drawn and kept on the graphics card. A QBrush cannot carry a
// texture, so a tile's brush holds a one-pixel token image whose identity
// finds the tile again when the brush comes back to be painted with.
struct GpuTile {
    sk_sp<SkImage> image;
    QImage token;
    ~GpuTile();
};
// Declared before the cache: its entries unregister here as they are evicted.
thread_local QHash<qint64, const GpuTile *> g_tileTokens;
thread_local QCache<QString, GpuTile> g_gpuTiles(64 * 1024);
thread_local GrDirectContext *g_tileContext = nullptr;
GpuTile::~GpuTile() { g_tileTokens.remove(token.cacheKey()); }
#endif

} // namespace

struct SkiaPainter::Impl {
    Impl() {
        // Select Skia's raster routines for the runtime CPU, including headless
        // exports and workers that construct a painter without the application.
        // Skia's initializer is thread-safe and retains its baseline fallback.
        static const bool initialized = [] { SkGraphics::Init(); return true; }();
        (void)initialized;
    }
    struct State {
        QTransform world;
        qreal opacity = 1;
        SkBlendMode blend = SkBlendMode::kSrcOver;
        bool aa = true;
        bool smooth = true;
    };
    QImage *img = nullptr;
    QSize pixels;
    bool gpu = false;
    bool precise = false;
#ifdef HAVE_SKIA_VULKAN
    SkSurface *borrowed = nullptr;
    int saveCount = 0;
#endif
    sk_sp<SkSurface> surface;
    SkCanvas *canvas = nullptr;
    qreal dpr = 1;
    qsizetype recordedPathBytes = 0;
    bool recording = false;
    bool overlayRecording = false;
    qreal cosmeticDpr = 1; // Target ratio while recording in logical coordinates.
    bool recordedCosmetic = false;
    bool vectorPixelAligned = false;
    bool vectorNavigation = false;
    int vectorPhaseCount = 1;
    State s;
    std::vector<State> stack;

    void applyMatrix() {
        canvas->setMatrix(toSk(s.world * QTransform::fromScale(dpr, dpr)));
    }
    void common(SkPaint &paint) const {
        paint.setAntiAlias(s.aa);
        componentBlend(paint,s.blend,precise);
        if (s.opacity < 1) paint.setAlphaf(paint.getAlphaf() * s.opacity);
    }
    SkSamplingOptions sampling() const {
        return s.smooth ? SkSamplingOptions(SkFilterMode::kLinear, SkMipmapMode::kNone) : SkSamplingOptions(SkFilterMode::kNearest);
    }
    // The brush as a paint: a colour, a gradient shader or a repeating
    // image shader, each through the brush's own transform.
    bool setupBrush(SkPaint &paint, const QBrush &brush, QImage &keep) const {
        const SkMatrix lm = toSk(brush.transform());
        switch (brush.style()) {
        case Qt::NoBrush: return false;
        case Qt::LinearGradientPattern:
        case Qt::RadialGradientPattern:
        case Qt::ConicalGradientPattern: {
            const QGradient *g = brush.gradient();
            if (!g) return false;
            const QGradientStops stops = g->stops();
            std::vector<SkColor4f> colors; std::vector<float> pos;
            colors.reserve(stops.size()); pos.reserve(stops.size());
            for (const auto &st : stops) { colors.push_back(toSk(st.second)); pos.push_back(float(std::clamp<qreal>(st.first, 0, 1))); }
            if (colors.empty()) return false;
            if (colors.size() == 1) { colors.push_back(colors[0]); pos.push_back(1.0f); pos[0] = 0.0f; }
            SkGradient::Interpolation interp;
            interp.fInPremul = SkGradient::Interpolation::InPremul::kYes;   // as QGradient blends
            const SkGradient grad(SkGradient::Colors(SkSpan<const SkColor4f>(colors.data(), colors.size()), SkSpan<const float>(pos.data(), pos.size()), toSk(g->spread())), interp);
            sk_sp<SkShader> shader;
            if (g->type() == QGradient::LinearGradient) {
                const auto *lg = static_cast<const QLinearGradient *>(g);
                const SkPoint pts[2] = {toSk(lg->start()), toSk(lg->finalStop())};
                shader = SkShaders::LinearGradient(pts, grad, &lm);
            } else if (g->type() == QGradient::RadialGradient) {
                const auto *rg = static_cast<const QRadialGradient *>(g);
                // The focal point stays inside the circle, as SVG (and Qt) keep it.
                QPointF f = rg->focalPoint();
                const QPointF c = rg->center();
                const qreal r = rg->radius();
                const qreal dist = std::hypot(f.x() - c.x(), f.y() - c.y());
                if (r > 0 && dist > r * 0.999) f = c + (f - c) * (r * 0.999 / dist);
                shader = SkShaders::TwoPointConicalGradient(toSk(f), float(rg->focalRadius()), toSk(c), float(r), grad, &lm);
            } else {
                const auto *cg = static_cast<const QConicalGradient *>(g);
                QTransform rot = QTransform().translate(cg->center().x(), cg->center().y()).rotate(-cg->angle()).translate(-cg->center().x(), -cg->center().y());
                const SkMatrix m = toSk(rot * brush.transform());
                shader = SkShaders::SweepGradient(toSk(cg->center()), grad, &m);
            }
            if (!shader) return false;
            paint.setShader(std::move(shader));
            paint.setColor4f(SkColor4f{1, 1, 1, 1});
            return true;
        }
        case Qt::TexturePattern: {
#ifdef HAVE_SKIA_VULKAN
            // A tile kept on this device (cacheTile): the token is not the picture.
            if (const auto *tile = g_tileTokens.value(brush.textureImage().cacheKey())) {
                auto *context = canvas ? canvas->recordingContext() : nullptr;
                if (!context || context->asDirectContext() != g_tileContext) return false;
                paint.setShader(tile->image->makeShader(SkTileMode::kRepeat, SkTileMode::kRepeat, sampling(), &lm));
                paint.setColor4f(SkColor4f{1, 1, 1, 1});
                return true;
            }
#endif
            sk_sp<SkImage> im = wrapImage(brush.textureImage(), keep, gpu);
            if (!im) return false;
            paint.setShader(im->makeShader(SkTileMode::kRepeat, SkTileMode::kRepeat, sampling(), &lm));
            paint.setColor4f(SkColor4f{1, 1, 1, 1});
            return true;
        }
        default:
            if(precise) {
                // Ganesh's path vertex colours can be packed as half floats,
                // even on an F32 target. A float uniform keeps ICC components
                // intact until the nonseparable blender receives them.
                static const auto effect=SkRuntimeEffect::MakeForShader(SkString(R"(
                    uniform float4 components;
                    float4 main(float2 p) { return float4(components.rgb*components.a,components.a); }
                )")).effect;
                if(!effect)throw std::runtime_error("Cannot prepare precise PDF paint");
                SkRuntimeShaderBuilder builder(effect);
                const auto c=toSk(brush.color());const float values[]={c.fR,c.fG,c.fB,c.fA};
                builder.uniform("components").set(values,4);paint.setShader(builder.makeShader());
                paint.setColor4f({1,1,1,1});return true;
            }
            paint.setColor4f(toSk(brush.color()));
            return true;
        }
    }
};

namespace {
class SkiaDrawing final : public PaintDrawing {
public:
    sk_sp<SkPicture> picture;
    qsizetype pathBytes = 0;
    qreal cosmeticDpr = 0; // Zero means resolution-independent artwork.
    // Navigation state follows one placement of the recording from frame to
    // frame. An element's recording is replayed by the element and by every
    // <use> clone of it, each under its own matrix, so the state is kept per
    // instance;
    // shared, the instances would reset each other's phases and zoom level
    // and retire each other's tiles on every frame.
    struct Navigation {
        QTransform previousDevice;
        bool hasPreviousDevice = false;
        QSet<QPair<int,int>> rasterPhases;
        bool resampleTranslation = false;
        int navigationLevel = -10000; // outside supported scale levels (-40..40)
        QList<QByteArray> tileKeys;
    };
    mutable QHash<quint64, Navigation> navigation;
    Navigation &navigationFor(quint64 instance) const {
        if (navigation.size() >= 1024 && !navigation.contains(instance)) navigation.clear();
        return navigation[instance];
    }
    qsizetype bytes() const override { return pathBytes + (picture ? qsizetype(picture->approximateBytesUsed()) : 0); }
};
}
SkiaPainter::SkiaPainter() : d(std::make_unique<Impl>()) {}
bool SkiaPainter::hasVectorRecording() const {
    return d->canvas && d->s.aa && d->s.opacity == 1 && d->s.blend == SkBlendMode::kSrcOver && !pageBlend.active();
}
std::unique_ptr<PaintDrawing> SkiaPainter::recordDrawing(const QRectF &bounds, const std::function<void(Painter &)> &draw) {
    if (!hasVectorRecording() || !bounds.isValid() || !toSk(bounds).isFinite()) return {};
    SkPictureRecorder recorder; SkRTreeFactory tree;
    SkiaPainter recording;
    recording.d->canvas = recorder.beginRecording(toSk(bounds), &tree);
    recording.d->recording = true;
#ifdef HAVE_SKIA_VULKAN
    recording.d->overlayRecording = d->overlayRecording
        || (d->borrowed && hasGpuSurfaces() && d->borrowed->imageInfo().colorType() == kRGBA_8888_SkColorType);
#endif
    recording.d->cosmeticDpr = d->recording ? d->cosmeticDpr : d->dpr;
    recording.d->s.aa = d->s.aa;
    recording.d->s.smooth = d->s.smooth;
    draw(recording);
    auto result = std::make_unique<SkiaDrawing>();
    result->picture = recorder.finishRecordingAsPicture();
    result->pathBytes = recording.d->recordedPathBytes;
    result->cosmeticDpr = recording.d->recordedCosmetic ? recording.d->cosmeticDpr : 0;
    return result->picture ? std::move(result) : nullptr;
}
bool SkiaPainter::drawDrawing(const PaintDrawing &drawing, bool navigation, quint64 instance) {
    const auto *placed = dynamic_cast<const SkiaDrawing *>(&drawing);
    if (!placed || !hasVectorRecording()) return false;
    if (placed->cosmeticDpr > 0) {
        // A recorded pen already compensates for its target's pixel ratio.
        // A changed ratio or scaled placement needs fresh strokes; translating
        // cached selection outlines preserves their physical width and dashes.
        const qreal targetDpr = d->recording ? d->cosmeticDpr : d->dpr;
        if (!qFuzzyCompare(placed->cosmeticDpr, targetDpr)
            || d->s.world.type() > QTransform::TxTranslate) return false;
        if (d->recording) d->recordedCosmetic = true;
    }
#ifdef HAVE_SKIA_VULKAN
    auto *recording = &placed->navigationFor(instance);
    const auto device = d->s.world * QTransform::fromScale(d->dpr, d->dpr);
    const auto &previous = recording->previousDevice;
    d->vectorNavigation = navigation;
    if (!navigation) recording->navigationLevel = -10000;
    d->vectorPixelAligned = !navigation || !recording->hasPreviousDevice || (device.m11() == previous.m11() && device.m12() == previous.m12()
        && device.m21() == previous.m21() && device.m22() == previous.m22());
    if (!navigation || !d->vectorPixelAligned) { recording->rasterPhases.clear(); recording->resampleTranslation = false; }
    if (navigation && d->vectorPixelAligned && !recording->resampleTranslation
        && std::isfinite(device.dx()) && std::isfinite(device.dy()) && std::abs(device.dx()) <= 1e8 && std::abs(device.dy()) <= 1e8) {
        const auto phase = [](qreal offset) { const auto value = qRound64(offset*4096); return int((value%4096+4096)%4096); };
        recording->rasterPhases.insert({phase(device.dx()), phase(device.dy())});
        // Snapping and free transforms can generate a new subpixel position
        // every frame. Keep fixed phases only while the working set is small;
        // otherwise reuse scale-aware GPU pixels until this gesture settles.
        if (recording->rasterPhases.size() > 4) { recording->resampleTranslation = true; recording->rasterPhases.clear(); }
    }
    d->vectorPixelAligned = d->vectorPixelAligned && !recording->resampleTranslation;
    const auto tiny = device.mapRect(QRectF(placed->picture->cullRect().x(), placed->picture->cullRect().y(),
        placed->picture->cullRect().width(), placed->picture->cullRect().height()));
    // Resampling subpixel curves can wash out their coverage. Small recordings
    // are cheap enough to rasterize at the exact device phase while zooming.
    if (navigation && drawing.bytes() <= 1024*1024 && tiny.width() <= 256 && tiny.height() <= 256)
        d->vectorPixelAligned = true;
    d->vectorPhaseCount = std::max(1, int(recording->rasterPhases.size()));
    recording->previousDevice = device; recording->hasPreviousDevice = true;
    if (hasGpuSurfaces() && vectorTiles && drawing.bytes() >= 64*1024 && drawVectorTiles(placed->picture.get(), &recording->navigationLevel, -10000, &recording->tileKeys)) return true;
#else
    Q_UNUSED(navigation); Q_UNUSED(instance);
#endif
    // The current matrix and clip apply to vector commands on every replay.
    // Stable SkPath identities also preserve Ganesh's tessellation resources.
    d->canvas->drawPicture(placed->picture);
    return true;
}

bool SkiaPainter::available() { return true; }

SkiaPainter::SkiaPainter(QImage &target) : d(std::make_unique<Impl>()) {
    if (target.format() != QImage::Format_ARGB32_Premultiplied && target.format() != OmaColor::PaintFormat) target = target.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    d->img = &target; d->pixels = target.size();
    d->dpr = std::max<qreal>(target.devicePixelRatio(), 1.0);
    const SkImageInfo info = SkImageInfo::Make(target.width(), target.height(), target.format() == OmaColor::PaintFormat ? kRGBA_F32_SkColorType : kBGRA_8888_SkColorType, kPremul_SkAlphaType);
    d->surface = SkSurfaces::WrapPixels(info, target.bits(), target.bytesPerLine());
    d->canvas = d->surface ? d->surface->getCanvas() : nullptr;
    if (d->canvas) d->applyMatrix();
}
SkiaPainter::~SkiaPainter() {
#ifdef HAVE_SKIA_VULKAN
    if (d->borrowed) d->canvas->restoreToCount(d->saveCount);
#endif
}

void SkiaPainter::save() { if (!d->canvas) return; d->canvas->save(); d->stack.push_back(d->s); }
void SkiaPainter::restore() {
    if (!d->canvas || d->stack.empty()) return;
    d->canvas->restore();
    d->s = d->stack.back();
    d->stack.pop_back();
    // SkCanvas::restore already restored the matrix. Recording it again here
    // prevents Skia from removing thousands of otherwise empty save/restores.
}
QTransform SkiaPainter::transform() const { return d->s.world; }
void SkiaPainter::setTransform(const QTransform &t, bool combine) {
    const QTransform world = combine ? t * d->s.world : t;
    if (world == d->s.world) return;
    d->s.world = world;
    if (d->canvas) d->applyMatrix();
}
qreal SkiaPainter::opacity() const { return d->s.opacity; }
void SkiaPainter::setOpacity(qreal o) { d->s.opacity = std::clamp<qreal>(o, 0, 1); }
void SkiaPainter::setBlend(QPainter::CompositionMode mode) { d->s.blend = toSk(mode); }
void SkiaPainter::clipRect(const QRectF &r) { if (d->canvas) d->canvas->clipRect(toSk(r), SkClipOp::kIntersect, false); }
bool SkiaPainter::hasAntialiasedClip() const { return true; }
QRectF SkiaPainter::clipBounds() const {
    if (!d->canvas) return {};
    const auto r = d->canvas->getDeviceClipBounds();
    return QRectF(r.x() / d->dpr, r.y() / d->dpr, r.width() / d->dpr, r.height() / d->dpr);
}
#ifdef HAVE_SKIA_VULKAN
bool SkiaPainter::hasGpuSurfaces() const { return d->borrowed && d->borrowed->recordingContext(); }
bool SkiaPainter::hasPreciseGpuSurfaces() const {
    return hasGpuSurfaces() && d->borrowed->recordingContext()->colorTypeSupportedAsSurface(kRGBA_F32_SkColorType);
}
bool SkiaPainter::supportsRgbBackdropGroups() const { return hasPreciseGpuSurfaces(); }
std::unique_ptr<PaintReservation> SkiaPainter::reserveRgbBackdropPresentation() const {
    if (!pageBlend.active() || !d->borrowed) return {};
    // drawPageLayer must retain the entire canvas backing, even when the page
    // itself occupies a small crop. Protect that final presentation capacity
    // while private RGB group passes consume the rest of the frame budget.
    const auto bytes = quint64(d->pixels.width())*d->pixels.height()*d->borrowed->imageInfo().bytesPerPixel();
    SkiaGpuSurface::reclaimSnapshots(d->borrowed->recordingContext(),bytes);
    return SkiaGpuSurface::reservePresentation(bytes);
}
namespace {
QRect rgbComponentPixels(const QRectF &bounds, QSize destination, qreal dpr, const SkIRect &clip) {
    if (!std::isfinite(bounds.x()) || !std::isfinite(bounds.y()) || !std::isfinite(bounds.width())
        || !std::isfinite(bounds.height()) || !std::isfinite(dpr) || dpr <= 0)
        throw RgbBackdropUnavailable("Invalid native RGB component layer bounds");
    // Intersect before rounding, so an enormous off-canvas bound cannot
    // overflow the integer crop. No resolution reduction or fractional origin.
    const auto visible = bounds.intersected(QRectF(QPointF(), QSizeF(destination)/dpr));
    if (visible.isEmpty()) return {};
    return QTransform::fromScale(dpr,dpr).mapRect(visible).toAlignedRect()
        .intersected(QRect(QPoint(),destination)).intersected(QRect(clip.x(),clip.y(),clip.width(),clip.height()));
}
}
bool SkiaPainter::drawRgbBackdropGroup(const QRectF &bounds, qreal ownOpacity, RgbGroupBlend blend,
        const std::function<void(Painter &, ComponentPass)> &draw) {
    if (!supportsRgbBackdropGroups() || !rgbBackdropComponents || !d->precise || pageBlend.active()) return false;
    if (d->s.blend != SkBlendMode::kSrcOver)
        throw std::logic_error("Native RGB backdrop requires neutral incoming blend");
    if (!std::isfinite(ownOpacity) || !std::isfinite(d->s.opacity))
        throw std::logic_error("Invalid native RGB backdrop opacity");
    const float alpha = float(std::clamp(ownOpacity, qreal(0), qreal(1)) * d->s.opacity);
    const auto pixels = rgbComponentPixels(bounds, d->pixels, d->dpr, d->canvas->getDeviceClipBounds());
    if (pixels.isEmpty() || alpha == 0) return true;
    const quint64 cropBytes = quint64(pixels.width()) * pixels.height() * 16;
    const quint64 backdropBytes = quint64(d->pixels.width()) * d->pixels.height() * 16;
    SkiaGpuSurface::reclaimSnapshots(d->borrowed->recordingContext(),backdropBytes+4*cropBytes);
    // Full backing snapshot + two owned surfaces + their retained snapshots.
    // The cropped SkImage may still own the full destination texture; never
    // charge it as just the crop. Nested operations enforce their own budget.
    if (cropBytes > 128*1024*1024 || backdropBytes > SkiaGpuSurface::remainingFrameBytes()
        || cropBytes > (SkiaGpuSurface::remainingFrameBytes()-backdropBytes)/4)
        throw RgbBackdropUnavailable("Native RGB backdrop exceeds the frame memory budget");
    SkiaGpuSurface::reserveSnapshot(backdropBytes);
    auto backdrop = d->borrowed->makeImageSnapshot();
    if (!backdrop) throw std::runtime_error("Cannot retain native RGB component backdrop");
    SkiaGpuSurface::trackSnapshot(backdrop,backdropBytes);
    auto *context = d->borrowed->recordingContext();
    SkiaGpuSurface seeded(context,pixels.size(),d->dpr,antialias(),smoothImages(),true,true);
    SkiaGpuSurface contribution(context,pixels.size(),d->dpr,antialias(),smoothImages(),true,true);
    seeded.copyComponentBackdrop(backdrop,pixels);
    const auto origin = QPointF(pixels.topLeft())/d->dpr;
    const auto matrix = d->s.world * QTransform::fromTranslate(-origin.x(),-origin.y());
    {
        auto painter = seeded.painter(); painter->setTransform(matrix,false);
        draw(*painter,ComponentPass::Colour);
    }
    {
        auto painter = contribution.painter(); painter->setTransform(matrix,false);
        draw(*painter,ComponentPass::ContributionAlpha);
    }
    auto shader = SkiaGpuSurface::rgbBackdropShader(backdrop,pixels,seeded,contribution,alpha,blend);
    shader = shader->makeWithLocalMatrix(SkMatrix::Translate(pixels.x(),pixels.y()));
    if (!shader) throw std::runtime_error("Cannot place native RGB backdrop shader");
    // Parent pixels and all painter state were untouched while both passes
    // ran. Commit the already-premultiplied result once, through the original
    // clip, without common() applying opacity/blend again.
    SkPaint paint; paint.setShader(std::move(shader)); paint.setBlendMode(SkBlendMode::kSrc);
    SkAutoCanvasRestore restore(d->canvas,true); d->canvas->resetMatrix();
    d->canvas->drawRect(toSk(QRectF(pixels)),paint);
    return true;
}
bool SkiaPainter::drawIsolated(const QRectF &bounds, qreal alpha, QPainter::CompositionMode blend,
                               const std::function<void(Painter &)> &draw) {
    if (!hasGpuSurfaces() || pageBlend.active()) return false;
    if (bounds.isEmpty()) return true;
    if (rgbBackdropComponents) {
        // saveLayer hides its current attachment behind the original surface.
        // A descendant backdrop group must snapshot this isolated destination,
        // so this route uses an explicit full-precision surface instead.
        const auto pixels = rgbComponentPixels(bounds,d->pixels,d->dpr,d->canvas->getDeviceClipBounds());
        if (pixels.isEmpty()) return true;
        const quint64 bytes = quint64(pixels.width())*pixels.height()*16;
        SkiaGpuSurface::reclaimSnapshots(d->borrowed->recordingContext(),2*bytes);
        if (bytes > SkiaGpuSurface::remainingFrameBytes()/2)
            throw RgbBackdropUnavailable("Native RGB isolated layer exceeds the frame memory budget");
        SkiaGpuSurface layer(d->borrowed->recordingContext(),pixels.size(),d->dpr,antialias(),smoothImages(),true,true);
        const auto at = QPointF(pixels.topLeft())/d->dpr;
        {
            auto painter = layer.painter();
            painter->setTransform(d->s.world*QTransform::fromTranslate(-at.x(),-at.y()),false);
            draw(*painter);
        }
        SkiaGpuSurface::reclaimSnapshots(d->borrowed->recordingContext(),bytes);
        SkiaGpuSurface::reserveSnapshot(bytes);
        const auto image = layer.snapshot();
        if (!image) throw std::runtime_error("Cannot retain native RGB isolated layer");
        SkiaGpuSurface::trackSnapshot(image,bytes);
        // Image modulation can pack SkPaint alpha into eight-bit vertex data,
        // even on an F32 destination. Keep own opacity in a float uniform so
        // weak children survive both the colour and contribution-alpha passes.
        static const auto opacityEffect = SkRuntimeEffect::MakeForShader(SkString(R"(
            uniform shader source;
            uniform float opacity;
            float4 main(float2 p) { return float4(source.eval(p))*opacity; }
        )")).effect;
        if (!opacityEffect) throw std::runtime_error("Cannot prepare native RGB layer opacity");
        SkRuntimeShaderBuilder opacityShader(opacityEffect);
        opacityShader.child("source") = image->makeShader(SkSamplingOptions());
        opacityShader.uniform("opacity") = float(d->s.opacity*alpha);
        auto shader = opacityShader.makeShader();
        if (!shader) throw std::runtime_error("Cannot create native RGB layer opacity shader");
        shader = shader->makeWithLocalMatrix(SkMatrix::Translate(pixels.x(),pixels.y()));
        if (!shader) throw std::runtime_error("Cannot place native RGB layer opacity shader");
        SkPaint paint; paint.setShader(std::move(shader));
        componentBlend(paint,blend==QPainter::CompositionMode_SourceOver?d->s.blend:toSk(blend),true);
        SkAutoCanvasRestore restore(d->canvas,true); d->canvas->resetMatrix();
        d->canvas->drawRect(toSk(QRectF(pixels)),paint);
        return true;
    }
    const QRect pixels=QTransform::fromScale(d->dpr,d->dpr).mapRect(bounds).toAlignedRect();
    const auto bytes=quint64(pixels.width())*pixels.height()*d->borrowed->imageInfo().bytesPerPixel();
    SkiaGpuSurface::reclaimSnapshots(d->borrowed->recordingContext(),bytes);
    SkiaGpuSurface::reserveSnapshot(bytes);
    // Skia can keep simple opacity/blend groups in its own render pass,
    // avoiding a second coverage texture and explicit copy for every group.
    save();
    setTransform(QTransform(),false);
    clipRect(bounds);
    SkPaint paint;paint.setAlphaf(d->s.opacity*alpha);
    componentBlend(paint,blend==QPainter::CompositionMode_SourceOver?d->s.blend:toSk(blend),d->precise);
    const auto box=toSk(bounds);d->canvas->saveLayer(&box,&paint);
    d->s.opacity=1;d->s.blend=SkBlendMode::kSrcOver;
    setTransform(d->stack.back().world,false);
    try { draw(*this); }
    catch (...) { d->canvas->restore();restore();SkiaGpuSurface::retireLayer(bytes);throw; }
    d->canvas->restore();restore();SkiaGpuSurface::retireLayer(bytes);return true;
}
#endif
void SkiaPainter::clipPath(const QPainterPath &path) { if (d->canvas) d->canvas->clipPath(skPathFrom(path), SkClipOp::kIntersect, true); }

namespace {
// One specification for every mesh: a position and a premultiplied float
// colour per vertex, interpolated by the GPU and returned as the fragment's
// colour. Float attributes are the reason this uses SkMesh rather than
// SkVertices, whose colours are eight bits a channel — far too coarse for a
// linear working space, where the dark end would band.
sk_sp<SkMeshSpecification> meshSpecification() {
    static const sk_sp<SkMeshSpecification> spec = [] {
        static const SkMeshSpecification::Attribute kAttributes[] = {
            {SkMeshSpecification::Attribute::Type::kFloat2, 0, SkString("position")},
            {SkMeshSpecification::Attribute::Type::kFloat4, 8, SkString("color")},
        };
        static const SkMeshSpecification::Varying kVaryings[] = {
            {SkMeshSpecification::Varying::Type::kFloat2, SkString("position")},
            {SkMeshSpecification::Varying::Type::kFloat4, SkString("color")},
        };
        auto result = SkMeshSpecification::Make(
            SkSpan(kAttributes), sizeof(MeshGradient::Vertex), SkSpan(kVaryings),
            SkString("Varyings main(const Attributes a) { Varyings v; v.position = a.position; v.color = a.color; return v; }"),
            SkString("float2 main(const Varyings v, out float4 color) { color = v.color; return v.position; }"));
        if (!result.specification) qWarning("Vulkan mesh gradients unavailable: %s", result.error.c_str());
        return result.specification;
    }();
    return spec;
}
#ifdef HAVE_SKIA_VULKAN
constexpr size_t kMaxQuadsPerMesh = 16383; // 65532 vertices <= uint16_t max
thread_local sk_sp<SkMesh::IndexBuffer> g_quadIndices;
thread_local GrDirectContext *g_quadIndexContext = nullptr;

sk_sp<SkMesh::IndexBuffer> cpuQuadIndexBuffer() {
    static const sk_sp<SkMesh::IndexBuffer> buffer = [] {
        std::vector<uint16_t> idx(kMaxQuadsPerMesh * 6);
        for (size_t q = 0; q < kMaxQuadsPerMesh; ++q) {
            const uint16_t v = uint16_t(q * 4);
            idx[q * 6 + 0] = v;     idx[q * 6 + 1] = v + 1; idx[q * 6 + 2] = v + 2;
            idx[q * 6 + 3] = v;     idx[q * 6 + 4] = v + 2; idx[q * 6 + 5] = v + 3;
        }
        return SkMeshes::MakeIndexBuffer(idx.data(), idx.size() * sizeof(uint16_t));
    }();
    return buffer;
}

sk_sp<SkMesh::IndexBuffer> quadIndexBuffer(GrDirectContext *direct) {
    if (!direct) return {};
    if (g_quadIndexContext != direct) { g_quadIndices.reset(); g_quadIndexContext = direct; }
    if (!g_quadIndices) {
        std::vector<uint16_t> idx(kMaxQuadsPerMesh * 6);
        for (size_t q = 0; q < kMaxQuadsPerMesh; ++q) {
            const uint16_t v = uint16_t(q * 4);
            idx[q * 6 + 0] = v;     idx[q * 6 + 1] = v + 1; idx[q * 6 + 2] = v + 2;
            idx[q * 6 + 3] = v;     idx[q * 6 + 4] = v + 2; idx[q * 6 + 5] = v + 3;
        }
        g_quadIndices = SkMeshes::MakeIndexBuffer(direct, idx.data(), idx.size() * sizeof(uint16_t));
    }
    return g_quadIndices;
}

struct MarkQuadVertex {
    float x, y;
    float lx, ly;
    float ox, oy, ix, iy;
    float round, outerSecond;
};

sk_sp<SkMeshSpecification> markMeshSpecification() {
    static const sk_sp<SkMeshSpecification> spec = [] {
        static const SkMeshSpecification::Attribute kAttributes[] = {
            {SkMeshSpecification::Attribute::Type::kFloat2, offsetof(MarkQuadVertex, x), SkString("position")},
            {SkMeshSpecification::Attribute::Type::kFloat2, offsetof(MarkQuadVertex, lx), SkString("localPx")},
            {SkMeshSpecification::Attribute::Type::kFloat4, offsetof(MarkQuadVertex, ox), SkString("radiiPx")},
            {SkMeshSpecification::Attribute::Type::kFloat2, offsetof(MarkQuadVertex, round), SkString("flags")},
        };
        static const SkMeshSpecification::Varying kVaryings[] = {
            {SkMeshSpecification::Varying::Type::kFloat2, SkString("position")},
            {SkMeshSpecification::Varying::Type::kFloat2, SkString("localPx")},
            {SkMeshSpecification::Varying::Type::kFloat4, SkString("radiiPx")},
            {SkMeshSpecification::Varying::Type::kFloat2, SkString("flags")},
        };
        auto result = SkMeshSpecification::Make(
            SkSpan(kAttributes), sizeof(MarkQuadVertex), SkSpan(kVaryings),
            SkString(R"(
                Varyings main(const Attributes a) {
                    Varyings v;
                    v.position = a.position;
                    v.localPx = a.localPx;
                    v.radiiPx = a.radiiPx;
                    v.flags = a.flags;
                    return v;
                }
            )"),
            SkString(R"(
                uniform float4 c0;
                uniform float4 c1;
                float covShape(float2 p, float2 halfSize, float isRound) {
                    if (halfSize.x <= 0.0 || halfSize.y <= 0.0) return 0.0;
                    if (isRound > 0.5) {
                        float2 invR = 1.0 / halfSize;
                        float2 q = p * invR;
                        float d2 = dot(q, q);
                        float d = sqrt(d2);
                        float gradLen = length(q * invR);
                        float dist = (gradLen > 1e-6) ? (d - 1.0) * d / gradLen : -min(halfSize.x, halfSize.y);
                        return clamp(0.5 - dist, 0.0, 1.0);
                    }
                    float2 b = halfSize - abs(p);
                    return clamp(b.x + 0.5, 0.0, 1.0) * clamp(b.y + 0.5, 0.0, 1.0);
                }
                float2 main(const Varyings v, out float4 color) {
                    float co = covShape(v.localPx, v.radiiPx.xy, v.flags.x);
                    float ci = covShape(v.localPx, v.radiiPx.zw, v.flags.x);
                    float4 outerCol = (v.flags.y > 0.5) ? c1 : c0;
                    float4 innerCol = (v.flags.y > 0.5) ? c0 : c1;
                    float4 outPremul = outerCol * co;
                    float4 inPremul = innerCol * ci;
                    color = inPremul + outPremul * (1.0 - inPremul.a);
                    return v.position;
                }
            )"));
        if (!result.specification) qWarning("Vulkan mark mesh unavailable: %s", result.error.c_str());
        return result.specification;
    }();
    return spec;
}

struct LineQuadVertex {
    float x, y;
    float along, perp;
    float len, halfW;
};

sk_sp<SkMeshSpecification> lineMeshSpecification() {
    static const sk_sp<SkMeshSpecification> spec = [] {
        static const SkMeshSpecification::Attribute kAttributes[] = {
            {SkMeshSpecification::Attribute::Type::kFloat2, offsetof(LineQuadVertex, x), SkString("position")},
            {SkMeshSpecification::Attribute::Type::kFloat2, offsetof(LineQuadVertex, along), SkString("localPx")},
            {SkMeshSpecification::Attribute::Type::kFloat2, offsetof(LineQuadVertex, len), SkString("dimsPx")},
        };
        static const SkMeshSpecification::Varying kVaryings[] = {
            {SkMeshSpecification::Varying::Type::kFloat2, SkString("position")},
            {SkMeshSpecification::Varying::Type::kFloat2, SkString("localPx")},
            {SkMeshSpecification::Varying::Type::kFloat2, SkString("dimsPx")},
        };
        auto result = SkMeshSpecification::Make(
            SkSpan(kAttributes), sizeof(LineQuadVertex), SkSpan(kVaryings),
            SkString(R"(
                Varyings main(const Attributes a) {
                    Varyings v;
                    v.position = a.position;
                    v.localPx = a.localPx;
                    v.dimsPx = a.dimsPx;
                    return v;
                }
            )"),
            SkString(R"(
                uniform float4 lineColor;
                float2 main(const Varyings v, out float4 color) {
                    float da = min(v.localPx.x, v.dimsPx.x - v.localPx.x);
                    float dp = v.dimsPx.y - abs(v.localPx.y);
                    float cov = clamp(da + 0.5, 0.0, 1.0) * clamp(dp + 0.5, 0.0, 1.0);
                    color = lineColor * cov;
                    return v.position;
                }
            )"));
        if (!result.specification) qWarning("Vulkan line mesh unavailable: %s", result.error.c_str());
        return result.specification;
    }();
    return spec;
}
#endif
}

namespace {
sk_sp<SkRuntimeEffect> freeformEffect() {
    static const auto result=SkRuntimeEffect::MakeForShader(SkString(R"(
        uniform int count;
        uniform float4 points[64];
        uniform float4 colors[64];
        uniform int lineCount;
        uniform float4 lineA[64];
        uniform float4 lineB[64];
        uniform float4 colorA[64];
        uniform float4 colorB[64];
        half4 main(float2 pos) {
            float4 sum=float4(0); float total=0;
            for (int i=0;i<64;++i) {
                if (i>=count) break;
                if (points[i].w>0) continue;
                float2 delta=pos-points[i].xy;
                float distance=max(dot(delta,delta),1e-8);
                float w=points[i].z/(distance*distance);
                sum+=w*colors[i]; total+=w;
            }
            for (int i=0;i<64;++i) {
                if (i>=lineCount) break;
                float2 delta=lineB[i].xy-lineA[i].xy;
                float dd=dot(delta,delta);
                float t=dd>1e-16?clamp(dot(pos-lineA[i].xy,delta)/dd,0,1):0.5;
                float2 near=pos-mix(lineA[i].xy,lineB[i].xy,t);
                float distance=max(dot(near,near),1e-8);
                float w=mix(lineA[i].z,lineB[i].z,t)/(distance*distance);
                sum+=w*mix(colorA[i],colorB[i],t); total+=w;
            }
            return half4(sum/max(total,1e-38));
        }
    )"));
    if(!result.effect)qWarning("Freeform shader: %s",result.errorText.c_str());
    return result.effect;
}
}
bool SkiaPainter::hasFreeformFill() const { return d->canvas && bool(freeformEffect()); }
void SkiaPainter::fillPathWithFreeform(const QPainterPath &path, const FreeformGradient &gradient, const QTransform &toLocal) {
    if (!hasFreeformFill() || !gradient.isValid() || !toLocal.isInvertible()) return;
    std::array<float,256> points{},colors{};
    std::array<float,256> lineA{},lineB{},colorA{},colorB{};
    for (int i=0;i<gradient.points.size();++i) {
        const auto &p=gradient.points[i]; const float a=p.color.alphaF(),r=p.spread*p.spread;
        points[i*4]=p.pos.x(); points[i*4+1]=p.pos.y(); points[i*4+2]=r*r;
        colors[i*4]=p.color.redF()*a; colors[i*4+1]=p.color.greenF()*a; colors[i*4+2]=p.color.blueF()*a; colors[i*4+3]=a;
    }
    for(int i=0;i<gradient.lines.size();++i){const auto &l=gradient.lines[i];for(int k=0;k<4;++k){lineA[i*4+k]=points[l.a*4+k];lineB[i*4+k]=points[l.b*4+k];colorA[i*4+k]=colors[l.a*4+k];colorB[i*4+k]=colors[l.b*4+k];}points[l.a*4+3]=points[l.b*4+3]=1;}
    SkRuntimeShaderBuilder builder(freeformEffect()); builder.uniform("count")=int(gradient.points.size());
    builder.uniform("lineCount")=int(gradient.lines.size());builder.uniform("lineA").set(lineA.data(),256);builder.uniform("lineB").set(lineB.data(),256);builder.uniform("colorA").set(colorA.data(),256);builder.uniform("colorB").set(colorB.data(),256);
    builder.uniform("points").set(points.data(),int(points.size())); builder.uniform("colors").set(colors.data(),int(colors.size()));
    const SkMatrix matrix=toSk(toLocal);
    SkPaint paint; paint.setShader(builder.makeShader(&matrix)); d->common(paint);
    d->canvas->drawPath(skPathFrom(path),paint);
}

bool SkiaPainter::hasMeshFill() const {
    // Meshes draw as geometry on the GPU only: the raster backend has no mesh
    // pipeline, and the image path stays the reference there in any case.
    // OMAVECTOR_NO_GPU_MESH returns them to the rasterised texture brush.
    static const bool disabled = qEnvironmentVariableIsSet("OMAVECTOR_NO_GPU_MESH");
    return !disabled && d->canvas && d->canvas->recordingContext() && meshSpecification();
}

namespace {
// Tessellating a mesh evaluates its Coons surface at every vertex, which is
// the same work the rasteriser did; doing it per frame would only move the
// cost. The subdivision is chosen from a scale rounded to a quarter-octave
// ladder, and the uploaded buffers are kept under that, so a zoom reuses them
// over a 19% range and a pan reuses them entirely.
struct MeshPatchBuffers {
    sk_sp<SkMesh::VertexBuffer> vertices;
    sk_sp<SkMesh::IndexBuffer> indices;
    size_t vertexCount = 0, indexCount = 0;
    SkRect bounds = SkRect::MakeEmpty();
};
struct MeshCacheEntry { std::vector<MeshPatchBuffers> patches; };
thread_local QCache<QString, MeshCacheEntry> g_meshBuffers(64 * 1024);
thread_local int g_cacheBudgetKiB=256*1024;
void balanceLayerBudget();
thread_local GrDirectContext *g_meshContext = nullptr;


// The GPU shades every pixel from these vertices, so the grid only has to
// follow the patch's curvature, not the rasteriser's four-pixel cells. Sixteen
// keeps the surface within a pixel of the reference here while drawing a
// sixteenth of the triangles.
constexpr qreal kMeshCellPixels = 16;

// The bytes tessellate() would produce, without producing them: the same
// per-patch subdivision rule, counted.
size_t meshTessellationBytes(const MeshGradient &mesh, const QTransform &device, const QRectF &clip, qreal cellPixels, bool conservativeCoverage) {
    size_t bytes = 0;
    for (int r = 0; r < mesh.rows; ++r)
        for (int c = 0; c < mesh.cols; ++c) {
            const QRectF dev = device.mapRect(mesh.patchBounds(r, c));
            if (!clip.isEmpty() && !(conservativeCoverage ? dev.adjusted(-1,-1,1,1) : dev).intersects(clip)) continue;
            const size_t n = size_t(std::clamp(int(std::ceil(std::max(dev.width(), dev.height()) / std::max<qreal>(cellPixels, 1))), 2, 128));
            bytes += (n + 1) * (n + 1) * sizeof(MeshGradient::Vertex) + n * n * 6 * sizeof(uint16_t);
            if (conservativeCoverage) {
                // A segment swept by a pixel square has at most six hull
                // vertices and four triangles. Count padding before allocating.
                const size_t edges = size_t(r==0) + size_t(r+1==mesh.rows) + size_t(c==0) + size_t(c+1==mesh.cols);
                bytes += edges*n*(6*sizeof(MeshGradient::Vertex) + 12*sizeof(uint16_t));
            }
        }
    return bytes;
}

// `visible` is the part of the mesh that can show, in the same scaled mesh
// space the tessellation uses. The whole mesh is tessellated when it fits the
// geometry budget, so pans reuse it. A mesh too large for that at this
// magnification keeps only the patches near the visible part (a neighbourhood
// snapped to a grid, so small pans still hit), then coarsens its grid until
// it fits. Null means even that did not fit: the caller falls back to the
// texture brush for this one paint rather than failing the frame.
const MeshCacheEntry *meshBuffersFor(GrDirectContext *context, const MeshGradient &mesh, const QTransform &device, const QRectF &visible, bool conservativeCoverage, MeshGradient::CoveragePass pass) {
    // Buffers belong to their context; a new one starts a new cache.
    if (g_meshContext != context) { g_meshBuffers.clear(); g_meshContext = context; }
    const size_t budget = size_t(g_meshBuffers.maxCost()) * 1024;
    QString key = mesh.fingerprint() + QStringLiteral("|%1|%2|%3,%4,%5,%6").arg(conservativeCoverage).arg(int(pass))
        .arg(device.m11(),0,'g',17).arg(device.m12(),0,'g',17).arg(device.m21(),0,'g',17).arg(device.m22(),0,'g',17);
    QRectF clip;
    qreal cellPixels = conservativeCoverage ? 4 : kMeshCellPixels;
    if (meshTessellationBytes(mesh, device, {}, cellPixels, conservativeCoverage) > budget) {
        if (visible.isEmpty()) return nullptr;
        const qreal unit = std::max({visible.width(), visible.height(), 256.0});
        clip = QRectF(QPointF(std::floor(visible.left() / unit - .5) * unit, std::floor(visible.top() / unit - .5) * unit),
                      QPointF(std::ceil(visible.right() / unit + .5) * unit, std::ceil(visible.bottom() / unit + .5) * unit));
        while (meshTessellationBytes(mesh, device, clip, cellPixels, conservativeCoverage) > budget) {
            if (cellPixels >= 4096) return nullptr;
            cellPixels *= 2;
        }
        key += QStringLiteral("|%1,%2,%3,%4|%5").arg(clip.x()).arg(clip.y()).arg(clip.width()).arg(clip.height()).arg(cellPixels);
    }
    if (auto *hit = g_meshBuffers.object(key)) return hit;
    MeshCacheEntry entry;
    // Patches are merged into as few buffers as sixteen-bit indices allow, so
    // a mesh is usually one draw: a custom mesh program does not batch with
    // its neighbours, and a draw apiece costs more than the triangles.
    std::vector<MeshGradient::Patch> merged;
    for (const MeshGradient::Patch &patch : mesh.tessellate(device, clip, cellPixels, conservativeCoverage, pass)) {
        if (patch.vertices.empty() || patch.indices.empty()) continue;
        if (merged.empty() || merged.back().vertices.size() + patch.vertices.size() > 65535) merged.push_back(patch);
        else {
            MeshGradient::Patch &into = merged.back();
            const uint16_t offset = uint16_t(into.vertices.size());
            into.vertices.insert(into.vertices.end(), patch.vertices.begin(), patch.vertices.end());
            for (uint16_t index : patch.indices) into.indices.push_back(uint16_t(index + offset));
        }
    }
    size_t bytes = 0;
    for (const auto &patch : merged) bytes += patch.vertices.size() * sizeof(MeshGradient::Vertex) + patch.indices.size() * sizeof(uint16_t);
    const int cost = int(std::max<size_t>(4, (bytes + 1023) / 1024));
    if (cost > g_meshBuffers.maxCost()) return nullptr;
    for (const MeshGradient::Patch &patch : merged) {
        MeshPatchBuffers buffers;
        buffers.vertices = SkMeshes::MakeVertexBuffer(context, patch.vertices.data(), patch.vertices.size() * sizeof(MeshGradient::Vertex));
        buffers.indices = SkMeshes::MakeIndexBuffer(context, patch.indices.data(), patch.indices.size() * sizeof(uint16_t));
        if (!buffers.vertices || !buffers.indices) return nullptr;
        buffers.vertexCount = patch.vertices.size();
        buffers.indexCount = patch.indices.size();
        // Skia culls a mesh outside these, and its join ignores empty rects,
        // so take the extent directly.
        float left = patch.vertices.front().x, right = left, top = patch.vertices.front().y, bottom = top;
        for (const MeshGradient::Vertex &v : patch.vertices) {
            left = std::min(left, v.x); right = std::max(right, v.x);
            top = std::min(top, v.y); bottom = std::max(bottom, v.y);
        }
        buffers.bounds = SkRect::MakeLTRB(left, top, right, bottom);
        entry.patches.push_back(std::move(buffers));
    }
    if (entry.patches.empty()) return nullptr;
    g_meshBuffers.insert(key, new MeshCacheEntry(std::move(entry)), cost);
    balanceLayerBudget();
    return g_meshBuffers.object(key);
}
}

void SkiaPainter::fillPathWithMesh(const QPainterPath &path, const MeshGradient &mesh, const QTransform &meshToLocal) {
    tryFillPathWithMesh(path, mesh, meshToLocal);
}
bool SkiaPainter::tryFillPathWithMesh(const QPainterPath &path, const MeshGradient &mesh, const QTransform &meshToLocal, bool conservativeCoverage, MeshGradient::CoveragePass pass) {
    auto *context = d->canvas ? d->canvas->recordingContext() : nullptr;
    auto *direct = context ? context->asDirectContext() : nullptr;
    const auto spec = meshSpecification();
    if (!direct || !spec) return false;
    if (path.isEmpty() || !mesh.isValid()) return true;
    conservativeCoverage = conservativeCoverage && mesh.isOpaque();
    const bool containsMesh = conservativeCoverage && path.contains(meshToLocal.mapRect(mesh.bounds()));
    // Padding overlaps the opaque interior. Clip a partial fill or apply
    // opacity once through the GPU texture path, not separately per triangle.
    if (conservativeCoverage && ((!containsMesh && d->s.aa) || d->s.opacity < 1)) return false;
    const QTransform toDevice = meshToLocal * d->s.world * QTransform::fromScale(d->dpr, d->dpr);
    const qreal magnification = std::max(std::hypot(toDevice.m11(), toDevice.m12()), std::hypot(toDevice.m21(), toDevice.m22()));
    if (!(magnification > 0) || !std::isfinite(magnification) || !toDevice.isInvertible()) return true;
    const qreal ladder = std::pow(2.0, std::ceil(std::log2(magnification) * 4) / 4);
    // Pixel-square padding follows the actual device axes. Translation does
    // not change this geometry, so panning still reuses the same buffers.
    const QTransform tessellation = conservativeCoverage
        ? QTransform(toDevice.m11(),toDevice.m12(),toDevice.m21(),toDevice.m22(),0,0)
        : QTransform::fromScale(ladder,ladder);
    // What can show: the device clip and the filled path, in the scaled mesh
    // space the buffers are tessellated in.
    const SkIRect deviceClip = d->canvas->getDeviceClipBounds();
    const QRectF shown = QRectF(deviceClip.x(), deviceClip.y(), deviceClip.width(), deviceClip.height())
        .intersected((d->s.world * QTransform::fromScale(d->dpr, d->dpr)).mapRect(path.boundingRect()));
    if (shown.isEmpty()) return true;
    const QRectF visible = (toDevice.inverted() * tessellation).mapRect(shown);
    const MeshCacheEntry *entry = meshBuffersFor(direct, mesh, tessellation, visible, conservativeCoverage, pass);
    if (!entry) return false;
    d->canvas->save();
    if (!containsMesh) d->canvas->clipPath(skPathFrom(path), SkClipOp::kIntersect, d->s.aa);
    d->canvas->concat(toSk(meshToLocal));
    SkPaint paint;
    componentBlend(paint,d->s.blend,d->precise);
    // The default blender multiplies the paint's premultiplied colour into the
    // mesh's, so opaque white is the mesh untouched and the painter's opacity
    // scales it — without rewriting a vertex.
    paint.setColor4f(SkColor4f{1, 1, 1, float(d->s.opacity)});
    for (const MeshPatchBuffers &patch : entry->patches) {
        auto made = SkMesh::MakeIndexed(spec, SkMesh::Mode::kTriangles, patch.vertices, patch.vertexCount, 0,
                                        patch.indices, patch.indexCount, 0, nullptr, {}, patch.bounds);
        if (!made.mesh.isValid()) { qWarning("Vulkan mesh gradient rejected: %s", made.error.c_str()); break; }
        d->canvas->drawMesh(made.mesh, nullptr, paint);
    }
    d->canvas->restore();
    return true;
}

bool SkiaPainter::tryDrawRect(const QRectF &rect, const QBrush &brush, const QPen &pen) {
#ifdef HAVE_SKIA_VULKAN
    // Only display overlays use this route. Float artwork, recordings and
    // raster painters keep their own coverage and export behaviour.
    // Non-AA rects differ from stroked paths at pixel boundaries in Ganesh.
    if (!d->borrowed || !hasGpuSurfaces() || d->borrowed->imageInfo().colorType() != kRGBA_8888_SkColorType
        || !d->s.aa || d->s.world.type() > QTransform::TxTranslate || !rect.isValid()
        || !std::isfinite(rect.left()) || !std::isfinite(rect.top()) || !std::isfinite(rect.right()) || !std::isfinite(rect.bottom())
        || std::abs(rect.left()) > 1e7 || std::abs(rect.top()) > 1e7 || std::abs(rect.right()) > 1e7 || std::abs(rect.bottom()) > 1e7
        || (brush.style() != Qt::NoBrush && brush.style() != Qt::SolidPattern)
        || (pen.style() != Qt::NoPen && (pen.style() != Qt::SolidLine || pen.brush().style() != Qt::SolidPattern))) return false;
    // Convert the same four double-precision corners as the original path;
    // adding a float width to a float origin would round differently.
    const SkRect box = SkRect::MakeLTRB(rect.left(), rect.top(), rect.right(), rect.bottom());
    QImage keep;
    if (brush.style() != Qt::NoBrush) {
        SkPaint paint; d->setupBrush(paint, brush, keep); d->common(paint);
        paint.setStyle(SkPaint::kFill_Style); d->canvas->drawRect(box, paint);
    }
    if (pen.style() != Qt::NoPen) {
        SkPaint paint; d->setupBrush(paint, pen.brush(), keep); d->common(paint);
        paint.setStyle(SkPaint::kStroke_Style);
        const qreal w = pen.widthF();
        const bool cosmetic = pen.isCosmetic() || w <= 0;
        const qreal penScale = cosmetic ? 1 / d->dpr : 1;
        paint.setStrokeWidth(w > 0 && !(cosmetic && w == 1) ? float(w * penScale) : 0.f);
        paint.setStrokeCap(pen.capStyle() == Qt::RoundCap ? SkPaint::kRound_Cap : pen.capStyle() == Qt::SquareCap ? SkPaint::kSquare_Cap : SkPaint::kButt_Cap);
        paint.setStrokeJoin(pen.joinStyle() == Qt::RoundJoin ? SkPaint::kRound_Join : pen.joinStyle() == Qt::BevelJoin ? SkPaint::kBevel_Join : SkPaint::kMiter_Join);
        paint.setStrokeMiter(float(std::max<qreal>(pen.miterLimit(), 1)));
        // Keep fill then stroke as separate draws, including overlapping AA
        // coverage and translucent colours. Combining them changes pixels.
        d->canvas->drawRect(box, paint);
    }
    return true;
#else
    Q_UNUSED(rect); Q_UNUSED(brush); Q_UNUSED(pen); return false;
#endif
}

bool SkiaPainter::tryFillMarks(const std::vector<Mark> &marks, const QBrush &first, const QBrush &second) {
#ifdef HAVE_SKIA_VULKAN
    // Display overlays only, as tryDrawRect: point markers and handle dots
    // stream in batched analytic-AA GPU meshes (16,383 compound quads per draw)
    // instead of one Skia draw call per mark.
    const bool directOverlay = d->borrowed && hasGpuSurfaces() && d->borrowed->imageInfo().colorType() == kRGBA_8888_SkColorType;
    if ((!directOverlay && !d->overlayRecording)
        || !d->s.aa || d->s.world.type() > QTransform::TxTranslate
        || first.style() != Qt::SolidPattern || second.style() != Qt::SolidPattern) return false;
    for (const Mark &mark : marks) {
        const QRectF &r = mark.box;
        if (!r.isValid() || !std::isfinite(r.left()) || !std::isfinite(r.top()) || !std::isfinite(r.right()) || !std::isfinite(r.bottom())
            || std::abs(r.left()) > 1e7 || std::abs(r.top()) > 1e7 || std::abs(r.right()) > 1e7 || std::abs(r.bottom()) > 1e7) return false;
    }
    auto *direct = directOverlay ? GrAsDirectContext(d->canvas ? d->canvas->recordingContext() : nullptr) : nullptr;
    const auto spec = markMeshSpecification();
    const auto indices = d->overlayRecording ? cpuQuadIndexBuffer() : quadIndexBuffer(direct);
    if ((direct || d->overlayRecording) && spec && indices) {
        const auto premul = [&](const QColor &c) -> std::array<float, 4> {
            const float a = float(c.alphaF() * d->s.opacity);
            return {float(c.redF()) * a, float(c.greenF()) * a, float(c.blueF()) * a, a};
        };
        const auto col0 = premul(first.color()), col1 = premul(second.color());
        auto uniforms = SkData::MakeUninitialized(spec->uniformSize());
        if (const auto *u0 = spec->findUniform("c0")) std::memcpy(static_cast<char *>(uniforms->writable_data()) + u0->offset, col0.data(), 16);
        if (const auto *u1 = spec->findUniform("c1")) std::memcpy(static_cast<char *>(uniforms->writable_data()) + u1->offset, col1.data(), 16);
        SkPaint paint;
        componentBlend(paint, d->s.blend, d->precise);
        paint.setColor4f(SkColor4f{1, 1, 1, 1});
        const float dpr = float(std::max<qreal>(d->recording ? d->cosmeticDpr : d->dpr, 1.0));
        if (d->recording) d->recordedCosmetic = true;
        const float padLog = 1.0f / dpr;
        const bool canFuse = d->s.blend == SkBlendMode::kSrcOver;
        std::vector<MarkQuadVertex> verts;
        verts.reserve(std::min<size_t>(marks.size(), kMaxQuadsPerMesh) * 4);
        SkRect bounds = SkRect::MakeEmpty();
        const auto flush = [&] {
            if (verts.empty()) return;
            const size_t quads = verts.size() / 4;
            const size_t bytes = verts.size() * sizeof(MarkQuadVertex);
            auto vb = SkMeshes::MakeVertexBuffer(verts.data(), bytes);
            if (vb) {
                auto made = SkMesh::MakeIndexed(spec, SkMesh::Mode::kTriangles, std::move(vb), verts.size(), 0,
                                                indices, quads * 6, 0, uniforms, {}, bounds);
                if (made.mesh.isValid()) {
                    d->canvas->drawMesh(made.mesh, nullptr, paint);
                    if (d->recording) d->recordedPathBytes += qsizetype(bytes);
                }
            }
            verts.clear();
            bounds = SkRect::MakeEmpty();
        };
        for (size_t i = 0; i < marks.size(); ++i) {
            const Mark &outer = marks[i];
            const float ocx = float((outer.box.left() + outer.box.right()) * 0.5);
            const float ocy = float((outer.box.top() + outer.box.bottom()) * 0.5);
            const float ohw = float(outer.box.width() * 0.5);
            const float ohh = float(outer.box.height() * 0.5);
            float ihwPx = -2.0f, ihhPx = -2.0f;
            if (canFuse && i + 1 < marks.size()) {
                const Mark &inner = marks[i + 1];
                if (inner.round == outer.round && inner.second != outer.second) {
                    const float icx = float((inner.box.left() + inner.box.right()) * 0.5);
                    const float icy = float((inner.box.top() + inner.box.bottom()) * 0.5);
                    const float ihw = float(inner.box.width() * 0.5);
                    const float ihh = float(inner.box.height() * 0.5);
                    if (std::abs(icx - ocx) < 1e-4f && std::abs(icy - ocy) < 1e-4f && ihw <= ohw + 1e-4f && ihh <= ohh + 1e-4f) {
                        ihwPx = ihw * dpr; ihhPx = ihh * dpr;
                        ++i;
                    }
                }
            }
            const float qhw = ohw + padLog, qhh = ohh + padLog;
            const float qhwPx = qhw * dpr, qhhPx = qhh * dpr;
            const float ohwPx = ohw * dpr, ohhPx = ohh * dpr;
            const float isRound = outer.round ? 1.0f : 0.0f;
            const float outerSecond = outer.second ? 1.0f : 0.0f;
            const float x0 = ocx - qhw, x1 = ocx + qhw, y0 = ocy - qhh, y1 = ocy + qhh;
            if (verts.empty()) bounds = SkRect::MakeLTRB(x0, y0, x1, y1);
            else {
                if (x0 < bounds.fLeft) bounds.fLeft = x0;
                if (y0 < bounds.fTop) bounds.fTop = y0;
                if (x1 > bounds.fRight) bounds.fRight = x1;
                if (y1 > bounds.fBottom) bounds.fBottom = y1;
            }
            verts.push_back({x0, y0, -qhwPx, -qhhPx, ohwPx, ohhPx, ihwPx, ihhPx, isRound, outerSecond});
            verts.push_back({x1, y0,  qhwPx, -qhhPx, ohwPx, ohhPx, ihwPx, ihhPx, isRound, outerSecond});
            verts.push_back({x1, y1,  qhwPx,  qhhPx, ohwPx, ohhPx, ihwPx, ihhPx, isRound, outerSecond});
            verts.push_back({x0, y1, -qhwPx,  qhhPx, ohwPx, ohhPx, ihwPx, ihhPx, isRound, outerSecond});
            if (verts.size() == kMaxQuadsPerMesh * 4) flush();
        }
        flush();
        return true;
    }
    QImage keep;
    SkPaint paints[2];
    d->setupBrush(paints[0], first, keep); d->setupBrush(paints[1], second, keep);
    for (SkPaint &paint : paints) { d->common(paint); paint.setStyle(SkPaint::kFill_Style); }
    for (const Mark &mark : marks) {
        const SkRect box = SkRect::MakeLTRB(mark.box.left(), mark.box.top(), mark.box.right(), mark.box.bottom());
        if (mark.round) d->canvas->drawOval(box, paints[mark.second]);
        else d->canvas->drawRect(box, paints[mark.second]);
    }
    return true;
#else
    Q_UNUSED(marks); Q_UNUSED(first); Q_UNUSED(second); return false;
#endif
}

bool SkiaPainter::tryStrokeLines(const std::vector<QLineF> &lines, const QPen &pen) {
#ifdef HAVE_SKIA_VULKAN
    const bool directOverlay = d->borrowed && hasGpuSurfaces() && d->borrowed->imageInfo().colorType() == kRGBA_8888_SkColorType;
    if ((!directOverlay && !d->overlayRecording)
        || !d->s.aa || d->s.world.type() > QTransform::TxTranslate
        || pen.style() != Qt::SolidLine || pen.brush().style() != Qt::SolidPattern
        || pen.capStyle() == Qt::RoundCap) return false;
    auto *direct = directOverlay ? GrAsDirectContext(d->canvas ? d->canvas->recordingContext() : nullptr) : nullptr;
    const auto spec = lineMeshSpecification();
    const auto indices = d->overlayRecording ? cpuQuadIndexBuffer() : quadIndexBuffer(direct);
    if ((!direct && !d->overlayRecording) || !spec || !indices) return false;
    for (const QLineF &l : lines) {
        if (!std::isfinite(l.x1()) || !std::isfinite(l.y1()) || !std::isfinite(l.x2()) || !std::isfinite(l.y2())
            || std::abs(l.x1()) > 1e7 || std::abs(l.y1()) > 1e7 || std::abs(l.x2()) > 1e7 || std::abs(l.y2()) > 1e7) return false;
    }
    const float dpr = float(std::max<qreal>(d->recording ? d->cosmeticDpr : d->dpr, 1.0));
    if (d->recording) d->recordedCosmetic = true;
    const qreal w = pen.widthF();
    const float strokePx = pen.isCosmetic() ? float(w > 0 ? w : 1.0) : float(w > 0 ? w * dpr : 1.0);
    const float halfW = strokePx * 0.5f;
    const float padPx = 1.0f;
    const float invDpr = 1.0f / dpr;
    const float capExtPx = pen.capStyle() == Qt::SquareCap ? halfW : 0.0f;
    const QColor c = pen.color();
    const float a = float(c.alphaF() * d->s.opacity);
    const std::array<float, 4> col{float(c.redF()) * a, float(c.greenF()) * a, float(c.blueF()) * a, a};
    auto uniforms = SkData::MakeUninitialized(spec->uniformSize());
    if (const auto *u = spec->findUniform("lineColor")) std::memcpy(static_cast<char *>(uniforms->writable_data()) + u->offset, col.data(), 16);
    SkPaint paint;
    componentBlend(paint, d->s.blend, d->precise);
    paint.setColor4f(SkColor4f{1, 1, 1, 1});
    std::vector<LineQuadVertex> verts;
    verts.reserve(std::min<size_t>(lines.size(), kMaxQuadsPerMesh) * 4);
    SkRect bounds = SkRect::MakeEmpty();
    const auto flush = [&] {
        if (verts.empty()) return;
        const size_t quads = verts.size() / 4;
        const size_t bytes = verts.size() * sizeof(LineQuadVertex);
        auto vb = SkMeshes::MakeVertexBuffer(verts.data(), bytes);
        if (vb) {
            auto made = SkMesh::MakeIndexed(spec, SkMesh::Mode::kTriangles, std::move(vb), verts.size(), 0,
                                            indices, quads * 6, 0, uniforms, {}, bounds);
            if (made.mesh.isValid()) {
                d->canvas->drawMesh(made.mesh, nullptr, paint);
                if (d->recording) d->recordedPathBytes += qsizetype(bytes);
            }
        }
        verts.clear();
        bounds = SkRect::MakeEmpty();
    };
    const float halfExtLog = (halfW + padPx) * invDpr;
    const float endExtLog = (capExtPx + padPx) * invDpr;
    const float perpVal = halfW + padPx;
    for (const QLineF &l : lines) {
        const float dx = float(l.x2() - l.x1()), dy = float(l.y2() - l.y1());
        const float lenLog = std::hypot(dx, dy);
        if (lenLog < 1e-6f) continue;
        const float ux = dx / lenLog, uy = dy / lenLog;
        const float nx = -uy, ny = ux;
        const float lenPx = lenLog * dpr + 2.0f * capExtPx;
        const float a0 = -padPx, a1 = lenPx + padPx;
        const float ax = float(l.x1()) - ux * endExtLog, ay = float(l.y1()) - uy * endExtLog;
        const float bx = float(l.x2()) + ux * endExtLog, by = float(l.y2()) + uy * endExtLog;
        const float p0x = ax - nx * halfExtLog, p0y = ay - ny * halfExtLog;
        const float p1x = bx - nx * halfExtLog, p1y = by - ny * halfExtLog;
        const float p2x = bx + nx * halfExtLog, p2y = by + ny * halfExtLog;
        const float p3x = ax + nx * halfExtLog, p3y = ay + ny * halfExtLog;
        const float minX = std::min({p0x, p1x, p2x, p3x}), maxX = std::max({p0x, p1x, p2x, p3x});
        const float minY = std::min({p0y, p1y, p2y, p3y}), maxY = std::max({p0y, p1y, p2y, p3y});
        if (verts.empty()) bounds = SkRect::MakeLTRB(minX, minY, maxX, maxY);
        else {
            if (minX < bounds.fLeft) bounds.fLeft = minX;
            if (minY < bounds.fTop) bounds.fTop = minY;
            if (maxX > bounds.fRight) bounds.fRight = maxX;
            if (maxY > bounds.fBottom) bounds.fBottom = maxY;
        }
        verts.push_back({p0x, p0y, a0, -perpVal, lenPx, halfW});
        verts.push_back({p1x, p1y, a1, -perpVal, lenPx, halfW});
        verts.push_back({p2x, p2y, a1,  perpVal, lenPx, halfW});
        verts.push_back({p3x, p3y, a0,  perpVal, lenPx, halfW});
        if (verts.size() == kMaxQuadsPerMesh * 4) flush();
    }
    flush();
    return true;
#else
    Q_UNUSED(lines); Q_UNUSED(pen); return false;
#endif
}

void SkiaPainter::fillPath(const QPainterPath &path, const QBrush &brush) {
    if (!d->canvas || path.isEmpty()) return;
    QImage keep;
    SkPaint paint;
    if (!d->setupBrush(paint, brush, keep)) return;
    d->common(paint);
    paint.setStyle(SkPaint::kFill_Style);
    const auto skPath = skPathFrom(path);
    if (d->recording) d->recordedPathBytes += qsizetype(skPath.approximateBytesUsed());
#ifdef HAVE_SKIA_VULKAN
    // Precise solid paints use a uniform shader to retain their components.
    // The coverage shader has its own float uniform, so pass the solid colour
    // directly while retaining opacity and the ordinary paint for fallback.
    auto coveragePaint=paint;
    if(d->precise && brush.style()==Qt::SolidPattern){coveragePaint.setShader(nullptr);coveragePaint.setColor4f(toSk(brush.color()));d->common(coveragePaint);}
    if (drawFineCoverage(skPath, coveragePaint)) return;
#endif
    d->canvas->drawPath(skPath, paint);
}

void SkiaPainter::strokePath(const QPainterPath &path, const QPen &pen, const QList<bool> &closedContours) {
    if (!d->canvas || path.isEmpty() || pen.style() == Qt::NoPen) return;
    QImage keep;
    SkPaint paint;
    if (!d->setupBrush(paint, pen.brush(), keep)) return;
    d->common(paint);
    paint.setStyle(SkPaint::kStroke_Style);
    const qreal w = pen.widthF();
    const bool cosmetic = pen.isCosmetic() || w <= 0;
    // Cosmetic paths retain the device-pixel-ratio matrix below. Cancel its
    // scale for both width and dash lengths: Qt measures these in physical
    // pixels, including on fractional/high-DPI displays. Width zero remains
    // Skia's one-device-pixel hairline.
    const qreal penScale = cosmetic ? 1 / (d->recording ? d->cosmeticDpr : d->dpr) : 1;
    if (cosmetic && d->recording) d->recordedCosmetic = true;
    // An explicit one-pixel cosmetic pen is a hairline too. Express it
    // exactly instead of multiplying reciprocal DPRs at playback.
    paint.setStrokeWidth(w > 0 && !(cosmetic && w == 1) ? float(w * penScale) : 0.0f);
    paint.setStrokeCap(pen.capStyle() == Qt::RoundCap ? SkPaint::kRound_Cap : pen.capStyle() == Qt::SquareCap ? SkPaint::kSquare_Cap : SkPaint::kButt_Cap);
    paint.setStrokeJoin(pen.joinStyle() == Qt::RoundJoin ? SkPaint::kRound_Join : pen.joinStyle() == Qt::BevelJoin ? SkPaint::kBevel_Join : SkPaint::kMiter_Join);
    paint.setStrokeMiter(float(std::max<qreal>(pen.miterLimit(), 1)));
    if (pen.style() == Qt::CustomDashLine && !pen.dashPattern().isEmpty()) {
        const qreal unit = (w > 0 ? w : 1) * penScale;
        std::vector<SkScalar> iv;
        for (qreal v : pen.dashPattern()) iv.push_back(float(std::max<qreal>(v, 1e-3) * unit));
        if (iv.size() % 2) iv.insert(iv.end(), iv.begin(), iv.end());
        paint.setPathEffect(SkDashPathEffect::Make(SkSpan<const SkScalar>(iv.data(), iv.size()), float(pen.dashOffset() * unit)));
    }
    if (cosmetic) {
        // Width in device pixels whatever the zoom: the path goes to
        // device space and the stroke happens there.
        d->canvas->save();
        const bool translation = d->s.world.type() <= QTransform::TxTranslate;
        const auto ratio = QTransform::fromScale(d->dpr, d->dpr);
        // Preserve the same path coordinates for fresh and recorded strokes.
        // Baking translations into float path points before DPR scaling can
        // shift fractional coverage relative to a translated recording.
        d->canvas->setMatrix(toSk(translation ? d->s.world * ratio : ratio));
        const auto skPath = skPathFrom(translation ? path : d->s.world.map(path),closedContours);
        if (d->recording) d->recordedPathBytes += qsizetype(skPath.approximateBytesUsed());
        d->canvas->drawPath(skPath, paint);
        d->canvas->restore();
        return;
    }
    const auto skPath = skPathFrom(path,closedContours);
    if (d->recording) d->recordedPathBytes += qsizetype(skPath.approximateBytesUsed());
    d->canvas->drawPath(skPath, paint);
}

namespace {
// Workers for CPU raster rows. No worker enters the application renderer or
// submits more pool work; callers create surfaces and Qt objects beforehand.
QThreadPool &cpuRowPool() {
    static auto pool=[] {
        auto p=std::make_unique<QThreadPool>();
        p->setMaxThreadCount(std::clamp(QThread::idealThreadCount()-1,1,31));return p;
    }();
    return *pool;
}
// Runs work(0..count-1), the first on this thread, and rethrows a failure.
void runCpuRows(int count, const std::function<void(int)> &work) {
    QSemaphore complete;std::exception_ptr failure;std::mutex failureMutex;
    const auto run=[&](int i) {
        try { work(i); }
        catch(...) { std::lock_guard lock(failureMutex);if(!failure)failure=std::current_exception(); }
    };
    for(int i=1;i<count;++i)cpuRowPool().start([&,i]{run(i);complete.release();});
    run(0);complete.acquire(count-1);
    if(failure)std::rethrow_exception(failure);
}
bool drawCpuImageRows(SkSurface &surface, SkCanvas &canvas, const SkImage &image,
                      const SkRect &destination, const SkSamplingOptions &sampling, const SkPaint &paint) {
    if (qEnvironmentVariableIsSet("OMAVECTOR_NO_CPU_IMAGE_ROWS") || QThread::idealThreadCount()<2
        || !canvas.isClipRect() || !canvas.getTotalMatrix().isScaleTranslate()
        || (paint.asBlendMode()!=SkBlendMode::kSrcOver && paint.asBlendMode()!=SkBlendMode::kSrc)) return false;
    // In the raster backend isClipRect() proves a fully opaque integer
    // rectangle (SkRasterClip/SkAAClip); a fractional AA/path clip stays serial.
    const SkMatrix matrix=canvas.getTotalMatrix();
    const SkIRect clip=canvas.getDeviceClipBounds();
    SkRect affected=matrix.mapRect(destination);
    if (!affected.isFinite()) return false;
    affected.outset(1,1);
    if (!affected.intersect(SkRect::Make(clip))) return false;
    const SkIRect rows=affected.roundOut();
    const qint64 area=qint64(rows.width())*rows.height();
    if (area<256*1024) return false;
    const int count=std::min({std::clamp(QThread::idealThreadCount(),1,32),int(area/(128*1024)),rows.height()});
    if(count<2)return false;
    SkPixmap output,input;
    if (!surface.peekPixels(&output) || output.colorType()!=kRGBA_F32_SkColorType
        || !image.peekPixels(&input)) return false;
    // Sampling from the destination, including a view into its storage, is
    // ordered work. Never split it between readers and writers on other rows.
    const auto out=reinterpret_cast<quintptr>(output.addr()),in=reinterpret_cast<quintptr>(input.addr());
    if (out<in+input.computeByteSize() && in<out+output.computeByteSize()) return false;
    surface.notifyContentWillChange(SkSurface::kRetain_ContentChangeMode);
    if (!surface.peekPixels(&output)) return false;
    // Wrap the original full image for each worker. Rebasing row surfaces
    // changes float sampling coordinates at fractional scales. Integer device
    // clips give disjoint writes while preserving the original raster phase.
    std::vector<sk_sp<SkSurface>> targets;
    for(int i=0;i<count;++i) {
        auto target=SkSurfaces::WrapPixels(output.info(),output.writable_addr(),output.rowBytes(),&surface.props());
        if(!target)return false;
        auto *worker=target->getCanvas();
        worker->clipIRect(SkIRect::MakeLTRB(clip.left(),rows.top()+rows.height()*i/count,
                                          clip.right(),rows.top()+rows.height()*(i+1)/count));
        worker->setMatrix(matrix);targets.push_back(std::move(target));
    }
    // All Qt/image ownership operations and surface creation happen above.
    runCpuRows(count,[&](int i) { targets[size_t(i)]->getCanvas()->drawImageRect(&image,destination,sampling,&paint); });
    if(qEnvironmentVariableIsSet("OMAVECTOR_TRACE_CPU_IMAGE_ROWS"))qWarning("CPU-IMAGE-ROWS");
    return true;
}
}

bool SkiaPainter::drawPageResult(const QPoint &at, const QImage &image) {
    if(!d->img || d->gpu || !d->surface || d->canvas!=d->surface->getCanvas())return false;
    QImage keep;const auto pixels=wrapImage(image,keep,false);
    if(!pixels)return false;
    SkAutoCanvasRestore restore(d->canvas,true);d->canvas->resetMatrix();
    SkPaint paint;paint.setColor4f({1,1,1,1});paint.setBlendMode(SkBlendMode::kSrc);paint.setAntiAlias(d->s.aa);
    d->canvas->drawImage(pixels.get(),at.x(),at.y(),SkSamplingOptions(SkFilterMode::kNearest),&paint);
    return true;
}

bool SkiaPainter::composePageTarget(const QImage &front, const QRect &bounds, QPainter::CompositionMode mode) {
    if (qEnvironmentVariableIsSet("OMAVECTOR_NO_CPU_PAGE_DIRECT")
        || mode!=QPainter::CompositionMode_SourceOver || !d->img || d->gpu || !d->surface
        || d->canvas!=d->surface->getCanvas() || !d->canvas->isClipRect()
        || front.format()!=OmaColor::PaintFormat) return false;
    const auto clip=d->canvas->getDeviceClipBounds();
    const QRect area=bounds.intersected(QRect(clip.x(),clip.y(),clip.width(),clip.height()));
    if(area.isEmpty())return true;
    SkPixmap pixels;
    if (!d->surface->peekPixels(&pixels) || pixels.colorType()!=kRGBA_F32_SkColorType
        || !QRect(0,0,pixels.width(),pixels.height()).contains(area)) return false;
    // A retained source may be the destination itself or an offset view of
    // it. The ordinary path samples that source before any destination write.
    const auto input=reinterpret_cast<quintptr>(front.constBits()),output=reinterpret_cast<quintptr>(pixels.addr());
    if(input<output+pixels.computeByteSize() && output<input+quintptr(front.sizeInBytes()))return false;
    d->surface->notifyContentWillChange(SkSurface::kRetain_ContentChangeMode);
    if (!d->surface->peekPixels(&pixels)) return false;
    SkImageInfo info;size_t stride=0;SkIPoint origin;
    void *top=d->canvas->accessTopLayerPixels(&info,&stride,&origin);
    if(top!=pixels.addr() || info!=pixels.info() || stride!=pixels.rowBytes() || origin!=SkIPoint::Make(0,0))return false;
    // isClipRect proves opaque integer coverage in Skia's raster clip. Wrap
    // only those pixels; never detach or change ownership of the active image.
    const QPoint offset=area.topLeft()-bounds.topLeft();
    const QImage source(front.constScanLine(offset.y())+offset.x()*16,
                        area.width(),area.height(),front.bytesPerLine(),OmaColor::PaintFormat);
    QImage target(static_cast<uchar *>(top)+area.y()*stride+area.x()*16,
                  area.width(),area.height(),qsizetype(stride),OmaColor::PaintFormat);
    composePageSourceOver(source,target,pageBlend);
    if(qEnvironmentVariableIsSet("OMAVECTOR_TRACE_CPU_PAGE_DIRECT"))qWarning("CPU-PAGE-DIRECT");
    return true;
}

void SkiaPainter::drawImage(const QRectF &dest, const QImage &img) {
    if (!d->canvas || img.isNull() || dest.isEmpty()) return;
    if(d->img && drawPageImage(*d->img,dest,img))return;
    QImage keep;
    sk_sp<SkImage> im = wrapImage(img, keep, d->gpu, d->precise);
    if (!im) return;
#ifdef HAVE_SKIA_VULKAN
    if(drawPageLayer(im.get(),dest))return;
#endif
    SkPaint paint;
    paint.setColor4f(SkColor4f{1, 1, 1, 1});
    d->common(paint);
    if (d->img && !d->gpu && d->surface && d->canvas==d->surface->getCanvas()
        && drawCpuImageRows(*d->surface,*d->canvas,*im,toSk(dest),d->sampling(),paint)) return;
    d->canvas->drawImageRect(im.get(), toSk(dest), d->sampling(), &paint);
}

void SkiaPainter::setAntialias(bool on) { d->s.aa = on; }
bool SkiaPainter::antialias() const { return d->s.aa; }
void SkiaPainter::setSmoothImages(bool on) { d->s.smooth = on; }
bool SkiaPainter::smoothImages() const { return d->s.smooth; }
QSizeF SkiaPainter::deviceSize() const { return QSizeF(d->pixels) / d->dpr; }
qreal SkiaPainter::devicePixelRatio() const { return d->dpr; }
std::unique_ptr<Painter> SkiaPainter::layer(QImage &target) const {
    auto lp = std::make_unique<SkiaPainter>(target);
    lp->setAntialias(antialias());
    lp->setSmoothImages(smoothImages());
    return lp;
}

// A true Gaussian through Skia's blur image filter: the pixels are copied
// out (the filter reads while the surface writes), the layer cleared and
// the blurred copy drawn back. Edges clamp, as the Qt box blur's do.
void SkiaPainter::blur(QImage &img, qreal sigmaPx) const { blurRows(img, sigmaPx, 0); }
void SkiaPainter::blurPreview(QImage &img, qreal sigmaPx) const { blurRows(img, sigmaPx, 0, true); }
void SkiaPainter::blurRows(QImage &img, qreal sigmaPx, int bands, bool preview) {
    if (sigmaPx < 0.3 || img.isNull()) return;
    if (img.format() != QImage::Format_ARGB32_Premultiplied && img.format() != OmaColor::PaintFormat) img = img.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    const bool f32 = img.format() == OmaColor::PaintFormat;
    const SkImageInfo info = SkImageInfo::Make(img.width(), img.height(), f32 ? kRGBA_F32_SkColorType : kBGRA_8888_SkColorType, kPremul_SkAlphaType);
    sk_sp<SkImage> src = SkImages::RasterFromPixmapCopy(SkPixmap(info, img.constBits(), img.bytesPerLine()));
    if (!src) { Effects::gaussianBlur(img, sigmaPx); return; }
    // Skia's fast raster blur takes only 8-bit pixels; float pixels use its
    // per-pixel shader algorithm. Split those rows between workers. Each one
    // wraps the whole image and clips to its rows, so the filter keeps the
    // whole image's pixel grid and computes only the rows it writes. Above
    // sigma 4 Skia first downscales the requested area, whose grid depends on
    // that area. Exact rendering keeps those blurs whole. Previews can split
    // the two axes instead, clipping only perpendicular to each blur axis.
    // That keeps its downsampling grid and changes only float summation order.
    const qint64 minimumPixels = preview && sigmaPx > 4 && sigmaPx <= 12 ? 64 * 1024 : 256 * 1024;
    if (bands <= 0)
        bands = !f32 || QThread::idealThreadCount() < 2 || qint64(img.width()) * img.height() < minimumPixels ? 1
            : std::min({std::clamp(QThread::idealThreadCount(), 1, 32), std::max(1, img.height() / 64)});
    if (preview && sigmaPx > 4 && sigmaPx <= 12 && f32 && bands > 1
        && std::min(img.width(), img.height()) >= 128
        && qint64(img.width()) * img.height() <= 4 * 1024 * 1024) {
        // One extra float image, at most 64 MiB. Wider blurs already gain
        // more from Skia's downscaling than from two parallel passes.
        QImage horizontal(img.size(), img.format());
        const auto axes = [&] {
            if (horizontal.isNull()) return false;
            std::array<std::vector<sk_sp<SkSurface>>, 2> surfaces;
            for (int axis = 0; axis < 2; ++axis) {
                QImage &result = axis ? img : horizontal;
                const int count = std::min(bands, axis ? img.width() : img.height());
                void *pixels = result.bits();
                for (int i = 0; i < count; ++i) {
                    auto surface = SkSurfaces::WrapPixels(info, pixels, result.bytesPerLine());
                    if (!surface) return false;
                    const auto clip = axis ? SkIRect::MakeLTRB(img.width() * i / count, 0, img.width() * (i + 1) / count, img.height())
                        : SkIRect::MakeLTRB(0, img.height() * i / count, img.width(), img.height() * (i + 1) / count);
                    surface->getCanvas()->clipIRect(clip);
                    surfaces[axis].push_back(std::move(surface));
                }
            }
            const auto pass = [&](int axis) {
                const auto filter = SkImageFilters::Blur(axis ? 0 : float(sigmaPx), axis ? float(sigmaPx) : 0,
                                                        SkTileMode::kClamp, nullptr);
                runCpuRows(int(surfaces[axis].size()), [&](int i) {
                    auto *canvas = surfaces[axis][size_t(i)]->getCanvas();
                    canvas->clear(SK_ColorTRANSPARENT);
                    SkPaint paint; paint.setImageFilter(filter);
                    canvas->drawImage(src.get(), 0, 0, SkSamplingOptions(), &paint);
                });
            };
            pass(0);
            // Retain the intermediate pixels if Skia keeps the filter source.
            // They are immutable after the horizontal pass has completed.
            auto intermediate = SkImages::RasterFromPixmap(SkPixmap(info, horizontal.constBits(), horizontal.bytesPerLine()),
                [](const void *, void *context) { delete static_cast<QImage *>(context); }, new QImage(horizontal));
            if (!intermediate) return false;
            src = std::move(intermediate);
            pass(1);
            return true;
        };
        if (axes()) return;
    }
    if (sigmaPx > 4) bands = 1;
    bands = std::clamp(bands, 1, std::max(1, img.height()));
    std::vector<sk_sp<SkSurface>> targets;
    for (int i = 0; i < bands; ++i) {
        auto target = SkSurfaces::WrapPixels(info, img.bits(), img.bytesPerLine());
        if (!target) { Effects::gaussianBlur(img, sigmaPx); return; }
        target->getCanvas()->clipIRect(SkIRect::MakeLTRB(0, img.height() * i / bands, img.width(), img.height() * (i + 1) / bands));
        targets.push_back(std::move(target));
    }
    const auto filter = SkImageFilters::Blur(float(sigmaPx), float(sigmaPx), SkTileMode::kClamp, nullptr);
    const auto draw = [&](int i) {
        SkCanvas *c = targets[size_t(i)]->getCanvas();
        c->clear(SK_ColorTRANSPARENT);
        SkPaint paint; paint.setImageFilter(filter);
        c->drawImage(src.get(), 0, 0, SkSamplingOptions(), &paint);
    };
    if (bands == 1) draw(0);
    else runCpuRows(bands, draw);
}

#ifdef HAVE_SKIA_VULKAN
SkiaPainter::SkiaPainter(SkSurface *surface, qreal dpr) : d(std::make_unique<Impl>()) {
    d->borrowed = surface; d->canvas = surface->getCanvas();
    d->precise=surface->imageInfo().colorType()==kRGBA_F32_SkColorType;
    d->gpu = true;
    d->pixels = QSize(surface->width(), surface->height()); d->dpr = dpr;
    d->saveCount = d->canvas->getSaveCount(); d->canvas->save(); d->applyMatrix();
}
std::unique_ptr<PaintSurface> SkiaPainter::makeSurface(QSize pixels, qreal dpr, bool coverage) const {
    if (!d->borrowed) return Painter::makeSurface(pixels, dpr, coverage);
    return std::make_unique<SkiaGpuSurface>(d->borrowed->recordingContext(), pixels, dpr, antialias(), smoothImages(),preciseComponents || d->precise,rgbBackdropComponents);
}
void SkiaPainter::drawSurface(const QPointF &at, const PaintSurface &surface) {
    const auto *gpu = dynamic_cast<const SkiaGpuSurface *>(&surface);
    if (!gpu) { Painter::drawSurface(at, surface); return; }
    const auto image = gpu->snapshot();
    if(drawPageLayer(image.get(),QRectF(at,gpu->logicalSize())))return;
    SkPaint paint; d->common(paint);
    d->canvas->drawImageRect(image, toSk(QRectF(at, gpu->logicalSize())), d->sampling(), &paint);
}
bool SkiaPainter::drawPageLayer(SkImage *image,const QRectF &destination) {
    if(!pageBlend.active()||!d->borrowed||!image)return false;
    const auto bytes=quint64(d->pixels.width())*d->pixels.height()*d->borrowed->imageInfo().bytesPerPixel();
    SkiaGpuSurface::reclaimSnapshots(d->borrowed->recordingContext(),bytes);
    SkiaGpuSurface::reserveSnapshot(bytes);
    auto backdrop=d->borrowed->makeImageSnapshot();if(!backdrop)throw std::runtime_error("Cannot retain the PDF page backdrop");
    SkiaGpuSurface::trackSnapshot(backdrop,bytes);
    const auto matrix=toSk(QTransform::fromScale(destination.width()/image->width(),destination.height()/image->height())
        *QTransform::fromTranslate(destination.x(),destination.y())*d->s.world*QTransform::fromScale(d->dpr,d->dpr));
    auto source=image->makeShader(SkTileMode::kDecal,SkTileMode::kDecal,d->sampling(),&matrix);
    auto background=backdrop->makeShader(SkSamplingOptions());
    const auto convert=[&](sk_sp<SkShader> shader,bool forward) {
        if (!pageBlend.srgbTransfer) return SkiaGpuSurface::rgbShader(shader,forward?pageBlend.toSource:pageBlend.toLinear,pageBlend.edge,nullptr,forward);
        const bool decode=(pageBlend.srgbTransfer>0)==forward;
        return shader->makeWithColorFilter(decode?SkColorFilters::SRGBToLinearGamma():SkColorFilters::LinearToSRGBGamma());
    };
    auto convertedSource=pageBlend.sourceComponents?source:convert(source,true), convertedBackground=convert(background,true);
    static const auto blend=SkRuntimeEffect::MakeForShader(SkString(R"(
        uniform shader foreground; uniform float opacity;
        half4 main(float2 p){return foreground.eval(p)*opacity;}
    )")).effect;
    if(!blend||!convertedSource||!convertedBackground)throw std::runtime_error("Cannot prepare PDF page composition");
    SkRuntimeShaderBuilder combine(blend);combine.child("foreground")=convertedSource;combine.uniform("opacity")=float(d->s.opacity);
    auto mapped=convert(SkShaders::Blend(d->s.blend,convertedBackground,combine.makeShader()),false);
    // Preserve untouched destination pixels exactly, avoiding a colour roundtrip
    // in the transparent margins around the artwork.
    static const auto preserve=SkRuntimeEffect::MakeForShader(SkString(R"(
        uniform shader result;uniform shader foreground;uniform shader background;
        half4 main(float2 p){return foreground.eval(p).a>0?result.eval(p):background.eval(p);}
    )")).effect;
    SkRuntimeShaderBuilder output(preserve);output.child("result")=mapped;output.child("foreground")=source;output.child("background")=background;
    SkPaint paint;paint.setShader(output.makeShader());paint.setBlendMode(SkBlendMode::kSrc);paint.setAntiAlias(d->s.aa);
    QPainterPath bounds;bounds.addRect(destination);const auto device=d->s.world*QTransform::fromScale(d->dpr,d->dpr);
    d->canvas->save();d->canvas->resetMatrix();d->canvas->drawPath(skPathFrom(device.map(bounds)),paint);d->canvas->restore();return true;
}
bool SkiaPainter::drawComponentImage(const QRectF &dest, const QImage &preview, const QImage &components,
                                    const QImage &table, int edge) {
    if (!hasGpuSurfaces() || preview.isNull() || dest.isEmpty()) return false;
    QImage keepPreview, keepComponents;
    auto alpha = wrapImage(preview, keepPreview, true);
    auto colors = components.isNull() ? alpha : wrapImage(components, keepComponents, true, d->precise);
    if (!alpha || !colors) return false;
    // Convert each texel before filtering, as the component reference does.
    // Filtering unassociated colour and alpha separately produces fringes.
    const SkSamplingOptions nearest;
    auto source = colors->makeShader(nearest);
    if (!components.isNull()) {
        static const auto effect = SkRuntimeEffect::MakeForShader(SkString(R"(
            uniform shader colors;
            uniform shader coverage;
            half4 main(float2 p) { half a = coverage.eval(p).a; return half4(colors.eval(p).rgb * a, a); }
        )")).effect;
        if (!effect) return false;
        SkRuntimeShaderBuilder b(effect);
        b.child("colors") = source; b.child("coverage") = alpha->makeShader(nearest);
        source = b.makeShader();
    }
    auto shader = table.isNull() && edge == 0 ? std::move(source)
        : SkiaGpuSurface::rgbShader(std::move(source), table, edge, nullptr, false, d->precise);
    if (!shader) return false;
    if (smoothImages()) {
        static const auto filter = SkRuntimeEffect::MakeForShader(SkString(R"(
            uniform shader mapped;
            half4 main(float2 p) {
                float2 at = p - .5, f = fract(at), lo = floor(at) + .5;
                return mix(mix(mapped.eval(lo), mapped.eval(lo + float2(1,0)), f.x),
                           mix(mapped.eval(lo + float2(0,1)), mapped.eval(lo + float2(1,1)), f.x), f.y);
            }
        )")).effect;
        if (!filter) return false;
        SkRuntimeShaderBuilder b(filter); b.child("mapped") = shader; shader = b.makeShader();
    }
    const QTransform matrix = QTransform::fromScale(dest.width()/preview.width(), dest.height()/preview.height())
        * QTransform::fromTranslate(dest.x(), dest.y());
    SkPaint paint; d->common(paint); paint.setShader(shader->makeWithLocalMatrix(toSk(matrix)));
    d->canvas->drawRect(toSk(dest), paint);
    return true;
}

namespace {
// Layers kept between the frames of one canvas gesture. A cached layer is a
// snapshot and the device rectangle it belongs at; the renderer only asks for
// one when it can prove the content and the position are both unchanged, and
// drops the lot as soon as that stops being true.
struct CachedLayer {
    sk_sp<SkImage> image;
    QRectF at;
};
thread_local QCache<quint64, CachedLayer> g_layers(192 * 1024);
thread_local GrDirectContext *g_layerContext = nullptr;
// GPU-rendered tiles only; no CPU bitmap upload. Keys include the immutable
// picture identity, scale level and tile location, independent of pan/drag.
thread_local QCache<QByteArray, sk_sp<SkImage>> g_vectorTiles(128 * 1024);
thread_local GrDirectContext *g_vectorContext = nullptr;
thread_local quint64 g_vectorTileHits = 0;
thread_local int g_vectorTilesBuilt = 0;
thread_local quint64 g_vectorTileBuilds = 0;
void balanceLayerBudget() {
    g_gpuTiles.setMaxCost(g_cacheBudgetKiB/4);
    // Let vector tiles use otherwise idle cache space. A fixed half-budget
    // would make large visible drawings evict their own tiles on every zoom frame.
    g_vectorTiles.setMaxCost(std::max<qsizetype>(0, g_cacheBudgetKiB-g_meshBuffers.totalCost()-g_gpuTiles.totalCost()));
    g_layers.setMaxCost(std::max<qsizetype>(0, g_cacheBudgetKiB-g_meshBuffers.totalCost()-g_vectorTiles.totalCost()-g_gpuTiles.totalCost()));
}

}

// Very small outlines need more coverage precision than a handful of MSAA
// samples. Integrate simple outlines over each pixel on the GPU. Curve
// preparation matches Qt's flattened, 1/64-pixel outline. The GPU integrates
// 1/256-pixel edge cells and applies Qt's signed coverage rounding.
// Outlines with multiple contours, crossings or too many vertices use bounded
// 8x GPU coverage instead. Neither route rasterizes or uploads a CPU mask.
bool SkiaPainter::drawFineCoverage(const SkPath &path, const SkPaint &paint) {
    if (!hasGpuSurfaces() || !d->borrowed ||
        (d->borrowed->imageInfo().colorType() != kRGBA_F16_SkColorType &&
         d->borrowed->imageInfo().colorType() != kRGBA_F32_SkColorType) ||
        !d->s.aa || paint.getShader() || d->s.blend != SkBlendMode::kSrcOver || path.countVerbs() < 3 ||
        !d->s.world.isAffine())
        return false;
    const auto device = d->s.world * QTransform::fromScale(d->dpr, d->dpr);
    const auto local = path.getBounds();
    const auto extent = device.mapRect(QRectF(local.x(), local.y(), local.width(), local.height()));
    if (!std::isfinite(extent.x()) || !std::isfinite(extent.y()) || !std::isfinite(extent.width()) ||
        !std::isfinite(extent.height()) || extent.height() <= 0 || extent.height() > 16 || extent.width() > 2048 ||
        std::abs(extent.x()) > 1e7 || std::abs(extent.y()) > 1e7)
        return false;
    const auto clip = d->canvas->getDeviceClipBounds();
    const auto box = extent.adjusted(-1, -1, 1, 1)
                         .toAlignedRect()
                         .intersected(QRect(clip.x(), clip.y(), clip.width(), clip.height()));
    if (box.isEmpty())
        return true;
    // A signed edge integral gives the area inside the pixel square for a
    // simple outline, including concave polygons. Reject crossings before
    // using it: winding/even-odd fills need more than signed area there.
    std::vector<QPointF> vertices;
    bool polygon = true;
    constexpr size_t maxVertices = 64;
    // Share the CPU renderer's curve tolerance before mapping and quantizing.
    qreal outlineScale = 1;
    qt_scaleForTransform(device, &outlineScale);
    const auto append = [&](QPointF v) {
        v = QPointF(qRound64(v.x() * 64) / 64., qRound64(v.y() * 64) / 64.);
        if (vertices.empty() || vertices.back() != v)
            vertices.push_back(v);
        if (vertices.size() > maxVertices + 1)
            polygon = false;
    };
    const auto cross = [](QPointF a, QPointF b) { return a.x() * b.y() - a.y() * b.x(); };
    const auto cubic = [&](SkPoint a, SkPoint b, SkPoint c, SkPoint e) {
        QPolygonF outline;
        QBezier::fromPoints(QPointF(a.x(), a.y()), QPointF(b.x(), b.y()), QPointF(c.x(), c.y()), QPointF(e.x(), e.y()))
            .addToPolygon(&outline, outlineScale > 0 ? .25 / outlineScale : .25);
        for (const auto &v : outline) {
            append(device.map(v));
            if (!polygon)
                break;
        }
    };
    const auto mapped = [&](SkPoint p) { return device.map(QPointF(p.x(), p.y())); };
    SkPath::Iter it(path, false);
    SkPoint pts[4];
    for (auto verb = it.next(pts); verb != SkPath::kDone_Verb; verb = it.next(pts)) {
        if (verb == SkPath::kMove_Verb) {
            if (!vertices.empty()) {
                polygon = false;
                break;
            }
            append(mapped(pts[0]));
        } else if (verb == SkPath::kLine_Verb)
            append(mapped(pts[1]));
        else if (verb == SkPath::kCubic_Verb)
            cubic(pts[0], pts[1], pts[2], pts[3]);
        else if (verb != SkPath::kClose_Verb) {
            polygon = false;
            break;
        }
        if (!polygon)
            break;
    }
    if (vertices.size() > 1 && vertices.front() == vertices.back())
        vertices.pop_back();
    // A fully parsed outline collapsed by Qt's grid has no coverage.
    if (polygon && vertices.size() < 3)
        return true;
    // Crossing outlines need winding/even-odd coverage, not signed area.
    if (polygon && vertices.size() >= 3 && vertices.size() <= maxVertices) {
        for (size_t i = 0; i < vertices.size() && polygon; ++i)
            for (size_t j = i + 1; j < vertices.size(); ++j) {
                if (j == i + 1 || (i == 0 && j + 1 == vertices.size()))
                    continue;
                const auto a = vertices[i], b = vertices[(i + 1) % vertices.size()], c = vertices[j],
                           e = vertices[(j + 1) % vertices.size()];
                const auto u = b - a, v = e - c;
                const auto det = cross(u, v);
                if (std::abs(det) < 1e-12) {
                    const bool overlapX = std::max(std::min(a.x(), b.x()), std::min(c.x(), e.x())) <=
                                          std::min(std::max(a.x(), b.x()), std::max(c.x(), e.x()));
                    const bool overlapY = std::max(std::min(a.y(), b.y()), std::min(c.y(), e.y())) <=
                                          std::min(std::max(a.y(), b.y()), std::max(c.y(), e.y()));
                    if (std::abs(cross(c - a, u)) < 1e-12 && overlapX && overlapY) {
                        polygon = false;
                        break;
                    }
                    continue;
                }
                const auto t = cross(c - a, v) / det, s = cross(c - a, u) / det;
                if (t >= 0 && t <= 1 && s >= 0 && s <= 1) {
                    polygon = false;
                    break;
                }
            }
    } else
        polygon = false;
    if (polygon) {
        static const auto analyticResult = SkRuntimeEffect::MakeForShader(SkString(R"(
            uniform float2 vertices[64];
            uniform float2 offset;
            uniform int count;
            uniform float4 color;
            // Keep doubled area in integer cell units until the final signed
            // division. Taking abs before floor changes reversed-edge coverage.
            float segmentArea(float2 a, float2 b) {
                return (clamp(a.x, 0, 256) + clamp(b.x, 0, 256)) * (b.y-a.y);
            }
            float rowX(float2 a, float2 b, float y) {
                if (y == a.y) return a.x;
                if (y == b.y) return b.x;
                return a.x + floor((b.x-a.x)*(y-a.y)/(b.y-a.y));
            }
            float edgeArea(float2 a,float2 b) {
                a *= 256; b *= 256;
                float dy=b.y-a.y;
                if(dy==0)return 0;
                float low=max(0,min(a.y,b.y)),high=min(256,max(a.y,b.y));
                if(high<=low)return 0;
                float ya=dy>0?low:high,yb=dy>0?high:low;
                float2 first=float2(rowX(a,b,ya),ya),last=float2(rowX(a,b,yb),yb);
                float2 previous=first;
                float sum=0;
                for(int i=0;i<2;++i){
                    float boundary=last.x>first.x?float(i)*256:float(1-i)*256;
                    if(boundary>min(first.x,last.x) && boundary<max(first.x,last.x)){
                        float2 next=float2(boundary,first.y+floor((last.y-first.y)*(boundary-first.x)/(last.x-first.x)));
                        sum+=segmentArea(previous,next);previous=next;
                    }
                }
                return sum+segmentArea(previous,last);
            }
            float4 main(float2 p) {
                float2 origin=floor(p)-offset,first=vertices[0]-origin,previous=first;float area=0;
                for(int i=1;i<64;++i){if(i>=count)break;float2 next=vertices[i]-origin;area+=edgeArea(previous,next);previous=next;}
                area+=edgeArea(previous,first);
                return float4(color.rgb*color.a,color.a)*min(abs(floor(-area/512))/255,1);
            }
        )"));
        const auto analytic = analyticResult.effect;
        if (!analytic) {
            static bool reported = false;
            if (!reported) {
                qWarning("Cannot prepare analytic path coverage: %s", analyticResult.errorText.c_str());
                reported = true;
            }
        }
        if (analytic) {
            std::array<SkV2, 64> points{};
            for (size_t i = 0; i < vertices.size(); ++i)
                points[i] = {float(vertices[i].x() - box.x()), float(vertices[i].y() - box.y())};
            const auto color = paint.getColor4f();
            SkRuntimeShaderBuilder shader(analytic);
            shader.uniform("vertices").set(points.data(), points.size());
            shader.uniform("offset") = SkV2{float(box.x()), float(box.y())};
            shader.uniform("count") = int(vertices.size());
            shader.uniform("color") = SkV4{color.fR, color.fG, color.fB, color.fA};
            SkPaint composite;
            composite.setShader(shader.makeShader());
            d->canvas->save();
            d->canvas->resetMatrix();
            d->canvas->drawRect(toSk(QRectF(box)), composite);
            d->canvas->restore();
            return true;
        }
    }

    constexpr int factor = 8;
    const QSize pixels = box.size() * factor;
    auto *context = d->canvas->recordingContext()->asDirectContext();
    if (pixels.width() > context->maxRenderTargetSize() || pixels.height() > context->maxRenderTargetSize())
        return false;
    const auto raster = device * QTransform::fromTranslate(-box.x(), -box.y()) * QTransform::fromScale(factor, factor);
    const auto color = paint.getColor4f();
    QByteArray key("fine-coverage-v2");
    QDataStream stream(&key, QIODevice::Append);
    stream << path.getGenerationID() << pixels << raster << color.fR << color.fG << color.fB << color.fA;
    if (g_vectorContext != context) {
        g_vectorTiles.clear();
        g_vectorContext = context;
        g_vectorTileHits = 0;
        g_vectorTileBuilds = 0;
    }
    balanceLayerBudget();
    sk_sp<SkImage> image;
    const bool cache = !qEnvironmentVariableIsSet("OMAVECTOR_NO_VECTOR_CACHE");
    if (const auto *cached = cache ? g_vectorTiles.object(key) : nullptr) {
        image = *cached;
        ++g_vectorTileHits;
    } else {
        const quint64 bytes = quint64(pixels.width()) * pixels.height() * 8;
        if (bytes > SkiaGpuSurface::remainingFrameBytes() || (cache && (bytes + 1023) / 1024 > quint64(g_vectorTiles.maxCost())))
            return false;
        SkiaGpuSurface surface(context, pixels, 1, true, true);
        {
            auto painter = surface.painter();
            auto *skia = static_cast<SkiaPainter *>(painter.get());
            skia->setTransform(raster, false);
            skia->d->canvas->drawPath(path, paint);
        }
        image = surface.snapshot();
        if (!image)
            return false;
        if (cache)
            g_vectorTiles.insert(key, new sk_sp<SkImage>(image), int((bytes + 1023) / 1024));
    }
    static const auto effect = SkRuntimeEffect::MakeForShader(SkString(R"(
        uniform shader source;
        uniform float2 origin;
        half4 main(float2 p) {
            float2 at = floor(p-origin)*8 + .5;
            half4 sum = half4(0);
            for (int y=0; y<8; ++y) for (int x=0; x<8; ++x)
                sum += source.eval(at+float2(x,y));
            return sum/64;
        }
    )"))
                                   .effect;
    if (!effect)
        return false;
    SkRuntimeShaderBuilder shader(effect);
    shader.child("source") = image->makeShader(SkSamplingOptions());
    shader.uniform("origin") = SkV2{float(box.x()), float(box.y())};
    SkPaint composite;
    composite.setShader(shader.makeShader());
    d->canvas->save();
    d->canvas->resetMatrix();
    d->canvas->drawRect(toSk(QRectF(box)), composite);
    d->canvas->restore();
    return true;
}

bool SkiaPainter::drawVectorTiles(SkPicture *picture, int *navigationLevel, int forcedLevel, QList<QByteArray> *retainedKeys) {
    if (!picture || !d->s.world.isAffine()) return false;
    const auto device = d->s.world * QTransform::fromScale(d->dpr, d->dpr);
    // Largest singular value: the tile never has fewer samples than the
    // current view, even under a rotated, stretched or sheared object.
    const double a = device.m11()*device.m11()+device.m12()*device.m12();
    const double b = device.m21()*device.m21()+device.m22()*device.m22();
    const double c = device.m11()*device.m21()+device.m12()*device.m22();
    const double scale = std::sqrt((a+b+std::hypot(a-b, 2*c))/2);
    bool invertible = false; const auto inverse = device.inverted(&invertible);
    if (!invertible || !std::isfinite(scale) || scale < 1e-6 || scale > 1e6
        || !std::isfinite(device.dx()) || !std::isfinite(device.dy())
        || std::abs(device.dx()) > 1e8 || std::abs(device.dy()) > 1e8) return false;
    // Half-octave levels bound oversampling to sqrt(2), and avoid regenerating
    // every curve on every wheel event. Settled frames replay exact vectors.
    const int level = forcedLevel == -10000 ? int(std::ceil(std::log2(scale)*2)) : forcedLevel;
    const double resolution = std::exp2(level/2.0);
    const auto local = picture->cullRect();
    const QRectF pictureBounds(local.x(), local.y(), local.width(), local.height());
    const auto clip = d->canvas->getDeviceClipBounds();
    const QRectF visible = inverse.mapRect(QRectF(clip.x(),clip.y(),clip.width(),clip.height())).intersected(pictureBounds);
    if (visible.isEmpty()) return true;
    QTransform raster = QTransform::fromScale(resolution, resolution);
    QPoint pixelOffset;
    if (d->vectorPixelAligned) {
        // At fixed scale, preserve the raster phase instead of filtering a
        // shifted image. Fractional display scales repeat a small set of phases.
        // Quantization is below 1/4096 device pixel; integer motion is free.
        constexpr qint64 phases = 4096;
        const qint64 x = qRound64(device.dx()*phases), y = qRound64(device.dy()*phases);
        const qint64 fx = (x%phases+phases)%phases, fy = (y%phases+phases)%phases;
        pixelOffset = QPoint(int((x-fx)/phases), int((y-fy)/phases));
        raster = QTransform(device.m11(), device.m12(), device.m21(), device.m22(), double(fx)/phases, double(fy)/phases);
    }
    const auto coverage = raster.mapRect(visible);
    const auto all = raster.mapRect(pictureBounds);
    if (!std::isfinite(all.left()) || !std::isfinite(all.top()) || !std::isfinite(all.right()) || !std::isfinite(all.bottom())
        || std::max({std::abs(all.left()),std::abs(all.top()),std::abs(all.right()),std::abs(all.bottom())}) > 1e8) return false;
    constexpr int tile = 512, gutter = 2;
    const int left = int(std::floor(coverage.left()/tile)), top = int(std::floor(coverage.top()/tile));
    const int right = int(std::floor(coverage.right()/tile)), bottom = int(std::floor(coverage.bottom()/tile));
    // Reject large/skewed working sets before any draw or allocation. They
    // still use retained vector commands; never trigger a CPU-canvas fallback.
    if (qint64(right-left+1)*(bottom-top+1) > 256) return false;
    auto *context = d->canvas->recordingContext()->asDirectContext();
    if (g_vectorContext != context) { g_vectorTiles.clear(); g_vectorContext = context; g_vectorTileHits = 0; g_vectorTileBuilds = 0; }
    balanceLayerBudget();
    struct Tile { QByteArray key; QRect core; int cost; };
    QList<Tile> tiles; qint64 total = 0, missing = 0; int missingTiles = 0;
    for (int y=top; y<=bottom; ++y) for (int x=left; x<=right; ++x) {
        const QRect core = QRect(x*tile,y*tile,tile,tile).intersected(all.toAlignedRect());
        if (core.isEmpty()) continue;
        QByteArray key; QDataStream stream(&key,QIODevice::WriteOnly);
        stream << picture->uniqueID() << d->vectorPixelAligned;
        if (d->vectorPixelAligned) stream << raster.m11() << raster.m12() << raster.m21() << raster.m22() << raster.dx() << raster.dy();
        else stream << level;
        stream << x << y;
        const int cost = ((core.width()+2*gutter)*(core.height()+2*gutter)*8+1023)/1024;
        total += cost; if (!g_vectorTiles.contains(key)) { missing += cost; ++missingTiles; }
        tiles.append({key,core,cost});
    }
    if (d->vectorPixelAligned && total*d->vectorPhaseCount > g_vectorTiles.maxCost()) {
        if (!d->vectorNavigation) return false; // settled frames never use resampled tiles
        d->vectorPixelAligned = false;
        return drawVectorTiles(picture, navigationLevel, forcedLevel, retainedKeys);
    }
    // Refine zoom tiles a few batches at a time. Until a new scale is ready,
    // reuse the previous GPU resolution; stopping the gesture draws exact vectors.
    if (!d->vectorPixelAligned && d->vectorNavigation && navigationLevel
        && *navigationLevel != -10000 && *navigationLevel != level
        && missingTiles && g_vectorTilesBuilt > 0 && g_vectorTilesBuilt + missingTiles > 8)
        return drawVectorTiles(picture, nullptr, *navigationLevel);
    // makeSurface uses the same frame budget as every other GPU effect.
    if (total > g_vectorTiles.maxCost() || quint64(missing)*1024 > SkiaGpuSurface::remainingFrameBytes()) return false;
    for (const auto &tileInfo : tiles) {
        sk_sp<SkImage> image;
        if (const auto *cached = g_vectorTiles.object(tileInfo.key)) { image = *cached; ++g_vectorTileHits; }
        else {
            ++g_vectorTilesBuilt; ++g_vectorTileBuilds;
            const QRect expanded = tileInfo.core.adjusted(-gutter,-gutter,gutter,gutter);
            SkiaGpuSurface surface(context, expanded.size(), 1, true, true);
            {
                auto painter = surface.painter();
                auto *skia = static_cast<SkiaPainter *>(painter.get());
                skia->setTransform(raster * QTransform::fromTranslate(-expanded.x(),-expanded.y()), false);
                skia->d->canvas->drawPicture(picture);
            }
            image = surface.snapshot();
            if (!image) throw std::runtime_error("Cannot retain GPU vector tile");
            g_vectorTiles.insert(tileInfo.key, new sk_sp<SkImage>(image), tileInfo.cost);
            balanceLayerBudget();
        }
        const QRectF source(gutter,gutter,tileInfo.core.width(),tileInfo.core.height());
        const QRectF destination = d->vectorPixelAligned ? QRectF(tileInfo.core)
            : QRectF(tileInfo.core.x()/resolution,tileInfo.core.y()/resolution,
                     tileInfo.core.width()/resolution,tileInfo.core.height()/resolution);
        SkPaint paint;
        // Gutter samples prevent tile seams; the adjacent core rectangles are
        // drawn without edge AA so coverage is applied exactly once.
        d->canvas->save();
        if (d->vectorPixelAligned) d->canvas->setMatrix(SkMatrix::Translate(pixelOffset.x(), pixelOffset.y()));
        d->canvas->drawImageRect(image, toSk(source), toSk(destination),
            SkSamplingOptions(d->vectorPixelAligned ? SkFilterMode::kNearest : SkFilterMode::kLinear), &paint, SkCanvas::kFast_SrcRectConstraint);
        d->canvas->restore();
    }
    if (retainedKeys) {
        QList<QByteArray> current; for (const auto &tileInfo : tiles) current.append(tileInfo.key);
        // A zoom level replaces the previous level for this immutable picture.
        // Retire it immediately so stale scales cannot evict another batch's
        // still-needed fallback before that batch has been refined.
        if (!d->vectorPixelAligned) for (const auto &key : *retainedKeys)
            if (!current.contains(key)) g_vectorTiles.remove(key);
        *retainedKeys = std::move(current);
    }
    if (navigationLevel && !d->vectorPixelAligned) *navigationLevel = level;
    return true;
}

bool SkiaPainter::drawCachedLayer(quint64 key) {
    if (qEnvironmentVariableIsSet("OMAVECTOR_NO_VECTOR_CACHE")) return false;
    if (!d->canvas || !d->canvas->recordingContext() || d->canvas->recordingContext()->asDirectContext() != g_layerContext) return false;
    auto *it = g_layers.object(key);
    if (!it || !it->image) return false;
    if(drawPageLayer(it->image.get(),it->at))return true;
    SkPaint paint; d->common(paint);
    // The caller has already put the painter in the space a layer composites
    // in, as it does for a freshly recorded one.
    d->canvas->drawImageRect(it->image, toSk(it->at), d->sampling(), &paint);
    return true;
}

void SkiaPainter::cacheLayer(quint64 key, const PaintSurface &surface, const QPointF &at) {
    if (qEnvironmentVariableIsSet("OMAVECTOR_NO_VECTOR_CACHE")) return;
    auto *context = d->canvas ? d->canvas->recordingContext() : nullptr;
    auto *direct = context ? context->asDirectContext() : nullptr;
    const auto *gpu = dynamic_cast<const SkiaGpuSurface *>(&surface);
    if (!direct || !gpu) return;
    if (g_layerContext != direct) { g_layers.clear(); g_layerContext = direct; }
    auto image = gpu->snapshot();
    if (!image) return;
    const qint64 bytes = qint64(image->width()) * image->height() * image->imageInfo().bytesPerPixel();
    const int cost = int(std::max<qint64>(4, (bytes + 1023) / 1024));
    // QCache evicts the least recently used entry. An oversized layer is drawn
    // normally without flushing every reusable layer from the graphics card.
    balanceLayerBudget();
    if (cost <= g_layers.maxCost()) {
        // QCache trims for the full new cost before replacing an existing key.
        // Release that key first, so replacing a partial page cannot evict the
        // base page even though both final entries fit. The new snapshot and
        // any GPU commands already retain the images they need.
        g_layers.remove(key);
        g_layers.insert(key, new CachedLayer{std::move(image), QRectF(at, gpu->logicalSize())}, cost);
    }
}

// Vector tiles are keyed by immutable SkPicture identity, matrix and phase.
// A gesture/snapshot handoff cannot make them stale. Keep their bounded LRU;
// clearGpuCaches still releases all GPU resources before the device dies.
void SkiaPainter::dropCachedLayer(quint64 key) { g_layers.remove(key); }
void SkiaPainter::dropCachedLayers() { g_layers.clear(); }

// A tile is worth drawing on the card only when it can also stay there: one
// that cannot would be drawn again every frame, where the image route keeps
// its raster. The frame budget is the one every other GPU layer draws on.
bool SkiaPainter::keepsTiles(QSize pixels) const {
    // OMAVECTOR_NO_GPU_TILES=1 returns the viewport to CPU tile rasters.
    static const bool disabled = qEnvironmentVariableIsSet("OMAVECTOR_NO_GPU_TILES");
    if (disabled || !hasGpuSurfaces() || pixels.isEmpty()) return false;
    const auto *context = d->borrowed->recordingContext();
    if (pixels.width() > context->maxRenderTargetSize() || pixels.height() > context->maxRenderTargetSize()) return false;
    const quint64 bytes = quint64(pixels.width()) * pixels.height() * (preciseComponents || d->precise?16:8);
    balanceLayerBudget();
    return bytes <= quint64(g_gpuTiles.maxCost()) * 1024 && bytes <= SkiaGpuSurface::remainingFrameBytes();
}

QBrush SkiaPainter::cachedTile(const QString &key) {
    if (!hasGpuSurfaces() || d->borrowed->recordingContext()->asDirectContext() != g_tileContext) return {};
    const auto *tile = g_gpuTiles.object(key);
    return tile ? QBrush(tile->token) : QBrush();
}

QBrush SkiaPainter::cacheTile(const QString &key, const PaintSurface &surface) {
    auto *direct = hasGpuSurfaces() ? d->borrowed->recordingContext()->asDirectContext() : nullptr;
    const auto *gpu = dynamic_cast<const SkiaGpuSurface *>(&surface);
    if (!direct || !gpu) return {};
    // Textures belong to their context; a new one starts a new cache.
    if (g_tileContext != direct) { g_gpuTiles.clear(); g_tileContext = direct; }
    auto image = gpu->snapshot();
    if (!image) return {};
    const qint64 bytes = qint64(image->width()) * image->height() * image->imageInfo().bytesPerPixel();
    const int cost = int(std::max<qint64>(4, (bytes + 1023) / 1024));
    balanceLayerBudget();
    if (cost > g_gpuTiles.maxCost()) return {};
    auto *tile = new GpuTile{std::move(image), QImage(1, 1, QImage::Format_ARGB32_Premultiplied)};
    tile->token.fill(Qt::transparent);
    const QBrush brush(tile->token);
    g_tileTokens.insert(tile->token.cacheKey(), tile);
    // QCache owns the tile from here, and deletes one it cannot keep.
    if (!g_gpuTiles.insert(key, tile, cost)) return {};
    balanceLayerBudget();
    return brush;
}

void SkiaPainter::setGpuCacheBudget(quint64 bytes) {
    g_vectorTilesBuilt = 0;
    const int kib = int(std::clamp<quint64>(bytes / 1024, 1024, 256 * 1024));
    g_cacheBudgetKiB=kib;g_meshBuffers.setMaxCost(kib/4);balanceLayerBudget();
}
quint64 SkiaPainter::gpuCacheBytes() { return quint64(g_meshBuffers.totalCost() + g_layers.totalCost() + g_vectorTiles.totalCost() + g_gpuTiles.totalCost()) * 1024; }
quint64 SkiaPainter::gpuCacheBudget() { return quint64(g_cacheBudgetKiB) * 1024; }
quint64 SkiaPainter::gpuVectorTileHits() { return g_vectorTileHits; }
quint64 SkiaPainter::gpuVectorTileBuilds() { return g_vectorTileBuilds; }
void SkiaPainter::clearGpuCaches() {
    SkiaGpuSurface::clearSnapshots();
    g_vectorTiles.clear(); g_vectorContext = nullptr; g_vectorTileHits = 0; g_vectorTileBuilds = 0;
    g_layers.clear(); g_layerContext = nullptr;
    g_gpuTiles.clear(); g_tileContext = nullptr;
    g_meshBuffers.clear(); g_meshContext = nullptr;
    g_quadIndices.reset(); g_quadIndexContext = nullptr;
}
#endif

#else // !HAVE_SKIA — stubs: SceneRenderer never hands out this painter.

struct SkiaPainter::Impl { QImage *img = nullptr; qreal dpr = 1; QTransform world; qreal opacity = 1; bool aa = true, smooth = true; };
bool SkiaPainter::hasVectorRecording() const { return false; }
std::unique_ptr<PaintDrawing> SkiaPainter::recordDrawing(const QRectF &, const std::function<void(Painter &)> &) { return {}; }
bool SkiaPainter::drawDrawing(const PaintDrawing &, bool, quint64) { return false; }
bool SkiaPainter::available() { return false; }
SkiaPainter::SkiaPainter(QImage &target) : d(std::make_unique<Impl>()) { d->img = &target; d->dpr = std::max<qreal>(target.devicePixelRatio(), 1.0); }
SkiaPainter::~SkiaPainter() = default;
void SkiaPainter::save() {}
void SkiaPainter::restore() {}
QTransform SkiaPainter::transform() const { return d->world; }
void SkiaPainter::setTransform(const QTransform &t, bool combine) { d->world = combine ? t * d->world : t; }
qreal SkiaPainter::opacity() const { return d->opacity; }
void SkiaPainter::setOpacity(qreal o) { d->opacity = o; }
void SkiaPainter::setBlend(QPainter::CompositionMode) {}
void SkiaPainter::clipRect(const QRectF &) {}
bool SkiaPainter::hasAntialiasedClip() const { return false; }
QRectF SkiaPainter::clipBounds() const { return QRectF(QPointF(), deviceSize()); }
void SkiaPainter::clipPath(const QPainterPath &) {}
bool SkiaPainter::hasMeshFill() const { return false; }
bool SkiaPainter::hasFreeformFill() const { return false; }
void SkiaPainter::fillPathWithFreeform(const QPainterPath &, const FreeformGradient &, const QTransform &) {}
void SkiaPainter::fillPathWithMesh(const QPainterPath &, const MeshGradient &, const QTransform &) {}
bool SkiaPainter::tryFillPathWithMesh(const QPainterPath &, const MeshGradient &, const QTransform &, bool, MeshGradient::CoveragePass) { return false; }
void SkiaPainter::clearGpuCaches() {}
bool SkiaPainter::drawCachedLayer(quint64) { return false; }
void SkiaPainter::cacheLayer(quint64, const PaintSurface &, const QPointF &) {}
void SkiaPainter::dropCachedLayers() {}
void SkiaPainter::dropCachedLayer(quint64) {}
void SkiaPainter::fillPath(const QPainterPath &, const QBrush &) {}
bool SkiaPainter::tryDrawRect(const QRectF &, const QBrush &, const QPen &) { return false; }
bool SkiaPainter::tryFillMarks(const std::vector<Mark> &, const QBrush &, const QBrush &) { return false; }
bool SkiaPainter::tryStrokeLines(const std::vector<QLineF> &, const QPen &) { return false; }
void SkiaPainter::strokePath(const QPainterPath &, const QPen &, const QList<bool> &) {}
void SkiaPainter::drawImage(const QRectF &, const QImage &) {}
void SkiaPainter::setAntialias(bool on) { d->aa = on; }
bool SkiaPainter::antialias() const { return d->aa; }
void SkiaPainter::setSmoothImages(bool on) { d->smooth = on; }
bool SkiaPainter::smoothImages() const { return d->smooth; }
QSizeF SkiaPainter::deviceSize() const { return d->img ? QSizeF(d->img->width() / d->dpr, d->img->height() / d->dpr) : QSizeF(); }
qreal SkiaPainter::devicePixelRatio() const { return d->dpr; }
std::unique_ptr<Painter> SkiaPainter::layer(QImage &target) const { return std::make_unique<SkiaPainter>(target); }
void SkiaPainter::blur(QImage &img, qreal sigmaPx) const { Effects::gaussianBlur(img, sigmaPx); }
void SkiaPainter::blurPreview(QImage &img, qreal sigmaPx) const { blur(img, sigmaPx); }
void SkiaPainter::blurRows(QImage &img, qreal sigmaPx, int, bool) { Effects::gaussianBlur(img, sigmaPx); }

#endif
