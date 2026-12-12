#pragma once
#include "document.h"
#include "svgfilters.h"
#include "effects.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <cmath>

// A PDF form's BBox is a hard form boundary, not an ordinary content clip.
// Retain its placement only while the corresponding editable clip agrees.
namespace PdfMaskForm {
struct Boundary {
    const Node *node=nullptr;
    QRectF box;
    QTransform matrix;
    explicit operator bool() const { return node; }
};
inline Boundary boundary(const Document &doc,const ClipDef &mask) {
    Boundary result;
    const auto encoded=mask.extraAttrs.value("omavector:pdf-mask");
    if(encoded.size()>8192 || !mask.content || mask.content->childCount()!=1)return result;
    const auto context=QJsonDocument::fromJson(QByteArray::fromBase64(encoded.toLatin1())).object();
    const auto metadata=context.value("form").toObject();
    const auto box=metadata.value("bbox").toArray(),matrix=metadata.value("matrix").toArray();
    if(metadata.value("v").toDouble(-1)!=1 || box.size()!=4 || matrix.size()!=6)return result;
    const auto finite=[](const QJsonArray &a){for(const auto &v:a)if(!v.isDouble()||!std::isfinite(v.toDouble())||std::abs(v.toDouble())>1e9)return false;return true;};
    if(!finite(box)||!finite(matrix))return result;
    const QRectF bounds(box[0].toDouble(),box[1].toDouble(),box[2].toDouble()-box[0].toDouble(),box[3].toDouble()-box[1].toDouble());
    const QTransform transform(matrix[0].toDouble(),matrix[1].toDouble(),matrix[2].toDouble(),matrix[3].toDouble(),matrix[4].toDouble(),matrix[5].toDouble());
    if(!bounds.isValid()||!transform.isInvertible())return result;
    const auto *node=mask.content->child(0);
    // The alternative form body bypasses precisely this neutral wrapper.
    // Any edited state must remain on the ordinary renderer path.
    if(node->type!=NodeType::Group||node->isCompound()||!node->visible||node->style.opacity!=1
        ||!node->style.blend.isEmpty()||!node->maskRef.isEmpty()||node->brush.isValid()||!node->overrides.isEmpty()
        ||!node->style.extras.isEmpty()||!node->style.effects.isEmpty()||!node->style.fillEffects.isEmpty()||!node->style.strokeEffects.isEmpty()
        ||SvgFilters::forNode(node).active()||node->extraAttrs.contains("omavector:pdf-context")||node->extraAttrs.value("isolation")!="isolate")return result;
    const auto group=metadata.value("group").toString();
    if(group.isEmpty()||group.size()>4096||group!=node->extraAttrs.value("omavector:pdf-group"))return result;
    const auto flags=QJsonDocument::fromJson(QByteArray::fromBase64(group.toLatin1())).object();
    if(flags.value("v").toDouble(-1)!=1||!flags.value("isolated").toBool()||flags.value("knockout").toBool()
        ||flags.value("space").toString()!=context.value("space").toString())return result;
    if(node->extraAttrs.value("omavector:pdf-mask-boundary")!="1"||node->clipRef.isEmpty())return result;
    const auto clip=doc.clips.constFind(node->clipRef);if(clip==doc.clips.cend()||clip->isMask||clip->objectBounds||!clip->content)return result;
    QPainterPath rect;rect.addRect(bounds);const auto expected=transform.map(rect),actual=clip->unitedPath();
    if(expected.elementCount()!=actual.elementCount())return result;
    for(int i=0;i<actual.elementCount();++i){const auto a=actual.elementAt(i),b=expected.elementAt(i);if(a.type!=b.type||std::abs(a.x-b.x)>1e-8||std::abs(a.y-b.y)>1e-8)return result;}
    result.node=node;result.box=bounds;result.matrix=transform*node->transform;return result;
}
}
