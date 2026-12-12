#include "backend.h"
#include "core/commands.h"
#include "core/document.h"
#include "core/liveobjects.h"
#include "core/renderer.h"
#include "core/svgio.h"
#include <QBuffer>
#include <QClipboard>
#include <QGuiApplication>
#include <QImage>
#include <QMimeData>
#include <QPainter>
#include <QRawFont>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <unicode/uchar.h>

// ── Per-corner Live Corners ──────────────────────────────────────────────

bool Backend::selectionHasLiveCorners() const {
    const auto sel = selectedNodes();
    if (sel.empty()) return false;
    for (const Node *n : sel) {
        if (!LiveCorners::handlesFor(n).isEmpty()) return true;
    }
    return false;
}

qreal Backend::selectionLiveCornerRadius() const {
    for (const Node *n : selectedNodes()) {
        const auto handles = LiveCorners::handlesFor(n);
        if (!handles.isEmpty()) return handles.first().radius;
    }
    return 0;
}

QString Backend::selectionLiveCornerStyle() const {
    for (const Node *n : selectedNodes()) {
        if (n->type == NodeType::Rect)
            return n->cornerStyle.isEmpty() ? QStringLiteral("round") : n->cornerStyle;
        if (n->type == NodeType::Path) {
            for (const SubPath &s : n->path.subs)
                for (const Anchor &a : s.anchors)
                    if (!a.cornerStyle.isEmpty()) return a.cornerStyle;
            return QStringLiteral("round");
        }
    }
    return QStringLiteral("round");
}

void Backend::setSelectionLiveCorner(qreal radius, const QString &style, int sub, int idx) {
    const qreal clamped = std::max<qreal>(0.0, radius);
    const QString normStyle = (style == QLatin1String("inverted") || style == QLatin1String("chamfer"))
        ? style : (style == QLatin1String("round") ? QString() : QStringLiteral("__keep__"));

    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked()) continue;
        if (n->type == NodeType::Rect) {
            const NodeProps before = n->props();
            NodeProps after = before;
            const qreal maxR = std::min(after.rect.width(), after.rect.height()) * 0.5;
            const qreal r = std::clamp<qreal>(clamped, 0.0, maxR);
            const QString targetStyle = normStyle == QLatin1String("__keep__") ? after.cornerStyle : normStyle;
            if (idx >= 0 && idx < 4) {
                if (!after.hasCustomCorners()) {
                    const qreal u = after.rx > 0 ? after.rx : after.ry;
                    after.cornerRadii = {u, u, u, u};
                }
                after.cornerRadii[size_t(idx)] = r;
                after.cornerStyle = targetStyle;
                // Keep rx/ry synchronized when all 4 corners match and style is round.
                const bool allEq = std::abs(after.cornerRadii[0] - after.cornerRadii[1]) < 1e-4
                                && std::abs(after.cornerRadii[0] - after.cornerRadii[2]) < 1e-4
                                && std::abs(after.cornerRadii[0] - after.cornerRadii[3]) < 1e-4;
                if (allEq && after.cornerStyle.isEmpty()) {
                    after.rx = after.ry = after.cornerRadii[0];
                    after.cornerRadii = {0, 0, 0, 0};
                } else {
                    after.rx = after.ry = 0;
                }
            } else {
                after.cornerStyle = targetStyle;
                if (after.cornerStyle.isEmpty()) {
                    after.rx = after.ry = r;
                    after.cornerRadii = {0, 0, 0, 0};
                } else {
                    after.rx = after.ry = 0;
                    after.cornerRadii = {r, r, r, r};
                }
            }
            if (after != before) changes.append({n->id, before, after});
        } else if (n->type == NodeType::Path) {
            const NodeProps before = n->props();
            NodeProps after = before;
            const auto handles = LiveCorners::handlesFor(n);
            if (handles.isEmpty()) continue;
            for (const LiveCornerHandle &h : handles) {
                if (sub >= 0 && h.sub != sub) continue;
                if (idx >= 0 && h.idx != idx) continue;
                Anchor &a = after.path.subs[h.sub].anchors[h.idx];
                a.cornerRadius = std::clamp<qreal>(clamped, 0.0, h.maxRadius);
                if (normStyle != QLatin1String("__keep__")) a.cornerStyle = normStyle;
            }
            if (after != before) changes.append({n->id, before, after});
        }
    }
    if (changes.isEmpty()) return;
    if (changes.size() == 1) {
        m_doc->undoStack()->push(new SetPropsCommand(m_doc, changes[0].id, changes[0].before, changes[0].after, tr("Live Corner")));
    } else {
        m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, tr("Live Corners")));
    }
    emit appearanceChanged();
    emit selectionChanged();
    emit sceneChanged();
}

void Backend::setSelectionCornerStyle(const QString &style) {
    const QString normStyle = (style == QLatin1String("inverted") || style == QLatin1String("chamfer")) ? style : QString();
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked()) continue;
        if (n->type == NodeType::Rect) {
            const NodeProps before = n->props();
            NodeProps after = before;
            after.cornerStyle = normStyle;
            if (!after.cornerStyle.isEmpty() && !after.hasCustomCorners()) {
                const qreal u = after.rx > 0 ? after.rx : after.ry;
                if (u > 1e-6) { after.cornerRadii = {u, u, u, u}; after.rx = after.ry = 0; }
            } else if (after.cornerStyle.isEmpty() && after.hasCustomCorners()) {
                const bool allEq = std::abs(after.cornerRadii[0] - after.cornerRadii[1]) < 1e-4
                                && std::abs(after.cornerRadii[0] - after.cornerRadii[2]) < 1e-4
                                && std::abs(after.cornerRadii[0] - after.cornerRadii[3]) < 1e-4;
                if (allEq) { after.rx = after.ry = after.cornerRadii[0]; after.cornerRadii = {0, 0, 0, 0}; }
            }
            if (after != before) changes.append({n->id, before, after});
        } else if (n->type == NodeType::Path) {
            const NodeProps before = n->props();
            NodeProps after = before;
            for (SubPath &s : after.path.subs)
                for (Anchor &a : s.anchors)
                    a.cornerStyle = normStyle;
            if (after != before) changes.append({n->id, before, after});
        }
    }
    if (changes.isEmpty()) return;
    if (changes.size() == 1)
        m_doc->undoStack()->push(new SetPropsCommand(m_doc, changes[0].id, changes[0].before, changes[0].after, tr("Corner Style")));
    else
        m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, tr("Corner Style")));
    emit appearanceChanged();
    emit selectionChanged();
    emit sceneChanged();
}

