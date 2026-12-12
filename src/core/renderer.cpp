#include <limits>
#include "color/colorpipeline.h"
#include "renderer.h"
#include "liveobjects.h"
#include "pdfblend.h"
#include "pdfmaskform.h"
#include "printcolor.h"
#include <QDataStream>
#include <QScopedValueRollback>
#include <QMutex>
#include <QMutexLocker>
#include <QSemaphore>
#include <QThread>
#include <QThreadPool>
#include <atomic>
#include <exception>
#include <mutex>
#include "readbudget.h"
#include <QCryptographicHash>
#include "renderhash.h"
#include "mesh.h"
#include "skiapainter.h"
#include "brushes.h"
#include "effects.h"
#include "svgfilters.h"
#include "puppetscene.h"
#include "geometry.h"
#include "textlayout.h"
#include <QDir>
#include <QHash>
#include <QCache>
#include <QJsonDocument>
#include <QJsonObject>
#include <QImageReader>
#include <QUrl>
#include <cmath>
#include <functional>
#include <optional>

namespace {
thread_local SceneRenderer::BoundsCache *g_bounds = nullptr;
QRectF uncachedVisualBounds(const Node *n);

qreal strokePadding(const StrokeStyle &stroke) {
    if(stroke.paint.kind==Paint::None || stroke.width<=0)return 0;
    qreal factor=1;
    for(const QPointF &point:stroke.profile)factor=std::max(factor,point.y());
    // variableStrokeOutline keeps at least .01 on either side of the path.
    const qreal width=std::max(stroke.width*factor,stroke.variable()?.02:0.);
    return std::max(width*std::max<qreal>(stroke.miter,1),
        stroke.hasMarkers()?stroke.width*std::max<qreal>(stroke.markerScale,.01)*6:0);
}
std::atomic<quint64> g_imageGeneration{1}, g_tileGeneration{1};
thread_local quint64 g_imageEpoch = 1, g_tileEpoch = 1;
thread_local bool g_preparingImages = false;
struct PreparedImage { QImage image; QString error; };
QMutex g_preparedMutex;
QCache<QString, PreparedImage> g_prepared(192 * 1024); // KiB, shared immutable pixels only
void synchronizeCaches();
thread_local QCache<QString, QImage> g_images(256 * 1024); // KiB; keep hot sources through multi-image redraws
thread_local QImage g_oversizeImage;
// Averaged levels of images drawn well below their own resolution, keyed by
// the source's pixel identity and the level (SceneRenderer::reducedImage).
thread_local QCache<QPair<qint64, int>, QImage> g_reduced(64 * 1024); // KiB
thread_local QCache<QString,QImage> g_freeforms(64*1024); // KiB; bounded independently of meshes
// Validation results outlive decoded pixels, including successful validation.
// Otherwise evicting an image repeats its full colour conversion in the UI.
thread_local QCache<QString, QString> g_imageErrors(1024);
QBrush checker(qreal scale) {
    const int cell = 8;
    QImage img(cell * 2, cell * 2, QImage::Format_RGB32);
    img.fill(QColor(0xCC, 0xCC, 0xCC));
    QPainter q(&img);
    q.fillRect(0, 0, cell, cell, QColor(0xF2, 0xF2, 0xF2));
    q.fillRect(cell, cell, cell, cell, QColor(0xF2, 0xF2, 0xF2));
    q.end();
    img = OmaColor::toPaintFormat(OmaColor::convert(img, QStringLiteral("sRGB"), QStringLiteral("Linear sRGB")));
    QBrush b(img);
    QTransform t; t.scale(1.0 / scale, 1.0 / scale);
    b.setTransform(t);
    return b;
}
// Bounds of everything a node paints, in its own local space (before its
// own transform), grown by stroke width so a clipped layer is not clipped
// twice by its own box.
QRectF visualLocalBounds(const Node *n) { return SceneRenderer::visualLocalBounds(n); }
} // namespace

QString SceneRenderer::svgInterpolation(const Node *node) {
    const auto property=[](const QMap<QString,QString> &attrs) {
        QString value=attrs.value(QStringLiteral("color-interpolation"));
        for(const auto &part:attrs.value(QStringLiteral("style")).split(';')) {
            const int colon=part.indexOf(':');
            if(colon>0&&part.left(colon).trimmed()==QLatin1String("color-interpolation"))value=part.mid(colon+1).trimmed();
        }
        if(value==QLatin1String("initial")||value==QLatin1String("auto"))return QStringLiteral("sRGB");
        return value==QLatin1String("sRGB")||value==QLatin1String("linearRGB")?value:QString();
    };
    for(const Node *at=node;at;at=at->parent) {const auto value=property(at->extraAttrs);if(!value.isEmpty())return value;}
    if(const auto *doc=node->document(); doc && doc->rootAttrs.contains("omavector:svg-compositing"))return property(doc->rootAttrs);
    return {};
}
bool SceneRenderer::hasSvgLinearComposition(const Document &doc) {
    const auto source=doc.rootAttrs.value("omavector:svg-compositing");
    if(source==QLatin1String("linearRGB"))return true;
    const bool encoded=source==QLatin1String("sRGB");
    const auto walk=[&](const auto &self,const Node *n)->bool {
        if(!n||!n->visible)return false;
        const auto space=svgInterpolation(n);
        if(!space.isEmpty() && (space==QLatin1String("linearRGB"))==encoded)return true;
        for(const auto &child:n->children)if(self(self,child.get()))return true;
        return false;
    };
    if(walk(walk,doc.root()))return true;
    for(const auto &def:doc.symbols)if(walk(walk,def.content.get()))return true;
    for(const auto &def:doc.patterns)if(walk(walk,def.content.get()))return true;
    return false;
}

namespace {
int svgTransfer(const Node *n,const RenderOptions &opt) {
    if(opt.cmykOutput||opt.mapPaint||(!opt.svgRendering&&opt.colorData))return 0;
    const auto space=SceneRenderer::svgInterpolation(n);
    if(space.isEmpty())return 0;
    const bool encoded=space==QLatin1String("sRGB");
    return encoded==opt.svgRendering?0:encoded?-1:1;
}
bool recordableNode(const Node *n) {
    const auto &s = n->style;
    if (!n->clipRef.isEmpty() || !n->maskRef.isEmpty() || n->isCompound() || n->isLivePaint()
        || n->isRepeat() || n->isLiveBlend() || n->isIntertwine()
        || n->livePaintSource || n->isLivePaintFace() || n->brush.isValid() || PuppetScene::needsScene(n)
        || s.opacity != 1 || !s.blend.isEmpty() || s.hasStack()
        || !n->transform.isAffine()) return false;
    for (auto it = n->extraAttrs.cbegin(); it != n->extraAttrs.cend(); ++it) {
        if (it.key() == QLatin1String("color-interpolation") && n->document()) {
            const bool encoded=n->document()->rootAttrs.value("omavector:svg-compositing")==QLatin1String("sRGB");
            if((it.value()==QLatin1String("sRGB"))==encoded)continue;
        }
        if (it.key() != QLatin1String("inkscape:label") && it.key() != QLatin1String("omavector:layer")) return false;
    }
    if (n->isContainer()) return true;
    if (n->type != NodeType::Path && n->type != NodeType::Rect && n->type != NodeType::Ellipse && n->type != NodeType::Line) return false;
    const auto solid = [](const Paint &p) { return (p.kind == Paint::None || p.kind == Paint::Color) && p.pdfSource.isEmpty(); };
    return solid(s.fill) && solid(s.stroke.paint) && !s.stroke.variable() && !s.stroke.hasMarkers();
}
}
void SceneRenderer::DrawingCache::reset(const Document &doc) {
    m_drawings.clear(); m_eligible.clear(); m_batchContainers.clear(); m_estimated.clear(); m_batches.clear(); m_hits = 0;
    m_localChangesSafe=false;
    std::vector<const Node *> nodes{doc.root()};
    for (size_t i = 0; i < nodes.size(); ++i) for (const auto &child : nodes[i]->children) {
        // Incomplete registration cannot prove any subtree safe.
        if (nodes.size() >= 200000) return;
        nodes.push_back(child.get());
    }
    // Local path/mesh gestures may reuse unrelated native commands only in a
    // tree with no references or derived geometry elsewhere in the document.
    m_localChangesSafe=doc.clips.isEmpty() && doc.patterns.isEmpty() && doc.symbols.isEmpty()
        && std::all_of(nodes.cbegin(),nodes.cend(),[root=doc.root()](const Node *n) {
            return (n->isContainer() || n->type==NodeType::Path || n->type==NodeType::Rect
                    || n->type==NodeType::Ellipse || n->type==NodeType::Line)
                && !n->isCompound() && !n->isLivePaint() && !n->isRepeat() && !n->isLiveBlend() && !n->isIntertwine() && !n->brush.isValid() && !PuppetScene::needsScene(n)
                && n->clipRef.isEmpty() && n->maskRef.isEmpty() && n->href.isEmpty()
                && !n->extraAttrs.contains(QStringLiteral("filter"))
                // Imported SVG gives the root PDF page/colour-space metadata.
                // Its own recording is ineligible, but leaf edits can still
                // invalidate that ancestor and reuse unrelated native batches.
                && n->text.pathRef.isEmpty() && (!n->isContainer() || n==root || recordableNode(n));
        });
    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
        const Node *n = *it;
        // Bound a single recording before constructing it. This conservative
        // estimate covers path storage and per-node commands; actual retained
        // command, tree and path bytes are charged again at insertion.
        qint64 bytes = 2048 + qint64(n->path.anchorCount()) * 128;
        for (const auto &child : n->children) bytes += m_estimated.value(child.get());
        m_estimated.insert(n, bytes);
        const bool safe = recordableNode(n);
        // An oversized group can still record small, safe child ranges.
        // Each range has its own size check and the same total cache budget.
        if (safe && n->isContainer()) m_batchContainers.insert(n);
        if (bytes <= RecordingBudget && safe
            && std::all_of(n->children.begin(), n->children.end(), [&](const auto &child) { return m_eligible.contains(child.get()); }))
            m_eligible.insert(n);
    }
}
bool SceneRenderer::DrawingCache::invalidateLocalContent(const Document &doc, const QStringList &changed) {
    if(!m_localChangesSafe || changed.isEmpty())return false;
    const auto nodes=doc.findMany(changed);
    if(nodes.size()!=size_t(changed.size()))return false;
    m_batches.clear(); // Eligibility and recording-size estimates can change.
    QSet<const Node *> leaves(nodes.cbegin(),nodes.cend()), affected;
    QHash<const Node *,QSet<const Node *>> branches;
    for(const Node *node:nodes) {
        if(!node->children.empty() || (node->type!=NodeType::Path && node->type!=NodeType::Rect
                && node->type!=NodeType::Ellipse && node->type!=NodeType::Line))return false;
        for(const Node *at=node;at;at=at->parent) {
            affected.insert(at);
            if(at->parent)branches[at->parent].insert(at);
        }
    }
    for(const auto &key:m_drawings.keys()) {
        if(leaves.contains(key.first)) { m_drawings.remove(key);continue; }
        const auto branch=branches.constFind(key.first);
        if(branch==branches.cend())continue;
        bool invalidate=key.second.first<0;
        for(int i=key.second.first;!invalidate && i<key.second.second;++i)
            invalidate=branch->contains(key.first->child(i));
        if(invalidate)m_drawings.remove(key);
    }
    auto refresh=affected.values();
    std::sort(refresh.begin(),refresh.end(),[](const Node *a,const Node *b){return a->depth()>b->depth();});
    for(const Node *n:refresh) {
        qint64 bytes=2048+qint64(n->path.anchorCount())*128;
        for(const auto &child:n->children)bytes+=m_estimated.value(child.get());
        m_estimated.insert(n,bytes);
        m_eligible.remove(n);m_batchContainers.remove(n);
        const bool safe=recordableNode(n);
        if(safe && n->isContainer())m_batchContainers.insert(n);
        if(bytes<=RecordingBudget && safe && std::all_of(n->children.cbegin(),n->children.cend(),
                [&](const auto &child){return m_eligible.contains(child.get());}))m_eligible.insert(n);
    }
    return true;
}
void SceneRenderer::DrawingCache::invalidateAncestors(const Document &doc, const QStringList &moving) {
    if (m_drawings.isEmpty() && m_batches.isEmpty()) return;
    invalidateAncestorNodes(doc.findMany(moving));
}
void SceneRenderer::DrawingCache::invalidateAncestorNodes(std::span<const Node *const> nodes) {
    // Recordings exclude their root transform. A flat layer also has records
    // for contiguous stationary children; only ranges containing the changed
    // branch need invalidation, so dragging one path does not redraw every other.
    if (m_drawings.isEmpty() && m_batches.isEmpty()) return;
    enum Change { Direct = 1, Descendants = 2 };
    QHash<const Node *, unsigned char> changes;
    changes.reserve(nodes.size());
    QHash<const Node *, QList<const Node *>> branches;
    for (const auto *node : nodes) {
        auto &state = changes[node];
        const bool seen = state != 0;
        state |= Direct;
        if (seen) continue; // Its ancestor chain was already registered.
        for (auto *branch = node; branch->parent; branch = branch->parent) {
            auto *parent = branch->parent;
            branches[parent].append(branch);
            auto &parentState = changes[parent];
            const bool parentSeen = parentState != 0;
            parentState |= Descendants;
            if (parentSeen) break;
        }
    }
    for (auto it=branches.cbegin();it!=branches.cend();++it) {
        auto plan=m_batches.find(it.key());
        if (plan==m_batches.end() || plan->bounds.isEmpty()) continue;
        // A few moved branches invalidate only their ranges. A bulk edit
        // clears the small range cache instead of doing repeated index scans.
        if (it->size()>8) { plan->bounds.clear(); continue; }
        for (const auto *branch:*it) {
            const int index=branch->indexInParent();
            auto range=std::lower_bound(plan->ranges.cbegin(),plan->ranges.cend(),index,
                [](const auto &range,int value){return range.second<=value;});
            if(range!=plan->ranges.cend() && range->first<=index) plan->bounds.remove(*range);
        }
    }
    // Visit existing recordings once. Repeated sibling index searches are
    // quadratic when thousands of children are being moved together.
    for (const auto &key : m_drawings.keys()) {
        if (!(changes.value(key.first) & Descendants)) continue;
        if (key.second.first < 0) { m_drawings.remove(key); continue; }
        bool changed = false, common = true;
        auto *entry = m_drawings.object(key);
        QTransform delta;
        for (int i = key.second.first; i < key.second.second; ++i) {
            const auto *child = key.first->child(i);
            const auto state = changes.value(child);
            changed |= state != 0;
            // Reuse requires a placement change only. A descendant edit also
            // changes commands inside the child, even if the child itself moves.
            if (state != Direct) { common = false; continue; }
            bool invertible = false;
            const auto value = entry->transforms[i-key.second.first].inverted(&invertible) * child->transform;
            if (!invertible || !value.isAffine()) { common = false; continue; }
            if (i == key.second.first) delta = value;
            else if (value != delta) common = false;
        }
        if (!changed) continue;
        if (common) entry->delta = delta;
        else m_drawings.remove(key);
    }
}
QList<SceneRenderer::DrawingCache::Recording> SceneRenderer::DrawingCache::recordings() const {
    QList<Recording> result;
    for (const auto &key : m_drawings.keys()) result.append(*m_drawings.object(key));
    return result;
}
void SceneRenderer::DrawingCache::restore(const Document &doc, const QList<Recording> &records) {
    QStringList ids;
    for (const auto &entry : records) ids << entry.id;
    QHash<QString, const Node *> nodes;
    for (const auto *node : doc.findMany(ids)) nodes.insert(node->id, node);
    for (const auto &entry : records) {
        const auto *node = nodes.value(entry.id);
        if (!node || (entry.first < 0 ? !eligible(node) : !canBatch(node) || entry.end > node->childCount())) continue;
        const auto kib = std::max<qsizetype>(1, (entry.drawing->bytes() + entry.transforms.size()*sizeof(QTransform) + 1023)/1024);
        m_drawings.insert({node, {entry.first, entry.end}}, new Recording(entry), int(kib));
    }
}
const PaintDrawing *SceneRenderer::DrawingCache::find(const Node *node, int first, int end, QTransform *delta) const {
    const auto *entry = m_drawings.object({node, {first, end}});
    if (!entry) return nullptr;
    ++m_hits;
    if (delta) *delta = entry->delta;
    return entry->drawing.get();
}
void SceneRenderer::DrawingCache::insert(const Node *node, std::unique_ptr<PaintDrawing> drawing, int first, int end) {
    if (first < 0) { if (!eligible(node)) return; }
    else {
        if (!canBatch(node) || end <= first || end > node->childCount() || end-first > 256) return;
        qint64 estimate = 0;
        for (int i = first; i < end; ++i) {
            if (!eligible(node->child(i))) return;
            estimate += estimatedBytes(node->child(i));
        }
        if (estimate > RecordingBudget) return;
    }
    if (drawing) {
        QList<QTransform> transforms;
        if (first >= 0) for (int i = first; i < end; ++i) transforms << node->child(i)->transform;
        const auto kib = std::max<qsizetype>(1, (drawing->bytes() + transforms.size()*sizeof(QTransform) + 1023) / 1024);
        if (kib <= m_drawings.maxCost()) {
            m_drawings.insert({node, {first, end}}, new Recording{node->id, first, end, std::move(drawing), std::move(transforms), {}}, int(kib)); return;
        }
    }
    // Don't reconstruct a failed or oversized recording on every frame.
    m_eligible.remove(node); m_batchContainers.remove(node); m_batches.clear();
}
QList<QPair<int,int>> SceneRenderer::DrawingCache::batchRanges(const Node *node,
        const QSet<QString> &moving, const QSet<QString> &roots) {
    const auto found = m_batches.constFind(node);
    // Canvas motion sets are implicitly shared and retained through a gesture,
    // so unchanged frames compare their shared storage without rescanning IDs.
    if (found != m_batches.cend() && found->moving == moving && found->roots == roots) return found->ranges;
    BatchPlan plan; plan.moving = moving; plan.roots = roots;
    const int count = node->childCount();
    for (int first = 0; first < count;) {
        int end = first; qint64 bytes = 0;
        while (end < count && end-first < 256) {
            const auto *child = node->child(end);
            if ((moving.contains(child->id) && !roots.contains(child->id)) || !eligible(child)) break;
            // Preserve paint order and keep page-sized primitives out of
            // curved-path batches whose tiles would otherwise cover the page.
            if (end > first && child->type != node->child(first)->type) break;
            bytes += estimatedBytes(child);
            if (bytes > RecordingBudget) break;
            ++end;
        }
        if (end-first < 8) end = first+1;
        plan.ranges.append({first,end}); first = end;
    }
    // Return an implicitly shared value: a failed recording can invalidate
    // the stored plans while paintChildren is still traversing this one.
    const auto ranges = plan.ranges;
    if (found!=m_batches.cend() && found->ranges==ranges) plan.bounds=found->bounds;
    m_batches.insert(node,std::move(plan));
    return ranges;
}

