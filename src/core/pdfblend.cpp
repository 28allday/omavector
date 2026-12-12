#include "pdfblend.h"
#include "devicecmyk.h"
#include "pdfdevicen.h"
#include "color/colorpipeline.h"
#include "brushes.h"
#include "effects.h"
#include "pdfcalibrated.h"
#include "printcolor.h"
#include "renderer.h"
#include "readbudget.h"
#include "svgfilters.h"
#include "textlayout.h"
#include <thread>
#include <QBuffer>
#include <QDataStream>
#include <QCache>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QCryptographicHash>
#include "renderhash.h"
#include <QColorSpace>
#include <QDebug>
#include <QImageReader>
#include <QMutex>
#include <QMutexLocker>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <QXmlStreamReader>
#include <cmath>
#include <lcms2.h>
#include <map>
#include <tuple>
#include <atomic>
#include <optional>

namespace PdfBlend {
namespace {
bool definitionElement(const QXmlStreamReader &r, const char *name) {
    return r.namespaceUri()==QLatin1String("https://omavector.app/ns") && r.name()==QLatin1String(name);
}
QString encode(const QJsonObject &o) {
    return QString::fromLatin1(QJsonDocument(o).toJson(QJsonDocument::Compact).toBase64());
}
QString previewSnapshot(const QColor &color) {
    const auto rgba=color.rgba64();
    return QStringLiteral("#%1%2%3").arg(rgba.red(),4,16,QLatin1Char('0'))
        .arg(rgba.green(),4,16,QLatin1Char('0')).arg(rgba.blue(),4,16,QLatin1Char('0'));
}
// Retained colour sources are decoded each time an object using them is
// drawn, which is costly on a page of many shaded meshes. Decoding is a pure function of the text, so recent
// results are kept per thread (large sources, such as images, are not).
QJsonObject decode(const QString &s, int limit = 8 * 1024 * 1024) {
    if (s.size() > limit)
        return {};
    constexpr qsizetype Cached = 256 * 1024;
    thread_local QCache<QString, QJsonObject> recent(16 * 1024 * 1024);
    if (s.size() <= Cached)
        if (const QJsonObject *hit = recent.object(s)) return *hit;
    const auto b = QByteArray::fromBase64Encoding(s.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    const QJsonObject object = b ? QJsonDocument::fromJson(b.decoded).object() : QJsonObject();
    if (s.size() <= Cached) recent.insert(s, new QJsonObject(object), std::max<qsizetype>(1, s.size()));
    return object;
}
bool retainedPaintSample(const Paint &paint, const QJsonObject &source, const QJsonArray &row,
                         const QColor &visible, const Colors &colors, Components *components) {
    if (source.value("v").toInt()!=1 || row.size()!=5 || !colors.hasSpace(source.value("space").toString())) return false;
    const QString token=row[0].toString();const QColor snapshot(token);
    if (!snapshot.isValid()) return false;
    Components values{};
    for (int c=0;c<4;++c) {
        if (!row[c+1].isDouble()) return false;
        values[c]=row[c+1].toDouble();
        if (!std::isfinite(values[c]) || values[c]<0 || values[c]>1) return false;
    }
    const auto sameRgb=[](const QColor &a,const QColor &b) {
        return a.redF()==b.redF() && a.greenF()==b.greenF() && a.blueF()==b.blueF();
    };
    // Accept exact metadata, or the exact eight-bit SVG serialization of a
    // saved sixteen-bit token. A linked paint keeps its own ink preview.
    bool matches=sameRgb(snapshot,visible) || (token.size()==13 && sameRgb(QColor(snapshot.name()),visible))
        || (paint.hasInkPreview() && snapshot.name()==visible.name());
    if (!matches && token.size()==7 && snapshot.name()==visible.name()) {
        const auto rgb=colors.convert(values,source.value("space").toString(),QStringLiteral("rgb"),
            source.value("intent").toInt(1),source.value("bpc").toBool(true));
        const QColor derived=QColor::fromRgbF(std::clamp(rgb[0],0.,1.),std::clamp(rgb[1],0.,1.),std::clamp(rgb[2],0.,1.));
        matches=sameRgb(derived,visible);
    }
    if (matches && components) *components=values;
    return matches;
}
thread_local const Node *svgRoot = nullptr;
void retainTextPaths(const Node *source, Node *copy) {
    // Component planes detach their paint copies from the document. Resolve
    // baselines while the source still has its ancestors and definitions.
    if (source->type == NodeType::Text && source->text.kind == TextData::OnPath)
        copy->detachedTextPath = source->textPathGeometry();
    for (size_t i = 0; i < source->children.size(); ++i)
        retainTextPaths(source->children[i].get(), copy->children[i].get());
}
std::unique_ptr<Node> paintCopy(const Node *source) {
    auto copy = source->clone();
    retainTextPaths(source, copy.get());
    return copy;
}
bool nativeSymbolTarget(const Node *target) {
    if (!target) return false;
    if (target->extraAttrs.value("omavector:ai-symbol-root") == "true") return true;
    return target->children.size() == 1 &&
        target->children.front()->extraAttrs.value("omavector:ai-symbol-root") == "true";
}
bool svgContextFor(const Node *n, const RenderOptions &opt, bool inherited) {
    if (n == svgRoot || n->extraAttrs.value("omavector:svg-page") == "1" ||
        (opt.doc && n == opt.doc->root() && opt.doc->rootAttrs.value("omavector:svg-compositing") == "sRGB")) return true;
    if (n->extraAttrs.contains("omavector:pdf-group") || n->extraAttrs.contains("omavector:pdf-context") ||
        n->extraAttrs.value("omavector:ai-symbol-root") == "true") return false;
    return inherited && !(n->type == NodeType::Use && opt.doc && nativeSymbolTarget(opt.doc->useTarget(n)));
}
void applyPartOverride(Node *node, const NodeProps::PartOverride &part) {
    if (part.fill) node->style.fill = *part.fill;
    if (part.stroke) {
        node->style.stroke.paint = *part.stroke;
        if (node->style.stroke.width <= 0) node->style.stroke.width = 1;
    }
}
// Component tiles must include paints introduced by instance overrides, down
// to the leaf crop. Ordinary scene bounds have no instance override context.
struct ComponentBoundsMemo {
    QSet<const Node *> stable;
    QHash<const Node *, QRectF> values;
    int visits = 0;
    bool collect(const Node *node, int depth = 0) {
        if (!node || depth > 128 || ++visits > 200000) return false;
        bool safe = node->type != NodeType::Use;
        for (const auto &child : node->children) safe = collect(child.get(), depth + 1) && safe;
        // Referenced subtrees can have instance-specific overrides or cyclic
        // depth limits. Their ancestors keep the context-aware uncached walk.
        if (safe) stable.insert(node);
        return safe;
    }
};
thread_local ComponentBoundsMemo *componentBoundsMemo = nullptr;
QRectF uncachedComponentBounds(const Node *, const RenderOptions &, int);
QRectF componentBounds(const Node *n, const RenderOptions &opt, int depth = 0) {
    ReadBudget::checkpoint();
    if (!n->visible || depth > 128) return {};
    // Lifetime is one exact composition, across all its tiles. Only nodes
    // collected before painting qualify; temporary paint/appearance clones
    // must never leave entries keyed by an address that may be reused.
    const bool cache = componentBoundsMemo && !opt.overrides && componentBoundsMemo->stable.contains(n);
    if (cache) {
        const auto found = componentBoundsMemo->values.constFind(n);
        if (found != componentBoundsMemo->values.cend()) return *found;
    }
    const auto bounds = uncachedComponentBounds(n, opt, depth);
    if (cache) componentBoundsMemo->values.insert(n, bounds);
    return bounds;
}
QRectF uncachedComponentBounds(const Node *n, const RenderOptions &opt, int depth) {
    if (n->type == NodeType::Use) {
        UseDepthGuard guard;
        const auto *target = opt.doc && guard.ok ? opt.doc->useTarget(n) : nullptr;
        if (!target) return {};
        auto sub = opt;
        if (!n->overrides.isEmpty()) sub.overrides = &n->overrides;
        QRectF bounds;
        if (n->symbolRef.isEmpty())
            bounds = target->transform.mapRect(componentBounds(target, sub, depth + 1));
        else
            for (const auto &child : target->children) {
                const auto local = componentBounds(child.get(), sub, depth + 1);
                if (local.isValid()) bounds = bounds.united(child->transform.mapRect(local));
            }
        return SceneRenderer::visualLocalBounds(n).united(
            Effects::grownBounds(opt.doc->useTransform(n).mapRect(bounds), n->style.effects));
    }
    if (n->isContainer() && !n->isCompound()) {
        QRectF bounds;
        for (const auto &child : n->children) {
            const auto local = componentBounds(child.get(), opt, depth + 1);
            if (local.isValid()) bounds = bounds.united(child->transform.mapRect(local));
        }
        // Keep filter/puppet and other renderer-specific extent rules; the
        // context-aware children only add paint omitted by ordinary bounds.
        return SceneRenderer::visualLocalBounds(n).united(Effects::grownBounds(bounds, n->style.effects));
    }
    const auto filter = SvgFilters::forNode(n);
    if (filter.active() || (opt.overrides && opt.overrides->contains(n->id))) {
        auto copy = paintCopy(n);
        copy->owner = opt.doc;
        if (opt.overrides && opt.overrides->contains(n->id)) applyPartOverride(copy.get(), opt.overrides->value(n->id));
        // The filter region clips output. SourceGraphic may start entirely
        // outside it and be moved inside by an offset or another primitive.
        copy->extraAttrs.remove("filter");
        const auto source = SceneRenderer::visualLocalBounds(copy.get());
        return filter.active() ? source.united(filter.region) : source;
    }
    return SceneRenderer::visualLocalBounds(n);
}
qreal componentReach(const Node *n, const RenderOptions &opt, const QTransform &parent, int depth = 0) {
    ReadBudget::checkpoint();
    if (!n->visible) return 0;
    if (depth > 128) throw std::runtime_error("PDF composition exceeds its nesting limit");
    const auto world = n->transform * parent;
    const qreal scale = std::max(std::hypot(world.m11(), world.m12()), std::hypot(world.m21(), world.m22()));
    qreal children = 0;
    if (n->type == NodeType::Use && opt.doc) {
        UseDepthGuard guard;
        const auto *target = guard.ok ? opt.doc->useTarget(n) : nullptr;
        if (target) {
            const auto sub = opt.doc->useTransform(n) * world;
            if (n->symbolRef.isEmpty()) children = componentReach(target, opt, sub, depth + 1);
            else for (const auto &child : target->children)
                children = std::max(children, componentReach(child.get(), opt, sub, depth + 1));
        }
    } else {
        for (const auto &copy : Effects::copyTransforms(n->style.effects, SceneRenderer::visualLocalBounds(n)))
            for (const auto &child : n->children)
                children = std::max(children, componentReach(child.get(), opt, copy * world, depth + 1));
    }
    qreal rows = std::max(Effects::reach(n->style.fillEffects), Effects::reach(n->style.strokeEffects));
    for (const auto &row : n->style.extras) if (row.enabled) rows = std::max(rows, Effects::reach(row.effects));
    qreal own = (Effects::reach(n->style.effects) + rows) * scale;
    const auto filter = SvgFilters::forNode(n);
    if (filter.active()) {
        // Arbitrary graphs (including feTile) can sample the complete source.
        // Keep both SourceGraphic and filter region available at tile edges;
        // the existing padding and working-memory limits bound this fallback.
        const auto bounds = world.mapRect(componentBounds(n, opt).united(filter.bounds).united(filter.region));
        own += std::max(bounds.width(), bounds.height());
    }
    return own + children;
}
QJsonObject groupMetadata(const Node *n) {
    auto meta = decode(n->extraAttrs.value("omavector:pdf-group", n->extraAttrs.value("omavector:pdf-context")), 4096);
    if (meta.isEmpty() && n == svgRoot)
        meta = {{"v",1},{"space","rgb"},{"isolated",true},{"knockout",false},{"intent",1},{"bpc",true}};
    return meta;
}
double unit(double x) { return std::isfinite(x) ? std::clamp(x, 0., 1.) : 0; }
cmsUInt32Number format(int n) { return n == 4 ? TYPE_CMYK_DBL : n == 1 ? TYPE_GRAY_DBL : TYPE_RGB_DBL; }
} // namespace
bool sourceSvgContext(const Node *n, const RenderOptions &opt, bool inherited) {
    return svgContextFor(n, opt, inherited);
}
QString source(const QString &space, const QList<Components> &values, const QList<QColor> &previews, int intent,
               bool bpc, const QString &spot, const QList<double> &tints) {
    if (values.isEmpty() || values.size() != previews.size())
        return {};
    QJsonArray samples;
    for (qsizetype i = 0; i < values.size(); ++i) {
        QJsonArray row{previews[i].name()};
        for (double v : values[i])
            row.append(unit(v));
        samples.append(row);
    }
    QJsonObject object{{"v", 1}, {"space", space}, {"samples", samples}, {"intent", intent}, {"bpc", bpc}};
    if (!spot.isEmpty() && spot.toUtf8().size() <= 512 && tints.size() == values.size()) {
        QJsonArray tintValues;
        for (double t : tints)
            tintValues.append(unit(t));
        object["spot"] = spot;
        object["tints"] = tintValues;
    }
    return encode(object);
}
QString group(const QString &space, bool isolated, bool knockout, int intent, bool bpc) {
    return encode(
        {{"v", 1}, {"space", space}, {"isolated", isolated}, {"knockout", knockout}, {"intent", intent}, {"bpc", bpc}});
}
QString processSource(const QString &space, const Components &base, int channels, const QColor &basePreview,
                      double tint, const QColor &preview) {
    Components values{};QJsonArray recipe{basePreview.name(QColor::HexArgb)};
    for(int i=0;i<4;++i){recipe.append(base[i]);if(i<channels)values[i]=channels==3 ? 1-(1-base[i])*tint : base[i]*tint;}
    auto data=decode(source(space,{values},{preview}));
    data["processBase"]=recipe;data["processChannels"]=channels;
    return encode(data);
}
bool processBase(const Paint &paint, Components *base, QString *space, int *channels) {
    if (paint.kind!=Paint::Color || paint.global.isEmpty() ||
        !std::isfinite(paint.inkTint) || paint.inkTint<0 || paint.inkTint>1)
        return false;
    const auto data=decode(paint.pdfSource,4096);
    const auto recipe=data.value("processBase").toArray();
    const int count=data.value("processChannels").toInt();
    const QColor saved(recipe.isEmpty() ? QString() : recipe[0].toString());
    const auto samples=data.value("samples").toArray();
    if (data.value("v").toDouble(-1)!=1 || recipe.size()!=5 || samples.size()!=1 ||
        (count!=3 && count!=4) || !saved.isValid() || saved.rgba()!=paint.color.rgba())
        return false;
    const auto sample=samples[0].toArray();
    const QColor preview(sample.isEmpty() ? QString() : sample[0].toString());
    if (sample.size()!=5 || !preview.isValid() || preview.rgb()!=paint.inkColor().rgb())
        return false;
    Components values{};
    for (int i=0;i<4;++i) {
        values[i]=recipe[i+1].toDouble(NAN);
        const double current=sample[i+1].toDouble(NAN);
        if (!std::isfinite(values[i]) || values[i]<0 || values[i]>1 ||
            !std::isfinite(current) || current<0 || current>1)
            return false;
        const double expected=i>=count ? 0 : count==3
            ? 1-(1-values[i])*paint.inkTint : values[i]*paint.inkTint;
        if (std::abs(expected-current)>1e-8) return false;
    }
    if (count==3 && values[3]!=0) return false;
    const QString sourceSpace=data.value("space").toString();
    if (sourceSpace.isEmpty()) return false;
    if (base) *base=values;
    if (space) *space=sourceSpace;
    if (channels) *channels=count;
    return true;
}
bool retintProcess(Paint &paint, double tint, const QString &definitions) {
    Components base{};QString space;int channels=0;
    if(!std::isfinite(tint)||tint<0||tint>1||!processBase(paint,&base,&space,&channels))return false;
    Colors colors(definitions);if(!colors.hasSpace(space)||colors.channels(space)!=channels)return false;
    Components values{};for(int i=0;i<channels;++i)values[i]=channels==3 ? 1-(1-base[i])*tint : base[i]*tint;
    QColor preview=colors.preview(values,space);preview.setAlphaF(paint.color.alphaF());
    paint.inkTint=tint;paint.setInkPreview(preview);paint.pdfSource=processSource(space,base,channels,paint.color,tint,preview);return true;
}
bool recolorProcess(Paint &paint, const QColor &replacement, const QString &definitions) {
    Components base{}; QString space; int channels=0;
    if (!replacement.isValid() || !processBase(paint,&base,&space,&channels)) return false;
    const Colors colors(definitions);
    if (!colors.hasSpace(space) || colors.channels(space)!=channels) return false;
    // QColor edits enter RGB samples, as Illustrator does even in a CMYK document.
    space=QStringLiteral("rgb"); channels=3;
    base=colors.fromPreview(replacement,space);
    Components values{};
    for (int i=0;i<channels;++i)
        values[i]=channels==3 ? 1-(1-base[i])*paint.inkTint : base[i]*paint.inkTint;
    QColor preview=colors.preview(values,space);preview.setAlphaF(replacement.alphaF());
    paint.color=replacement;paint.setInkPreview(preview);
    paint.pdfSource=processSource(space,base,channels,paint.color,paint.inkTint,preview);
    return true;
}
bool detachProcess(Paint &paint) {
    if (!processBase(paint,nullptr,nullptr,nullptr)) return false;
    const QColor preview=paint.inkColor();
    auto data=decode(paint.pdfSource,4096);
    auto samples=data.value("samples").toArray();
    auto sample=samples[0].toArray();
    // A linked preview has more precision than the ordinary SVG fill token.
    // Keep that exact snapshot so unlinking does not re-convert CMYK from RGB.
    sample[0]=previewSnapshot(preview);
    samples[0]=sample; data["samples"]=samples;
    data.remove("processBase"); data.remove("processChannels");
    paint.color=preview; paint.global.clear(); paint.inkTint=1; paint.inkPreview=QColor();
    paint.pdfSource=encode(data);
    return true;
}
namespace {
bool inkUnit(double value) { return std::isfinite(value) && value>=0 && value<=1; }
bool inkComponents(const Components &values, int channels) {
    return std::all_of(values.cbegin(),values.cend(),inkUnit) && (channels==4 || values[3]==0);
}
QJsonArray inkArray(const Components &values) {
    QJsonArray out; for (double value : values) out.append(value); return out;
}
bool readInkArray(const QJsonValue &value, Components *out) {
    const auto row=value.toArray(); if (row.size()!=4) return false;
    for (int i=0;i<4;++i) {
        if (!row[i].isDouble() || !inkUnit(row[i].toDouble())) return false;
        (*out)[i]=row[i].toDouble();
    }
    return true;
}
}
bool setInkGradient(Paint &paint, const InkGradient &recipe, const Colors &colors) {
    const int channels=colors.channels(recipe.space), size=recipe.stops.size();
    if (!paint.isGradient() || paint.interpolation!=QLatin1String("sRGB")
        || !colors.hasSpace(recipe.space) || recipe.space==QLatin1String("xyz") || (channels!=3 && channels!=4)
        || recipe.space.toUtf8().size()>512 || size<2 || size>4096
        || recipe.inks.size()>28 || recipe.intent<0 || recipe.intent>3) return false;
    QStringList names;
    for (const auto &ink : recipe.inks) {
        if (ink.name.isEmpty() || ink.name.toUtf8().size()>512 || names.contains(ink.name)
            || QStringList{"None","All","Cyan","Magenta","Yellow","Black"}.contains(ink.name)
            || !inkComponents(ink.base,channels)) return false;
        names.append(ink.name);
    }
    for (const auto &stop : recipe.stops) {
        if (!inkUnit(stop.offset) || !stop.color.isValid() || !inkUnit(stop.color.alphaF())
            || !inkUnit(stop.color.redF()) || !inkUnit(stop.color.greenF()) || !inkUnit(stop.color.blueF())
            || !inkComponents(stop.process,channels) || !inkComponents(stop.base,channels)
            || !inkUnit(stop.tint) || stop.inks.size()!=names.size()
            || !std::all_of(stop.inks.cbegin(),stop.inks.cend(),inkUnit)
            || stop.name.toUtf8().size()>512) return false;
        if (stop.name.isEmpty()) {
            if (stop.spot || stop.tint!=1 || stop.base!=Components{}) return false;
            continue;
        }
        const int ink=names.indexOf(stop.name);
        if (stop.spot ? ink<0 || recipe.inks[ink].base!=stop.base : ink>=0) return false;
        for (int c=0;c<4;++c) {
            const double expected=c>=channels ? 0 : stop.spot ? (channels==3 ? 1 : 0)
                : channels==3 ? 1-(1-stop.base[c])*stop.tint : stop.base[c]*stop.tint;
            if (std::abs(stop.process[c]-expected)>1e-12) return false;
        }
        for (int i=0;i<names.size();++i)
            if (std::abs(stop.inks[i]-(stop.spot && i==ink ? stop.tint : 0))>1e-12) return false;
    }
    QList<int> sorted; for (int i=0;i<size;++i) sorted.append(i);
    std::stable_sort(sorted.begin(),sorted.end(),[&](int a,int b){return recipe.stops[a].offset<recipe.stops[b].offset;});
    QList<GradientStop> previews;
    QJsonArray samples,processSamples,inkSamples,authored,stops,definitions,order;
    for (const auto &ink : recipe.inks) definitions.append(QJsonObject{{"name",ink.name},{"base",inkArray(ink.base)}});
    QList<int> position(size);
    for (int i=0;i<size;++i) {
        const int a=sorted[i],b=sorted[std::min(i+1,size-1)];
        const auto &first=recipe.stops[a],&last=recipe.stops[b];
        const double span=last.offset-first.offset;
        const int count=i+1<size ? std::min(std::clamp(int(std::ceil(span*256)),1,256),4096-int(previews.size())-(size-i-1)) : 1;
        if (count<1) return false;
        position[a]=i; authored.append(previews.size());
        QJsonArray tints; for (double tint : first.inks) tints.append(tint);
        stops.append(QJsonObject{{"offset",first.offset},{"color",QJsonArray{first.color.redF(),first.color.greenF(),first.color.blueF(),first.color.alphaF()}},
            {"process",inkArray(first.process)},{"inks",tints},{"name",first.name},{"base",inkArray(first.base)},{"tint",first.tint},{"spot",first.spot}});
        for (int j=0;j<count;++j) {
            const double t=double(j)/count;
            Components process{}; for (int c=0;c<4;++c) process[c]=first.process[c]*(1-t)+last.process[c]*t;
            Components composite=process; QJsonArray coverage;
            for (int k=0;k<recipe.inks.size();++k) {
                const double tint=first.inks[k]*(1-t)+last.inks[k]*t; coverage.append(tint);
                for (int c=0;c<channels;++c) {
                    const double base=recipe.inks[k].base[c];
                    composite[c]=channels==3 ? composite[c]*(1-tint*(1-base)) : 1-(1-composite[c])*(1-tint*base);
                }
            }
            const auto rgb=colors.convert(composite,recipe.space,QStringLiteral("rgb"),recipe.intent,recipe.bpc);
            QColor preview=j ? QColor::fromRgbF(unit(rgb[0]),unit(rgb[1]),unit(rgb[2])) : first.color;
            preview.setAlphaF(first.color.alphaF()*(1-t)+last.color.alphaF()*t);
            previews.append({first.offset+span*t,preview});
            QJsonArray sample{previewSnapshot(preview)}; for (double value : composite) sample.append(value);
            samples.append(sample); processSamples.append(inkArray(process)); inkSamples.append(coverage);
        }
    }
    bool identity=true; for (int i=0;i<size;++i) { order.append(position[i]); identity &= position[i]==i; }
    QJsonObject data{{"v",1},{"inkGradient",1},{"space",recipe.space},{"intent",recipe.intent},{"bpc",recipe.bpc},
        {"samples",samples},{"aiStops",authored},{"inkStops",stops},{"inkDefinitions",definitions},
        {"processSamples",processSamples},{"inkGradientSamples",inkSamples}};
    if (!identity) data["aiStopOrder"]=order;
    const QString source=encode(data); if (source.size()>8*1024*1024) return false;
    paint.stops=std::move(previews); paint.pdfSource=source; return true;
}
InkGradient readInkGradient(const Paint &paint, const Colors &colors) {
    const auto data=decode(paint.pdfSource);
    if (data.value("v").toDouble(-1)!=1 || data.value("inkGradient").toDouble(-1)!=1
        || !data.value("bpc").isBool() || !data.value("intent").isDouble()) return {};
    InkGradient recipe; recipe.space=data.value("space").toString(); recipe.bpc=data.value("bpc").toBool();
    recipe.intent=data.value("intent").toInt(-1); if (data.value("intent").toDouble()!=recipe.intent) return {};
    const auto definitions=data.value("inkDefinitions").toArray(),stops=data.value("inkStops").toArray();
    if (!data.value("inkDefinitions").isArray() || definitions.size()>28 || stops.size()<2 || stops.size()>4096) return {};
    for (const auto &entry : definitions) {
        const auto object=entry.toObject(); GradientInkDefinition ink; ink.name=object.value("name").toString();
        if (!readInkArray(object.value("base"),&ink.base)) return {};
        recipe.inks.append(ink);
    }
    QList<SourceInkStop> canonical;
    for (const auto &entry : stops) {
        const auto object=entry.toObject(); SourceInkStop stop;
        if (!object.value("offset").isDouble() || !object.value("tint").isDouble()
            || !object.value("spot").isBool() || !object.value("name").isString()
            || !readInkArray(object.value("process"),&stop.process) || !readInkArray(object.value("base"),&stop.base)) return {};
        stop.offset=object.value("offset").toDouble(); stop.tint=object.value("tint").toDouble();
        stop.spot=object.value("spot").toBool(); stop.name=object.value("name").toString();
        Components color{}; if (!readInkArray(object.value("color"),&color)) return {};
        stop.color=QColor::fromRgbF(color[0],color[1],color[2],color[3]);
        const auto inks=object.value("inks").toArray();
        if (!object.value("inks").isArray() || inks.size()!=recipe.inks.size()) return {};
        for (const auto &tint : inks) { if (!tint.isDouble() || !inkUnit(tint.toDouble())) return {}; stop.inks.append(tint.toDouble()); }
        canonical.append(stop);
    }
    QList<int> order;
    if (data.contains("aiStopOrder")) {
        const auto values=data.value("aiStopOrder").toArray(); QSet<int> used;
        if (values.size()!=canonical.size()) return {};
        for (const auto &value : values) {
            const int i=value.toInt(-1);
            if (!value.isDouble() || value.toDouble()!=i || i<0 || i>=canonical.size() || used.contains(i)) return {};
            order.append(i); used.insert(i);
        }
    } else for (int i=0;i<canonical.size();++i) order.append(i);
    for (int i : order) recipe.stops.append(canonical[i]);
    // Reconstruct all component/coverage planes and snapshots, not just the
    // authored markers. Any stale position, alpha, RGB sample, or ink recipe
    // invalidates the source as a whole. Geometry stays independent.
    Paint expected=paint;
    if (!setInkGradient(expected,recipe,colors) || expected.stops!=paint.stops || decode(expected.pdfSource)!=data) return {};
    const auto authored=data.value("aiStops").toArray();
    for (int i : order) recipe.authoredSamples.append(authored[i].toInt());
    for (const auto &row : data.value("processSamples").toArray()) {
        Components values{}; if (!readInkArray(row,&values)) return {}; recipe.processSamples.append(values);
    }
    for (const auto &row : data.value("inkGradientSamples").toArray()) {
        QList<double> values; for (const auto &value : row.toArray()) values.append(value.toDouble()); recipe.inkSamples.append(values);
    }
    return recipe;
}
PdfDeviceN::PaintData gradientInkData(const Paint &paint,const Colors &colors) {
    const auto recipe=readInkGradient(paint,colors);
    if (recipe.stops.isEmpty()) return {};
    auto process=std::make_shared<PdfDeviceN::SourceProcess>();
    process->space=recipe.space;process->channels=colors.channels(recipe.space);
    process->profile=colors.profileBytes(recipe.space);process->intent=recipe.intent;process->bpc=recipe.bpc;
    PdfDeviceN::PaintData out;
    QStringList inkNames;QJsonArray bases;
    for (const auto &ink:recipe.inks) {inkNames.append(ink.name);process->inkBases.append(ink.base);bases.append(inkArray(ink.base));}
    const QStringList conventional=process->channels==3 ? QStringList{"Red","Green","Blue"} : QStringList{"Cyan","Magenta","Yellow","Black"};
    for (const auto &name:conventional) {
        QString component=name;int suffix=2;
        while (inkNames.contains(component) || out.names.contains(component)) component=name+" "+QString::number(suffix++);
        out.names.append(component);
    }
    out.names.append(inkNames);out.process=process;
    for (int i=0;i<recipe.processSamples.size();++i) {
        QList<double> row;for (int c=0;c<process->channels;++c) row.append(recipe.processSamples[i][c]);
        row.append(recipe.inkSamples[i]);out.samples.append(row);
    }
    const QJsonObject identity{{"space",recipe.space},{"names",QJsonArray::fromStringList(out.names)},
        {"bases",bases},{"intent",recipe.intent},{"bpc",recipe.bpc}};
    out.definition="source-gradient-"+QString::fromLatin1(QCryptographicHash::hash(
        QJsonDocument(identity).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex());
    return out;
}
QList<ProcessStop> processGradientStops(const Paint &paint, const Colors &colors) {
    if (!paint.isGradient() || paint.interpolation != QLatin1String("sRGB") ||
        paint.stops.size() < 2 || paint.stops.size() > 4096)
        return {};
    const auto data = decode(paint.pdfSource, 8 * 1024 * 1024);
    const auto samples = data.value("samples").toArray();
    const auto authored = data.value("aiStops").toArray();
    const auto bindings = data.value("aiProcessStops").toArray();
    const QString space = data.value("space").toString();
    const int channels = colors.channels(space);
    if (data.value("v").toDouble(-1) != 1 || data.contains("spot") || data.contains("inkGradient") ||
        !colors.hasSpace(space) || (channels != 3 && channels != 4) ||
        samples.size() != paint.stops.size() || authored.size() < 2 ||
        authored.size() > samples.size() ||
        (data.contains("aiProcessStops") && bindings.size() != authored.size()))
        return {};
    QList<Components> values;
    for (int i = 0; i < samples.size(); ++i) {
        const auto row = samples[i].toArray();
        const auto &stop = paint.stops[i];
        const QColor saved(row.isEmpty() ? QString() : row[0].toString());
        if (row.size() != 5 || !saved.isValid() || saved.rgb() != stop.color.rgb() ||
            !std::isfinite(stop.offset) || stop.offset < 0 || stop.offset > 1 ||
            (i && stop.offset < paint.stops[i-1].offset))
            return {};
        Components sample{};
        for (int c = 0; c < 4; ++c) {
            sample[c] = row[c+1].toDouble(NAN);
            if (!std::isfinite(sample[c]) || sample[c] < 0 || sample[c] > 1)
                return {};
        }
        if (channels == 3 && sample[3] != 0)
            return {};
        values.append(sample);
    }
    QList<ProcessStop> result;
    for (int i = 0; i < authored.size(); ++i) {
        const int index = authored[i].toInt(-1);
        if (!authored[i].isDouble() || authored[i].toDouble() != index ||
            index < 0 || index >= samples.size() || (i && index <= result.last().sample) ||
            (data.contains("aiProcessStops") && !bindings[i].isObject()))
            return {};
        ProcessStop stop;
        stop.sample = index;
        const auto binding = bindings.isEmpty() ? QJsonObject() : bindings[i].toObject();
        if (!binding.isEmpty()) {
            stop.name = binding.value("name").toString();
            stop.channels = binding.value("channels").toInt();
            stop.tint = binding.value("tint").toDouble(NAN);
            const auto base = binding.value("base").toArray();
            if (stop.name.isEmpty() || stop.name.toUtf8().size() > 512 ||
                stop.channels != channels || base.size() != 4 ||
                !std::isfinite(stop.tint) || stop.tint < 0 || stop.tint > 1)
                return {};
            for (int c = 0; c < 4; ++c) {
                stop.base[c] = base[c].toDouble(NAN);
                if (!std::isfinite(stop.base[c]) || stop.base[c] < 0 || stop.base[c] > 1)
                    return {};
                const double expected = c >= channels ? 0 : channels == 3
                    ? 1 - (1 - stop.base[c]) * stop.tint : stop.base[c] * stop.tint;
                if (std::abs(expected - values[index][c]) > 1e-8)
                    return {};
            }
            if (channels == 3 && stop.base[3] != 0)
                return {};
        }
        result.append(stop);
    }
    if (result.first().sample != 0 || result.last().sample != samples.size()-1)
        return {};
    if (data.contains("aiStopOrder")) {
        const auto order=data.value("aiStopOrder").toArray();QSet<int> used;
        if (order.size()!=result.size()) return {};
        for (const auto &value:order) {
            const int i=value.toInt(-1);
            if (!value.isDouble() || value.toDouble()!=i || i<0 || i>=result.size() || used.contains(i)) return {};
            used.insert(i);
        }
    }
    for (int i = 1; i < result.size(); ++i) {
        const int a = result[i-1].sample, b = result[i].sample;
        const double span = paint.stops[b].offset - paint.stops[a].offset;
        if (span == 0 && b != a+1)
            return {};
        for (int j = a+1; j < b; ++j) {
            const double t = (paint.stops[j].offset - paint.stops[a].offset) / span;
            if (std::abs(paint.stops[j].color.alphaF() -
                         (paint.stops[a].color.alphaF()*(1-t) + paint.stops[b].color.alphaF()*t)) > 2./65535)
                return {};
            for (int c = 0; c < 4; ++c)
                if (std::abs(values[j][c] - (values[a][c]*(1-t) + values[b][c]*t)) > 1e-8)
                    return {};
        }
    }
    return result;
}
namespace {
// Canonical samples remain ordered for rendering/export. A permutation retains
// stable editing indices when a marker crosses another marker or is appended.
QList<int> authoringOrder(const QJsonObject &data, int count) {
    QList<int> order;
    if (!data.contains("aiStopOrder")) {
        for (int i=0;i<count;++i) order.append(i);
        return order;
    }
    const auto array=data.value("aiStopOrder").toArray();
    if (array.size()!=count) return {};
    QSet<int> used;
    for (const auto &value:array) {
        const int i=value.toInt(-1);
        if (!value.isDouble() || value.toDouble()!=i || i<0 || i>=count || used.contains(i)) return {};
        used.insert(i);order.append(i);
    }
    return order;
}
struct GradientRecipe {
    QList<GradientStop> stops;
    QList<Components> values;
    QList<QJsonObject> bindings;
    QJsonObject data;
    QString space;
};
GradientRecipe gradientRecipe(const Paint &paint, const Colors &colors) {
    GradientRecipe recipe;
    const auto canonical=processGradientStops(paint,colors);
    if (canonical.isEmpty()) return recipe;
    const auto data=decode(paint.pdfSource);
    const auto order=authoringOrder(data,canonical.size());
    if (order.isEmpty()) return recipe;
    recipe.data=data;recipe.space=data.value("space").toString();
    const auto samples=data.value("samples").toArray(),bindings=data.value("aiProcessStops").toArray();
    for (int i:order) {
        const int index=canonical[i].sample;
        Components value{};const auto sample=samples[index].toArray();
        for (int c=0;c<4;++c) value[c]=sample[c+1].toDouble();
        recipe.stops.append(paint.stops[index]);recipe.values.append(value);
        recipe.bindings.append(bindings.isEmpty() ? QJsonObject() : bindings[i].toObject());
    }
    return recipe;
}
bool rebuildGradient(Paint &paint, const GradientRecipe &recipe, const Colors &colors) {
    if (recipe.stops.size()<2 || recipe.stops.size()>4096) return false;
    QList<int> sorted;
    for (int i=0;i<recipe.stops.size();++i) sorted.append(i);
    std::stable_sort(sorted.begin(),sorted.end(),[&](int a,int b){return recipe.stops[a].offset<recipe.stops[b].offset;});
    QList<GradientStop> previews;QJsonArray samples,authored,bindings,order;
    QList<int> position(sorted.size());
    for (int i=0;i<sorted.size();++i) {
        const int a=sorted[i],b=sorted[std::min(i+1,int(sorted.size())-1)];
        const auto &first=recipe.stops[a],&last=recipe.stops[b];
        const double span=last.offset-first.offset;
        const int count=i+1<sorted.size() ? std::min(std::clamp(int(std::ceil(span*256)),1,256),4096-int(previews.size())-(int(sorted.size())-i-1)) : 1;
        if (count<1) return false;
        authored.append(previews.size());bindings.append(recipe.bindings[a]);position[a]=i;
        for (int j=0;j<count;++j) {
            const double t=double(j)/count;Components value{};
            for (int c=0;c<4;++c) value[c]=recipe.values[a][c]*(1-t)+recipe.values[b][c]*t;
            QColor preview=j ? colors.preview(value,recipe.space) : first.color;
            preview.setAlphaF(first.color.alphaF()*(1-t)+last.color.alphaF()*t);
            previews.append({first.offset+span*t,preview});
            QJsonArray sample{previewSnapshot(preview)};for (double component:value) sample.append(component);
            samples.append(sample);
        }
    }
    bool identity=true;
    for (int i=0;i<position.size();++i) {order.append(position[i]);identity &= position[i]==i;}
    auto data=recipe.data;data["samples"]=samples;data["aiStops"]=authored;data["aiProcessStops"]=bindings;
    if (identity) data.remove("aiStopOrder");else data["aiStopOrder"]=order;
    paint.stops=std::move(previews);paint.pdfSource=encode(data);return true;
}
QColor stopColorAt(const QList<GradientStop> &stops, double offset) {
    auto sorted=stops;
    std::stable_sort(sorted.begin(),sorted.end(),[](const auto &a,const auto &b){return a.offset<b.offset;});
    if (sorted.isEmpty()) return Qt::black;
    if (offset<sorted.first().offset) return sorted.first().color;
    for (int i=0;i+1<sorted.size();++i) {
        const auto &a=sorted[i],&b=sorted[i+1];
        if (offset>=b.offset) continue;
        const double t=(offset-a.offset)/(b.offset-a.offset);
        return QColor::fromRgbF(a.color.redF()*(1-t)+b.color.redF()*t,a.color.greenF()*(1-t)+b.color.greenF()*t,
                               a.color.blueF()*(1-t)+b.color.blueF()*t,a.color.alphaF()*(1-t)+b.color.alphaF()*t);
    }
    return sorted.last().color;
}
bool inkGradientSource(const Paint &paint) {
    return decode(paint.pdfSource).contains("inkGradient");
}
Components inkStopComposite(const SourceInkStop &stop,const InkGradient &recipe,int channels) {
    Components result=stop.process;
    for (int k=0;k<recipe.inks.size();++k) if (stop.inks[k]>0) for (int c=0;c<channels;++c)
        result[c]=channels==3 ? result[c]*(1-stop.inks[k]*(1-recipe.inks[k].base[c]))
            : 1-(1-result[c])*(1-stop.inks[k]*recipe.inks[k].base[c]);
    return result;
}
void refreshInkStop(SourceInkStop &stop,const InkGradient &recipe,const Colors &colors) {
    const auto rgb=colors.convert(inkStopComposite(stop,recipe,colors.channels(recipe.space)),
        recipe.space,QStringLiteral("rgb"),recipe.intent,recipe.bpc);
    stop.color=QColor::fromRgbF(unit(rgb[0]),unit(rgb[1]),unit(rgb[2]),stop.color.alphaF());
}
void clearInkStopLink(SourceInkStop &stop) {
    stop.name.clear();stop.base={};stop.tint=1;stop.spot=false;
}
bool usesInkPlane(const InkGradient &recipe,int ink) {
    for (const auto &stop:recipe.stops)
        if (stop.inks[ink]>0 || (stop.spot && stop.name==recipe.inks[ink].name)) return true;
    return false;
}
void pruneInkPlanes(InkGradient &recipe) {
    for (int k=recipe.inks.size()-1;k>=0;--k) if (!usesInkPlane(recipe,k)) {
        recipe.inks.removeAt(k);for (auto &stop:recipe.stops) stop.inks.removeAt(k);
    }
}
void resolveInkPlane(InkGradient &recipe,int ink,int channels,bool detach) {
    const auto definition=recipe.inks[ink];
    for (auto &stop:recipe.stops) {
        // Resolve just this ink into the original process condition. Other
        // named ink planes remain independent, including in unbound mixtures.
        if (stop.inks[ink]>0) for (int c=0;c<channels;++c)
            stop.process[c]=channels==3 ? stop.process[c]*(1-stop.inks[ink]*(1-definition.base[c]))
                : 1-(1-stop.process[c])*(1-stop.inks[ink]*definition.base[c]);
        stop.inks.removeAt(ink);
        if (stop.name==definition.name) {
            for (int c=0;c<channels;++c)
                stop.process[c]=channels==3 ? 1-(1-stop.base[c])*stop.tint : stop.base[c]*stop.tint;
            if (detach) clearInkStopLink(stop);
            else stop.spot=false;
        }
    }
    recipe.inks.removeAt(ink);
}
struct CachedAuthoring {
    QString source,interpolation,definitions;
    QList<GradientStop> stops;
    QList<int> samples;
    QList<ProcessStop> links;
    qsizetype bytes=0;
};
CachedAuthoring cachedAuthoring(const Paint &paint,const QString &definitions) {
    // Many controls query the same paint during one appearance notification.
    // Avoid reopening ICC profiles for every field and marker. Full stop,
    // source and profile equality also invalidates direct/non-UI mutations.
    static thread_local QList<CachedAuthoring> cache;
    for (int i=0;i<cache.size();++i) {
        const auto &entry=cache[i];
        if (entry.source==paint.pdfSource && entry.interpolation==paint.interpolation && entry.stops==paint.stops && entry.definitions==definitions) {
            if (i) cache.move(i,0);
            return cache.first();
        }
    }
    CachedAuthoring entry;entry.source=paint.pdfSource;entry.interpolation=paint.interpolation;entry.stops=paint.stops;entry.definitions=definitions;
    const Colors colors(definitions);
    if (inkGradientSource(paint)) {
        const auto recipe=readInkGradient(paint,colors);entry.samples=recipe.authoredSamples;
        for (int i=0;i<recipe.stops.size();++i) {
            const auto &stop=recipe.stops[i];ProcessStop link;
            link.sample=entry.samples[i];link.name=stop.name;link.base=stop.base;
            link.channels=colors.channels(recipe.space);link.tint=stop.tint;entry.links.append(link);
        }
    } else {
        const auto canonical=processGradientStops(paint,colors);
        const auto order=authoringOrder(decode(paint.pdfSource),canonical.size());
        for (int i:order) {entry.samples.append(canonical[i].sample);entry.links.append(canonical[i]);}
    }
    if (entry.samples.isEmpty()) for (int i=0;i<paint.stops.size();++i) entry.samples.append(i);
    entry.bytes=2*(entry.source.size()+entry.interpolation.size()+entry.definitions.size())+entry.samples.size()*sizeof(int)+entry.links.size()*sizeof(ProcessStop);
    for (const auto &stop : entry.stops) entry.bytes += stop.bytes();
    for (const auto &link:entry.links) entry.bytes+=2*link.name.size();
    constexpr qsizetype budget=8*1024*1024;
    if (entry.bytes<=budget) {
        cache.prepend(entry);qsizetype bytes=0;for (const auto &item:cache) bytes+=item.bytes;
        while (cache.size()>4 || bytes>budget) {bytes-=cache.last().bytes;cache.removeLast();}
    }
    return entry;
}
}
QList<int> gradientStopSamples(const Paint &paint, const QString &definitions) {
    QList<int> result;
    if (!paint.isGradient()) return result;
    if (!paint.pdfSource.isEmpty()) return cachedAuthoring(paint,definitions).samples;
    for (int i=0;i<paint.stops.size();++i) result.append(i);
    return result;
}
ProcessStop gradientStopLink(const Paint &paint,int index,const QString &definitions) {
    if (!paint.isGradient() || index<0) return {};
    if (paint.pdfSource.isEmpty()) {
        if (index>=paint.stops.size() || !paint.stops[index].hasInk()) return {};
        const auto &ink=*paint.stops[index].ink;
        ProcessStop link;link.sample=index;link.name=ink.name;link.base=ink.base;link.channels=ink.channels;link.tint=ink.tint;
        return link;
    }
    const auto cached=cachedAuthoring(paint,definitions);
    return index<cached.links.size() ? cached.links[index] : ProcessStop();
}
bool bindGradientStop(Paint &paint,int index,const QString &name,const QColor &base,bool spot,const QString &definitions) {
    if (!paint.isGradient() || index<0 || name.isEmpty() || name.toUtf8().size()>512 || !base.isValid()) return false;
    for (double value : {double(base.redF()),double(base.greenF()),double(base.blueF())})
        if (!std::isfinite(value) || value<0 || value>1) return false;
    if (paint.pdfSource.isEmpty()) {
        if (index>=paint.stops.size()) return false;
        auto ink=std::make_shared<GradientInk>();ink->name=name;ink->spot=spot;ink->space=QStringLiteral("rgb");ink->channels=3;
        ink->base={base.redF(),base.greenF(),base.blueF(),0};ink->preview=base;ink->preview.setAlphaF(1);
        auto &stop=paint.stops[index];const double alpha=stop.color.alphaF();stop.color=ink->preview;stop.color.setAlphaF(alpha);stop.ink=std::move(ink);
        return true;
    }
    const Colors colors(definitions);
    if (inkGradientSource(paint)) {
        auto recipe=readInkGradient(paint,colors);if (index>=recipe.stops.size()) return false;
        pruneInkPlanes(recipe);
        const int channels=colors.channels(recipe.space);
        const auto components=spot ? colors.exportSpotComponents(name,base,recipe.space) : colors.fromPreview(base,recipe.space);
        int ink=-1;
        for (int i=0;i<recipe.inks.size();++i) if (recipe.inks[i].name==name) ink=i;
        if (spot) {
            // Rebinding one marker must not silently recolour another marker
            // or an unbound mixture that uses the same ink definition.
            if (ink>=0 && recipe.inks[ink].base!=components) return false;
            if (ink<0) {
                ink=recipe.inks.size();recipe.inks.append({name,components});
                for (auto &stop:recipe.stops) stop.inks.append(0);
            }
        } else if (ink>=0) return false;
        auto &stop=recipe.stops[index];stop.name=name;stop.base=components;stop.tint=1;stop.spot=spot;
        stop.inks.fill(0);if (spot) stop.inks[ink]=1;
        stop.process=spot ? (channels==3 ? Components{1,1,1,0} : Components{}) : components;
        refreshInkStop(stop,recipe,colors);pruneInkPlanes(recipe);return setInkGradient(paint,recipe,colors);
    }
    if (spot) return false; // Source promotion also needs native ink-plane output.
    auto recipe=gradientRecipe(paint,colors);
    if (index>=recipe.stops.size()) return false;
    const int channels=colors.channels(recipe.space);const auto components=colors.fromPreview(base,recipe.space);
    QJsonArray values;for (double value:components) values.append(value);
    recipe.bindings[index]=QJsonObject{{"name",name},{"base",values},{"channels",channels},{"tint",1}};
    recipe.values[index]=components;
    const double alpha=recipe.stops[index].color.alphaF();recipe.stops[index].color=colors.preview(components,recipe.space);recipe.stops[index].color.setAlphaF(alpha);
    return rebuildGradient(paint,recipe,colors);
}
void setGradientStopColor(Paint &paint,int index,const QColor &color,bool keepAlpha,const QString &definitions) {
    if (!paint.isGradient() || index<0 || !color.isValid()) return;
    if (!inkUnit(color.redF()) || !inkUnit(color.greenF()) || !inkUnit(color.blueF())) return;
    if (paint.pdfSource.isEmpty()) {
        if (index>=paint.stops.size()) return;
        QColor next=color;if (keepAlpha) next.setAlphaF(paint.stops[index].color.alphaF());paint.stops[index].color=next;
        if (!paint.stops[index].hasInk()) paint.stops[index].ink.reset();
        return;
    }
    const Colors colors(definitions);
    if (inkGradientSource(paint)) {
        auto recipe=readInkGradient(paint,colors);if (index>=recipe.stops.size()) return;
        auto &stop=recipe.stops[index];QColor next=color;if (keepAlpha) next.setAlphaF(stop.color.alphaF());
        const auto a=stop.color.rgba64(),b=next.rgba64();stop.color=next;
        if (a.red()!=b.red() || a.green()!=b.green() || a.blue()!=b.blue()) {
            stop.process=colors.fromPreview(next,recipe.space);stop.inks.fill(0);clearInkStopLink(stop);
            refreshInkStop(stop,recipe,colors);
        }
        pruneInkPlanes(recipe);
        setInkGradient(paint,recipe,colors);return;
    }
    auto recipe=gradientRecipe(paint,colors);
    if (!recipe.stops.isEmpty()) {
        if (index>=recipe.stops.size()) return;
        const auto old=recipe.stops[index].color;QColor next=color;
        if (keepAlpha) next.setAlphaF(old.alphaF());
        if (next==old) return;
        const auto a=old.rgba64(),b=next.rgba64();
        if (a.red()!=b.red() || a.green()!=b.green() || a.blue()!=b.blue()) {
            recipe.values[index]=colors.fromPreview(next,recipe.space);recipe.bindings[index]=QJsonObject();
            const double alpha=next.alphaF();next=colors.preview(recipe.values[index],recipe.space);next.setAlphaF(alpha);
        }
        recipe.stops[index].color=next;rebuildGradient(paint,recipe,colors);return;
    }
    if (index>=paint.stops.size()) return;
    QColor next=color;if (keepAlpha) next.setAlphaF(paint.stops[index].color.alphaF());
    paint.stops[index].color=next;paint.pdfSource.clear();
}
void setGradientStopOffset(Paint &paint,int index,double offset,const QString &definitions) {
    if (!paint.isGradient() || index<0 || !std::isfinite(offset)) return;
    offset=std::clamp(offset,0.,1.);
    if (paint.pdfSource.isEmpty()) {if (index<paint.stops.size()) paint.stops[index].offset=offset;return;}
    const Colors colors(definitions);
    if (inkGradientSource(paint)) {
        auto recipe=readInkGradient(paint,colors);if (index>=recipe.stops.size()) return;
        recipe.stops[index].offset=offset;setInkGradient(paint,recipe,colors);return;
    }
    auto recipe=gradientRecipe(paint,colors);
    if (!recipe.stops.isEmpty()) {
        if (index>=recipe.stops.size()) return;
        if (recipe.stops[index].offset==offset) return;
        recipe.stops[index].offset=offset;rebuildGradient(paint,recipe,colors);return;
    }
    if (index>=paint.stops.size()) return;
    paint.stops[index].offset=offset;paint.pdfSource.clear();
}
int addGradientStop(Paint &paint,double offset,const QString &definitions) {
    if (!paint.isGradient() || !std::isfinite(offset)) return -1;
    offset=std::clamp(offset,0.,1.);
    if (paint.pdfSource.isEmpty()) {
        if (paint.stops.size()>=4096) return -1;
        paint.stops.append({offset,stopColorAt(paint.stops,offset)});return paint.stops.size()-1;
    }
    const Colors colors(definitions);
    if (inkGradientSource(paint)) {
        auto recipe=readInkGradient(paint,colors);
        if (recipe.stops.isEmpty() || recipe.stops.size()>=4096) return -1;
        QList<int> sorted;for (int i=0;i<recipe.stops.size();++i) sorted.append(i);
        std::stable_sort(sorted.begin(),sorted.end(),[&](int a,int b){return recipe.stops[a].offset<recipe.stops[b].offset;});
        int a=sorted.first(),b=a;
        for (int i:sorted) {if (recipe.stops[i].offset>offset) {b=i;break;}a=b=i;}
        const auto &first=recipe.stops[a],&last=recipe.stops[b];const double span=last.offset-first.offset;
        const double t=span>0 ? std::clamp((offset-first.offset)/span,0.,1.) : 0;
        SourceInkStop added;added.offset=offset;
        for (int c=0;c<4;++c) added.process[c]=first.process[c]*(1-t)+last.process[c]*t;
        for (int k=0;k<recipe.inks.size();++k) added.inks.append(first.inks[k]*(1-t)+last.inks[k]*t);
        added.color=first.color;added.color.setAlphaF(first.color.alphaF()*(1-t)+last.color.alphaF()*t);
        if (t>0 && t<1) refreshInkStop(added,recipe,colors);
        else added.color=t==1 ? last.color : first.color;
        const int index=recipe.stops.size();recipe.stops.append(added);
        return setInkGradient(paint,recipe,colors) ? index : -1;
    }
    auto recipe=gradientRecipe(paint,colors);
    if (!recipe.stops.isEmpty()) {
        if (recipe.stops.size()>=4096) return -1;
        QList<int> sorted;for (int i=0;i<recipe.stops.size();++i) sorted.append(i);
        std::stable_sort(sorted.begin(),sorted.end(),[&](int a,int b){return recipe.stops[a].offset<recipe.stops[b].offset;});
        int a=sorted.first(),b=a;
        for (int i:sorted) {if (recipe.stops[i].offset>offset) {b=i;break;}a=b=i;}
        const double span=recipe.stops[b].offset-recipe.stops[a].offset;
        const double t=span>0 ? std::clamp((offset-recipe.stops[a].offset)/span,0.,1.) : 0;
        Components value{};for (int c=0;c<4;++c) value[c]=recipe.values[a][c]*(1-t)+recipe.values[b][c]*t;
        QColor preview=colors.preview(value,recipe.space);preview.setAlphaF(recipe.stops[a].color.alphaF()*(1-t)+recipe.stops[b].color.alphaF()*t);
        const int index=recipe.stops.size();recipe.stops.append({offset,preview});recipe.values.append(value);recipe.bindings.append(QJsonObject());
        return rebuildGradient(paint,recipe,colors) ? index : -1;
    }
    if (paint.stops.size()>=4096) return -1;
    paint.stops.append({offset,stopColorAt(paint.stops,offset)});paint.pdfSource.clear();return paint.stops.size()-1;
}
bool removeGradientStop(Paint &paint,int index,const QString &definitions) {
    if (!paint.isGradient() || index<0) return false;
    if (paint.pdfSource.isEmpty()) {
        if (paint.stops.size()<=2 || index>=paint.stops.size()) return false;
        paint.stops.removeAt(index);return true;
    }
    const Colors colors(definitions);
    if (inkGradientSource(paint)) {
        auto recipe=readInkGradient(paint,colors);if (recipe.stops.size()<=2 || index>=recipe.stops.size()) return false;
        recipe.stops.removeAt(index);pruneInkPlanes(recipe);return setInkGradient(paint,recipe,colors);
    }
    auto recipe=gradientRecipe(paint,colors);
    if (!recipe.stops.isEmpty()) {
        if (recipe.stops.size()<=2 || index>=recipe.stops.size()) return false;
        recipe.stops.removeAt(index);recipe.values.removeAt(index);recipe.bindings.removeAt(index);return rebuildGradient(paint,recipe,colors);
    }
    if (paint.stops.size()<=2 || index>=paint.stops.size()) return false;
    paint.stops.removeAt(index);paint.pdfSource.clear();return true;
}
void reverseGradient(Paint &paint,const QString &definitions) {
    if (!paint.isGradient()) return;
    if (paint.pdfSource.isEmpty()) {
        for (auto &stop:paint.stops) stop.offset=1-stop.offset;
        std::reverse(paint.stops.begin(),paint.stops.end());return;
    }
    const Colors colors(definitions);
    if (inkGradientSource(paint)) {
        auto recipe=readInkGradient(paint,colors);if (recipe.stops.isEmpty()) return;
        for (auto &stop:recipe.stops) stop.offset=1-stop.offset;
        std::reverse(recipe.stops.begin(),recipe.stops.end());setInkGradient(paint,recipe,colors);return;
    }
    auto recipe=gradientRecipe(paint,colors);
    if (!recipe.stops.isEmpty()) {
        for (auto &stop:recipe.stops) stop.offset=1-stop.offset;
        std::reverse(recipe.stops.begin(),recipe.stops.end());std::reverse(recipe.values.begin(),recipe.values.end());std::reverse(recipe.bindings.begin(),recipe.bindings.end());
        rebuildGradient(paint,recipe,colors);return;
    }
    for (auto &stop:paint.stops) stop.offset=1-stop.offset;
    std::reverse(paint.stops.begin(),paint.stops.end());paint.pdfSource.clear();
}
bool retintGradientStop(Paint &paint,int index,double tint,const QString &definitions) {
    if (!paint.isGradient() || index<0 || !std::isfinite(tint) || tint<0 || tint>1) return false;
    if (paint.pdfSource.isEmpty()) {
        if (index>=paint.stops.size() || !paint.stops[index].hasInk()) return false;
        auto &stop=paint.stops[index];auto ink=std::make_shared<GradientInk>(*stop.ink);
        const Colors colors(definitions);if (!colors.hasSpace(ink->space) || colors.channels(ink->space)!=ink->channels) return false;
        Components values{};for (int c=0;c<ink->channels;++c) values[c]=ink->channels==3 ? 1-(1-ink->base[c])*tint : ink->base[c]*tint;
        ink->tint=tint;ink->preview=colors.preview(values,ink->space);
        const double alpha=stop.color.alphaF();stop.color=ink->preview;stop.color.setAlphaF(alpha);stop.ink=std::move(ink);return true;
    }
    const Colors colors(definitions);
    if (inkGradientSource(paint)) {
        auto recipe=readInkGradient(paint,colors);if (index>=recipe.stops.size() || recipe.stops[index].name.isEmpty()) return false;
        auto &stop=recipe.stops[index];stop.tint=tint;
        if (stop.spot) {
            for (int k=0;k<recipe.inks.size();++k) stop.inks[k]=recipe.inks[k].name==stop.name ? tint : 0;
        } else {
            const int channels=colors.channels(recipe.space);
            for (int c=0;c<4;++c) stop.process[c]=c>=channels ? 0 : channels==3 ? 1-(1-stop.base[c])*tint : stop.base[c]*tint;
        }
        refreshInkStop(stop,recipe,colors);return setInkGradient(paint,recipe,colors);
    }
    auto recipe=gradientRecipe(paint,colors);
    if (index>=recipe.stops.size() || recipe.bindings[index].isEmpty()) return false;
    auto &binding=recipe.bindings[index];const auto base=binding.value("base").toArray();const int channels=binding.value("channels").toInt();
    if (binding.value("tint").toDouble()==tint) return true;
    for (int c=0;c<4;++c) recipe.values[index][c]=c>=channels ? 0 : channels==3 ? 1-(1-base[c].toDouble())*tint : base[c].toDouble()*tint;
    const double alpha=recipe.stops[index].color.alphaF();recipe.stops[index].color=colors.preview(recipe.values[index],recipe.space);recipe.stops[index].color.setAlphaF(alpha);
    binding["tint"]=tint;return rebuildGradient(paint,recipe,colors);
}
bool detachGradientStop(Paint &paint,int index,const QString &definitions) {
    if (!paint.isGradient() || index<0) return false;
    if (paint.pdfSource.isEmpty()) {
        if (index>=paint.stops.size() || !paint.stops[index].hasInk()) return false;
        paint.stops[index].ink.reset();return true;
    }
    const Colors colors(definitions);
    if (inkGradientSource(paint)) {
        auto recipe=readInkGradient(paint,colors);if (index>=recipe.stops.size() || recipe.stops[index].name.isEmpty()) return false;
        auto &stop=recipe.stops[index];stop.process=inkStopComposite(stop,recipe,colors.channels(recipe.space));
        stop.inks.fill(0);clearInkStopLink(stop);pruneInkPlanes(recipe);
        return setInkGradient(paint,recipe,colors);
    }
    const auto canonical=processGradientStops(paint,colors);
    auto data=decode(paint.pdfSource);const auto order=authoringOrder(data,canonical.size());
    if (index>=order.size() || canonical[order[index]].name.isEmpty()) return false;
    auto bindings=data.value("aiProcessStops").toArray();bindings[order[index]]=QJsonObject();data["aiProcessStops"]=bindings;
    paint.pdfSource=encode(data);return true;
}
bool renameGradientInk(Paint &paint,const QString &before,const QString &after,const QString &definitions) {
    if (before.isEmpty() || after.isEmpty() || after.toUtf8().size()>512) return false;
    const Colors colors(definitions);auto recipe=readInkGradient(paint,colors);
    if (recipe.stops.isEmpty()) return false;
    bool changed=false;
    for (const auto &ink:recipe.inks) if (ink.name==after && before!=after) return false;
    for (const auto &stop:recipe.stops) if (stop.name==after && before!=after) return false;
    for (auto &ink:recipe.inks) if (ink.name==before) {ink.name=after;changed=true;}
    for (auto &stop:recipe.stops) if (stop.name==before) {stop.name=after;changed=true;}
    return changed && setInkGradient(paint,recipe,colors);
}
bool setGradientInkSpot(Paint &paint,const QString &name,bool spot,const QString &definitions) {
    if (name.isEmpty()) return false;
    const Colors colors(definitions);auto recipe=readInkGradient(paint,colors);
    if (recipe.stops.isEmpty()) return false;
    pruneInkPlanes(recipe);const int channels=colors.channels(recipe.space);
    int ink=-1;for (int k=0;k<recipe.inks.size();++k) if (recipe.inks[k].name==name) ink=k;
    if (!spot && ink>=0) {
        resolveInkPlane(recipe,ink,channels,false);return setInkGradient(paint,recipe,colors);
    }
    bool found=false;Components base{};
    for (const auto &stop:recipe.stops) if (stop.name==name) {
        if (found && base!=stop.base) return false;
        found=true;base=stop.base;
    }
    if (!found) return spot && ink>=0;
    if (!spot || ink>=0) return true;
    ink=recipe.inks.size();recipe.inks.append({name,base});
    for (auto &stop:recipe.stops) {
        stop.inks.append(0);
        if (stop.name!=name) continue;
        stop.process=channels==3 ? Components{1,1,1,0} : Components{};
        stop.inks[ink]=stop.tint;stop.spot=true;
    }
    return setInkGradient(paint,recipe,colors);
}
QStringList processGradientNames(const Paint &paint, const QString &definitions) {
    if (!paint.isGradient()) return {};
    QStringList names;
    if (paint.pdfSource.isEmpty()) {
        for (const auto &stop : paint.stops)
            if (stop.hasInk() && !names.contains(stop.ink->name)) names.append(stop.ink->name);
        return names;
    }
    const Colors colors(definitions);
    if (inkGradientSource(paint)) {
        const auto recipe=readInkGradient(paint,colors);
        for (const auto &stop:recipe.stops) if (!stop.name.isEmpty() && !names.contains(stop.name)) names.append(stop.name);
        for (int k=0;k<recipe.inks.size();++k) if (usesInkPlane(recipe,k) && !names.contains(recipe.inks[k].name)) names.append(recipe.inks[k].name);
        return names;
    }
    for (const auto &stop : processGradientStops(paint, colors))
        if (!stop.name.isEmpty() && !names.contains(stop.name))
            names.append(stop.name);
    return names;
}
bool updateProcessGradient(Paint &paint, const QString &name, const QColor &replacement,
                           bool detach, const QString &definitions) {
    if (!paint.isGradient() || (!detach && !replacement.isValid()))
        return false;
    if (!detach) for (double value : {double(replacement.redF()),double(replacement.greenF()),double(replacement.blueF())})
        if (!std::isfinite(value) || value<0 || value>1) return false;
    if (paint.pdfSource.isEmpty()) {
        bool changed = false;
        for (auto &stop : paint.stops) {
            if (!stop.hasInk() || stop.ink->name != name) continue;
            if (detach) stop.ink.reset();
            else {
                auto ink = std::make_shared<GradientInk>(*stop.ink);
                ink->space = QStringLiteral("rgb"); ink->channels = 3;
                ink->base = {replacement.redF(), replacement.greenF(), replacement.blueF(), 0};
                ink->preview = QColor::fromRgbF(1-(1-ink->base[0])*ink->tint,
                    1-(1-ink->base[1])*ink->tint, 1-(1-ink->base[2])*ink->tint);
                const double alpha = stop.color.alphaF(); stop.color = ink->preview; stop.color.setAlphaF(alpha);
                stop.ink = std::move(ink);
            }
            changed = true;
        }
        return changed;
    }
    const Colors colors(definitions);
    if (inkGradientSource(paint)) {
        auto recipe=readInkGradient(paint,colors);if (recipe.stops.isEmpty()) return false;
        int ink=-1;for (int k=0;k<recipe.inks.size();++k) if (recipe.inks[k].name==name) ink=k;
        bool changed=false;
        if (detach && ink>=0) {resolveInkPlane(recipe,ink,colors.channels(recipe.space),true);changed=true;}
        else if (!detach && ink>=0) {
            const auto base=colors.exportSpotComponents(name,replacement,recipe.space);recipe.inks[ink].base=base;
            for (auto &stop:recipe.stops) {
                if (stop.name==name) stop.base=base;
                if (stop.inks[ink]>0 || stop.name==name) refreshInkStop(stop,recipe,colors);
            }
            changed=true;
        }
        if (ink<0) for (auto &stop:recipe.stops) if (stop.name==name) {
            if (detach) clearInkStopLink(stop);
            else {
                stop.base=colors.fromPreview(replacement,recipe.space);const int channels=colors.channels(recipe.space);
                for (int c=0;c<4;++c) stop.process[c]=c>=channels ? 0 : channels==3 ? 1-(1-stop.base[c])*stop.tint : stop.base[c]*stop.tint;
                refreshInkStop(stop,recipe,colors);
            }
            changed=true;
        }
        if (!changed) return false;
        pruneInkPlanes(recipe);return setInkGradient(paint,recipe,colors);
    }
    auto stops = processGradientStops(paint, colors);
    if (stops.isEmpty())
        return false;
    auto data = decode(paint.pdfSource, 8 * 1024 * 1024);
    auto bindings = data.value("aiProcessStops").toArray();
    auto samples = data.value("samples").toArray();
    QString space = data.value("space").toString();
    const bool allChanged=std::all_of(stops.cbegin(),stops.cend(),[&](const auto &stop){return stop.name==name;});
    if (!detach && allChanged) {
        space=QStringLiteral("rgb"); data["space"]=space;
        for (auto &stop:stops) stop.channels=3;
    }
    bool changed = false;
    for (int i = 0; i < stops.size(); ++i) {
        auto &stop = stops[i];
        if (stop.name != name)
            continue;
        changed = true;
        if (detach) {
            bindings[i] = QJsonObject();
            continue;
        }
        stop.base = colors.fromPreview(replacement, space);
        QJsonArray base;
        QJsonArray sample{samples[stop.sample].toArray().first()};
        for (int c = 0; c < 4; ++c) {
            base.append(stop.base[c]);
            sample.append(c >= stop.channels ? 0 : stop.channels == 3
                ? 1 - (1-stop.base[c])*stop.tint : stop.base[c]*stop.tint);
        }
        auto binding = bindings[i].toObject();
        binding["base"] = base; binding["channels"]=stop.channels;
        bindings[i] = binding;
        samples[stop.sample] = sample;
    }
    if (!changed)
        return false;
    if (!detach) {
        for (int i = 1; i < stops.size(); ++i) {
            const int a = stops[i-1].sample, b = stops[i].sample;
            const auto first = samples[a].toArray(), last = samples[b].toArray();
            const double span = paint.stops[b].offset - paint.stops[a].offset;
            for (int j = a; j <= b; ++j) {
                const double t = span>0 ? (paint.stops[j].offset-paint.stops[a].offset)/span : (j==b ? 1 : 0);
                Components value{};
                for (int c = 0; c < 4; ++c)
                    value[c] = first[c+1].toDouble()*(1-t) + last[c+1].toDouble()*t;
                QColor preview = colors.preview(value, space);
                preview.setAlphaF(paint.stops[j].color.alphaF());
                paint.stops[j].color = preview;
                QJsonArray sample{previewSnapshot(preview)};
                for (double component : value) sample.append(component);
                samples[j] = sample;
            }
        }
        data["samples"] = samples;
    }
    data["aiProcessStops"] = bindings;
    paint.pdfSource = encode(data);
    return true;
}
QString inkDefinition(const QString &name, const QColor &base, const QList<QColor> &samples, const QString &alternate) {
    if (samples.size() != 257 || name.toUtf8().size() > 512)
        return {};
    QJsonArray values;
    for (const auto &c : samples)
        values.append(QJsonArray{c.redF(), c.greenF(), c.blueF()});
    QJsonObject ink{{"v", 1}, {"name", name}, {"base", base.name()}, {"samples", values}};
    if (!alternate.isEmpty() && alternate.size() <= 4096) ink["alternate"] = alternate;
    const auto data = encode(ink);
    return QStringLiteral("<omavector:pdf-ink id=\"pdfink-%1\" data=\"%2\"/>")
        .arg(QString::fromLatin1(QCryptographicHash::hash(data.toLatin1(), QCryptographicHash::Sha256).toHex()), data);
}
QString profileId(const QByteArray &profile) {
    return "pdfcs-" + QString::fromLatin1(QCryptographicHash::hash(profile, QCryptographicHash::Sha256).toHex());
}
QString profileDefinition(const QByteArray &profile) {
    return QStringLiteral("<omavector:pdf-space id=\"%1\" data=\"%2\"/>")
        .arg(profileId(profile), QString::fromLatin1(profile.toBase64()));
}
QMap<QString, QString> profileDefinitions(const QString &definitions) {
    QMap<QString, QString> result;
    QXmlStreamReader r("<defs xmlns:omavector=\"https://omavector.app/ns\">" + definitions + "</defs>");
    qsizetype total = 0;
    while (!r.atEnd()) {
        r.readNext();
        if (!r.isStartElement() || !definitionElement(r,"pdf-space"))
            continue;
        const QString id = r.attributes().value("id").toString(), encoded = r.attributes().value("data").toString();
        if (result.size() >= 64 || encoded.size() > 24 * 1024 * 1024 || total + encoded.size() > 88 * 1024 * 1024)
            continue;
        total += encoded.size();
        const auto raw = QByteArray::fromBase64Encoding(encoded.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
        if (raw && raw.decoded.size() >= 128 && raw.decoded.size() <= 16 * 1024 * 1024 && id == profileId(raw.decoded))
            result.insert(id, profileDefinition(raw.decoded));
    }
    return result;
}
QMap<QString, QString> retainedDefinitions(const QString &definitions) {
    auto result = profileDefinitions(definitions);
    const auto deviceN=PdfDeviceN::definitions(definitions);
    for(auto it=deviceN.begin();it!=deviceN.end();++it)result.insert(it.key(),PdfDeviceN::definition(it.value()));
    int remaining = 60;
    QXmlStreamReader reader("<defs xmlns:omavector=\"https://omavector.app/ns\">" + definitions + "</defs>");
    while (!reader.atEnd() && remaining > 0) {
        reader.readNext();
        if (!reader.isStartElement() || !definitionElement(reader,"pdf-ink"))
            continue;
        --remaining;
        const auto data = reader.attributes().value("data").toString();
        const auto ink = decode(data, 32768);
        if (ink.value("v").toInt() != 1 || ink.value("name").toString().toUtf8().size() > 512 ||
            ink.value("samples").toArray().size() != 257)
            continue;
        const QString id =
            "pdfink-" +
            QString::fromLatin1(QCryptographicHash::hash(data.toLatin1(), QCryptographicHash::Sha256).toHex());
        result.insert(id, QStringLiteral("<omavector:pdf-ink id=\"%1\" data=\"%2\"/>").arg(id, data));
    }
    return result;
}
bool spotCmyk(const QString &name, const QColor &base, const QString &definitions, QColor *out, bool *rgbAlternate) {
    if (rgbAlternate) *rgbAlternate=false;
    QXmlStreamReader reader("<defs xmlns:omavector=\"https://omavector.app/ns\">" + definitions + "</defs>");
    int remaining = 60;
    while (!reader.atEnd() && remaining > 0) {
        reader.readNext();
        if (!reader.isStartElement() || !definitionElement(reader,"pdf-ink")) continue;
        --remaining;
        const auto ink = decode(reader.attributes().value("data").toString(), 32768);
        if (ink.value("v").toInt() != 1 || ink.value("name").toString() != name || QColor(ink.value("base").toString()) != base) continue;
        Paint paint = Paint::solid(base); paint.pdfSource = ink.value("alternate").toString();
        if (sourceCmyk(paint, out, definitions)) return true;
        // Illustrator's RGB spot definition also carries an explicit CMYK
        // alternate. It is independent of the RGB preview/profile and only
        // supplies the named ink's print alternate, never an RGB paint's inks.
        const auto original=decode(paint.pdfSource,4096);
        const auto alternate=original.value("alternateCmyk").toArray(), samples=original.value("samples").toArray();
        if (original.value("v").toInt()!=1 || alternate.size()!=4 || samples.size()!=1 || samples.first().toArray().size()!=5
            || QColor(samples.first().toArray().first().toString())!=base) continue;
        const QString space=original.value("space").toString();
        if (space!=QLatin1String("rgb")) { Colors colors(definitions); if (!colors.hasSpace(space) || colors.channels(space)!=3) continue; }
        std::array<double,4> values{}; bool valid=true;
        for (int i=0; i<4; ++i) { values[i]=alternate[i].toDouble(NAN); valid &= std::isfinite(values[i]) && values[i]>=0 && values[i]<=1; }
        if (valid) { *out=QColor::fromCmykF(values[0],values[1],values[2],values[3]); if (rgbAlternate) *rgbAlternate=true; return true; }
    }
    return false;
}
bool sourceCmyk(const Paint &p, QColor *out, const QString &definitions) {
    if (p.kind!=Paint::Color) return false;
    QList<QColor> colors; if (!sourceCmykColors(p,&colors,definitions) || colors.size()!=1) return false;
    *out=colors.first(); return true;
}
bool sourceCmykColors(const Paint &p, QList<QColor> *out, const QString &definitions) {
    if ((p.kind!=Paint::Color && !p.isGradient()) || p.pdfSource.isEmpty() || p.pdfSource.size()>8*1024*1024) return false;
    const auto data = decode(p.pdfSource, 8*1024*1024);
    const auto samples = data.value("samples").toArray();
    const int count=p.kind==Paint::Color ? 1 : p.stops.size();
    if (data.value("v").toInt() != 1 || data.contains("spot") || samples.size()!=count || count<1 || count>4096) return false;
    const QString space = data.value("space").toString();
    if (space != QLatin1String("cmyk")) {
        if (!space.startsWith(QLatin1String("pdfcs-")) || definitions.isEmpty()) return false;
        // ICC-backed process paints keep their four inks too. Cache the
        // definitions per render thread rather than reopening a profile for
        // every path; RGB source arrays also have four storage slots.
        static thread_local QString cachedDefinitions;
        static thread_local std::unique_ptr<Colors> cachedColors;
        if (!cachedColors || cachedDefinitions != definitions) {
            cachedColors = std::make_unique<Colors>(definitions);
            cachedDefinitions = definitions;
        }
        if (!cachedColors->hasSpace(space) || cachedColors->channels(space) != 4) return false;
    }
    QList<QColor> colors;
    for (int i=0; i<count; ++i) {
        const auto row=samples[i].toArray(); const QColor now=p.kind==Paint::Color ? p.inkColor() : p.stops[i].color;
        const QColor saved(row.isEmpty() ? QString() : row[0].toString());
        if (row.size()!=5 || !saved.isValid() || saved.rgb()!=now.rgb()) return false;
        std::array<float,4> v{};
        for (int c=0; c<4; ++c) {
            const double x=row[c+1].toDouble(NAN); if (!std::isfinite(x) || x<0 || x>1) return false; v[c]=float(x);
        }
        colors.append(QColor::fromCmykF(v[0],v[1],v[2],v[3],now.alphaF()));
    }
    *out=colors; return true;
}
bool sameRgbSpace(const QString &a,const QString &b,const QString &definitions) {
    static thread_local QString previous;
    static thread_local QMap<QString,QColorSpace> spaces;
    if(spaces.isEmpty() || previous!=definitions) {
        previous=definitions;spaces={{"rgb",QColorSpace(QColorSpace::SRgb)},{"linearRGB",QColorSpace(QColorSpace::SRgbLinear)}};
        const auto profiles=profileDefinitions(definitions);
        for(auto it=profiles.cbegin();it!=profiles.cend();++it) {
            QXmlStreamReader reader(QStringLiteral("<defs xmlns:omavector=\"https://omavector.app/ns\">")+it.value()+QStringLiteral("</defs>"));
            while(!reader.atEnd()) {
                reader.readNext();
                if(reader.isStartElement() && definitionElement(reader,"pdf-space"))
                    spaces.insert(it.key(),QColorSpace::fromIccProfile(QByteArray::fromBase64(reader.attributes().value("data").toString().toLatin1())));
            }
        }
    }
    const auto first=spaces.value(a),second=spaces.value(b);
    return first.isValid() && second.isValid() && first==second;
}
bool sourceRgb(const Paint &p, Components *out, const QString &definitions) {
    if (p.kind!=Paint::Color || p.pdfSource.isEmpty() || p.pdfSource.size()>4096) return false;
    const auto data=decode(p.pdfSource,4096);
    const auto samples=data.value("samples").toArray();
    if (data.value("v").toDouble(-1)!=1 || data.contains("spot") || data.contains("tints") || samples.size()!=1) return false;
    const QString space=data.value("space").toString();
    if (space!=QLatin1String("rgb")) {
        if (!space.startsWith(QLatin1String("pdfcs-")) || definitions.isEmpty()) return false;
        static thread_local QString previous;
        static thread_local QMap<QString,QString> profiles;
        static thread_local QMap<QString,bool> matches;
        if (previous!=definitions) {
            previous=definitions; profiles=profileDefinitions(definitions); matches.clear();
        }
        if (!profiles.contains(space)) return false;
        if (!matches.contains(space)) {
            QXmlStreamReader reader(QStringLiteral("<defs xmlns:omavector=\"https://omavector.app/ns\">")+profiles.value(space)+QStringLiteral("</defs>"));
            QByteArray bytes;
            while (!reader.atEnd()) {
                reader.readNext();
                if (reader.isStartElement() && definitionElement(reader,"pdf-space"))
                    bytes=QByteArray::fromBase64(reader.attributes().value("data").toString().toLatin1());
            }
            // Profile definitions have already passed the size/hash checks.
            // Compare colourimetry and transfer curves, not a descriptive name.
            matches.insert(space,!reader.hasError() && !bytes.isEmpty()
                && QColorSpace::fromIccProfile(bytes)==QColorSpace(QColorSpace::SRgb));
        }
        if (!matches.value(space)) return false;
    }
    const auto row=samples.first().toArray();
    const QColor saved(row.isEmpty()?QString():row.first().toString());
    if (row.size()!=5 || !saved.isValid() || !p.inkColor().isValid() || saved.rgb()!=p.inkColor().rgb()) return false;
    Components values{};
    for (int i=0;i<4;++i) {
        values[i]=row[i+1].toDouble(NAN);
        if (!std::isfinite(values[i]) || values[i]<0 || values[i]>1) return false;
    }
    if (values[3]!=0) return false;
    if (out) *out=values;
    return true;
}
QString renameInkData(const QString &data, const QString &before, const QString &after) {
    const auto renamed=PdfDeviceN::rename(data,before,after);
    auto meta = decode(renamed, 128 * 1024 * 1024);
    bool changed = false;
    if (meta.value("spot").toString() == before) { meta["spot"] = after; changed = true; }
    auto process = meta.value("aiProcessStops").toArray();
    for (int i = 0; i < process.size(); ++i) {
        auto stop = process[i].toObject();
        if (stop.value("name").toString() == before) {
            stop["name"] = after; process[i] = stop; changed = true;
        }
    }
    if (!process.isEmpty()) meta["aiProcessStops"] = process;
    return changed ? encode(meta) : renamed;
}
QString renamedInkDefinitions(const QString &definitions, const QString &before, const QString &after) {
    QString result = definitions;
    const auto retained = retainedDefinitions(definitions);
    for (const auto &xml : retained) {
        QXmlStreamReader reader("<defs xmlns:omavector=\"https://omavector.app/ns\">" + xml + "</defs>");
        reader.readNextStartElement();
        reader.readNextStartElement();
        if (!definitionElement(reader,"pdf-ink"))
            continue;
        auto data = decode(reader.attributes().value("data").toString(), 32768);
        if (data.value("name").toString() != before)
            continue;
        data["name"] = after;
        const auto encoded = encode(data);
        const auto id =
            "pdfink-" +
            QString::fromLatin1(QCryptographicHash::hash(encoded.toLatin1(), QCryptographicHash::Sha256).toHex());
        const auto replacement = QStringLiteral("<omavector:pdf-ink id=\"%1\" data=\"%2\"/>").arg(id, encoded);
        if (result.contains(xml))
            result.replace(xml, replacement);
        else
            result += replacement;
    }
    return result;
}
QString copyContext(const Node *node) {
    QJsonObject context;
    for (const Node *p = node->parent; p; p = p->parent) {
        const auto meta = decode(p->extraAttrs.value("omavector:pdf-group"), 4096);
        if (meta.isEmpty())
            continue;
        if (context.isEmpty())
            context = meta;
        if (meta.value("isolated").toBool() && !meta.value("space").toString().isEmpty())
            return group(meta.value("space").toString(), true, false, context.value("intent").toInt(1),
                         context.value("bpc").toBool(true));
    }
    return context.isEmpty()
               ? QString()
               : group("rgb", true, false, context.value("intent").toInt(1), context.value("bpc").toBool(true));
}
QString profilesFor(const QString &definitions, const QList<const Node *> &nodes, const QStringList &contexts, QStringList *inkNames) {
    QSet<QString> used, inks;
    const Colors colors(definitions);
    const auto add = [&](const QString &data) {
        const auto meta = decode(data, 128 * 1024 * 1024);
        used.insert(meta.value("space").toString());
        used.insert(meta.value("deviceN").toString());
        for(const auto &name:PdfDeviceN::names(data))inks.insert(name);
        inks.insert(meta.value("spot").toString());
    };
    const auto addPaint = [&](const Paint &paint) {
        add(paint.pdfSource); inks.insert(paint.global);
        const auto recipe=readInkGradient(paint,colors);
        for (const auto &ink : recipe.inks) inks.insert(ink.name);
        for (const auto &stop : recipe.stops) if (!stop.name.isEmpty()) inks.insert(stop.name);
        for (const auto &stop : paint.stops) if (stop.hasInk()) {
            used.insert(stop.ink->space); inks.insert(stop.ink->name);
        }
    };
    std::function<void(const Node *, int)> collect = [&](const Node *n, int depth) {
        if (depth > 128)
            return;
        add(n->extraAttrs.value("omavector:pdf-group"));
        add(n->extraAttrs.value("omavector:pdf-context"));
        add(n->extraAttrs.value("omavector:pdf-image-source"));
        add(copyContext(n));
        addPaint(n->style.fill);
        addPaint(n->style.stroke.paint);
        for (const auto &run : n->text.runs) add(run.props.value(QStringLiteral("fillSource")).toString());
        if (n->text.terminalProps) add(n->text.terminalProps->value(QStringLiteral("fillSource")).toString());
        for (const auto &row : n->style.extras) {
            addPaint(row.activePaint());
        }
        for (const auto &part : n->overrides) {
            if (part.fill) {
                addPaint(*part.fill);
            }
            if (part.stroke) {
                addPaint(*part.stroke);
            }
        }
        for (const auto &child : n->children)
            collect(child.get(), depth + 1);
    };
    for (const Node *n : nodes)
        collect(n, 0);
    QString out;
    for (const auto &context : contexts)
        add(context);
    if(inkNames)*inkNames=inks.values();
    auto available = profileDefinitions(definitions);
    const auto deviceN=PdfDeviceN::definitions(definitions);
    for(auto it=deviceN.begin();it!=deviceN.end();++it)available.insert(it.key(),PdfDeviceN::definition(it.value()));
    for (const auto &id : used)
        out += available.value(id);
    QXmlStreamReader reader("<defs xmlns:omavector=\"https://omavector.app/ns\">" + definitions + "</defs>");
    qsizetype copied = 0;
    while (!reader.atEnd()) {
        reader.readNext();
        if (!reader.isStartElement() || !definitionElement(reader,"pdf-ink"))
            continue;
        const auto data = reader.attributes().value("data").toString();
        const auto ink = decode(data, 32768);
        if (ink.value("v").toInt() == 1 && inks.contains(ink.value("name").toString()) &&
            copied + data.size() <= 2 * 1024 * 1024) {
            out += QStringLiteral("<omavector:pdf-ink id=\"pdfink-%1\" data=\"%2\"/>")
                       .arg(QString::fromLatin1(
                                QCryptographicHash::hash(data.toLatin1(), QCryptographicHash::Sha256).toHex()),
                            data);
            copied += data.size();
        }
    }
    return out;
}
struct Colors::Data {
    QString pressWorkingSpace;
    QString definitions;
    struct Profile {
        cmsHPROFILE handle = nullptr;
        int channels = 0;
        QByteArray bytes;
    };
    QMap<QString, Profile> profiles;
    mutable std::map<std::tuple<QString, QString, int, bool>, cmsHTRANSFORM> transforms;
    mutable QHash<QString, QJsonObject> sources;
    mutable QHash<QString, Calibrated> calibrated;
    mutable QHash<QString, bool> rawProcess;
    const Calibrated &calibration(const QString &space) const {
        auto it = calibrated.constFind(space);
        if (it == calibrated.cend()) {
            if (calibrated.size() >= 64)
                calibrated.clear();
            it = calibrated.insert(space, Calibrated(space));
        }
        return it.value();
    }
    // Keep both component planes and coverage for one maximum-size source image.
    mutable QCache<QString, QImage> imagePlanes{160 * 1024};
    mutable QCache<QString, PdfDeviceN::ImageData> inkImages{64 * 1024};
    ~Data() {
        for (const auto &t : transforms)
            if (t.second)
                cmsDeleteTransform(t.second);
        for (const auto &p : profiles)
            if (p.handle)
                cmsCloseProfile(p.handle);
    }
};
Colors::Colors(const QString &definitions, const QString &pressWorkingSpace) : d(std::make_unique<Data>()) {
    d->pressWorkingSpace = pressWorkingSpace;
    d->definitions = definitions;
    d->profiles.insert("rgb", {cmsCreate_sRGBProfile(), 3});
    d->profiles.insert("xyz", {cmsCreateXYZProfile(), 3});
    QXmlStreamReader r("<defs xmlns:omavector=\"https://omavector.app/ns\">" + definitions + "</defs>");
    qsizetype total = 0;
    while (!r.atEnd()) {
        r.readNext();
        if (!r.isStartElement() || !definitionElement(r,"pdf-space"))
            continue;
        const QString id = r.attributes().value("id").toString(), encoded = r.attributes().value("data").toString();
        if (d->profiles.size() >= 66 || encoded.size() > 24 * 1024 * 1024 || total + encoded.size() > 88 * 1024 * 1024)
            continue;
        total += encoded.size();
        const auto raw = QByteArray::fromBase64Encoding(encoded.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
        if (!raw || raw.decoded.size() < 128 || raw.decoded.size() > 16 * 1024 * 1024 || id != profileId(raw.decoded) ||
            d->profiles.contains(id))
            continue;
        cmsHPROFILE h = cmsOpenProfileFromMem(raw.decoded.constData(), raw.decoded.size());
        if (!h)
            continue;
        const auto cs = cmsGetColorSpace(h);
        const int n = cs == cmsSigCmykData ? 4 : cs == cmsSigRgbData ? 3 : cs == cmsSigGrayData ? 1 : 0;
        if (!n) {
            cmsCloseProfile(h);
            continue;
        }
        d->profiles.insert(id, {h, n, raw.decoded});
    }
}
Colors::~Colors() = default;
QByteArray Colors::profileBytes(const QString &space) const { return d->profiles.value(space).bytes; }
bool Colors::rawProcess(const QString &definition) const {
    if (const auto found = d->rawProcess.constFind(definition); found != d->rawProcess.cend())
        return *found;
    const auto encoded = PdfDeviceN::definitions(d->definitions).value(definition);
    return d->rawProcess[definition] = encoded.isEmpty() || PdfDeviceN::deviceProcess(encoded);
}
bool Colors::hasSpace(const QString &space) const {
    return space == "rgb" || space == "gray" || space == "cmyk" || d->profiles.contains(space) ||
           (space.startsWith("cal:") && d->calibration(space).channels);
}
int Colors::channels(const QString &space) const {
    if (space == QLatin1String("rgb"))
        return 3;
    if (space == QLatin1String("gray"))
        return 1;
    if (space == QLatin1String("cmyk"))
        return 4;
    if (space.startsWith(QLatin1String("cal:")) && d->calibration(space).channels)
        return d->calibration(space).channels;
    const int n = d->profiles.value(space).channels;
    return n ? n : 3;
}
Components Colors::convert(const Components &v, const QString &from, const QString &to, int intent, bool bpc) const {
    if (from == to)
        return v;
    if (from.startsWith(QLatin1String("cal:")) && d->calibration(from).channels)
        return convert(d->calibration(from).pcs(v, bpc), QStringLiteral("xyz"), to, intent, bpc);
    if (to.startsWith(QLatin1String("cal:")) && d->calibration(to).channels) {
        const auto xyz = convert(v, from, QStringLiteral("xyz"), intent, bpc);
        return d->calibration(to).fromPcs(xyz, bpc);
    }
    const auto f = d->profiles.value(from), t = d->profiles.value(to);
    if (f.handle && t.handle) {
        const auto key = std::make_tuple(from, to, std::clamp(intent, 0, 3), bpc);
        auto it = d->transforms.find(key);
        if (it == d->transforms.end())
            it = d->transforms
                     .emplace(key, cmsCreateTransform(f.handle, from == "xyz" ? TYPE_XYZ_DBL : format(f.channels),
                                                      t.handle, to == "xyz" ? TYPE_XYZ_DBL : format(t.channels),
                                                      std::clamp(intent, 0, 3),
                                                      cmsFLAGS_NOCACHE | (bpc ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0)))
                     .first;
        if (it->second) {
            Components in = v, out{};
            for (double &c : in)
                c = (from == "xyz" ? std::clamp(c, -100., 100.) : unit(c)) * (f.channels == 4 ? 100 : 1);
            cmsDoTransform(it->second, in.data(), out.data(), 1);
            for (double &c : out)
                c = to == "xyz" ? c : unit(c / (t.channels == 4 ? 100 : 1));
            return out;
        }
    }
    // PDF device conversion: grey paint meeting inks is pure K.
    if (!f.handle && !t.handle && channels(from) == 1 && channels(to) == 4)
        return {0, 0, 0, 1 - unit(v[0])};
    Components rgb = v;
    if (from != "rgb") {
        if (f.handle && to != "rgb")
            rgb = convert(v, from, "rgb", intent, bpc);
        else if (channels(from) == 4) {
            const auto c = DeviceCmyk::toRgb(v[0], v[1], v[2], v[3]);
            rgb = {c[0], c[1], c[2], 0};
        }
        else if (channels(from) == 1)
            rgb = {v[0], v[0], v[0], 0};
    }
    if (to == "rgb")
        return rgb;
    if (t.handle && (from != "rgb" || !f.handle))
        return convert(rgb, "rgb", to, intent, bpc);
    if (channels(to) == 1)
        return {.30 * rgb[0] + .59 * rgb[1] + .11 * rgb[2], 0, 0, 0};
    if (channels(to) == 4) {
        const auto ink = DeviceCmyk::fromRgb(rgb[0], rgb[1], rgb[2]);
        return {ink[0], ink[1], ink[2], ink[3]};
    }
    return rgb;
}
double Colors::luminosity(const Components &v, const QString &space) const {
    if (space.startsWith(QLatin1String("cal:")) && d->calibration(space).channels)
        return unit(d->calibration(space).xyz(v)[1]);
    if (space == "gray")
        return unit(v[0]);
    if (space == "cmyk") {
        const auto c = DeviceCmyk::toRgb(v[0], v[1], v[2], v[3]);
        return unit(.30 * c[0] + .59 * c[1] + .11 * c[2]);
    }
    if (space == "rgb")
        return unit(.30 * v[0] + .59 * v[1] + .11 * v[2]);
    if (d->profiles.contains(space))
        return unit(convert(v, space, QStringLiteral("xyz"), INTENT_RELATIVE_COLORIMETRIC, false)[1]);
    return unit(.30 * v[0] + .59 * v[1] + .11 * v[2]);
}
QColor Colors::preview(const Components &v, const QString &space) const {
    const auto c = convert(v, space, "rgb");
    return QColor::fromRgbF(unit(c[0]), unit(c[1]), unit(c[2]));
}
Components Colors::fromPreview(const QColor &c, const QString &space) const {
    if (space == QLatin1String("cmyk") && !d->pressWorkingSpace.isEmpty()) {
        const auto ink = PrintColor::toCmyk(c, d->pressWorkingSpace);
        return {ink.c, ink.m, ink.y, ink.k};
    }
    return convert({c.redF(), c.greenF(), c.blueF(), 0}, "rgb", space);
}
Components Colors::exportComponents(const Paint &paint, const QString &space) const {
    const QColor shown=paint.inkColor();
    if (paint.kind==Paint::Color && paint.pdfSource.size()<=4096) {
        const auto data=decode(paint.pdfSource,4096);
        const auto samples=data.value("samples").toArray();
        const QString from=data.value("space").toString();
        const int count=channels(from);
        if(data.value("v").toInt()==1 && !data.contains("spot") && !data.contains("tints")
            && samples.size()==1 && hasSpace(from) && (count==3 || count==4)) {
            const auto row=samples.first().toArray();
            const QColor saved(row.isEmpty() ? QString() : row.first().toString());
            Components values{};
            bool valid=row.size()==5 && saved.isValid() && saved.rgb()==shown.rgb();
            for(int c=0;c<4;++c) {
                values[c]=row.size()==5 ? row[c+1].toDouble(NAN) : NAN;
                valid &= std::isfinite(values[c]) && values[c]>=0 && values[c]<=1;
            }
            valid &= count==4 || values[3]==0;
            if(valid) {
                if(from==space || (from==QLatin1String("cmyk") && channels(space)==4)) return values;
                return convert(values,from,space,data.value("intent").toInt(1),data.value("bpc").toBool(true));
            }
        }
    }
    return fromPreview(shown,space);
}

QList<QPair<qreal,Components>> Colors::exportGradientComponents(const Paint &paint, const QString &space) const {
    QList<QPair<qreal,Components>> result;
    if(!paint.isGradient())return result;
    auto data=decode(paint.pdfSource,8*1024*1024);
    const auto samples=data.value("samples").toArray();
    for(int i=0;i<paint.stops.size();++i) {
        Paint sample=Paint::solid(paint.stops[i].color);
        if(samples.size()==paint.stops.size() && !data.contains("spot") && !data.contains("tints")) {
            // Only the process sample belongs to this temporary solid paint;
            // authoring-stop tables and unrelated metadata can be much larger.
            const QJsonObject row{{"v",data.value("v")},{"space",data.value("space")},{"intent",data.value("intent")},
                                  {"bpc",data.value("bpc")},{"samples",QJsonArray{samples[i]}}};
            sample.pdfSource=encode(row);
        }
        result.append({paint.stops[i].offset,exportComponents(sample,space)});
    }
    std::stable_sort(result.begin(),result.end(),[](const auto &a,const auto &b){return a.first<b.first;});
    return result;
}

namespace {
QList<QList<double>> resampleMeshChannels(const MeshGradient &mesh,const QList<QList<double>> &input,int channels) {
    if(input.size()!=mesh.colorSource().corners.size() || channels<1 || channels>32)
        throw std::runtime_error("Retained mesh channels do not match their original lattice.");
    for(const auto &row:input){if(row.size()!=channels)throw std::runtime_error("Incomplete retained mesh channels.");for(double value:row)if(!std::isfinite(value) || value<0 || value>1)throw std::runtime_error("Invalid retained mesh channel value.");}
    QList<QList<double>> output(mesh.corners.size(),QList<double>(channels,0));
    for(int base=0;base<channels;base+=3){
        MeshGradient mapped=mesh;
        mapped.mapColors([&](const QColor &,int i){return QColor::fromRgbF(input[i][base],base+1<channels?input[i][base+1]:0,base+2<channels?input[i][base+2]:0);});
        for(int i=0;i<output.size();++i){const auto c=mapped.corners[i].color;const double values[]={c.redF(),c.greenF(),c.blueF()};for(int k=0;k<3 && base+k<channels;++k)output[i][base+k]=values[k];}
    }
    // Original knots keep their full retained precision, including after a
    // geometry-only move. Only genuinely new samples need interpolation.
    if(mesh.colorRoot)for(int r=0;r<=mesh.rows;++r)for(int c=0;c<=mesh.cols;++c){
        const int row=std::min(r,mesh.rows-1),col=std::min(c,mesh.cols-1);const auto d=mesh.colorRoot->domains[row*mesh.cols+col];
        const double u=c==mesh.cols?d.u1:d.u0,v=r==mesh.rows?d.v1:d.v0;
        if((u==0 || u==1) && (v==0 || v==1)){const auto &root=*mesh.colorRoot;const int sr=d.cell/root.cols+int(v),sc=d.cell%root.cols+int(u);output[mesh.cornerIndex(r,c)]=input[root.cornerIndex(sr,sc)];}
    }
    return output;
}
}
bool rebuildMeshSource(Paint &paint,const QString &definitions,QString *error) {
    if(!paint.isMesh() || !paint.mesh.colorRoot)return true;
    try {
        Paint next=paint;const auto &root=paint.mesh.colorSource();
        if(!paint.pdfSource.isEmpty()) {
            auto meta=decode(paint.pdfSource);const auto samples=meta.value("samples").toArray();
            if(meta.value("v").toDouble()!=1 || samples.size()!=root.corners.size())throw std::runtime_error("Mesh colour source does not match its original lattice.");
            Colors colors(definitions);QList<QList<double>> values;
            for(int i=0;i<samples.size();++i){Components v{};if(!retainedPaintSample(paint,meta,samples[i].toArray(),root.corners[i].color,colors,&v))throw std::runtime_error("Mesh source samples are stale.");values.append({v[0],v[1],v[2],v[3]});}
            const auto sampled=resampleMeshChannels(paint.mesh,values,4);QJsonArray snapshots;
            for(int i=0;i<sampled.size();++i){QJsonArray row{previewSnapshot(paint.mesh.corners[i].color)};for(double value:sampled[i])row.append(value);snapshots.append(row);}
            meta["samples"]=snapshots;
            if(meta.contains("deviceN")){
                const auto inks=PdfDeviceN::paint(paint);if(!inks.valid())throw std::runtime_error("The retained mesh ink mixture is stale.");
                const auto rows=resampleMeshChannels(paint.mesh,inks.samples,inks.names.size());QJsonArray encoded;
                for(const auto &row:rows){QJsonArray out;for(double value:row)out.append(value);encoded.append(out);}meta["inkSamples"]=encoded;
            }
            if(meta.contains("spot") || meta.contains("tints")){
                const auto tints=meta.value("tints").toArray();if(tints.size()!=samples.size())throw std::runtime_error("Mesh spot samples are incomplete.");
                QList<QList<double>> raw;for(const auto &tint:tints){if(!tint.isDouble())throw std::runtime_error("Invalid mesh spot tint.");raw.append(QList<double>{tint.toDouble()});}
                const auto rows=resampleMeshChannels(paint.mesh,raw,1);QJsonArray out;for(const auto &row:rows)out.append(row[0]);meta["tints"]=out;
            }
            // Mixed original records are provenance of the old lattice; the
            // homogeneous source-space tuples above are the reauthored inputs.
            meta.remove("aiMeshSources");next.pdfSource=encode(meta);
        }
        next.mesh.rebuildColorField();paint=std::move(next);return true;
    }catch(const std::exception &e){ReadBudget::checkpoint();if(error)*error=QString::fromUtf8(e.what());return false;}
}
bool setMeshColor(Paint &paint,int sample,const QColor &color,const QString &definitions,QString *error) {
    if(!paint.isMesh() || sample<0 || sample>=paint.mesh.corners.size() || !color.isValid())return false;
    QColor desired=color;desired.setAlphaF(paint.mesh.corners[sample].color.alphaF());
    if(desired==paint.mesh.corners[sample].color)return true;
    Paint next=paint;if(!rebuildMeshSource(next,definitions,error))return false;
    auto meta=decode(next.pdfSource);
    if(meta.contains("deviceN") || meta.contains("spot")) {if(error)*error=QStringLiteral("Edit this mesh's named ink channels to retain its physical inks.");return false;}
    if(!next.pdfSource.isEmpty()) {
        Colors colors(definitions);const auto space=meta.value("space").toString();
        if(!colors.hasSpace(space)){if(error)*error=QStringLiteral("The mesh source profile is unavailable.");return false;}
        const auto values=colors.convert(Components{desired.redF(),desired.greenF(),desired.blueF(),0},QStringLiteral("rgb"),space,meta.value("intent").toInt(1),meta.value("bpc").toBool(true));
        auto samples=meta.value("samples").toArray();if(samples.size()!=next.mesh.corners.size()){if(error)*error=QStringLiteral("The mesh source samples are incomplete.");return false;}
        QJsonArray row{previewSnapshot(desired)};for(double value:values)row.append(value);samples[sample]=row;meta["samples"]=samples;next.pdfSource=encode(meta);
    }
    next.mesh.corners[sample].color=desired;paint=std::move(next);return true;
}
bool removeMeshLine(Paint &paint,bool row,int line,const QString &definitions,QString *error) {
    if(!paint.isMesh())return false;
    const auto before=paint.mesh;MeshGradient geometry=before;
    if(row)geometry.removeRow(line);else geometry.removeColumn(line);
    if(geometry.rows==before.rows && geometry.cols==before.cols)return false;
    Paint next=paint;if(!rebuildMeshSource(next,definitions,error))return false;
    if(!next.pdfSource.isEmpty()) {
        auto meta=decode(next.pdfSource);
        for(const QString key:{QStringLiteral("samples"),QStringLiteral("inkSamples"),QStringLiteral("tints")})if(meta.contains(key)){
            const auto values=meta.value(key).toArray();if(values.size()!=before.corners.size()){if(error)*error=QStringLiteral("Mesh source samples do not match the edited lattice.");return false;}
            QJsonArray kept;for(int r=0;r<=before.rows;++r)for(int c=0;c<=before.cols;++c)if(row?r!=line:c!=line)kept.append(values[before.cornerIndex(r,c)]);meta[key]=kept;
        }
        next.pdfSource=encode(meta);
    }
    next.mesh=std::move(geometry);paint=std::move(next);return true;
}

QList<Components> Colors::exportMeshComponents(const Paint &paint, const QString &space) const {
    QList<Components> result;
    if (!paint.isMesh()) return result;
    const auto &lattice=paint.mesh.colorSource();
    const auto data=decode(paint.pdfSource,8*1024*1024);
    const auto samples=data.value("samples").toArray();
    for (int i=0;i<lattice.corners.size();++i) {
        Paint sample=Paint::solid(lattice.corners[i].color);
        if (samples.size()==lattice.corners.size() && !data.contains("spot") && !data.contains("tints")) {
            const QJsonObject row{{"v",data.value("v")},{"space",data.value("space")},{"intent",data.value("intent")},
                                  {"bpc",data.value("bpc")},{"samples",QJsonArray{samples[i]}}};
            sample.pdfSource=encode(row);
        }
        result.append(exportComponents(sample,space));
    }
    return result;
}

Components Colors::exportSpotComponents(const QString &name, const QColor &base, const QString &space) const {
    Paint alternate=Paint::solid(base);
    QXmlStreamReader reader("<defs xmlns:omavector=\"https://omavector.app/ns\">"+d->definitions+"</defs>");
    int remaining=60;
    while(!reader.atEnd() && remaining>0) {
        reader.readNext();if(!reader.isStartElement() || !definitionElement(reader,"pdf-ink"))continue;
        --remaining;const auto ink=decode(reader.attributes().value("data").toString(),32768);
        if(ink.value("v").toInt()!=1 || ink.value("name").toString()!=name || QColor(ink.value("base").toString())!=base)continue;
        const QString source=ink.value("alternate").toString();const auto data=decode(source,4096);
        const QString from=data.value("space").toString();
        // RGB editing/rebinding must retain the original RGB alternate, not
        // round-trip through its separately stored CMYK print fallback.
        // CMYK destinations keep using that fallback for an RGB spot.
        if(hasSpace(from) && (channels(from)==4 || (channels(from)==3 && channels(space)==3)))alternate.pdfSource=source;
        else {
            const auto values=data.value("alternateCmyk").toArray();Components components{};bool valid=values.size()==4;
            for(int i=0;i<4 && valid;++i){components[i]=values[i].toDouble(NAN);valid &= std::isfinite(components[i]) && components[i]>=0 && components[i]<=1;}
            if(valid)alternate.pdfSource=PdfBlend::source("cmyk",{components},{base});
        }
        break;
    }
    return exportComponents(alternate,space);
}

QImage Colors::exportCmykImage(const QImage &srgb, const QString &space) const {
    if(srgb.isNull())return srgb;
    const auto target=d->profiles.value(space);
    if(!target.handle || target.channels!=4)return srgb.convertToFormat(QImage::Format_CMYK8888);
    const auto key=std::make_tuple(QStringLiteral("rgb8"),space,1,true);
    auto transform=d->transforms.find(key);
    if(transform==d->transforms.end())transform=d->transforms.emplace(key,cmsCreateTransform(d->profiles.value("rgb").handle,TYPE_RGBA_8,
        target.handle,TYPE_CMYK_8,INTENT_RELATIVE_COLORIMETRIC,cmsFLAGS_NOCACHE|cmsFLAGS_BLACKPOINTCOMPENSATION)).first;
    if(!transform->second)throw std::runtime_error("Cannot convert the image to its export profile.");
    const QImage input=srgb.convertToFormat(QImage::Format_RGBA8888);QImage output(input.size(),QImage::Format_CMYK8888);
    if(input.isNull() || output.isNull())throw std::runtime_error("Cannot allocate CMYK export pixels.");
    output.setDevicePixelRatio(srgb.devicePixelRatio());
    for(int y=0;y<input.height();++y){if(!(y%128))ReadBudget::checkpoint();cmsDoTransform(transform->second,input.constScanLine(y),output.scanLine(y),input.width());}
    return output;
}

Paint Colors::paint(const Paint &original, const QString &space, int plane, bool shape) const {
    Paint p = original;
    QList<QColor *> colors;
    MeshGradient lattice;if(p.isMesh())lattice=p.mesh.colorSource();
    if (p.kind == Paint::Color) {
        p.color = p.inkColor();
        p.global.clear();
        p.inkTint = 1;
        colors.append(&p.color);
    } else if (p.isGradient())
        for (auto &s : p.stops)
            colors.append(&s.color);
    else if (p.isMesh())
        for (auto &c : lattice.corners)
            colors.append(&c.color);
    else if (p.isFreeform())
        for (auto &c : p.freeform.points)
            colors.append(&c.color);
    auto it = d->sources.constFind(p.pdfSource);
    if (it == d->sources.cend()) {
        if (d->sources.size() > 256)
            d->sources.clear();
        it = d->sources.insert(p.pdfSource, decode(p.pdfSource));
    }
    const auto samples = it->value("samples").toArray();
    const QString from = it->value("space").toString();
    for (qsizetype i = 0; i < colors.size(); ++i) {
        const QColor old = *colors[i];
        Components v = fromPreview(old, space);
        Components src{};
        if (samples.size()==colors.size() && retainedPaintSample(original,*it,samples[i].toArray(),old,*this,&src)) {
            // Retain imported CMYK numbers. RGB source snapshots still
            // enter the selected press profile for newly rendered plates.
            if (space == QLatin1String("cmyk") && !d->pressWorkingSpace.isEmpty() && channels(from) != 4)
                v = fromPreview(preview(src, from), space);
            else
                v = convert(src, from, space, it->value("intent").toInt(1), it->value("bpc").toBool(true));
        }
        if (channels(space) == 1)
            v[1] = v[2] = v[0];
        if (channels(space) == 4)
            for (double &c : v)
                c = 1 - c; // separable blending is additive
        *colors[i] = shape ? QColor(Qt::white)
                           : QColor::fromRgbF(unit(v[plane ? 3 : 0]), unit(v[plane ? 3 : 1]), unit(v[plane ? 3 : 2]),
                                              old.alphaF());
    }
    if(p.isMesh())p.mesh.mapColors([&](const QColor &,int i){return lattice.corners[i].color;});
    if (shape)
        p.opacity = 1;
    return p;
}

QRgba64 tintedGraySample(quint16 gray,const Components &tint,int channels) {
    const double g=gray/65535.;quint16 samples[4]{};
    // XC uses an 8-bit palette. Its 256-step CMYK form
    // inverts the upper half one index below 255-gray (clamped at white).
    // Keep these derived palette values separate from the exact native plane
    // and tint, so export never reconstructs either from quantized colours.
    const int index=std::max(0,255-int(gray/257)-(gray/257>=128 ? 1 : 0));
    for(int c=0;c<channels;++c)
        samples[c]=quint16(int(channels==4 ? index/255.*tint[c]*255 : (g+(1-g)*tint[c])*255)*257);
    return QRgba64::fromRgba64(samples[0],samples[1],samples[2],samples[3]);
}

QRgba64 illustratorGraySample(quint16 gray,const Components &tint,int tintChannels,bool alpha,int channels) {
    if(!alpha && tintChannels>1)return tintedGraySample(gray,tint,tintChannels);
    // Adobe ignores XC colourization for alpha rasters and DeviceGray XC.
    // Its alpha/K conversion quantizes single-precision inverse gray to eight
    // bits; opaque DeviceGray instead has an exact [1 0] PDF decode array.
    if(channels==4) {
        const quint16 black=alpha ? quint16(int((1.f-float(gray/257)/255.f)*255.f)*257) : quint16(65535-gray);
        return QRgba64::fromRgba64(0,0,0,black);
    }
    return QRgba64::fromRgba64(gray,0,0,0);
}

ProcessImage Colors::processImage(const Node *node,const QSize &size) const {
    if (!node || node->type!=NodeType::Image || !node->href.startsWith("data:image/")) return {};
    const int comma=node->href.indexOf(',');
    if (comma<0 || !node->href.left(comma).endsWith(";base64")) return {};
    const auto meta=decode(node->extraAttrs.value("omavector:pdf-image-source"),128*1024*1024);
    if (meta.value("v").toInt()!=1 || meta.contains("spot") || meta.contains("deviceN") || meta.contains("stencil")) return {};
    ProcessImage result; result.space=meta.value("space").toString();
    result.profile=d->profiles.value(result.space).bytes;
    // DeviceRGB samples in retained metadata are sRGB. An explicit profile
    // prevents the PDF page's DefaultRGB (possibly linear or wide gamut) from
    // reinterpreting those unchanged numbers.
    if(result.space=="rgb")result.profile=OmaColor::iccSpace("sRGB").iccProfile();
    if (!hasSpace(result.space) || (result.profile.isEmpty() && result.space!="rgb" && result.space!="cmyk" && result.space!="gray")) return {};
    result.channels=channels(result.space);
    const auto payload=QByteArray::fromBase64Encoding(node->href.mid(comma+1).toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
    if (!payload || meta.value("preview").toString()!=QString::fromLatin1(QCryptographicHash::hash(payload.decoded,QCryptographicHash::Sha256).toHex())) return {};
    QBuffer preview; preview.setData(payload.decoded); preview.open(QIODevice::ReadOnly); QImageReader previewReader(&preview);
    const QSize pixels=previewReader.size();
    if (pixels.isEmpty() || (!size.isEmpty() && pixels!=size) || qint64(pixels.width())*pixels.height()>32*1024*1024) return {};
    const auto read=[&](const QString &field) {
        const auto bytes=QByteArray::fromBase64Encoding(meta.value(field).toString().toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
        if (!bytes) return QImage();
        QBuffer buffer; buffer.setData(bytes.decoded); buffer.open(QIODevice::ReadOnly); QImageReader reader(&buffer,"png");
        return reader.size()==pixels ? reader.read() : QImage();
    };
    ReadBudget::Memory memory(qint64(pixels.width())*pixels.height()*(meta.contains("ai-gray") ? 20 : 16), "a retained image");
    result.components=read("components").convertToFormat(QImage::Format_RGBA64);
    result.coverage=read("shape").convertToFormat(QImage::Format_Grayscale16);
    if(meta.contains("ai-gray") || meta.contains("ai-tint") || meta.contains("ai-gray-source")) {
        const auto tint=meta.value("ai-tint").toArray();
        if(tint.size()!=4 || !result.valid())return {};
        result.grayTintChannels=result.channels;
        if(meta.contains("ai-gray-source")) {
            if(!meta["ai-gray-source"].isObject())return {};
            const auto native=meta["ai-gray-source"].toObject();
            const auto count=native["tint-channels"];
            if(!count.isDouble() || !native["alpha"].isBool())return {};
            result.grayTintChannels=count.toInt(-1);result.grayAlpha=native["alpha"].toBool();
            if(count.toDouble()!=result.grayTintChannels || (result.grayTintChannels!=0 && result.grayTintChannels!=1 && result.grayTintChannels!=3 && result.grayTintChannels!=4))return {};
            if(!result.grayAlpha && result.grayTintChannels>1) {
                if(result.channels!=result.grayTintChannels)return {};
            } else if(result.channels!=1 && result.channels!=4)return {};
            if(result.grayAlpha && result.grayTintChannels>1 && result.grayTintChannels!=(result.channels==1 ? 3 : 4))return {};
        } else if(result.channels!=3 && result.channels!=4)return {};
        for(int c=0;c<4;++c) {
            if(!tint[c].isDouble())return {};
            result.grayTint[c]=tint[c].toDouble();
            if(!std::isfinite(result.grayTint[c]) || result.grayTint[c]<0 || result.grayTint[c]>1 ||
               (c>=result.grayTintChannels && result.grayTint[c]!=0))return {};
        }
        result.graySamples=read("ai-gray").convertToFormat(QImage::Format_Grayscale16);
        if(result.graySamples.isNull())return {};
        // A stale tint/index companion must never override the current image.
        for(int y=0;y<pixels.height();++y) {
            const auto gray=reinterpret_cast<const quint16 *>(result.graySamples.constScanLine(y));
            const auto row=reinterpret_cast<const QRgba64 *>(result.components.constScanLine(y));
            for(int x=0;x<pixels.width();++x)
                if(gray[x]%257 || row[x]!=illustratorGraySample(gray[x],result.grayTint,result.grayTintChannels,result.grayAlpha,result.channels))return {};
        }
    }
    return result.valid() ? result : ProcessImage();
}

PdfDeviceN::ImageData Colors::retainedImage(const Node *node,const QSize &size) const {
    const auto hash=[](const QString &s){return QString::fromLatin1(QCryptographicHash::hash(s.toUtf8(),QCryptographicHash::Sha256).toHex());};
    const QString key=hash(node->extraAttrs.value("omavector:pdf-image-source"))+hash(node->href)+QString::number(size.width())+':'+QString::number(size.height());
    if(auto cached=d->inkImages.object(key))return *cached;
    const auto data=PdfDeviceN::image(node,size);
    d->inkImages.insert(key,new PdfDeviceN::ImageData(data),std::max(1,int((data.bytes()+1023)/1024)));
    return data;
}
QImage Colors::image(const Node *node, const QImage &input, const QString &space, int plane, bool shape,
                     const QStringList &inks, bool retainInks) const {
    const QString metadata = node->extraAttrs.value("omavector:pdf-image-source");
    const QString key = QString::number(input.cacheKey()) + ':' + QString::number(qHash(metadata)) + ':' + space + ':' +
                        QString::number(plane) + ':' + QString::number(shape) + ':' + QString::number(retainInks) + QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(inks)).toJson(QJsonDocument::Compact));
    if (auto cached = d->imagePlanes.object(key))
        return *cached;
    const auto source = decode(metadata, 128 * 1024 * 1024);
    const QByteArray payload = QByteArray::fromBase64(node->href.mid(node->href.indexOf(',') + 1).toLatin1());
    const bool valid = source.value("v").toInt() == 1 &&
                       source.value("preview").toString() ==
                           QString::fromLatin1(RenderHash::sha256(payload).toHex());
    auto multi=retainInks&&!shape?retainedImage(node,input.size()):PdfDeviceN::ImageData();
    QList<int> multiChannels;
    for(const auto &name:multi.names) {
        const int process=QStringList{"Cyan","Magenta","Yellow","Black"}.indexOf(name);
        const int channel=name=="None"?-1:process>=0?process:inks.contains(name)?4+inks.indexOf(name):-2;
        if(channel==-2||(channel>=0&&channel<4&&(space!="cmyk"||!rawProcess(multi.definition)))){multi={};multiChannels.clear();break;}
        multiChannels.append(channel);
    }
    QImage components, coverage, tints;
    int ink = valid ? inks.indexOf(source.value("spot").toString()) : -1;
    // Validate dimensions before Qt allocates decoded source metadata.
    const auto read = [&](const QString &field) {
        if (source.value(field).toString().isEmpty())
            return QImage();
        QByteArray bytes = QByteArray::fromBase64(source.value(field).toString().toLatin1());
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer, "png");
        return reader.size() == input.size() && qint64(input.width()) * input.height() <= 32 * 1024 * 1024
                   ? reader.read()
                   : QImage();
    };
    ReadBudget::Memory decodedStorage(qint64(input.width())*input.height()*(shape?4:16), "a retained image");
    if (valid) {
        if (ink >= 0 && !shape)
            tints = read("tints");
        if (!shape)
            components = read("components");
        else
            coverage = read("shape");
    }
    if(valid && !shape && source.contains("components") && components.isNull())
        throw std::runtime_error("Retained image colour components cannot be decoded within the rendering limit.");
    if (ink >= 0 && tints.isNull() &&
        (!source.value("tint").isDouble() || source.value("tint").toDouble() < 0 ||
         source.value("tint").toDouble() > 1))
        ink = -1;
    if (shape) {
        QImage out(input.size(), QImage::Format_Alpha8);
        for (int y = 0; y < input.height(); ++y) {
            auto row = out.scanLine(y);
            for (int x = 0; x < input.width(); ++x)
                row[x] =
                    coverage.size() == input.size() ? coverage.pixelColor(x, y).red() : input.pixelColor(x, y).alpha();
        }
        d->imagePlanes.insert(key, new QImage(out), int((out.sizeInBytes() + 1023) / 1024));
        return out;
    }
    // Large images without retained components already contain an sRGB preview.
    if (!multi.valid() && components.isNull() && space == "rgb" && plane < 2 && ink < 0)
        return input;
    const QString from = source.value("space").toString();
    const bool useComponents = components.size() == input.size() && hasSpace(from);
    const auto solid = source.value("color").toArray();
    const bool stencil = valid && source.value("stencil").toBool() && solid.size() == 4 && hasSpace(from);
    const auto stencilColor = stencil ? convert({solid[0].toDouble(), solid[1].toDouble(), solid[2].toDouble(), solid[3].toDouble()},
        from, space, source.value("intent").toInt(1), source.value("bpc").toBool(true)) : Components{};
    // A preview without retained components has independent RGB and coverage.
    // Convert each repeated RGB sample once, then copy its original alpha.
    const bool integerPreview = input.format() == QImage::Format_RGBA64 ||
        input.format() == QImage::Format_RGBX64 || input.format() == QImage::Format_RGBA8888 ||
        input.format() == QImage::Format_RGBX8888 || input.format() == QImage::Format_RGB32 ||
        input.format() == QImage::Format_ARGB32 || input.format() == QImage::Format_RGB888 ||
        input.format() == QImage::Format_Grayscale8 || input.format() == QImage::Format_Grayscale16;
    if (integerPreview && !multi.valid() && components.isNull() && !stencil && plane < 2 && ink < 0) {
        const QImage pixels = input.convertToFormat(QImage::Format_RGBA64);
        QImage out(input.size(), QImage::Format_RGBA64);
        if (pixels.isNull() || out.isNull())
            throw std::runtime_error("Cannot allocate image colour components.");
        QHash<quint64, QRgba64> mappedSamples;
        const int count = channels(space);
        for (int y = 0; y < pixels.height(); ++y) {
            ReadBudget::checkpoint();
            const auto row = reinterpret_cast<const QRgba64 *>(pixels.constScanLine(y));
            auto target = reinterpret_cast<QRgba64 *>(out.scanLine(y));
            for (int x = 0; x < pixels.width(); ++x) {
                QRgba64 rgb = row[x];
                rgb.setAlpha(65535);
                const quint64 sample = rgb;
                const auto cached = mappedSamples.constFind(sample);
                QRgba64 mapped;
                if (cached != mappedSamples.cend()) mapped = *cached;
                else {
                    auto v = fromPreview(QColor::fromRgba64(rgb), space);
                    if (count == 1) v[1] = v[2] = v[0];
                    if (count == 4) for (auto &c : v) c = 1 - c;
                    mapped = QColor::fromRgbF(unit(v[plane ? 3 : 0]), unit(v[plane ? 3 : 1]),
                                             unit(v[plane ? 3 : 2])).rgba64();
                    if (mappedSamples.size() < 4096) mappedSamples.insert(sample, mapped);
                }
                mapped.setAlpha(row[x].alpha());
                target[x] = mapped;
            }
        }
        d->imagePlanes.insert(key, new QImage(out), int((out.sizeInBytes() + 1023) / 1024));
        return out;
    }
    const auto integerSamples = [](QImage::Format f) {
        return f == QImage::Format_RGBA64 || f == QImage::Format_RGBX64 ||
            f == QImage::Format_RGBA8888 || f == QImage::Format_RGBX8888 ||
            f == QImage::Format_ARGB32 || f == QImage::Format_RGB32 ||
            f == QImage::Format_RGB888 || f == QImage::Format_Grayscale8 || f == QImage::Format_Grayscale16;
    };
    const auto inputFormat=input.format();
    const bool floatPreview=inputFormat==QImage::Format_RGBA32FPx4
        || inputFormat==QImage::Format_RGBA32FPx4_Premultiplied || inputFormat==QImage::Format_RGBX32FPx4;
    if ((integerPreview || floatPreview) && useComponents && integerSamples(components.format()) &&
        !multi.valid() && !stencil && plane < 2 && ink < 0) {
        // Read integer samples directly without allocating normalized copies.
        // The fourth retained component may be K; keep it in the cache key.
        // Coverage comes independently from the preview image's alpha.
        const auto sampleAt = [](const uchar *row, int x, QImage::Format f) -> QRgba64 {
            switch (f) {
            case QImage::Format_RGBA64: return reinterpret_cast<const QRgba64 *>(row)[x];
            case QImage::Format_RGBX64: {
                auto v = reinterpret_cast<const QRgba64 *>(row)[x]; v.setAlpha(65535); return v;
            }
            case QImage::Format_ARGB32: return QRgba64::fromArgb32(reinterpret_cast<const QRgb *>(row)[x]);
            case QImage::Format_RGB32: return QRgba64::fromArgb32(reinterpret_cast<const QRgb *>(row)[x] | 0xff000000u);
            case QImage::Format_RGBA8888: return QRgba64::fromRgba(row[x*4],row[x*4+1],row[x*4+2],row[x*4+3]);
            case QImage::Format_RGBX8888: return QRgba64::fromRgba(row[x*4],row[x*4+1],row[x*4+2],255);
            case QImage::Format_RGB888: return QRgba64::fromRgba(row[x*3],row[x*3+1],row[x*3+2],255);
            case QImage::Format_Grayscale8: return QRgba64::fromRgba(row[x],row[x],row[x],255);
            case QImage::Format_Grayscale16: {
                const auto v = reinterpret_cast<const quint16 *>(row)[x]; return QRgba64::fromRgba64(v,v,v,65535);
            }
            default: Q_UNREACHABLE();
            }
        };
        QImage out(input.size(), QImage::Format_RGBA64);
        if (out.isNull()) throw std::runtime_error("Cannot allocate image colour components.");
        QHash<quint64, QRgba64> mappedSamples;
        const int count = channels(space), intent = source.value("intent").toInt(1);
        const bool bpc = source.value("bpc").toBool(true);
        const auto componentFormat = components.format();
        for (int y = 0; y < input.height(); ++y) {
            ReadBudget::checkpoint();
            const auto row = input.constScanLine(y), componentRow = components.constScanLine(y);
            auto target = reinterpret_cast<QRgba64 *>(out.scanLine(y));
            for (int x = 0; x < input.width(); ++x) {
                const QRgba64 sample = sampleAt(componentRow,x,componentFormat);
                const auto cached = mappedSamples.constFind(quint64(sample));
                QRgba64 mapped;
                if (cached != mappedSamples.cend()) mapped = *cached;
                else {
                    const auto color = QColor::fromRgba64(sample);
                    auto v = convert({color.redF(),color.greenF(),color.blueF(),color.alphaF()},from,space,intent,bpc);
                    if (count == 1) v[1] = v[2] = v[0];
                    if (count == 4) for (auto &c : v) c = 1 - c;
                    mapped = QColor::fromRgbF(unit(v[plane ? 3 : 0]),unit(v[plane ? 3 : 1]),unit(v[plane ? 3 : 2])).rgba64();
                    if (mappedSamples.size() < 4096) mappedSamples.insert(quint64(sample),mapped);
                }
                // The source components determine colour; only alpha is read
                // from the float preview. QImage::pixelColor would create a
                // half-float QColor for every channel of every pixel here.
                const quint16 alpha=floatPreview
                    ? quint16(qRound(unit(reinterpret_cast<const float *>(row)[4*x+3])*65535))
                    : sampleAt(row,x,inputFormat).alpha();
                mapped.setAlpha(alpha);
                target[x] = mapped;
            }
        }
        d->imagePlanes.insert(key, new QImage(out), int((out.sizeInBytes() + 1023) / 1024));
        return out;
    }
    // Masks and indexed images often have millions of pixels but only a few
    // hundred colours. Transform each exact 16-bit sample once. Float colours
    // bypass the palette so reference/export precision does not change.
    QHash<quint64, Components> palette;
    const auto converted = [&](const QColor &sample) {
        const quint64 key = sample.rgba64();
        if (sample.spec() == QColor::Rgb) {
            const auto it = palette.constFind(key);
            if (it != palette.cend()) return *it;
        }
        const auto v = useComponents
            ? convert({sample.redF(), sample.greenF(), sample.blueF(), sample.alphaF()}, from, space,
                      source.value("intent").toInt(1), source.value("bpc").toBool(true))
            : fromPreview(sample, space);
        if (sample.spec() == QColor::Rgb && palette.size() < 4096) palette.insert(key, v);
        return v;
    };
    QImage out(input.size(), QImage::Format_RGBA64);
    for (int y = 0; y < input.height(); ++y) {
        ReadBudget::checkpoint();
        for (int x = 0; x < input.width(); ++x) {
            const QColor old = input.pixelColor(x, y);
            Components v = useComponents ? converted(components.pixelColor(x, y)) : stencil ? stencilColor : converted(old);
            if (channels(space) == 1)
                v[1] = v[2] = v[0];
            if (channels(space) == 4)
                for (double &c : v)
                    c = 1 - c;
            QColor mapped;
            if(multi.valid()) {
                std::array<double,3> values{1,1,1};
                for(int i=0;i<multiChannels.size();++i)for(int j=0;j<3;++j) {
                    const int target=plane>=2?4+3*(plane-2)+j:plane==1?3:j;
                    if(multiChannels[i]==target)values[j]=1-multi.tint(i,x,y);
                }
                mapped=QColor::fromRgbF(values[0],values[1],values[2]);
            } else if (plane >= 2 || ink >= 0) {
                std::array<double, 3> values{1, 1, 1};
                if (plane >= 2 && ink >= 0) {
                    const double tint =
                        !tints.isNull() ? tints.pixelColor(x, y).redF() : unit(source.value("tint").toDouble());
                    for (int j = 0; j < 3; ++j)
                        if (3 * (plane - 2) + j == ink)
                            values[j] = 1 - tint;
                }
                mapped = QColor::fromRgbF(values[0], values[1], values[2]);
            } else
                mapped = QColor::fromRgbF(unit(v[plane ? 3 : 0]), unit(v[plane ? 3 : 1]), unit(v[plane ? 3 : 2]));
            mapped.setAlphaF(old.alphaF());
            out.setPixelColor(x, y, mapped);
        }
    }
    d->imagePlanes.insert(key, new QImage(out), int((out.sizeInBytes() + 1023) / 1024));
    return out;
}

// The PDF compositor follows ISO 32000-1 11.4.8, retaining separate shape and
// alpha so knockout and non-isolated backdrops can be recomputed after edits.
// Geometry is still rendered by the ordinary scene renderer at the current
// viewport/export scale. Only PDF component arithmetic uses this CPU path.
namespace {
template <size_t N> struct ComponentPixel {
    std::array<float, N> c{};
    ComponentPixel() {
        for (size_t k = 4; k < N; ++k)
            c[k] = 1;
    }
    float alpha = 0, shape = 0;
};
float unite(float a, float b) { return a + b - a * b; }
float blendChannel(float b, float s, const QString &mode) {
    if (mode == "multiply")
        return b * s;
    if (mode == "screen")
        return b + s - b * s;
    if (mode == "darken")
        return std::min(b, s);
    if (mode == "lighten")
        return std::max(b, s);
    if (mode == "difference")
        return std::abs(b - s);
    if (mode == "exclusion")
        return b + s - 2 * b * s;
    if (mode == "overlay")
        return b <= .5f ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
    if (mode == "hard-light")
        return s <= .5f ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
    if (mode == "color-dodge")
        return b == 0 ? 0 : s >= 1 ? 1 : std::min(1.f, b / (1 - s));
    if (mode == "color-burn")
        return b >= 1 ? 1 : s == 0 ? 0 : 1 - std::min(1.f, (1 - b) / s);
    if (mode == "soft-light") {
        const float d = b <= .25f ? ((16 * b - 12) * b + 4) * b : std::sqrt(b);
        return s <= .5f ? b - (1 - 2 * s) * b * (1 - b) : b + (2 * s - 1) * (d - b);
    }
    return s;
}
template <size_t N> float lum(const std::array<float, N> &c) { return .30f * c[0] + .59f * c[1] + .11f * c[2]; }
template <size_t N> void setLum(std::array<float, N> &c, float l) {
    const float delta = l - lum(c);
    for (int k = 0; k < 3; ++k)
        c[k] += delta;
    const float lo = std::min({c[0], c[1], c[2]}), hi = std::max({c[0], c[1], c[2]});
    if (lo < 0)
        for (int k = 0; k < 3; ++k)
            c[k] = l + (c[k] - l) * l / (l - lo);
    if (hi > 1)
        for (int k = 0; k < 3; ++k)
            c[k] = l + (c[k] - l) * (1 - l) / (hi - l);
}
template <size_t N> void setSat(std::array<float, N> &c, float s) {
    const float lo = std::min({c[0], c[1], c[2]}), hi = std::max({c[0], c[1], c[2]});
    for (int k = 0; k < 3; ++k)
        c[k] = hi > lo ? (c[k] - lo) * s / (hi - lo) : 0;
}
template <size_t N>
std::array<float, N> blended(const std::array<float, N> &b, const std::array<float, N> &s, const QString &mode) {
    if (mode.isEmpty() || mode == "normal")
        return s;
    auto out = s;
    const auto sat = [](const auto &v) { return std::max({v[0], v[1], v[2]}) - std::min({v[0], v[1], v[2]}); };
    if (mode == "hue") {
        setSat(out, sat(b));
        setLum(out, lum(b));
        out[3] = b[3];
    } else if (mode == "saturation") {
        out = b;
        setSat(out, sat(s));
        setLum(out, lum(b));
    } else if (mode == "color") {
        setLum(out, lum(b));
        out[3] = b[3];
    } else if (mode == "luminosity") {
        out = b;
        setLum(out, lum(s));
        out[3] = s[3];
    } else
        for (int k = 0; k < 4; ++k)
            out[k] = blendChannel(b[k], s[k], mode);
    // Only separable, white-preserving modes apply to spot colorants.
    const bool spotNormal = mode == "hue" || mode == "saturation" || mode == "color" || mode == "luminosity" ||
                            mode == "difference" || mode == "exclusion";
    for (size_t k = 4; k < N; ++k)
        out[k] = spotNormal ? s[k] : blendChannel(b[k], s[k], mode);
    return out;
}
// Blur, feather, shadows and glows act on coverage and one flat colour, so
// they hold in any component plane. Every other raster effect (grain,
// halftone, mezzotint, glass, recolour) reads the picture's own colour.
bool planeEffect(const QString &type) {
    return type == "blur" || type == "feather" || type == "drop-shadow" || type == "inner-shadow"
        || type == "outer-glow" || type == "inner-glow";
}
bool pictureEffects(const QList<Effect> &effects) {
    for (const auto &effect : effects)
        if (effect.enabled && Effects::isRaster(effect.type) && !planeEffect(effect.type)) return true;
    return false;
}
template <size_t N> class Compositor {
  public:
    QSet<const Node *> afterStop;
    using Pixel = ComponentPixel<N>;
    using Buffer = std::vector<Pixel>;
    Colors colors;
    QStringList spots;
    QList<Components> equivalents;
    QList<QList<Components>> curves;
    QString definitions;
    int count() const { return 4 + spots.size(); }
    int channel(const QString &name) const {
        if(name=="None")return -1;
        const int process=QStringList{"Cyan","Magenta","Yellow","Black"}.indexOf(name);
        return process>=0?process:spots.contains(name)?4+spots.indexOf(name):-2;
    }
    PdfDeviceN::PaintData deviceN(const Paint &paint,const QString &space) const {
        if(maskDepth)return {};
        auto data=PdfDeviceN::paint(paint);
        for(const auto &name:data.names) {
            const int k=channel(name);
            if(k==-2||(k>=0&&k<4&&(space!="cmyk"||!colors.rawProcess(data.definition))))return {};
        }
        return data;
    }
    int spot(const Paint &p) const {
        if (maskDepth)
            return -1;
        if (p.kind == Paint::Color && !p.global.isEmpty())
            return spots.indexOf(p.global);
        const auto data = decode(p.pdfSource);
        const auto tints = data.value("tints").toArray(), samples = data.value("samples").toArray();
        QList<QColor> previews;
        if (p.isGradient())
            for (const auto &s : p.stops)
                previews.append(s.color);
        else if (p.isMesh())
            for (const auto &s : p.mesh.colorSource().corners)
                previews.append(s.color);
        if (previews.isEmpty() || samples.size() != previews.size() || tints.size() != previews.size())
            return -1;
        for (qsizetype i = 0; i < previews.size(); ++i) {
            const auto row = samples[i].toArray();
            const QColor saved(row.isEmpty() ? QString() : row[0].toString());
            const auto &v = previews[i];
            const double t = tints[i].toDouble(NAN);
            if (!saved.isValid() || saved.redF() != v.redF() || saved.greenF() != v.greenF() ||
                saved.blueF() != v.blueF() || !std::isfinite(t) || t < 0 || t > 1)
                return -1;
        }
        return spots.indexOf(data.value("spot").toString());
    }
    QSize size;
    RenderOptions options;
    QTransform view;
    qsizetype allocated = 0;
    int maskDepth = 0;
    QSet<const Node *> deferredClips;
    bool svgSymbolContext = false;
    bool preserveInks = false;
    explicit Compositor(const QString &defs, const QString &pressWorkingSpace = {}) : colors(defs, pressWorkingSpace), definitions(defs) {}
    bool rasterEffects(const Node *n, int depth = 0) const {
        if (depth > 128 || n->type == NodeType::Use || SvgFilters::forNode(n).active() || Effects::anyRaster(n->style.effects) ||
            Effects::anyRaster(n->style.fillEffects) || Effects::anyRaster(n->style.strokeEffects))
            return true;
        for (const auto &row : n->style.extras)
            if (row.enabled && Effects::anyRaster(row.effects))
                return true;
        for (const auto &child : n->children)
            if (rasterEffects(child.get(), depth + 1))
                return true;
        return false;
    }
    void inks(const Document *doc) {
        if constexpr (N > 4)
            if (doc)
                for (const auto &ink : doc->globalColors)
                    if (ink.spot && !spots.contains(ink.name) && spots.size() < int(N) - 4) {
                        spots.append(ink.name);
                        equivalents.append(colors.fromPreview(ink.color, "cmyk"));
                        curves.append(QList<Components>());
                    }
        if constexpr (N > 4)
            if (doc) {
                QXmlStreamReader reader("<defs xmlns:omavector=\"https://omavector.app/ns\">" + definitions +
                                        "</defs>");
                int work = 60;
                while (!reader.atEnd() && work > 0) {
                    reader.readNext();
                    if (!reader.isStartElement() || !definitionElement(reader,"pdf-ink"))
                        continue;
                    --work;
                    const auto data = decode(reader.attributes().value("data").toString(), 32768);
                    const int ink = spots.indexOf(data.value("name").toString());
                    const auto samples = data.value("samples").toArray();
                    if (data.value("v").toInt() != 1 || ink < 0 || samples.size() != 257 ||
                        data.value("base").toString() !=
                            doc->globalColors[doc->globalColorIndex(spots[ink])].color.name())
                        continue;
                    QList<Components> curve;
                    bool valid = true;
                    for (const auto &sample : samples) {
                        const auto a = sample.toArray();
                        if (a.size() != 3) {
                            valid = false;
                            break;
                        }
                        Components rgb{};
                        for (int k = 0; k < 3; ++k) {
                            const double v = a[k].toDouble(NAN);
                            if (!std::isfinite(v) || v < 0 || v > 1)
                                valid = false;
                            rgb[k] = v;
                        }
                        curve.append(colors.convert(rgb, "rgb", "cmyk"));
                    }
                    if (valid)
                        curves[ink] = curve;
                }
            }
    }
    Buffer node(const Node *, const QTransform &, const QString &, const Buffer *, bool, int = 0, QRect * = nullptr);
    std::vector<float> mask(const ClipDef &, const QTransform &);

  private:
    Buffer composeNode(const Node *, const QTransform &, const QString &, const Buffer *, bool, int);
    QImage plane(const Node *, const QTransform &, const QString &, int, bool);
    std::optional<QPainterPath> combinedClip(const Node *, const QTransform &, QList<const Node *> &);
    void coverage(Buffer &, const Node *, const QTransform &, bool, const QPainterPath * = nullptr);
    void effects(Buffer &, const Node *, const QTransform &, const QString &);
    void planeEffects(Buffer &, const QList<Effect> &, const QTransform &, const QString &);
    void pictureRun(Buffer &, const QList<Effect> &, const QTransform &, const QString &);
    // RGB with no inks is one colour plane, where such an effect already sees
    // the picture. Retained ink plates are never reached with one (printpdf).
    bool wholePicture(const Node *n, const QString &space) const {
        return !preserveInks && (colors.channels(space) == 4 || !spots.isEmpty()) && pictureEffects(n->style.effects);
    }
    void filter(Buffer &, const SvgFilters::Request &, const QTransform &, const QString &);
    bool svgContext(const Node *n) const {
        return svgContextFor(n, options, svgSymbolContext);
    }
    bool svgLayer(const Node *n) const {
        if (n->extraAttrs.value("isolation") == "isolate" || n->style.opacity < 1 ||
            !n->style.blend.isEmpty() || Effects::anyRaster(n->style.effects) || SvgFilters::forNode(n).active())
            return true;
        if (options.clips) {
            const auto clip = options.clips->constFind(n->clipRef), mask = options.clips->constFind(n->maskRef);
            if ((clip != options.clips->cend() && !clip->isMask && clip->content) ||
                (mask != options.clips->cend() && mask->isMask && mask->content)) return true;
        }
        return n->type == NodeType::Use && SceneRenderer::svgInterpolation(n) == "linearRGB";
    }
};
// A live repeat, a live blend and an intertwine paint more than their
// children once each in order, and a guide paints none of them: the scene
// renderer draws such a node whole into each component plane, like a leaf.
bool rendererOwned(const Node *n) { return n->isRepeat() || n->isLiveBlend() || n->isIntertwine() || n->isGuide; }
bool plainFilledPath(const Node *n, const RenderOptions &opt) {
    return n->type == NodeType::Path && !n->isCompound()
        && !n->livePaintSource && n->livePaintFace.isEmpty() && !n->brush.isValid()
        && n->children.empty() && n->style.opacity == 1 && n->style.blend.isEmpty()
        && n->maskRef.isEmpty() && n->clipRef.isEmpty() && !SvgFilters::forNode(n).active()
        && n->style.stroke.paint.kind == Paint::None && n->style.extras.isEmpty()
        && n->style.effects.isEmpty() && n->style.fillEffects.isEmpty() && n->style.strokeEffects.isEmpty()
        && !opt.overrides && !opt.paintPhaseNode && !opt.replaceNode && !opt.stopAfter;
}
template <size_t N>
QImage Compositor<N>::plane(const Node *n, const QTransform &transform, const QString &space, int index, bool shape) {
    // Solid artwork keeps the component buffer's precision: quantizing a
    // multi-piece text leaf here changes it relative to exported outline paths.
    // Qt 6.11's rotated float-gradient spans can corrupt alpha after earlier
    // renders (also see RasterSurface). Retain the integer path for masks and
    // complex paints, including gradients reached through patterns or brushes.
    const auto solid = [](const Paint &paint) { return paint.kind == Paint::None || paint.kind == Paint::Color; };
    const bool floating = !maskDepth && n->type != NodeType::Image && !n->brush.isValid() && !(n->isContainer() && rendererOwned(n)) &&
        solid(n->style.fill) && solid(n->style.stroke.paint) &&
        std::all_of(n->style.extras.cbegin(), n->style.extras.cend(), [&](const AppearanceItem &row) {
            return !row.enabled || solid(row.activePaint());
        });
    QImage image(size, floating ? QImage::Format_RGBA32FPx4_Premultiplied : QImage::Format_RGBA64_Premultiplied);
    if (image.isNull()) throw std::runtime_error("Cannot allocate PDF component plane");
    image.fill(Qt::transparent);
    QPainter qp(&image);
    QtPainter p(qp);
    p.setAntialias(true);
    p.setSmoothImages(true);
    p.setTransform(transform, false);
    RenderOptions opt = options;
    // node() already cropped this component plane with instance-aware bounds;
    // ordinary scene culling has no equivalent override context.
    opt.cullToClip = false;
    opt.pdfRendering = true;
    opt.drawImage = {};
    opt.colorData = true;
    opt.liveGeneration = 0;
    opt.mapPaint = [&](const Paint &paint) {
        const auto multi=deviceN(paint,space);
        if(multi.valid()&&!shape) {
            Paint mapped=colors.paint(paint,space,0,false);int sample=0;
            const auto map=[&](QColor &color) {
                const auto &tints=multi.samples[sample++];std::array<double,3> values{1,1,1};
                for(int i=0;i<multi.names.size();++i) {
                    const int k=channel(multi.names[i]);
                    for(int j=0;j<3;++j) {
                        const int target=index==0?j:index==1?3:4+3*(index-2)+j;
                        if(k==target)values[j]=1-tints[i];
                    }
                }
                color=QColor::fromRgbF(values[0],values[1],values[2],color.alphaF());
            };
            if(mapped.kind==Paint::Color)map(mapped.color);
            else if(mapped.isGradient())for(auto &stop:mapped.stops)map(stop.color);
            else if(mapped.isMesh())mapped.mesh.mapColors([&](QColor color,int){map(color);return color;});
            return mapped;
        }
        const int ink = spot(paint);
        if (shape || (index < 2 && ink < 0))
            return colors.paint(paint, space, index, shape);
        Paint mapped = colors.paint(paint, space, 0, false);
        const auto tints = decode(paint.pdfSource).value("tints").toArray();
        int sample = 0;
        auto map = [&](QColor &color) {
            const double tint = paint.kind == Paint::Color ? paint.inkTint
                                : sample < tints.size()    ? tints[sample].toDouble()
                                                           : 0;
            ++sample;
            std::array<double, 3> values{1, 1, 1};
            if (index >= 2 && ink >= 0)
                for (int j = 0; j < 3; ++j)
                    if (3 * (index - 2) + j == ink)
                        values[j] = 1 - unit(tint);
            color = QColor::fromRgbF(values[0], values[1], values[2], color.alphaF());
        };
        if (mapped.kind == Paint::Color)
            map(mapped.color);
        else if (mapped.isGradient())
            for (auto &stop : mapped.stops)
                map(stop.color);
        else if (mapped.isMesh())
            mapped.mesh.mapColors([&](QColor color,int){map(color);return color;});
        else if (mapped.isFreeform())
            for (auto &point : mapped.freeform.points)
                map(point.color);
        return mapped;
    };
    opt.mapColor = [&](const QColor &c) {
        auto v = colors.fromPreview(c, space);
        if (colors.channels(space) == 1)
            v[1] = v[2] = v[0];
        if (colors.channels(space) == 4)
            for (double &x : v)
                x = 1 - x;
        return shape        ? QColor(Qt::white)
               : index >= 2 ? QColor::fromRgbF(1, 1, 1, c.alphaF())
                            : QColor::fromRgbF(unit(v[index ? 3 : 0]), unit(v[index ? 3 : 1]), unit(v[index ? 3 : 2]),
                                               c.alphaF());
    };
    opt.mapImage = [&](const Node *node, const QImage &input) {
        return colors.image(node, input, space, index, shape, maskDepth ? QStringList() : spots, !maskDepth);
    };
    // A plain filled path already has exactly the state this component
    // plane needs. Painting it directly avoids rebuilding an unchanged copy
    // of its style and editable geometry.
    const bool direct = plainFilledPath(n, opt);
    if (direct) SceneRenderer::renderNode(p, n, opt);
    else {
        auto copy = paintCopy(n);
        copy->owner = options.doc;
        copy->style.opacity = 1;
        copy->style.blend.clear();
        copy->maskRef.clear();
        copy->clipRef.clear();
        // Filters consume the completed RGB source, not individual ink/component
        // planes. composeNode applies the resolved filter once, before coverage.
        copy->extraAttrs.remove("filter");
        SceneRenderer::renderNode(p, copy.get(), opt);
    }
    qp.end();
    const QImage result = OmaColor::toPaintFormat(image);
    if (result.isNull()) throw std::runtime_error("Cannot convert PDF component plane");
    return result;
}
template <size_t N> std::vector<float> Compositor<N>::mask(const ClipDef &mask, const QTransform &transform) {
    ++maskDepth;
    struct DepthGuard {
        int &depth;
        ~DepthGuard() { --depth; }
    } depthGuard{maskDepth};
    const auto meta = decode(mask.extraAttrs.value("omavector:pdf-mask"), 4096);
    const QString space = meta.value("space").toString();
    const auto background = meta.value("backdrop").toArray();
    const bool source = meta.value("v").toInt() == 1 && colors.hasSpace(space) && background.size() == 4;
    const int channels = colors.channels(space);
    Components bc{};
    if (source)
        for (int i = 0; i < 4; ++i)
            bc[i] = unit(background[i].toDouble());
    if (source && channels == 1)
        bc[1] = bc[2] = bc[0];
    Buffer backdrop;
    if (source && !mask.alphaMask) {
        Pixel p;
        p.alpha = 1;
        for (int k = 0; k < 4; ++k)
            p.c[k] = channels == 4 ? 1 - bc[k] : bc[k];
        backdrop.assign(size_t(size.width()) * size.height(), p);
    }
    const Buffer values = node(mask.content.get(), transform, source ? space : QString("rgb"),
                               backdrop.empty() ? nullptr : &backdrop, false, maskDepth);
    std::vector<float> out(values.size());
    for (size_t i = 0; i < values.size(); ++i) {
        const auto &v = values[i];
        float a = v.alpha;
        if (!mask.alphaMask) {
            if (source) {
                Components c{};
                for (int k = 0; k < 4; ++k)
                    c[k] = (channels == 4 ? 1 - v.c[k] : v.c[k]) * v.alpha + bc[k] * (1 - v.alpha);
                a = colors.luminosity(c, space);
            } else
                a = (mask.pdfLuminosity ? lum(v.c) : .2125f * v.c[0] + .7154f * v.c[1] + .0721f * v.c[2]) * v.alpha +
                    mask.luminosityBackdrop * (1 - v.alpha);
        }
        if (mask.maskTransfer.size() > 1) {
            const float t = unit(a) * (mask.maskTransfer.size() - 1);
            const int j = std::min(int(t), int(mask.maskTransfer.size() - 2));
            a = mask.maskTransfer[j] + (t - j) * (mask.maskTransfer[j + 1] - mask.maskTransfer[j]);
        }
        out[i] = unit(a);
    }
    return out;
}
template <size_t N>
std::optional<QPainterPath> Compositor<N>::combinedClip(const Node *n, const QTransform &parent,
                                                       QList<const Node *> &deferred) {
    if (!options.clips || n->clipRef.isEmpty() || deferredClips.contains(n)) return {};
    const auto rootClip = options.clips->constFind(n->clipRef);
    if (rootClip == options.clips->cend() || rootClip->isMask || !rootClip->content) return {};
    std::optional<QPainterPath> path;
    QTransform transform = parent;
    const Node *current = n;
    for (int depth = 0; depth < 128; ++depth) {
        ReadBudget::checkpoint();
        // A single non-isolated branch contributes one colour and coverage.
        // Its opacity and blend mode do not make geometric clips independent
        // alpha masks: intersect once across those appearance groups. Masks,
        // isolation, knockout, effects and multiple siblings remain boundaries.
        // Keep every editable node and clip untouched.
        const auto meta = groupMetadata(current);
        if (!current->isContainer() || current->isCompound() || current->isLivePaint()
            || !current->visible || svgContext(current) || !current->maskRef.isEmpty()
            || !current->style.effects.isEmpty() || !current->style.fillEffects.isEmpty()
            || !current->style.strokeEffects.isEmpty() || !current->style.extras.isEmpty()
            || SvgFilters::forNode(current).active() || meta.value("isolated").toBool()
            || meta.value("knockout").toBool() || !meta.value("space").toString().isEmpty()
            || current->extraAttrs.value("isolation") == "isolate") break;
        transform = current->transform * transform;
        const auto clip = options.clips->constFind(current->clipRef);
        if (clip != options.clips->cend() && !clip->isMask && clip->content) {
            const QRectF bbox = current->localPath().controlPointRect();
            const QTransform space = clip->objectBounds
                ? QTransform(bbox.width(), 0, 0, bbox.height(), bbox.x(), bbox.y()) * transform : transform;
            const QPainterPath next = space.map(clip->unitedPath());
            // Intersect in device coordinates so curve subdivision follows
            // the actual output resolution, including fractional zoom/DPR.
            if (path && *path != next) *path = path->intersected(next);
            else if (!path) path = next;
            if (current != n) deferred.append(current);
        }
        if (current->children.size() != 1 || rendererOwned(current)) break;
        current = current->children.front().get();
    }
    return deferred.isEmpty() ? std::nullopt : path;
}
template <size_t N>
void Compositor<N>::coverage(Buffer &pixels, const Node *n, const QTransform &transform, bool alphaShape,
                             const QPainterPath *combined) {
    if (!options.clips)
        return;
    const QTransform world = n->transform * transform;
    const QRectF bbox = n->localPath().controlPointRect();
    const auto contentSpace = [&](const ClipDef &d) {
        return d.objectBounds ? QTransform(bbox.width(), 0, 0, bbox.height(), bbox.x(), bbox.y()) * world : world;
    };
    const auto clip = options.clips->constFind(n->clipRef);
    if (!deferredClips.contains(n) && clip != options.clips->cend() && !clip->isMask && clip->content) {
        QImage image(size, QImage::Format_RGBA64_Premultiplied);
        image.fill(Qt::transparent);
        {
            QtPainter p(image);
            p.setAntialias(true);
            p.setTransform(combined ? QTransform() : contentSpace(*clip), false);
            p.fillPath(combined ? *combined : clip->unitedPath(), QBrush(Qt::white));
        }
        for (int y = 0; y < size.height(); ++y) {
        ReadBudget::checkpoint();
            const auto *row = reinterpret_cast<const QRgba64 *>(image.constScanLine(y));
            for (int x = 0; x < size.width(); ++x) {
                auto &v = pixels[size_t(y) * size.width() + x];
                const float a = row[x].alpha() / 65535.f;
                v.alpha *= a;
                v.shape *= a;
            }
        }
    }
    const auto mask = options.clips->constFind(n->maskRef);
    if (mask == options.clips->cend() || !mask->isMask || !mask->content)
        return;
    if (++maskDepth > 12) {
        --maskDepth;
        return;
    }
    struct Guard {
        int &d;
        ~Guard() { --d; }
    } guard{maskDepth};
    const auto values = this->mask(*mask, contentSpace(*mask));
    QImage region(size, QImage::Format_RGBA64_Premultiplied);
    region.fill(Qt::transparent);
    {
        QtPainter p(region);
        p.setAntialias(true);
        p.setTransform(world, false);
        p.fillRect(mask->regionRect(bbox), QBrush(Qt::white));
    }
    for (int y = 0; y < size.height(); ++y) {
        ReadBudget::checkpoint();
        const auto *row = reinterpret_cast<const QRgba64 *>(region.constScanLine(y));
        for (int x = 0; x < size.width(); ++x) {
            const size_t i = size_t(y) * size.width() + x;
            const float a = values[i] * row[x].alpha() / 65535.f;
            pixels[i].alpha *= a;
            if (alphaShape)
                pixels[i].shape *= a;
        }
    }
}
template <size_t N>
void Compositor<N>::effects(Buffer &pixels, const Node *n, const QTransform &world, const QString &space) {
    if (!Effects::anyRaster(n->style.effects))
        return;
    if (!wholePicture(n, space)) {
        planeEffects(pixels, n->style.effects, world, space);
        return;
    }
    // Keep the list's order: each stretch of one kind runs together.
    QList<Effect> run;
    bool picture = false;
    const auto flush = [&] {
        if (run.isEmpty()) return;
        if (picture) pictureRun(pixels, run, world, space);
        else planeEffects(pixels, run, world, space);
        run.clear();
    };
    for (const auto &effect : n->style.effects) {
        if (!effect.enabled || !Effects::isRaster(effect.type)) continue;
        if (planeEffect(effect.type) == picture) { flush(); picture = !picture; }
        run.append(effect);
    }
    flush();
}
// The effect sees the visible RGB once, in linear light as on the scene
// renderer's layer, and the result is separated again. Ink plates of the
// affected pixels become process colour, as for an SVG filter.
template <size_t N>
void Compositor<N>::pictureRun(Buffer &pixels, const QList<Effect> &list, const QTransform &world, const QString &space) {
    const qreal scale = std::max(std::hypot(world.m11(), world.m12()), std::hypot(world.m21(), world.m22()));
    const int channels = colors.channels(space);
    const auto decode = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
    const auto encode = [](double v) { return v <= .0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - .055; };
    QImage image(size, OmaColor::PaintFormat);
    if (image.isNull()) throw std::runtime_error("Cannot allocate effect layer");
    for (int y = 0; y < size.height(); ++y) {
        ReadBudget::checkpoint();
        auto *row = reinterpret_cast<float *>(image.scanLine(y));
        for (int x = 0; x < size.width(); ++x) {
            const auto &p = pixels[size_t(y) * size.width() + x];
            Components source{};
            for (int k = 0; k < 4; ++k) source[k] = channels == 4 ? 1 - p.c[k] : p.c[k];
            bool inked = false;
            if constexpr (N > 4)
                for (int ink = 0; ink < spots.size(); ++ink) inked |= p.alpha > 0 && p.c[4 + ink] < 1 - 1e-7;
            if (inked) {
                source = colors.convert(source, space, "cmyk");
                if constexpr (N > 4)
                    for (int ink = 0; ink < spots.size(); ++ink) {
                        const double tint = unit(1 - p.c[4 + ink]);
                        for (int k = 0; k < 4; ++k) {
                            if (curves[ink].size() == 257) {
                                const double t = tint * 256; const int j = std::min(int(t), 255);
                                source[k] += curves[ink][j][k] * (1 - (t - j)) + curves[ink][j + 1][k] * (t - j);
                            } else source[k] += tint * equivalents[ink][k];
                        }
                    }
                source = colors.convert(source, "cmyk", "rgb");
            } else source = colors.convert(source, space, "rgb");
            const float alpha = float(unit(p.alpha));
            for (int k = 0; k < 3; ++k) row[4 * x + k] = float(decode(unit(source[k]))) * alpha;
            row[4 * x + 3] = alpha;
        }
    }
    for (auto effect : list) {
        Effects::setPatternOrigin(effect, -world.map(QPointF()));
        Effects::applyRaster(image, effect, scale);
    }
    image = OmaColor::toPaintFormat(std::move(image));
    if (image.isNull()) throw std::runtime_error("Cannot allocate effect layer");
    // Grain, mezzotint and recolour leave coverage alone, so the shape plane
    // stays what it was (an object less than opaque still knocks out what is
    // under it). Halftone and glass move coverage: the same effects over the
    // shape alone, on white, say where it went.
    bool reshapes = false;
    for (const auto &effect : list) reshapes |= effect.type == "halftone" || effect.type == "glass";
    QImage shapes;
    if (reshapes) {
        shapes = QImage(size, QImage::Format_RGBA64_Premultiplied);
        if (shapes.isNull()) throw std::runtime_error("Cannot allocate effect layer");
        for (int y = 0; y < size.height(); ++y) {
            ReadBudget::checkpoint();
            auto *row = reinterpret_cast<QRgba64 *>(shapes.scanLine(y));
            for (int x = 0; x < size.width(); ++x)
                row[x] = QColor::fromRgbF(1, 1, 1, unit(pixels[size_t(y) * size.width() + x].shape)).rgba64().premultiplied();
        }
        for (auto effect : list) {
            Effects::setPatternOrigin(effect, -world.map(QPointF()));
            Effects::applyRaster(shapes, effect, scale);
        }
        shapes = shapes.convertToFormat(QImage::Format_RGBA64_Premultiplied);
        if (shapes.isNull()) throw std::runtime_error("Cannot allocate effect layer");
    }
    for (int y = 0; y < size.height(); ++y) {
        ReadBudget::checkpoint();
        const auto *row = reinterpret_cast<const float *>(image.constScanLine(y));
        const auto *shapeRow = reshapes ? reinterpret_cast<const QRgba64 *>(shapes.constScanLine(y)) : nullptr;
        for (int x = 0; x < size.width(); ++x) {
            auto &p = pixels[size_t(y) * size.width() + x];
            p.alpha = float(unit(row[4 * x + 3]));
            if (shapeRow) p.shape = shapeRow[x].alpha() / 65535.f;
            Components rgb{};
            if (p.alpha > 1e-12f) for (int k = 0; k < 3; ++k) rgb[k] = encode(unit(row[4 * x + k] / p.alpha));
            auto source = colors.convert(rgb, "rgb", space);
            if (channels == 1) source[1] = source[2] = source[0];
            for (int k = 0; k < 4; ++k) p.c[k] = channels == 4 ? 1 - source[k] : source[k];
            if constexpr (N > 4) for (int k = 4; k < count(); ++k) p.c[k] = 1;
        }
    }
}
template <size_t N>
void Compositor<N>::planeEffects(Buffer &pixels, const QList<Effect> &list, const QTransform &world, const QString &space) {
    const qreal scale = std::max(std::hypot(world.m11(), world.m12()), std::hypot(world.m21(), world.m22()));
    const int spotPasses = (spots.size() + 2) / 3;
    const int processPasses = colors.channels(space) == 4 ? 2 : 1;
    const int planes = processPasses + spotPasses + 1;
    const Buffer original = pixels;
    for (int pass = 0; pass < planes; ++pass) {
        const bool shape = pass == planes - 1;
        QImage image(size, QImage::Format_RGBA64_Premultiplied);
        for (int y = 0; y < size.height(); ++y) {
        ReadBudget::checkpoint();
            auto *row = reinterpret_cast<QRgba64 *>(image.scanLine(y));
            for (int x = 0; x < size.width(); ++x) {
                const auto &v = original[size_t(y) * size.width() + x];
                const float a = shape ? v.shape : v.alpha;
                const auto component = [&](int j) {
                    if (shape)
                        return 1.;
                    const int k = pass < processPasses ? (pass ? 3 : j) : 4 + 3 * (pass - processPasses) + j;
                    return k < count() ? unit(v.c[k]) : 1.;
                };
                row[x] = QColor::fromRgbF(component(0), component(1), component(2), unit(a)).rgba64().premultiplied();
            }
        }
        for (auto effect : list)
            if (effect.enabled && Effects::isRaster(effect.type)) {
                const auto c = shape ? QColor(Qt::white)
                               : pass >= processPasses
                                   ? QColor::fromRgbF(1, 1, 1, effect.color.alphaF())
                                   : colors.paint(Paint::solid(effect.color), space, pass == 1, shape).color;
                effect.color = c;
                Effects::setPatternOrigin(effect, -world.map(QPointF()));
                Effects::applyRaster(image, effect, scale);
            }
        image = image.convertToFormat(QImage::Format_RGBA64_Premultiplied);
        for (int y = 0; y < size.height(); ++y) {
        ReadBudget::checkpoint();
            const auto *row = reinterpret_cast<const QRgba64 *>(image.constScanLine(y));
            for (int x = 0; x < size.width(); ++x) {
                auto &v = pixels[size_t(y) * size.width() + x];
                const auto c = row[x].unpremultiplied();
                if (shape)
                    v.shape = row[x].alpha() / 65535.f;
                else {
                    v.alpha = row[x].alpha() / 65535.f;
                    if (pass >= processPasses) {
                        const float values[3] = {c.red() / 65535.f, c.green() / 65535.f, c.blue() / 65535.f};
                        for (int j = 0; j < 3; ++j) {
                            const int k = 4 + 3 * (pass - processPasses) + j;
                            if (k < count() && k < int(N))
                                v.c[k] = values[j];
                        }
                    } else if (pass)
                        v.c[3] = c.red() / 65535.f;
                    else {
                        v.c[0] = c.red() / 65535.f;
                        v.c[1] = c.green() / 65535.f;
                        v.c[2] = c.blue() / 65535.f;
                    }
                }
            }
        }
    }
}
template <size_t N>
void Compositor<N>::filter(Buffer &pixels, const SvgFilters::Request &request, const QTransform &world,
                           const QString &space) {
    if (!request.active()) return;
    QImage image(size, QImage::Format_RGBA32FPx4_Premultiplied);
    if (image.isNull()) throw std::runtime_error("Cannot allocate SVG filter source");
    const int channels = colors.channels(space);
    for (int y = 0; y < size.height(); ++y) {
        ReadBudget::checkpoint();
        auto *row = reinterpret_cast<float *>(image.scanLine(y));
        for (int x = 0; x < size.width(); ++x) {
            const auto &p = pixels[size_t(y) * size.width() + x];
            Components source{};
            for (int k = 0; k < 4; ++k) source[k] = channels == 4 ? 1 - p.c[k] : p.c[k];
            if constexpr (N > 4) {
                bool inked = false;
                for (int ink = 0; ink < spots.size(); ++ink) inked |= p.alpha > 0 && p.c[4 + ink] < 1 - 1e-7;
                if (inked) {
                    if (preserveInks) throw std::runtime_error("SVG filters require colour conversion; named ink plates cannot be retained");
                    // A display/proof filter consumes the visible RGB source.
                    // Arbitrary SVG colour graphs cannot preserve spot plates.
                    source = colors.convert(source, space, "cmyk");
                    for (int ink = 0; ink < spots.size(); ++ink) {
                        const double tint = unit(1 - p.c[4 + ink]);
                        for (int k = 0; k < 4; ++k) {
                            if (curves[ink].size() == 257) {
                                const double t = tint * 256; const int j = std::min(int(t), 255);
                                source[k] += curves[ink][j][k] * (1 - (t - j)) + curves[ink][j + 1][k] * (t - j);
                            } else source[k] += tint * equivalents[ink][k];
                        }
                    }
                    source = colors.convert(source, "cmyk", "rgb");
                } else source = colors.convert(source, space, "rgb");
            } else source = colors.convert(source, space, "rgb");
            for (int k = 0; k < 3; ++k) row[4 * x + k] = unit(source[k]) * p.alpha;
            row[4 * x + 3] = p.alpha;
        }
    }
    image = OmaColor::toPaintFormat(SvgFilters::apply(image, request, world));
    if (image.isNull()) throw std::runtime_error("Cannot allocate SVG filter result");
    for (int y = 0; y < size.height(); ++y) {
        ReadBudget::checkpoint();
        const auto *row = reinterpret_cast<const float *>(image.constScanLine(y));
        for (int x = 0; x < size.width(); ++x) {
            auto &p = pixels[size_t(y) * size.width() + x];
            p.alpha = p.shape = unit(row[4 * x + 3]);
            Components rgb{};
            if (p.alpha > 1e-12f) for (int k = 0; k < 3; ++k) rgb[k] = row[4 * x + k] / p.alpha;
            auto source = colors.convert(rgb, "rgb", space);
            if (channels == 1) source[1] = source[2] = source[0];
            for (int k = 0; k < 4; ++k) p.c[k] = channels == 4 ? 1 - source[k] : source[k];
            if constexpr (N > 4) for (int k = 4; k < count(); ++k) p.c[k] = 1;
        }
    }
}
template <size_t N>
typename Compositor<N>::Buffer Compositor<N>::node(const Node *n, const QTransform &parent, const QString &parentSpace,
                                                   const Buffer *backdrop, bool parentKnockout, int depth, QRect *region) {
    ReadBudget::checkpoint();
    if (afterStop.contains(n) || !n->visible || (!options.skipId.isEmpty() && n->id == options.skipId)) {
        if (region) { *region = {}; return {}; }
        return Buffer(size_t(size.width()) * size.height());
    }
    if (depth > 128)
        throw std::runtime_error("PDF composition exceeds its nesting limit");
    const QRect frame(QPoint(), size);
    const QTransform world = n->transform * parent;
    QRectF bounds = world.mapRect(componentBounds(n, options));
    if (options.clips && !n->clipRef.isEmpty() && !rasterEffects(n)) {
        const auto clip = options.clips->constFind(n->clipRef);
        if (clip != options.clips->cend() && !clip->isMask && clip->content) {
            const QRectF bbox = n->localPath().controlPointRect();
            const auto transform = clip->objectBounds
                ? QTransform(bbox.width(), 0, 0, bbox.height(), bbox.x(), bbox.y()) * world : world;
            // Effects need samples beyond the clip edge; leave their working
            // region intact. Plain clipped gradients can use the clip's bounds.
            bounds = bounds.intersected(transform.mapRect(clip->unitedPath().controlPointRect()));
        }
    }
    const QRect area = bounds.adjusted(-2, -2, 2, 2).intersected(QRectF(frame)).toAlignedRect().intersected(frame);
    if (region)
        *region = area;
    if (area == frame)
        return composeNode(n, parent, parentSpace, backdrop, parentKnockout, depth);

    // Work in the object's painted region, including stroke/effect reach and
    // antialiasing. Illustrator often attaches page-sized masks to tiny shapes;
    // evaluating every mask and component plane across the tile stalls the UI.
    const qsizetype bytes = (region ? 0 : qsizetype(size.width()) * size.height() * sizeof(Pixel)) +
                            (backdrop ? qsizetype(area.width()) * area.height() * sizeof(Pixel) : 0);
    if (allocated + bytes > 512LL * 1024 * 1024)
        throw std::runtime_error("PDF composition exceeds its working-memory limit");
    Buffer result(region ? 0 : size_t(size.width()) * size.height());
    if (area.isEmpty())
        return result;
    const QSize originalSize = size;
    allocated += bytes;
    struct Restore {
        Compositor &owner;
        QSize size;
        qsizetype bytes;
        ~Restore() { owner.size = size; owner.allocated -= bytes; }
    } restore{*this, originalSize, bytes};
    Buffer croppedBackdrop;
    if (backdrop) {
        croppedBackdrop.resize(size_t(area.width()) * area.height());
        for (int y = 0; y < area.height(); ++y)
            std::copy_n(backdrop->begin() + size_t(y + area.y()) * originalSize.width() + area.x(), area.width(),
                        croppedBackdrop.begin() + size_t(y) * area.width());
    }
    size = area.size();
    auto pixels = composeNode(n, parent * QTransform::fromTranslate(-area.x(), -area.y()), parentSpace,
                              backdrop ? &croppedBackdrop : nullptr, parentKnockout, depth);
    if (region)
        return pixels;
    for (int y = 0; y < area.height(); ++y)
        std::copy_n(pixels.begin() + size_t(y) * area.width(), area.width(),
                    result.begin() + size_t(y + area.y()) * originalSize.width() + area.x());
    return result;
}
template <size_t N>
typename Compositor<N>::Buffer Compositor<N>::composeNode(const Node *n, const QTransform &parent,
                                                          const QString &parentSpace, const Buffer *backdrop,
                                                          bool parentKnockout, int depth) {
    ReadBudget::checkpoint();
    ReadBudget::Memory memory(qint64(size.width())*size.height()*(4*qint64(sizeof(Pixel))+64), "a compositing layer");
    QScopedValueRollback<bool> symbolContext(svgSymbolContext);
    svgSymbolContext = svgContext(n);
    const bool svgIsolated = svgSymbolContext && svgLayer(n);
    const QString interpolation = svgSymbolContext ? SceneRenderer::svgInterpolation(n) : QString();
    const auto svgFilter = SvgFilters::forNode(n);
    // A retained symbol is a non-isolated group unless its own metadata says
    // otherwise. Rasterizing the entire Use as a leaf loses the page backdrop
    // needed by blended children, even in the ordinary four-channel preview.
    const bool skipped = !n->visible || (!options.skipId.isEmpty() && n->id == options.skipId);
    const auto incomingTint = options.tint;
    const auto incomingTintAmount = options.tintAmount;
    const auto incomingOverrides = options.overrides;
    const auto incomingSkip = options.skipId;
    const auto incomingInstance = options.instance;
    const auto restoreContext = [&] {
        options.tint = incomingTint;
        options.tintAmount = incomingTintAmount;
        options.overrides = incomingOverrides;
        options.skipId = incomingSkip;
        options.instance = incomingInstance;
    };
    const auto contextGuard = qScopeGuard(restoreContext);
    // Keep the renderer's shared depth and expansion limits active throughout
    // target composition, including every nested bounds/plane traversal.
    std::optional<UseDepthGuard> useGuard;
    std::unique_ptr<Node> instance;
    if (n->type == NodeType::Use && options.doc && depth <= 128) {
        useGuard.emplace();
        if (!useGuard->ok) return Buffer(size_t(size.width()) * size.height());
        const Node *target = options.doc->useTarget(n);
        if (target) {
            // Match SceneRenderer's nested instance context: the outer tint
            // wins, while a nonempty inner override map replaces the outer map.
            if (n->tintAmount > 0 && n->tint.isValid() && options.tintAmount <= 0) {
                options.tint = n->tint;
                options.tintAmount = n->tintAmount;
            }
            if (!n->overrides.isEmpty()) options.overrides = &n->overrides;
            options.skipId.clear();
            options.instance = qHashMulti(0x5bd1e995u, options.instance, quintptr(n));
            instance = std::make_unique<Node>(NodeType::Group);
            instance->owner = options.doc; // Nested Use bounds resolve through document().
            instance->id = n->id;
            instance->visible = n->visible;
            instance->transform = n->transform;
            instance->style = n->style;
            instance->clipRef = n->clipRef;
            instance->maskRef = n->maskRef;
            instance->extraAttrs = n->extraAttrs;
            // Copies keep the instance's inherited SVG interpolation. Native
            // symbols enter their retained PDF context above instead.
            if (!interpolation.isEmpty()) instance->extraAttrs["color-interpolation"] = interpolation;
            auto content = std::make_unique<Node>(NodeType::Group);
            content->transform = options.doc->useTransform(n);
            const auto definitionInterpolation = SceneRenderer::svgInterpolation(target);
            if (!definitionInterpolation.isEmpty()) content->extraAttrs["color-interpolation"] = definitionInterpolation;
            if (n->symbolRef.isEmpty())
                content->appendChild(paintCopy(target));
            else
                for (const auto &child : target->children)
                    content->appendChild(paintCopy(child.get()));
            instance->appendChild(std::move(content));
            n = instance.get();
        }
    }
    // Keep overridden paints visible to ink/appearance composition as well
    // as to the component-plane renderer. Never change the shared definition.
    std::unique_ptr<Node> overridden;
    QMap<QString, NodeProps::PartOverride> remainingOverrides;
    if (n->type != NodeType::Use && (!n->isContainer() || n->isCompound()) &&
        options.overrides && options.overrides->contains(n->id)) {
        overridden = paintCopy(n);
        overridden->owner = options.doc;
        applyPartOverride(overridden.get(), options.overrides->value(n->id));
        n = overridden.get();
        // Suppress only the baked part. Pattern content can still reference
        // other overridden parts of the same symbol.
        remainingOverrides = *options.overrides;
        remainingOverrides.remove(n->id);
        options.overrides = remainingOverrides.isEmpty() ? nullptr : &remainingOverrides;
    }
    // Component composition reads styles directly as well as through the
    // painter. Apply the phase after instance overrides, without changing the
    // one editable boundary in the document.
    std::unique_ptr<Node> phaseCopy;
    if(options.paintPhaseNode && options.paintPhaseNode->id==n->id) {
        phaseCopy=paintCopy(n);phaseCopy->owner=options.doc;
        phaseCopy->style=Node::clipPaintPhase(n->style,options.strokePhase);n=phaseCopy.get();
    }
    std::unique_ptr<Node> appearance;
    if constexpr (N > 4)
        if (n->type != NodeType::Image && n->type != NodeType::Use && (!n->isContainer() || n->isCompound()) &&
            ((n->style.fill.kind != Paint::None && n->style.stroke.paint.kind != Paint::None &&
              n->style.stroke.width > 0) ||
             !n->style.extras.isEmpty())) {
            appearance = std::make_unique<Node>(NodeType::Group);
            appearance->id = n->id;
            appearance->visible = n->visible;
            appearance->transform = n->transform;
            appearance->clipRef = n->clipRef;
            appearance->maskRef = n->maskRef;
            appearance->extraAttrs = n->extraAttrs;
            appearance->style.opacity = n->style.opacity;
            appearance->style.blend = n->style.blend;
            appearance->style.effects = n->style.effects;
            const auto add = [&](const Paint &paint, const StrokeStyle *stroke, const QList<Effect> &effects,
                                 const QString &blend) {
                if (paint.kind == Paint::None || (stroke && stroke->width <= 0))
                    return;
                auto part = paintCopy(n);
                part->transform = {};
                part->clipRef.clear();
                part->maskRef.clear();
                part->style.opacity = 1;
                part->style.blend = blend;
                part->style.extras.clear();
                part->style.fillEffects.clear();
                part->style.strokeEffects.clear();
                for (auto it = part->style.effects.begin(); it != part->style.effects.end();)
                    if (Effects::isRaster(it->type) || it->type == "transform")
                        it = part->style.effects.erase(it);
                    else
                        ++it;
                if (stroke) {
                    part->style.fill = Paint::none();
                    part->style.stroke = *stroke;
                    part->style.strokeEffects = effects;
                } else {
                    part->style.fill = paint;
                    part->style.stroke.paint = Paint::none();
                    part->style.fillEffects = effects;
                }
                appearance->appendChild(std::move(part));
            };
            const auto fill = [&] { add(n->style.fill, nullptr, n->style.fillEffects, {}); };
            const auto stroke = [&] { add(n->style.stroke.paint, &n->style.stroke, n->style.strokeEffects, {}); };
            if (n->style.strokeBelow) {
                stroke();
                fill();
            } else {
                fill();
                stroke();
            }
            for (const auto &row : n->style.extras)
                if (row.enabled)
                    add(row.activePaint(), row.kind == AppearanceItem::Stroke ? &row.stroke : nullptr, row.effects,
                        row.blend);
            n = appearance.get();
        }
    if (depth > 128 ||
        allocated + qsizetype(size.width()) * size.height() * qsizetype(sizeof(Pixel)) > 512LL * 1024 * 1024)
        throw std::runtime_error("PDF composition exceeds its working-memory limit");
    Buffer result(size_t(size.width()) * size.height());
    allocated += qsizetype(result.size()) * sizeof(Pixel);
    struct Release {
        qsizetype &a;
        qsizetype n;
        ~Release() { a -= n; }
    } release{allocated, qsizetype(result.size()) * qsizetype(sizeof(Pixel))};
    if (skipped)
        return result;
    QList<const Node *> deferred;
    const auto clipIntersection = combinedClip(n, parent, deferred);
    for (const auto *child : deferred) deferredClips.insert(child);
    const auto restoreClips = qScopeGuard([&] {
        for (const auto *child : deferred) deferredClips.remove(child);
    });
    const auto meta =
        groupMetadata(n);
    const bool isGroup = n->isContainer() && !n->isCompound() && !rendererOwned(n);
    const bool isolated = svgFilter.active() || svgIsolated ||
        (meta.isEmpty() ? n->extraAttrs.value("isolation") == "isolate" : meta.value("isolated").toBool());
    const bool knockout = meta.isEmpty() ? parentKnockout : meta.value("knockout").toBool();
    const QString space = N > 4 && (n == svgRoot || n->extraAttrs.value("omavector:svg-page") == "1") ? parentSpace
        : isolated && !meta.value("space").toString().isEmpty() ? meta.value("space").toString() : parentSpace;
    if (isGroup) {
        const Buffer *initial = isolated ? nullptr : backdrop;
        if (initial)
            for (size_t i = 0; i < result.size(); ++i) {
                result[i].c = (*initial)[i].c;
                result[i].alpha = (*initial)[i].alpha;
            }
        std::vector<float> groupAlpha(result.size(), 0);
        const Node *phasedMask=n->paintedClipMask();
        std::vector<const Node *> children;
        if(phasedMask)children={phasedMask,n->children.front().get(),phasedMask};
        else for(const auto &child:n->children)children.push_back(child.get());
        const bool splitPdfMesh = !phasedMask && !knockout && children.size() > 1
            && options.pdfMeshPass == MeshGradient::CoveragePass::All
            && std::all_of(children.cbegin(), children.cend(), [&](const Node *child) {
                return plainFilledPath(child, options) && child->style.fill.isMesh()
                    && child->style.fill.opacity == 1 && child->style.fill.mesh.isOpaque()
                    && !child->style.fill.pdfSource.isEmpty() && child->style.blend.isEmpty()
                    && child->localPath().contains(child->style.fill.gradientTransform.mapRect(child->style.fill.mesh.bounds()));
            });
        const std::array<MeshGradient::CoveragePass, 2> splitPasses{
            MeshGradient::CoveragePass::Boundary, MeshGradient::CoveragePass::Interior};
        const int passCount = splitPdfMesh ? 2 : 1;
        for (const auto &copy : Effects::copyTransforms(n->style.effects, componentBounds(n, options)))
          for (int passIdx = 0; passIdx < passCount; ++passIdx) {
            QScopedValueRollback<MeshGradient::CoveragePass> meshPassGuard(options.pdfMeshPass);
            if (splitPdfMesh) options.pdfMeshPass = splitPasses[size_t(passIdx)];
            for (size_t childIndex=0;childIndex<children.size();++childIndex) {
                const Node *child=children[childIndex];
                QScopedValueRollback<const Node *> phaseNode(options.paintPhaseNode);
                QScopedValueRollback<bool> phaseStroke(options.strokePhase);
                if(child==phasedMask) {options.paintPhaseNode=phasedMask;options.strokePhase=childIndex==2;}
                const Buffer *base = knockout ? initial : &result;
                // Buffers remain in encoded component space. Transfer only
                // actual SVG paint/layer operations: an unlayered group's
                // factored contribution must rejoin its backdrop unchanged.
                const bool linear = space == "rgb" && svgContext(child) &&
                    SceneRenderer::svgInterpolation(child) == "linearRGB" &&
                    ((!child->isContainer() && child->type != NodeType::Use) || svgLayer(child));
                QRect region;
                Buffer src = node(child, copy * n->transform * parent, space, base, knockout, depth + 1, &region);
                for (int y = 0; y < region.height(); ++y)
                  for (int x = 0; x < region.width(); ++x) {
                    const size_t i = size_t(y + region.y()) * size.width() + x + region.x();
                    auto &r = result[i];
                    const auto &s = src[size_t(y) * region.width() + x];
                    // Zero opacity alone is insufficient: transparent shapes
                    // can still knock out the backdrop in PDF groups.
                    if (s.shape == 0 && s.alpha == 0)
                        continue;
                    const Pixel empty;
                    const auto &b = base ? (*base)[i] : empty;
                    auto bc = b.c, sc = s.c, rc = r.c;
                    if (linear) for (int k = 0; k < 3; ++k) {
                        const auto decode = [](float v) { return v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f); };
                        bc[k] = decode(bc[k]); sc[k] = decode(sc[k]); rc[k] = decode(rc[k]);
                    }
                    // For normal, non-knockout blending the shape terms cancel.
                    // Use premultiplied source-over, matching the float leaf
                    // painter, instead of adding terms that separately round.
                    if (!knockout && !linear && (child->style.blend.isEmpty() || child->style.blend == "normal")) {
                        const float inverse = 1 - s.alpha;
                        const float alpha = std::fma(inverse, r.alpha, s.alpha);
                        for (int k = 0; k < count(); ++k)
                            r.c[k] = alpha > 0 ? std::fma(inverse, r.alpha * rc[k], s.alpha * sc[k]) / alpha : 0;
                        r.alpha = alpha;
                        r.shape = std::fma(1 - s.shape, r.shape, s.shape);
                        groupAlpha[i] = std::fma(inverse, groupAlpha[i], s.alpha);
                        continue;
                    }
                    const auto mix = blended(bc, sc, child->style.blend);
                    const float a0 = initial ? (*initial)[i].alpha : 0, ag0 = knockout ? 0 : groupAlpha[i];
                    const float ag = (1 - s.shape) * groupAlpha[i] + (s.shape - s.alpha) * ag0 + s.alpha;
                    const float a = unite(a0, ag);
                    for (int k = 0; k < count(); ++k)
                        r.c[k] = a > 1e-12f
                                     ? ((1 - s.shape) * r.alpha * rc[k] + (s.shape - s.alpha) * b.alpha * bc[k] +
                                        s.alpha * ((1 - b.alpha) * sc[k] + b.alpha * mix[k])) /
                                           a
                                     : 0;
                    if (linear) for (int k = 0; k < 3; ++k)
                        r.c[k] = r.c[k] <= .0031308f ? 12.92f * r.c[k] : 1.055f * std::pow(r.c[k], 1.f / 2.4f) - .055f;
                    r.alpha = a;
                    r.shape = unite(r.shape, s.shape);
                    groupAlpha[i] = ag;
                }
            }
          }
        for (size_t i = 0; i < result.size(); ++i) {
            auto &r = result[i];
            const float ag = groupAlpha[i];
            if (initial)
                for (int k = 0; k < count(); ++k)
                    r.c[k] =
                        ag > 1e-12f ? (r.alpha * r.c[k] - (1 - ag) * (*initial)[i].alpha * (*initial)[i].c[k]) / ag : 0;
            r.alpha = ag;
        }
        // Instance options belong to the target artwork. Its own effects and
        // mask retain the caller's context, as in SceneRenderer::paintLayered.
        restoreContext();
        useGuard.reset();
        effects(result, n, n->transform * parent, space);
    } else {
        // For one opaque mesh fill, the colour plane already carries exact
        // geometric coverage. Mapping its colours to white cannot change its
        // alpha, so retain that plane instead of tessellating/rasterising the
        // same mesh again. Translucency and layered appearances still need
        // the independent shape plane (notably for knockout composition).
        const bool opaqueMesh = plainFilledPath(n, options) && n->style.fill.isMesh()
            && n->style.fill.opacity == 1 && n->style.fill.mesh.isOpaque();
        // The scene renderer would run a picture effect inside every plane.
        // Paint the leaf without its raster effects and apply them below to
        // the assembled result, as a group's are.
        std::unique_ptr<Node> bare;
        if (wholePicture(n, space)) {
            bare = paintCopy(n);
            bare->owner = options.doc;
            for (auto it = bare->style.effects.begin(); it != bare->style.effects.end();)
                if (Effects::isRaster(it->type)) it = bare->style.effects.erase(it);
                else ++it;
        }
        const Node *leaf = bare ? bare.get() : n;
        const QImage rgb = plane(leaf, parent, space, 0, false),
                     fourth = colors.channels(space) == 4 ? plane(leaf, parent, space, 1, false) : QImage(),
                     shape = opaqueMesh ? rgb : plane(leaf, parent, space, 0, true);
        for (int y = 0; y < size.height(); ++y) {
            ReadBudget::checkpoint();
            const auto *row = reinterpret_cast<const float *>(rgb.constScanLine(y)),
                       *shapeRow = reinterpret_cast<const float *>(shape.constScanLine(y));
            const auto *fourthRow = fourth.isNull() ? nullptr : reinterpret_cast<const float *>(fourth.constScanLine(y));
            for (int x = 0; x < size.width(); ++x) {
                auto &p = result[size_t(y) * size.width() + x];
                p.alpha = row[x * 4 + 3];
                p.shape = shapeRow[x * 4 + 3];
                for (int c = 0; c < 3; ++c)
                    p.c[c] = p.alpha > 0 ? row[x * 4 + c] / p.alpha : 0;
                p.c[3] = fourthRow && fourthRow[x * 4 + 3] > 0 ? fourthRow[x * 4] / fourthRow[x * 4 + 3] : 0;
            }
        }
        if constexpr (N > 4) {
            for (int pass = 0; pass < (spots.size() + 2) / 3; ++pass) {
                const QImage image = plane(leaf, parent, space, 2 + pass, false);
                for (int y = 0; y < size.height(); ++y) {
                    ReadBudget::checkpoint();
                    const auto *row = reinterpret_cast<const float *>(image.constScanLine(y));
                    for (int x = 0; x < size.width(); ++x) {
                        const float alpha = row[x * 4 + 3];
                        for (int j = 0; j < 3; ++j)
                            if (pass * 3 + j < spots.size())
                                result[size_t(y) * size.width() + x].c[4 + pass * 3 + j] = alpha > 0 ? row[x * 4 + j] / alpha : 1;
                    }
                }
            }
            // Factoring the backdrop out of a one-object non-isolated group
            // gives Cs'=(1-ab)Cs+ab*CompatibleOverprint(Cb,Cs). The caller can
            // then apply the ordinary blend mode, including non-Normal modes.
            const Paint &paint = n->style.fill.kind != Paint::None ? n->style.fill : n->style.stroke.paint;
            if (paint.overprint && backdrop && !maskDepth) {
                int ink = spot(paint);
                const auto source = decode(
                    n->type == NodeType::Image ? n->extraAttrs.value("omavector:pdf-image-source") : paint.pdfSource,128*1024*1024);
                if (n->type == NodeType::Image)
                    ink = spots.indexOf(source.value("spot").toString());
                bool currentSource = true;
                if (n->type == NodeType::Image) {
                    const auto payload = QByteArray::fromBase64(n->href.mid(n->href.indexOf(',') + 1).toLatin1());
                    currentSource =
                        source.value("v").toInt() == 1 &&
                        source.value("preview").toString() ==
                            QString::fromLatin1(RenderHash::sha256(payload).toHex());
                    if (!currentSource)
                        ink = -1;
                }
                if (n->type != NodeType::Image && !paint.pdfSource.isEmpty()) {
                    const auto samples = source.value("samples").toArray();
                    QList<QColor> previews;
                    if (paint.kind == Paint::Color)
                        previews.append(paint.inkColor());
                    else if (paint.isGradient())
                        for (const auto &stop : paint.stops)
                            previews.append(stop.color);
                    else if (paint.isMesh())
                        for (const auto &corner : paint.mesh.colorSource().corners)
                            previews.append(corner.color);
                    else if (paint.isFreeform())
                        for (const auto &point : paint.freeform.points)
                            previews.append(point.color);
                    currentSource = samples.size() == previews.size();
                    for (qsizetype i = 0; i < previews.size() && currentSource; ++i) {
                        currentSource=retainedPaintSample(paint,source,samples[i].toArray(),previews[i],colors,nullptr);
                    }
                }
                QStringList multiNames;
                if(n->type==NodeType::Image){const auto retained=colors.retainedImage(n);multiNames=retained.names;
                    for(const auto &name:multiNames)if(channel(name)>=0&&channel(name)<4&&!colors.rawProcess(retained.definition)){multiNames.clear();break;}}
                else multiNames=deviceN(paint,space).names;
                for(const auto &name:multiNames)if(channel(name)==-2||(channel(name)>=0&&channel(name)<4&&space!="cmyk")){multiNames.clear();break;}
                QSet<int> paintedChannels;for(const auto &name:multiNames)if(channel(name)>=0)paintedChannels.insert(channel(name));
                const bool nonzero = !source.contains("deviceN") && currentSource &&
                                     (n->type != NodeType::Image || source.value("stencil").toBool()) &&
                                     paint.overprintMode == 1 && space == "cmyk" &&
                                     (source.value("space").toString() == "cmyk" ||
                                      (n->type != NodeType::Image && paint.pdfSource.isEmpty()));
                for (size_t i = 0; i < result.size(); ++i) {
                    auto &r = result[i];
                    const auto &b = (*backdrop)[i];
                    for (int k = 0; k < count(); ++k) {
                        const bool preserve = !multiNames.isEmpty()? !paintedChannels.contains(k)
                            : ink >= 0 ? k != 4 + ink : k >= 4 || (nonzero && r.c[k] >= 1 - 1e-7);
                        if (preserve)
                            r.c[k] = (1 - b.alpha) * r.c[k] + b.alpha * b.c[k];
                    }
                }
            }
        }
        if (bare) effects(result, n, n->transform * parent, space);
    }
    filter(result, svgFilter, n->transform * parent, space);
    if (space != parentSpace) {
        const int fromChannels = colors.channels(space), toChannels = colors.channels(parentSpace);
        const int intent = meta.value("intent").toInt(1);
        const bool bpc = meta.value("bpc").toBool(true);
        for (auto &r : result)
            if (r.alpha > 0) {
                Components v{};
                for (int k = 0; k < 4; ++k)
                    v[k] = fromChannels == 4 ? 1 - r.c[k] : r.c[k];
                v = colors.convert(v, space, parentSpace, intent, bpc);
                if (toChannels == 1)
                    v[1] = v[2] = v[0];
                for (int k = 0; k < 4; ++k)
                    r.c[k] = toChannels == 4 ? 1 - v[k] : v[k];
            }
    }
    restoreContext();
    useGuard.reset();
    const bool alphaShape = n->extraAttrs.value("omavector:pdf-alpha-shape") == "1";
    if (alphaShape && !isGroup)
        for (auto &p : result)
            p.shape = p.alpha;
    coverage(result, n, parent, alphaShape, clipIntersection ? &*clipIntersection : nullptr);
    for (auto &p : result) {
        p.alpha *= n->style.opacity;
        if (alphaShape)
            p.shape *= n->style.opacity;
    }
    return result;
}
} // namespace
QImage maskCoverage(const ClipDef &mask, const RenderOptions &options, const QTransform &transform, const QSize &size) {
    if (!mask.content || size.isEmpty() || qint64(size.width()) * size.height() > 32 * 1024 * 1024)
        return {};
    try {
        Compositor<4> c(options.doc ? options.doc->defsXml : QString());
        c.size = size;
        c.options = options;
        const auto values = c.mask(mask, transform);
        QImage image(size, QImage::Format_RGBA64_Premultiplied);
        for (int y = 0; y < size.height(); ++y) {
        ReadBudget::checkpoint();
            auto row = reinterpret_cast<QRgba64 *>(image.scanLine(y));
            for (int x = 0; x < size.width(); ++x) {
                const auto a = quint16(std::lround(values[size_t(y) * size.width() + x] * 65535));
                row[x] = QRgba64::fromRgba64(a, a, a, a);
            }
        }
        return image;
    } catch (const std::exception &e) {
        qWarning() << "PDF mask rendering:" << e.what();
        return {};
    }
}
template <size_t N> PdfDeviceN::ImageData inkImage(const Node *n, const RenderOptions &opt, const QTransform &view, const QSize &size, QImage *coverage) {
    Compositor<N> c(opt.doc ? opt.doc->defsXml : QString(), opt.doc ? opt.doc->colorProfile : QStringLiteral("sRGB")); c.options=opt; c.inks(opt.doc); c.preserveInks=true;
    PdfDeviceN::ImageData out;out.definition=QStringLiteral("rendered-inks");out.names={"Cyan","Magenta","Yellow","Black"};out.names.append(c.spots);
    const qint64 pixels=qint64(size.width())*size.height();
    if(size.isEmpty()||pixels>32*1024*1024||pixels*(2*out.names.size()+8)>128*1024*1024)
        throw std::runtime_error("Named-ink effect output exceeds 128 MiB. Lower Raster dpi.");
    for(int k=0;k<out.names.size();++k) {QImage plane(size,QImage::Format_Grayscale16);if(plane.isNull())throw std::runtime_error("Cannot allocate ink effect planes");plane.fill(0);out.planes.append(plane);}
    *coverage=QImage(size,QImage::Format_RGBA64);if(coverage->isNull())throw std::runtime_error("Cannot allocate ink effect coverage");coverage->fill(Qt::transparent);
    const qreal extent=componentReach(n,opt,view);
    if(!std::isfinite(extent)||extent>2048)throw std::runtime_error("Ink effect exceeds its padding limit. Lower Raster dpi.");
    const int pad=4+int(std::ceil(extent));
    for(int top=0;top<size.height();top+=128)for(int left=0;left<size.width();left+=128) {
        ReadBudget::checkpoint();const int w=std::min(128,size.width()-left),h=std::min(128,size.height()-top);
        c.size={w+2*pad,h+2*pad};
        const auto values=c.node(n,view*QTransform::fromTranslate(pad-left,pad-top),QStringLiteral("cmyk"),nullptr,false);
        for(int y=0;y<h;++y) {auto *alpha=reinterpret_cast<QRgba64 *>(coverage->scanLine(top+y));
            for(int x=0;x<w;++x) {const auto &v=values[size_t(y+pad)*c.size.width()+x+pad];
                alpha[left+x]=QRgba64::fromRgba64(65535,65535,65535,quint16(std::lround(unit(v.alpha)*65535)));
                for(int k=0;k<out.names.size();++k)reinterpret_cast<quint16 *>(out.planes[k].scanLine(top+y))[left+x]=v.alpha>0?quint16(std::lround(unit(1-v.c[k])*65535)):0;
            }
        }
    }
    return out;
}
PdfDeviceN::ImageData renderInkImage(const Node *n,const RenderOptions &opt,const QTransform &view,const QSize &size,QImage *coverage) {
    int spots=0;if(opt.doc)for(const auto &ink:opt.doc->globalColors)spots+=ink.spot;
    if(spots<=4)return inkImage<8>(n,opt,view,size,coverage);
    if(spots<=12)return inkImage<16>(n,opt,view,size,coverage);
    if(spots<=28)return inkImage<32>(n,opt,view,size,coverage);
    if(spots<=60)return inkImage<64>(n,opt,view,size,coverage);
    throw std::runtime_error("An ink effect supports up to 60 named inks.");
}

template <size_t N> bool renderComponents(Painter &p, const Node *n, const RenderOptions &opt) {
    ComponentBoundsMemo boundsMemo;
    boundsMemo.collect(n);
    if (opt.doc) {
        for (const auto &clip : opt.doc->clips) boundsMemo.collect(clip.content.get());
        for (const auto &pattern : opt.doc->patterns) boundsMemo.collect(pattern.content.get());
        for (const auto &symbol : opt.doc->symbols) boundsMemo.collect(symbol.content.get());
    }
    QScopedValueRollback<ComponentBoundsMemo *> boundsScope(componentBoundsMemo, &boundsMemo);
    const QRectF local = componentBounds(n, opt);
    const QTransform world = n->transform * p.transform();
    const QRectF box = SceneRenderer::pixelAlignedBounds(
        world.mapRect(local).adjusted(-2, -2, 2, 2).intersected(QRectF(QPointF(), p.deviceSize())), p.devicePixelRatio());
    if (box.isEmpty())
        return true;
    const qreal dpr = p.devicePixelRatio();
    const QSize pixels = SceneRenderer::layerPixels(box, dpr, 1);
    Compositor<N> c(opt.doc ? opt.doc->defsXml : QString());
    c.options = opt;
    // Each component plane and tile traverses the artwork independently.
    // Exclude following siblings structurally instead of sharing a mutable
    // stop flag, which would stop subsequent tiles before they paint.
    c.options.stopFlag = nullptr;
    bool containsStop = false;
    for (const Node *at = opt.stopAfter; at; at = at->parent) {
        if (at == n) { containsStop = true; break; }
        if (!at->parent) break;
        bool following = false;
        for (const auto &sibling : at->parent->children) {
            if (following) c.afterStop.insert(sibling.get());
            if (sibling.get() == at) following = true;
        }
    }
    const auto stopGuard = qScopeGuard([&] {
        if (containsStop && opt.stopFlag) *opt.stopFlag = true;
    });
    c.inks(opt.doc);
    // Bound temporary component buffers independently of page dimensions.
    // A gutter keeps antialiased geometry continuous between tiles.
    constexpr int tileSize = N > 4 ? 128 : 384;
    try {
        const qreal extent = componentReach(n, opt, p.transform()) * dpr;
        if (!std::isfinite(extent) || extent > 2048)
            throw std::runtime_error("PDF composition exceeds its effect-padding limit");
        const int pad = 4 + int(std::ceil(extent));
        std::function<void(int,int,int,int)> tile = [&](int left,int top,int width,int height) {
                ReadBudget::checkpoint();
                c.size = QSize(width + 2 * pad, height + 2 * pad);
                const QPointF at(box.x() + (left - pad) / dpr, box.y() + (top - pad) / dpr);
                const QTransform view =
                    p.transform() * QTransform::fromTranslate(-at.x(), -at.y()) * QTransform::fromScale(dpr, dpr);
                typename Compositor<N>::Buffer result;
                try {
                    result = c.node(n, view, N > 4 ? QString("cmyk") : QString("rgb"), nullptr, false);
                } catch (const ReadBudget::MemoryLimit &) {
                    // Nested transparency can exceed the reader's temporary
                    // storage budget even on a small page. Nothing from this
                    // tile has reached the painter yet; unwind its buffers,
                    // then retry disjoint regions with the same effect gutter.
                    // Stop at 32px: an oversized retained image or effect must
                    // still fail rather than retry indefinitely.
                    if (std::max(width,height)<=32) throw;
                    if (width>=height) {
                        const int half=width/2;
                        tile(left,top,half,height);tile(left+half,top,width-half,height);
                    } else {
                        const int half=height/2;
                        tile(left,top,width,half);tile(left,top+half,width,height-half);
                    }
                    return;
                }
                QImage image(c.size, OmaColor::PaintFormat);
                for (int y = 0; y < c.size.height(); ++y) {
                    auto *row = reinterpret_cast<float *>(image.scanLine(y));
                    for (int x = 0; x < c.size.width(); ++x) {
                        const auto &v = result[size_t(y) * c.size.width() + x];
                        Components display{v.c[0], v.c[1], v.c[2], 0};
                        if constexpr (N > 4) {
                            Components process{};
                            for (int k = 0; k < 4; ++k)
                                process[k] = 1 - v.c[k];
                            for (int ink = 0; ink < c.spots.size(); ++ink) {
                                const double tint = unit(1 - v.c[4 + ink]);
                                if (tint <= 1e-7)
                                    continue;
                                if (c.curves[ink].size() == 257) {
                                    const double t = tint * 256;
                                    const int j = std::min(int(t), 255);
                                    for (int k = 0; k < 4; ++k)
                                        process[k] +=
                                            c.curves[ink][j][k] * (1 - (t - j)) + c.curves[ink][j + 1][k] * (t - j);
                                } else
                                    for (int k = 0; k < 4; ++k)
                                        process[k] += tint * c.equivalents[ink][k];
                            }
                            for (double &x : process)
                                x = unit(x);
                            const auto rgb = DeviceCmyk::toRgb(process[0], process[1], process[2], process[3]);
                            display = {rgb[0], rgb[1], rgb[2], 0};
                        }
                        for (int k = 0; k < 3; ++k)
                            row[4 * x + k] = unit(display[k]) * v.alpha;
                        row[4 * x + 3] = v.alpha;
                    }
                }
                if (!opt.colorData)
                    image = OmaColor::toPaintFormat(OmaColor::convert(image, "sRGB",
                                              opt.doc ? OmaColor::linearSpace(opt.doc->colorProfile)
                                                      : QStringLiteral("Linear sRGB")));
                image.setDevicePixelRatio(dpr);
                p.save();
                p.setTransform(QTransform());
                p.clipRect(QRectF(box.x() + left / dpr, box.y() + top / dpr, width / dpr, height / dpr));
                p.setSmoothImages(false);
                if (!n->style.blend.isEmpty())
                    p.setBlend(SceneRenderer::blendMode(n->style.blend));
                p.drawImage(at, image);
                p.restore();
        };
        for (int top = 0; top < pixels.height(); top += tileSize)
            for (int left = 0; left < pixels.width(); left += tileSize)
                tile(left,top,std::min(tileSize,pixels.width()-left),std::min(tileSize,pixels.height()-top));
    } catch (const std::exception &e) {
        ReadBudget::checkpoint();
        qWarning() << "PDF component rendering:" << e.what();
        throw; // A partly drawn reference image is not a completed preview/export.
    }
    return true;
}
bool inkAware(const Node *root, const Document *doc) {
    if (!root)
        return false;
    QSet<const Node *> visited;
    QSet<QString> names;
    if (doc)
        for (const auto &ink : doc->globalColors)
            if (ink.spot)
                names.insert(ink.name);
    std::function<bool(const Node *, int)> has = [&](const Node *n, int depth) {
        if (depth > 128 || visited.contains(n))
            return false;
        visited.insert(n);
        const auto paint = [&](const Paint &p) {
            return PdfDeviceN::paint(p).valid() || p.overprint || (p.kind == Paint::Color && names.contains(p.global)) ||
                   names.contains(decode(p.pdfSource).value("spot").toString());
        };
        if (!PdfDeviceN::names(n->extraAttrs.value("omavector:pdf-image-source")).isEmpty() || paint(n->style.fill) || paint(n->style.stroke.paint) ||
            names.contains(
                decode(n->extraAttrs.value("omavector:pdf-image-source"), 128 * 1024 * 1024).value("spot").toString()))
            return true;
        for (const auto &row : n->style.extras)
            if (paint(row.activePaint()))
                return true;
        for (const auto &child : n->children)
            if (has(child.get(), depth + 1))
                return true;
        for (const auto &part : n->overrides) {
            if (part.fill && paint(*part.fill))
                return true;
            if (part.stroke && paint(*part.stroke))
                return true;
        }
        if (n->type == NodeType::Use && doc)
            if (const auto *target = doc->useTarget(n))
                if (has(target, depth + 1))
                    return true;
        return false;
    };
    return has(root, 0);
}
namespace {
Colors &gpuColors(const RenderOptions &opt) {
    static thread_local QString definitions;
    static thread_local std::unique_ptr<Colors> colors;
    const QString current = opt.doc ? opt.doc->defsXml : QString();
    if (!colors || definitions != current) { definitions = current; colors = std::make_unique<Colors>(definitions); }
    return *colors;
}
// Eligibility follows symbol and mask references as well as physical children.
// Bound total work across all nested predicates: a depth cap alone leaves an
// acyclic reference graph with exponential fan-out unbounded.
struct EligibilityWork {
    int nesting = 0;
    int visits = 0;
    bool exceeded = false;
    bool nonseparable = false;
    bool knockout = false;
};
thread_local EligibilityWork eligibilityWork;
struct EligibilityVisit {
    bool ok;
    EligibilityVisit() {
        ReadBudget::checkpoint();
        if (!eligibilityWork.nesting) eligibilityWork = {};
        ++eligibilityWork.nesting;
        // Eligibility makes several passes over a document, and also expands
        // references. Keep that work finite without refusing a large, flat
        // page solely because both its paints and blend modes were inspected.
        ok = ++eligibilityWork.visits <= 300000;
        eligibilityWork.exceeded |= !ok;
    }
    ~EligibilityVisit() { --eligibilityWork.nesting; }
};
bool gpuTree(const Node *n, const RenderOptions &opt, const QString &space, int depth = 0, bool svgContext = false, bool *normal = nullptr);
// The factored contribution of a normal-child knockout is independent of its
// initial backdrop. Keep the shape pass bounded to geometry we can reproduce
// without confusing coverage with opacity (images/masks/alpha-as-shape are
// handled separately).
bool gpuKnockoutShape(const Node *n, const RenderOptions &opt, int depth = 0) {
    EligibilityVisit visit;
    if (!visit.ok || depth > 128 || n->type == NodeType::Text || n->type == NodeType::Image
        || n->type == NodeType::Use || n->type == NodeType::Unknown
        || n->isCompound() || n->paintedClipMask() || !n->maskRef.isEmpty()
        || n->brush.isValid() || n->style.stroke.hasMarkers() || SvgFilters::forNode(n).active()
        || !n->style.effects.isEmpty() || !n->style.fillEffects.isEmpty() || !n->style.strokeEffects.isEmpty()
        || !n->style.extras.isEmpty() || !n->overrides.isEmpty() || (n->tint.isValid() && n->tintAmount > 0)
        || n->extraAttrs.value("omavector:pdf-alpha-shape") == "1") return false;
    const auto paint = [](const Paint &p) {
        return p.kind == Paint::None || p.kind == Paint::Color || p.isGradient() || p.isMesh();
    };
    if (!paint(n->style.fill) || !paint(n->style.stroke.paint) || n->style.stroke.paint.isMesh()) return false;
    if (!n->clipRef.isEmpty()) {
        if (!opt.clips) return false;
        const auto clip = opt.clips->constFind(n->clipRef);
        if (clip == opt.clips->cend() || clip->isMask || !clip->content) return false;
    }
    for (const auto &child : n->children)
        if (!child->style.blend.isEmpty() || !gpuKnockoutShape(child.get(), opt, depth + 1)) return false;
    return true;
}
bool normalChildren(const Node *n, const RenderOptions &opt, int depth = 0) {
    EligibilityVisit visit;
    if (!visit.ok || depth > 128) return false;
    for (const auto &child : n->children)
        if (!child->style.blend.isEmpty() || !normalChildren(child.get(), opt, depth + 1)) return false;
    if (n->type == NodeType::Use) {
        const Node *target = opt.doc ? opt.doc->useTarget(n) : nullptr;
        if (!target) return false;
        // Symbols paint their root's children; in-tree clones paint the target
        // itself. Both can hide a backdrop-dependent blend below a plain Use.
        if (n->symbolRef.isEmpty() && !target->style.blend.isEmpty()) return false;
        return normalChildren(target, opt, depth + 1);
    }
    return true;
}
// Knockout and source-over coincide when every child's shape equals its
// alpha. Keep translucent paints, masks, images and effects on the reference
// path; opaque clipped vector artwork satisfies this identity, including AA.
bool opaqueTree(const Node *n, int depth = 0) {
    EligibilityVisit visit;
    if (!visit.ok || depth > 128 || n->type == NodeType::Image || n->type == NodeType::Use || n->type == NodeType::Text
        || n->style.opacity != 1 || !n->style.blend.isEmpty() || !n->maskRef.isEmpty()) return false;
    const auto opaque = [](const Paint &p) {
        return p.kind == Paint::None || (p.kind == Paint::Color && p.opacity == 1 && p.inkColor().alphaF() == 1);
    };
    if (!opaque(n->style.fill) || !opaque(n->style.stroke.paint) || !n->style.extras.isEmpty()
        || Effects::anyRaster(n->style.effects) || Effects::anyRaster(n->style.fillEffects)
        || Effects::anyRaster(n->style.strokeEffects)) return false;
    for (const auto &child : n->children) if (!opaqueTree(child.get(), depth + 1)) return false;
    return true;
}
bool gpuMask(const ClipDef &mask, const RenderOptions &opt, int depth) {
    EligibilityVisit visit;
    if (!visit.ok) return false;
    const auto meta = decode(mask.extraAttrs.value("omavector:pdf-mask"), 4096);
    const auto space = meta.value("space").toString();
    auto &colors = gpuColors(opt);
    if (mask.content && !decode(mask.content->extraAttrs.value("omavector:pdf-group"), 4096).value("isolated").toBool()
        && (!mask.content->style.blend.isEmpty() || !normalChildren(mask.content.get(), opt))) return false;
    return depth < 32 && mask.content && meta.value("v").toInt() == 1 && colors.hasSpace(space)
        && (space == "gray" || colors.channels(space) == 3 || colors.channels(space) == 4)
        && meta.value("backdrop").toArray().size() == 4 && gpuTree(mask.content.get(), opt, space, depth + 1);
}
// The component planes use the same native effect operations as the normal
// renderer, with colours mapped by gpuOptions before each GPU effect pass.
// Unknown operations must not silently qualify a future CPU-only effect.
bool gpuEffects(const QList<Effect> &effects) {
    for (const auto &effect : effects)
        if (effect.enabled && !Effects::isRaster(effect.type)
            && !Effects::isPath(effect.type) && !Effects::isCopies(effect.type)) return false;
    return true;
}
bool gpuTree(const Node *n, const RenderOptions &opt, const QString &parentSpace, int depth, bool svgContext, bool *normal) {
    EligibilityVisit visit;
    if (!visit.ok) return false;
    const auto meta = groupMetadata(n);
    const QString space = meta.value("isolated").toBool() && !meta.value("space").toString().isEmpty()
        ? meta.value("space").toString() : parentSpace;
    svgContext = svgContextFor(n, opt, svgContext);
    // Mapped retained components suppress the ordinary renderer's transfer.
    // Keep mixed SVG linear-light operations on the faithful reference path:
    // the GPU component compositor does not support their per-operation space.
    if (svgContext && SceneRenderer::svgInterpolation(n) == "linearRGB") return false;
    const bool filtered = SvgFilters::forNode(n).active();
    if (filtered && space != "rgb") return false;
    if (space != parentSpace && (!n->isContainer() || !n->style.blend.isEmpty()
        || !gpuColors(opt).hasSpace(space) || !gpuColors(opt).hasSpace(parentSpace)
        || gpuColors(opt).channels(space) == 4 || gpuColors(opt).channels(parentSpace) == 4)) return false;
    // A picture effect cannot run per plane of the two-plane CMYK form.
    if (gpuColors(opt).channels(space) == 4 && pictureEffects(n->style.effects)) return false;
    if (depth > 128 || n->brush.isValid()
        || !gpuEffects(n->style.effects) || !gpuEffects(n->style.fillEffects)
        || !gpuEffects(n->style.strokeEffects) || !n->overrides.isEmpty()) return false;
    bool childrenNormal = true;
    if (n->type == NodeType::Use) {
        const Node *target=opt.doc?opt.doc->useTarget(n):nullptr;
        bool targetNormal=false;
        if(!target || !gpuTree(target,opt,space,depth+1,svgContext,&targetNormal))return false;
        childrenNormal=targetNormal && (!n->symbolRef.isEmpty() || target->style.blend.isEmpty());
    }
    // Skia blends these modes directly in the retained source components,
    // before the completed group is converted to the working colour space.
    // Nonseparable modes need all three RGB channels in the same plane;
    // they cannot use the two-plane CMYK representation. The group/backdrop
    // restrictions below still apply, including for ICC-backed RGB spaces.
    const bool rgbMode=gpuColors(opt).channels(space)!=4 &&
        (n->style.blend=="screen" || n->style.blend=="darken" || n->style.blend=="lighten"
         || n->style.blend=="hard-light" || n->style.blend=="soft-light" || n->style.blend=="difference" || n->style.blend=="exclusion");
    const bool nonseparableRgb=gpuColors(opt).channels(space)==3 &&
        (n->style.blend=="hue" || n->style.blend=="saturation" || n->style.blend=="color" || n->style.blend=="luminosity");
    eligibilityWork.nonseparable |= nonseparableRgb;
    if (!n->style.blend.isEmpty() && n->style.blend != "multiply"
        && n->style.blend != "overlay" && n->style.blend != "color-burn"
        && n->style.blend != "color-dodge" && !rgbMode && !nonseparableRgb) return false;
    // Normal preview follows renderComponents<4>: retained overprint flags
    // do not alter its process channels. Ink-aware proofing is rejected by
    // gpuGroup before reaching this path and retains renderComponents<8/64>.
    const auto simplePaint = [&](const Paint &paint) {
        if (PdfDeviceN::paint(paint).valid()) return false;
        if (paint.kind == Paint::Pattern) {
            if (!opt.patterns) return false;
            const auto pattern = opt.patterns->constFind(paint.ref);
            return pattern != opt.patterns->cend() && pattern->content
                && gpuTree(pattern->content.get(), opt, space, depth + 1, svgContext);
        }
        return (paint.kind == Paint::None || paint.kind == Paint::Color || paint.isGradient() || paint.isMesh())
            && !PdfDeviceN::paint(paint).valid();
    };
    if (!simplePaint(n->style.fill) || !simplePaint(n->style.stroke.paint) || n->style.stroke.paint.isMesh()) return false;
    for (const auto &extra : n->style.extras)
        if (!extra.blend.isEmpty() || !gpuEffects(extra.effects) || !simplePaint(extra.activePaint())
            || (extra.kind == AppearanceItem::Stroke && extra.activePaint().isMesh())) return false;
    if (meta.value("knockout").toBool()) {
        bool opaque = true;
        for (const auto &child : n->children) if (!opaqueTree(child.get())) { opaque = false; break; }
        if (!opaque) {
            if (!gpuKnockoutShape(n, opt)) return false;
            eligibilityWork.knockout = true;
        }
    }
    // Isolating a non-isolated PDF group with internally blended children
    // would lose its backdrop. The supported groups have normal children.
    const bool layer = n->style.opacity < 1 || !n->style.blend.isEmpty() || !n->maskRef.isEmpty()
        || n->extraAttrs.value("isolation") == "isolate" || filtered || Effects::anyRaster(n->style.effects);
    const bool container = n->isContainer() || n->type == NodeType::Use;
    if (n->type == NodeType::Image) {
        const auto source = decode(n->extraAttrs.value("omavector:pdf-image-source"), 128 * 1024 * 1024);
        if (source.contains("colorants") || source.contains("spot") || source.value("stencil").toBool()
            || source.value("pixels").toDouble()>16*1024*1024) return false;
        const QString from = source.value("space").toString();
        if (source.contains("components") && from != "gray"
            && (!gpuColors(opt).hasSpace(from) || (gpuColors(opt).channels(from) != 3 && gpuColors(opt).channels(from) != 4))) return false;
    }
    if (!n->maskRef.isEmpty()) {
        if (!opt.clips) return false;
        const auto mask = opt.clips->constFind(n->maskRef);
        if (mask == opt.clips->cend() || !gpuMask(*mask, opt, depth + 1)) return false;
    }
    for (const auto &child : n->children) {
        bool childNormal=false;
        if(!gpuTree(child.get(),opt,space,depth+1,svgContext,&childNormal))return false;
        childrenNormal &= child->style.blend.isEmpty() && childNormal;
    }
    // Derive blend facts during the bounded eligibility walk. Rewalking every
    // isolated form, then the whole page, would exhaust the work cap on ordinary
    // large PDFs even though their expanded tree fits the reader's limit.
    if(container && !meta.value("isolated").toBool() && layer && !childrenNormal)return false;
    if(container && meta.value("isolated").toBool() && !layer && depth>0 && !childrenNormal)return false;
    if(normal)*normal=childrenNormal;
    return true;
}
// An empty target requests source-space luminosity. "linear:" requests the
// final document working-space transform; other targets keep PDF components.
const QImage &gpuColorTable(Colors &colors, const QString &space, const QString &target, int intent, bool bpc, int edge=65) {
    static thread_local QCache<QString, QImage> tables(32 * 1024 * 1024);
    const QString key = space + ':' + target + ':' + QString::number(intent) + ':' + QString::number(bpc) + ':' + QString::number(edge);
    if (auto *table = tables.object(key)) return *table;
    QImage samples(edge * edge, edge, QImage::Format_RGBA32FPx4);
    for (int g = 0; g < edge; ++g) {
        auto *row = reinterpret_cast<float *>(samples.scanLine(g));
        for (int b = 0; b < edge; ++b) for (int r = 0; r < edge; ++r) {
            const Components input{r / double(edge - 1), g / double(edge - 1), b / double(edge - 1), 0};
            auto v = target.isEmpty() ? Components{colors.luminosity(input, space), 0, 0, 0}
                : colors.convert(input, space, target.startsWith("linear:") ? QStringLiteral("rgb") : target, intent, bpc);
            if (target.isEmpty() || target == "gray") v[1] = v[2] = v[0];
            const int at = 4 * (r + b * edge);
            row[at] = unit(v[0]); row[at + 1] = unit(v[1]); row[at + 2] = unit(v[2]); row[at + 3] = 1;
        }
    }
    auto *table = new QImage(target.startsWith("linear:")
        ? OmaColor::convert(samples, "sRGB", target.mid(7)).convertToFormat(QImage::Format_RGBA32FPx4) : samples);
    tables.insert(key, table, int(table->sizeInBytes()));
    return *table;
}
const QImage &gpuCmykTable(Colors &colors,const QString &space,const QString &linear,int intent,bool bpc) {
    static thread_local QCache<QString,QImage> tables(32*1024*1024);
    const auto key=space+':'+linear+':'+QString::number(intent)+':'+QString::number(bpc);
    if(auto *hit=tables.object(key))return *hit;
    constexpr int edge=33;QImage samples(edge*edge,edge*edge,QImage::Format_RGBA32FPx4);
    for(int k=0;k<edge;++k)for(int m=0;m<edge;++m){auto *row=reinterpret_cast<float *>(samples.scanLine(m+k*edge));
        for(int y=0;y<edge;++y)for(int c=0;c<edge;++c){
            const Components input{c/double(edge-1),m/double(edge-1),y/double(edge-1),k/double(edge-1)};
            const double luminosity=linear.isEmpty()?colors.luminosity(input,space):0;
            const auto v=linear.isEmpty()?Components{luminosity,luminosity,luminosity,0}:colors.convert(input,space,"rgb",intent,bpc);
            const int at=4*(c+y*edge);row[at]=unit(v[0]);row[at+1]=unit(v[1]);row[at+2]=unit(v[2]);row[at+3]=1;}}
    auto *table=new QImage(linear.isEmpty()?samples:OmaColor::convert(samples,"sRGB",linear).convertToFormat(QImage::Format_RGBA32FPx4));
    const int cost=int(table->sizeInBytes());tables.insert(key,table,cost);return *table;
}
Painter::PageBlend pageBlend(const Node *node,const RenderOptions &opt) {
    if((node->extraAttrs.value("omavector:pdf-page")!="1" && node!=svgRoot)||!node->style.blend.isEmpty()||opt.colorData||opt.mapPaint||opt.mapColor||opt.overprintPreview)return {};
    const auto meta=groupMetadata(node);auto space=meta.value("space").toString();auto &colors=gpuColors(opt);
    // An isolated CMYK page has already converted its completed contribution
    // to sRGB, retaining alpha. Composite that contribution with the actual
    // canvas backdrop in encoded RGB; putting paper inside the CMYK group or
    // blending in the linear canvas changes translucent colours. Inner CMYK
    // groups keep their component-space composition. Use the usual RGB tables
    // so this boundary also works with a non-sRGB document working space.
    if(colors.channels(space)==4 && meta.value("isolated").toBool())space="rgb";
    if(colors.channels(space)!=3)return {};
    const auto linear=opt.doc?OmaColor::linearSpace(opt.doc->colorProfile):QStringLiteral("Linear sRGB");
    const int intent=meta.value("intent").toInt(1);const bool bpc=meta.value("bpc").toBool(true);
    Painter::PageBlend blend;blend.toLinear=gpuColorTable(colors,space,"linear:"+linear,intent,bpc);
    static thread_local QCache<QString,QImage> inverse(32*1024*1024);
    const auto key=linear+':'+space+':'+QString::number(intent)+':'+QString::number(bpc);
    if(auto *hit=inverse.object(key)){blend.toSource=*hit;return blend;}
    const int edge=blend.edge;QImage samples(edge*edge,edge,QImage::Format_RGBA32FPx4);
    for(int g=0;g<edge;++g){auto *row=reinterpret_cast<float *>(samples.scanLine(g));for(int b=0;b<edge;++b)for(int rr=0;rr<edge;++rr){const int at=4*(rr+b*edge);row[at]=std::pow(rr/double(edge-1),2);row[at+1]=std::pow(g/double(edge-1),2);row[at+2]=std::pow(b/double(edge-1),2);row[at+3]=1;}}
    samples=OmaColor::convert(samples,linear,"sRGB").convertToFormat(QImage::Format_RGBA32FPx4);
    for(int y=0;y<edge;++y){auto *row=reinterpret_cast<float *>(samples.scanLine(y));for(int x=0;x<edge*edge;++x){auto *p=row+4*x;const auto v=colors.convert({p[0],p[1],p[2],0},"rgb",space,intent,bpc);for(int k=0;k<3;++k)p[k]=unit(v[k]);}}
    blend.toSource=samples;inverse.insert(key,new QImage(samples),int(samples.sizeInBytes()));return blend;
}
struct GpuImageSource { QImage components; QSize size; QString space="rgb"; int intent=1; bool bpc=true; bool associated=false; };
QMutex preparedSourcesMutex;
QCache<QByteArray,GpuImageSource> preparedSources(192*1024*1024);
QByteArray rawImageKey(const Node *n) {
    return RenderHash::sha256({n->extraAttrs.value("omavector:pdf-image-source").toUtf8(), n->href.toUtf8()});
}
GpuImageSource rawImageSource(const Node *n, const QSize &size, Colors &colors) {
    GpuImageSource out;out.size=size;
    const auto meta=decode(n->extraAttrs.value("omavector:pdf-image-source"),128*1024*1024);
    const auto payload=QByteArray::fromBase64(n->href.mid(n->href.indexOf(',')+1).toLatin1());
    if(meta.value("v").toInt()!=1 || meta.value("preview").toString()!=QString::fromLatin1(RenderHash::sha256(payload).toHex()))return out;
    const auto sourceSpace=meta.value("space").toString();
    const auto retainSpace=[&]{out.space=sourceSpace;out.intent=meta.value("intent").toInt(1);out.bpc=meta.value("bpc").toBool(true);};
    // Four-channel images need destination-specific colour conversion below.
    if(colors.channels(sourceSpace)==4){retainSpace();return out;}
    auto bytes=QByteArray::fromBase64(meta.value("components").toString().toLatin1());QBuffer buffer(&bytes);buffer.open(QIODevice::ReadOnly);QImageReader reader(&buffer,"png");
    if(bytes.isEmpty() || size.isEmpty() || reader.size()!=size || qint64(size.width())*size.height()>16*1024*1024)return out;
    ReadBudget::Memory memory(qint64(size.width())*size.height()*16, "an image conversion");
    QImage decoded=reader.read().convertToFormat(QImage::Format_RGBA64);
    for(int y=0;y<decoded.height();++y) {
        ReadBudget::checkpoint();auto *row=reinterpret_cast<QRgba64*>(decoded.scanLine(y));
        // Alpha in a component PNG is the fourth source component, not coverage.
        for(int x=0;x<decoded.width();++x)row[x].setAlpha(65535);
    }
    out.components=decoded.convertToFormat(QImage::Format_RGBX16FPx4);if(!out.components.isNull())retainSpace();return out;
}
void gpuImage(Painter &p, const Node *n, const QImage &input, const QRectF &dest, Colors &colors, const QString &space, int plane, PreviewCache *cache) {
    static thread_local QCache<QByteArray,GpuImageSource> sources(192*1024*1024);
    const auto rawKey=cache && n->document()?cache->imageKey(n,QString()):rawImageKey(n);
    const bool cmyk=colors.channels(space)==4;
    const QByteArray key=rawKey+space.toUtf8()+':'+QByteArray::number(plane)+(p.preciseComponents?":f32":":f16");auto *source=sources.object(key);
    if(!source) {
        auto fresh=std::make_unique<GpuImageSource>();bool prepared=false;
        { QMutexLocker lock(&preparedSourcesMutex);if(const auto *hit=preparedSources.object(rawKey);hit && hit->size==input.size()){*fresh=*hit;prepared=true;} }
        if(!prepared)*fresh=rawImageSource(n,input.size(),colors);
        if(cmyk || colors.channels(fresh->space)==4 || p.preciseComponents) {
            // Prepare each image's source components once. HSL can magnify a
            // colour-table approximation near neutral, so use the same exact
            // conversion as the reference before uploading the component image.
            // CMY and black have separate component textures with identical
            // coverage. Convert source texels once; filtering, transforms,
            // blending and mask composition remain GPU operations.
            // This conversion already carries the preview's coverage. Retain
            // associated texels so the GPU can filter one image directly;
            // discarding alpha here requires two textures and four shader
            // evaluations per destination sample just to reconstruct it.
            {QImage planeImage=colors.image(n,input,space,plane,false,{},false);
            fresh->components=p.preciseComponents?OmaColor::toPaintFormat(std::move(planeImage))
                :std::move(planeImage).convertToFormat(QImage::Format_RGBA16FPx4_Premultiplied);}
            fresh->associated=true;fresh->space=space;
        }
        source=fresh.get();
        if(!sources.insert(key,fresh.release(),std::max(1,int(source->components.sizeInBytes()))))throw std::runtime_error("PDF image components exceed the GPU preparation cache");
    }
    // An identity lookup would still round the texture filter's fractional
    // coordinates. Prepared CMYK planes and F32 components already belong
    // to this space; neither may pass through a three-channel RGB lookup.
    // Minified images sample an averaged level, as the CPU reference does;
    // coverage and components share one size, so they reduce alike.
    if (source->associated) { p.drawImage(dest,SceneRenderer::reducedImage(source->components,dest,p));return; }
    const auto table=(cmyk || p.preciseComponents || source->space==space)?QImage():gpuColorTable(colors,source->space,space,source->intent,source->bpc);
    if(!p.drawComponentImage(dest,SceneRenderer::reducedImage(input,dest,p),SceneRenderer::reducedImage(source->components,dest,p),table,table.isNull()?0:65))throw std::runtime_error("Cannot draw PDF image components on the GPU");
}
void gpuOptions(RenderOptions &sub, Colors &colors, const QString &space, int plane = 0) {
    auto *cache=sub.pdfPreview;
    sub.pdfRendering = true; sub.pdfPreview = nullptr; sub.colorData = true;
    sub.pdfComponentSpace = space + ':' + QString::number(plane);
    sub.mapPaint = [&colors, space, plane](const Paint &paint) { return colors.paint(paint, space, plane, false); };
    sub.mapColor = [&colors, space, plane](const QColor &c) {
        auto v = colors.fromPreview(c, space);
        // A grayscale plane still has three storage channels. Replicate its
        // one component before colour effects consume the plane (for example
        // a recolour following a tinted shadow), as the CPU compositor does.
        if(colors.channels(space)==1)v[1]=v[2]=v[0];
        if(colors.channels(space)==4)for(auto &channel:v)channel=1-channel;
        return QColor::fromRgbF(unit(v[plane?3:0]), unit(v[plane?3:1]), unit(v[plane?3:2]), c.alphaF());
    };
    sub.mapImage = {};
    sub.drawImage = [&colors, space, plane, cache](Painter &p, const Node *n, const QImage &input, const QRectF &dest) {
        gpuImage(p, n, input, dest, colors, space, plane, cache);
    };
}
bool gpuKnockoutGroup(Painter &p, const Node *n, const RenderOptions &opt) {
    if (!p.hasGpuSurfaces() || !n->isContainer() || n->isCompound()) return false;
    const auto meta = groupMetadata(n);
    const bool knockout = meta.isEmpty() ? opt.pdfGpuKnockout : meta.value("knockout").toBool();
    if (!knockout || n->children.size() < 2 || !gpuKnockoutShape(n, opt)) return false;
    // With opaque paints alpha equals shape, so ordinary source-over is
    // already the exact knockout operation and needs no extra surfaces.
    bool opaque = true;
    for (const auto &child : n->children) if (!opaqueTree(child.get())) { opaque = false; break; }
    if (opaque) return false;
    if (!p.preciseComponents) throw RgbBackdropUnavailable("PDF knockout requires precise GPU components");
    const auto world = n->transform * p.transform();
    const qreal dpr = p.devicePixelRatio();
    const auto box = SceneRenderer::pixelAlignedBounds(world.mapRect(SceneRenderer::visualLocalBounds(n))
        .adjusted(-2,-2,2,2).intersected(p.clipBounds()), dpr);
    if (box.isEmpty()) return true;
    auto result = p.makeSurface(SceneRenderer::layerPixels(box, dpr, 1), dpr);
    auto sub = opt;
    sub.pdfGpuKnockout = true;
    sub.pdfPreview = nullptr; sub.drawingCache = nullptr; sub.boundsCache = nullptr;
    sub.pdfTransformRoots = nullptr; sub.liveGeneration = 0;
    const auto shapeCopy = [&](auto &&self, Node *node) -> void {
        node->style.opacity = 1; node->style.blend.clear();
        node->extraAttrs.remove("omavector:pdf-group");
        node->extraAttrs.remove("omavector:pdf-context");
        node->extraAttrs.remove("isolation");
        for (auto &child : node->children) self(self, child.get());
    };
    auto shapeOpt = sub;
    shapeOpt.pdfGpuKnockout = false; shapeOpt.pdfGpuBackdrop = false;
    shapeOpt.mapColor = [](const QColor &) { return QColor(Qt::white); };
    shapeOpt.mapPaint = [](const Paint &original) {
        Paint paint = original; paint.opacity = 1; paint.pdfSource.clear(); paint.global.clear(); paint.inkTint = 1;
        if (paint.kind == Paint::Color) paint.color = Qt::white;
        else if (paint.isGradient()) for (auto &stop : paint.stops) stop.color = Qt::white;
        else if (paint.isMesh()) paint.mesh.mapColors([](const QColor &, int) { return QColor(Qt::white); });
        return paint;
    };
    for (const auto &child : n->children) {
        const auto childBox = SceneRenderer::pixelAlignedBounds((child->transform * world)
            .mapRect(SceneRenderer::visualLocalBounds(child.get())).adjusted(-2,-2,2,2).intersected(box), dpr);
        if (childBox.isEmpty()) continue;
        const auto pixels = SceneRenderer::layerPixels(childBox, dpr, 1);
        auto source = p.makeSurface(pixels, dpr), coverage = p.makeSurface(pixels, dpr);
        const auto transform = world * QTransform::fromTranslate(-childBox.x(), -childBox.y());
        { auto painter = source->painter(); painter->setTransform(transform); SceneRenderer::renderNode(*painter, child.get(), sub); }
        auto shape = child->clone(); shape->owner = opt.doc; shapeCopy(shapeCopy, shape.get());
        { auto painter = coverage->painter(); painter->setTransform(transform); SceneRenderer::renderNode(*painter, shape.get(), shapeOpt); }
        const QPoint offset(qRound((childBox.x()-box.x())*dpr), qRound((childBox.y()-box.y())*dpr));
        if (!result->knockout(*source, *coverage, offset)) throw RgbBackdropUnavailable("GPU knockout composition unavailable");
    }
    p.save();
    const auto restore = qScopeGuard([&] { p.restore(); });
    if (!n->clipRef.isEmpty()) {
        const auto &clip = opt.clips->value(n->clipRef);
        auto clipWorld = world;
        if (clip.objectBounds) {
            const auto bounds = n->localPath().controlPointRect();
            clipWorld = QTransform(bounds.width(),0,0,bounds.height(),bounds.x(),bounds.y()) * world;
        }
        p.setTransform(clipWorld); p.clipPath(clip.unitedPath());
        p.setTransform(world);
    }
    p.setOpacity(p.opacity() * n->style.opacity);
    if (!n->style.blend.isEmpty()) p.setBlend(SceneRenderer::blendMode(n->style.blend));
    SceneRenderer::compositeLayer(p, box, 1, *result);
    return true;
}
// Isolated subgroups composite in their own source space, then convert the
// completed pixels into their parent's space. Converting each child first is
// incorrect for nonlinear ICC profiles (especially luminosity masks).
bool gpuNestedGroup(Painter &p, const Node *n, const RenderOptions &opt) {
    if (!p.hasGpuSurfaces() || opt.pdfComponentSpace.isEmpty()) return false;
    const auto meta = groupMetadata(n);
    const QString from = meta.value("space").toString();
    const QString to = opt.pdfComponentSpace.left(opt.pdfComponentSpace.lastIndexOf(':'));
    if (!meta.value("isolated").toBool() || from.isEmpty() || from == to) return false;
    auto &colors = gpuColors(opt);
    if (!n->isContainer() || !n->style.blend.isEmpty() || !colors.hasSpace(from) || !colors.hasSpace(to)
        || colors.channels(from) == 4 || colors.channels(to) == 4) return false;
    const QRectF box = SceneRenderer::pixelAlignedBounds((n->transform * p.transform()).mapRect(SceneRenderer::visualLocalBounds(n))
        .adjusted(-2, -2, 2, 2).intersected(p.clipBounds().adjusted(-64, -64, 64, 64)), p.devicePixelRatio());
    if (box.isEmpty()) return true;
    // Over the layer pixel budget the group is made at reduced resolution
    // and magnified when composited, like every other offscreen layer.
    const qreal dpr = p.devicePixelRatio(), factor = SceneRenderer::layerResolution(box, dpr, opt, p.preciseComponents);
    auto layer = p.makeSurface(SceneRenderer::layerPixels(box, dpr, factor), dpr);
    {
        auto lp = layer->painter();
        lp->setTransform(p.transform() * QTransform::fromTranslate(-box.x(), -box.y()) * QTransform::fromScale(factor, factor));
        auto sub = opt;
        gpuOptions(sub, colors, from);
        SceneRenderer::renderNode(*lp, n, sub);
    }
    const int edge=p.preciseComponents?97:65;
    if (!layer->mapRgb(gpuColorTable(colors, from, to, meta.value("intent").toInt(1), meta.value("bpc").toBool(true),edge), edge))
        throw std::runtime_error("Cannot convert nested PDF group on the GPU");
    p.save(); SceneRenderer::compositeLayer(p, box, factor, *layer); p.restore();
    return true;
}
bool underTransformRoot(const Node *n, const QStringList &roots) {
    for (; n; n = n->parent) if (roots.contains(n->id)) return true;
    return false;
}
bool nonseparableTree(const Node *n, const RenderOptions &opt, int depth=0) {
    EligibilityVisit visit;
    if (!visit.ok) return true;
    if(depth>128)return false;
    if(n->style.blend=="hue" || n->style.blend=="saturation" || n->style.blend=="color" || n->style.blend=="luminosity")return true;
    const auto pattern = [&](const Paint &paint) {
        if (paint.kind != Paint::Pattern || !opt.patterns) return false;
        const auto it = opt.patterns->constFind(paint.ref);
        return it != opt.patterns->cend() && it->content && nonseparableTree(it->content.get(),opt,depth+1);
    };
    if (pattern(n->style.fill) || pattern(n->style.stroke.paint)) return true;
    for (const auto &extra : n->style.extras) if (pattern(extra.activePaint())) return true;
    if(n->type==NodeType::Use && opt.doc && opt.doc->useTarget(n) && nonseparableTree(opt.doc->useTarget(n),opt,depth+1))return true;
    if(!n->maskRef.isEmpty() && opt.clips) {
        const auto mask=opt.clips->constFind(n->maskRef);
        if(mask!=opt.clips->cend() && mask->content && nonseparableTree(mask->content.get(),opt,depth+1))return true;
    }
    for(const auto &child:n->children)if(nonseparableTree(child.get(),opt,depth+1))return true;
    return false;
}
bool preciseImagesFit(const Node *n, const RenderOptions &opt, int depth=0) {
    EligibilityVisit visit;
    if (!visit.ok) return false;
    if(depth>128)return false;
    const auto pattern = [&](const Paint &paint) {
        if (paint.kind != Paint::Pattern) return true;
        if (!opt.patterns) return false;
        const auto it = opt.patterns->constFind(paint.ref);
        return it != opt.patterns->cend() && it->content && preciseImagesFit(it->content.get(),opt,depth+1);
    };
    if (!pattern(n->style.fill) || !pattern(n->style.stroke.paint)) return false;
    for (const auto &extra : n->style.extras) if (!pattern(extra.activePaint())) return false;
    if(n->type==NodeType::Image) {
        // F32 component images must fit the 192 MiB preparation cache.
        // Cache dimensions, so a live edit does not decode image headers again.
        static thread_local QCache<QByteArray,QSize> sizes(8192);
        const auto key=opt.pdfPreview && n->document()?opt.pdfPreview->imageKey(n,QString()):rawImageKey(n);
        auto *size=sizes.object(key);
        if(!size) {
            QSize dimensions;
            if(n->href.startsWith("data:")) {
                auto bytes=QByteArray::fromBase64(n->href.mid(n->href.indexOf(',')+1).toLatin1());
                QBuffer buffer(&bytes);buffer.open(QIODevice::ReadOnly);QImageReader reader(&buffer);dimensions=reader.size();
            }
            size=new QSize(dimensions);sizes.insert(key,size);
        }
        if(size->isEmpty() || qint64(size->width())*size->height()>12ll*1024*1024)return false;
    }
    if(n->type==NodeType::Use && opt.doc && opt.doc->useTarget(n) && !preciseImagesFit(opt.doc->useTarget(n),opt,depth+1))return false;
    if(!n->maskRef.isEmpty() && opt.clips) {
        const auto mask=opt.clips->constFind(n->maskRef);
        if(mask!=opt.clips->cend() && mask->content && !preciseImagesFit(mask->content.get(),opt,depth+1))return false;
    }
    for(const auto &child:n->children)if(!preciseImagesFit(child.get(),opt,depth+1))return false;
    return true;
}
bool gpuSupported(const Node *n,const RenderOptions &opt,const QString &space) {
    EligibilityVisit visit;
    return visit.ok && gpuTree(n,opt,space) && (!eligibilityWork.nonseparable || preciseImagesFit(n,opt))
        && !eligibilityWork.exceeded;
}
// A separate capability leaves the ordinary component path unchanged. This
// path repeats each nonisolated layer's geometry to measure contribution
// alpha, so count expanded occurrences (not just distinct symbol definitions).
GpuPlan rgbBackdropPlan(const Node *root, const RenderOptions &opt, const QString &space) {
    auto &colors = gpuColors(opt);
    if (!colors.hasSpace(space) || colors.channels(space) != 3 || opt.replaceNode || opt.stopFlag
        || opt.overrides || opt.tint.isValid()) return {};
    QSet<const Node *> active;
    const auto paintSupported = [&](const Paint &paint) {
        if ((paint.kind != Paint::None && paint.kind != Paint::Color && !paint.isGradient() && !paint.isMesh()) || paint.overprint
            || PdfDeviceN::paint(paint).valid() || decode(paint.pdfSource).contains("spot")) return false;
        if (opt.doc && !paint.global.isEmpty())
            for (const auto &ink : opt.doc->globalColors) if (ink.spot && ink.name == paint.global) return false;
        return true;
    };
    // Charge actual mask-node occurrences, not eligibility's repeated checks
    // of the same subtree. Mask effects/patterns are not part of this
    // bounded backdrop route.
    std::function<quint64(const Node *, int)> maskWork = [&](const Node *n, int depth) -> quint64 {
        EligibilityVisit visit;
        if (!n || !visit.ok || depth > 128 || !n->style.effects.isEmpty()
            || !n->style.fillEffects.isEmpty() || !n->style.strokeEffects.isEmpty()
            || !n->style.extras.isEmpty() || n->brush.isValid()
            || n->style.fill.kind == Paint::Pattern || n->style.stroke.paint.kind == Paint::Pattern) return 0;
        quint64 count = 1;
        const auto append = [&](const Node *child) {
            const auto part = maskWork(child,depth+1);
            count += part; return part && count <= 100000;
        };
        if (n->type == NodeType::Use) {
            const auto *target = opt.doc ? opt.doc->useTarget(n) : nullptr;
            if (!target) return 0;
            if (n->symbolRef.isEmpty()) { if (!append(target)) return 0; }
            else for (const auto &child : target->children) if (!append(child.get())) return 0;
        } else for (const auto &child : n->children) if (!append(child.get())) return 0;
        if (!n->maskRef.isEmpty()) {
            if (!opt.clips) return 0;
            const auto mask = opt.clips->constFind(n->maskRef);
            if (mask == opt.clips->cend()) return 0;
            const auto part = maskWork(mask->content.get(),depth+1);
            const auto source = decode(mask->extraAttrs.value("omavector:pdf-mask"),4096).value("space").toString();
            count += part * (!mask->alphaMask && colors.channels(source)==4 ? 2 : 1);
            if (!part || count > 100000) return 0;
        }
        return count;
    };
    std::function<GpuPlan(const Node *, bool, int)> walk = [&](const Node *n, bool inherited, int depth) -> GpuPlan {
        EligibilityVisit visit;
        if (!n || !visit.ok || depth > 128 || active.contains(n)) return {};
        active.insert(n);
        const auto leave = qScopeGuard([&] { active.remove(n); });
        const auto meta = groupMetadata(n);
        const auto encoded = n->extraAttrs.value("omavector:pdf-group", n->extraAttrs.value("omavector:pdf-context"));
        // The CPU decoder rejects invalid base64. Do not admit ambiguous
        // metadata that another group-boundary reader could interpret differently.
        if (!encoded.isEmpty() && (meta.isEmpty() || meta.value("v").toInt() != 1
            || !meta.value("isolated").isBool() || !meta.value("knockout").isBool())) return {};
        const bool svg = svgContextFor(n, opt, inherited);
        const bool layer = n->style.opacity < 1 || !n->style.blend.isEmpty()
            || n->extraAttrs.value("isolation") == "isolate";
        const bool isolated = meta.isEmpty() ? (svg || n->extraAttrs.value("isolation") == "isolate")
                                             : meta.value("isolated").toBool();
        if ((meta.value("knockout").toBool() && !gpuKnockoutShape(n,opt)) || (isolated && !meta.value("space").toString().isEmpty()
                && meta.value("space").toString() != space)
            || (svg && SceneRenderer::svgInterpolation(n) == "linearRGB")
            || n->type == NodeType::Unknown || n->isCompound() || n->paintedClipMask()
            || n->extraAttrs.value("omavector:pdf-alpha-shape") == "1" || n->style.stroke.hasMarkers()
            || n->brush.isValid()
            || SvgFilters::forNode(n).active() || !n->style.effects.isEmpty()
            || !n->style.fillEffects.isEmpty() || !n->style.strokeEffects.isEmpty()
            || !n->style.extras.isEmpty() || !n->overrides.isEmpty()
            || (n->tint.isValid() && n->tintAmount > 0)
            || (!n->style.blend.isEmpty() && !QStringList{"multiply","screen","darken","lighten","hard-light","soft-light","difference","exclusion","overlay","color-dodge","color-burn"}.contains(n->style.blend))
            || !paintSupported(n->style.fill) || !paintSupported(n->style.stroke.paint) || n->style.stroke.paint.isMesh()) return {};
        // Normal children can be composed on an isolated surface, even when
        // the completed group has a nonlinear blend. Internally blended children
        // require the factored backdrop; its supported outer modes stay bounded.
        const bool backdrop = ((n->isContainer() && !n->isCompound()) || n->type == NodeType::Use)
            && layer && !isolated && !normalChildren(n,opt);
        if(backdrop && !n->style.blend.isEmpty() && n->style.blend!="multiply" && n->style.blend!="screen")return {};
        // An ordinary normal-child layer can apply its native GPU mask before
        // blending into the factored parent. A backdrop-dependent layer needs
        // shared mask coverage in both passes and remains unsupported here.
        quint64 maskVisits = 0;
        if (!n->maskRef.isEmpty()) {
            if (backdrop || !normalChildren(n,opt) || !opt.clips) return {};
            const auto mask = opt.clips->constFind(n->maskRef);
            if (mask == opt.clips->cend() || !gpuMask(*mask,opt,depth+1)) return {};
            maskVisits = maskWork(mask->content.get(),depth+1);
            if (!maskVisits) return {};
            const auto source = decode(mask->extraAttrs.value("omavector:pdf-mask"),4096).value("space").toString();
            if (!mask->alphaMask && colors.channels(source)==4) maskVisits *= 2;
        }
        // A plain clip is applied in place. A clip combined with appearance
        // needs coverage shared by both backdrop passes and is not admitted.
        if(!n->clipRef.isEmpty()) {
            if(layer || !opt.clips)return {};
            const auto clip=opt.clips->constFind(n->clipRef);
            if(clip==opt.clips->cend() || clip->isMask)return {};
        }
        if(n->type==NodeType::Image) {
            const auto source=decode(n->extraAttrs.value("omavector:pdf-image-source"),128*1024*1024);
            const auto from=source.value("space").toString();
            if(source.contains("colorants") || source.contains("spot") || source.value("stencil").toBool()
                || source.value("pixels").toDouble()>12*1024*1024
                || (source.contains("components") && from!="gray" && (!colors.hasSpace(from)
                    || (colors.channels(from)!=3 && colors.channels(from)!=4))))return {};
        }
        GpuPlan result; result.supported = true; result.rgbBackdrop = true; result.visits = 1 + maskVisits;
        result.knockout = meta.value("knockout").toBool();
        if (n->type == NodeType::Text) for (const auto &run : n->text.runs) {
            EligibilityVisit runVisit;
            if (!runVisit.ok || ++result.visits > 100000 || run.start < 0 || run.length < 0
                || run.start > n->text.text.size() || run.length > n->text.text.size() - run.start) return {};
            const auto color = run.props.contains("fill") ? QColor(run.props.value("fill").toString()) : QColor();
            if (!paintSupported(TextLayout::runPaint(n->style.fill, color, run.props.value("fillSource").toString()))) return {};
        }
        const auto append = [&](const Node *child) {
            const auto part = walk(child, svg, depth + 1);
            result.supported &= part.supported;
            result.knockout |= part.knockout;
            result.visits += part.visits; result.alphaVisits += part.alphaVisits; result.groups += part.groups;
            return result.supported && result.visits + result.alphaVisits <= 100000 && result.groups <= 256;
        };
        if (n->type == NodeType::Use) {
            const auto *target = opt.doc ? opt.doc->useTarget(n) : nullptr;
            if (!target) return {};
            // A symbol's root supplies its viewport, not another painted node.
            // Native-symbol context was already resolved at the Use boundary.
            if (n->symbolRef.isEmpty()) { if (!append(target)) return {}; }
            else for (const auto &child : target->children) if (!append(child.get())) return {};
        } else if (n->isContainer() && !n->isCompound()) {
            for (const auto &child : n->children) if (!append(child.get())) return {};
        }
        if (backdrop) {
            ++result.groups;
            result.alphaVisits += result.visits;
        }
        if (meta.value("knockout").toBool()) result.alphaVisits += result.visits;
        if (result.visits + result.alphaVisits > 100000 || result.groups > 256 || eligibilityWork.exceeded) return {};
        return result;
    };
    auto result = walk(root, false, 0);
    return result.groups && preciseImagesFit(root,opt) ? result : GpuPlan{};
}
GpuPlan gpuPlanFor(const Node *n, const RenderOptions &opt, const QString &space) {
    EligibilityVisit visit;
    if (!visit.ok) return {};
    if (gpuSupported(n, opt, space)) { GpuPlan plan; plan.supported = true; plan.knockout = eligibilityWork.knockout; return plan; }
    if (eligibilityWork.exceeded) return {};
    return rgbBackdropPlan(n, opt, space);
}
bool gpuMovingGroup(Painter &p, const Node *n, const RenderOptions &opt) {
    const bool plainGradientPath = n->type == NodeType::Path
        && (n->style.fill.isGradient() || n->style.stroke.paint.isGradient())
        && n->clipRef.isEmpty() && n->maskRef.isEmpty() && n->style.extras.isEmpty()
        && n->style.effects.isEmpty() && n->style.fillEffects.isEmpty() && n->style.strokeEffects.isEmpty()
        && !n->style.stroke.hasMarkers() && !n->brush.isValid() && !SvgFilters::forNode(n).active();
    if (opt.paintPhaseNode || opt.pdfGpuBackdrop || !opt.pdfPreview || opt.pdfComponentSpace.isEmpty() || !opt.pdfTransformRoots
        || (!n->isContainer() && !plainGradientPath) || n->isCompound()
        || !n->style.blend.isEmpty() || !p.hasGpuSurfaces()) return false;
    // Both a moved subtree and an unchanged sibling are reusable. Ancestors
    // containing a moving child must still compose their current children.
    if (!opt.pdfTransformRoots->contains(n->id)
        && (!opt.liveMoving || opt.liveMoving->contains(n->id))) return false;
    if (opt.pdfPreview->drawGpu(p, n, opt, opt.pdfComponentSpace)) return true;
    // Normal source-over children can be composed on transparent pixels:
    // associativity preserves their backdrop when that texture is drawn.
    // Blended children require the original backdrop and cannot use this.
    if (!normalChildren(n, opt)) return false;
    const QRectF box = SceneRenderer::pixelAlignedBounds((n->transform * p.transform()).mapRect(SceneRenderer::visualLocalBounds(n))
        .adjusted(-2, -2, 2, 2).intersected(p.clipBounds().adjusted(-64, -64, 64, 64)), p.devicePixelRatio());
    if (box.isEmpty()) return true;
    const qreal dpr = p.devicePixelRatio(), factor = SceneRenderer::layerResolution(box, dpr, opt, p.preciseComponents);
    auto layer = p.makeSurface(SceneRenderer::layerPixels(box, dpr, factor), dpr);
    {
        auto lp = layer->painter();
        lp->setTransform(p.transform() * QTransform::fromTranslate(-box.x(), -box.y()) * QTransform::fromScale(factor, factor));
        auto sub = opt; sub.pdfTransformRoots = nullptr;
        SceneRenderer::renderNode(*lp, n, sub);
    }
    // The preview cache reuses a kept layer as device pixels; a reduced one is not kept.
    if (factor >= 1) opt.pdfPreview->keepGpu(p, n, *layer, box, opt.pdfComponentSpace);
    p.save(); SceneRenderer::compositeLayer(p, box, factor, *layer); p.restore();
    return true;
}
bool gpuGroup(Painter &p, const Node *n, const RenderOptions &opt) {
    if (!p.hasGpuSurfaces() || !n->style.blend.isEmpty() || opt.overprintPreview || opt.mapPaint || opt.mapColor || opt.mapImage || opt.drawImage || opt.overrides
        || opt.tint.isValid() || opt.stopAfter || opt.stopFlag || opt.replaceNode || opt.colorData) return false;
    if (opt.pdfPreview && opt.pdfPreview->drawGpu(p, n, opt)) return true;
    const auto meta = groupMetadata(n);
    const QString space = meta.value("space").toString();
    auto &colors = gpuColors(opt);
    if (!meta.value("isolated").toBool() || !colors.hasSpace(space) || (colors.channels(space) != 3 && colors.channels(space) != 4)) return false;
    const auto plan = opt.pdfPreview ? opt.pdfPreview->gpuPlan(n, opt, space) : gpuPlanFor(n, opt, space);
    if (!plan.supported || (plan.rgbBackdrop && !p.supportsRgbBackdropGroups())) return false;
    bool precise=p.preciseComponents || plan.rgbBackdrop || plan.knockout || nonseparableTree(n,opt);
    if(precise && !p.hasPreciseGpuSurfaces())return false;
    QScopedValueRollback<bool> backdropComponents(p.rgbBackdropComponents, plan.rgbBackdrop);
    const QRectF visible=p.clipBounds().adjusted(-64,-64,64,64);
    const bool editingContents=opt.liveGeneration && opt.liveMoving && opt.liveMoving->contains(n->id)
        && opt.pdfTransformRoots && !underTransformRoot(n,*opt.pdfTransformRoots);
    // An edited child can enlarge its parent each frame. Keep the backdrop's
    // viewport fixed throughout the gesture so unchanged pixels remain reusable.
    const QRectF box=SceneRenderer::pixelAlignedBounds(editingContents?visible:(n->transform*p.transform()).mapRect(SceneRenderer::visualLocalBounds(n))
        .adjusted(-2,-2,2,2).intersected(visible),p.devicePixelRatio());
    if (box.isEmpty()) return true;
    // Dense minified pages can accumulate thousands of tiny coverages in one
    // pixel. Half-float rounding then changes the finished colour. Keep the
    // extra F32 surface at most 4 MiB, and retain the image preparation budget.
    const qreal pagePixels=box.width()*box.height()*p.devicePixelRatio()*p.devicePixelRatio();
    if(!precise && pagePixels<=256*1024 && opt.drawingCache
        && opt.drawingCache->estimatedBytes(n)>8*1024*1024 && p.hasPreciseGpuSurfaces()
        && preciseImagesFit(n,opt)) precise=true;
    QScopedValueRollback<bool> precision(p.preciseComponents,precise);
    const qreal dpr = p.devicePixelRatio(), factor = SceneRenderer::layerResolution(box, dpr, opt, p.preciseComponents);
    if ((plan.rgbBackdrop || plan.knockout) && factor < 1) return false;
    const QSize pixels = SceneRenderer::layerPixels(box, dpr, factor);
    // All new component work is private until the final page draw. A known
    // resource refusal discards it and lets render() request the CPU preview.
    try {
        auto presentation = plan.rgbBackdrop ? p.reserveRgbBackdropPresentation() : nullptr;
        auto layer=p.makeSurface(pixels,dpr);
        std::unique_ptr<PaintSurface> black;
        const bool cmyk=colors.channels(space)==4;
        for(int plane=0;plane<(cmyk?2:1);++plane) {
            if(plane)black=p.makeSurface(pixels,dpr);
            auto *target=plane?black.get():layer.get();
            auto lp = target->painter();
            const QTransform toLayer = QTransform::fromTranslate(-box.x(), -box.y()) * QTransform::fromScale(factor, factor);
            lp->setTransform(p.transform() * toLayer);
            RenderOptions sub = opt;
            gpuOptions(sub, colors, space, plane);
            sub.pdfPreview = opt.pdfPreview; sub.pdfComponentSpace = space+':'+QString::number(plane);
            if (plan.rgbBackdrop) {
                sub.pdfGpuBackdrop = true; sub.pdfGpuAlphaOnly = false;
                sub.pdfGpuSvgContext = false; sub.pdfGpuPageRoot = n;
                sub.pdfPreview = nullptr; sub.drawingCache = nullptr;
                sub.pdfTransformRoots = nullptr; sub.liveGeneration = 0;
            }
            // An isolated group's completed backdrop can be reused exactly: it
            // already includes every blend among the unchanged leading children.
            // Keep it in source components; later children still blend against it
            // before the final working-space conversion. Do not isolate individual
            // non-isolated children, which would lose their required backdrop.
            size_t prefix = 0;
            if (!plan.rgbBackdrop && !plan.knockout && opt.liveGeneration && opt.liveMoving && opt.pdfTransformRoots
                && n->isContainer() && !n->isCompound() && !n->paintedClipMask() && n->style.opacity == 1
                && n->clipRef.isEmpty() && n->maskRef.isEmpty() && n->style.effects.isEmpty()
                && !underTransformRoot(n, *opt.pdfTransformRoots)) {
                while (prefix < n->children.size() && !opt.liveMoving->contains(n->children[prefix]->id)) ++prefix;
            }
            if (prefix > 0 && prefix < n->children.size()) {
                QByteArray bytes; QDataStream stream(&bytes, QIODevice::WriteOnly);
                stream << opt.liveGeneration << quint64(quintptr(n)) << quint64(prefix)
                       << n->transform * p.transform() << box << dpr << factor << sub.pdfComponentSpace << opt.skipId
                       << p.antialias() << p.smoothImages();
                const quint64 key = qHashBits(bytes.constData(), bytes.size(), 0x5044464241434bULL);
                lp->setTransform(QTransform());
                const bool reused = lp->drawCachedLayer(key);
                if (reused && opt.pdfPreview) opt.pdfPreview->recordGpuHit();
                lp->setTransform(n->transform * p.transform() * toLayer);
                if (!reused) {
                    for (size_t i = 0; i < prefix; ++i) SceneRenderer::renderNode(*lp, n->children[i].get(), sub);
                    lp->cacheLayer(key, *target, QPointF());
                }
                for (size_t i = prefix; i < n->children.size(); ++i) SceneRenderer::renderNode(*lp, n->children[i].get(), sub);
            } else SceneRenderer::renderNode(*lp, n, sub);
        }
        if (plan.rgbBackdrop) layer->debugComponentSamples(n->id, p.transform()
            * QTransform::fromTranslate(-box.x(), -box.y()) * QTransform::fromScale(factor, factor));
        const auto linear=opt.doc?OmaColor::linearSpace(opt.doc->colorProfile):QStringLiteral("Linear sRGB");
        const int intent=meta.value("intent").toInt(1);const bool bpc=meta.value("bpc").toBool(true);
        if(cmyk){if(!layer->mapCmyk(*black,gpuCmykTable(colors,space,linear,intent,bpc),33))return false;}
        else {const int edge=precise?97:65;if(!layer->mapRgb(gpuColorTable(colors,space,"linear:"+linear,intent,bpc,edge),edge))return false;}
        presentation.reset();
        {
            p.save();
            const auto restore = qScopeGuard([&] { p.restore(); });
            SceneRenderer::compositeLayer(p, box, factor, *layer);
        }
        // Commit cache records only after presentation succeeds. The completed
        // isolated page is reusable; its backdrop-dependent inner layers are not.
        if (factor >= 1 && opt.pdfPreview && (!opt.pdfDraft || (opt.pdfTransformRoots && underTransformRoot(n, *opt.pdfTransformRoots))))
            opt.pdfPreview->keepGpu(p, n, *layer, box);
        if (opt.pdfPreview) opt.pdfPreview->recordGpuGroup();
        return true;
    } catch (const RgbBackdropUnavailable &) {
        return false;
    }
}
} // namespace

bool gpuNormalChildren(const Node *n,const RenderOptions &opt) { return normalChildren(n,opt); }

void prepareImageSources(const Document &doc) {
    Colors colors(doc.defsXml);std::vector<const Node*> nodes{doc.root()};QSet<const Node*> seen;
    for(const auto &def:doc.clips)if(def.content)nodes.push_back(def.content.get());
    for(const auto &def:doc.patterns)if(def.content)nodes.push_back(def.content.get());
    for(const auto &def:doc.symbols)if(def.content)nodes.push_back(def.content.get());
    for(size_t i=0;i<nodes.size();++i) {
        ReadBudget::checkpoint();const auto *n=nodes[i];if(seen.contains(n))continue;seen.insert(n);
        if(seen.size()>ReadBudget::ElementLimit)throw std::runtime_error("Image preparation exceeds the object limit.");
        for(const auto &child:n->children)nodes.push_back(child.get());
        if(n->type!=NodeType::Image || n->extraAttrs.value("omavector:pdf-image-source").isEmpty())continue;
        const auto key=rawImageKey(n);
        {QMutexLocker lock(&preparedSourcesMutex);if(preparedSources.contains(key))continue;}
        auto payload=QByteArray::fromBase64(n->href.mid(n->href.indexOf(',')+1).toLatin1());QBuffer buffer(&payload);buffer.open(QIODevice::ReadOnly);QImageReader reader(&buffer);
        auto source=rawImageSource(n,reader.size(),colors);ReadBudget::checkpoint();
        if(!source.components.isNull()) {
            const int cost=int(source.components.sizeInBytes());QMutexLocker lock(&preparedSourcesMutex);
            if(cost<=preparedSources.maxCost())preparedSources.insert(key,new GpuImageSource(std::move(source)),cost);
        }
    }
}

bool paintGpuMask(PaintSurface &surface, const ClipDef &mask, const RenderOptions &opt, const QTransform &transform) {
    auto p = surface.painter();
    if (!p->hasGpuSurfaces() || !gpuMask(mask, opt, 0)) return false;
    if(nonseparableTree(mask.content.get(),opt) && !p->preciseComponents)return false;
    auto &colors = gpuColors(opt);
    const auto meta = decode(mask.extraAttrs.value("omavector:pdf-mask"), 4096);
    const auto space = meta.value("space").toString();
    const bool cmyk=colors.channels(space)==4;
    std::unique_ptr<PaintSurface> black;
    if(cmyk && !mask.alphaMask)
        black=p->makeSurface((p->deviceSize()*p->devicePixelRatio()).toSize(),p->devicePixelRatio());
    RenderOptions sub = opt;
    sub.skipId.clear(); gpuOptions(sub, colors, space);
    p->setTransform(transform);
    SceneRenderer::renderNode(*p, mask.content.get(), sub);
    const int edge=p->preciseComponents?97:65;
    p.reset();
    if(black) {
        auto bp=black->painter();gpuOptions(sub,colors,space,1);bp->setTransform(transform);
        SceneRenderer::renderNode(*bp,mask.content.get(),sub);
    }
    Components backdrop{};
    for (int i = 0; i < 4; ++i) backdrop[i] = unit(meta.value("backdrop").toArray()[i].toDouble());
    // ICC luminosity is nonlinear: composite components over the backdrop before
    // evaluating luminance, rather than mixing the two luminances afterwards.
    if(black) {
        const std::array<float,4> cmykBackdrop{float(backdrop[0]),float(backdrop[1]),float(backdrop[2]),float(backdrop[3])};
        if(!surface.mapCmyk(*black,gpuCmykTable(colors,space,{},1,false),33,&cmykBackdrop))return false;
    }
    const std::array<float, 3> rgbBackdrop{float(backdrop[0]), float(backdrop[1]), float(backdrop[2])};
    if (!mask.alphaMask && !cmyk && space != "gray" && !surface.mapRgb(gpuColorTable(colors, space, {}, 1, false,edge), edge, &rgbBackdrop)) return false;
    surface.maskToAlpha(mask.alphaMask ? std::array<float, 4>{0, 0, 0, 1} : std::array<float, 4>{1, 0, 0, 0},
                        mask.alphaMask ? 0 : float(colors.luminosity(backdrop, space)), mask.maskTransfer);
    return true;
}

struct PreviewCache::Data {
    struct Entry {
        QImage image; QRectF bounds; qreal scale = 1; bool draft = false;
        QTransform view;
        QRectF localBounds;
        qreal dpr = 1;
        bool antialias = true, smooth = true, sourceComponents = false;
        const Node *node = nullptr; // set for a node's own isolated CPU layer
    };
    struct GpuEntry {
        quint64 key; QTransform view; QRectF box; qreal dpr; QRectF localBounds;
        QString context; QPointF contentOffset;
        // Value-only identities/bounds can cross a detached-snapshot handoff.
        // Only a complete, simple native page records these; content edits clear them.
        QHash<QString,QRectF> transformBounds;
        QRectF dirtyBounds;
        qreal surfaceDpr = 1;
        quint64 brushGeneration = 0;
        bool antialias = true;
        bool smooth = true;
        bool boundedScale = false;
        bool transformDirty = false;
    };
    quint64 patches = 0;
    QCache<QString, Entry> images{160 * 1024 * 1024};
    QHash<QPair<const Node *,QString>, GpuEntry> gpu;
    QHash<const Node *,SvgComposition> svgComposition;
    QHash<QPair<const Node *, QString>, GpuPlan> supported;
    QHash<QPair<const Node *, QString>, QByteArray> imageKeys;
    struct Snapshot {
        struct Cursor { const Node *source; Node *copy; size_t child = 0; };
        std::vector<Cursor> stack;
        std::unique_ptr<Node> root;
        Node *target = nullptr;
        const Node *wanted;
        QMap<QString, ClipDef> clips;
        QMap<QString, PatternDef> patterns;
        QMap<QString, SymbolDef> symbols;
        QMap<QString, ClipDef> sourceClips;
        QMap<QString, PatternDef> sourcePatterns;
        QMap<QString, SymbolDef> sourceSymbols;
        QMap<QString, ClipDef>::const_iterator clip;
        QMap<QString, PatternDef>::const_iterator pattern;
        QMap<QString, SymbolDef>::const_iterator symbol;
        QMap<QString, Paint> gradients;
        QList<GlobalColor> globalColors;
        QString defs, profile, baseDir;
        qsizetype nodes = 0;
        static std::unique_ptr<Node> shallow(const Node *n) {
            auto out = std::make_unique<Node>(); out->setProps(n->props());
            out->detachedTextPath = n->detachedTextPath; return out;
        }
        Snapshot(const Node *n, const RenderOptions &opt) : wanted(n) {
            if (n->document() != opt.doc) throw std::runtime_error("A temporary artwork preview cannot outlive the current frame.");
            root = shallow(opt.doc->root());
            if (opt.doc->root() == svgRoot) {
                root->extraAttrs["omavector:pdf-group"] = encode(groupMetadata(svgRoot));
                root->extraAttrs["omavector:pdf-page"] = "1";
                root->extraAttrs["omavector:svg-page"] = "1";
            }
            stack.push_back({opt.doc->root(),root.get()});
            if (wanted == opt.doc->root()) target = root.get();
            sourceClips=opt.doc->clips; sourcePatterns=opt.doc->patterns; sourceSymbols=opt.doc->symbols;
            clip=sourceClips.cbegin();pattern=sourcePatterns.cbegin();symbol=sourceSymbols.cbegin();
            gradients = opt.doc->gradients; globalColors = opt.doc->globalColors;
            defs = opt.doc->defsXml; profile = opt.doc->colorProfile; baseDir = opt.baseDir;

        }
        void countNode() {
            if (++nodes > 200000 || nodes * qint64(sizeof(Node)) > 192LL*1024*1024)
                throw std::runtime_error("The background preview exceeds its document-copy limit.");
        }
        bool advance() {
            QElapsedTimer timer; timer.start(); int copied = 0;
            while (copied < 256 && timer.nsecsElapsed() < 2000000) {
                const auto nextDefinition=[&](auto &it,const auto &sourceMap,auto &destination) {
                    if(it==sourceMap.cend())return false;
                    countNode();
                    auto value=it.value();
                    if(value.content) {
                        const Node *source=value.content.get();auto copy=shallow(source);Node *pointer=copy.get();
                        value.content=std::shared_ptr<Node>(copy.release());stack.push_back({source,pointer});
                        if(source==wanted)target=pointer;
                    }
                    destination.insert(it.key(),std::move(value));++it;++copied;return true;
                };
                if(stack.empty()) {
                    if(nextDefinition(clip,sourceClips,clips)||nextDefinition(pattern,sourcePatterns,patterns)||nextDefinition(symbol,sourceSymbols,symbols))continue;
                    break;
                }
                auto &at = stack.back();
                if (at.child == at.source->children.size()) { stack.pop_back(); continue; }
                const Node *source = at.source->children[at.child++].get();
                countNode();
                auto copy = shallow(source); Node *pointer = copy.get();
                at.copy->appendChild(std::move(copy));
                if (source == wanted) target = pointer;
                stack.push_back({source,pointer}); ++copied;
            }
            const bool complete=stack.empty() && clip==sourceClips.cend() && pattern==sourcePatterns.cend() && symbol==sourceSymbols.cend();
            if (complete && !target) {
                // A posed/temporary node may not be in the document tree.
                // Such nodes cannot outlive the current frame: reject them
                // rather than leave a dangling source in an incremental copy.
                throw std::runtime_error("This temporary artwork cannot be prepared as a background preview.");
            }
            return complete;
        }
    };
    struct Work {
        std::atomic_bool cancelled{false}, done{false};
        bool started = false;
        QString key, error;
        std::unique_ptr<Snapshot> snapshot;
        Entry result;
        QRect raster;
        RenderOptions options;
        bool antialias = true, smooth = true;
    };
    std::shared_ptr<Work> work, retiring;
    bool asynchronous = false;
    QString failure;
    quint64 cancelled = 0;
    void cancelWork() {
        if (work) {
            work->cancelled = true; ++cancelled;
            if (work->started) retiring = work;
            work.reset();
        }
    }
    void poll() {
        if (retiring && retiring->done.load(std::memory_order_acquire)) retiring.reset();
        if (work && work->done.load(std::memory_order_acquire)) {
            if (!work->cancelled) {
                failure = work->error;
                if (failure.isEmpty()) {
                    const int cost = int(work->result.image.sizeInBytes());
                    images.remove(work->key);
                    images.insert(work->key,new Entry(std::move(work->result)),cost); ++renders;
                }
            }
            work.reset();
        }
    }
    void start() {
        auto job = work;
        std::thread worker([job] {
            try {
                ReadBudget budget(&job->cancelled,10000);
                auto snapshot = std::move(job->snapshot);
                Document doc;
                Node *target = snapshot->target == snapshot->root.get() ? doc.root() : snapshot->target;
                doc.root()->setProps(snapshot->root->props());
                doc.root()->children = std::move(snapshot->root->children);
                for (auto &child : doc.root()->children) child->parent = doc.root();
                doc.clips = std::move(snapshot->clips); doc.patterns = std::move(snapshot->patterns);
                doc.symbols = std::move(snapshot->symbols); doc.gradients = std::move(snapshot->gradients);
                doc.globalColors = std::move(snapshot->globalColors); doc.defsXml = snapshot->defs;
                doc.colorProfile = snapshot->profile; doc.assetBaseDir = snapshot->baseDir; doc.claimDefs();
                snapshot.reset();
                ReadBudget::checkpoint();
                QImage image(job->raster.size(),OmaColor::PaintFormat);
                if (image.isNull()) throw std::runtime_error("Cannot allocate the background preview.");
                image.fill(Qt::transparent);
                auto painter = SceneRenderer::makePainter(image,SceneRenderer::Engine::Qt);
                painter->setAntialias(job->antialias); painter->setSmoothImages(job->smooth);
                painter->setTransform(QTransform::fromScale(job->result.scale,job->result.scale)
                    * QTransform::fromTranslate(-job->raster.x(),-job->raster.y()));
                RenderOptions opt = job->options;
                opt.doc = &doc; opt.clips = &doc.clips; opt.patterns = &doc.patterns;
                if (!PdfBlend::render(*painter,target,opt)) throw std::runtime_error("The background preview could not be rendered.");
                painter.reset(); ReadBudget::checkpoint();
                job->result.image = std::move(image);
            } catch (const std::exception &e) { job->error = QString::fromUtf8(e.what()); }
            job->done.store(true,std::memory_order_release);
        });
        job->started=true; worker.detach();
    }
    quint64 checks = 0;
    quint64 hits = 0, renders = 0, gpuGroups = 0, gpuHits = 0, gpuMasks = 0, cpuMasks = 0, refinements = 0;
    // A kept layer being redrawn at a new scale during navigation. Its partial
    // pixels live in the painter's layer cache, like every kept layer.
    struct Refinement {
        QPair<const Node *, QString> slot;
        quint64 base = 0, partial = 0;
        QTransform view, world;
        QRectF box;
        qreal dpr = 1;
        qreal surfaceDpr = 1;
        QList<QRect> tiles;
        qint64 slowest = 0;
        bool started = false;
    };
    std::optional<Refinement> refining;
    quint64 refusedBase = 0;
    // Tiles cost the graphics card after this records them, so frame pacing,
    // not recording time, sets how many the next frame may add.
    QElapsedTimer pace;
    qreal period = 1000;
    int allowance = 2;
    // Tile edge in pixels, learned from what tiles cost at recent scales.
    int tile = 768;
};
PreviewCache::PreviewCache() : d(std::make_unique<Data>()) {}
PreviewCache::~PreviewCache() { d->cancelWork(); if(d->retiring)d->retiring->cancelled=true; }
void PreviewCache::clear() { d->cancelWork(); d->failure.clear(); d->images.clear(); d->gpu.clear(); d->supported.clear(); d->svgComposition.clear(); d->imageKeys.clear(); d->refining.reset(); }
void PreviewCache::refresh() { d->poll(); }
void PreviewCache::setAsynchronous(bool enabled) { d->asynchronous=enabled; }
bool PreviewCache::pending() const { return bool(d->work) || bool(d->retiring); }
QString PreviewCache::error() const { return d->failure; }
quint64 PreviewCache::cancellations() const { return d->cancelled; }

bool PreviewCache::supportsGpu(const Node *n, const RenderOptions &opt, const QString &space) {
    return gpuPlan(n, opt, space).supported;
}
GpuPlan PreviewCache::gpuPlan(const Node *n, const RenderOptions &opt, const QString &space) {
    // Neither positive nor negative callback-dependent answers belong in the
    // topology cache. The actual GPU page entry rejects these options as well.
    if (opt.replaceNode || opt.stopFlag || opt.overrides || opt.tint.isValid() || opt.paintPhaseNode) return {};
    // Eligibility depends on content, profiles and masks, not placement. The
    // canvas clears this on every content/settings change; only a verified
    // transform gesture may retain it. Avoid decoding image metadata per frame.
    if (!n->document()) return gpuPlanFor(n, opt, space); // temporary posed nodes cannot be retained
    const auto key = qMakePair(n, space);
    if (const auto it = d->supported.constFind(key); it != d->supported.cend()) return *it;
    ++d->checks;
    const auto supported = gpuPlanFor(n, opt, space);
    if (d->supported.size() < 200000) d->supported.insert(key, supported);
    return supported;
}
quint64 PreviewCache::gpuChecks() const { return d->checks; }
QByteArray PreviewCache::imageKey(const Node *n,const QString &space) {
    const auto identity=qMakePair(n,space);
    if(const auto it=d->imageKeys.constFind(identity);it!=d->imageKeys.cend())return *it;
    const auto key=RenderHash::sha256({n->extraAttrs.value("omavector:pdf-image-source").toUtf8(), n->href.toUtf8(), space.toUtf8()});if(d->imageKeys.size()<2048)d->imageKeys.insert(identity,key);return key;
}
void PreviewCache::retainGpuTransforms(const QStringList &roots, std::optional<QPointF> translation) {
    std::vector<const Node *> nodes;
    if (!d->gpu.isEmpty()) {
        if (const auto *doc = d->gpu.cbegin().key().first->document()) nodes = doc->findMany(roots);
    }
    retainGpuTransformNodes(nodes, translation);
}
void PreviewCache::retainGpuTransformNodes(std::span<const Node *const> roots, std::optional<QPointF> translation) {
    // A selected ancestor cannot be reused if another selected node changes
    // inside it. All other scene changes must call clear(), including undo.
    // An empty cache has no node coverage to update, but pending work is stale.
    if (d->images.isEmpty() && d->gpu.isEmpty()) { d->cancelWork(); d->failure.clear(); return; }
    QSet<const Node *> ancestors, moved;
    moved.reserve(roots.size());
    for (const Node *root : roots) {
        moved.insert(root);
        for (const Node *n = root; n->parent; n = n->parent) {
            // A previous root already registered the remainder of this chain.
            if (ancestors.contains(n->parent)) break;
            ancestors.insert(n->parent);
        }
    }
    // CPU page images and pending PDF previews include the old geometry. A
    // stationary node's isolated effect layer does not: keep those unless the
    // node moved, sits inside a moved subtree or contains one.
    d->cancelWork(); d->failure.clear();
    for (const auto &key : d->images.keys()) {
        const auto *entry = d->images.object(key);
        bool keep = entry && entry->node && !ancestors.contains(entry->node);
        for (const Node *n = keep ? entry->node : nullptr; n && keep; n = n->parent) keep = !moved.contains(n);
        if (!keep) d->images.remove(key);
    }
    // Only GPU subtree entries below have verified transform reuse.
    if (d->gpu.isEmpty()) return;
    for (auto it = d->gpu.begin(); it != d->gpu.end(); ) {
        const auto *node = it.key().first;
        if (!ancestors.contains(node)) { ++it; continue; }
        // The caller supplies a verified common document-space translation
        // only for independent native geometry. Keep the SVG page if every
        // leaf belongs to a moved subtree; any stationary artwork rejects it.
        bool covered = translation && std::isfinite(translation->x()) && std::isfinite(translation->y())
            && it->context == QLatin1String("svg") && node->document() && node == node->document()->root();
        std::vector<const Node *> pending;
        if (covered) pending.push_back(node);
        for (size_t i = 0; covered && i < pending.size(); ++i) {
            const auto *part = pending[i];
            if (moved.contains(part)) continue;
            if (!part->isContainer() || part->isCompound() || part->isLivePaint()
                || !part->clipRef.isEmpty() || !part->maskRef.isEmpty()
                || part->style.opacity != 1 || !part->style.blend.isEmpty() || part->style.hasStack()) {
                covered = false; break;
            }
            for (const auto &child : part->children) pending.push_back(child.get());
            if (pending.size() > 200000) covered = false;
        }
        bool invertible = false;
        const auto inverse = covered ? node->worldTransform().inverted(&invertible) : QTransform();
        if (covered && invertible && inverse.isAffine()) {
            const QPointF offset = it->contentOffset + inverse.map(*translation) - inverse.map(QPointF());
            if (std::isfinite(offset.x()) && std::isfinite(offset.y())) {
                it->contentOffset = offset; ++it; continue;
            }
        }
        // A bounded set of independent leaves can repair just its old/new
        // coverage in an otherwise unchanged native SVG page.
        bool patch = roots.size() <= 64 && !it->transformBounds.isEmpty()
            && it->contentOffset.isNull() && node->document() && node == node->document()->root();
        bool invertibleRoot = false;
        const auto rootInverse = node->worldTransform().inverted(&invertibleRoot);
        patch &= invertibleRoot;
        QList<QPair<QString,QRectF>> updates;
        QRectF dirty = it->dirtyBounds;
        for (const Node *root : roots) {
            if (!patch || !root || !root->children.empty() || !it->transformBounds.contains(root->id)) { patch=false; break; }
            const auto world = root->worldTransform() * rootInverse;
            const auto bounds = world.mapRect(SceneRenderer::visualLocalBounds(root));
            if (!world.isAffine() || !bounds.isValid() || !std::isfinite(bounds.left())
                || !std::isfinite(bounds.top()) || !std::isfinite(bounds.right()) || !std::isfinite(bounds.bottom())) { patch=false; break; }
            dirty = dirty.united(it->transformBounds.value(root->id)).united(bounds);
            updates.append({root->id,bounds});
        }
        if (patch) {
            for (const auto &update : updates) it->transformBounds[update.first]=update.second;
            it->dirtyBounds=dirty; it->transformDirty=true;
            if(qEnvironmentVariableIsSet("OMAVECTOR_TRACE_PAGE_PATCH"))qWarning()<<"PAGE-DIRTY"<<dirty;
            ++it; continue;
        }
        it = d->gpu.erase(it);
    }
}
int PreviewCache::inheritGpu(const PreviewCache &source, const Document &original, const Document &copy) {
    clear();
    auto remap = [&](const Node *node) -> const Node * {
        return node && node->document() == &original && !node->id.isEmpty() ? copy.find(node->id) : nullptr;
    };
    for (auto it = source.d->gpu.cbegin(); it != source.d->gpu.cend(); ++it)
        if (const auto *node = remap(it.key().first)) d->gpu.insert(qMakePair(node, it.key().second), it.value());
    for (auto it = source.d->supported.cbegin(); it != source.d->supported.cend(); ++it)
        if (const auto *node = remap(it.key().first)) d->supported.insert(qMakePair(node, it.key().second), it.value());
    for (auto it = source.d->imageKeys.cbegin(); it != source.d->imageKeys.cend(); ++it)
        if (const auto *node = remap(it.key().first)) d->imageKeys.insert(qMakePair(node, it.key().second), it.value());
    return d->gpu.size();
}
quint64 PreviewCache::hits() const { return d->hits; }
quint64 PreviewCache::renders() const { return d->renders; }
quint64 PreviewCache::gpuGroups() const { return d->gpuGroups; }
quint64 PreviewCache::gpuMasks() const { return d->gpuMasks; }
quint64 PreviewCache::cpuMasks() const { return d->cpuMasks; }
void PreviewCache::recordMask(bool gpu) { if(gpu)++d->gpuMasks;else ++d->cpuMasks; }
void PreviewCache::recordGpuGroup() { ++d->gpuGroups; }
void PreviewCache::recordGpuHit() { ++d->gpuHits; }
quint64 PreviewCache::gpuHits() const { return d->gpuHits; }
bool PreviewCache::drawCpuLayer(Painter &p, const Node *n, const RenderOptions &opt, const QString &context) {
    return drawCpuItem(p, n, opt, context, n->transform * p.transform());
}
bool PreviewCache::drawCpuItem(Painter &p, const Node *n, const RenderOptions &opt, const QString &context, const QTransform &view) {
    const auto key = QStringLiteral("cpu-layer:") + context + QLatin1Char(':') + QString::number(quintptr(n), 16);
    const auto *entry = d->images.object(key);
    if (!entry || entry->dpr != p.devicePixelRatio() || entry->antialias != p.antialias()
        || entry->smooth != p.smoothImages() || entry->sourceComponents != p.pageBlend.sourceComponents) return false;
    bool valid;
    if (!view.isInvertible() || !view.isAffine()) return false;
    // Settling also restores the exact subpixel phase, not only resolution.
    if (!opt.pdfNavigation && entry->view != view) return false;
    const auto delta = entry->view.inverted(&valid) * view;
    if (!valid) return false;
    // The kept pixels must cover what of the item is visible now. Mapping the
    // clip into a rotated item's space and back would overstate that.
    const auto visible = view.mapRect(entry->localBounds).intersected(p.clipBounds());
    if (!entry->bounds.contains(delta.inverted().mapRect(visible))) return false;
    const qreal x = std::hypot(delta.m11(), delta.m12()), y = std::hypot(delta.m21(), delta.m22());
    constexpr qreal drift = 1.0905077326652577; // one eighth octave
    if (x < 1/drift || x > drift || y < 1/drift || y > drift) return false;
    p.save();
    const auto restore = qScopeGuard([&] { p.restore(); });
    p.setTransform(delta);
    p.drawImage(entry->bounds, entry->image);
    ++d->hits;
    return true;
}
void PreviewCache::keepCpuLayer(Painter &p, const Node *n, const QImage &image, const QRectF &box, const QString &context) {
    keepCpuItem(p, n, image, box, context, n->transform * p.transform(), SceneRenderer::visualLocalBounds(n));
}
void PreviewCache::keepCpuItem(Painter &p, const Node *n, const QImage &image, const QRectF &box, const QString &context,
                               const QTransform &view, const QRectF &localBounds) {
    if (image.isNull() || image.sizeInBytes() > d->images.maxCost() || !view.isAffine() || !view.isInvertible()) return;
    auto entry = std::make_unique<Data::Entry>();
    entry->image = image; entry->bounds = box; entry->view = view;
    entry->localBounds = localBounds; entry->node = n;
    entry->dpr = p.devicePixelRatio(); entry->antialias = p.antialias(); entry->smooth = p.smoothImages();
    entry->sourceComponents = p.pageBlend.sourceComponents;
    const auto key = QStringLiteral("cpu-layer:") + context + QLatin1Char(':') + QString::number(quintptr(n), 16);
    // QCache trims before replacing, temporarily charging both versions.
    // Remove the old entry first to preserve unrelated previews that still fit.
    d->images.remove(key);
    if (d->images.insert(key, entry.release(), int(image.sizeInBytes()))) ++d->renders;
}
bool PreviewCache::drawGpu(Painter &p, const Node *n, const RenderOptions &opt, const QString &context) {
    return drawGpuItem(p, n, opt, context, n->transform * p.transform());
}
bool PreviewCache::drawGpuItem(Painter &p, const Node *n, const RenderOptions &opt, const QString &context, const QTransform &baseView) {
    if (opt.paintPhaseNode) return false; // The same editable path has two different paints.
    const auto it = d->gpu.constFind(qMakePair(n,context));
    if (it == d->gpu.cend() || it->context != context || it->transformDirty) return false;
    if (it->boundedScale && (it->brushGeneration != Brushes::cacheGeneration()
            || it->antialias != p.antialias() || it->smooth != p.smoothImages()))
        return false;
    const auto view = QTransform::fromTranslate(it->contentOffset.x(), it->contentOffset.y()) * baseView;
    bool valid;
    const auto inverse = view.inverted(&valid);
    if (!valid) return false;
    bool invCached = false;
    const auto delta = it->view.inverted(&invCached) * view;
    if (!invCached) return false;
    const auto needed = it->localBounds.intersected(inverse.mapRect(p.clipBounds()));
    const bool sameResolution = qFuzzyCompare(it->dpr, p.devicePixelRatio())
        && qFuzzyCompare(it->view.m11(), view.m11()) && qFuzzyCompare(it->view.m12(), view.m12())
        && qFuzzyCompare(it->view.m21(), view.m21()) && qFuzzyCompare(it->view.m22(), view.m22());
    if (it->boundedScale && !sameResolution) {
        if (!qFuzzyCompare(it->dpr, p.devicePixelRatio())) return false;
        const qreal sx = std::hypot(delta.m11(), delta.m12()), sy = std::hypot(delta.m21(), delta.m22());
        // Stagger per-node refresh thresholds across one octave so continuous
        // zoom never expires every cached layer on the same frame.
        const qreal jitter = qreal((quintptr(n) >> 4) & 7) * 0.025;
        const qreal lo = 0.50 + jitter * 0.4;
        const qreal hi = 1.80 + jitter;
        if (sx < lo || sx > hi || sy < lo || sy > hi) return false;
    }
    // Test in the retained image's coordinates. The bounding box of an
    // inverse-rotated image would incorrectly include its empty corners.
    // A translated image preserves coverage only when both the destination
    // pixels and retained surface samples land on their original phase.
    // Oversampled SVG pages can have a different grid from the display. Allow
    // filtering during interaction, then redraw at the settled placement.
    const QPointF shift(view.dx()-it->view.dx(),view.dy()-it->view.dy());
    const auto whole=[](qreal value) {
        return std::isfinite(value) && std::abs(value-std::round(value)) < 1e-5;
    };
    const qreal rasterDpr=context==QLatin1String("svg") ? it->surfaceDpr : it->dpr;
    const bool samePhase=whole(shift.x()*it->dpr) && whole(shift.y()*it->dpr)
        && whole(shift.x()*rasterDpr) && whole(shift.y()*rasterDpr);
    if (!it->box.contains(it->view.mapRect(needed)) || (!opt.pdfNavigation && !sameResolution)
        || (!opt.pdfNavigation && !opt.pdfDraft && !samePhase)) return false;
    p.save();
    const auto restore = qScopeGuard([&] { p.restore(); });
    p.setTransform(delta);
    const bool drawn = p.drawCachedLayer(it->key);
    if (drawn) ++d->gpuHits;
    return drawn;
}
static QHash<QString,QRectF> nativePageTransformBounds(const Node *n, const RenderOptions *transformOptions) {
    QHash<QString,QRectF> boundsById;
    if (transformOptions && transformOptions->doc
        && n == transformOptions->doc->root()
        && transformOptions->approximateTextures && !transformOptions->audit && !transformOptions->outline
        && !transformOptions->overprintPreview && !transformOptions->rootOverride && transformOptions->skipId.isEmpty()
        && !transformOptions->overrides && !transformOptions->mapPaint && !transformOptions->mapColor
        && !transformOptions->mapImage && !transformOptions->drawImage && !transformOptions->replaceNode
        && !transformOptions->paintPhaseNode && !transformOptions->stopAfter && !transformOptions->stopFlag
        && !transformOptions->tint.isValid()
        && transformOptions->drawingCache && transformOptions->drawingCache->supportsLocalChanges()
        && transformOptions->drawingCache->estimatedBytes(n) > 4*1024*1024
        && n->style.opacity == 1 && n->style.blend.isEmpty() && !n->style.hasStack()
        && n->style.effects.isEmpty() && n->style.fillEffects.isEmpty() && n->style.strokeEffects.isEmpty()
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_PAGE_PATCH")) {
        bool valid=false; const auto inverse=n->worldTransform().inverted(&valid);
        std::vector<const Node *> nodes{n};
        for (size_t i=0; valid && i<nodes.size(); ++i) {
            const auto *node=nodes[i];
            if (nodes.size()>200000) { valid=false; break; }
            if (node->isContainer()) {
                for (const auto &child : node->children) nodes.push_back(child.get());
            } else if (!transformOptions->drawingCache->eligible(node) || node->id.isEmpty() || !node->visible) {
                valid=false;
            }
        }
        // Reject unsupported pages before allocating per-leaf bounds. They
        // retain vector tiles and can revisit this path on every drag frame.
        for (const auto *node : nodes) {
            if (!valid) break;
            if (node->isContainer()) continue;
            const auto world=node->worldTransform()*inverse;
            const auto bounds=world.mapRect(SceneRenderer::visualLocalBounds(node));
            if (boundsById.contains(node->id) || !world.isAffine() || !bounds.isValid()
                || !std::isfinite(bounds.left()) || !std::isfinite(bounds.top())
                || !std::isfinite(bounds.right()) || !std::isfinite(bounds.bottom())) { valid=false; break; }
            boundsById.insert(node->id,bounds);
        }
        if (!valid) boundsById.clear();
    }
    return boundsById;
}
void PreviewCache::keepGpu(Painter &p, const Node *n, const PaintSurface &surface, const QRectF &box, const QString &context, const RenderOptions *transformOptions, qreal surfaceDpr, const QHash<QString,QRectF> *preparedTransforms, const QRectF *localBoundsOverride) {
    const auto slot = qMakePair(n, context);
    const auto existing = d->gpu.constFind(slot);
    if (existing == d->gpu.cend() && d->gpu.size() >= 16384) return;
    if (existing != d->gpu.cend()) p.dropCachedLayer(existing->key);
    static std::atomic<quint64> next{0x5044460000000000ULL};
    const quint64 key = ++next;
    p.cacheLayer(key, surface, box.topLeft());
    Data::GpuEntry entry{};
    entry.key = key; entry.view = n->transform * p.transform(); entry.box = box; entry.dpr = p.devicePixelRatio();
    entry.localBounds = localBoundsOverride ? *localBoundsOverride : SceneRenderer::visualLocalBounds(n);
    entry.context = context;
    entry.transformBounds = preparedTransforms ? *preparedTransforms
        : context == QLatin1String("svg") ? nativePageTransformBounds(n,transformOptions) : QHash<QString,QRectF>();
    entry.surfaceDpr = surfaceDpr;
    entry.brushGeneration = Brushes::cacheGeneration();
    entry.antialias = p.antialias();
    entry.smooth = p.smoothImages();
    entry.boundedScale = context.startsWith(QLatin1String("nav:")) || context.startsWith(QLatin1String("item:"));
    if (qEnvironmentVariableIsSet("OMAVECTOR_TRACE_PAGE_PATCH") && context==QLatin1String("svg")) qWarning()<<"PAGE-KEEP"<<entry.transformBounds.size()<<entry.view<<box<<bool(transformOptions)<< (transformOptions?transformOptions->liveGeneration:0);
    d->gpu.insert(slot, std::move(entry));
}
void PreviewCache::keepGpuItem(Painter &p, const Node *n, const PaintSurface &surface, const QRectF &box, const QString &context, const QTransform &view, const QRectF &localBounds) {
    const auto slot = qMakePair(n, context);
    const auto existing = d->gpu.constFind(slot);
    if (existing == d->gpu.cend() && d->gpu.size() >= 16384) return;
    if (existing != d->gpu.cend()) p.dropCachedLayer(existing->key);
    static std::atomic<quint64> next{0x5044460000000000ULL};
    const quint64 key = ++next;
    p.cacheLayer(key, surface, box.topLeft());
    Data::GpuEntry entry{};
    entry.key = key; entry.view = view; entry.box = box; entry.dpr = p.devicePixelRatio();
    entry.localBounds = localBounds; entry.context = context;
    entry.brushGeneration = Brushes::cacheGeneration();
    entry.antialias = p.antialias();
    entry.smooth = p.smoothImages();
    entry.boundedScale = true;
    d->gpu.insert(slot, std::move(entry));
}
quint64 PreviewCache::gpuPatches() const { return d->patches; }
static qreal navigationSurfaceDpr(const QRectF &box, qreal dpr) {
    // Retain some detail for the zoom frames between tiled redraws. Bound the
    // extra samples independently of viewport size; large layers keep their
    // existing resolution. Geometry and the cache's screen coordinates stay
    // unchanged, so this also works for panning and off-centre zoom gestures.
    const qreal pixels=qreal(box.width())*box.height()*dpr*dpr;
    return pixels>0 ? dpr*std::clamp(std::sqrt(7.*1024*1024/pixels),1.,1.5) : dpr;
}
// What refinement tiles may cost a frame, tessellation included.
static constexpr qint64 refineBudgetNs = 4000000;
void PreviewCache::refineGpu(Painter &p, const Node *n, const RenderOptions &opt, const QString &context,
                             const std::function<void(Painter &)> &paint, const std::function<bool(PaintSurface &)> &finish) {
    auto &r = d->refining;
    const auto stop = [&] { if (r && r->started) p.dropCachedLayer(r->partial); r.reset(); };
    auto changed = d->gpu.find(qMakePair(n,context));
    if (changed != d->gpu.end() && changed->transformDirty) {
        stop();
        const auto view=n->transform*p.transform();
        if (!p.hasGpuSurfaces() || opt.paintPhaseNode || view != changed->view
            || p.devicePixelRatio()!=changed->dpr || context!=QLatin1String("svg")
            || !opt.drawingCache || !opt.drawingCache->supportsLocalChanges()) {
            if(qEnvironmentVariableIsSet("OMAVECTOR_TRACE_PAGE_PATCH"))qWarning()<<"PAGE-REJECT"<<view<<changed->view<<p.devicePixelRatio()<<changed->dpr;
            d->gpu.erase(changed); return;
        }
        const auto base=*changed;
        const QSize pixels=SceneRenderer::layerPixels(base.box,base.surfaceDpr,1);
        // Snap the repair rectangle to the ORIGINAL retained surface's pixel
        // grid; its raster phase must be identical to the surrounding pixels.
        const QRectF region=QTransform::fromScale(base.surfaceDpr,base.surfaceDpr)
            .mapRect(base.view.mapRect(base.dirtyBounds).translated(-base.box.topLeft()));
        if (!std::isfinite(region.left()) || !std::isfinite(region.top())
            || !std::isfinite(region.right()) || !std::isfinite(region.bottom())) { d->gpu.erase(changed); return; }
        // Intersect in floating point before conversion, including for a finite
        // but extremely distant edit that cannot be represented by QRect.
        const QRect dirty=region.adjusted(-4,-4,4,4).intersected(QRectF(QPointF(),pixels))
            .toAlignedRect().intersected(QRect(QPoint(),pixels));
        if (!dirty.isEmpty()) {
            const QPointF at=base.box.topLeft()+QPointF(dirty.x()/base.surfaceDpr,dirty.y()/base.surfaceDpr);
            auto patch=p.makeSurface(dirty.size(),base.surfaceDpr);
            {
                auto painter=patch->painter();
                painter->setAntialias(p.antialias()); painter->setSmoothImages(p.smoothImages());
                painter->setTransform(p.transform()*QTransform::fromTranslate(-at.x(),-at.y()));
                paint(*painter);
            }
            if (!finish(*patch)) { d->gpu.erase(changed); return; }
            auto repaired=p.makeSurface(pixels,base.surfaceDpr);
            {
                auto painter=repaired->painter(); painter->setSmoothImages(false);
                painter->setTransform(QTransform::fromTranslate(-base.box.x(),-base.box.y()));
                painter->setBlend(QPainter::CompositionMode_Source);
                if (!painter->drawCachedLayer(base.key)) { if(qEnvironmentVariableIsSet("OMAVECTOR_TRACE_PAGE_PATCH"))qWarning()<<"PAGE-EVICTED"<<base.key; d->gpu.erase(changed); return; }
                painter->drawSurface(at,*patch);
            }
            // A detached scene may still share the base handle. Publish a new
            // immutable identity instead of changing pixels under its metadata.
            static std::atomic<quint64> nextPatch{0x5054430000000000ULL};
            const quint64 key=++nextPatch;
            p.cacheLayer(key,*repaired,base.box.topLeft()); changed->key=key; ++d->patches;
        }
        changed->transformDirty=false; changed->dirtyBounds={};
        changed->localBounds=SceneRenderer::visualLocalBounds(n);
        return;
    }
    const auto it = d->gpu.constFind(qMakePair(n, context));
    if (!opt.pdfNavigation || opt.paintPhaseNode || !p.hasGpuSurfaces() || it == d->gpu.cend()) { stop(); d->pace.invalidate(); return; }
    // A frame late against the shortest recent interval (the refresh) halves
    // the allowance; an on-time one adds a tile. Idle gaps between gestures
    // say nothing about cost.
    if (d->pace.isValid()) {
        const qreal ms = d->pace.nsecsElapsed() / 1e6;
        if (ms < 100) {
            d->period = std::max<qreal>(4, std::min(d->period * 1.01, ms));
            d->allowance = ms > d->period * 1.3 ? std::max(1, d->allowance / 2) : std::min(32, d->allowance + 1);
        }
    }
    d->pace.start();
    // The kept layer changed (or the screen did): what was assembled is stale.
    if (r && (r->slot != it.key() || r->base != it->key || !qFuzzyCompare(r->dpr, p.devicePixelRatio()))) stop();
    const auto view = n->transform * p.transform();
    if (!r) {
        const auto scale = [](const QTransform &t) { return std::max(std::hypot(t.m11(), t.m12()), std::hypot(t.m21(), t.m22())); };
        const qreal drift = scale(view) / scale(it->view), step = std::pow(2., .125);
        if (it->key == d->refusedBase || !qFuzzyCompare(it->dpr, p.devicePixelRatio())
            || !std::isfinite(drift) || (drift < step && drift > 1 / step)) return;
        const QRectF box = SceneRenderer::pixelAlignedBounds(view.mapRect(SceneRenderer::visualLocalBounds(n)).adjusted(-2, -2, 2, 2)
            .intersected(p.clipBounds().adjusted(-64, -64, 64, 64)), p.devicePixelRatio());
        // A kept layer is full resolution; a reduced one is never reused.
        if (box.isEmpty() || SceneRenderer::layerResolution(box, p.devicePixelRatio(), opt) < 1) return;
        static std::atomic<quint64> next{0x5052460000000000ULL};
        Data::Refinement fresh;
        fresh.slot = it.key(); fresh.base = it->key; fresh.partial = ++next;
        fresh.view = view; fresh.world = p.transform(); fresh.box = box; fresh.dpr = p.devicePixelRatio();
        // Only the SVG page cache elects to keep oversampled navigation
        // surfaces. Other component caches retain their exact pixel grid.
        fresh.surfaceDpr = context==QLatin1String("svg") ? navigationSurfaceDpr(box,fresh.dpr) : fresh.dpr;
        const QSize pixels = SceneRenderer::layerPixels(box, fresh.surfaceDpr, 1);
        const int tile = d->tile;
        for (int y = 0; y < pixels.height(); y += tile)
            for (int x = 0; x < pixels.width(); x += tile)
                fresh.tiles << QRect(x, y, std::min(tile, pixels.width() - x), std::min(tile, pixels.height() - y));
        r = std::move(fresh);
    }
    // Each frame copies what is done so far, adds tiles within that
    // allowance, and keeps the result again until every tile is drawn.
    int drawn = 0;
    auto layer = p.makeSurface(SceneRenderer::layerPixels(r->box, r->surfaceDpr, 1), r->surfaceDpr);
    {
        auto painter = layer->painter();
        painter->setAntialias(p.antialias()); painter->setSmoothImages(p.smoothImages());
        // An evicted partial layer cannot be completed; give this one up.
        if (r->started && !painter->drawCachedLayer(r->partial)) { d->refusedBase = r->base; r.reset(); return; }
        QElapsedTimer timer; timer.start();
        do {
            const QRectF tile(r->tiles.takeFirst());
            const qint64 before = timer.nsecsElapsed();
            painter->save();
            painter->setTransform(QTransform());
            painter->clipRect(QRectF(tile.x() / r->surfaceDpr, tile.y() / r->surfaceDpr, tile.width() / r->surfaceDpr, tile.height() / r->surfaceDpr));
            painter->setTransform(r->world * QTransform::fromTranslate(-r->box.x(), -r->box.y()));
            paint(*painter);
            painter->restore(); ++drawn;
            // A GPU backend tessellates at flush; count that against the cap.
            layer->prepareCommands();
            // One tile over the whole budget means dense artwork at this
            // scale: quarter what is left, so later frames can stay within it.
            const qint64 cost = timer.nsecsElapsed() - before;
            r->slowest = std::max(r->slowest, cost);
            if (cost > refineBudgetNs) {
                d->tile = std::max(192, std::min(d->tile, std::max(int(tile.width()), int(tile.height()))) / 2);
                QList<QRect> split;
                for (const QRect &t : std::as_const(r->tiles)) {
                    if (t.width() <= 192 && t.height() <= 192) { split << t; continue; }
                    const int w = (t.width() + 1) / 2, h = (t.height() + 1) / 2;
                    for (const QRect &q : {QRect(t.x(), t.y(), w, h), QRect(t.x() + w, t.y(), t.width() - w, h),
                                            QRect(t.x(), t.y() + h, w, t.height() - h), QRect(t.x() + w, t.y() + h, t.width() - w, t.height() - h)})
                        if (!q.isEmpty()) split << q;
                }
                r->tiles = std::move(split);
            }
        } while (!r->tiles.isEmpty() && drawn < d->allowance && timer.nsecsElapsed() < refineBudgetNs);
    }
    if (!r->tiles.isEmpty()) {
        p.cacheLayer(r->partial, *layer, QPointF());
        r->started = true;
        return;
    }
    if (r->started) p.dropCachedLayer(r->partial);
    // Doubling a tile's edge quadruples its cost, so grow only from a quarter.
    if (r->slowest < refineBudgetNs / 4) d->tile = std::min(768, d->tile * 2);
    const auto done = std::move(*r); r.reset();
    if (!finish(*layer)) { d->refusedBase = done.base; return; }
    static std::atomic<quint64> kept{0x5044470000000000ULL};
    const quint64 key = ++kept;
    p.cacheLayer(key, *layer, done.box.topLeft());
    Data::GpuEntry entry{key, done.view, done.box, done.dpr, SceneRenderer::visualLocalBounds(n), context};
    // Reuse checks the retained sample grid, which an SVG page oversamples.
    entry.surfaceDpr = done.surfaceDpr;
    d->gpu.insert(done.slot, std::move(entry));
    ++d->refinements;
}
quint64 PreviewCache::gpuRefinements() const { return d->refinements; }

bool PreviewCache::render(Painter &p, const Node *n, const RenderOptions &opt) {
    if (opt.paintPhaseNode) return false; // Render the exact phase, never a whole-path cached image.
    d->poll();
    const auto unavailable=[&] { if(d->asynchronous){d->failure=QStringLiteral("This artwork exceeds the interactive preview limits.");return true;}return false; };
    // Callbacks and instance overrides can change between visits to one node.
    // Keep those on the exact path instead of inventing a partial content key.
    if (!opt.approximateTextures || opt.mapPaint || opt.mapColor || opt.mapImage || opt.drawImage || opt.overrides || opt.tint.isValid()
        || opt.stopAfter || !p.transform().isAffine()) return unavailable();
    bool invertible = false;
    const auto inverse = p.transform().inverted(&invertible);
    if (!invertible) return unavailable();
    const QRectF bounds = n->transform.mapRect(componentBounds(n, opt));
    const QRectF viewport = inverse.mapRect(QRectF(QPointF(), p.deviceSize()));
    const QRectF needed = bounds.intersected(viewport);
    if (needed.isEmpty()) return true;
    // Rasterize in the parent's coordinates, independently of viewport pan.
    // The quarter-octave ladder also avoids rebuilding for tiny zoom changes.
    const auto world = p.transform();
    qreal scale = p.devicePixelRatio() * std::max(std::hypot(world.m11(), world.m12()), std::hypot(world.m21(), world.m22()));
    if (!std::isfinite(scale) || scale <= 0) return unavailable();
    if (!opt.overprintPreview) scale = std::pow(2., std::ceil(std::log2(scale) * 4) / 4);
    if (opt.pdfDraft) {
        constexpr qreal draftPixels = 128 * 1024;
        const qreal area = needed.width() * needed.height();
        scale = std::min(scale, std::sqrt(draftPixels / area));
    }
    // Ink proofing must retain fine colour boundaries on a large display. The ordinary
    // navigation preview is deliberately smaller; applying that cap to a
    // settled proof smears ink values across otherwise flat artwork.
    const qreal previewPixels = (opt.overprintPreview ? 8 : 1) * 1024 * 1024;
    if(d->asynchronous && needed.width()*needed.height()*scale*scale > previewPixels)
        scale=std::min(scale,std::sqrt(previewPixels/(needed.width()*needed.height())));
    const QString key = QString::number(quintptr(n)) + ':' + QString::number(quintptr(opt.doc)) + ':' +
        QString::number(opt.overprintPreview * 4 + opt.colorData * 2 + opt.cmykOutput) + ':' + opt.skipId;
    auto *entry = d->images.object(key);
    if (entry && entry->draft == opt.pdfDraft && entry->bounds.contains(needed)
        && (opt.pdfNavigation || qFuzzyCompare(entry->scale, scale))) {
        ++d->hits;
    } else {
        // Retain the whole object when it fits. At high zoom retain the visible
        // area plus a gutter; newly exposed artwork must be rendered, never
        // left blank. Bound both stored images and the temporary allocation.
        const qreal maxPixels = (d->asynchronous && !opt.overprintPreview ? 2 : 8) * 1024 * 1024;
        QRectF region = bounds;
        if (region.width() * scale * region.height() * scale > maxPixels)
            region = needed.intersected(viewport).adjusted(-64 / scale, -64 / scale, 64 / scale, 64 / scale).intersected(bounds);
        region = region.adjusted(-4 / scale, -4 / scale, 4 / scale, 4 / scale);
        const auto pixelBounds = QTransform::fromScale(scale, scale).mapRect(region);
        if (!std::isfinite(pixelBounds.x()) || !std::isfinite(pixelBounds.y())
            || std::abs(pixelBounds.x()) > 1e9 || std::abs(pixelBounds.y()) > 1e9
            || pixelBounds.width() > 16384 || pixelBounds.height() > 16384) return unavailable();
        const QRect raster = pixelBounds.toAlignedRect();
        if (raster.isEmpty() || qint64(raster.width()) * raster.height() > maxPixels + 512 * 1024) return unavailable();
        if (d->asynchronous && opt.doc) {
            if (!d->failure.isEmpty()) return true;
            if (!d->work && !d->retiring) {
                try {
                    auto job = std::make_shared<Data::Work>(); job->key = key;
                    job->result.bounds = QRectF(raster.x()/scale,raster.y()/scale,raster.width()/scale,raster.height()/scale);
                    job->result.scale=scale; job->result.draft=opt.pdfDraft; job->raster=raster;
                    job->antialias=p.antialias(); job->smooth=p.smoothImages(); job->options=opt;
                    auto &safe=job->options; safe.pdfPreview=nullptr; safe.boundsCache=nullptr; safe.drawingCache=nullptr; safe.audit=nullptr;
                    safe.doc=nullptr; safe.clips=nullptr; safe.patterns=nullptr; safe.rootOverride=nullptr;
                    safe.pdfTransformRoots=nullptr; safe.liveMoving=nullptr; safe.liveGeneration=0;
                    safe.stopFlag=nullptr; safe.approximateTextures=false;
                    job->snapshot=std::make_unique<Data::Snapshot>(n,opt); d->work=std::move(job);
                } catch(const std::exception &e) { d->failure=QString::fromUtf8(e.what()); }
            }
            if (d->work && !d->work->started) {
                try { if(d->work->snapshot->advance())d->start(); }
                catch(const std::exception &e) { d->failure=QString::fromUtf8(e.what()); d->cancelWork(); }
            }
            // During navigation retain any available region while the new
            // immutable snapshot is prepared. Never do reference composition
            // on the interactive thread just because a job is still pending.
            if(entry) { p.save(); if(!n->style.blend.isEmpty())p.setBlend(SceneRenderer::blendMode(n->style.blend));
                p.drawImage(entry->bounds,entry->image); p.restore(); }
            return true;
        }
        QImage image(raster.size(), OmaColor::PaintFormat);
        if (image.isNull()) return unavailable();
        image.fill(Qt::transparent);
        auto painter = SceneRenderer::makePainter(image, SceneRenderer::Engine::Qt);
        painter->setAntialias(p.antialias());
        painter->setSmoothImages(p.smoothImages());
        painter->setTransform(QTransform::fromScale(scale, scale) * QTransform::fromTranslate(-raster.x(), -raster.y()));
        RenderOptions exact = opt;
        exact.pdfPreview = nullptr;
        if (!PdfBlend::render(*painter, n, exact)) return unavailable();
        painter.reset();
        auto fresh = std::make_unique<Data::Entry>();
        fresh->bounds = QRectF(raster.x() / scale, raster.y() / scale, raster.width() / scale, raster.height() / scale);
        fresh->image = std::move(image); fresh->scale = scale; fresh->draft = opt.pdfDraft;
        const int cost = int(fresh->image.sizeInBytes());
        entry = fresh.get();
        d->images.remove(key);
        if (!d->images.insert(key, fresh.release(), cost)) return unavailable();
        ++d->renders;
    }
    p.save();
    p.setSmoothImages(true);
    if (!n->style.blend.isEmpty()) p.setBlend(SceneRenderer::blendMode(n->style.blend));
    p.drawImage(entry->bounds, entry->image);
    p.restore();
    return true;
}

bool render(Painter &p, const Node *n, const RenderOptions &opt) {
    if (opt.outline) return false;
    if (opt.pdfRendering) return gpuNestedGroup(p, n, opt) || gpuKnockoutGroup(p, n, opt) || gpuMovingGroup(p, n, opt);
    const auto savedPageBlend=p.pageBlend;
    const auto restorePageBlend=qScopeGuard([&]{p.pageBlend=savedPageBlend;});
    if(n->extraAttrs.value("omavector:pdf-page")=="1" || n==svgRoot)p.pageBlend=pageBlend(n,opt);
    const bool pdf = n==svgRoot || n->extraAttrs.contains("omavector:pdf-group") || n->extraAttrs.contains("omavector:pdf-context");
    if (!pdf && !opt.overprintPreview)
        return false;
    if (pdf && gpuGroup(p, n, opt)) return true;
    if (opt.audit && (pdf || (opt.overprintPreview && inkAware(n, opt.doc))))
        opt.audit->cpu(opt.overprintPreview ? QStringLiteral("CPU overprint/ink proof composition") : QStringLiteral("CPU PDF reference composition (cached or background preview)"), n);
    if (opt.pdfPreview && (pdf || (opt.overprintPreview && inkAware(n, opt.doc))) && opt.pdfPreview->render(p, n, opt))
        return true;
    if (opt.overprintPreview && inkAware(n, opt.doc)) {
        int spots = 0;
        if (opt.doc)
            for (const auto &ink : opt.doc->globalColors)
                if (ink.spot)
                    ++spots;
        return spots <= 4 ? renderComponents<8>(p, n, opt) : renderComponents<64>(p, n, opt);
    }
    return pdf ? renderComponents<4>(p, n, opt) : false;
}
namespace {
SvgComposition svgCompositionFor(const Node *root, const RenderOptions &opt) {
    EligibilityVisit retainedBudget;
    QSet<const Node *> visited;
    std::function<bool(const Node *, int)> retained = [&](const Node *n, int depth) {
        EligibilityVisit visit;
        // Reference composition retains its own work limits. An exhausted
        // eligibility scan must not silently select a less faithful path.
        if (!visit.ok || depth > 128) return true;
        if (visited.contains(n)) return false;
        visited.insert(n);
        // A native gradient fill or stroke carries precise colour components.
        // Keep its opacity and ramp in the component compositor even when the
        // standard sRGB page has been promoted to the document root.
        if (n->style.stroke.paint.isGradient() && !n->style.stroke.paint.pdfSource.isEmpty()) return true;
        if (n->style.fill.isGradient() && !n->style.fill.pdfSource.isEmpty()) return true;
        if (n != root && (n->extraAttrs.contains("omavector:pdf-group") || n->extraAttrs.contains("omavector:pdf-context"))) return true;
        if (n->type == NodeType::Use && opt.doc) {
            const auto *target = opt.doc->useTarget(n);
            // Native EPS can promote its RGB page to an ordinary SVG root.
            // Its symbol marker still identifies Illustrator's non-isolated
            // definition container; ordinary SVG symbols keep their isolation.
            if (nativeSymbolTarget(target) &&
                (!target->style.blend.isEmpty() || !normalChildren(target, opt))) return true;
            if (target && retained(target, depth + 1)) return true;
        }
        for (const auto &child : n->children) if (retained(child.get(), depth + 1)) return true;
        return false;
    };
    if (retained(root, 0)) return SvgComposition::Retained;
    return opt.doc && SceneRenderer::hasSvgLinearComposition(*opt.doc)
        ? SvgComposition::MixedLinear : SvgComposition::Native;
}
}
SvgComposition PreviewCache::svgComposition(const Node *root, const RenderOptions &opt) {
    if (!root->document() || root->document()!=opt.doc) return svgCompositionFor(root,opt);
    const auto found=d->svgComposition.constFind(root);
    if(found!=d->svgComposition.cend())return *found;
    const auto result=svgCompositionFor(root,opt);
    if(d->svgComposition.size()<200000)d->svgComposition.insert(root,result);
    return result;
}
bool renderSvg(Painter &p, const Node *root, const RenderOptions &options) {
    QScopedValueRollback<const Node *> context(svgRoot, root);
    auto opt = options;
    if (opt.overprintPreview && !inkAware(root, opt.doc)) opt.overprintPreview = false;
    if (opt.outline || opt.colorData || opt.pdfRendering || opt.overprintPreview) return render(p, root, opt);
    // SVG colours already are encoded RGB components. Use the ordinary
    // renderer for the complete page, including native brushes and reusable
    // pattern tiles, then convert the completed surface to the canvas space.
    // Imported PDF subgroups still need their retained component compositor.
    const auto composition=opt.pdfPreview ? opt.pdfPreview->svgComposition(root,opt) : svgCompositionFor(root,opt);
    if (composition==SvgComposition::Retained) return render(p,root,opt);
    if (composition==SvgComposition::MixedLinear) {
        // A child can choose a different compositing space from the SVG root.
        // Keep the actual page backdrop available at every operation; a single
        // transparent page layer would apply the root's space to all children.
        auto direct=opt; direct.pdfRendering=true; direct.svgRendering=false;
        direct.colorData=false; direct.sourceGroups=false; direct.drawingCache=nullptr;
        SceneRenderer::renderNode(p,root,direct);
        if (p.hasGpuSurfaces() && opt.pdfPreview) opt.pdfPreview->recordGpuGroup();
        return true;
    }
    const auto savedPage = p.pageBlend;
    const auto restore = qScopeGuard([&] { p.pageBlend = savedPage; });
    p.pageBlend = pageBlend(root, opt);
    const bool retainSource = p.pageBlend.active();
    p.pageBlend.sourceComponents = retainSource;
    const bool cpuCacheCandidate = !p.hasGpuSurfaces() && opt.pdfPreview && opt.approximateTextures && !opt.pdfDraft
        && !opt.audit && !opt.rootOverride && opt.skipId.isEmpty() && !opt.liveGeneration
        && (!opt.liveMoving || opt.liveMoving->isEmpty()) && !opt.mapPaint && !opt.mapColor
        && !opt.mapImage && !opt.drawImage && !opt.replaceNode && !opt.overrides && !opt.tint.isValid()
        && !opt.stopAfter && !opt.stopFlag && !opt.paintPhaseNode && !opt.sourceGroups
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_CPU_PAGE_CACHE")
        && !qEnvironmentVariableIsSet("OMAVECTOR_NO_VECTOR_CACHE");
    const auto paintPage = [&](Painter &painter, SceneRenderer::DrawingCache *recordings) {
        auto source = opt; source.colorData = true; source.pdfRendering = true; source.svgRendering = true;
        source.pdfComponentSpace = "rgb:0"; source.drawingCache = recordings;
        SceneRenderer::renderNode(painter,root,source);
    };
    const QString linear = opt.doc ? OmaColor::linearSpace(opt.doc->colorProfile) : QStringLiteral("Linear sRGB");
    const auto convertPage = [&](PaintSurface &layer) {
        return retainSource || layer.mapRgb(gpuColorTable(gpuColors(opt),"rgb","linear:"+linear,1,true),65);
    };
    // Small solid-vector pages can replay at the current view on every zoom
    // frame. Keep their oversampling, but never stretch an earlier page image.
    // The imported SVG root has PDF page metadata, so inspect its simple
    // appearance and recordable children rather than root recording eligibility.
    const bool exactPage = opt.pdfPreview && opt.drawingCache
        && root->isContainer() && root->transform.isAffine() && root->clipRef.isEmpty() && root->maskRef.isEmpty()
        && root->style.opacity == 1 && root->style.blend.isEmpty() && !root->style.hasStack()
        && opt.drawingCache->estimatedBytes(root) <= 4*1024*1024
        && std::all_of(root->children.begin(), root->children.end(), [&](const auto &child) {
            return opt.drawingCache->eligible(child.get());
        });
    // Small solid-vector pages are inexpensive to repaint, and their thin
    // edges lose coverage when an existing image is shifted fractionally.
    // Preserve the same exact-page exception used by the GPU path.
    const bool cpuCache = cpuCacheCandidate && !exactPage;
    if (cpuCache && opt.pdfPreview->drawCpuLayer(p, root, opt, "svg")) return true;
    if (p.hasGpuSurfaces() && opt.pdfPreview) {
        // A refinement tile replays recorded vectors clipped to the tile.
        // Vector tiles would rasterize whole picture tiles at a scale nothing
        // else uses, costing one tile many frames' budget.
        if (!exactPage) opt.pdfPreview->refineGpu(p,root,opt,"svg",[&](Painter &painter) {
            painter.vectorTiles = false; paintPage(painter,opt.drawingCache); },convertPage);
        auto cached = opt;
        if (exactPage) cached.pdfNavigation = false;
        if (opt.pdfPreview->drawGpu(p, root, cached, "svg")) return true;
    }
    const QRectF box = SceneRenderer::pixelAlignedBounds((root->transform * p.transform()).mapRect(SceneRenderer::visualLocalBounds(root))
        .adjusted(-2,-2,2,2).intersected(p.clipBounds().adjusted(-64,-64,64,64)), p.devicePixelRatio());
    if (box.isEmpty()) return true;
    const qreal dpr = p.hasGpuSurfaces() && opt.pdfPreview && opt.approximateTextures
        ? navigationSurfaceDpr(box,p.devicePixelRatio()) : p.devicePixelRatio();
    const qreal factor = SceneRenderer::layerResolution(box,dpr,opt);
    // Use the same whole-page proof for choosing the initial rendering path
    // and retaining its transform bounds. A single unsupported/hidden leaf
    // must keep the vector-tile fallback, not lose all cache reuse.
    const auto repairBounds = p.hasGpuSurfaces() && opt.pdfPreview && opt.liveGeneration
        ? nativePageTransformBounds(root,&opt) : QHash<QString,QRectF>();
    auto layer = p.makeSurface(SceneRenderer::layerPixels(box,dpr,factor),dpr);
    {
        auto painter = layer->painter();
        painter->setAntialias(p.antialias()); painter->setSmoothImages(p.smoothImages());
        painter->setTransform(p.transform() * QTransform::fromTranslate(-box.x(),-box.y()) * QTransform::fromScale(factor,factor));
        // A verified simple leaf gesture can retain this fresh page even if
        // a view change invalidated its predecessor. Render vectors once at
        // this view; building tiles as well duplicates the first-frame work.
        bool repairGesture = !repairBounds.isEmpty() && opt.doc && opt.pdfTransformRoots
            && !opt.pdfTransformRoots->isEmpty() && opt.pdfTransformRoots->size() <= 64
            && opt.drawingCache && opt.drawingCache->supportsLocalChanges()
            && !qEnvironmentVariableIsSet("OMAVECTOR_NO_PAGE_PATCH");
        if (repairGesture) {
            const auto moving = opt.doc->findMany(*opt.pdfTransformRoots);
            repairGesture = moving.size() == size_t(opt.pdfTransformRoots->size())
                && std::all_of(moving.cbegin(), moving.cend(), [&](const Node *node) {
                    return node->children.empty() && opt.drawingCache->eligible(node);
                });
        }
        if (!exactPage && p.hasGpuSurfaces() && opt.pdfPreview
            && ((!opt.liveMoving || opt.liveMoving->isEmpty()) || repairGesture))
            painter->vectorTiles=false;
        paintPage(*painter,opt.drawingCache);
    }
    if (const QImage *pixels = layer->rasterImage(); pixels && !retainSource) {
        const QImage converted = OmaColor::toPaintFormat(OmaColor::convert(*pixels,"sRGB",linear));
        auto painter = layer->painter(); painter->setBlend(QPainter::CompositionMode_Source);
        painter->drawImage(QPointF(),converted);
    } else if (!convertPage(*layer))
        throw std::runtime_error("Cannot convert SVG source colours to the canvas space.");
    if (p.hasGpuSurfaces() && factor>=1 && opt.pdfPreview)
        opt.pdfPreview->keepGpu(p,root,*layer,box,"svg",&opt,dpr,opt.liveGeneration ? &repairBounds : nullptr);
    if (cpuCache && factor>=1)
        if (const auto *image = layer->rasterImage()) opt.pdfPreview->keepCpuLayer(p,root,*image,box,"svg");
    p.save(); SceneRenderer::compositeLayer(p,box,factor,*layer); p.restore();
    if (p.hasGpuSurfaces() && opt.pdfPreview) opt.pdfPreview->recordGpuGroup();
    return true;
}
} // namespace PdfBlend
