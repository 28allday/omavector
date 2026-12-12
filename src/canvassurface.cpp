#include "canvassurface.h"
#include "core/printcolor.h"
#include "canvasgpu.h"
#include "canvasscene.h"
#include "core/brushes.h"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <stdexcept>
#include <QDebug>
#include "color/colorpipeline.h"
#include <QQuickWindow>
#include <QSGImageNode>
#include <QSGRectangleNode>
#include <QVersionNumber>
#include <memory>
#ifdef HAVE_CANVAS_GPU
#include <QSGMaterial>
#include <QSGMaterialShader>
#include <QFile>
#include <rhi/qrhi.h>
#include <cstring>
#endif

namespace {
#ifdef HAVE_CANVAS_GPU
// Same Qt device and command stream as the QML scene. The float artwork stays
// premultiplied and linear until the OCIO fragment shader displays it. No
// readback, separate Vulkan device, queue, render loop or runtime compiler.
class FloatTexture final : public QSGTexture {
public:
    explicit FloatTexture(QRhi *rhi, QSize size) : texture(rhi->newTexture(QRhiTexture::RGBA32F, size)) {
        if (!texture->create()) texture.reset();
        setFiltering(Nearest);
    }
    qint64 comparisonKey() const override { return qint64(quintptr(this)); }
    QRhiTexture *rhiTexture() const override { return texture.get(); }
    QSize textureSize() const override { return texture ? texture->pixelSize() : QSize(); }
    bool hasAlphaChannel() const override { return true; }
    bool hasMipmaps() const override { return false; }
    void commitTextureOperations(QRhi *, QRhiResourceUpdateBatch *batch) override {
        if (!texture || pending.isNull()) return;
        // QRhi retains the owning image until upload submission and reads its
        // bytes without format conversion. RGBA32F matches PaintFormat; a raw
        // QByteArray would copy the entire float frame before staging it.
        QRhiTextureSubresourceUploadDescription data(pending);
        batch->uploadTexture(texture.get(), QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, data)}));
        pending = {};
    }
    QImage pending;
private:
    std::unique_ptr<QRhiTexture> texture;
};
class LutTexture final : public QSGTexture {
public:
    explicit LutTexture(QRhi *rhi) : texture(rhi->newTexture(QRhiTexture::RGBA8, QSize(33 * 33, 33))) {
        if (!texture->create()) texture.reset();
        setFiltering(Linear);
        setHorizontalWrapMode(ClampToEdge);
        setVerticalWrapMode(ClampToEdge);
    }
    qint64 comparisonKey() const override { return qint64(quintptr(this)); }
    QRhiTexture *rhiTexture() const override { return texture.get(); }
    QSize textureSize() const override { return texture ? texture->pixelSize() : QSize(); }
    bool hasAlphaChannel() const override { return true; }
    bool hasMipmaps() const override { return false; }
    void commitTextureOperations(QRhi *, QRhiResourceUpdateBatch *batch) override {
        if (!texture || pending.isNull()) return;
        QRhiTextureSubresourceUploadDescription data(pending);
        batch->uploadTexture(texture.get(), QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, data)}));
        pending = {};
    }
    QImage pending;
