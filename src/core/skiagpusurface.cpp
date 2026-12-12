#include "skiagpusurface.h"
#ifdef HAVE_SKIA_VULKAN
#include "skiapainter.h"
#include "effects.h"
#include "svgfilters.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkPaint.h"
#include "include/effects/SkImageFilters.h"
#include "include/effects/SkRuntimeEffect.h"
#include "include/gpu/ganesh/SkSurfaceGanesh.h"
#include "include/gpu/ganesh/GrRecordingContext.h"
#include "include/gpu/ganesh/GrDirectContext.h"
#include <QElapsedTimer>
#include <QCache>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace {
// The frame budget limits the layers alive at once, not every layer ever
// made: an effect chain replaces its surface at each step, and the one it
// replaces goes back to Ganesh's scratch pool for the next allocation. Surfaces
// credit their bytes back when released; `bytes` in the stats is the peak.
thread_local SkiaGpuSurface::FrameStats currentFrame;
thread_local quint64 frameLimit = 256*1024*1024;
thread_local quint64 liveBytes = 0, frameSerial = 0;
struct SnapshotCharge { sk_sp<SkImage> image; quint64 bytes; };
thread_local std::vector<SnapshotCharge> snapshots;
thread_local quint64 retiredLayerBytes = 0;
thread_local unsigned retiredLayerCount = 0;
void charge(quint64 bytes) { liveBytes += bytes; currentFrame.bytes = std::max(currentFrame.bytes, liveBytes); }
class PresentationReservation final : public PaintReservation {
public:
    explicit PresentationReservation(quint64 amount) : bytes(amount), serial(frameSerial) {
        if (bytes > frameLimit - std::min(frameLimit,liveBytes))
            throw RgbBackdropUnavailable("PDF presentation exceeds the frame memory budget");
        charge(bytes);
    }
    ~PresentationReservation() override {
        // beginFrame forgets all previous-frame accounting. Only this token's
        // capacity is refundable; queued snapshots keep their own charges.
        if (serial == frameSerial) liveBytes -= std::min(liveBytes,bytes);
    }
private:
    quint64 bytes, serial;
};
sk_sp<SkRuntimeEffect> compile(const char *source) {
    auto result = SkRuntimeEffect::MakeForShader(SkString(source));
    if (!result.effect) throw std::runtime_error(result.errorText.c_str());
    return result.effect;
}
sk_sp<SkShader> imageShader(sk_sp<SkImage> image) {
    if (!image) throw std::runtime_error("Cannot snapshot a Vulkan layer");
    return image->makeShader(SkSamplingOptions());
}
}
void SkiaGpuSurface::beginFrame(quint64 byteLimit) { clearSnapshots(); currentFrame = {}; frameLimit = byteLimit; liveBytes = 0; ++frameSerial; }
SkiaGpuSurface::FrameStats SkiaGpuSurface::frameStats() { return currentFrame; }
quint64 SkiaGpuSurface::remainingFrameBytes() { return frameLimit - std::min(frameLimit, liveBytes); }
quint64 SkiaGpuSurface::liveFrameBytes() { return liveBytes; }
std::unique_ptr<PaintReservation> SkiaGpuSurface::reservePresentation(quint64 bytes) {
    return std::make_unique<PresentationReservation>(bytes);
}
void SkiaGpuSurface::reserveSnapshot(quint64 bytes) {
    // Charge immediately. Tracked snapshots can be refunded only after GPU
    // completion and after every owner except the retirement queue releases them.
    if(bytes>frameLimit-std::min(frameLimit,liveBytes))throw RgbBackdropUnavailable("PDF backdrop exceeds the frame memory budget");
    charge(bytes);
}
void SkiaGpuSurface::trackSnapshot(sk_sp<SkImage> image, quint64 bytes) {
    if(image && snapshots.size()<16384)snapshots.push_back({std::move(image),bytes});
}
void SkiaGpuSurface::retireLayer(quint64 bytes) { retiredLayerBytes+=bytes;++retiredLayerCount; }
void SkiaGpuSurface::clearSnapshots() { snapshots.clear();retiredLayerBytes=0;retiredLayerCount=0; }
void SkiaGpuSurface::reclaimSnapshots(GrRecordingContext *context, quint64 requiredBytes) {
    // Thousands of tiny PDF forms can fit the byte budget while building a
    // quadratic task-reordering workload in Skia. Bound completed work too.
    const bool batchFull=retiredLayerCount>=256 || snapshots.size()>=512;
    if((requiredBytes<=remainingFrameBytes() && !batchFull) || (snapshots.empty() && !retiredLayerBytes) || !context || context->abandoned())return;
    auto *direct=context->asDirectContext();if(!direct)return;
    // Queued commands can retain textures without retaining their SkImage.
    // Complete those commands before refunding any snapshot's capacity. A
    // still-owned parent/backdrop remains charged across nested groups.
    direct->flushAndSubmit(GrSyncCpu::kYes);
    liveBytes-=std::min(liveBytes,retiredLayerBytes);retiredLayerBytes=0;retiredLayerCount=0;
    for(auto it=snapshots.begin();it!=snapshots.end();) {
        if(it->image->unique()) { liveBytes-=std::min(liveBytes,it->bytes);it=snapshots.erase(it); }
        else ++it;
    }
}
SkiaGpuSurface::SkiaGpuSurface(GrRecordingContext *ctx, QSize pixels, qreal ratio, bool a, bool s, bool full, bool backdrop)
    : context(ctx), size(pixels), dpr(ratio), aa(a), smooth(s), precise(full || backdrop), rgbBackdrop(backdrop), serial(frameSerial), surface(allocate()) {}