QRectF SceneRenderer::DrawingCache::batchBounds(const Node *node,int first,int end) {
    const QPair<int,int> range{first,end};
    auto plan=m_batches.find(node);
    if(plan!=m_batches.end()) {
        const auto found=plan->bounds.constFind(range);
        if(found!=plan->bounds.cend()) return *found;
    }
    QRectF bounds;
    for(int i=first;i<end;++i) {
        const auto *child=node->child(i);
        const auto local=child->transform.mapRect(visualLocalBounds(child));
        if(local.isValid()) bounds=bounds.isValid() ? bounds.united(local) : local;
    }
    if(plan!=m_batches.end()) plan->bounds.insert(range,bounds);
    return bounds;
}

void SceneRenderer::BoundsCache::reset(const Document &doc) {
    m_nodes.clear(); m_bounds.clear();
    std::vector<const Node *> nodes{doc.root()};
    for (size_t i = 0; i < nodes.size() && nodes.size() < 200000; ++i) for (const auto &child : nodes[i]->children) nodes.push_back(child.get());
    // Bound metadata as well as texture memory. Larger documents still render
    // correctly, with uncached bounds for the remaining nodes.
    for (const auto *node : nodes) { if (m_nodes.size() >= 200000) break; m_nodes.insert(node); }
}
void SceneRenderer::BoundsCache::inheritNode(const BoundsCache &source, const Node *original, const Node *copy) {
    if (m_nodes.size() >= 200000 || !source.m_nodes.contains(original)) return;
    m_nodes.insert(copy);
    if (const auto *bounds = source.find(original)) m_bounds.insert(copy, *bounds);
}
void SceneRenderer::BoundsCache::invalidateAncestors(const Document &doc, const QStringList &moving) {
    invalidateAncestorNodes(doc.findMany(moving));
}
void SceneRenderer::BoundsCache::invalidateAncestorNodes(std::span<const Node *const> nodes) {
    const Node *previousParent = nullptr;
    for (const auto *node : nodes) {
        // Consecutive siblings have the same ancestor chain. No cache entries
        // can be reinserted during this call, so visiting it once is sufficient.
        if (node->parent == previousParent) continue;
        previousParent = node->parent;
        for (auto *parent = node->parent; parent; parent = parent->parent) m_bounds.remove(parent);
    }
}
void SceneRenderer::BoundsCache::invalidateLocalContent(const Document &doc, const QStringList &changed) {
    for(const auto *node:doc.findMany(changed))
        for(const auto *at=node;at;at=at->parent)m_bounds.remove(at);
}
const QRectF *SceneRenderer::BoundsCache::find(const Node *node) const {
    const auto it = m_bounds.constFind(node); return it == m_bounds.cend() ? nullptr : &it.value();
}
void SceneRenderer::BoundsCache::insert(const Node *node, const QRectF &bounds) {
    if (m_nodes.contains(node)) m_bounds.insert(node, bounds);
}
QRectF SceneRenderer::visualLocalBounds(const Node *n) {
    if (g_bounds) if (const auto *bounds = g_bounds->find(n)) return *bounds;
    auto bounds = uncachedVisualBounds(n);
    const auto filter = SvgFilters::forNode(n);
    if (filter.active()) bounds = filter.region;
    if (g_bounds) g_bounds->insert(n, bounds);
    return bounds;
}
namespace {
QRectF uncachedVisualBounds(const Node *n) {
    if (!n->visible || n->type == NodeType::Unknown) return {};
    if(PuppetScene::needsScene(n)){const auto posed=PuppetScene::posed(n);return visualLocalBounds(posed.get());}
    if (n->type == NodeType::Use) {
        UseDepthGuard guard;
        const Document *doc = n->document();
        const Node *target = doc && guard.ok ? doc->useTarget(n) : nullptr;
        if (!target) return {};
        const QRectF bounds = target->transform.mapRect(visualLocalBounds(target));
        return Effects::grownBounds(doc->useTransform(n).mapRect(bounds), n->style.effects);
    }
    if (n->isContainer() && !n->isCompound()) {
        if (n->isLiveBlend()) {
            QRectF r;
            if (const auto gen = LiveBlend::generated(n)) {
                for (const auto &c : gen->children) {
                    const QRectF cb = visualLocalBounds(c.get());
                    if (!cb.isValid()) continue;
                    const QRectF m = c->transform.mapRect(cb);
                    r = r.isValid() ? r.united(m) : m;
                }
            }
            return Effects::grownBounds(r, n->style.effects);
        }
        QRectF r;
        for (const auto &c : n->children) {
            const QRectF cb = visualLocalBounds(c.get());
            if (!cb.isValid()) continue;
            const QRectF m = c->transform.mapRect(cb);
            r = r.isValid() ? r.united(m) : m;
        }
        if (n->isRepeat() && r.isValid()) {
            const QRectF sb = LiveRepeat::sourceBounds(n);
            QRectF repBounds;
            for (const QTransform &t : LiveRepeat::transforms(n, &sb)) {
                const QRectF m = t.mapRect(r);
                repBounds = repBounds.isValid() ? repBounds.united(m) : m;
            }
            r = repBounds;
        }
        return Effects::grownBounds(r, n->style.effects);
    }
    const QPainterPath path = n->paintPath();
    QRectF r = path.controlPointRect();
    const Style &st = n->style;
    // A row's own effects can push it past the object: an offset fill, a
    // shadow on one stroke.
    auto item = [&](const QList<Effect> &fx, const StrokeStyle *stroke) {
        QRectF ir = Effects::pathWithEffects(path, fx).controlPointRect();
        if (stroke && stroke->paint.kind != Paint::None && stroke->width > 0) {
            // Each row has its own miter, width profile and markers. Using
            // the base stroke's settings clips wide extra rows and profiles.
            const qreal g=strokePadding(*stroke);
            ir=ir.adjusted(-g,-g,g,g);
        }
        r = r.united(Effects::grownBounds(ir, fx));
    };
    item(st.fillEffects, nullptr);
    item(st.strokeEffects, &st.stroke);
    for (const AppearanceItem &it : st.extras) if (it.enabled) item(it.effects,it.kind==AppearanceItem::Stroke?&it.stroke:nullptr);
    // A brush paints its symbol around the path.
    if (n->brush.isValid() && st.stroke.paint.kind != Paint::None && st.stroke.width > 0) {
        if (const Document *doc = n->document()) {
            const QRectF bb = Effects::grownBounds(Brushes::bounds(n, *doc), st.strokeEffects);
            if (bb.isValid()) r = r.isValid() ? r.united(bb) : bb;
        }
    }
    // Copies rotate/scale about the fill geometry's centre, exactly as in
    // paintBody; asymmetric row effects must not shift that pivot here.
    QRectF copies=r;
    for(const QTransform &transform:Effects::copyTransforms(st.effects,path.boundingRect()))
        copies=copies.united(transform.mapRect(r));
    const qreal padding=Effects::padding(st.effects);
    return copies.adjusted(-padding,-padding,padding,padding);
}
} // namespace

