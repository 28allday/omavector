#pragma once
#ifdef HAVE_SKIA_VULKAN
#include <QSGTexture>
#include <functional>
#include <memory>
class QRhi;
class Painter;
class QImage;
namespace CanvasGpu {
class Context;
std::shared_ptr<Context> createContext(QRhi *);
// Qt owns the texture allocation; Skia borrows its image on the same device
// and queue. All methods, including destruction, run on Qt's render thread.
class Texture final : public QSGTexture {
public:
    // Linear is the artwork's premultiplied RGBA16F, displayed through the
    // OCIO shader. Display is the ordinary 8-bit target the tool overlays
    // use: they are interface chrome and carry no colour transform.
    // Linear32 preserves the CPU fallback's full-float pixels during upload.
    enum class Format { Linear, Display, Linear32 };
    Texture(QRhi *, std::shared_ptr<Context>, QSize, qreal dpr, Format format = Format::Linear);
    ~Texture() override;
    qint64 comparisonKey() const override { return qint64(quintptr(this)); }
    QRhiTexture *rhiTexture() const override;
    QSize textureSize() const override;
    bool hasAlphaChannel() const override { return true; }
    bool hasMipmaps() const override { return false; }
    struct PaintStats { quint64 passes = 0, effects = 0; double allocateMs = 0; quint64 allocatedBytes = 0, frameBudget = 0, cacheBytes = 0, cacheBudget = 0, vectorTileHits = 0, vectorTileBuilds = 0; };
    PaintStats paint(const std::function<void(Painter &)> &);
    void setCpuImage(const QImage &);
    void commitTextureOperations(QRhi *, QRhiResourceUpdateBatch *) override;
private:
    void upload(const QImage &);
    struct Impl;
    std::unique_ptr<Impl> d;
};
}
#endif