void Backend::cycleSelectionCornerStyle() {
    const QString next = LiveCorners::nextStyle(selectionLiveCornerStyle());
    setSelectionCornerStyle(next.isEmpty() ? QStringLiteral("round") : next);
}

// ── Live Repeat (Mirror / Radial / Grid) ─────────────────────────────────

bool Backend::selectionIsRepeat() const {
    const auto sel = selectedNodes();
    return sel.size() == 1 && sel.front()->isRepeat();
}

QString Backend::selectionRepeatKind() const {
    const auto sel = selectedNodes();
    return (sel.size() == 1 && sel.front()->isRepeat()) ? sel.front()->repeat.kind : QString();
}

QVariantMap Backend::selectionRepeatInfo() const {
    QVariantMap m;
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isRepeat()) return m;
    const Node *g = sel.front();
    const RepeatSpec &sp = g->repeat;
    const QRectF sb = LiveRepeat::sourceBounds(g);
    const QPointF ax = LiveRepeat::mirrorAxisPoint(g, sb);
    m.insert(QStringLiteral("kind"), sp.kind);
    m.insert(QStringLiteral("instances"), sp.instances);
    m.insert(QStringLiteral("radius"), sp.radius);
    m.insert(QStringLiteral("startAngle"), sp.startAngle);
    m.insert(QStringLiteral("endAngle"), sp.endAngle);
    m.insert(QStringLiteral("rotateInstances"), sp.rotateInstances);
    m.insert(QStringLiteral("rows"), sp.rows);
    m.insert(QStringLiteral("cols"), sp.cols);
    m.insert(QStringLiteral("spacingX"), sp.spacingX);
    m.insert(QStringLiteral("spacingY"), sp.spacingY);
    m.insert(QStringLiteral("gridType"), sp.gridType.isEmpty() ? QStringLiteral("grid") : sp.gridType);
    m.insert(QStringLiteral("flipRow"), sp.flipRow);
    m.insert(QStringLiteral("flipCol"), sp.flipCol);
    m.insert(QStringLiteral("axisAngle"), sp.axisAngle);
    m.insert(QStringLiteral("clipHalf"), sp.clipHalf);
    m.insert(QStringLiteral("axisX"), ax.x());
    m.insert(QStringLiteral("axisY"), ax.y());
    return m;
}

QString Backend::makeRepeat(const QString &kind) {
    if (kind != QLatin1String("mirror") && kind != QLatin1String("radial") && kind != QLatin1String("grid"))
        return {};
    const auto sel = selectedNodes();
    if (sel.empty()) { setStatus(tr("Select artwork to create a Live Repeat")); return {}; }

    // If a single existing Live Repeat is selected, switch its kind directly.
    if (sel.size() == 1 && sel.front()->isRepeat()) {
        Node *g = sel.front();
        if (g->effectivelyLocked()) return {};
        NodeProps before = g->props(), after = before;
        const QRectF sb = LiveRepeat::sourceBounds(g);
        after.repeat = RepeatSpec();
        after.repeat.kind = kind;
        if (kind == QLatin1String("mirror")) {
            after.repeat.hasAxis = true;
            after.repeat.axisX = sb.isValid() ? sb.right() + 12.0 : 0.0;
            after.repeat.axisY = sb.isValid() ? sb.center().y() : 0.0;
            after.repeat.axisAngle = 90.0;
            after.repeat.clipHalf = true;
            after.name = tr("Mirror Repeat");
        } else if (kind == QLatin1String("radial")) {
            after.repeat.instances = 8;
            after.repeat.radius = sb.isValid() ? std::max<qreal>(40.0, std::max(sb.width(), sb.height()) * 1.2) : 80.0;
            after.repeat.hasAxis = true;
            after.repeat.axisX = sb.isValid() ? sb.center().x() : 0.0;
            after.repeat.axisY = (sb.isValid() ? sb.center().y() : 0.0) + after.repeat.radius;
            after.name = tr("Radial Repeat");
        } else {
            after.repeat.rows = 3; after.repeat.cols = 3;
            after.repeat.spacingX = 20.0; after.repeat.spacingY = 20.0;
            after.name = tr("Grid Repeat");
        }
        m_doc->undoStack()->push(new SetPropsCommand(m_doc, g->id, before, after, tr("Repeat %1").arg(kind)));
        emit selectionChanged(); emit sceneChanged();
        setStatus(tr("Switched repeat to %1").arg(kind));
        return g->id;
    }

    // Wrap selected objects in a new Live Repeat group.
    Node *parent = sel.front()->parent;
    if (!parent || parent->effectivelyLocked()) return {};
    int insertIdx = sel.front()->indexInParent();
    for (Node *n : sel) if (n->parent == parent) insertIdx = std::max(insertIdx, n->indexInParent());

    QRectF localUnion;
    const QTransform pInv = parent->worldTransform().inverted();
    for (Node *n : sel) {
        const QRectF b = pInv.mapRect(n->worldBounds());
        localUnion = localUnion.isValid() ? localUnion.united(b) : b;
    }

    auto g = std::make_unique<Node>(NodeType::Group);
    g->id = m_doc->nextId(QStringLiteral("repeat"));
    g->repeat.kind = kind;
    if (kind == QLatin1String("mirror")) {
        g->name = tr("Mirror Repeat");
        g->repeat.hasAxis = true;
        g->repeat.axisX = localUnion.isValid() ? localUnion.right() + 12.0 : 0.0;
        g->repeat.axisY = localUnion.isValid() ? localUnion.center().y() : 0.0;
        g->repeat.axisAngle = 90.0;
        g->repeat.clipHalf = true;
    } else if (kind == QLatin1String("radial")) {
        g->name = tr("Radial Repeat");
        g->repeat.instances = 8;
        g->repeat.radius = localUnion.isValid() ? std::max<qreal>(40.0, std::max(localUnion.width(), localUnion.height()) * 1.2) : 80.0;
        g->repeat.hasAxis = true;
        g->repeat.axisX = localUnion.isValid() ? localUnion.center().x() : 0.0;
        g->repeat.axisY = (localUnion.isValid() ? localUnion.center().y() : 0.0) + g->repeat.radius;
    } else {
        g->name = tr("Grid Repeat");
        g->repeat.rows = 3; g->repeat.cols = 3;
        g->repeat.spacingX = 20.0; g->repeat.spacingY = 20.0;
    }
    const QString gid = g->id;
    // Move in document order, so the stacking inside the repeat is the
    // stacking on the page whatever order the objects were clicked in.
    QStringList ids;
    {
        QSet<const Node *> chosen;
        for (Node *n : sel) chosen.insert(n);
        std::vector<Node *> all;
        m_doc->root()->collect(all);
        for (Node *n : all) if (chosen.contains(n)) ids << n->id;
        for (Node *n : sel) if (!ids.contains(n->id)) ids << n->id;
    }

    UndoStack *st = m_doc->undoStack();
    const QString label = g->name;
    st->beginMacro(label);
    st->push(new InsertNodeCommand(m_doc, parent->id, insertIdx + 1, std::move(g), label));
    for (const QString &id : ids) {
        Node *n = m_doc->find(id);
        if (!n) continue;
        if (n->parent != parent) {
            NodeProps b = n->props(), a = b;
            a.transform = n->worldTransform() * pInv;
            st->push(new SetPropsCommand(m_doc, id, b, a, label));
        }
        st->push(new MoveNodeCommand(m_doc, id, gid, -1, label));
    }
    st->endMacro();
    setSelection({gid});
    setStatus(tr("Created %1").arg(label));
    return gid;
}