namespace {

// Tiles rendered for pattern paints, keyed by def, tile geometry and the
// device scale they were rasterised at. Cleared with the image cache.
// Costs are KiB: a tile or mesh raster can reach 4096 px square in float
// (256 MiB), so a count bound says nothing about memory. Each cache holds at
// most 256 MiB per thread; a single larger raster is used but not kept.
thread_local QCache<QString, QImage> g_tiles(256 * 1024);
// Mesh gradients rasterised at the device scale, by fingerprint.
thread_local QCache<QString, QImage> g_meshes(256 * 1024);
void keepRaster(QCache<QString, QImage> &cache, const QString &key, const QImage &img) {
    const qsizetype kib = std::max<qsizetype>(1, (img.sizeInBytes() + 1023) / 1024);
    if (kib <= cache.maxCost()) cache.insert(key, new QImage(img), int(kib));
}
// A kept tile's artwork as vector commands (KiB): every magnification the
// tile is drawn at on the graphics card replays them instead of walking the
// pattern's content again.
thread_local QCache<QString, PaintDrawing> g_tileDrawings(32 * 1024);
bool recordableOptions(const Painter &p, const RenderOptions &opt);
bool recordableTree(const Node *n) {
    return recordableNode(n) && std::all_of(n->children.begin(), n->children.end(), [](const auto &child) { return recordableTree(child.get()); });
}
void synchronizeCaches() {
    const auto images=g_imageGeneration.load(),tiles=g_tileGeneration.load();
    if(g_imageEpoch!=images){g_images.clear();g_imageErrors.clear();g_oversizeImage={};g_reduced.clear();g_imageEpoch=images;}
    if(g_tileEpoch!=tiles){g_tiles.clear();g_meshes.clear();g_freeforms.clear();g_tileDrawings.clear();g_tileEpoch=tiles;}
}

// Pattern tiles and mesh gradients are rasterised at the scale they are drawn
// at, which makes every zoom step a new raster: the dominant cost of zooming a
// document that uses them. In the viewport the scale is rounded up to a
// quarter-octave ladder instead, so one raster serves a 19% range of
// magnifications and the painter minifies it. Rounding up never magnifies a
// raster, so the picture cannot get softer than it was.
qreal textureScale(qreal scale, const RenderOptions &opt) {
    if (!opt.approximateTextures || !(scale > 0) || !std::isfinite(scale)) return scale;
    return std::pow(2.0, std::ceil(std::log2(scale) * 4) / 4);
}

// The canvas plate preview (see viewColor): a colour map with no paint map,
// outside mask and coverage passes. Its pattern tiles, mesh and freeform
// rasters carry mapped colours that no key describes, so they are drawn
// afresh and never read from or stored in a cache shared with other frames.
bool viewMap(const RenderOptions &opt) { return opt.mapColor && !opt.mapPaint && !opt.colorData; }
QString unsharedTile(const QString &kept) {
    static std::atomic<quint64> next{0};
    return kept + QStringLiteral("|view:%1").arg(++next);
}

// A pattern is painted as a texture brush: the tile is rasterised once at
// the scale the painter is working at, then repeated. Resolution-
// independent tiling would need a layer per shape.
QBrush patternBrush(Painter &p, const QString &id, const PatternDef &d, const QRectF &bbox, qreal scale, const RenderOptions &opt) {
    const QRectF tile = d.tileRect(bbox);
    if (!d.content || tile.width() <= 0 || tile.height() <= 0) { QColor g(0x80, 0x80, 0x80); g.setAlphaF(0.5); return QBrush(g); }
    const QString &tt = d.tileType;
    const bool isBrickRow = tt == QLatin1String("brick-row");
    const bool isBrickCol = tt == QLatin1String("brick-col");
    const bool isHexRow = tt == QLatin1String("hex-row");
    const bool isHexCol = tt == QLatin1String("hex-col");
    const qreal off = std::clamp<qreal>(d.brickOffset, 0.0, 1.0);
    const qreal superW = isBrickCol ? tile.width() * 2.0 : isHexCol ? tile.width() * 1.5 : tile.width();
    const qreal superH = isBrickRow ? tile.height() * 2.0 : isHexRow ? tile.height() * 1.5 : tile.height();
    // Cap the raster so a huge zoom on a big tile cannot eat memory.
    const qreal s = std::clamp<qreal>(textureScale(scale, opt), 0.05, 4096.0 / std::max(superW, superH));
    const int w = std::max(1, int(std::lround(superW * s)));
    const int h = std::max(1, int(std::lround(superH * s)));
    // The tile's pixels also depend on the instance tint (drawTile renders the
    // content with it) and, through contentTransform(), on the object's box
    // when content units are objectBoundingBox with a user-space tile.
    // Only content in object-box units without a viewBox depends on the box
    // beyond the tile rectangle already in the key; format it only then, since
    // this key is built for every pattern paint on every frame.
    const QTransform content = d.contentTransform(bbox);
    const bool boxContent = d.contentObjectBounds && !(d.viewBox.isValid() && d.viewBox.width() > 0 && d.viewBox.height() > 0);
    const QString key = (opt.doc ? opt.doc->colorProfile : QString()) + QString::number(opt.colorData * 2 + opt.cmykOutput) + QStringLiteral("%1|%2|%3|%4|%5|%6").arg(id).arg(d.revision).arg(tile.x()).arg(tile.y()).arg(w).arg(h)
        + (!tt.isEmpty() && tt != QLatin1String("grid") ? QStringLiteral("|tile:%1:%2").arg(tt).arg(off) : QString())
        + (boxContent ? QStringLiteral("|box%1x%2").arg(bbox.width(), 0, 'g', 17).arg(bbox.height(), 0, 'g', 17) : QString())
        + (opt.tintAmount > 0 && opt.tint.isValid() ? QStringLiteral("|tint%1%2").arg(opt.tint.name(QColor::HexArgb)).arg(opt.tintAmount) : QString());
    auto drawTile = [&](Painter &tp) {
        tp.setAntialias(true);
        const QTransform baseScale = QTransform::fromScale(w / superW, h / superH);
        QList<QPointF> offsets;
        if (isBrickRow) {
            offsets << QPointF(0, 0) << QPointF(off * tile.width(), tile.height()) << QPointF((off - 1.0) * tile.width(), tile.height());
        } else if (isBrickCol) {
            offsets << QPointF(0, 0) << QPointF(tile.width(), off * tile.height()) << QPointF(tile.width(), (off - 1.0) * tile.height());
        } else if (isHexRow) {
            offsets << QPointF(0, 0) << QPointF(0.5 * tile.width(), 0.75 * tile.height()) << QPointF(-0.5 * tile.width(), 0.75 * tile.height())
                    << QPointF(0, 1.5 * tile.height()) << QPointF(0.5 * tile.width(), -0.75 * tile.height()) << QPointF(-0.5 * tile.width(), -0.75 * tile.height());
        } else if (isHexCol) {
            offsets << QPointF(0, 0) << QPointF(0.75 * tile.width(), 0.5 * tile.height()) << QPointF(0.75 * tile.width(), -0.5 * tile.height())
                    << QPointF(1.5 * tile.width(), 0) << QPointF(-0.75 * tile.width(), 0.5 * tile.height()) << QPointF(-0.75 * tile.width(), -0.5 * tile.height());
        } else {
            offsets << QPointF(0, 0);
        }
        RenderOptions sub = opt;
        sub.skipId.clear();
        // A plate preview's tile is this frame's alone and takes its map; any other lone colour map stays out.
        if (!opt.mapPaint && !viewMap(opt)) sub.mapColor = nullptr;
        auto drawContent = [&](Painter &q) { for (const auto &c : d.content->children) SceneRenderer::renderNode(q, c.get(), sub); };
        const PaintDrawing *drawing = nullptr;
        std::unique_ptr<PaintDrawing> made;
        if (tp.hasGpuSurfaces() && recordableOptions(tp, opt) && recordableTree(d.content.get())) {
            const QString recorded = QStringLiteral("%1|%2|%3").arg(opt.doc ? opt.doc->colorProfile : QString(), id).arg(d.revision);
            drawing = g_tileDrawings.object(recorded);
            if (!drawing) {
                sub.drawingCache = nullptr; sub.audit = nullptr;
                made = tp.recordDrawing(SceneRenderer::visualLocalBounds(d.content.get()).adjusted(-1, -1, 1, 1), drawContent);
                sub.drawingCache = opt.drawingCache; sub.audit = opt.audit;
                drawing = made.get();
                const auto kib = made ? std::max<qsizetype>(1, (made->bytes() + 1023) / 1024) : 0;
                if (made && kib <= g_tileDrawings.maxCost()) g_tileDrawings.insert(recorded, made.release(), int(kib));
            }
        }
        for (const QPointF &ofs : offsets) {
            tp.save();
            tp.setTransform(baseScale);
            if (!ofs.isNull()) tp.setTransform(QTransform::fromTranslate(ofs.x(), ofs.y()), true);
            tp.setTransform(content, true);
            tp.setTransform(d.content->transform, true);
            if (!drawing || !tp.drawDrawing(*drawing)) drawContent(tp);
            tp.restore();
        }
    };
    // On the graphics card the tile is drawn into a surface of the painter's
    // own and stays there as a texture: no CPU raster and no upload.
    QBrush b;
    if (p.keepsTiles(QSize(w, h))) {
        // clearTileCache() cannot reach the card: tiles from before it are
        // left unreachable under the old epoch, and age out of the cache.
        QString kept = QString::number(g_tileEpoch) + QLatin1Char('#') + key;
        if (opt.mapPaint || viewMap(opt)) {
            // A colour/component callback has no reusable identity. Draw its
            // tile on the GPU, but never reuse another callback's pixels (in
            // particular the CMY plane for the K plane of the same pattern).
            static std::atomic<quint64> nextMappedTile{0};
            kept += QStringLiteral("|mapped:%1").arg(++nextMappedTile);
        } else b = p.cachedTile(kept);
        if (b.style() != Qt::TexturePattern) {
            const auto surface = p.makeTileSurface(QSize(w, h));
            { const auto tp = surface->painter(); drawTile(*tp); }
            b = p.cacheTile(kept, *surface);
        }
    }
    if (b.style() != Qt::TexturePattern) {
        if (p.hasGpuSurfaces() && opt.mapPaint && !opt.pdfComponentSpace.isEmpty())
            throw RgbBackdropUnavailable("PDF pattern tile exceeds the GPU budget");
        if (opt.audit) opt.audit->cpu(QStringLiteral("CPU pattern tile (may reuse a cached texture)"));
        const bool shared = !opt.mapPaint && !viewMap(opt);
        QImage img; if (shared) if (const QImage *cached = g_tiles.object(key)) img = *cached;
        if (img.isNull()) {
            img = QImage(w, h, OmaColor::PaintFormat);
            img.fill(Qt::transparent);
            { const auto tp = p.layer(img); drawTile(*tp); }
            if(shared) keepRaster(g_tiles, key, img);
        }
        b = QBrush(img);
    }
    b.setTransform(QTransform::fromScale(superW / w, superH / h)
                   * QTransform::fromTranslate(tile.x(), tile.y())
                   * d.patternTransform);
    return b;
}

// An instance tint: the colour takes the tint's hue and saturation at its
// own lightness, then mixes in by the amount; alpha stays.
QColor workingColor(const QColor &c, const RenderOptions &opt) {
    if (opt.cmykOutput && !opt.colorData) return PrintColor::cmykColor(c, opt.doc ? opt.doc->colorProfile : QStringLiteral("sRGB"));
    return opt.colorData ? c : OmaColor::linearColor(c, opt.doc ? opt.doc->colorProfile : QStringLiteral("sRGB"));
}
// A colour map with no paint map beside it is a view of the artwork (the
// canvas plate preview): it takes and returns the document's own encoded
// colour, which then goes to the working space like any other. A component
// pass sets both maps and keeps its values; masks keep theirs.
QColor viewColor(const QColor &c, const RenderOptions &opt) { return opt.mapColor && !opt.mapPaint && !opt.colorData ? opt.mapColor(c) : c; }
Effect workingEffect(const Effect &e, const RenderOptions &opt) { Effect out = e; out.color = opt.mapColor && opt.mapPaint ? opt.mapColor(e.color) : workingColor(viewColor(e.color, opt), opt); return out; }
// `origin` is where the layer's first pixel lies from the artwork's own
// origin, in layer pixels: the pattern effects start their pattern there.
void applyEffect(PaintSurface &surface, const Effect &e, qreal scale, const RenderOptions &opt, const QPointF &origin) {
    const bool encoded = opt.svgRendering;
    const bool srgb = e.param("svg-srgb", 0) != 0;
    const bool transfer = encoded ? !srgb : srgb && !opt.colorData && !opt.cmykOutput;
    if (transfer) surface.transferSrgb(encoded);
    auto effect = workingEffect(e,opt);
    if (encoded && !srgb) effect.color = OmaColor::linearColor(viewColor(e.color,opt),"sRGB");
    else if (srgb && !opt.colorData) effect.color = viewColor(e.color,opt);
    Effects::setPatternOrigin(effect, origin);
    if (opt.approximateTextures && !opt.audit && !opt.colorData && !opt.cmykOutput
        && !opt.pdfRendering && !opt.svgRendering && !opt.overprintPreview)
        surface.applyPreviewEffect(effect, scale);
    else surface.applyEffect(effect, scale);
    if (transfer) surface.transferSrgb(!encoded);
}
QColor tinted(const QColor &c, const RenderOptions &opt) {
    if (opt.tintAmount <= 0 || !opt.tint.isValid() || !c.isValid()) return c;
    const QColor t = QColor::fromHslF(std::max<float>(opt.tint.hslHueF(), 0.0f), opt.tint.hslSaturationF(), c.lightnessF(), c.alphaF());
    const qreal a = std::clamp<qreal>(opt.tintAmount, 0, 1);
    QColor out = QColor::fromRgbF(c.redF() * (1 - a) + t.redF() * a, c.greenF() * (1 - a) + t.greenF() * a, c.blueF() * (1 - a) + t.blueF() * a, c.alphaF());
    return out;
}

// The brush for a paint: patterns need the def table and the device scale,
// everything else is Paint::brush() — through the instance tint when one is on.
// A mesh gradient is rasterised over the fill geometry's box at the device
// scale (capped) and painted as a texture in local space; outside the mesh
// stays transparent, as SVG says.
bool opaquePdfMesh(const Paint &p) {
    if (!p.isMesh() || p.pdfSource.isEmpty() || p.opacity != 1 || !p.mesh.isOpaque()) return false;
    // Source components also belong to native Illustrator meshes. Their
    // original coverage remains centre-sampled; PDF shading snapshots from
    // existing documents keep conservative coverage unless explicitly marked.
    if (p.pdfSource.size() > 8 * 1024 * 1024) return true;
    thread_local QCache<QString, bool> coverage(4096); // KiB, including source keys
    if (const auto *cached = coverage.object(p.pdfSource)) return *cached;
    const auto meta = QJsonDocument::fromJson(QByteArray::fromBase64(p.pdfSource.toLatin1())).object();
    const bool conservative = meta.value("meshCoverage").toString() != QLatin1String("center");
    coverage.insert(p.pdfSource, new bool(conservative), std::max<qsizetype>(1, (p.pdfSource.size() * 2 + 1023) / 1024));
    return conservative;
}

// A PDF shading may be expanded into many overlapping mesh paints. Their
// shared clip belongs to the completed shading, not to every padded triangle.
// Keep the shortcut bounded to opaque mesh fills with ordinary composition;
// backdrop-dependent groups and mixed artwork use the ordinary route.
bool opaquePdfMeshGroup(const Node *root) {
    int remaining = 100000;
    const auto visit = [&](const auto &self, const Node *n, int depth) -> bool {
        if (!n || --remaining < 0 || depth > 64 || !n->visible || n->style.opacity != 1
            || !n->style.blend.isEmpty() || !n->style.effects.isEmpty() || !n->style.extras.isEmpty()
            || !n->maskRef.isEmpty() || (n != root && !n->clipRef.isEmpty())
            || n->extraAttrs.contains(QStringLiteral("omavector:pdf-group")) || SvgFilters::forNode(n).active()) return false;
        if (n->isContainer() && !n->isCompound()) {
            if (n->children.empty()) return false;
            for (const auto &child : n->children) if (!self(self,child.get(),depth+1)) return false;
            return true;
        }
        return n->type == NodeType::Path && n->style.stroke.paint.kind == Paint::None
            && opaquePdfMesh(n->style.fill) && !n->brush.isValid()
            && n->localPath().contains(n->style.fill.gradientTransform.mapRect(n->style.fill.mesh.bounds()));
    };
    return visit(visit,root,0);
}

// QBrush textures repeat. Mesh samples have finite support, including explicit
// tensor interior controls, so texture-backed draws need a finite sampling clip.
// Keep the transparent coverage margin; do not clip to the outline.
void clipMeshTexture(Painter &painter,const Paint &paint,qreal scale) {
    if(!paint.isMesh() || !paint.mesh.isValid())return;
    const qreal padding=opaquePdfMesh(paint)?std::max<qreal>(1,1/std::max<qreal>(scale,1e-3)):1;
    painter.clipRect(paint.gradientTransform.mapRect(paint.mesh.bounds()).adjusted(-padding,-padding,padding,padding));
}

QBrush meshBrush(Painter &painter, const Paint &p, const QRectF &bbox, qreal scale, const RenderOptions &opt) {
    if (!p.mesh.isValid()) return p.brush(bbox);
    const bool conservativeCoverage = opaquePdfMesh(p);
    const QRectF meshLocal = p.gradientTransform.mapRect(p.mesh.bounds());
    const qreal padding = conservativeCoverage ? std::max<qreal>(1, 1/std::max<qreal>(scale,1e-3)) : 1;
    QRectF area = bbox.intersected(meshLocal.adjusted(-padding,-padding,padding,padding));
    if (area.isEmpty()) return QBrush(Qt::transparent);
    qreal s = std::max<qreal>(conservativeCoverage ? scale : textureScale(scale, opt), 1e-3);
    const qreal cap = 4096;
    s = std::min(s, cap / std::max(area.width(), area.height()));
    // Adjacent meshes must sample the same local pixel grid. Fractional,
    // independent texture origins blend transparent edge pixels twice and
    // leave a light seam where PDF patches meet.
    const qreal left = std::floor(area.left()*s)/s, top = std::floor(area.top()*s)/s;
    area = QRectF(QPointF(left, top), QPointF(std::ceil(area.right()*s)/s, std::ceil(area.bottom()*s)/s));
    const int w = std::max(1, int(std::ceil(area.width() * s))), h = std::max(1, int(std::ceil(area.height() * s)));
    const QString key = (opt.doc ? opt.doc->colorProfile : QString()) + QString::number(opt.colorData * 2 + opt.cmykOutput) + QString::number(conservativeCoverage) + QString::number(int(opt.pdfMeshPass)) + p.mesh.fingerprint() + QStringLiteral("|%1|%2,%3,%4,%5|%6|%7|%8").arg(s, 0, 'g', 6).arg(area.x()).arg(area.y()).arg(area.width()).arg(area.height()).arg(p.opacity).arg(opt.tintAmount > 0 && opt.tint.isValid() ? opt.tint.name() + QString::number(opt.tintAmount) : QString()).arg(QStringLiteral("%1 %2 %3 %4 %5 %6").arg(p.gradientTransform.m11()).arg(p.gradientTransform.m12()).arg(p.gradientTransform.m21()).arg(p.gradientTransform.m22()).arg(p.gradientTransform.dx()).arg(p.gradientTransform.dy()));
    auto prepared = [&] {
        MeshGradient m = p.mesh;
        m.mapColors([&](QColor color,int) {
            if (opt.tintAmount > 0 && opt.tint.isValid()) { const qreal a=color.alphaF();color=tinted(color,opt);color.setAlphaF(a); }
            color=workingColor(viewColor(color,opt),opt);
            if(p.opacity<1)color.setAlphaF(color.alphaF()*p.opacity);
            return color;
        });
        return m;
    };
    // A stroke or a marker cannot be filled with mesh geometry, but its texture
    // can be: drawn by the card into a surface it keeps, like a pattern tile.
    QBrush b;
    const bool view = viewMap(opt);
    if (painter.hasMeshFill() && painter.keepsTiles(QSize(w, h))) {
        const QString kept = QString::number(g_tileEpoch) + QLatin1String("#mesh") + (view ? unsharedTile(key) : key);
        if (!view) b = painter.cachedTile(kept);
        if (b.style() != Qt::TexturePattern) {
            const auto surface = painter.makeTileSurface(QSize(w, h));
            bool drawn;
            {
                const auto tp = surface->painter();
                tp->setAntialias(!conservativeCoverage);
                tp->setTransform(QTransform::fromTranslate(-area.x(), -area.y()) * QTransform::fromScale(s, s));
                QPainterPath whole; whole.addRect(area.adjusted(-1, -1, 1, 1));
                drawn = tp->tryFillPathWithMesh(whole, prepared(), p.gradientTransform, conservativeCoverage, opt.pdfMeshPass);
            }
            if (drawn) b = painter.cacheTile(kept, *surface);
        }
    }
    if (b.style() != Qt::TexturePattern) {
        if (opt.audit) opt.audit->cpu(QStringLiteral("CPU mesh texture (may reuse a cached texture)"));
        QImage img; if (!view) if (const QImage *cached = g_meshes.object(key)) img = *cached;
        if (img.isNull()) {
            img = QImage(w, h, OmaColor::PaintFormat);
            img.fill(Qt::transparent);
            prepared().render(img, p.gradientTransform * QTransform::fromTranslate(-area.x(), -area.y()) * QTransform::fromScale(s, s), conservativeCoverage, opt.pdfMeshPass);
            if (!view) keepRaster(g_meshes, key, img);
        }
        b = QBrush(img);
    }
    b.setTransform(QTransform::fromScale(1 / s, 1 / s) * QTransform::fromTranslate(area.x(), area.y()));
    return b;
}

// A mesh paint drawn as geometry, on an engine that can: the surface is
// evaluated by the GPU at whatever magnification it is shown at, so zooming
// reuses geometry and no raster is kept. Everything else fills with the
// rasterised texture brush below. Source-component and mask passes can use
// the same geometry, with workingColor preserving their component values.
bool fillWithMeshGeometry(Painter &painter, const QPainterPath &path, const Paint &p, const RenderOptions &opt, const QRectF &paintBounds = {}) {
    if (p.isFreeform() && p.freeform.isValid() && painter.hasFreeformFill()) {
        FreeformGradient gradient=p.freeform;
        for (auto &point : gradient.points) { point.color=workingColor(viewColor(tinted(point.color,opt),opt),opt); point.color.setAlphaF(point.color.alphaF()*p.opacity); }
        QTransform toLocal=p.gradientTransform;
        if (p.objectBounds) { const QRectF b=paintBounds.isEmpty()?path.boundingRect():paintBounds; toLocal=toLocal*QTransform(b.width(),0,0,b.height(),b.x(),b.y()); }
        painter.fillPathWithFreeform(path,gradient,toLocal); return true;
    }
    if (p.kind != Paint::Mesh || !p.mesh.isValid() || !painter.hasMeshFill()) return false;
    MeshGradient mesh = p.mesh;
    mesh.mapColors([&](QColor color,int) {
        if(opt.tintAmount>0 && opt.tint.isValid()){const qreal a=color.alphaF();color=tinted(color,opt);color.setAlphaF(a);}
        color=workingColor(viewColor(color,opt),opt);
        if(p.opacity<1)color.setAlphaF(color.alphaF()*p.opacity);
        return color;
    });
    // A mesh too large to tessellate at this magnification is filled with
    // its texture instead, this paint alone.
    return painter.tryFillPathWithMesh(path, mesh, p.gradientTransform, opaquePdfMesh(p), opt.pdfMeshPass);
}

QBrush brushFor(Painter &painter, const Paint &p, const QRectF &bbox, qreal scale, const RenderOptions &opt, const QRectF &coverage = {}) {
    if (p.isFreeform()) {
        if (!p.freeform.isValid()) return QBrush(Qt::transparent);
        // Texture fallback for Qt, PDF, strokes and coverage passes. Float
        // pixels keep the same working-space interpolation as the Skia shader.
        const QRectF area=coverage.isEmpty()?bbox:coverage; if (area.isEmpty()) return QBrush(Qt::transparent);
        const qreal s=std::min(std::max<qreal>(textureScale(scale,opt),1e-3),2048/std::max(area.width(),area.height()));
        const QTransform units=p.objectBounds?QTransform(std::max<qreal>(bbox.width(),1e-6),0,0,std::max<qreal>(bbox.height(),1e-6),bbox.x(),bbox.y()):QTransform();
        const QTransform toLocal=p.gradientTransform*units;
        QByteArray cacheData; QDataStream cacheKey(&cacheData,QIODevice::WriteOnly);
        cacheKey<<p.freeform.fingerprint()<<s<<bbox<<area<<p.opacity<<toLocal
                <<(opt.doc?opt.doc->colorProfile:QStringLiteral("sRGB"))<<opt.colorData<<opt.tint<<opt.tintAmount<<opt.cmykOutput;
        const QString fullKey=QString::fromLatin1(QCryptographicHash::hash(cacheData,QCryptographicHash::Sha256).toHex());
        const QSize pixels(std::max(1,int(std::ceil(area.width()*s))),std::max(1,int(std::ceil(area.height()*s))));
        auto prepared=[&]{ FreeformGradient gradient=p.freeform;
            for (auto &point : gradient.points) { point.color=workingColor(viewColor(tinted(point.color,opt),opt),opt); point.color.setAlphaF(point.color.alphaF()*p.opacity); }
            return gradient; };
        // As for a mesh: the card shades the texture a stroke or marker is filled with, and keeps it.
        QBrush brush;
        const bool view=viewMap(opt);
        if (painter.hasFreeformFill() && painter.keepsTiles(pixels)) {
            const QString kept=QString::number(g_tileEpoch)+QLatin1String("#freeform")+(view?unsharedTile(fullKey):fullKey);
            if (!view) brush=painter.cachedTile(kept);
            if (brush.style()!=Qt::TexturePattern) {
                const auto surface=painter.makeTileSurface(pixels);
                { const auto tp=surface->painter(); tp->setAntialias(true);
                  tp->setTransform(QTransform::fromTranslate(-area.x(),-area.y())*QTransform::fromScale(s,s));
                  QPainterPath whole; whole.addRect(area.adjusted(-1,-1,1,1)); tp->fillPathWithFreeform(whole,prepared(),toLocal); }
                brush=painter.cacheTile(kept,*surface);
            }
        }
        if (brush.style()!=Qt::TexturePattern) {
            if (opt.audit) opt.audit->cpu(QStringLiteral("CPU freeform texture (may reuse a cached texture)"));
            QImage img; if (!view) if (const QImage *cached=g_freeforms.object(fullKey)) img=*cached;
            if (img.isNull()) {
                img=QImage(pixels,OmaColor::PaintFormat); img.fill(Qt::transparent);
                prepared().render(img,toLocal*QTransform::fromTranslate(-area.x(),-area.y())*QTransform::fromScale(s,s));
                if (!view) g_freeforms.insert(fullKey,new QImage(img),std::max(1,int(img.sizeInBytes()/1024)));
            }
            brush=QBrush(img);
        }
        brush.setTransform(QTransform::fromScale(1/s,1/s)*QTransform::fromTranslate(area.x(),area.y())); return brush;
    }
    if (p.kind == Paint::Mesh) return meshBrush(painter, p, coverage.isEmpty()?bbox:coverage, scale, opt);
    Paint q = p;
    if (p.kind == Paint::Color) {
        // Press output keeps an imported paint's own CMYK: K=100 stays 0 0 0 1,
        // not a re-separation of its RGB preview.
        QColor source;
        q.color = opt.cmykOutput && !opt.colorData && opt.tintAmount <= 0 && PdfBlend::sourceCmyk(p, &source, opt.doc ? opt.doc->defsXml : QString()) ? source : workingColor(viewColor(tinted(p.inkColor(), opt), opt), opt);
        q.inkTint=1;
    }
    if (p.isGradient()) {
        // Component/ink passes must keep their original stop-to-plate mapping.
        if (!opt.mapPaint && !opt.cmykOutput && (opt.svgRendering || !opt.colorData)
            && !p.interpolation.isEmpty() && ((p.interpolation == QLatin1String("linearRGB")) == opt.svgRendering))
            q.stops = p.sampledStops();
        for (GradientStop &stop : q.stops) stop.color = workingColor(viewColor(tinted(stop.color, opt), opt), opt);
    }
    if (p.kind != Paint::Pattern || !opt.patterns) return q.brush(bbox);
    auto it = opt.patterns->constFind(p.ref);
    if (it == opt.patterns->constEnd()) return p.brush(bbox);
    if (p.patternTransform.isIdentity()) return patternBrush(painter, p.ref, it.value(), bbox, scale, opt);
    // The paint's own transform follows the def's; the tile is rasterised at the scale it will show at.
    PatternDef d = it.value();
    d.patternTransform = d.patternTransform * p.patternTransform;
    const qreal ps = std::sqrt(std::abs(p.patternTransform.determinant()));
    return patternBrush(painter, p.ref, d, bbox, scale * (ps > 1e-6 ? ps : 1), opt);
}

// Limit only this paint operation: text pieces and later appearance rows may
// use different paints and must not inherit a mesh texture's support clip.
void fillWithPaintTexture(Painter &painter,const QPainterPath &path,const Paint &paint,
                          const QRectF &paintBounds,qreal scale,const RenderOptions &opt,const QRectF &coverage={}) {
    const bool finite=paint.isMesh();
    if(finite){painter.save();clipMeshTexture(painter,paint,scale);}
    painter.fillPath(path,brushFor(painter,paint,paintBounds,scale,opt,finite?path.boundingRect():coverage));
    if(finite)painter.restore();
}

const ClipDef *clipDefFor(const RenderOptions &opt, const QString &ref, bool mask) {
    if (!opt.clips || ref.isEmpty()) return nullptr;
    auto it = opt.clips->constFind(ref);
    if (it == opt.clips->constEnd() || it->isMask != mask || !it->content) return nullptr;
    return &it.value();
}

// The space a clipPath/mask's content lives in: the user space the node
// establishes (so the node's own transform applies), plus the unit-box map
// when the def uses objectBoundingBox.
QTransform clipContentSpace(const Node *n, const ClipDef &d, const QTransform &world) {
    if (!d.objectBounds) return world;
    const QRectF bb = n->localPath().controlPointRect();
    return QTransform(bb.width(), 0, 0, bb.height(), bb.x(), bb.y()) * world;
}

void paintBody(Painter &p, const Node *n, const RenderOptions &opt, bool bare, bool local = false);
bool recordableOptions(const Painter &p, const RenderOptions &opt) {
    const bool sourceSvg = opt.svgRendering && opt.pdfComponentSpace == QLatin1String("rgb:0");
    return opt.drawingCache && !opt.outline && !opt.overprintPreview && (sourceSvg || (!opt.pdfRendering && !opt.colorData))
        && !opt.cmykOutput && !opt.mapPaint && !opt.mapColor && !opt.mapImage && !opt.drawImage
        && !opt.paintPhaseNode && !opt.overrides && opt.tintAmount <= 0 && !opt.stopAfter && !opt.stopFlag && !opt.replaceNode
        && !opt.rootOverride && opt.skipId.isEmpty() && (sourceSvg || opt.pdfComponentSpace.isEmpty()) && p.hasVectorRecording();
}
bool navigationPreview(const RenderOptions &opt) {
    // Modest drawings can retain exact device-pixel coverage on every gesture
    // frame. Reserve resampled navigation tiles for documents large enough to
    // need them; the estimate is precomputed once when the cache is reset.
    return (opt.pdfNavigation || opt.pdfDraft) && (!opt.doc
        || opt.drawingCache->estimatedBytes(opt.doc->root()) > 4*1024*1024);
}
bool stationary(const Node *n, const RenderOptions &opt) {
    return !opt.liveMoving || !opt.liveMoving->contains(n->id);
}
bool transformRoot(const Node *n, const RenderOptions &opt) {
    return opt.liveRoots.isEmpty() ? opt.pdfTransformRoots && opt.pdfTransformRoots->contains(n->id) : opt.liveRoots.contains(n->id);
}
// A layer under layerContent is written between optional-content marks,
// hidden or not: a vector export keeps hidden layers as hidden layers.
void renderChild(Painter &p, const Node *child, const RenderOptions &opt) {
    if (!opt.layerContent || child->type != NodeType::Layer) { SceneRenderer::renderNode(p, child, opt); return; }
    p.beginOptionalContent(child->name, child->visible, child->locked, child);
    if (child->visible) SceneRenderer::renderNode(p, child, opt);
    else { RenderOptions shown = opt; shown.forceVisible = child; SceneRenderer::renderNode(p, child, shown); }
    p.endOptionalContent();
}
void paintChildren(Painter &p, const Node *n, const RenderOptions &opt) {
    if(!opt.outline)if(const Node *mask=n->paintedClipMask()) {
        RenderOptions phase=opt;phase.paintPhaseNode=mask;phase.strokePhase=false;
        if(phase.stopAfter==mask)phase.stopAfter=nullptr;
        renderChild(p,mask,phase);
        renderChild(p,n->children.front().get(),opt);
        phase=opt;phase.paintPhaseNode=mask;phase.strokePhase=true;
        renderChild(p,mask,phase);return;
    }
    const int count = int(n->children.size());
    if (count < 128 || !recordableOptions(p, opt) || !opt.drawingCache->canBatch(n)) {
        for (const auto &child : n->children) renderChild(p, child.get(), opt);
        return;
    }
    const QSet<QString> moving = opt.liveMoving ? *opt.liveMoving : QSet<QString>();
    const QSet<QString> roots = opt.liveRoots.isEmpty() && opt.pdfTransformRoots
        ? QSet<QString>(opt.pdfTransformRoots->cbegin(),opt.pdfTransformRoots->cend()) : opt.liveRoots;
    const auto ranges = opt.drawingCache->batchRanges(n,moving,roots);
    for (const auto &[first,end] : ranges) {
        if (end-first < 8) {
            SceneRenderer::renderNode(p, n->children[first].get(), opt); continue;
        }
        QTransform delta;
        const auto *drawing = opt.drawingCache->find(n, first, end, &delta);
        if (!drawing) {
            const QRectF bounds=opt.drawingCache->batchBounds(n,first,end);
            // Do not build commands for off-screen batches. A later pan will
            // record them when visible; the bounds include strokes/effects.
            if (opt.cullToClip && !p.transform().mapRect(bounds).intersects(p.clipBounds().adjusted(-2,-2,2,2))) {
                continue;
            }
            auto recording = opt; recording.drawingCache = nullptr; recording.audit = nullptr;
            auto made = p.recordDrawing(bounds.adjusted(-1,-1,1,1), [&](Painter &q) {
                for (int i=first; i<end; ++i) SceneRenderer::renderNode(q, n->children[i].get(), recording);
            });
            opt.drawingCache->insert(n, std::move(made), first, end);
            drawing = opt.drawingCache->find(n, first, end);
        }
        p.save(); p.setTransform(delta, true);
        const bool drawn = drawing && p.drawDrawing(*drawing, navigationPreview(opt), opt.instance);
        p.restore();
        if (!drawn)
            for (int i=first; i<end; ++i) SceneRenderer::renderNode(p, n->children[i].get(), opt);
    }
}

// The resolution an offscreen effect/clip/mask layer is made at, as a factor
// of the device resolution. A layer covers what is visible plus the effects'
// reach outside it (Effects::padding: six sigma of every blur, plus shadow
// offsets), and that reach grows with the magnification: a 200-unit blur at
// 1600% reaches ~9600 device pixels past each edge, a 6 GB float layer.
// Trimming the reach would drop real contributions and darken the blur at the
// viewport edges, so a layer over the pixel budget keeps its whole extent and
// is made at a reduced resolution instead, its effects run at that same
// reduced scale, and it is magnified when composited. Blurs, shadows and glows
// are low-frequency, which is why they survive this; sharp artwork in the
// same layer softens by the factor. A layer within budget keeps factor 1 and
// is unchanged. The viewport's budget is the largest texture the
// GPU path takes (16 MP, 128 MiB of half float), so the canvas does not drop
// to the CPU because an effect is large; exports take 64 MP (1 GiB of float
// per layer: a whole A4 page at 600 dpi) and warn when they have to reduce.
constexpr qint64 ViewportLayerPixels = 16ll * 1024 * 1024, ExportLayerPixels = 64ll * 1024 * 1024;
constexpr int ViewportLayerSide = 16384, ExportLayerSide = 32767;
qreal layerResolution(const QRectF &box, qreal dpr, const RenderOptions &opt, bool preciseComponents = false) {
    const bool viewport = opt.approximateTextures;
    const qint64 maxPixels = preciseComponents ? 8ll*1024*1024 : viewport ? ViewportLayerPixels : ExportLayerPixels;
    const qreal maxSide = viewport ? ViewportLayerSide : ExportLayerSide;
    const qreal w = box.width() * dpr, h = box.height() * dpr;
    auto fits = [&](qreal f) {
        const qreal pw = std::ceil(w * f), ph = std::ceil(h * f);
        return pw <= maxSide && ph <= maxSide && pw * ph <= qreal(maxPixels);
    };
    if (fits(1)) return 1;
    qreal f = std::min({std::sqrt(qreal(maxPixels) / (w * h)), (maxSide - 1) / w, (maxSide - 1) / h});
    for (int i = 0; i < 64 && !fits(f); ++i) f *= 0.995;  // ceil() can add a row and a column
    if (opt.audit) opt.audit->cpu(QStringLiteral("Offscreen layer over the %1 MP budget drawn at %2% resolution")
                                  .arg(maxPixels >> 20).arg(qRound(f * 100)));
    if (!viewport) qWarning("OmaVector: an offscreen layer of %.0f x %.0f pixels exceeds the %lld MP export budget; rendered at %.0f%% resolution",
                            w, h, maxPixels >> 20, f * 100);
    return f;
}
QSize layerPixels(const QRectF &box, qreal dpr, qreal factor) {
    return QSize(std::max(1, int(std::ceil(std::nextafter(box.width() * dpr * factor, 0.0)))), std::max(1, int(std::ceil(std::nextafter(box.height() * dpr * factor, 0.0)))));
}
// Draws a finished layer made by layerResolution() over its device box.
void compositeLayer(Painter &p, const QRectF &box, qreal factor, const PaintSurface &layer) {
    if (factor >= 1) { p.setTransform(QTransform()); p.drawSurface(QPointF(box.topLeft()), layer); return; }
    p.setTransform(QTransform::fromScale(1 / factor, 1 / factor) * QTransform::fromTranslate(box.x(), box.y()));
    p.drawSurface(QPointF(), layer);
}

// How far outside the clip a cut layer keeps artwork for its effects. A
// halftone dot takes its colour from the centre of its cell, which can lie
// beyond the cut: those layers keep everything the effects read.
qreal layerMargin(const QList<Effect> &fx) {
    for (const Effect &e : fx) if (e.enabled && e.type == QLatin1String("halftone")) return Effects::reach(fx);
    return Effects::padding(fx);
}
// Where a layer over `box` starts from the origin of the space `world` maps, in the layer's own pixels.
QPointF layerOrigin(const QRectF &box, const QTransform &world, qreal pixelsPerUnit) { return (box.topLeft() - world.map(QPointF())) * pixelsPerUnit; }

// One row of the stack with its own effects: without a raster effect it
// paints straight through (its blend applied); with one, into a layer of
// its own that the effects work on before it is composited.
// Native effect pixels do not change while the view moves. Keep their
// isolated result in the canvas's bounded CPU cache, leaving opacity and
// blend to the actual destination. Source-component passes and instances
// retain their own rendering context and never enter this cache.
bool cpuEffectCache(const Painter &p, const Node *n, const RenderOptions &opt) {
    // During a drag only nodes outside every dragged subtree, and not
    // containing one, keep their layers; the canvas drops the others.
    const bool gesture = opt.liveGeneration || (opt.liveMoving && !opt.liveMoving->isEmpty());
    bool stationary = gesture && opt.liveMoving && !opt.liveRoots.isEmpty() && !opt.liveMoving->contains(n->id);
    for (const Node *a = stationary ? n : nullptr; a && stationary; a = a->parent) stationary = !opt.liveRoots.contains(a->id);
    return !p.hasGpuSurfaces() && opt.pdfPreview && opt.approximateTextures
        && n->document() && n->document() == opt.doc && (!opt.pdfDraft || stationary) && !opt.audit
        && !opt.pdfRendering && !opt.svgRendering && !opt.colorData && !opt.cmykOutput
        && !opt.overprintPreview && !opt.pdfGpuBackdrop && !p.pageBlend.active()
        && !opt.rootOverride && opt.skipId.isEmpty() && (!gesture || stationary) && !opt.instance
        && !opt.mapPaint && !opt.mapColor && !opt.mapImage && !opt.drawImage
        && !opt.replaceNode && !opt.overrides && !opt.tint.isValid()
        && !opt.stopAfter && !opt.stopFlag && !opt.paintPhaseNode && !opt.sourceGroups
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_CPU_EFFECT_CACHE")
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_VECTOR_CACHE");
}

bool gpuEffectCache(const Painter &p, const Node *n, const RenderOptions &opt) {
    const bool gesture = opt.liveGeneration || (opt.liveMoving && !opt.liveMoving->isEmpty());
    bool stationary = gesture && opt.liveMoving && !opt.liveRoots.isEmpty() && !opt.liveMoving->contains(n->id);
    for (const Node *a = stationary ? n : nullptr; a && stationary; a = a->parent) stationary = !opt.liveRoots.contains(a->id);
    return p.hasGpuSurfaces() && opt.pdfPreview && opt.approximateTextures && !opt.insideCachedLayer
        && n && n->document() && n->document() == opt.doc && (!opt.pdfDraft || stationary) && !opt.audit
        && !opt.pdfRendering && !opt.svgRendering && !opt.colorData && !opt.cmykOutput
        && !opt.overprintPreview && !opt.pdfGpuBackdrop && !p.pageBlend.active()
        && !opt.rootOverride && opt.skipId.isEmpty() && (!gesture || stationary) && !opt.instance
        && !opt.mapPaint && !opt.mapColor && !opt.mapImage && !opt.drawImage
        && !opt.replaceNode && !opt.overrides && !opt.tint.isValid()
        && !opt.stopAfter && !opt.stopFlag && !opt.paintPhaseNode && !opt.sourceGroups
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_LAYER_CACHE")
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_VECTOR_CACHE");
}

// `n` and `item` (the row's place among the node's painted rows) let the CPU
// and GPU caches keep the row's finished layer while the view moves.
void paintItem(Painter &p, const QList<Effect> &fx, const QString &blend, const QRectF &localBounds, const RenderOptions &opt, const std::function<void(Painter &)> &paint,
               const Node *n = nullptr, int item = -1) {
    if (!Effects::anyRaster(fx)) {
        p.save();
        if (!blend.isEmpty()) p.setBlend(SceneRenderer::blendMode(blend));
        paint(p);
        p.restore();
        return;
    }
    const QTransform world = p.transform();
    const qreal dpr = p.devicePixelRatio();
    const qreal worldScale = std::max(std::hypot(world.m11(), world.m12()), std::hypot(world.m21(), world.m22()));
    const qreal pad = layerMargin(fx) * worldScale;
    const QRectF avail = p.clipBounds().adjusted(-pad, -pad, pad, pad);
    const QRectF itemLocal = Effects::grownBounds(localBounds, fx);
    const QRectF box = SceneRenderer::pixelAlignedBounds(world.mapRect(itemLocal).adjusted(-2, -2, 2, 2).intersected(avail), dpr);
    if (box.isEmpty()) return;
    const bool cpuCached = n && item >= 0 && cpuEffectCache(p, n, opt);
    const bool gpuCached = !cpuCached && n && item >= 0 && !opt.liveGeneration && gpuEffectCache(p, n, opt);
    const QString context = cpuCached ? QStringLiteral("item%1").arg(item)
                          : gpuCached ? QStringLiteral("item:%1:%2").arg(opt.pdfComponentSpace).arg(item) : QString();
    if (cpuCached || gpuCached) {
        p.save();
        if (!blend.isEmpty()) p.setBlend(SceneRenderer::blendMode(blend));
        const bool reused = gpuCached ? opt.pdfPreview->drawGpuItem(p, n, opt, context, world)
                                      : opt.pdfPreview->drawCpuItem(p, n, opt, context, world);
        p.restore();
        if (reused) return;
    }
    const qreal factor = layerResolution(box, dpr, opt, p.preciseComponents);
    auto layer = p.makeSurface(layerPixels(box, dpr, factor), dpr);
    {
        std::unique_ptr<Painter> lp = layer->painter();
        lp->setTransform(QTransform::fromTranslate(-box.x(), -box.y()) * QTransform::fromScale(factor, factor));
        lp->setTransform(world, true);
        paint(*lp);
    }
    for (const Effect &e : fx) if (e.enabled && Effects::isRaster(e.type)) applyEffect(*layer, e, worldScale * dpr * factor, opt, layerOrigin(box, world, dpr * factor));
    if (cpuCached && factor >= 1)
        if (const auto *image = layer->rasterImage())
            opt.pdfPreview->keepCpuItem(p, n, *image, box, context, world, itemLocal);
    if (gpuCached && factor >= 1)
        opt.pdfPreview->keepGpuItem(p, n, *layer, box, context, world, itemLocal);
    p.save();
    if (!blend.isEmpty()) p.setBlend(SceneRenderer::blendMode(blend));
    compositeLayer(p, box, factor, *layer);
    p.restore();
}

// Clip and mask go through an offscreen layer: QPainter's clip is aliased,
// a luminance mask has no pen equivalent, and group opacity/blend must
// apply to the composited result rather than to each child.
// The identity of a layer's content and where it sits: the node, its exact
// world transform, the device box and the state that changes its pixels. Two
// frames of one gesture agree on all of it for anything not being dragged.
quint64 layerCacheKey(const Node *n, const RenderOptions &opt, const QTransform &world, const QRectF &box) {
    if (opt.pdfGpuBackdrop || !opt.liveGeneration || !opt.liveMoving || opt.liveMoving->contains(n->id)) return 0;
    QByteArray bytes;
    QDataStream stream(&bytes, QIODevice::WriteOnly);
    stream << opt.liveGeneration << Brushes::cacheGeneration() << quint64(quintptr(n)) << n->id
           << world.m11() << world.m12() << world.m21() << world.m22() << world.dx() << world.dy()
           << box.x() << box.y() << box.width() << box.height()
           << opt.outline << opt.colorData << opt.cmykOutput << opt.tintAmount << opt.tint.rgba()
           << opt.pdfComponentSpace // CMY and K planes must never share opacity/effect pixels.
           << quint64(quintptr(opt.overrides)) << quint64(quintptr(opt.rootOverride)) << opt.skipId
           << quint64(quintptr(opt.paintPhaseNode)) << opt.strokePhase;
    return qHashBits(bytes.constData(), bytes.size(), 0x9e3779b9);
}

// Explicit PDF flags win. Otherwise SVG layers isolate, while native groups
// and symbol instances retain the backdrop needed by their blended children.
std::pair<bool, bool> sourceGroupFlags(const Node *n, const RenderOptions &opt) {
    const bool isolated = n->extraAttrs.value(QStringLiteral("isolation")) == QLatin1String("isolate")
        || PdfBlend::sourceSvgContext(n, opt, opt.pdfGpuBackdrop ? opt.pdfGpuSvgContext : opt.sourceSvgContext);
    const QString encoded = n->extraAttrs.value(QStringLiteral("omavector:pdf-group"),
        n->extraAttrs.value(QStringLiteral("omavector:pdf-context")));
    if (encoded.isEmpty() || encoded.size() > 4096) return {isolated, false};
    const auto meta = QJsonDocument::fromJson(QByteArray::fromBase64(encoded.toLatin1())).object();
    if (meta.isEmpty()) return {isolated, false};
    return {meta.value(QStringLiteral("isolated")).toBool(), meta.value(QStringLiteral("knockout")).toBool()};
}

void paintLayered(Painter &p, const Node *n, const RenderOptions &opt, const ClipDef *clip, const ClipDef *mask) {
    QScopedValueRollback<Painter::PageBlend> blendScope(p.pageBlend);
    if(const int transfer=svgTransfer(n,opt)) { p.pageBlend={}; p.pageBlend.srgbTransfer=transfer; }
    const QTransform world = QTransform(n->transform) * p.transform();
    const auto svgFilter = SvgFilters::forNode(n);
    if (opt.sourceGroups) { const auto flags = sourceGroupFlags(n, opt); p.setGroupFlags(flags.first, flags.second); }
    // The filter's region bounds its output, not SourceGraphic. Keep input
    // outside that region available for offsets, tiles and other primitives.
    const QRectF local = svgFilter.active() ? visualLocalBounds(n).united(uncachedVisualBounds(n)) : visualLocalBounds(n);
    if (!local.isValid()) return;
    // This must precede all isolated-layer and gesture-cache shortcuts. A
    // native group's result depends on the pixels already in this destination.
    // Only internally blended children need a seeded backdrop. Normal
    // children retain the ordinary isolated-layer path and its full blend set.
    // Plain clipping groups must reach the in-place clip below.
    if (opt.pdfGpuBackdrop && !opt.pdfGpuAlphaOnly
        && ((n->isContainer() && !n->isCompound()) || n->type == NodeType::Use)
        && !sourceGroupFlags(n, opt).first && !PdfBlend::gpuNormalChildren(n,opt)
        && (n->style.opacity<1 || !n->style.blend.isEmpty())) {
        const auto blend = n->style.blend == QLatin1String("multiply") ? Painter::RgbGroupBlend::Multiply
            : n->style.blend == QLatin1String("screen") ? Painter::RgbGroupBlend::Screen : Painter::RgbGroupBlend::Normal;
        if (p.drawRgbBackdropGroup(world.mapRect(local).adjusted(-2,-2,2,2).intersected(p.clipBounds()),
                n->style.opacity, blend, [&](Painter &q, Painter::ComponentPass pass) {
            auto sub = opt;
            sub.pdfGpuAlphaOnly = pass == Painter::ComponentPass::ContributionAlpha;
            sub.pdfPreview = nullptr; sub.drawingCache = nullptr;
            sub.pdfTransformRoots = nullptr; sub.liveGeneration = 0;
            paintBody(q, n, sub, true);
        })) return;
        // Returning to ordinary isolation would silently change the artwork.
        throw RgbBackdropUnavailable("Native RGB backdrop composition is unavailable");
    }
    // A plain clip needs no layer on an engine that clips with antialiased
    // edges: clip in place and paint. The layer exists because QPainter's own
    // clip is aliased, and because opacity, blend, masks and raster effects
    // apply to the composited result. Every scene-graph layer costs a render
    // pass, and clipped artwork is common, so this is worth the branch.
    const bool meshClip = clip && !mask && !opt.outline && !opt.overrides && !opt.pdfGpuBackdrop
        && p.hasGpuSurfaces() && opaquePdfMeshGroup(n);
    const bool ungrouped = opt.sourceGroups && !sourceGroupFlags(n, opt).first && !sourceGroupFlags(n, opt).second;
    if (!meshClip && clip && !mask && (ungrouped || n->extraAttrs.value(QStringLiteral("isolation")) != QLatin1String("isolate")) && n->style.opacity >= 1 && n->style.blend.isEmpty()
        && !p.pageBlend.active() && (opt.outline || (!Effects::anyRaster(n->style.effects) && !svgFilter.active())) && p.hasAntialiasedClip()) {
        p.save();
        const QTransform before = p.transform();
        p.setTransform(clipContentSpace(n, *clip, world), false);
        p.clipPath(clip->unitedPath());
        p.setTransform(before, false);
        paintBody(p, n, opt, false);
        p.restore();
        return;
    }
    const qreal dpr = p.devicePixelRatio();
    // Raster effects read pixels beyond the visible part, so the layer keeps
    // that much margin outside the device as well.
    const qreal worldScale = std::max(std::hypot(world.m11(), world.m12()), std::hypot(world.m21(), world.m22()));
    const bool fx = !opt.outline && (Effects::anyRaster(n->style.effects) || svgFilter.active());
    const bool cpuEffects = fx && cpuEffectCache(p, n, opt);
    if (cpuEffects) {
        p.save();
        if (n->style.opacity < 1) p.setOpacity(p.opacity() * n->style.opacity);
        if (!n->style.blend.isEmpty()) p.setBlend(SceneRenderer::blendMode(n->style.blend));
        const bool reused = opt.pdfPreview->drawCpuLayer(p,n,opt,"effect");
        p.restore();
        if (reused) return;
    }
    bool movingContent = !opt.liveGeneration;
    if(opt.pdfTransformRoots)for(const Node *a=n;a;a=a->parent)
        if(opt.pdfTransformRoots->contains(a->id)){movingContent=true;break;}
    const bool transformedLayer=!opt.paintPhaseNode && !opt.pdfGpuBackdrop && movingContent && p.hasGpuSurfaces() && opt.pdfPreview && opt.pdfTransformRoots;
    const bool navGpuLayer = !transformedLayer && !opt.liveGeneration
        && (fx || mask || svgFilter.active() || n->isContainer() || n->type == NodeType::Use)
        && gpuEffectCache(p, n, opt);
    const bool useGpuCache = transformedLayer || navGpuLayer;
    const QString layerContext=(transformedLayer ? QStringLiteral("layer:") : QStringLiteral("nav:"))+opt.pdfComponentSpace;
    if(useGpuCache){
        p.save();if(n->style.opacity<1)p.setOpacity(p.opacity()*n->style.opacity);
        if(!n->style.blend.isEmpty())p.setBlend(SceneRenderer::blendMode(n->style.blend));
        const bool reused=opt.pdfPreview->drawGpu(p,n,opt,layerContext);p.restore();if(reused)return;
    }
    if (!meshClip && !mask && !fx && movingContent && !useGpuCache && p.drawIsolated(world.mapRect(local).adjusted(-2,-2,2,2).intersected(p.clipBounds()), n->style.opacity,SceneRenderer::blendMode(n->style.blend),[&](Painter &q) {
        if (clip) { const auto before=q.transform(); q.setTransform(clipContentSpace(n,*clip,world)); q.clipPath(clip->unitedPath()); q.setTransform(before); }
        paintBody(q,n,opt,true);
    })) return;
    if (mask && !fx && movingContent && !useGpuCache && mask->content) {
        Painter::SoftMask soft;
        soft.alpha = mask->alphaMask; soft.backdrop = mask->luminosityBackdrop; soft.transfer = mask->maskTransfer;
        if (mask->pdfLuminosity) soft.weights = {.30f, .59f, .11f};
        // The mask region (maskUnits + x/y/width/height): nothing shows outside it.
        const QRectF region = mask->regionRect(n->localPath().controlPointRect());
        if(opt.doc)if(const auto boundary=PdfMaskForm::boundary(*opt.doc,*mask)) {
            soft.formBounds=boundary.box;
            soft.formTransform=boundary.matrix*mask->content->transform*clipContentSpace(n,*mask,world);
            soft.formContent=[&,boundary](Painter &q) {
                // The outer PDF mask form already supplies this boundary
                // group's isolation. Rendering a second group changes edge
                // coverage in some consumers, even with identical clips.
                q.setTransform(boundary.node->transform*mask->content->transform*clipContentSpace(n,*mask,world)*soft.formTransform.inverted());
                RenderOptions sub=opt;sub.skipId.clear();sub.colorData=true;sub.svgRendering=false;
                for(const auto &child:boundary.node->children)SceneRenderer::renderNode(q,child.get(),sub);
            };
        }
        if (p.drawMasked(soft, [&](Painter &q) {
                q.setTransform(world); q.clipRect(region);
                q.setTransform(QTransform(mask->content->transform) * clipContentSpace(n, *mask, world));
                RenderOptions sub = opt; sub.skipId.clear(); sub.colorData = true; sub.svgRendering = false;
                for (const auto &c : mask->content->children) SceneRenderer::renderNode(q, c.get(), sub);
            }, n->style.opacity, SceneRenderer::blendMode(n->style.blend), [&](Painter &q) {
                const auto before = q.transform();
                q.setTransform(world); q.clipRect(region);
                if (clip) { q.setTransform(clipContentSpace(n, *clip, world)); q.clipPath(clip->unitedPath()); }
                q.setTransform(before);
                paintBody(q, n, opt, true);
            })) return;
    }
    const qreal pad = svgFilter.active() ? std::max(local.width(), local.height()) * worldScale
        : fx ? layerMargin(n->style.effects) * worldScale : 0;
    const QRectF avail = p.clipBounds().adjusted(-pad, -pad, pad, pad);
    QRectF wanted = world.mapRect(local);
    QRectF coveredLocal = local;
    if (clip) {
        // Only the clipped part can show, so the layer need be no bigger.
        const QPainterPath cp = clipContentSpace(n, *clip, world).map(clip->unitedPath());
        const QRectF clipBox = cp.controlPointRect().adjusted(-pad, -pad, pad, pad);
        wanted = wanted.intersected(clipBox);
        if (world.isInvertible()) coveredLocal = local.intersected(world.inverted().mapRect(clipBox));
    }
    const QRectF fullWanted = wanted.adjusted(-2, -2, 2, 2);
    const QRectF box = SceneRenderer::pixelAlignedBounds(fullWanted.intersected(avail), dpr);
    if (box.isEmpty()) return;
    // Over the pixel budget the layer is made at reduced resolution; the
    // gesture cache and the PDF preview keep full-resolution layers only.
    const qreal factor = layerResolution(box, dpr, opt, p.preciseComponents);
    if (opt.pdfGpuBackdrop && factor < 1)
        throw RgbBackdropUnavailable("Native RGB group exceeds the full-resolution layer budget");
    const QSize pix = layerPixels(box, dpr, factor);
    const QTransform toLayer = QTransform::fromTranslate(-box.x(), -box.y()) * QTransform::fromScale(factor, factor);

    // Nothing in this subtree has moved or changed since the gesture began, so
    // draw the layer recorded then instead of recording it again. Opacity and
    // blend still apply on the way out, exactly as below.
    const quint64 cacheKey = factor < 1 ? 0 : layerCacheKey(n, opt, world, box);
    if (cacheKey) {
        p.save();
        p.setTransform(QTransform());
        if (n->style.opacity < 1) p.setOpacity(p.opacity() * n->style.opacity);
        if (!n->style.blend.isEmpty()) p.setBlend(SceneRenderer::blendMode(n->style.blend));
        const bool drawn = p.drawCachedLayer(cacheKey);
        p.restore();
        if (drawn) return;
    }
    auto layer = p.makeSurface(pix, dpr);
    {
        std::unique_ptr<Painter> lp = layer->painter();
        lp->setTransform(toLayer);
        lp->setTransform(p.transform(), true);
        if (navGpuLayer) {
            RenderOptions sub = opt;
            sub.insideCachedLayer = true;
            paintBody(*lp, n, sub, true);
        } else {
            paintBody(*lp, n, opt, true);
        }
    }
    // Raster effects, in order, at the resolution this paint is happening at.
    if (fx) { for (const Effect &e : n->style.effects) if (e.enabled && Effects::isRaster(e.type)) applyEffect(*layer, e, worldScale * dpr * factor, opt, layerOrigin(box, world, dpr * factor)); }
    if (svgFilter.active()) {
        const bool transfer = !opt.svgRendering && !opt.colorData && !opt.cmykOutput;
        if (transfer) layer->transferSrgb(false);
        layer->applySvgFilter(svgFilter, world * toLayer * QTransform::fromScale(dpr, dpr));
        if (transfer) layer->transferSrgb(true);
    }

    // Coverage: the clip's fill area, then multiplied by the mask's
    // luminance. Both images are premultiplied, so a coverage pixel is
    // (a, a, a, a) and a mask pixel's channels already carry its alpha.
    // When there is neither a clip nor a mask at full resolution, the
    // pixel-aligned coverage surface would be uniformly opaque white (a no-op).
    if (clip || mask || factor < 1) {
        auto cover = p.makeSurface(pix, dpr);
        {
            std::unique_ptr<Painter> cp = cover->painter();
            cp->setAntialias(true);
            cp->setTransform(toLayer);
            if (clip) {
                cp->setTransform(clipContentSpace(n, *clip, world), true);
                cp->fillPath(clip->unitedPath(), QBrush(Qt::white));
            } else {
                cp->fillRect(QRectF(box), QBrush(Qt::white));
            }
        }
        if (mask) {
            auto m = p.makeSurface(pix, dpr, true);
            const bool sourceMask=mask->extraAttrs.contains("omavector:pdf-mask");
            if(sourceMask){
                const auto transform=clipContentSpace(n,*mask,world)*toLayer;
                const bool gpu=PdfBlend::paintGpuMask(*m,*mask,opt,transform);
                if(opt.pdfPreview)opt.pdfPreview->recordMask(gpu);
                if (!gpu) {
                    QImage alpha=PdfBlend::maskCoverage(*mask,opt,transform*QTransform::fromScale(dpr,dpr),pix);alpha.setDevicePixelRatio(dpr);
                    auto mp=m->painter();mp->drawImage(QPointF(),alpha);
                }
            } else {
            {
                std::unique_ptr<Painter> mp = m->painter();
                mp->setAntialias(true);
                mp->setTransform(toLayer);
                mp->setTransform(QTransform(mask->content->transform) * clipContentSpace(n, *mask, world), true);
                RenderOptions sub = opt;
                sub.skipId.clear(); sub.colorData = true; sub.svgRendering = false;
                for (const auto &c : mask->content->children) SceneRenderer::renderNode(*mp, c.get(), sub);
            }
            const std::array<float, 4> weights = mask->alphaMask ? std::array<float, 4>{0,0,0,1}
                : mask->pdfLuminosity ? std::array<float, 4>{.30f,.59f,.11f,0} : std::array<float, 4>{.2125f,.7154f,.0721f,0};
            m->maskToAlpha(weights, float(mask->luminosityBackdrop), mask->maskTransfer);
            }
            {
                auto mp = m->painter();
                // The mask region (maskUnits + x/y/width/height): nothing shows outside it.
                const QRectF bb = n->localPath().controlPointRect();
                const QRectF region = mask->regionRect(bb);
                mp->setTransform(toLayer);
                mp->setTransform(world, true);
                mp->setBlend(QPainter::CompositionMode_Clear);
                QPainterPath outside; outside.addRect(world.inverted().mapRect(QRectF(box).adjusted(-4, -4, 4, 4)));
                QPainterPath inside; inside.addRect(region);
                mp->fillPath(outside.subtracted(inside), QBrush(Qt::black));
            }
            auto cp = cover->painter();
            cp->setBlend(QPainter::CompositionMode_DestinationIn);
            cp->setSmoothImages(false);
            cp->drawSurface(QPointF(), *m);
        }
        {
            std::unique_ptr<Painter> lp = layer->painter();
            lp->setBlend(QPainter::CompositionMode_DestinationIn);
            lp->setSmoothImages(false);
            lp->drawSurface(QPointF(), *cover);
        }
    }

    // Keep the finished layer — effects, clip and mask included — for the rest
    // of the gesture. Opacity and blend are applied on the way out, not baked
    // in, so they stay the caller's to change.
    if (cpuEffects && factor >= 1)
        if (const auto *image = layer->rasterImage()) opt.pdfPreview->keepCpuLayer(p,n,*image,box,"effect");
    if (cacheKey) p.cacheLayer(cacheKey, *layer, QPointF(box.topLeft()));
    if (useGpuCache && factor >= 1 && (!svgFilter.active() || avail.contains(fullWanted)))
        opt.pdfPreview->keepGpu(p, n, *layer, box, layerContext, nullptr, 1, nullptr, navGpuLayer ? &coveredLocal : nullptr);
    p.save();
    if (n->style.opacity < 1) p.setOpacity(p.opacity() * n->style.opacity);
    if (!n->style.blend.isEmpty()) p.setBlend(SceneRenderer::blendMode(n->style.blend));
    compositeLayer(p, box, factor, *layer);
    p.restore();
}

} // namespace