private:
    std::unique_ptr<QRhiTexture> texture;
};
class DisplayMaterial;
class DisplayShader final : public QSGMaterialShader {
public:
    DisplayShader() {
        setShaderFileName(VertexStage, QStringLiteral(":/canvas-shaders/canvas-display.vert.qsb"));
        setShaderFileName(FragmentStage, QStringLiteral(":/canvas-shaders/canvas-display.frag.qsb"));
    }
    bool updateUniformData(RenderState &, QSGMaterial *, QSGMaterial *) override;
    void updateSampledImage(RenderState &, int, QSGTexture **, QSGMaterial *, QSGMaterial *) override;
};
class DisplayMaterial final : public QSGMaterial {
public:
    explicit DisplayMaterial(std::unique_ptr<QSGTexture> value, std::unique_ptr<LutTexture> lut)
        : texture(std::move(value)), lutTexture(std::move(lut)) {
        // One canvas quad: retain its complete item transform and use the
        // ordinary vertex shader, without Qt's batch-specific vertex rewrite.
        setFlag(Blending | RequiresFullMatrix | NoBatching);
    }
    QSGMaterialType *type() const override { static QSGMaterialType type; return &type; }
    QSGMaterialShader *createShader(QSGRendererInterface::RenderMode) const override { return new DisplayShader; }
    int compare(const QSGMaterial *other) const override {
        if (this == other) return 0;
        return quintptr(this) < quintptr(other) ? -1 : 1;
    }
    std::unique_ptr<QSGTexture> texture;
    std::unique_ptr<LutTexture> lutTexture;
    QString lutKey;
    CanvasSurface::View view;
};
bool DisplayShader::updateUniformData(RenderState &state, QSGMaterial *material, QSGMaterial *) {
    auto *m = static_cast<DisplayMaterial *>(material); auto *data = state.uniformData();
    const auto matrix = state.combinedMatrix(); const float opacity = state.opacity();
    const int space = m->view.workingSpace == "Display P3" ? 1 : m->view.workingSpace == "Adobe RGB" ? 2 : 0;
    const int gray = m->view.grayscale, warning = m->view.gamutWarning, cmyk = m->view.cmyk ? 1 : 0;
    std::memcpy(data->data(), matrix.constData(), 64); std::memcpy(data->data()+64, &opacity, 4);
    std::memcpy(data->data()+68, &space, 4); std::memcpy(data->data()+72, &gray, 4);
    std::memcpy(data->data()+76, &warning, 4); std::memcpy(data->data()+80, &cmyk, 4);
    return true;
}
void DisplayShader::updateSampledImage(RenderState &state, int binding, QSGTexture **texture, QSGMaterial *material, QSGMaterial *) {
    auto *m = static_cast<DisplayMaterial *>(material);
    if (binding == 1) {
        m->texture->commitTextureOperations(state.rhi(), state.resourceUpdateBatch());
        *texture = m->texture.get();
    } else if (binding == 2 && m->lutTexture) {
        m->lutTexture->commitTextureOperations(state.rhi(), state.resourceUpdateBatch());
        *texture = m->lutTexture.get();
    }
}
class DisplayNode final : public QSGGeometryNode {
public:
    explicit DisplayNode(std::unique_ptr<QSGTexture> texture, std::unique_ptr<LutTexture> lut)
        : geometry(QSGGeometry::defaultAttributes_TexturedPoint2D(), 4), display(std::move(texture), std::move(lut)) {
        geometry.setDrawingMode(QSGGeometry::DrawTriangleStrip);
        setGeometry(&geometry); setMaterial(&display);
    }
    QSGGeometry geometry;
    DisplayMaterial display;
};
std::unique_ptr<LutTexture> makeLutTexture(QRhi *rhi) {
    auto lut = std::make_unique<LutTexture>(rhi);
    if (!lut->rhiTexture()) return {};
    lut->pending = PrintColor::proofLut33();
    return lut;
}
QRhi *gpuRhi(QQuickWindow *window, QSize pixels, QString *reason = nullptr) {
    if (qEnvironmentVariableIsSet("OMAVECTOR_CANVAS_CPU_DISPLAY") || pixels.isEmpty()
        || qint64(pixels.width()) * pixels.height() * 8 > 128 * 1024 * 1024
        || window->rendererInterface()->graphicsApi() != QSGRendererInterface::Vulkan) return {};
    // QRhi is a limited-compatibility Qt API. A runtime update can always use
    // the public scene-graph/CPU path until this application is rebuilt.
    if (QVersionNumber::fromString(QString::fromLatin1(qVersion())) != QVersionNumber::fromString(QStringLiteral(QT_VERSION_STR))) {
        if (reason) *reason = QStringLiteral("Qt runtime %1 differs from built %2; rebuild for GPU canvas")
            .arg(QString::fromLatin1(qVersion()), QStringLiteral(QT_VERSION_STR));
        return {};
    }
    // Generated shaders are only valid for the exact immutable configuration.
    if (OmaColor::fingerprint() != QLatin1String("067a52c5ce7e097f90af6ff2f83842d89fb71282662257f1607071e18b6cecc3")) return {};
    auto *rhi = static_cast<QRhi *>(window->rendererInterface()->getResource(window, QSGRendererInterface::RhiResource));
    if (!rhi || !rhi->isTextureFormatSupported(QRhiTexture::RGBA32F)
        || pixels.width() > rhi->resourceLimit(QRhi::TextureSizeMax) || pixels.height() > rhi->resourceLimit(QRhi::TextureSizeMax)) return {};
    for (const auto *name : {":/canvas-shaders/canvas-display.vert.qsb", ":/canvas-shaders/canvas-display.frag.qsb"}) {
        QFile file(QString::fromLatin1(name));
        if (!file.open(QIODevice::ReadOnly) || !QShader::fromSerialized(file.readAll()).isValid()) return {};
    }
    return rhi;
}
#endif
class SurfaceNode final : public QSGNode {
public:
    explicit SurfaceNode(QQuickWindow *window) {
        background = window->createRectangleNode(); overlay = window->createImageNode();
        appendChildNode(background); appendChildNode(overlay);
        overlay->setOwnsTexture(true); overlay->setFiltering(QSGTexture::Nearest);
    }
    ~SurfaceNode() override { detached.reset(); } // release snapshot GPU caches before the context
    void preprocess() override;
    // Every overlay texture replacement goes through here, so the retained
    // GPU overlay pointer can never outlive the texture the image node owns.
    void setOverlayTexture(QSGTexture *texture);
    QSGRectangleNode *background;
    QSGNode *scene = nullptr;
    QSGImageNode *overlay;
    qint64 sceneKey = 0;
    QSize sceneSize;
    CanvasSurface::View view;
    bool gpu = false, gpuArtwork = false, gpuFailed = false, cpuProof = false;
    bool requestedArtwork = false;
    QQuickWindow *window = nullptr;
    QSizeF logicalSize;
    qreal dpr = 1;
    std::unique_ptr<CanvasScene> detached;
    std::shared_ptr<CanvasSurface::Completion> completion;
    CanvasSurface::CompletedFrame completed;
    bool pending = false, hasCompleted = false;
#ifdef HAVE_SKIA_VULKAN
    std::shared_ptr<CanvasGpu::Context> context;
    bool skiaUpload = false, cpuUploadFailed = false;
    // Retained across frames: the overlays are re-recorded into the same
    // texture instead of allocating and uploading a new one every frame.
    CanvasGpu::Texture *overlayTexture = nullptr;   // owned by `overlay`
    QSize overlaySize;
    bool overlayFailed = false;
#endif
};
void setTexture(QSGImageNode *node, QSGTexture *texture) {
    auto *previous = node->texture();
    // Image-node implementations release an owned texture on replacement.
    // Take ownership explicitly across the swap on both Qt backends.
    node->setOwnsTexture(false);
    node->setTexture(texture);
    delete previous;
    node->setOwnsTexture(true);
}
void setImage(QSGImageNode *node, QQuickWindow *window, const QImage &image) {
    setTexture(node, window->createTextureFromImage(image));
}
void SurfaceNode::setOverlayTexture(QSGTexture *texture) {
#ifdef HAVE_SKIA_VULKAN
    overlayTexture = nullptr; overlaySize = {};
#endif
    setTexture(overlay, texture);
}