void Backend::updateRepeat(const QVariantMap &params) {
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isRepeat()) return;
    Node *g = sel.front();
    if (g->effectivelyLocked()) return;
    NodeProps before = g->props(), after = before;
    RepeatSpec &sp = after.repeat;
    // A value that is not a finite number leaves the setting as it is.
    auto number = [&](const QString &key, qreal current) { const double d = params.value(key).toDouble(); return std::isfinite(d) ? qreal(d) : current; };
    auto flip = [&](const QString &key) { const QString f = params.value(key).toString(); return f == QLatin1String("h") || f == QLatin1String("v") ? f : QString(); };
    if (params.contains(QStringLiteral("instances"))) sp.instances = std::clamp(params.value(QStringLiteral("instances")).toInt(), 1, 120);
    if (params.contains(QStringLiteral("radius"))) sp.radius = std::clamp<qreal>(number(QStringLiteral("radius"), sp.radius), 0.0, 5000.0);
    if (params.contains(QStringLiteral("startAngle"))) sp.startAngle = number(QStringLiteral("startAngle"), sp.startAngle);
    if (params.contains(QStringLiteral("endAngle"))) sp.endAngle = number(QStringLiteral("endAngle"), sp.endAngle);
    if (params.contains(QStringLiteral("rotateInstances"))) sp.rotateInstances = params.value(QStringLiteral("rotateInstances")).toBool();
    if (params.contains(QStringLiteral("rows"))) sp.rows = std::clamp(params.value(QStringLiteral("rows")).toInt(), 1, 30);
    if (params.contains(QStringLiteral("cols"))) sp.cols = std::clamp(params.value(QStringLiteral("cols")).toInt(), 1, 30);
    if (params.contains(QStringLiteral("spacingX"))) sp.spacingX = std::clamp<qreal>(number(QStringLiteral("spacingX"), sp.spacingX), -1000.0, 5000.0);
    if (params.contains(QStringLiteral("spacingY"))) sp.spacingY = std::clamp<qreal>(number(QStringLiteral("spacingY"), sp.spacingY), -1000.0, 5000.0);
    if (params.contains(QStringLiteral("gridType"))) {
        const QString gt = params.value(QStringLiteral("gridType")).toString();
        sp.gridType = (gt == QLatin1String("brick-row") || gt == QLatin1String("brick-col")) ? gt : QString();
    }
    if (params.contains(QStringLiteral("flipRow"))) sp.flipRow = flip(QStringLiteral("flipRow"));
    if (params.contains(QStringLiteral("flipCol"))) sp.flipCol = flip(QStringLiteral("flipCol"));
    if (params.contains(QStringLiteral("axisAngle"))) sp.axisAngle = number(QStringLiteral("axisAngle"), sp.axisAngle);
    if (params.contains(QStringLiteral("clipHalf"))) sp.clipHalf = params.value(QStringLiteral("clipHalf")).toBool();
    if (params.contains(QStringLiteral("axisX")) && params.contains(QStringLiteral("axisY"))
        && std::isfinite(params.value(QStringLiteral("axisX")).toDouble()) && std::isfinite(params.value(QStringLiteral("axisY")).toDouble())) {
        sp.hasAxis = true;
        sp.axisX = params.value(QStringLiteral("axisX")).toDouble();
        sp.axisY = params.value(QStringLiteral("axisY")).toDouble();
    }
    if (after == before) return;
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, g->id, before, after, tr("Edit Repeat")));
    emit selectionChanged();
    emit sceneChanged();
}

