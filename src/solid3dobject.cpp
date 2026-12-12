#include "backend.h"
#include "color/colorpipeline.h"
#include "core/effects.h"
#include "core/geometry.h"
#include "core/renderer.h"
#include "core/solid3d.h"
#include "core/svgio.h"
#include "macrorecorder.h"
#include <QBuffer>
#include <QJsonDocument>
#include <QJsonObject>

namespace {
const QString sourceKey = QStringLiteral("omavector:solid3d-source"), sourceId = QStringLiteral("omavector:solid3d-id"),
              settingsKey = QStringLiteral("omavector:solid3d-settings"), mapSymbolKey = QStringLiteral("omavector:solid3d-map");
QMap<QString, qreal> parameters(const NodeProps &node, bool *ok) {
    const QString json = node.extraAttrs.value(settingsKey);
    *ok = false;
    if (json.size() > 8192)
        return {};
    const auto object = QJsonDocument::fromJson(json.toUtf8()).object();
    QMap<QString, qreal> out;
    for (auto i = object.begin(); i != object.end(); ++i) {
        if (!i.value().isDouble())
            return {};
        out[i.key()] = i.value().toDouble();
    }
    Solid3D::Settings::fromParameters(out, ok);
    return out;
}
Node *source(const NodeProps &node, Document &doc, QString *error) {
    const QString payload = node.extraAttrs.value(sourceKey);
    if (payload.isEmpty() || payload.size() > 4 * 1024 * 1024) {
        if (error)
            *error = QStringLiteral("Invalid 3D source size.");
        return nullptr;
    }
    const auto decoded = QByteArray::fromBase64Encoding(payload.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded || !doc.fromSvg(decoded.decoded, error))
        return nullptr;
    Node *n = doc.find(node.extraAttrs.value(sourceId));
    if (!n || n->isContainer() || n->isUse() || n->type == NodeType::Image || n->type == NodeType::Unknown ||
        !n->extraAttrs.value(sourceKey).isEmpty()) {
        if (error)
            *error = QStringLiteral("The 3D source must be an individual vector object.");
        return nullptr;
    }
    return n;
}
QImage rasterizeMapSymbol(const Document *hostDoc, const QString &symId) {
    if (!hostDoc || symId.isEmpty()) return QImage();
    const SymbolDef *def = hostDoc->symbolFor(symId);
    if (!def || !def->content) return QImage();
    const QRectF b = def->bounds();
    if (!b.isValid() || b.width() < 0.5 || b.height() < 0.5) return QImage();
    QImage out(384, 384, QImage::Format_ARGB32_Premultiplied);
    out.fill(Qt::transparent);
    QPainter qp(&out);
    qp.setRenderHint(QPainter::Antialiasing, true);
    const qreal sc = std::min(360.0 / b.width(), 360.0 / b.height());
    qp.translate(192.0 - b.center().x() * sc, 192.0 - b.center().y() * sc);
    qp.scale(sc, sc);
    RenderOptions ro;
    ro.doc = hostDoc;
    ro.clips = &hostDoc->clips;
    ro.patterns = &hostDoc->patterns;
    ro.drawArtboards = false;
    ro.checkerboard = false;
    ro.colorData = true;
    for (const auto &c : def->content->children) SceneRenderer::renderNode(qp, c.get(), ro);
    return out;
}
bool updateImage(NodeProps &node, const Solid3D::Settings &settings, QString *error, const Document *hostDoc = nullptr) {
    Document doc;
    Node *n = source(node, doc, error);
    if (!n)
        return false;
    QPainterPath path = n->paintPath();
    const auto &stroke = n->style.stroke;
    if (stroke.paint.kind != Paint::None && stroke.width > 0) {
        const auto outline = Geometry::strokeOutline(path, stroke);
        path = n->style.fill.kind == Paint::None ? outline : path.united(outline);
    }
    const Paint &paint = n->style.fill.kind == Paint::None ? stroke.paint : n->style.fill;
    QColor color = OmaColor::linearColor(paint.inkColor(), doc.colorProfile);
    color.setAlphaF(paint.opacity);
    const QImage mapArt = rasterizeMapSymbol(hostDoc, node.extraAttrs.value(mapSymbolKey));
    const auto rendered = Solid3D::render(path, color, settings, 1024, mapArt);
    if (!rendered.error.isEmpty()) {
        if (error)
            *error = rendered.error;
        return false;
    }
    const QImage portable = OmaColor::output(rendered.image, OmaColor::linearSpace(doc.colorProfile), doc.colorProfile)
                                .convertToFormat(QImage::Format_RGBA64);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    if (!portable.save(&buffer, "PNG")) {
        if (error)
            *error = QStringLiteral("Cannot encode the 3D preview.");
        return false;
    }
    node.href = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(bytes.toBase64());
    node.rect = rendered.bounds;
    node.aspect = QStringLiteral("none");
    QJsonObject object;
    const auto values = settings.parameters();
    for (auto i = values.cbegin(); i != values.cend(); ++i)
        object[i.key()] = i.value();
    node.extraAttrs[settingsKey] = QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
    return true;
}
} // namespace
bool Backend::selectionHasSolid3D() const {
    const auto nodes = selectedNodes();
    return nodes.size() == 1 && nodes.front()->type == NodeType::Image &&
           !nodes.front()->extraAttrs.value(sourceKey).isEmpty();
}
bool Backend::canMakeSolid3D() const {
    const auto nodes = selectedNodes();
    if (nodes.size() != 1 || partNode())
        return false;
    const Node *n = nodes.front();
    if (n->effectivelyLocked() || !n->effectivelyVisible())
        return false;
    if (selectionHasSolid3D())
        return true;
    if (n->isContainer() || n->isUse() || n->type == NodeType::Image || n->type == NodeType::Unknown ||
        n->isLivePaintFace() || n->livePaintSource > 0 || !n->maskRef.isEmpty() || !n->clipRef.isEmpty() ||
        n->brush.isValid() || !n->style.extras.isEmpty() || n->style.hasItemEffects())
        return false;
    for (const auto &e : n->style.effects)
        if (e.enabled && !Effects::isPath(e.type))
            return false;
    if (n->type == NodeType::Text && (!n->text.linkNext.isEmpty() || !n->text.linkPrev.isEmpty()))
        return false;
    const Paint &p = n->style.fill.kind == Paint::None ? n->style.stroke.paint : n->style.fill;
    return p.kind == Paint::Color && !n->localPath().isEmpty() && n->localPath().elementCount() <= 8192;
}
QVariantMap Backend::solid3DSettings() const {
    bool ok = false;
    QMap<QString, qreal> values;
    if (selectionHasSolid3D())
        values = parameters(selectedNodes().front()->props(), &ok);
    if (!ok)
        values = Solid3D::Settings().parameters();
    QVariantMap out;
    for (auto i = values.cbegin(); i != values.cend(); ++i)
        out[i.key()] = i.value();
    return out;
}
void Backend::makeSolid3D(int mode) {
    CommandScope record(this, QStringLiteral("makeSolid3D"), {mode});
    if (!canMakeSolid3D() || mode < 0 || mode > 2) {
        setStatus(tr("Select one vector object with a solid fill or stroke for 3D. Convert groups, compounds or "
                     "complex appearances to paths first."));
        return;
    }
    if (selectionHasSolid3D()) {
        setSolid3DSetting(QStringLiteral("mode"), mode);
        return;
    }
    Node *n = selectedNodes().front();
    const NodeProps before = n->props();
    NodeProps after = before;
    const QString svg = SvgIo::writeFragment({n}, m_doc);
    if (svg.toUtf8().size() > 3 * 1024 * 1024) {
        setStatus(tr("This 3D source is too large. Simplify its artwork first."));
        return;
    }
    after.extraAttrs[sourceKey] = QString::fromLatin1(svg.toUtf8().toBase64());
    after.extraAttrs[sourceId] = n->id;
    after.type = NodeType::Image;
    after.style = Style();
    after.style.fill = Paint::none();
    after.style.stroke.paint = Paint::none();
    after.style.opacity = before.style.opacity;
    after.style.blend = before.style.blend;
    after.path = PathData();
    after.text = TextData();
    after.rx = after.ry = 0;
    Solid3D::Settings settings;
    settings.mode = mode;
    settings.depth = std::clamp<qreal>(std::max(n->localBounds().width(), n->localBounds().height()) * .25, 1, 10000);
    QString error;
    if (!updateImage(after, settings, &error)) {
        setStatus(error);
        return;
    }
    commitProps(n->id, before, after, tr("Create 3D Object"));
    setTool(QStringLiteral("select"));
    setStatus(tr("3D keeps its vector source. Edit the material, lighting and rotation; Release restores the vector, "
                 "Expand keeps the rendered image."));
}
void Backend::setSolid3DSetting(const QString &key, qreal value) {
    CommandScope record(this, QStringLiteral("setSolid3DSetting"), {key, value});
    if (!selectionHasSolid3D() || !canMakeSolid3D() || !std::isfinite(value) || key == QLatin1String("version"))
        return;
    Node *n = selectedNodes().front();
    const NodeProps before = n->props();
    bool ok = false;
    auto values = parameters(before, &ok);
    if (!ok || !values.contains(key) || values.value(key) == value)
        return;
    values[key] = value;
    auto settings = Solid3D::Settings::fromParameters(values, &ok);
    if (!ok)
        return;
    NodeProps after = before;
    QString error;
    if (!updateImage(after, settings, &error, m_doc)) {
        setStatus(error);
        return;
    }
    commitProps(n->id, before, after, tr("3D Settings"));
}
void Backend::setSolid3DMaterial(int preset) {
    CommandScope record(this, QStringLiteral("setSolid3DMaterial"), {preset});
    if (!selectionHasSolid3D() || !canMakeSolid3D() || preset < 0 || preset > 3)
        return;
    Node *n = selectedNodes().front();
    const NodeProps before = n->props();
    bool ok = false;
    auto settings = Solid3D::Settings::fromParameters(parameters(before, &ok), &ok);
    if (!ok)
        return;
    settings.roughness = preset == 0 ? .9 : preset == 1 ? .25 : preset == 2 ? .2 : .65;
    settings.metallic = preset == 2 ? 1 : 0;
    settings.texture = preset == 3 ? 1 : 0;
    NodeProps after = before;
    QString error;
    if (!updateImage(after, settings, &error, m_doc)) {
        setStatus(error);
        return;
    }
    commitProps(n->id, before, after, tr("3D Material"));
}
QString Backend::selectionSolid3DMapSymbol() const {
    if (!selectionHasSolid3D()) return QString();
    return selectedNodes().front()->extraAttrs.value(mapSymbolKey);
}
void Backend::setSolid3DMapSymbol(const QString &symbolId) {
    if (!selectionHasSolid3D() || !canMakeSolid3D()) return;
    Node *n = selectedNodes().front();
    const NodeProps before = n->props();
    bool ok = false;
    auto settings = Solid3D::Settings::fromParameters(parameters(before, &ok), &ok);
    if (!ok) return;
    NodeProps after = before;
    if (symbolId.trimmed().isEmpty()) after.extraAttrs.remove(mapSymbolKey);
    else after.extraAttrs[mapSymbolKey] = symbolId.trimmed();
    QString error;
    if (!updateImage(after, settings, &error, m_doc)) { setStatus(error); return; }
    commitProps(n->id, before, after, tr("3D Map Art"));
}
void Backend::setSolid3DLightingPreset(int preset) {
    if (!selectionHasSolid3D() || !canMakeSolid3D() || preset < 0 || preset > 2) return;
    Node *n = selectedNodes().front();
    const NodeProps before = n->props();
    bool ok = false;
    auto settings = Solid3D::Settings::fromParameters(parameters(before, &ok), &ok);
    if (!ok) return;
    if (preset == 0) { settings.lightAzimuth = -35; settings.lightElevation = 50; settings.intensity = 1.1; settings.ambient = 0.35; }
    else if (preset == 1) { settings.lightAzimuth = 65; settings.lightElevation = 22; settings.intensity = 1.6; settings.ambient = 0.12; }
    else { settings.lightAzimuth = 0; settings.lightElevation = 80; settings.intensity = 0.9; settings.ambient = 0.45; }
    NodeProps after = before;
    QString error;
    if (!updateImage(after, settings, &error, m_doc)) { setStatus(error); return; }
    commitProps(n->id, before, after, tr("3D Lighting Preset"));
}
void Backend::setSolid3DExtraMaterial(int preset) {
    if (!selectionHasSolid3D() || !canMakeSolid3D() || preset < 0 || preset > 1) return;
    Node *n = selectedNodes().front();
    const NodeProps before = n->props();
    bool ok = false;
    auto settings = Solid3D::Settings::fromParameters(parameters(before, &ok), &ok);
    if (!ok) return;
    if (preset == 0) { settings.roughness = 0.08; settings.metallic = 0.15; settings.texture = 0; }
    else { settings.roughness = 0.32; settings.metallic = 0.92; settings.texture = 2; }
    NodeProps after = before;
    QString error;
    if (!updateImage(after, settings, &error, m_doc)) { setStatus(error); return; }
    commitProps(n->id, before, after, tr("3D Material Preset"));
}
void Backend::releaseSolid3D() {
    CommandScope record(this, QStringLiteral("releaseSolid3D"), {});
    if (!selectionHasSolid3D() || !canMakeSolid3D())
        return;
    Node *n = selectedNodes().front();
    const NodeProps before = n->props();
    Document doc;
    QString error;
    Node *original = source(before, doc, &error);
    if (!original) {
        setStatus(error);
        return;
    }
    NodeProps after = original->props();
    after.id = n->id;
    after.name = n->name;
    after.transform = n->transform;
    after.visible = n->visible;
    after.locked = n->locked;
    // A pasted 3D source may name a swatch absent from this document. Keep
    // its stored colour rather than creating a dangling global reference.
    for (Paint *p : {&after.style.fill, &after.style.stroke.paint})
        if (!p->global.isEmpty() && m_doc->globalColorIndex(p->global) < 0) {
            p->color = p->inkColor();
            p->inkTint = 1;
            p->global.clear();
        }
    commitProps(n->id, before, after, tr("Release 3D Object"));
}
void Backend::expandSolid3D() {
    CommandScope record(this, QStringLiteral("expandSolid3D"), {});
    if (!selectionHasSolid3D() || !canMakeSolid3D())
        return;
    Node *n = selectedNodes().front();
    const NodeProps before = n->props();
    NodeProps after = before;
    after.extraAttrs.remove(sourceKey);
    after.extraAttrs.remove(sourceId);
    after.extraAttrs.remove(settingsKey);
    commitProps(n->id, before, after, tr("Expand 3D Object"));
}
