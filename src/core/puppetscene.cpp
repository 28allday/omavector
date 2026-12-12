#include "puppetscene.h"
#include "color/colorpipeline.h"
#include "document.h"
#include "effects.h"
#include "geometry.h"
#include "renderer.h"
#include <QBuffer>
#include <QCache>
#include <QCryptographicHash>
#include <QDataStream>
#include <QFileInfo>
#include <QPainter>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <vector>

namespace {
int effectIndex(const Node *n) {
    for (int i = n->style.effects.size() - 1; i >= 0; --i)
        if (n->style.effects[i].enabled && n->style.effects[i].type == QLatin1String("puppet"))
            return i;
    return -1;
}
struct WarpedImage {
    QString href;
    QRectF rect;
};
WarpedImage warpImage(const Node *n, const QTransform &toRig, const PuppetWarp &warp, const QString &baseDir) {
    QByteArray bytes;
    QDataStream stream(&bytes, QIODevice::WriteOnly);
    stream << n->href << n->rect << n->aspect << toRig << warp.parameters() << baseDir;
    const QByteArray key = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
    thread_local QCache<QByteArray, WarpedImage> cache(64 * 1024);
    if (const auto *saved = cache.object(key))
        return *saved;
    QImage original = SceneRenderer::imageFor(n->href, baseDir, QStringLiteral("Linear sRGB"));
    if (original.isNull())
        return {};
    const qreal sourceScale = std::min<qreal>(1, 2048. / std::max(original.width(), original.height()));
    original =
        OmaColor::toPaintFormat(original
            .scaled(std::max(1, int(original.width() * sourceScale)), std::max(1, int(original.height() * sourceScale)),
                    Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
    // Fit/crop into the image element first, so meet/slice and transparent
    // letterboxing deform along with the pixels.
    QImage source(original.size(), OmaColor::PaintFormat);
    source.fill(Qt::transparent);
    {
        QPainter p(&source);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.scale(source.width() / n->rect.width(), source.height() / n->rect.height());
        p.translate(-n->rect.topLeft());
        p.drawImage(Geometry::fitRect(QSizeF(original.size()), n->rect, n->aspect), original);
    }
    constexpr int cells = 48;
    struct Vertex {
        QPointF source, posed;
        qreal depth;
    };
    std::array<Vertex, (cells + 1) * (cells + 1)> grid;
    QRectF bounds;
    for (int y = 0; y <= cells; ++y)
        for (int x = 0; x <= cells; ++x) {
            const QPointF local(n->rect.x() + n->rect.width() * x / cells, n->rect.y() + n->rect.height() * y / cells),
                rest = toRig.map(local);
            auto &v = grid[y * (cells + 1) + x];
            v = {QPointF(qreal(x) / cells, qreal(y) / cells), warp.map(rest), warp.depthAt(rest)};
            if (x == 0 && y == 0)
                bounds = QRectF(v.posed, QSizeF(1e-6, 1e-6));
            else
                bounds |= QRectF(v.posed, QSizeF(1e-6, 1e-6));
        }
    bounds = bounds.adjusted(-1, -1, 1, 1);
    if (bounds.isEmpty() || !PuppetWarp::finitePoint(bounds.topLeft()) ||
        !PuppetWarp::finitePoint(bounds.bottomRight()))
        return {};
    const qreal scale = std::min<qreal>(2048 / std::max(bounds.width(), bounds.height()),
                                        std::max(source.width() / n->rect.width(), source.height() / n->rect.height()));
    const int width = std::max(1, int(std::ceil(bounds.width() * scale))),
              height = std::max(1, int(std::ceil(bounds.height() * scale)));
    QImage output(width, height, OmaColor::PaintFormat);
    output.fill(Qt::transparent);
    std::vector<float> depth(size_t(width) * height, -std::numeric_limits<float>::infinity());
    auto cross = [](QPointF a, QPointF b) { return a.x() * b.y() - a.y() * b.x(); };
    auto draw = [&](const Vertex &a, const Vertex &b, const Vertex &c) {
        const QPointF ap = (a.posed - bounds.topLeft()) * scale, bp = (b.posed - bounds.topLeft()) * scale,
                      cp = (c.posed - bounds.topLeft()) * scale;
        const qreal area = cross(bp - ap, cp - ap);
        if (std::abs(area) < 1e-9)
            return;
        const int left = std::clamp(int(std::floor(std::min({ap.x(), bp.x(), cp.x()}))), 0, width - 1),
                  right = std::clamp(int(std::ceil(std::max({ap.x(), bp.x(), cp.x()}))), 0, width - 1),
                  top = std::clamp(int(std::floor(std::min({ap.y(), bp.y(), cp.y()}))), 0, height - 1),
                  bottom = std::clamp(int(std::ceil(std::max({ap.y(), bp.y(), cp.y()}))), 0, height - 1);
        for (int y = top; y <= bottom; ++y)
            for (int x = left; x <= right; ++x) {
                const QPointF p(x + .5, y + .5);
                const qreal u = cross(bp - p, cp - p) / area, v = cross(cp - p, ap - p) / area, w = 1 - u - v;
                if (u < -1e-7 || v < -1e-7 || w < -1e-7)
                    continue;
                const qreal z = a.depth * u + b.depth * v + c.depth * w;
                if (z < depth[size_t(y) * width + x])
                    continue;
                const QPointF uv = a.source * u + b.source * v + c.source * w;
                const qreal sx = std::clamp<qreal>(uv.x() * source.width() - .5, 0, source.width() - 1),
                            sy = std::clamp<qreal>(uv.y() * source.height() - .5, 0, source.height() - 1);
                const int ix = int(sx), iy = int(sy), jx = std::min(ix + 1, source.width() - 1),
                          jy = std::min(iy + 1, source.height() - 1);
                const qreal fx = sx - ix, fy = sy - iy;
                const float *r0 = reinterpret_cast<const float *>(source.constScanLine(iy)),
                            *r1 = reinterpret_cast<const float *>(source.constScanLine(jy));
                std::array<float, 4> rgba;
                for (int k = 0; k < 4; ++k)
                    rgba[k] = (r0[ix * 4 + k] * (1 - fx) + r0[jx * 4 + k] * fx) * (1 - fy) +
                              (r1[ix * 4 + k] * (1 - fx) + r1[jx * 4 + k] * fx) * fy;
                if (rgba[3] < 1e-6)
                    continue;
                float *dest = reinterpret_cast<float *>(output.scanLine(y)) + x * 4;
                std::copy(rgba.begin(), rgba.end(), dest);
                depth[size_t(y) * width + x] = z;
            }
    };
    for (int y = 0; y < cells; ++y)
        for (int x = 0; x < cells; ++x) {
            const auto &a = grid[y * (cells + 1) + x], &b = grid[y * (cells + 1) + x + 1],
                       &c = grid[(y + 1) * (cells + 1) + x + 1], &d = grid[(y + 1) * (cells + 1) + x];
            draw(a, b, c);
            draw(a, c, d);
        }
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    if (!OmaColor::output(output, "Linear sRGB", "sRGB").convertToFormat(QImage::Format_RGBA64).save(&buffer, "PNG"))
        return {};
    WarpedImage result{QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64()), bounds};
    cache.insert(key, new WarpedImage(result), std::max(1, int(result.href.size() * 2 / 1024)));
    return result;
}
} // namespace

bool PuppetScene::supported(const Node *node) {
    int count = 0, elements = 0;
    qsizetype imageBytes = 0;
    bool valid = true;
    std::function<void(const Node *, bool)> check = [&](const Node *n, bool root) {
        if (++count > 128 || n->effectivelyLocked() || n->isUse() || n->type == NodeType::Unknown || n->isLivePaint() ||
            n->livePaintSource > 0 || n->isLivePaintFace() || !n->transform.isAffine() ||
            !n->transform.isInvertible() || !n->maskRef.isEmpty() || !n->clipRef.isEmpty() || n->brush.isValid())
            valid = false;
        if (!root && effectIndex(n) >= 0)
            valid = false;
        if (n->type == NodeType::Text &&
            (n->text.hasRuns() || !n->text.linkNext.isEmpty() || !n->text.linkPrev.isEmpty()))
            valid = false;
        if (!n->isContainer())
            elements += n->localPath().elementCount();
        if (n->type == NodeType::Image)
            imageBytes += n->href.size();
        for (const auto &c : n->children)
            check(c.get(), false);
    };
    check(node, true);
    return valid && elements <= 8192 && imageBytes <= 32 * 1024 * 1024 && !node->localPath().isEmpty();
}
bool PuppetScene::needsScene(const Node *n) {
    return (n->type == NodeType::Image || (n->isContainer() && !n->isCompound())) && effectIndex(n) >= 0;
}
std::unique_ptr<Node> PuppetScene::posed(const Node *node, const QString &requestedDir) {
    const int index = effectIndex(node);
    if (index < 0)
        return node->clone();
    const auto warp = PuppetWarp::fromParameters(node->style.effects[index].params);
    auto copy = node->clone();
    copy->style.effects.removeAt(index);
    if (!warp.isValid())
        return copy;
    const QString baseDir =
        requestedDir.isEmpty() && node->document() ? node->document()->resourceBaseDir() : requestedDir;
    std::function<void(Node *, const Node *, QTransform)> pose = [&](Node *out, const Node *source, QTransform toRig) {
        if (source->isContainer() && !source->isCompound()) {
            for (int i = 0; i < source->childCount(); ++i)
                pose(out->child(i), source->child(i), source->child(i)->transform * toRig);
            // A shared pin depth orders separate pieces where a rig folds.
            std::stable_sort(out->children.begin(), out->children.end(), [&](const auto &a, const auto &b) {
                const Node *sa = source->find(a->id), *sb = source->find(b->id);
                return sa && sb &&
                       warp.depthAt(toRig.map(sa->transform.map(sa->localBounds().center()))) <
                           warp.depthAt(toRig.map(sb->transform.map(sb->localBounds().center())));
            });
            return;
        }
        for (int i = out->style.effects.size() - 1; i >= 0; --i)
            if (Effects::isPath(out->style.effects[i].type))
                out->style.effects.removeAt(i);
        if (source->type == NodeType::Image) {
            auto image = warpImage(source, toRig, warp, baseDir);
            if (!image.href.isEmpty()) {
                out->href = image.href;
                out->rect = image.rect;
                out->aspect = QStringLiteral("none");
                out->transform = toRig.inverted() * source->transform;
            }
            return;
        }
        QPainterPath path =
            source == node ? Effects::pathWithEffects(source->localPath(), copy->style.effects) : source->paintPath();
        out->type = NodeType::Path;
        out->path = PathData::fromPainterPath(toRig.inverted().map(warp.mapPath(toRig.map(path))));
        out->children.clear();
        out->compound.clear();
        out->text = TextData();
        out->innerXml.clear();
        if (source->type == NodeType::Line)
            out->style.fill = Paint::none();
    };
    pose(copy.get(), node, QTransform());
    return copy;
}