void Backend::expandRepeat() {
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isRepeat()) return;
    Node *g = sel.front();
    if (!g->parent || g->effectivelyLocked()) return;
    auto replacement = std::make_unique<Node>(NodeType::Group);
    replacement->setProps(g->props());
    replacement->repeat = RepeatSpec();
    // A mirror that clips its half keeps that clip on each expanded copy.
    QMap<QString, ClipDef> clips = m_doc->clips;
    auto expanded = LiveRepeat::expandChildren(g, m_doc, &clips);
    for (auto &ch : expanded) replacement->appendChild(std::move(ch));
    UndoStack *st = m_doc->undoStack();
    const QString label = tr("Expand Repeat");
    const QString gid = g->id;
    st->beginMacro(label);
    if (clips.size() != m_doc->clips.size()) st->push(new SetClipsCommand(m_doc, clips, label));
    st->push(new ReplaceNodeCommand(m_doc, gid, std::move(replacement), label));
    st->endMacro();
    emit selectionChanged();
    emit sceneChanged();
    setStatus(tr("Expanded repeat into %1 objects").arg(expanded.size()));
}

void Backend::releaseRepeat() {
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isRepeat()) return;
    Node *g = sel.front();
    if (!g->parent || g->effectivelyLocked()) return;
    const QString gid = g->id;
    const QString parentId = g->parent->id;
    const int idx = g->indexInParent();
    const QTransform gTransform = g->transform;
    QStringList childIds;
    for (const auto &c : g->children) childIds << c->id;

    UndoStack *st = m_doc->undoStack();
    const QString label = tr("Release Repeat");
    st->beginMacro(label);
    NodeProps before = g->props(), after = before;
    after.repeat = RepeatSpec();
    st->push(new SetPropsCommand(m_doc, gid, before, after, label));
    int pos = idx;
    for (const QString &cid : childIds) {
        Node *c = m_doc->find(cid);
        if (!c) continue;
        if (!gTransform.isIdentity()) {
            NodeProps cb = c->props(), ca = cb;
            ca.transform = c->transform * gTransform;
            st->push(new SetPropsCommand(m_doc, cid, cb, ca, label));
        }
        st->push(new MoveNodeCommand(m_doc, cid, parentId, pos++, label));
    }
    st->push(new RemoveNodeCommand(m_doc, gid, label));
    st->endMacro();
    setSelection(childIds);
    setStatus(tr("Released repeat"));
}

// ── Drawing Modes (Shift+D), Navigator, Paste on All Artboards ───────────

bool Backend::canDrawInside() const {
    if (m_drawMode == QLatin1String("inside") && !m_drawInsideTargetId.isEmpty() && m_doc->find(m_drawInsideTargetId))
        return true;
    const auto sel = selectedNodes();
    if (sel.size() != 1) return false;
    const Node *n = sel.front();
    return n && !n->effectivelyLocked()
        && (n->type == NodeType::Rect || n->type == NodeType::Ellipse || n->type == NodeType::Path || n->isCompound());
}

void Backend::setDrawMode(const QString &mode) {
    if (mode != QLatin1String("normal") && mode != QLatin1String("behind") && mode != QLatin1String("inside")) return;
    if (mode == QLatin1String("inside")) {
        const auto sel = selectedNodes();
        Node *target = nullptr;
        if (sel.size() == 1 && (sel.front()->type == NodeType::Rect || sel.front()->type == NodeType::Ellipse
                                || sel.front()->type == NodeType::Path || sel.front()->isCompound())) {
            target = sel.front();
        } else if (!m_drawInsideTargetId.isEmpty()) {
            target = m_doc->find(m_drawInsideTargetId);
        }
        if (!target || target->effectivelyLocked()) {
            setStatus(tr("Select a single vector shape to use Draw Inside"));
            return;
        }
        m_drawInsideTargetId = target->id;
    } else {
        m_drawInsideTargetId.clear();
    }
    if (m_drawMode == mode) {
        emit viewChanged();
        return;
    }
    m_drawMode = mode;
    emit viewChanged();
    setStatus(mode == QLatin1String("normal") ? tr("Drawing Mode: Draw Normal")
            : mode == QLatin1String("behind") ? tr("Drawing Mode: Draw Behind")
            : tr("Drawing Mode: Draw Inside"));
}

void Backend::cycleDrawMode() {
    if (m_drawMode == QLatin1String("normal")) setDrawMode(QStringLiteral("behind"));
    else if (m_drawMode == QLatin1String("behind")) {
        if (canDrawInside()) setDrawMode(QStringLiteral("inside"));
        else setDrawMode(QStringLiteral("normal"));
    } else {
        setDrawMode(QStringLiteral("normal"));
    }
}

void Backend::setShowNavigator(bool show) {
    if (m_showNavigator == show) return;
    m_showNavigator = show;
    emit viewChanged();
    if (show) refreshNavigator();
}