QRectF SceneRenderer::pixelAlignedBounds(const QRectF &bounds, qreal dpr) {
    if (!(dpr > 0) || !std::isfinite(dpr) || !bounds.isValid()) return {};
    const auto scaled = QTransform::fromScale(dpr, dpr).mapRect(bounds);
    for (qreal edge : {scaled.left(), scaled.top(), scaled.right(), scaled.bottom()})
        if (!std::isfinite(edge) || std::abs(edge) > std::numeric_limits<int>::max() - 1.0) return {};
    const auto pixels = scaled.toAlignedRect();
    return QRectF(pixels.x()/dpr, pixels.y()/dpr, pixels.width()/dpr, pixels.height()/dpr);
}
qreal SceneRenderer::layerResolution(const QRectF &box, qreal dpr, const RenderOptions &opt, bool preciseComponents) { return ::layerResolution(box, dpr, opt, preciseComponents); }
QSize SceneRenderer::layerPixels(const QRectF &box, qreal dpr, qreal factor) { return ::layerPixels(box, dpr, factor); }
void SceneRenderer::compositeLayer(Painter &p, const QRectF &box, qreal factor, const PaintSurface &layer) { ::compositeLayer(p, box, factor, layer); }

QPainter::CompositionMode SceneRenderer::blendMode(const QString &css) {
    if (css == QLatin1String("multiply")) return QPainter::CompositionMode_Multiply;
    if (css == QLatin1String("screen")) return QPainter::CompositionMode_Screen;
    if (css == QLatin1String("overlay")) return QPainter::CompositionMode_Overlay;
    if (css == QLatin1String("darken")) return QPainter::CompositionMode_Darken;
    if (css == QLatin1String("lighten")) return QPainter::CompositionMode_Lighten;
    if (css == QLatin1String("color-dodge")) return QPainter::CompositionMode_ColorDodge;
    if (css == QLatin1String("color-burn")) return QPainter::CompositionMode_ColorBurn;
    if (css == QLatin1String("hard-light")) return QPainter::CompositionMode_HardLight;
    if (css == QLatin1String("soft-light")) return QPainter::CompositionMode_SoftLight;
    if (css == QLatin1String("difference")) return QPainter::CompositionMode_Difference;
    if (css == QLatin1String("exclusion")) return QPainter::CompositionMode_Exclusion;
    if (css == QLatin1String("hue")) return BlendCarrier::Hue;
    if (css == QLatin1String("saturation")) return BlendCarrier::Saturation;
    if (css == QLatin1String("color")) return BlendCarrier::Color;
    if (css == QLatin1String("luminosity")) return BlendCarrier::Luminosity;
    return QPainter::CompositionMode_SourceOver;
}