SkiaGpuSurface::~SkiaGpuSurface() { release(surfaceBytes() + keptBytes); }
quint64 SkiaGpuSurface::surfaceBytes() const { return quint64(size.width())*size.height()*(precise?16:8); }
// A surface made in an earlier frame was already forgotten by beginFrame().
void SkiaGpuSurface::release(quint64 bytes) const { if (serial == frameSerial) liveBytes -= std::min(liveBytes, bytes); }
void SkiaGpuSurface::replace(sk_sp<SkSurface> next) {
    surface = std::move(next);
    // A snapshot of the replaced surface can still hold its texture (an
    // effect keeps the original artwork to composite at the end).
    if (keepReplaced) { keepReplaced = false; keptBytes += surfaceBytes(); }
    else release(surfaceBytes());
}
sk_sp<SkSurface> SkiaGpuSurface::allocate() const {
    QElapsedTimer timer; timer.start();
    if (!context || context->abandoned()) throw std::runtime_error("Vulkan canvas context is unavailable");
    if (size.isEmpty() || surfaceBytes() > 128*1024*1024
        || size.width() > context->maxRenderTargetSize() || size.height() > context->maxRenderTargetSize())
        throw RgbBackdropUnavailable("Vulkan canvas layer exceeds the GPU budget");
    if (rgbBackdrop && !context->colorTypeSupportedAsSurface(kRGBA_F32_SkColorType))
        throw RgbBackdropUnavailable("Native RGB backdrop requires a full precision GPU surface");
    const quint64 bytes = surfaceBytes();
    reclaimSnapshots(context,bytes);
    if (bytes > frameLimit - std::min(frameLimit, liveBytes))
        throw RgbBackdropUnavailable("Vulkan effect chain exceeds the frame memory budget");
    auto target = SkSurfaces::RenderTarget(context, skgpu::Budgeted::kYes,
        SkImageInfo::Make(size.width(), size.height(), precise?kRGBA_F32_SkColorType:kRGBA_F16_SkColorType, kPremul_SkAlphaType),
        0, kTopLeft_GrSurfaceOrigin, nullptr);
    if (!target) {
        // A reported allocation refusal is recoverable for the new private
        // page. Unknown allocation failures and a lost device still propagate.
        if (rgbBackdrop && !context->abandoned()) {
            if (auto *direct = context->asDirectContext(); direct && direct->oomed())
                throw RgbBackdropUnavailable("Native RGB backdrop GPU allocation exhausted memory");
        }
        throw std::runtime_error("Cannot allocate a Vulkan canvas layer");
    }
    charge(bytes); ++currentFrame.passes;
    if (rgbBackdrop) ++currentFrame.rgbBackdropF32Surfaces;
    target->getCanvas()->clear(SK_ColorTRANSPARENT);
    currentFrame.allocateNs += timer.nsecsElapsed();
    return target;
}
std::unique_ptr<Painter> SkiaGpuSurface::painter() {
    auto p = std::make_unique<SkiaPainter>(surface.get(), dpr);
    p->preciseComponents=precise;
    p->rgbBackdropComponents=rgbBackdrop;
    p->setAntialias(aa); p->setSmoothImages(smooth); return p;
}
sk_sp<SkImage> SkiaGpuSurface::snapshot() const { return surface->makeImageSnapshot(); }
void SkiaGpuSurface::copyComponentBackdrop(sk_sp<SkImage> backdrop, const QRect &sourcePixels) {
    if (!rgbBackdrop || !precise || !backdrop || sourcePixels.size() != size
        || backdrop->colorType() != kRGBA_F32_SkColorType)
        throw std::logic_error("Invalid native RGB component backdrop");
    SkPaint paint; paint.setBlendMode(SkBlendMode::kSrc);
    const auto source = SkRect::MakeXYWH(sourcePixels.x(), sourcePixels.y(), size.width(), size.height());
    surface->getCanvas()->drawImageRect(backdrop, source, SkRect::MakeWH(size.width(), size.height()),
        SkSamplingOptions(), &paint, SkCanvas::kStrict_SrcRectConstraint);
}
sk_sp<SkShader> SkiaGpuSurface::rgbBackdropShader(sk_sp<SkImage> backdrop, const QRect &sourcePixels,
        const SkiaGpuSurface &seeded, const SkiaGpuSurface &alpha, float opacity, Painter::RgbGroupBlend mode) {
    if (!seeded.rgbBackdrop || !alpha.rgbBackdrop || seeded.size != alpha.size || sourcePixels.size() != seeded.size)
        throw std::logic_error("Invalid native RGB contribution surfaces");
    // Both snapshots can remain referenced by queued GPU commands after their
    // surface owners leave scope. Keep their full allocations charged this frame.
    const auto bytes=seeded.surfaceBytes()+alpha.surfaceBytes();
    reclaimSnapshots(seeded.context,bytes);
    reserveSnapshot(bytes);
    const auto seededImage=seeded.snapshot(),alphaImage=alpha.snapshot();
    trackSnapshot(seededImage,seeded.surfaceBytes());trackSnapshot(alphaImage,alpha.surfaceBytes());
    static const auto effect = compile(R"(
        uniform shader backdrop;
        uniform shader seeded;
        uniform shader contribution;
        uniform float2 origin;
        uniform float opacity;
        uniform int mode;
        float4 main(float2 p) {
            float4 b = float4(backdrop.eval(p + origin));
            float ag = float(contribution.eval(p).a);
            if (ag == 0 || opacity == 0) return b;
            float3 r = float3(seeded.eval(p).rgb);
            float a = opacity * ag;
            float3 value;
            if (mode == 0) {
                value = (1-opacity)*b.rgb + opacity*r;
            } else {
                float3 part = r - (1-ag)*b.rgb;
                if (mode == 1)
                    value = (1-a)*b.rgb + opacity*(1-b.a)*part + opacity*b.rgb*part;
                else
                    value = b.rgb + opacity*part - opacity*b.rgb*part;
            }
            return float4(value, b.a + a*(1-b.a));
        }
    )");
    SkRuntimeShaderBuilder shader(effect);
    shader.child("backdrop") = imageShader(std::move(backdrop));
    shader.child("seeded") = imageShader(seededImage);
    shader.child("contribution") = imageShader(alphaImage);
    shader.uniform("origin") = SkV2{float(sourcePixels.x()), float(sourcePixels.y())};
    shader.uniform("opacity") = opacity;
    shader.uniform("mode") = int(mode);
    auto result = shader.makeShader();
    if (!result) throw std::runtime_error("Cannot prepare native RGB backdrop shader");
    ++currentFrame.rgbBackdropGroups; ++currentFrame.rgbBackdropAlphaPasses;
    return result;
}
void SkiaGpuSurface::prepareCommands() {
    if (!surface || !context || context->abandoned()) return;
    if (auto *direct = context->asDirectContext()) direct->flush(surface.get(), GrFlushInfo());
}
void SkiaGpuSurface::debugComponentSamples(const QString &label, const QTransform &documentToSurface) const {
    const auto requestPath = qEnvironmentVariable("OMAVECTOR_GPU_COMPONENT_PROBES");
    if (requestPath.isEmpty()) return;
    QFile requestFile(requestPath);
    if (!requestFile.open(QIODevice::ReadOnly) || requestFile.size() > 1024*1024)
        throw std::runtime_error("Cannot read GPU component probe request");
    const auto requestDoc = QJsonDocument::fromJson(requestFile.readAll());
    if (!requestDoc.isObject()) throw std::runtime_error("Invalid GPU component probe request");
    const auto request = requestDoc.object();
    if (request.contains("label") && request.value("label").toString() != label) return;
    const auto points = request.value("points").toArray();
    const auto output = request.value("output").toString();
    if (points.isEmpty() || points.size() > 256 || !QFileInfo(output).isAbsolute())
        throw std::runtime_error("Invalid GPU component probe bounds");
    const auto matrix = documentToSurface * QTransform::fromScale(dpr, dpr);
    QJsonArray samples;
    for (const auto &entry : points) {
        const auto point = entry.toObject(); const auto at = point.value("at").toArray();
        if (at.size() != 2 || !at[0].isDouble() || !at[1].isDouble())
            throw std::runtime_error("Invalid GPU component probe coordinate");
        const auto physical = matrix.map(QPointF(at[0].toDouble(), at[1].toDouble()));
        if (!std::isfinite(physical.x()) || !std::isfinite(physical.y()))
            throw std::runtime_error("Nonfinite GPU component probe coordinate");
        QJsonObject sample{{"id", point.value("id")}, {"at", at}};
        if (physical.x() < 0 || physical.y() < 0 || physical.x() >= size.width() || physical.y() >= size.height()) {
            sample.insert("outside", true); samples.append(sample); continue;
        }
        const int x = int(std::floor(physical.x())), y = int(std::floor(physical.y()));
        std::array<float,4> rgba{};
        const SkPixmap pixel(SkImageInfo::Make(1, 1, kRGBA_F32_SkColorType, kPremul_SkAlphaType), rgba.data(), sizeof(rgba));
        if (!surface->readPixels(pixel, x, y)) throw std::runtime_error("Cannot read GPU component probe sample");
        QJsonArray values;
        for (float value : rgba) {
            if (!std::isfinite(value)) throw std::runtime_error("Nonfinite GPU component probe sample");
            values.append(value);
        }
        sample.insert("x", x); sample.insert("y", y); sample.insert("rgba", values); samples.append(sample);
    }
    QJsonObject row{{"label", label}, {"width", size.width()}, {"height", size.height()}, {"dpr", dpr},
        {"colorType", surface->imageInfo().colorType() == kRGBA_F32_SkColorType ? "RGBA_F32" : "RGBA_F16"},
        {"premultiplied", true}, {"rgbBackdrop", rgbBackdrop}, {"points", samples},
        {"rgbBackdropGroups", qint64(currentFrame.rgbBackdropGroups)},
        {"rgbBackdropAlphaPasses", qint64(currentFrame.rgbBackdropAlphaPasses)},
        {"rgbBackdropF32Surfaces", qint64(currentFrame.rgbBackdropF32Surfaces)},
        {"shaderArithmetic", "float4 main; float intermediates; no alpha division"}};
    QJsonArray rows;
    QFile previous(output);
    if (previous.exists()) {
        if (!previous.open(QIODevice::ReadOnly) || previous.size() > 16*1024*1024)
            throw std::runtime_error("Cannot append GPU component probe report");
        const auto old = QJsonDocument::fromJson(previous.readAll());
        if (!old.isArray()) throw std::runtime_error("Invalid existing GPU component probe report");
        rows = old.array();
    }
    rows.append(row);
    QSaveFile report(output);
    const auto encoded = QJsonDocument(rows).toJson();
    if (!report.open(QIODevice::WriteOnly) || report.write(encoded) != encoded.size() || !report.commit())
        throw std::runtime_error("Cannot write GPU component probe report");
}
void SkiaGpuSurface::shade(sk_sp<SkShader> shader) {
    if (!shader) throw std::runtime_error("Cannot create a Vulkan effect shader");
    auto out = allocate(); SkPaint paint; paint.setShader(std::move(shader));
    out->getCanvas()->drawPaint(paint); replace(std::move(out));
}
bool SkiaGpuSurface::knockout(const PaintSurface &source, const PaintSurface &shape, const QPoint &offset) {
    const auto *src = dynamic_cast<const SkiaGpuSurface *>(&source);
    const auto *coverage = dynamic_cast<const SkiaGpuSurface *>(&shape);
    if (!src || !coverage || !precise || !src->precise || !coverage->precise
        || src->context != context || coverage->context != context || src->size != coverage->size) return false;
    // Two standard blends implement the same premultiplied equation without
    // reading and replacing a full destination texture. Both child snapshots
    // remain charged until queued GPU work has completed.
    const auto bytes = src->surfaceBytes() + coverage->surfaceBytes();
    reclaimSnapshots(context, bytes);
    reserveSnapshot(bytes);
    auto child = src->snapshot(), mask = coverage->snapshot();
    trackSnapshot(child, src->surfaceBytes());
    trackSnapshot(mask, coverage->surfaceBytes());
    SkPaint erase; erase.setBlendMode(SkBlendMode::kDstOut);
    surface->getCanvas()->drawImage(mask, offset.x(), offset.y(), SkSamplingOptions(), &erase);
    SkPaint add; add.setBlendMode(SkBlendMode::kPlus);
    surface->getCanvas()->drawImage(child, offset.x(), offset.y(), SkSamplingOptions(), &add);
    return true;
}
void SkiaGpuSurface::blur(qreal sigma) {
    if (!(sigma >= .3) || !std::isfinite(sigma)) return;
    auto out = allocate(); SkPaint paint;
    paint.setImageFilter(SkImageFilters::Blur(float(sigma), float(sigma), SkTileMode::kClamp, nullptr));
    out->getCanvas()->drawImage(snapshot(), 0, 0, SkSamplingOptions(), &paint); replace(std::move(out));
}
void SkiaGpuSurface::translate(qreal dx, qreal dy) {
    if (dx == 0 && dy == 0) return;
    auto out = allocate();
    out->getCanvas()->drawImage(snapshot(), dx, dy, SkSamplingOptions(SkFilterMode::kLinear)); replace(std::move(out));
}
void SkiaGpuSurface::applySvgFilter(const SvgFilters::Request &filter, const QTransform &matrix) {
    if (!filter.gpu) throw std::runtime_error("This SVG filter uses the reference renderer");
    auto out = allocate(); SvgFilters::draw(out->getCanvas(), snapshot(), filter, matrix);
    replace(std::move(out)); ++currentFrame.effects;
}
void SkiaGpuSurface::composite(sk_sp<SkImage> image, bool destinationIn) {
    SkPaint p; if (destinationIn) p.setBlendMode(SkBlendMode::kDstIn);
    surface->getCanvas()->drawImage(image, 0, 0, SkSamplingOptions(), &p);
}
void SkiaGpuSurface::maskToAlpha(const std::array<float, 4> &weights, float backdrop, const QList<qreal> &transfer) {
    static const auto effect = compile(R"(
        uniform shader source;
        uniform float4 weights;
        uniform float backdrop;
        half4 main(float2 p) {
            float4 c = float4(source.eval(p));
            float l = clamp(dot(c, weights) + backdrop*(1-c.a), 0, 1);
            return half4(l);
        }
    )");
    SkRuntimeShaderBuilder b(effect); b.child("source") = imageShader(snapshot());
    b.uniform("weights").set(weights.data(), 4); b.uniform("backdrop") = backdrop;
    shade(b.makeShader());
    if (transfer.size() >= 2) {
        static const auto mapping = compile(R"(
            uniform shader source;
            uniform shader table;
            uniform float last;
            half4 main(float2 p) { return half4(table.eval(float2(float(source.eval(p).a)*last+.5, .5)).r); }
        )");
        QImage values(transfer.size(), 1, QImage::Format_RGBA32FPx4);
        auto *row = reinterpret_cast<float *>(values.bits());
        for (int i=0; i<transfer.size(); ++i) { row[4*i]=row[4*i+1]=row[4*i+2]=float(transfer[i]); row[4*i+3]=1; }
        auto table = SkImages::RasterFromPixmapCopy(SkPixmap(SkImageInfo::Make(values.width(), 1, kRGBA_F32_SkColorType, kUnpremul_SkAlphaType), values.constBits(), values.bytesPerLine()));
        if (!table) throw std::runtime_error("Cannot allocate a mask transfer table");
        SkRuntimeShaderBuilder t(mapping); t.child("source")=imageShader(snapshot());
        t.child("table")=table->makeShader(SkSamplingOptions(SkFilterMode::kLinear)); t.uniform("last")=float(transfer.size()-1);
        shade(t.makeShader());
    }
}
void SkiaGpuSurface::transferSrgb(bool linearize) {
    static const auto effect = compile(R"(
        uniform shader source;
        uniform float linearize;
        float channel(float c) {
            c = max(c, 0);
            if (linearize > .5) return c <= .04045 ? c/12.92 : pow((c+.055)/1.055, 2.4);
            return c <= .0031308 ? c*12.92 : 1.055*pow(c, 1.0/2.4)-.055;
        }
        half4 main(float2 p) {
            float4 c = float4(source.eval(p));
            if (c.a <= 0) return half4(0);
            float3 rgb = c.rgb/c.a;
            return half4(float3(channel(rgb.r),channel(rgb.g),channel(rgb.b))*c.a,c.a);
        }
    )");
    SkRuntimeShaderBuilder b(effect); b.child("source") = imageShader(snapshot());
    b.uniform("linearize") = linearize ? 1.f : 0.f;
    shade(b.makeShader());
}
bool SkiaGpuSurface::mapCmyk(const PaintSurface &blackPlane,const QImage &values,int edge,const std::array<float,4> *backdrop) {
    const auto *black=dynamic_cast<const SkiaGpuSurface *>(&blackPlane);
    if(!black || edge<2 || values.size()!=QSize(edge*edge,edge*edge) || values.format()!=QImage::Format_RGBA32FPx4)return false;
    static const auto effect=compile(R"(
        uniform shader cmy;
        uniform shader black;
        uniform shader table;
        uniform float edge;
        uniform float4 backdrop;
        uniform float hasBackdrop;
        half4 main(float2 p) {
            float4 a=float4(cmy.eval(p));float4 b=float4(black.eval(p));
            if(hasBackdrop>0) {
                a.rgb+=(1-backdrop.rgb)*(1-a.a);b.r+=(1-backdrop.a)*(1-b.a);
                a.a=1;b.a=1;
            }
            if(a.a<=0 || b.a<=0)return half4(0);
            float4 at=clamp(1-float4(a.rgb/a.a,b.r/b.a),0,1)*(edge-1);
            float2 z=min(floor(at.zw),float2(edge-2));
            float2 uv=at.xy+z*edge+float2(.5);
            float3 low=mix(float3(table.eval(uv).rgb),float3(table.eval(uv+float2(edge,0)).rgb),at.z-z.x);
            float3 high=mix(float3(table.eval(uv+float2(0,edge)).rgb),float3(table.eval(uv+float2(edge,edge)).rgb),at.z-z.x);
            return half4(mix(low,high,at.w-z.y)*a.a,a.a);
        }
    )");
    static thread_local QCache<qint64,sk_sp<SkImage>> tables(2);
    auto *image=tables.object(values.cacheKey());
    if(!image){const auto half=values.convertToFormat(QImage::Format_RGBA16FPx4);
        auto fresh=SkImages::RasterFromPixmapCopy(SkPixmap(SkImageInfo::Make(half.width(),half.height(),kRGBA_F16_SkColorType,kUnpremul_SkAlphaType),half.constBits(),half.bytesPerLine()));
        if(!fresh)return false;image=new sk_sp<SkImage>(std::move(fresh));tables.insert(values.cacheKey(),image);}
    SkRuntimeShaderBuilder shader(effect);shader.child("cmy")=imageShader(snapshot());shader.child("black")=imageShader(black->snapshot());
    shader.child("table")=(*image)->makeShader(SkSamplingOptions(SkFilterMode::kLinear));shader.uniform("edge")=float(edge);
    const std::array<float,4> background=backdrop?*backdrop:std::array<float,4>{};
    shader.uniform("backdrop").set(background.data(),4);shader.uniform("hasBackdrop")=backdrop?1.f:0.f;
    shade(shader.makeShader());return true;
}
bool SkiaGpuSurface::mapRgb(const QImage &values, int edge, const std::array<float, 3> *backdrop) {
    auto shader = rgbShader(imageShader(snapshot()), values, edge, backdrop, false, precise);
    if (!shader) return false;
    shade(std::move(shader));
    return true;
}
sk_sp<SkShader> SkiaGpuSurface::rgbShader(sk_sp<SkShader> source, const QImage &values, int edge, const std::array<float, 3> *backdrop, bool linearInput, bool precise) {
    if (edge < 2 || values.size() != QSize(edge * edge, edge) || values.format() != QImage::Format_RGBA32FPx4)
        return nullptr;
    static const auto effect = compile(R"(
        uniform shader source;
        uniform shader table;
        uniform float edge;
        uniform float linearInput;
        uniform float4 backdrop;
        half4 main(float2 p) {
            float4 v = float4(source.eval(p));
            if (backdrop.a > 0) { v.rgb += backdrop.rgb * (1 - v.a); v.a = 1; }
            if (v.a <= 0) return half4(0);
            float3 rgb = clamp(v.rgb / v.a, 0, 1);
            float3 at = (linearInput > 0 ? sqrt(rgb) : rgb) * (edge - 1);
            float z = min(floor(at.b), edge - 2);
            float2 uv = float2(at.r + z * edge + .5, at.g + .5);
            float3 a = float3(table.eval(uv).rgb);
            float3 b = float3(table.eval(uv + float2(edge, 0)).rgb);
            return half4(mix(a, b, at.b - z) * v.a, v.a);
        }
    )");
    // Stable table identities let Ganesh keep the small colour atlas in VRAM.
    static thread_local QCache<QPair<qint64,bool>, sk_sp<SkImage>> tables(8);
    const QPair<qint64,bool> key{values.cacheKey(),precise};
    auto *cached = tables.object(key);
    if (!cached) {
        const auto samples = precise?values:values.convertToFormat(QImage::Format_RGBA16FPx4);
        auto image = SkImages::RasterFromPixmapCopy(SkPixmap(
            SkImageInfo::Make(samples.width(), samples.height(), precise?kRGBA_F32_SkColorType:kRGBA_F16_SkColorType, kUnpremul_SkAlphaType), samples.constBits(), samples.bytesPerLine()));
        if (!image) return nullptr;
        cached = new sk_sp<SkImage>(std::move(image)); tables.insert(key, cached);
    }
    SkRuntimeShaderBuilder b(effect);
    b.child("source") = std::move(source);
    b.child("table") = (*cached)->makeShader(SkSamplingOptions(SkFilterMode::kLinear));
    b.uniform("edge") = float(edge);
    b.uniform("linearInput") = linearInput ? 1.f : 0.f;
    const std::array<float, 4> background = backdrop ? std::array<float, 4>{(*backdrop)[0], (*backdrop)[1], (*backdrop)[2], 1} : std::array<float, 4>{};
    b.uniform("backdrop").set(background.data(), 4);
    return b.makeShader();
}
void SkiaGpuSurface::applyEffect(const Effect &stored, qreal scale) {
    if (!stored.enabled || !std::isfinite(scale)) return;
    const Effect e = Effects::bounded(stored);
    const QPoint origin = Effects::patternOrigin(e);
    ++currentFrame.effects;
    const qreal s = std::max<qreal>(scale, 1e-3);
    if (e.type == "blur") { blur(e.param("radius") * s / 2); return; }
    if (e.type == "recolor") {
        static const auto effect = compile(R"(
            uniform shader source;
            uniform float3 adjustment;
            half4 main(float2 p) {
                float4 v = float4(source.eval(p));
                if (v.a <= 0) return half4(0);
                float3 c = clamp(v.rgb / v.a, 0, 1);
                float hi = max(c.r, max(c.g, c.b)), lo = min(c.r, min(c.g, c.b));
                float delta = hi-lo, l = (hi+lo)*.5, sat = 0, h = 0;
                if (delta > 0) {
                    sat = delta / (1-abs(2*l-1));
                    if (hi == c.r) h = (c.g-c.b)/delta;
                    else if (hi == c.g) h = (c.b-c.r)/delta+2;
                    else h = (c.r-c.g)/delta+4;
                    h = fract(h/6+1);
                }
                h = fract(h+adjustment.x+1); sat = clamp(sat*adjustment.y, 0, 1); l = clamp(l+adjustment.z, 0, 1);
                float3 rgb = clamp(abs(mod(h*6+float3(0,4,2),6)-3)-1, 0, 1);
                rgb = l+(rgb-.5)*(1-abs(2*l-1))*sat;
                return half4(rgb*v.a, v.a);
            }
        )");
        SkRuntimeShaderBuilder b(effect); b.child("source") = imageShader(snapshot());
        const float values[] = {float(e.param("hue")/360), float(e.param("saturation",100)/100), float(e.param("lightness")/100)};
        b.uniform("adjustment").set(values, 3); shade(b.makeShader()); return;
    }
    if (e.type == "grain") {
        static const auto effect = compile(R"(
            uniform shader source;
            uniform float3 params;
            uniform float2 origin;
            float hashMod(float v) {
                float r = v - 4001.0 * floor(v * 0.00024993751562109473);
                return r + 4001.0 * (step(r, -0.5) - step(4000.5, r));
            }
            float hash21(float2 q, float seed) {
                float a = hashMod(q.x * 3.0 + q.y * 5.0 + seed);
                float b = hashMod(a * a + q.x * 7.0 + q.y);
                float c = hashMod(b * b + q.y * 13.0 + a);
                return hashMod(c * c + q.x + b * 3.0) * 0.00024993751562109473;
            }
            half4 main(float2 p) {
                float4 v = float4(source.eval(p));
                if (v.a <= 0) return half4(0);
                float3 c = clamp(v.rgb / v.a, 0, 1);
                float2 q = floor(p) + origin;
                q -= 4096.0 * floor(q * 0.000244140625);
                float n = hash21(q, params.z) * 2.0 - 1.0;
                c = clamp((c - 0.5) * params.y + 0.5 + n * params.x, 0, 1);
                return half4(c * v.a, v.a);
            }
        )");
        SkRuntimeShaderBuilder b(effect); b.child("source") = imageShader(snapshot());
        const float vals[] = {float(std::clamp(e.param("intensity", 35), 0.0, 100.0) / 100.0 * 0.45),
                              float(0.5 + std::clamp(e.param("contrast", 50), 0.0, 100.0) / 100.0),
                              float(std::fmod(std::floor(std::abs(e.param("seed", 1))), 4001.0))};
        // The same 4096-pixel repeat as the CPU effect, taken here so the shader's sum stays small.
        b.uniform("origin") = SkV2{float(origin.x() & 4095), float(origin.y() & 4095)};
        b.uniform("params").set(vals, 3); shade(b.makeShader()); return;
    }
    if (e.type == "halftone") {
        static const auto effect = compile(R"(
            uniform shader source;
            uniform float3 params;
            uniform float2 origin;
            half4 main(float2 p) {
                float4 orig = float4(source.eval(p));
                if (orig.a <= 0) return half4(0);
                float cell = params.x, cs = params.y, sn = params.z;
                float2 q = floor(p) + origin;
                float rx = q.x * cs + q.y * sn;
                float ry = -q.x * sn + q.y * cs;
                float cx = (floor(rx / cell) + 0.5) * cell;
                float cy = (floor(ry / cell) + 0.5) * cell;
                float2 sp = float2(cx * cs - cy * sn, cx * sn + cy * cs) - origin + 0.5;
                float4 s = float4(source.eval(sp));
                float4 use = s.a > 1e-4 ? s : orig;
                float3 rgb = clamp(use.rgb / max(use.a, 1e-4), 0, 1);
                float lum = dot(rgb, float3(0.299, 0.587, 0.114));
                float dotR = sqrt(max(0.0, 1.0 - lum)) * 0.65 * cell;
                float dist = length(float2(rx - cx, ry - cy));
                float t = clamp(dotR - dist + 0.5, 0.0, 1.0);
                float3 outc = 1.0 - t * (1.0 - rgb * 0.85);
                return half4(outc * orig.a, orig.a);
            }
        )");
        auto snap = snapshot();
        if (!snap) throw std::runtime_error("Cannot snapshot a Vulkan layer");
        SkRuntimeShaderBuilder b(effect);
        b.child("source") = snap->makeShader(SkTileMode::kClamp, SkTileMode::kClamp, SkSamplingOptions());
        const float rad = float(e.param("angle", 45) * M_PI / 180.0);
        const float vals[] = {std::max(3.f, float(e.param("dotSize", 8) * s)), std::cos(rad), std::sin(rad)};
        b.uniform("origin") = SkV2{float(origin.x()), float(origin.y())};
        b.uniform("params").set(vals, 3); shade(b.makeShader()); return;
    }
    if (e.type == "mezzotint") {
        static const auto effect = compile(R"(
            uniform shader source;
            uniform float3 params;
            uniform float2 origin;
            float hashMod(float v) {
                float r = v - 4001.0 * floor(v * 0.00024993751562109473);
                return r + 4001.0 * (step(r, -0.5) - step(4000.5, r));
            }
            float hash21(float2 q, float seed) {
                float a = hashMod(q.x * 3.0 + q.y * 5.0 + seed);
                float b = hashMod(a * a + q.x * 7.0 + q.y);
                float c = hashMod(b * b + q.y * 13.0 + a);
                return hashMod(c * c + q.x + b * 3.0) * 0.00024993751562109473;
            }
            half4 main(float2 p) {
                float4 v = float4(source.eval(p));
                if (v.a <= 0) return half4(0);
                float3 c = clamp(v.rgb / v.a, 0, 1);
                float2 cell = floor((floor(p) + origin + 0.5) / params.xy);
                cell -= 4096.0 * floor(cell * 0.000244140625);
                float thresh = hash21(cell, 17.0);
                float3 m = float3(c.r > thresh ? 1.0 : 0.0, c.g > thresh ? 1.0 : 0.0, c.b > thresh ? 1.0 : 0.0);
                float3 outc = mix(c, m, params.z);
                return half4(outc * v.a, v.a);
            }
        )");
        SkRuntimeShaderBuilder b(effect); b.child("source") = imageShader(snapshot());
        const float g = std::max(1.f, float(e.param("grain", 3) * s));
        const float vals[] = {g * 2.f, g, float(std::clamp(e.param("strength", 75), 0.0, 100.0) / 100.0)};
        b.uniform("origin") = SkV2{float(origin.x()), float(origin.y())};
        b.uniform("params").set(vals, 3); shade(b.makeShader()); return;
    }
    if (e.type == "glass") {
        static const auto effect = compile(R"(
            uniform shader source;
            uniform float2 params;
            uniform float2 origin;
            half4 main(float2 p) {
                float2 q = p - 0.5 + origin;
                float dx = sin(q.y * params.y) * cos(q.x * params.y * 0.7) * params.x;
                float dy = cos(q.x * params.y) * sin(q.y * params.y * 0.7) * params.x;
                return source.eval(p + float2(dx, dy));
            }
        )");
        auto snap = snapshot();
        if (!snap) throw std::runtime_error("Cannot snapshot a Vulkan layer");
        SkRuntimeShaderBuilder b(effect);
        b.child("source") = snap->makeShader(SkTileMode::kClamp, SkTileMode::kClamp, SkSamplingOptions(SkFilterMode::kLinear));
        const float vals[] = {float(std::max<qreal>(0.0, e.param("distortion", 8) * s)),
                              float(2.0 * M_PI / std::max<qreal>(4.0, e.param("smoothness", 10) * s * 3.0))};
        b.uniform("origin") = SkV2{float(origin.x()), float(origin.y())};
        b.uniform("params").set(vals, 2); shade(b.makeShader()); return;
    }
    const bool inner = e.type == "inner-shadow" || e.type == "inner-glow";
    const bool feather = e.type == "feather";
    if (!inner && !feather && e.type != "drop-shadow" && e.type != "outer-glow") return;
    const auto original = snapshot();
    keepReplaced = true;  // `original` holds this texture until the end
    static const auto tint = compile(R"(
        uniform shader source;
        uniform float4 color;
        uniform float invertAlpha;
        half4 main(float2 p) {
            float a = clamp(float(source.eval(p).a), 0, 1);
            a = mix(a, 1-a, invertAlpha)*color.a;
            return half4(color.rgb*a, a);
        }
    )");
    SkRuntimeShaderBuilder b(tint); b.child("source") = imageShader(original);
    const QColor color = feather ? QColor(Qt::white) : e.color;
    const float rgba[] = {color.redF(), color.greenF(), color.blueF(), color.alphaF()};
    b.uniform("color").set(rgba, 4); b.uniform("invertAlpha") = inner ? 1.f : 0.f;
    shade(b.makeShader()); blur(e.param(feather ? "radius" : "blur") * s / 2);
    if (e.type.endsWith("shadow")) translate(e.param("dx")*s, e.param("dy")*s);
    if (feather) {
        static const auto square = compile(R"(uniform shader source; half4 main(float2 p) { float a = float(source.eval(p).a); return half4(a*a); })");
        SkRuntimeShaderBuilder f(square); f.child("source") = imageShader(snapshot()); shade(f.makeShader());
        const auto mask = snapshot(); replace(allocate()); composite(original); composite(mask, true);
    } else if (inner) {
        composite(original, true); const auto shadow = snapshot(); replace(allocate()); composite(original); composite(shadow);
    } else composite(original);
    release(keptBytes); keptBytes = 0; keepReplaced = false;
}
#endif