void Backend::refreshNavigator() {
    if (!m_doc) return;
    QRectF docBounds = m_doc->artboardsBounds();
    const QRectF artBounds = m_doc->root()->worldBounds();
    if (artBounds.isValid() && !artBounds.isEmpty() && artBounds.width() < 1e6 && artBounds.height() < 1e6)
        docBounds = docBounds.isValid() ? docBounds.united(artBounds) : artBounds;
    if (!docBounds.isValid() || docBounds.isEmpty()) docBounds = QRectF(0, 0, 800, 600);
    const qreal padX = std::max<qreal>(20.0, docBounds.width() * 0.08);
    const qreal padY = std::max<qreal>(20.0, docBounds.height() * 0.08);
    docBounds.adjust(-padX, -padY, padX, padY);

    constexpr int W = 220, H = 148;
    const qreal scale = std::min(W / docBounds.width(), H / docBounds.height());
    const qreal effW = W / scale, effH = H / scale;
    const QPointF c = docBounds.center();
    const QRectF viewDoc(c.x() - effW * 0.5, c.y() - effH * 0.5, effW, effH);

    QImage img(W, H, QImage::Format_ARGB32_Premultiplied);
    img.fill(QColor(0x22, 0x25, 0x2B));
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.scale(scale, scale);
    p.translate(-viewDoc.topLeft());

    // Paint artboard sheets
    p.setPen(QPen(QColor(0x55, 0x5B, 0x66), 1.0 / scale));
    p.setBrush(Qt::white);
    for (const Artboard &ab : m_doc->artboards) p.drawRect(ab.rect);

    RenderOptions opt;
    opt.doc = m_doc;
    opt.baseDir = m_doc->resourceBaseDir();
    SceneRenderer::render(p, *m_doc, opt);
    p.end();

    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    m_navigatorBounds = viewDoc;
    m_navigatorDataUri = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
    emit navigatorChanged();
}

void Backend::pasteOnAllArtboards() {
    const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
    if (!mime) return;
    QString svg;
    if (mime->hasFormat(QStringLiteral("image/svg+xml"))) svg = QString::fromUtf8(mime->data(QStringLiteral("image/svg+xml")));
    else if (mime->hasText() && mime->text().contains(QLatin1String("<svg"))) svg = mime->text();
    if (svg.isEmpty()) {
        setStatus(tr("Copy vector artwork before using Paste on All Artboards"));
        return;
    }
    if (m_doc->artboards.size() <= 1) {
        pasteSvg(svg, QStringLiteral("place"));
        return;
    }

    Document tmp;
    QString err;
    if (!tmp.fromSvg(svg.toUtf8(), &err)) {
        setStatus(tr("Clipboard is not valid SVG: %1").arg(err));
        return;
    }
    const QRectF pasteBounds = tmp.root()->worldBounds();
    QPointF refOrigin = m_doc->artboards.first().rect.topLeft();
    if (pasteBounds.isValid()) {
        for (const Artboard &ab : m_doc->artboards) {
            if (ab.rect.contains(pasteBounds.center())) {
                refOrigin = ab.rect.topLeft();
                break;
            }
        }
    }

    UndoStack *st = m_doc->undoStack();
    const QString label = tr("Paste on All Artboards");
    st->beginMacro(label);
    QStringList allPasted;
    for (const Artboard &ab : m_doc->artboards) {
        if (!pasteSvg(svg, QStringLiteral("place"))) continue;
        const QPointF delta = ab.rect.topLeft() - refOrigin;
        if (std::abs(delta.x()) > 1e-6 || std::abs(delta.y()) > 1e-6) {
            QList<SetTransformsCommand::Change> moves;
            for (const QString &id : m_selection) {
                Node *n = m_doc->find(id);
                if (!n) continue;
                const QTransform beforeT = n->transform;
                const QTransform parentInv = n->parent ? n->parent->worldTransform().inverted() : QTransform();
                const QTransform afterT = beforeT * n->parent->worldTransform() * QTransform::fromTranslate(delta.x(), delta.y()) * parentInv;
                moves.append({id, beforeT, afterT});
            }
            if (!moves.isEmpty())
                st->push(new SetTransformsCommand(m_doc, moves, label, true, delta));
        }
        allPasted << m_selection;
    }
    st->endMacro();
    setSelection(allPasted);
    setStatus(tr("Pasted on %1 artboards").arg(m_doc->artboards.size()));
}

// ── Live Editable Path Blends ────────────────────────────────────────────

bool Backend::selectionIsLiveBlend() const {
    const auto sel = selectedNodes();
    return sel.size() == 1 && sel.front()->isLiveBlend();
}

QVariantMap Backend::selectionBlendInfo() const {
    QVariantMap m;
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isLiveBlend()) return m;
    const Node *g = sel.front();
    const BlendSpec &sp = g->blendSpec;
    m.insert(QStringLiteral("steps"), sp.steps);
    m.insert(QStringLiteral("spacing"), sp.spacing.isEmpty() ? QStringLiteral("steps") : sp.spacing);
    m.insert(QStringLiteral("distance"), sp.distance);
    m.insert(QStringLiteral("orientation"), sp.orientation.isEmpty() ? QStringLiteral("page") : sp.orientation);
    m.insert(QStringLiteral("reverseStack"), sp.reverseStack);
    m.insert(QStringLiteral("reverseSpine"), sp.reverseSpine);
    m.insert(QStringLiteral("hasSpine"), !sp.spine.isEmpty());
    m.insert(QStringLiteral("keyCount"), g->childCount());
    return m;
}

bool Backend::canReplaceBlendSpine() const {
    const auto sel = selectedNodes();
    if (sel.size() != 2) return false;
    const bool aBlend = sel[0]->isLiveBlend(), bBlend = sel[1]->isLiveBlend();
    if (aBlend == bBlend) return false;
    const Node *other = aBlend ? sel[1] : sel[0];
    return other && (other->type == NodeType::Path || other->type == NodeType::Line || other->type == NodeType::Rect || other->type == NodeType::Ellipse);
}