const QImage &SceneRenderer::imageFor(const QString &href, const QString &baseDir, const QString &workingSpace) {
    synchronizeCaches();
    const QString key = workingSpace + QLatin1Char('|') + baseDir + QLatin1Char('|') + href;
    if (auto *hit = g_images.object(key)) return *hit;
    QImage img; QString error; bool prepared=false;
    if(!g_preparingImages){QMutexLocker lock(&g_preparedMutex);if(const auto *hit=g_prepared.object(key)){img=hit->image;error=hit->error;prepared=true;}}
    if(prepared) {} // already decoded and transformed on the import thread
    else if(!workingSpace.isEmpty()) img=imageFor(href,baseDir,{});
    else if (href.startsWith(QLatin1String("data:"))) {
        const int comma = href.indexOf(QLatin1Char(','));
        if (comma > 0) {
            const QByteArray payload = href.mid(comma + 1).toLatin1();
            img.loadFromData(href.left(comma).contains(QLatin1String(";base64")) ? QByteArray::fromBase64(payload) : QByteArray::fromPercentEncoding(payload));
        }
    } else {
        QString path = href;
        if (QUrl(path).isLocalFile()) path = QUrl(path).toLocalFile();
        else path = QUrl::fromPercentEncoding(path.toUtf8());
        if (QDir::isRelativePath(path) && !baseDir.isEmpty()) path = QDir(baseDir).filePath(path);
        QImageReader r(path);
        r.setAutoTransform(true);
        img = r.read();
    }
    if (!prepared && !workingSpace.isEmpty() && !img.isNull()) {
        try { img = OmaColor::toPaintFormat(OmaColor::importImage(img, workingSpace)); }
        catch (const std::exception &e) { error = QString::fromUtf8(e.what()); img = {}; }
    }
    const qsizetype cost = img.sizeInBytes() + key.size() * qsizetype(sizeof(QChar));
    const QString errorKey = QString::fromLatin1(RenderHash::sha256(key.toUtf8()).toHex());
    g_imageErrors.insert(errorKey, new QString(error), 1 + error.size() * int(sizeof(QChar)) / 1024);
    // Keep a single unusually large source alive for the caller without making
    // it evict every ordinary image or returning a rejected QCache allocation.
    const qsizetype kib = std::max<qsizetype>(1, (cost + 1023) / 1024);
    if (kib > g_images.maxCost()) { g_oversizeImage = img; return g_oversizeImage; }
    auto *entry = new QImage(img);
    g_images.insert(key, entry, int(kib));
    return *entry;
}