void SurfaceNode::preprocess() {
#ifdef HAVE_SKIA_VULKAN
    if (!pending || !detached || !gpuArtwork || !scene) return;
    pending = false;
    QElapsedTimer timer; timer.start();
    const auto before = Brushes::work();
    auto &stats = completed.stats;
    try {
        auto *display = static_cast<DisplayNode *>(scene);
        const auto painted = static_cast<CanvasGpu::Texture *>(display->display.texture.get())->paint(
            [this](Painter &p) {
                detached->paint(p);
                if (qEnvironmentVariableIsSet("OMAVECTOR_TEST_DETACHED_GPU_FAILURE"))
                    throw std::runtime_error("Injected detached canvas failure");
            });
        stats.gpuLayerPasses += painted.passes; stats.gpuEffects += painted.effects; stats.gpuLayerAllocMs = painted.allocateMs;
        stats.gpuAllocatedBytes = painted.allocatedBytes; stats.gpuFrameBudget = painted.frameBudget;
        stats.gpuCacheBytes = painted.cacheBytes; stats.gpuCacheBudget = painted.cacheBudget; stats.gpuVectorTileHits = painted.vectorTileHits; stats.gpuVectorTileBuilds = painted.vectorTileBuilds;
        ++stats.gpuSceneRenders;
    } catch (const std::exception &e) {
        // A deferred failure must display a complete frame too. This private
        // snapshot supplies the CPU reference without touching a live item.
        stats.fallbackReason = QString::fromUtf8(e.what());
        qWarning() << "Canvas CPU fallback:" << stats.fallbackReason;
        delete scene; scene = nullptr; gpuArtwork = false; gpuFailed = true;
        try {
            const QImage linear = detached->image(sceneSize, dpr);
            if (linear.isNull()) throw std::runtime_error("Cannot allocate the detached canvas fallback");
            auto *rhi = static_cast<QRhi *>(window->rendererInterface()->getResource(window, QSGRendererInterface::RhiResource));
            auto texture = std::make_unique<FloatTexture>(rhi, sceneSize);
            auto lut = makeLutTexture(rhi);
            if (texture->rhiTexture() && lut) {
                texture->pending = linear;
                auto *display = new DisplayNode(std::move(texture), std::move(lut));
                display->display.view = view;
                display->display.lutKey = PrintColor::proofLutKey();
                QSGGeometry::updateTexturedRectGeometry(&display->geometry, QRectF({}, logicalSize), QRectF(0, 0, 1, 1));
                scene = display; gpu = true;
            } else {
                const QImage shown = OmaColor::display(linear, OmaColor::linearSpace(view.workingSpace),
                    view.grayscale ? QStringLiteral("Grayscale") : QStringLiteral("Standard"), view.gamutWarning).convertToFormat(QImage::Format_ARGB32_Premultiplied);
                auto *image = window->createImageNode(); image->setOwnsTexture(true); image->setFiltering(QSGTexture::Nearest);
                setImage(image, window, shown); image->setRect(QRectF({}, logicalSize)); scene = image; gpu = false;
                ++stats.cpuTransforms;
            }
            insertChildNodeBefore(scene, overlay);
            ++stats.sceneUploads;
        } catch (const std::exception &fallback) {
            stats.fallbackReason += QStringLiteral("; ") + QString::fromUtf8(fallback.what());
            qWarning() << "Canvas fallback failed:" << stats.fallbackReason;
            delete scene; scene = nullptr; gpu = false; sceneKey = -1;
        }
        stats.gpuArtwork = false; stats.gpuDisplay = gpu;
        // Publish the fallback status on the next synchronization as well.
        QMetaObject::invokeMethod(window, &QQuickWindow::update, Qt::QueuedConnection);
    }
    ++stats.detachedFrames;
    stats.detachedPaintMs = timer.nsecsElapsed() / 1e6;
    stats.detachedThread = QThread::currentThread() != QCoreApplication::instance()->thread();
    const auto after = Brushes::work();
    completed.brushMs = after.milliseconds - before.milliseconds;
    completed.brushExpansions = after.expansions - before.expansions;
    completed.artworkStats = detached->stats();
    stats.detachedPending = false;
    hasCompleted = true;
    if (completion) completion->publish(completed);
#endif
}
}