QString Backend::makeLiveBlend(int steps) {
    const auto sel = selectedNodes();
    std::vector<Node *> shapes;
    for (Node *n : sel) {
        if (!n || n->effectivelyLocked()) continue;
        if (n->hasOwnStyle() && n->type != NodeType::Image && n->type != NodeType::Text)
            shapes.push_back(n);
    }
    if (shapes.size() < 2) {
        setStatus(tr("Select two or more vector shapes to create a Live Blend"));
        return {};
    }
    const int useSteps = std::clamp(steps > 0 ? steps : m_blendSteps, 1, 200);
    Node *parent = shapes.front()->parent;
    if (!parent || parent->effectivelyLocked()) return {};
    int insertIdx = shapes.front()->indexInParent();
    for (Node *n : shapes) if (n->parent == parent) insertIdx = std::max(insertIdx, n->indexInParent());

    auto g = std::make_unique<Node>(NodeType::Group);
    g->id = m_doc->nextId(QStringLiteral("blend"));
    g->name = tr("Blend");
    g->blendSpec.active = true;
    g->blendSpec.steps = useSteps;
    const QString gid = g->id;
    const QTransform pInv = parent->worldTransform().inverted();

    QStringList ids;
    for (Node *n : shapes) ids << n->id;

    UndoStack *st = m_doc->undoStack();
    const QString label = tr("Live Blend");
    st->beginMacro(label);
    st->push(new InsertNodeCommand(m_doc, parent->id, insertIdx + 1, std::move(g), label));
    for (const QString &id : ids) {
        Node *n = m_doc->find(id);
        if (!n) continue;
        if (n->parent != parent) {
            NodeProps b = n->props(), a = b;
            a.transform = n->worldTransform() * pInv;
            st->push(new SetPropsCommand(m_doc, id, b, a, label));
        }
        st->push(new MoveNodeCommand(m_doc, id, gid, -1, label));
    }
    st->endMacro();
    setSelection({gid});
    setStatus(tr("Created live blend (%1 steps)").arg(useSteps));
    return gid;
}

QString Backend::makeLiveBlendNodes(const QString &firstId, const QString &secondId, int steps) {
    Node *a = m_doc->find(firstId), *b = m_doc->find(secondId);
    if (!a || !b || a == b) return {};
    // Chaining: if one endpoint is already a Live Blend, append the other shape to it!
    Node *existingBlend = a->isLiveBlend() ? a : (b->isLiveBlend() ? b : nullptr);
    Node *extraShape = a->isLiveBlend() ? b : (b->isLiveBlend() ? a : nullptr);
    if (existingBlend && extraShape && !existingBlend->effectivelyLocked() && !extraShape->effectivelyLocked()
        && extraShape->hasOwnStyle() && extraShape->type != NodeType::Image && extraShape->type != NodeType::Text
        && !extraShape->isAncestorOf(existingBlend) && !existingBlend->isAncestorOf(extraShape)) {
        const QString gid = existingBlend->id;
        const QString eid = extraShape->id;
        const QTransform gInv = existingBlend->worldTransform().inverted();
        UndoStack *st = m_doc->undoStack();
        const QString label = tr("Add to Blend");
        st->beginMacro(label);
        NodeProps nb = extraShape->props(), na = nb;
        na.transform = extraShape->worldTransform() * gInv;
        st->push(new SetPropsCommand(m_doc, eid, nb, na, label));
        st->push(new MoveNodeCommand(m_doc, eid, gid, -1, label));
        st->endMacro();
        setSelection({gid});
        setStatus(tr("Added shape to live blend"));
        return gid;
    }
    setSelection({firstId, secondId});
    return makeLiveBlend(steps);
}

void Backend::updateBlend(const QVariantMap &params) {
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isLiveBlend()) return;
    Node *g = sel.front();
    if (g->effectivelyLocked()) return;
    NodeProps before = g->props(), after = before;
    BlendSpec &sp = after.blendSpec;
    if (params.contains(QStringLiteral("steps"))) {
        sp.steps = std::clamp(params.value(QStringLiteral("steps")).toInt(), 1, 200);
        m_blendSteps = sp.steps;
    }
    if (params.contains(QStringLiteral("spacing"))) {
        const QString s = params.value(QStringLiteral("spacing")).toString();
        sp.spacing = (s == QLatin1String("distance") || s == QLatin1String("smooth")) ? s : QString();
    }
    if (params.contains(QStringLiteral("distance")))
        sp.distance = std::clamp<qreal>(params.value(QStringLiteral("distance")).toDouble(), 1.0, 2000.0);
    if (params.contains(QStringLiteral("orientation"))) {
        const QString o = params.value(QStringLiteral("orientation")).toString();
        sp.orientation = o == QLatin1String("path") ? o : QString();
    }
    if (params.contains(QStringLiteral("reverseStack"))) sp.reverseStack = params.value(QStringLiteral("reverseStack")).toBool();
    if (params.contains(QStringLiteral("reverseSpine"))) sp.reverseSpine = params.value(QStringLiteral("reverseSpine")).toBool();
    if (after == before) return;
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, g->id, before, after, tr("Edit Blend")));
    emit selectionChanged();
    emit sceneChanged();
}

void Backend::expandBlend() {
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isLiveBlend()) return;
    Node *g = sel.front();
    if (!g->parent || g->effectivelyLocked()) return;
    auto replacement = std::make_unique<Node>(NodeType::Group);
    replacement->setProps(g->props());
    replacement->blendSpec = BlendSpec();
    auto expanded = LiveBlend::expandChildren(g, m_doc);
    for (auto &ch : expanded) replacement->appendChild(std::move(ch));
    m_doc->undoStack()->push(new ReplaceNodeCommand(m_doc, g->id, std::move(replacement), tr("Expand Blend")));
    emit selectionChanged();
    emit sceneChanged();
    setStatus(tr("Expanded blend into %1 paths").arg(expanded.size()));
}