QImage SceneRenderer::reducedImage(const QImage &img, const QRectF &dest, const Painter &p, bool keep) {
    if (img.isNull() || dest.isEmpty() || !p.smoothImages()) return img;
    const QTransform world = p.transform();
    const qreal dpr = p.devicePixelRatio();
    // Device pixels along each of the image's own axes.
    const qreal across = std::hypot(world.m11(), world.m12()) * dpr * dest.width();
    const qreal down = std::hypot(world.m21(), world.m22()) * dpr * dest.height();
    if (!std::isfinite(across) || !std::isfinite(down) || across <= 0 || down <= 0) return img;
    // The axis shrunk least decides. Bilinear sampling shrinking up to 2x
    // still averages every texel (exactly 2x is a 2x2 box), and many images
    // are made at twice the pixels they cover (brush rasters, HiDPI art):
    // keep those as they are. Beyond 4x, average down to the level that
    // still has 2-4 texels per device pixel; drawing a level at about 1:1
    // would blur it by sampling half a texel off the grid.
    const qreal shrink = std::min(img.width() / across, img.height() / down);
    if (!(shrink >= 4)) return img;
    const int level = std::min(24, int(std::floor(std::log2(shrink))) - 1);
    const QPair<qint64, int> key(img.cacheKey(), level);
    if (keep) if (const auto *hit = g_reduced.object(key)) return *hit;
    // Qt's smooth scaling averages premultiplied texels over each target
    // pixel's area and keeps the format and colour space.
    const QSize size(std::max(1, qRound(std::ldexp(qreal(img.width()), -level))),
                     std::max(1, qRound(std::ldexp(qreal(img.height()), -level))));
    QImage reduced = img.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    if (reduced.isNull()) return img;
    if (keep) g_reduced.insert(key, new QImage(reduced), std::max<int>(1, int((reduced.sizeInBytes() + 1023) / 1024)));
    return reduced;
}

QString SceneRenderer::imageColorError(const QString &href, const QString &baseDir, const QString &workingSpace) {
    synchronizeCaches();
    const QString key = workingSpace + QLatin1Char('|') + baseDir + QLatin1Char('|') + href;
    const QString errorKey = QString::fromLatin1(RenderHash::sha256(key.toUtf8()).toHex());
    if (auto *hit = g_imageErrors.object(errorKey)) return *hit;
    // Diagnostics have their own eviction order. A cached null image alone
    // cannot tell us whether decoding or its colour transform failed.
    g_images.remove(key);
    imageFor(href, baseDir, workingSpace);
    if (auto *hit = g_imageErrors.object(errorKey)) return *hit;
    return {};
}