QSGNode *CanvasSurface::update(QSGNode *&old, QQuickWindow *window, const Artwork &artwork,
                             const Overlays &overlays, const QColor &background, const QSizeF &size,
                             const View &view, Stats &stats) {
#ifdef HAVE_SKIA_VULKAN
    auto context = old ? static_cast<SurfaceNode *>(old)->context : std::shared_ptr<CanvasGpu::Context>();
#endif
    bool failed = old && static_cast<SurfaceNode *>(old)->gpuFailed;
    if (old && static_cast<SurfaceNode *>(old)->requestedArtwork != bool(artwork.paint)) {
        failed = false; delete old; old = nullptr;
    }
    if (old && static_cast<SurfaceNode *>(old)->sceneSize != artwork.pixels) { delete old; old = nullptr; }
    std::unique_ptr<SurfaceNode> fresh(old ? nullptr : new SurfaceNode(window));
    auto *node = old ? static_cast<SurfaceNode *>(old) : fresh.get();
    if (node->hasCompleted) { stats = node->completed.stats; node->hasCompleted = false; }
    // A detached frame whose preprocess never ran (Qt skipped rendering after
    // the previous synchronization) must still be painted.
    const bool unpainted = node->pending;
    node->pending = false;
    node->setFlag(QSGNode::UsePreprocess, false);
    stats.detachedPaintMs = 0; stats.detachedThread = false;
    node->window = window; node->logicalSize = size; node->dpr = artwork.dpr; node->completion = artwork.completion;
    node->gpuFailed = failed;
    node->requestedArtwork = bool(artwork.paint);
#ifdef HAVE_SKIA_VULKAN
    node->context = context;
#endif
    node->background->setRect(QRectF({}, size)); node->background->setColor(background);
    if (artwork.pixels.isEmpty()) { delete node->scene; node->scene = nullptr; node->sceneKey = 0; node->gpu = node->gpuArtwork = false; }
    // CPU artwork is prepared lazily, only when GPU painting is unavailable.
    QImage linear;
    bool loaded = false;
    auto cpu = [&]() -> const QImage & { if (!loaded) { if (artwork.cpuImage) linear = artwork.cpuImage(); loaded = true; } return linear; };
    // CMYK soft proof runs directly on the GPU display shader via a 33³ 3D LUT
    // baked from the active press ICC profile; CPU fallback only runs when RHI is unavailable.
    node->cpuProof = false;
    if (!artwork.pixels.isEmpty() && !node->scene) {
#ifdef HAVE_SKIA_VULKAN
        node->skiaUpload = false;
#endif
#ifdef HAVE_CANVAS_GPU
        QString rhiReason;
        if (auto *rhi = gpuRhi(window, artwork.pixels, &rhiReason)) {
            auto lut = makeLutTexture(rhi);
            const QString lutKey = lut ? PrintColor::proofLutKey() : QString();
#ifdef HAVE_SKIA_VULKAN
            if (lut && !node->gpuFailed && artwork.paint && !qEnvironmentVariableIsSet("OMAVECTOR_CANVAS_CPU_ARTWORK")) {
                try {
                    if (!node->context) node->context = CanvasGpu::createContext(rhi);
                    if (!node->context) throw std::runtime_error("Skia Vulkan is unavailable on the selected Qt device");
                    auto texture = std::make_unique<CanvasGpu::Texture>(rhi, node->context, artwork.pixels, artwork.dpr);
                    auto *dn = new DisplayNode(std::move(texture), std::move(lut));
                    dn->display.lutKey = lutKey;
                    node->scene = dn; node->gpuArtwork = true;
                } catch (const std::exception &e) {
                    node->gpuFailed = true; stats.fallbackReason = QString::fromUtf8(e.what());
                    qWarning() << "Canvas CPU fallback:" << stats.fallbackReason;
                }
            }
#endif
#ifdef HAVE_SKIA_VULKAN
            if (!node->scene && !node->cpuUploadFailed && !cpu().isNull()
                && !qEnvironmentVariableIsSet("OMAVECTOR_NO_CPU_STAGING")) {
                if (!lut) lut = makeLutTexture(rhi);
                if (lut) {
                    try {
                        if (!node->context) node->context = CanvasGpu::createContext(rhi);
                        auto texture = std::make_unique<CanvasGpu::Texture>(rhi, node->context, artwork.pixels, artwork.dpr, CanvasGpu::Texture::Format::Linear32);
                        auto *dn = new DisplayNode(std::move(texture), std::move(lut));
                        dn->display.lutKey = lutKey;
                        node->scene = dn; node->skiaUpload = true;
                    } catch (const std::exception &e) {
                        node->cpuUploadFailed = true; qWarning() << "CPU upload cache fallback:" << e.what();
                    }
                }
            }
#endif
            if (!node->scene && !cpu().isNull()) {
                if (!lut) lut = makeLutTexture(rhi);
                auto texture = std::make_unique<FloatTexture>(rhi, artwork.pixels);
                if (texture->rhiTexture() && lut) {
                    auto *dn = new DisplayNode(std::move(texture), std::move(lut));
                    dn->display.lutKey = lutKey;
                    node->scene = dn;
                }
            }
            node->gpu = node->scene;
        } else if (!rhiReason.isEmpty() && stats.fallbackReason.isEmpty()) {
            stats.fallbackReason = rhiReason;
        }
#endif
        if (!node->scene && !cpu().isNull()) {
            auto *scene = window->createImageNode(); scene->setOwnsTexture(true); scene->setFiltering(QSGTexture::Nearest); node->scene = scene;
        }
    }
    node->sceneSize = artwork.pixels;
    if (node->scene) {
        const bool changed = quint64(node->sceneKey) != artwork.revision;
#ifdef HAVE_CANVAS_GPU
        if (node->gpu) {
            auto *scene = static_cast<DisplayNode *>(node->scene);
            if (changed) {
#ifdef HAVE_SKIA_VULKAN
                if (node->gpuArtwork) {
                    try {
                        if (artwork.detach && !qEnvironmentVariableIsSet("OMAVECTOR_NO_DETACHED_CANVAS")) {
                            if (!node->detached) node->detached = std::make_unique<CanvasScene>();
                            node->pending = artwork.detach(*node->detached);
                        } else node->detached.reset();
                        if (node->pending) node->setFlag(QSGNode::UsePreprocess);
                        else {
                            const auto painted = static_cast<CanvasGpu::Texture *>(scene->display.texture.get())->paint(artwork.paint);
                            stats.gpuLayerPasses += painted.passes; stats.gpuEffects += painted.effects; stats.gpuLayerAllocMs = painted.allocateMs;
                            stats.gpuAllocatedBytes = painted.allocatedBytes; stats.gpuFrameBudget = painted.frameBudget;
                            stats.gpuCacheBytes = painted.cacheBytes; stats.gpuCacheBudget = painted.cacheBudget; stats.gpuVectorTileHits = painted.vectorTileHits; stats.gpuVectorTileBuilds = painted.vectorTileBuilds;
                            ++stats.gpuSceneRenders;
                        }
                    } catch (const std::exception &e) {
                        stats.fallbackReason = QString::fromUtf8(e.what());
                        qWarning() << "Canvas CPU fallback:" << stats.fallbackReason;
                        // Disable GPU painting for this scene-graph lifetime and
                        // rebuild the whole subtree for both Qt renderer variants.
                        delete node->scene; node->scene = nullptr; node->gpu = node->gpuArtwork = false; node->gpuFailed = true;
                        if (fresh) old = fresh.release();
                        return update(old, window, artwork, overlays, background, size, view, stats);
                    }
                } else
#endif
                {
#ifdef HAVE_SKIA_VULKAN
                    if (node->skiaUpload) {
                        try { static_cast<CanvasGpu::Texture *>(scene->display.texture.get())->setCpuImage(cpu()); }
                        catch (const std::exception &e) {
                            qWarning() << "CPU upload cache fallback:" << e.what();
                            delete node->scene; node->scene = nullptr; node->gpu = node->gpuArtwork = false;
                            node->skiaUpload = false; node->cpuUploadFailed = true;
                            if (fresh) old = fresh.release();
                            return update(old, window, artwork, overlays, background, size, view, stats);
                        }
                    } else
#endif
                    static_cast<FloatTexture *>(scene->display.texture.get())->pending = cpu();
                    ++stats.sceneUploads;
                }
            }
#ifdef HAVE_SKIA_VULKAN
            else if (unpainted && node->gpuArtwork && node->detached) {
                node->pending = true; node->setFlag(QSGNode::UsePreprocess);
            }
#endif
            if (view.cmyk && scene->display.lutTexture) {
                const QString wantedKey = PrintColor::proofLutKey();
                if (scene->display.lutKey != wantedKey) {
                    scene->display.lutTexture->pending = PrintColor::proofLut33();
                    scene->display.lutKey = wantedKey;
                }
            }
            scene->display.view = view;
            QSGGeometry::updateTexturedRectGeometry(&scene->geometry, QRectF({}, size), QRectF(0, 0, 1, 1));
            scene->markDirty(QSGNode::DirtyGeometry | QSGNode::DirtyMaterial);
        } else
#endif
        {
            auto *scene = static_cast<QSGImageNode *>(node->scene);
            if (changed || !(view == node->view)) {
                QImage shown = OmaColor::display(cpu(), OmaColor::linearSpace(view.workingSpace), view.grayscale ? QStringLiteral("Grayscale") : QStringLiteral("Standard"), view.gamutWarning && !view.cmyk).convertToFormat(QImage::Format_ARGB32_Premultiplied);
                if (view.cmyk) shown = PrintColor::proof(shown, view.gamutWarning).convertToFormat(QImage::Format_ARGB32_Premultiplied);
                setImage(scene, window, shown); ++stats.cpuTransforms; ++stats.sceneUploads;
            }
            scene->setRect(QRectF({}, size));
        }
        node->sceneKey = artwork.revision; node->view = view;
        if (!node->scene->parent()) node->insertChildNodeBefore(node->scene, node->overlay);
    }
    bool recorded = false;
#ifdef HAVE_SKIA_VULKAN
    // CPU artwork can reuse its upload context for GPU overlays, but this
    // stays opt-in.
    const bool testCpuOverlays = node->skiaUpload
        && qEnvironmentVariableIsSet("OMAVECTOR_TEST_CPU_GPU_OVERLAYS");
    if ((node->gpuArtwork || testCpuOverlays) && overlays.paint && !node->overlayFailed && !overlays.pixels.isEmpty()
        && !qEnvironmentVariableIsSet("OMAVECTOR_CANVAS_CPU_OVERLAYS")) {
        try {
            if (!node->overlayTexture || node->overlaySize != overlays.pixels) {
                auto texture = std::make_unique<CanvasGpu::Texture>(
                    static_cast<QRhi *>(window->rendererInterface()->getResource(window, QSGRendererInterface::RhiResource)),
                    node->context, overlays.pixels, overlays.dpr, CanvasGpu::Texture::Format::Display);
                auto *created = texture.get();
                node->setOverlayTexture(texture.release());
                node->overlayTexture = created; node->overlaySize = overlays.pixels;
            }
            node->overlayTexture->paint(overlays.paint);
            node->overlay->markDirty(QSGNode::DirtyMaterial);
            recorded = true;
        } catch (const std::exception &e) {
            stats.overlayFallbackReason = QString::fromUtf8(e.what());
            qWarning() << "Canvas overlay CPU fallback:" << stats.overlayFallbackReason;
            node->overlayFailed = true; node->overlayTexture = nullptr; node->overlaySize = {};
            // The texture the image node owns may be half-recorded; replace it
            // with the CPU image below, which paints the complete overlays.
        }
    }
#endif
    if (!recorded) { node->setOverlayTexture(window->createTextureFromImage(overlays.cpuImage ? overlays.cpuImage() : QImage())); ++stats.overlayUploads; }
    node->overlay->setRect(QRectF({}, size));
    stats.gpuDisplay = node->gpu; stats.gpuArtwork = node->gpuArtwork; stats.gpuOverlays = recorded;
    stats.detachedPending = node->pending;
    if (node->pending) node->completed = {artwork.revision, stats, 0, 0, {}};
    fresh.release(); return node;
}