void Backend::releaseBlend() {
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isLiveBlend()) return;
    Node *g = sel.front();
    if (!g->parent || g->effectivelyLocked()) return;
    const QString gid = g->id;
    const QString parentId = g->parent->id;
    const int idx = g->indexInParent();
    const QTransform gTransform = g->transform;
    QStringList childIds;
    for (const auto &c : g->children) childIds << c->id;

    UndoStack *st = m_doc->undoStack();
    const QString label = tr("Release Blend");
    st->beginMacro(label);
    NodeProps before = g->props(), after = before;
    after.blendSpec = BlendSpec();
    st->push(new SetPropsCommand(m_doc, gid, before, after, label));
    int pos = idx;
    for (const QString &cid : childIds) {
        Node *c = m_doc->find(cid);
        if (!c) continue;
        if (!gTransform.isIdentity()) {
            NodeProps cb = c->props(), ca = cb;
            ca.transform = c->transform * gTransform;
            st->push(new SetPropsCommand(m_doc, cid, cb, ca, label));
        }
        st->push(new MoveNodeCommand(m_doc, cid, parentId, pos++, label));
    }
    st->push(new RemoveNodeCommand(m_doc, gid, label));
    st->endMacro();
    setSelection(childIds);
    setStatus(tr("Released blend"));
}

void Backend::replaceBlendSpine() {
    const auto sel = selectedNodes();
    if (sel.size() != 2 || !canReplaceBlendSpine()) { setStatus(tr("Select one live blend and one path to replace spine")); return; }
    Node *blend = sel[0]->isLiveBlend() ? sel[0] : (sel[1]->isLiveBlend() ? sel[1] : nullptr);
    Node *spineNode = blend == sel[0] ? sel[1] : sel[0];
    if (!blend || !spineNode || blend->effectivelyLocked() || spineNode->effectivelyLocked()) return;
    // The spine is removed once it is taken: it cannot be part of the blend, or hold it.
    if (blend->isAncestorOf(spineNode) || spineNode->isAncestorOf(blend)) return;
    const QPainterPath wp = spineNode->worldPath();
    if (wp.isEmpty()) return;
    const QPainterPath localSpine = blend->worldTransform().inverted().map(wp);
    const PathData pd = PathData::fromPainterPath(localSpine);
    if (pd.isEmpty()) return;

    UndoStack *st = m_doc->undoStack();
    const QString label = tr("Replace Blend Spine");
    st->beginMacro(label);
    NodeProps before = blend->props(), after = before;
    after.blendSpec.spine = pd;
    st->push(new SetPropsCommand(m_doc, blend->id, before, after, label));
    st->push(new RemoveNodeCommand(m_doc, spineNode->id, label));
    st->endMacro();
    setSelection({blend->id});
    setStatus(tr("Replaced blend spine"));
}

void Backend::reverseBlendSpine() {
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isLiveBlend()) return;
    Node *g = sel.front();
    if (g->effectivelyLocked()) return;
    NodeProps before = g->props(), after = before;
    after.blendSpec.reverseSpine = !after.blendSpec.reverseSpine;
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, g->id, before, after, tr("Reverse Spine")));
    emit selectionChanged(); emit sceneChanged();
}

void Backend::reverseBlendStack() {
    const auto sel = selectedNodes();
    if (sel.size() != 1 || !sel.front()->isLiveBlend()) return;
    Node *g = sel.front();
    if (g->effectivelyLocked()) return;
    NodeProps before = g->props(), after = before;
    after.blendSpec.reverseStack = !after.blendSpec.reverseStack;
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, g->id, before, after, tr("Reverse Front to Back")));
    emit selectionChanged(); emit sceneChanged();
}

// ── Text Wrap & Glyphs ───────────────────────────────────────────────────

bool Backend::selectionHasTextWrap() const {
    for (const Node *n : selectedNodes()) if (n && n->textWrap) return true;
    return false;
}

qreal Backend::selectionTextWrapOffset() const {
    for (const Node *n : selectedNodes()) if (n && n->textWrap) return n->textWrapOffset;
    return 6.0;
}

bool Backend::selectionIgnoreTextWrap() const {
    for (const Node *n : selectedNodes()) if (n && n->type == NodeType::Text && n->text.ignoreTextWrap) return true;
    return false;
}

void Backend::makeTextWrap() {
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || n->type == NodeType::Text) continue;
        NodeProps before = n->props(), after = before;
        after.textWrap = true;
        if (after != before) changes.append({n->id, before, after});
    }
    if (changes.isEmpty()) { setStatus(tr("Select a shape, group or image to enable Text Wrap")); return; }
    if (changes.size() == 1)
        m_doc->undoStack()->push(new SetPropsCommand(m_doc, changes[0].id, changes[0].before, changes[0].after, tr("Make Text Wrap")));
    else
        m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, tr("Make Text Wrap")));
    emit selectionChanged(); emit sceneChanged();
    setStatus(tr("Text Wrap enabled"));
}

void Backend::releaseTextWrap() {
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || !n->textWrap) continue;
        NodeProps before = n->props(), after = before;
        after.textWrap = false;
        changes.append({n->id, before, after});
    }
    if (changes.isEmpty()) return;
    if (changes.size() == 1)
        m_doc->undoStack()->push(new SetPropsCommand(m_doc, changes[0].id, changes[0].before, changes[0].after, tr("Release Text Wrap")));
    else
        m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, tr("Release Text Wrap")));
    emit selectionChanged(); emit sceneChanged();
    setStatus(tr("Text Wrap released"));
}

void Backend::setTextWrapOffset(qreal offset) {
    const qreal clamped = std::clamp<qreal>(offset, 0.0, 200.0);
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || !n->textWrap) continue;
        NodeProps before = n->props(), after = before;
        after.textWrapOffset = clamped;
        if (after != before) changes.append({n->id, before, after});
    }
    if (changes.isEmpty()) return;
    if (changes.size() == 1)
        m_doc->undoStack()->push(new SetPropsCommand(m_doc, changes[0].id, changes[0].before, changes[0].after, tr("Text Wrap Offset")));
    else
        m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, tr("Text Wrap Offset")));
    emit selectionChanged(); emit sceneChanged();
}