void SceneRenderer::clearImageCache() {
    {QMutexLocker lock(&g_preparedMutex);g_prepared.clear();++g_imageGeneration;++g_tileGeneration;}
    synchronizeCaches();
}
void SceneRenderer::clearTileCache() { ++g_tileGeneration; synchronizeCaches(); }
void SceneRenderer::setImageCacheBudget(int kib) { if (kib > g_images.maxCost()) g_images.setMaxCost(kib); }
void SceneRenderer::prepareImages(const Document &doc) {
    QScopedValueRollback<bool> preparing(g_preparingImages,true);
    g_images.clear();g_imageErrors.clear();g_oversizeImage={};
    QSet<QString> seen;
    QStringList hrefs;
    const auto base=doc.resourceBaseDir(),linear=OmaColor::linearSpace(doc.colorProfile);
    std::function<void(const Node *)> collect=[&](const Node *node){
        ReadBudget::checkpoint();
        if(node->type==NodeType::Image&&!seen.contains(node->href)&&seen.size()<2048){
            seen.insert(node->href);
            hrefs.append(node->href);
        }
        for(const auto &child:node->children)collect(child.get());
    };
    collect(doc.root());
    for(const auto &d:doc.symbols)if(d.content)collect(d.content.get());
    for(const auto &d:doc.patterns)if(d.content)collect(d.content.get());
    for(const auto &d:doc.clips)if(d.content)collect(d.content.get());
    if (hrefs.size() < 4 || QThread::idealThreadCount() < 2) {
        qint64 retained = 0;
        for (const QString &href : hrefs) {
            if (retained >= 192LL * 1024 * 1024) break;
            for (const auto &space : {QString(), linear}) {
                ReadBudget::checkpoint();
                const auto pixels = imageFor(href, base, space);
                const auto key = space + QLatin1Char('|') + base + QLatin1Char('|') + href;
                const auto cost = std::max<qint64>(1, (pixels.sizeInBytes() + key.size() * 2 + 1023) / 1024);
                if (cost * 1024 > 192LL * 1024 * 1024 - retained) continue;
                const auto message = imageColorError(href, base, space);
                { QMutexLocker lock(&g_preparedMutex); g_prepared.insert(key, new PreparedImage{pixels, message}, int(cost)); }
                retained += cost * 1024;
            }
        }
        g_images.clear();g_imageErrors.clear();g_oversizeImage={};
        return;
    }
    std::atomic<qint64> retained{0};
    std::atomic<int> cursor{0};
    const int workers = std::min({int(hrefs.size()), std::clamp(QThread::idealThreadCount() - 1, 1, 8)});
    QThreadPool pool;
    pool.setMaxThreadCount(workers);
    auto decodeOne = [&](const QString &href) {
        QImage raw;
        if (href.startsWith(QLatin1String("data:"))) {
            const int comma = href.indexOf(QLatin1Char(','));
            if (comma > 0) {
                const QByteArray payload = href.mid(comma + 1).toLatin1();
                raw.loadFromData(href.left(comma).contains(QLatin1String(";base64"))
                    ? QByteArray::fromBase64(payload) : QByteArray::fromPercentEncoding(payload));
            }
        } else {
            QString path = href;
            if (QUrl(path).isLocalFile()) path = QUrl(path).toLocalFile();
            else path = QUrl::fromPercentEncoding(path.toUtf8());
            if (QDir::isRelativePath(path) && !base.isEmpty()) path = QDir(base).filePath(path);
            QImageReader r(path);
            r.setAutoTransform(true);
            raw = r.read();
        }
        auto store = [&](const QString &space, const QImage &pixels, const QString &message) {
            const auto key = space + QLatin1Char('|') + base + QLatin1Char('|') + href;
            const auto cost = std::max<qint64>(1, (pixels.sizeInBytes() + key.size() * 2 + 1023) / 1024);
            const qint64 bytes = cost * 1024;
            qint64 cur = retained.load(std::memory_order_relaxed);
            while (cur + bytes <= 192LL * 1024 * 1024 && !retained.compare_exchange_weak(cur, cur + bytes)) {}
            if (cur + bytes > 192LL * 1024 * 1024) return;
            QMutexLocker lock(&g_preparedMutex);
            g_prepared.insert(key, new PreparedImage{pixels, message}, int(cost));
        };
        store(QString(), raw, QString());
        QImage converted; QString error;
        if (!raw.isNull()) {
            try { converted = OmaColor::toPaintFormat(OmaColor::importImage(raw, linear)); }
            catch (const std::exception &e) { error = QString::fromUtf8(e.what()); converted = {}; }
        }
        store(linear, converted, error);
    };
    for (int w = 0; w < workers; ++w) {
        pool.start([&] {
            for (;;) {
                if (retained.load(std::memory_order_relaxed) >= 192LL * 1024 * 1024) return;
                const int idx = cursor.fetch_add(1);
                if (idx >= hrefs.size()) return;
                decodeOne(hrefs[idx]);
            }
        });
    }
    while (!pool.waitForDone(25)) ReadBudget::checkpoint();
    // Keep only the bounded shared entries after handoff, not an extra worker cache.
    g_images.clear();g_imageErrors.clear();g_oversizeImage={};
}

void SceneRenderer::renderArtboard(Painter &p, const Artboard &ab, const RenderOptions &opt) {
    p.save();
    p.setTransform(opt.view);
    if (ab.transparent) {
        if (opt.checkerboard) p.fillRect(ab.rect, checker(std::max<qreal>(std::hypot(opt.view.m11(), opt.view.m12()), 0.01)));
    } else {
        p.fillRect(ab.rect, QBrush(workingColor(ab.background, opt)));
    }
    p.restore();
}

void SceneRenderer::renderNode(Painter &p, const Node *n, const RenderOptions &opt) {
    ReadBudget::checkpoint();
    if (opt.stopFlag && *opt.stopFlag) return;
    if ((!n->visible && n != opt.forceVisible) || n->type == NodeType::Unknown || (!opt.skipId.isEmpty() && n->id == opt.skipId)) {
        // The flattener's probe hides the node it stops at: the stop still holds.
        if (opt.stopFlag && opt.stopAfter == n) *opt.stopFlag = true;
        return;
    }
    if (n->isGuide) {
        if (opt.showPathGuides) {
            p.save();
            p.setTransform(n->transform, true);
            const qreal sc = std::max<qreal>(std::hypot(p.transform().m11(), p.transform().m12()), 1e-4);
            QPen gpen(QColor(0x00, 0xD1, 0xFF, 215), 1.0 / sc);
            gpen.setCosmetic(false);
            p.strokePath(n->localPath(), gpen);
            p.restore();
        }
        if (opt.stopFlag && opt.stopAfter == n) *opt.stopFlag = true;
        return;
    }
    if (opt.replaceNode && opt.replaceNode(p, n)) {
        if (opt.stopFlag && opt.stopAfter == n) *opt.stopFlag = true;
        return;
    }
    if (opt.cullToClip) {
        bool holdsStop = false;
        for (const Node *a = opt.stopAfter; a && !holdsStop; a = a->parent) holdsStop = a == n;
        if (!holdsStop && !(QTransform(n->transform) * p.transform()).mapRect(visualLocalBounds(n)).intersects(p.clipBounds().adjusted(-2, -2, 2, 2))) return;
    }
    RenderAudit::Scope audit(opt.audit, n);
    if (recordableOptions(p, opt) && n->childCount() < 128 && opt.drawingCache->eligible(n)
        && (stationary(n, opt) || transformRoot(n, opt))) {
        p.save(); p.setTransform(n->transform, true);
        const auto *drawing = opt.drawingCache->find(n);
        if (!drawing) {
            RenderOptions recording = opt; recording.drawingCache = nullptr; recording.audit = nullptr;
            // Stroke/effect-aware local bounds; slight padding covers rounding
            // when double-precision geometry becomes Skia float coordinates.
            const auto bounds = visualLocalBounds(n);
            const qreal pad = std::max<qreal>(1, std::max(bounds.width(), bounds.height()) * 1e-6);
            auto made = p.recordDrawing(bounds.adjusted(-pad, -pad, pad, pad), [&](Painter &q) { paintBody(q, n, recording, false, true); });
            opt.drawingCache->insert(n, std::move(made));
            drawing = opt.drawingCache->find(n);
        }
        const bool drawn = drawing && p.drawDrawing(*drawing, navigationPreview(opt), opt.instance);
        p.restore();
        if (drawn) { audit.cached = true; return; }
    }
    if (PdfBlend::render(p,n,opt)) {
        if (opt.stopFlag && opt.stopAfter == n) *opt.stopFlag = true;
        return;
    }
    const ClipDef *clip = clipDefFor(opt, n->clipRef, false);
    const ClipDef *mask = clipDefFor(opt, n->maskRef, true);
    // Outline mode shows the real geometry, so it ignores clips and effects.
    // Written as vectors, a retained PDF group that was neither isolated nor a
    // knockout is no group at all unless something else makes it one: isolating
    // it would stop the blend modes inside reaching what lies beneath.
    bool isolate = n->extraAttrs.value(QStringLiteral("isolation")) == QLatin1String("isolate");
    if (opt.pdfGpuBackdrop && n != opt.pdfGpuPageRoot
        && ((n->isContainer() && !n->isCompound()) || n->type == NodeType::Use)
        && (n->extraAttrs.contains(QStringLiteral("omavector:pdf-group"))
            || n->extraAttrs.contains(QStringLiteral("omavector:pdf-context"))))
        isolate = sourceGroupFlags(n, opt).first;
    if (opt.sourceGroups && !opt.sourceGroupFlagsOnly && (isolate || n->extraAttrs.contains(QStringLiteral("omavector:pdf-group"))
        || n->extraAttrs.contains(QStringLiteral("omavector:pdf-context")))) {
        const auto flags = sourceGroupFlags(n, opt);isolate = flags.first || flags.second;
    }
    if ((clip || mask || isolate || n->style.opacity < 1 || !n->style.blend.isEmpty() || Effects::anyRaster(n->style.effects) || SvgFilters::forNode(n).active()
        || (!n->isContainer() && svgTransfer(n,opt))) && !opt.outline) paintLayered(p, n, opt, clip, mask);
    else paintBody(p, n, opt, false);
    if (opt.stopFlag && opt.stopAfter == n) *opt.stopFlag = true;
}