void Backend::setSelectionIgnoreTextWrap(bool ignore) {
    forEachSelectedText([&](TextData &t) { t.ignoreTextWrap = ignore; }, tr("Ignore Text Wrap"));
    emit selectionChanged(); emit sceneChanged();
}

void Backend::setShowGlyphsPanel(bool show) {
    if (m_showGlyphsPanel == show) return;
    m_showGlyphsPanel = show;
    emit viewChanged();
}

QString Backend::glyphName(const QString &ch) const {
    if (ch.isEmpty()) return {};
    const uint cp = ch.toUcs4().value(0, 0);
    if (!cp) return {};
    char buf[160] = {};
    UErrorCode err = U_ZERO_ERROR;
    const int32_t n = u_charName(UChar32(cp), U_UNICODE_CHAR_NAME, buf, sizeof(buf), &err);
    const QString hex = QStringLiteral("U+%1").arg(cp, 4, 16, QLatin1Char('0')).toUpper();
    if (U_SUCCESS(err) && n > 0)
        return QStringLiteral("%1 · %2").arg(QString::fromLatin1(buf, n), hex);
    return hex;
}

QStringList Backend::glyphAlternates(const QString &family, const QString &ch) const {
    QStringList out;
    if (family.isEmpty()) return out;
    const QRawFont rf = QRawFont::fromFont(QFont(family));
    auto addIfSupported = [&](const QString &s) {
        if (s.isEmpty() || out.contains(s)) return;
        for (uint cp : s.toUcs4()) if (!rf.supportsCharacter(cp)) return;
        out << s;
    };
    // Common typographic alternates, ligatures, fractions, punctuation and diacritic forms.
    static const QList<QPair<QString, QStringList>> table = {
        {QStringLiteral("f"), {QStringLiteral("ﬁ"), QStringLiteral("ﬂ"), QStringLiteral("ﬀ"), QStringLiteral("ﬃ"), QStringLiteral("ﬄ"), QStringLiteral("ƒ")}},
        {QStringLiteral("a"), {QStringLiteral("á"), QStringLiteral("à"), QStringLiteral("â"), QStringLiteral("ä"), QStringLiteral("ã"), QStringLiteral("å"), QStringLiteral("æ"), QStringLiteral("ª")}},
        {QStringLiteral("e"), {QStringLiteral("é"), QStringLiteral("è"), QStringLiteral("ê"), QStringLiteral("ë"), QStringLiteral("€"), QStringLiteral("œ")}},
        {QStringLiteral("i"), {QStringLiteral("í"), QStringLiteral("ì"), QStringLiteral("î"), QStringLiteral("ï"), QStringLiteral("ı")}},
        {QStringLiteral("o"), {QStringLiteral("ó"), QStringLiteral("ò"), QStringLiteral("ô"), QStringLiteral("ö"), QStringLiteral("õ"), QStringLiteral("ø"), QStringLiteral("œ"), QStringLiteral("º")}},
        {QStringLiteral("u"), {QStringLiteral("ú"), QStringLiteral("ù"), QStringLiteral("û"), QStringLiteral("ü")}},
        {QStringLiteral("c"), {QStringLiteral("ç"), QStringLiteral("©"), QStringLiteral("¢")}},
        {QStringLiteral("n"), {QStringLiteral("ñ"), QStringLiteral("№")}},
        {QStringLiteral("s"), {QStringLiteral("ß"), QStringLiteral("§"), QStringLiteral("š")}},
        {QStringLiteral("-"), {QStringLiteral("–"), QStringLiteral("—"), QStringLiteral("−"), QStringLiteral("‐"), QStringLiteral("•")}},
        {QStringLiteral("\""), {QStringLiteral("“"), QStringLiteral("”"), QStringLiteral("«"), QStringLiteral("»"), QStringLiteral("″")}},
        {QStringLiteral("'"), {QStringLiteral("‘"), QStringLiteral("’"), QStringLiteral("′"), QStringLiteral("‚")}},
        {QStringLiteral("1"), {QStringLiteral("¹"), QStringLiteral("½"), QStringLiteral("⅓"), QStringLiteral("¼"), QStringLiteral("⅛")}},
        {QStringLiteral("2"), {QStringLiteral("²"), QStringLiteral("⅔"), QStringLiteral("½")}},
        {QStringLiteral("3"), {QStringLiteral("³"), QStringLiteral("¾"), QStringLiteral("⅜")}},
        {QStringLiteral("x"), {QStringLiteral("×"), QStringLiteral("✕"), QStringLiteral("✖")}},
        {QStringLiteral("*"), {QStringLiteral("★"), QStringLiteral("☆"), QStringLiteral("✦"), QStringLiteral("•"), QStringLiteral("※")}}
    };
    const QString key = ch.left(1).toLower();
    for (const auto &entry : table) {
        if (key.isEmpty() || entry.first == key) {
            for (const QString &alt : entry.second) addIfSupported(alt);
        }
    }
    return out;
}

void Backend::insertGlyphAt(const QString &text, int at, int removeLen) {
    if (text.isEmpty()) return;
    if (!firstSelectedText()) {
        setStatus(tr("Select a text object to insert a glyph"));
        return;
    }
    if (at < 0) {
        insertGlyph(text);
        return;
    }
    forEachSelectedText([&](TextData &t) {
        const int pos = std::clamp(at, 0, int(t.text.size()));
        const int del = std::clamp(removeLen, 0, int(t.text.size()) - pos);
        t.editText(pos, del, text);
    }, tr("Insert Glyph"));
}