namespace {
// `bare` leaves opacity and blend to the caller, which is what the layered
// path needs: they apply to the composited result, not to each child.
void paintBody(Painter &p, const Node *n, const RenderOptions &opt, bool bare, bool local) {
    if(!opt.outline&&PuppetScene::needsScene(n)){const auto posed=PuppetScene::posed(n,opt.baseDir);paintBody(p,posed.get(),opt,bare,local);return;}
    p.save();
    if (!local) p.setTransform(n->transform, true);
    if (!bare && n->style.opacity < 1) p.setOpacity(p.opacity() * n->style.opacity);
    if (!bare && !n->style.blend.isEmpty()) p.setBlend(SceneRenderer::blendMode(n->style.blend));
    if (n->isContainer() && !n->isCompound()) {
        // Scope native context to the content, so a Use's own mask still uses
        // its caller's context. The ordinary viewport does not use these flags.
        std::optional<RenderOptions> content;
        if (opt.sourceGroups || opt.pdfGpuBackdrop || opt.pdfRendering) {
            content = opt;
            if (opt.pdfRendering && (n->extraAttrs.contains("omavector:pdf-group") || n->extraAttrs.contains("omavector:pdf-context")))
                content->pdfGpuKnockout = sourceGroupFlags(n, opt).second;
            if (opt.sourceGroups) content->sourceSvgContext = PdfBlend::sourceSvgContext(n, opt, opt.sourceSvgContext);
            if (opt.pdfGpuBackdrop) content->pdfGpuSvgContext = PdfBlend::sourceSvgContext(n, opt, opt.pdfGpuSvgContext);
        }
        const QList<QTransform> copies = n->style.effects.isEmpty() ? QList<QTransform>{QTransform()}
            : Effects::copyTransforms(n->style.effects, visualLocalBounds(n));
        if (n->isLiveBlend()) {
            const auto gen = LiveBlend::generated(n);
            for (const QTransform &t : copies) {
                p.save();
                p.setTransform(t, true);
                if (gen) paintChildren(p, gen.get(), content ? *content : opt);
                p.restore();
            }
            p.restore();
            return;
        }
        if (n->isRepeat()) {
            const QRectF sb = LiveRepeat::sourceBounds(n);
            const QList<QTransform> xforms = LiveRepeat::transforms(n, &sb);
            const bool doMirrorClip = !opt.outline && n->repeat.kind == QLatin1String("mirror") && n->repeat.clipHalf;
            const QPointF mirrorAx = doMirrorClip ? LiveRepeat::mirrorAxisPoint(n, sb) : QPointF();
            qreal mirrorSign = 1.0;
            if (doMirrorClip && sb.isValid()) {
                const qreal rad = qDegreesToRadians(n->repeat.axisAngle);
                const QPointF normal(-std::sin(rad), std::cos(rad));
                if (QPointF::dotProduct(sb.center() - mirrorAx, normal) < 0) mirrorSign = -1.0;
            }
            const qreal clipExtent = std::max<qreal>(20000.0, (sb.width() + sb.height()) * 8.0);
            for (const QTransform &ct : copies) {
                p.save();
                p.setTransform(ct, true);
                for (int ri = 0; ri < xforms.size(); ++ri) {
                    p.save();
                    p.setTransform(xforms[ri], true);
                    if (doMirrorClip) {
                        QTransform toAxis;
                        toAxis.translate(mirrorAx.x(), mirrorAx.y());
                        toAxis.rotate(n->repeat.axisAngle);
                        p.setTransform(toAxis, true);
                        const QRectF halfRect = mirrorSign >= 0
                            ? QRectF(-clipExtent, 0, clipExtent * 2.0, clipExtent)
                            : QRectF(-clipExtent, -clipExtent, clipExtent * 2.0, clipExtent);
                        p.clipRect(halfRect);
                        p.setTransform(toAxis.inverted(), true);
                    }
                    paintChildren(p, n, content ? *content : opt);
                    p.restore();
                }
                p.restore();
            }
            p.restore();
            return;
        }
        const bool splitPdfMesh = !opt.outline && opt.pdfMeshPass == MeshGradient::CoveragePass::All
            && n->children.size() > 1 && opaquePdfMeshGroup(n);
        for (const QTransform &t : copies) {
            p.save();
            p.setTransform(t, true);
            if (splitPdfMesh) {
                // Draw every patch's conservative boundary hull before any
                // interior so a later subpixel patch's +/-0.5 px padding never
                // overwrites an earlier patch's exact interior colour.
                RenderOptions pass = content ? *content : opt;
                pass.pdfMeshPass = MeshGradient::CoveragePass::Boundary;
                paintChildren(p, n, pass);
                pass.pdfMeshPass = MeshGradient::CoveragePass::Interior;
                paintChildren(p, n, pass);
            } else {
                paintChildren(p, n, content ? *content : opt);
            }
            if (n->isIntertwine() && !opt.outline) {
                for (const IntertwineZone &z : n->intertwine.zones) {
                    if (z.region.isEmpty() || z.frontChildId.isEmpty()) continue;
                    const Node *front = nullptr;
                    for (const auto &c : n->children) if (c->id == z.frontChildId) { front = c.get(); break; }
                    if (!front) continue;
                    p.save();
                    p.clipRect(z.region);
                    renderChild(p, front, content ? *content : opt);
                    p.restore();
                }
            }
            p.restore();
        }
        p.restore();
        return;
    }
    if (n->type == NodeType::Use) {
        // An instance paints its symbol's content (or the cloned element) in
        // the space the <use> establishes. Depth is capped so a cyclic file
        // cannot recurse forever; the backend never creates such a cycle.
        const Node *target = opt.doc ? opt.doc->useTarget(n) : nullptr;
        UseDepthGuard guard;
        if (target && guard.ok) {
            p.setTransform(opt.doc->useTransform(n), true);
            RenderOptions sub = opt;
            if (opt.sourceGroups) sub.sourceSvgContext = PdfBlend::sourceSvgContext(n, opt, opt.sourceSvgContext);
            if (opt.pdfGpuBackdrop) sub.pdfGpuSvgContext = PdfBlend::sourceSvgContext(n, opt, opt.pdfGpuSvgContext);
            sub.skipId.clear();
            sub.instance = qHashMulti(0x5bd1e995u, opt.instance, quintptr(n));
            // The outermost tint wins for nested instances.
            if (n->tintAmount > 0 && n->tint.isValid() && sub.tintAmount <= 0) { sub.tint = n->tint; sub.tintAmount = n->tintAmount; }
            if (!n->overrides.isEmpty()) sub.overrides = &n->overrides;
            if (!n->symbolRef.isEmpty()) for (const auto &c : target->children) SceneRenderer::renderNode(p, c.get(), sub);
            else SceneRenderer::renderNode(p, target, sub);
        }
        p.restore();
        return;
    }
    // Device-space scale so hairlines and pens stay honest under zoom.
    const QTransform world = p.transform();
    const qreal scale = std::max(std::hypot(world.m11(), world.m12()), std::hypot(world.m21(), world.m22()));
    if (opt.outline) {
        // One device pixel at every zoom.
        QPen pen(opt.outlineColor, 1.0);
        pen.setCosmetic(true);
        // Outline mode shows the source geometry the tools edit.
        p.strokePath(n->localPath(), pen);
        p.restore();
        return;
    }
    if (n->type == NodeType::Image) {
        QImage img = SceneRenderer::imageFor(n->href, opt.baseDir, opt.svgRendering ? QStringLiteral("sRGB") : opt.doc && !opt.colorData ? (opt.cmykOutput ? QStringLiteral("sRGB") : OmaColor::linearSpace(opt.doc->colorProfile)) : QString());
        if (opt.mapImage && !img.isNull()) img=opt.mapImage(n,img);
        if (!img.isNull()) {
            const QString sampling = n->extraAttrs.value(QStringLiteral("image-rendering"));
            p.setSmoothImages(sampling != QLatin1String("pixelated") && sampling != QLatin1String("optimizeSpeed") && sampling != QLatin1String("crisp-edges"));
            const QRectF dest = Geometry::fitRect(QSizeF(img.size()), n->rect, n->aspect);
            if (!n->rect.contains(dest)) p.clipRect(n->rect);   // slice: the overflow is cropped
            p.setPrintPaint(n->style.fill);
            if (opt.drawImage) opt.drawImage(p, n, img, dest);
            else p.drawImage(dest, SceneRenderer::reducedImage(img, dest, p, !opt.mapImage));
        }
        else {
            QPainterPath box; box.addRect(n->rect);
            p.fillPath(box, QBrush(QColor(0xEF, 0x44, 0x44, 40)));
            p.strokePath(box, QPen(QColor(0xEF, 0x44, 0x44), 1.0 / std::max<qreal>(scale, 1e-6)));
        }
        p.restore();
        return;
    }
    // Inside an instance a part may paint with the instance's override.
    Style overridden;
    const Style *stp = &n->style;
    if (opt.overrides && opt.overrides->contains(n->id)) {
        const NodeProps::PartOverride &o = opt.overrides->value(n->id);
        overridden = n->style;
        if (o.fill) overridden.fill = *o.fill;
        if (o.stroke) { overridden.stroke.paint = *o.stroke; if (overridden.stroke.width <= 0 && o.stroke->kind != Paint::None) overridden.stroke.width = 1; }
        stp = &overridden;
    }
    Style phased;
    if(opt.paintPhaseNode==n) {phased=Node::clipPaintPhase(*stp,opt.strokePhase);stp=&phased;}
    const Paint &originalTextFill=stp->fill;
    Style mapped;
    if (opt.mapPaint) { mapped=*stp; mapped.fill=opt.mapPaint(mapped.fill); mapped.stroke.paint=opt.mapPaint(mapped.stroke.paint); for(auto &it:mapped.extras) it.activePaint()=opt.mapPaint(it.activePaint()); stp=&mapped; }
    const Style &st = *stp;
    // Contour closure flags are used only by strokes. Filled paths can reuse
    // their ordinary geometry; decide after overrides and component mapping.
    QList<bool> closedContours;
    const bool needsContours = st.stroke.paint.kind != Paint::None
        || std::any_of(st.extras.cbegin(), st.extras.cend(), [](const AppearanceItem &row) {
            return row.enabled && row.kind == AppearanceItem::Stroke && row.stroke.paint.kind != Paint::None;
        });
    const QPainterPath path = n->paintPath(needsContours ? &closedContours : nullptr);
    const QRectF bbox = path.boundingRect();   // SVG objectBoundingBox: the fill geometry, strokes included for both
    // Mixed formatting: the base fill paints piece by piece, a run's own colour where it has one.
    QList<TextPiece> pieces;
    if (n->type == NodeType::Text) pieces = n->textLayout().pieces;
    auto textPaint=[&](const QColor &color,const QString &source) {
        Paint ink=TextLayout::runPaint(originalTextFill,color,source);
        return opt.mapPaint ? opt.mapPaint(ink) : ink;
    };
    // A row's own path effects reshape its copy of the outline; its raster
    // effects run on its own layer (paintItem).
    int items = 0; // Painted rows in order: each one's place keys its cached layer.
    auto fillWith = [&](const Paint &paint, const QString &blend, const QList<Effect> &fx) {
        if (n->type == NodeType::Line || paint.kind == Paint::None) return;
        const QPainterPath ip = fx.isEmpty() ? path : Effects::pathWithEffects(path, fx);
        paintItem(p, fx, blend, ip.controlPointRect(), opt, [&](Painter &q) {
            q.setPrintPaint(paint);
            // Text as text: a plain solid fill with no effects, drawn as the
            // font's glyph runs so the writer keeps the font; decorations follow as paths.
            if (n->type == NodeType::Text && opt.embedText && q.drawsText() && &paint == &st.fill && paint.kind == Paint::Color && fx.isEmpty() && st.effects.isEmpty()) {
                const TextLayoutResult &lay = n->textLayout();
                bool named = !opt.editableText || TextLayout::hasNamedFontInstance(n->text.font());
                if (opt.editableText) for (const auto &run : n->text.runs) named &= TextLayout::hasNamedFontInstance(n->text.fontFor(run.props));
                if (lay.embeddable && named) {
                    QColor base = workingColor(viewColor(tinted(paint.inkColor(), opt), opt), opt); base.setAlphaF(base.alphaF() * paint.opacity);
                    q.save();
                    q.setTransform(lay.glyphTransform,true);
                    for (const TextGlyphRunPiece &rp : lay.glyphRuns) {
                        QColor c = base;
                        const Paint ink=textPaint(rp.color,rp.pdfSource); q.setPrintPaint(ink);
                        if (rp.color.isValid() || !rp.pdfSource.isEmpty()) { c = workingColor(viewColor(tinted(ink.inkColor(), opt), opt), opt); c.setAlphaF(c.alphaF() * ink.opacity); }
                        if (rp.transform.isIdentity()) q.drawGlyphRun(rp.run, rp.origin, c, rp.glyphText);
                        else {
                            q.save(); q.setTransform(rp.transform, true);
                            q.drawGlyphRun(rp.run, rp.origin, c, rp.glyphText);
                            q.restore();
                        }
                    }
                    q.restore();
                    for (const TextPiece &piece : lay.decorationPieces) {
                        const Paint ink=textPaint(piece.color,piece.pdfSource); q.setPrintPaint(ink);
                        QColor c=base;
                        if (piece.color.isValid() || !piece.pdfSource.isEmpty()) { c=workingColor(viewColor(tinted(ink.inkColor(),opt),opt),opt); c.setAlphaF(c.alphaF()*ink.opacity); }
                        q.fillPath(piece.path,QBrush(c));
                    }
                    q.setPrintPaint(paint);
                    return;
                }
            }
            if (!pieces.isEmpty() && &paint == &st.fill) {
                for (const TextPiece &tp : pieces) {
                    const QPainterPath pp = Effects::pathWithEffects(Effects::pathWithEffects(tp.path, st.effects), fx);
                    const Paint metadata=textPaint(tp.color,tp.pdfSource); q.setPrintPaint(metadata);
                    if (tp.color.isValid() || !tp.pdfSource.isEmpty()) { QColor c = workingColor(viewColor(tinted(metadata.inkColor(), opt), opt), opt); c.setAlphaF(c.alphaF() * metadata.opacity); q.fillPath(pp, QBrush(c)); }
                    else if (!fillWithMeshGeometry(q, pp, paint, opt, bbox)) {
                    const bool aa = q.antialias();
                    const QRectF meshBounds = paint.gradientTransform.mapRect(paint.mesh.bounds());
                    if (opaquePdfMesh(paint) && pp.contains(meshBounds)) {
                        // This path only encloses the imported shading. Give
                        // its pixel coverage room instead of cutting it with
                        // a subpixel margin or repeating the texture outside it.
                        const qreal pad = std::max<qreal>(1,1/std::max<qreal>(scale,1e-3));
                        QPainterPath container;container.addRect(meshBounds.adjusted(-pad,-pad,pad,pad));
                        q.setAntialias(false);
                        fillWithPaintTexture(q,container,paint,container.boundingRect(),scale,opt,container.boundingRect());
                    } else fillWithPaintTexture(q,pp,paint,bbox,scale,opt,pp.boundingRect());
                    q.setAntialias(aa);
                }
                }
            } else if (!fillWithMeshGeometry(q, ip, paint, opt, bbox)) {
                    const bool aa = q.antialias();
                    const QRectF meshBounds = paint.gradientTransform.mapRect(paint.mesh.bounds());
                    if (opaquePdfMesh(paint) && ip.contains(meshBounds)) {
                        // This path only encloses the imported shading. Give
                        // its pixel coverage room instead of cutting it with
                        // a subpixel margin or repeating the texture outside it.
                        const qreal pad = std::max<qreal>(1,1/std::max<qreal>(scale,1e-3));
                        QPainterPath container;container.addRect(meshBounds.adjusted(-pad,-pad,pad,pad));
                        q.setAntialias(false);
                        fillWithPaintTexture(q,container,paint,container.boundingRect(),scale,opt,container.boundingRect());
                    } else fillWithPaintTexture(q,ip,paint,bbox,scale,opt,ip.boundingRect());
                    q.setAntialias(aa);
                }
        }, n, items++);
    };
    // A brush stands in for the base stroke: the symbol along the path.
    const bool brushed = opt.doc && Brushes::available(n->brush, *opt.doc);
    auto strokeWith = [&](const StrokeStyle &ss, const QString &blend, const QList<Effect> &fx) {
        if (ss.paint.kind == Paint::None || ss.width <= 0) return;
        if (brushed && &ss == &st.stroke) {
            const QList<BrushPiece> artwork = Brushes::pieces(n, *opt.doc, scale * p.devicePixelRatio());
            paintItem(p, fx, blend, Effects::anyRaster(fx) ? Brushes::bounds(n, *opt.doc) : QRectF(), opt, [&](Painter &q) {
                for (const BrushPiece &piece : artwork) {
                    if (piece.artwork) {
                        RenderOptions sub = opt;
                        QMap<QString, ClipDef> clips;
                        if (!piece.clips.isEmpty()) { if (opt.clips) clips = *opt.clips; clips.insert(piece.clips); sub.clips = &clips; }
                        QMap<QString, PatternDef> patterns;
                        if (!piece.patterns.isEmpty()) { if (opt.patterns) patterns = *opt.patterns; patterns.insert(piece.patterns); sub.patterns = &patterns; }
                        SceneRenderer::renderNode(q, piece.artwork.get(), sub); continue;
                    }
                    q.save();
                    if (piece.opacity < 1) q.setOpacity(q.opacity() * piece.opacity);
                    if (!piece.blend.isEmpty()) q.setBlend(SceneRenderer::blendMode(piece.blend));
                    q.setPrintPaint(piece.paint);
                    fillWithPaintTexture(q,piece.path,piece.paint,piece.path.boundingRect(),scale,opt);
                    q.restore();
                }
            }, n, items++);
            return;
        }
        const QPainterPath ip = fx.isEmpty() ? path : Effects::pathWithEffects(path, fx);
        const qreal g = strokePadding(ss);
        paintItem(p, fx, blend, ip.controlPointRect().adjusted(-g, -g, g, g), opt, [&](Painter &q) {
            q.setPrintPaint(ss.paint);
            // Arrowheads go on in the stroke's paint, after the stroke itself.
            const QRectF coverage=ip.controlPointRect().adjusted(-g,-g,g,g);
            auto markers = [&] { if (ss.hasMarkers()) fillWithPaintTexture(q,Geometry::markerPaths(ip,ss),ss.paint,bbox,scale,opt,coverage); };
            if (ss.variable()) { fillWithPaintTexture(q,Geometry::variableStrokeOutline(ip,ss),ss.paint,bbox,scale,opt,coverage); markers(); return; }
            QPen pen(brushFor(q, ss.paint, bbox, scale, opt, coverage), ss.width, Qt::SolidLine, ss.cap, ss.join);
            pen.setMiterLimit(ss.miter);
            if (!ss.dash.isEmpty()) {
                QList<qreal> pat;
                for (qreal d : ss.dash) pat << std::max<qreal>(d, 0.01) / ss.width;
                if (pat.size() % 2) pat << pat;
                pen.setDashPattern(pat);
                pen.setDashOffset(ss.dashOffset / ss.width);
            }
            QList<bool> contours = closedContours;
            for (const auto &effect : fx) if (effect.enabled && Effects::isPath(effect.type)) { contours.clear(); break; }
            const bool finiteMesh=ss.paint.isMesh();
            if(finiteMesh){q.save();clipMeshTexture(q,ss.paint,scale);}
            q.strokePath(ip, pen, contours);
            if(finiteMesh)q.restore();
            markers();
        }, n, items++);
    };
    // The stack: the base pair in paint-order, then the extras
    // bottom to top; transform copies repeat the lot.
    const QList<QTransform> copies = Effects::copyTransforms(st.effects, bbox);
    for (const QTransform &t : copies) {
        p.save();
        p.setTransform(t, true);
        if (st.strokeBelow) { strokeWith(st.stroke, QString(), st.strokeEffects); fillWith(st.fill, QString(), st.fillEffects); }
        else { fillWith(st.fill, QString(), st.fillEffects); strokeWith(st.stroke, QString(), st.strokeEffects); }
        for (const AppearanceItem &it : st.extras) {
            if (!it.enabled) continue;
            if (it.kind == AppearanceItem::Fill) fillWith(it.paint, it.blend, it.effects);
            else strokeWith(it.stroke, it.blend, it.effects);
        }
        p.restore();
    }
    p.restore();
}
} // namespace

void SceneRenderer::render(Painter &p, const Document &doc, const RenderOptions &in) {
    synchronizeCaches();
    QScopedValueRollback<BoundsCache *> boundsScope(g_bounds, in.boundsCache);
    RenderOptions opt = in;
    opt.clips = &doc.clips;
    opt.patterns = &doc.patterns;
    opt.doc = &doc;
    p.setAntialias(true);
    if (opt.drawArtboards) for (const Artboard &ab : doc.artboards) renderArtboard(p, ab, opt);
    p.save();
    p.setTransform(opt.view);
    const Node *root = opt.rootOverride ? opt.rootOverride : doc.root();
    if (opt.sourceGroups) opt.sourceSvgContext = PdfBlend::sourceSvgContext(root, opt, opt.sourceSvgContext);
    const bool sourceSvg = doc.rootAttrs.value(QStringLiteral("omavector:svg-compositing")) == QLatin1String("sRGB");
    if (!(sourceSvg ? PdfBlend::renderSvg(p, root, opt)
        : opt.overprintPreview && PdfBlend::inkAware(root, &doc) && PdfBlend::render(p, root, opt)))
        for (const auto &c : root->children) renderChild(p, c.get(), opt);
    p.restore();
}

void SceneRenderer::render(QPainter &p, const Document &doc, const RenderOptions &opt) {
    QtPainter qp(p); qp.setDrawsText(opt.embedText); qp.setGlyphRunLog(opt.glyphRunLog); render(qp, doc, opt);
    if (!opt.colorData) if (auto *image = dynamic_cast<QImage *>(p.device())) image->setColorSpace(OmaColor::iccSpace(OmaColor::linearSpace(doc.colorProfile)));
}
void SceneRenderer::renderNode(QPainter &p, const Node *n, const RenderOptions &opt) { QtPainter qp(p); renderNode(qp, n, opt); }

// ── engines ─────────────────────────────────────────────────────────────

bool SceneRenderer::hasSkia() { return SkiaPainter::available(); }
SceneRenderer::Engine SceneRenderer::defaultEngine() { return hasSkia() ? Engine::Skia : Engine::Qt; }
SceneRenderer::Engine SceneRenderer::engineFromName(const QString &name) { return name.compare(QLatin1String("skia"), Qt::CaseInsensitive) == 0 && hasSkia() ? Engine::Skia : Engine::Qt; }
QString SceneRenderer::engineName(Engine e) { return e == Engine::Skia ? QStringLiteral("skia") : QStringLiteral("qt"); }

std::unique_ptr<Painter> SceneRenderer::makePainter(QImage &target, Engine e) {
    if (target.format() != QImage::Format_ARGB32_Premultiplied && target.format() != OmaColor::PaintFormat) target = OmaColor::toPaintFormat(std::move(target));
    if (e == Engine::Skia && hasSkia()) return std::make_unique<SkiaPainter>(target);
    return std::make_unique<QtPainter>(target);
}

void SceneRenderer::renderImage(QImage &target, const Document &doc, const RenderOptions &opt, Engine e, bool antialias, bool smoothImages) {
    std::unique_ptr<Painter> p = makePainter(target, e);
    p->setAntialias(antialias);
    p->setSmoothImages(smoothImages);
    render(*p, doc, opt);
    p.reset();
    if (!opt.colorData) target.setColorSpace(OmaColor::iccSpace(OmaColor::linearSpace(doc.colorProfile)));
}
