#include "backend.h"
#include "core/commands.h"
#include "core/document.h"
#include "core/effects.h"
#include <QSettings>
#include <QtMath>
#include <algorithm>
#include <cmath>

// ── Dimension Tool (Technical Callouts: Linear, Radial, Angular) ─────────

static std::unique_ptr<Node> makeDimLine(Document *doc, const QString &name, const QPainterPath &path, const QColor &col, qreal width = 1.0) {
    auto n = std::make_unique<Node>(NodeType::Path);
    n->id = doc->nextId(QStringLiteral("dim"));
    n->name = name;
    n->path = PathData::fromPainterPath(path);
    n->style.fill = Paint::none();
    n->style.stroke.paint = Paint::solid(col);
    n->style.stroke.width = width;
    n->style.stroke.cap = Qt::RoundCap;
    n->style.stroke.join = Qt::RoundJoin;
    return n;
}

static std::unique_ptr<Node> makeDimArrow(Document *doc, const QPointF &tip, const QPointF &dirUnit, const QColor &col, qreal size = 7.0) {
    const QPointF perp(-dirUnit.y(), dirUnit.x());
    QPainterPath p;
    p.moveTo(tip);
    p.lineTo(tip - dirUnit * size + perp * (size * 0.38));
    p.lineTo(tip - dirUnit * size - perp * (size * 0.38));
    p.closeSubpath();
    auto n = std::make_unique<Node>(NodeType::Path);
    n->id = doc->nextId(QStringLiteral("dim"));
    n->name = QStringLiteral("Arrow");
    n->path = PathData::fromPainterPath(p);
    n->style.fill = Paint::solid(col);
    n->style.stroke.paint = Paint::none();
    return n;
}

static std::unique_ptr<Node> makeDimLabel(Document *doc, const QPointF &pos, const QString &text, const QColor &col) {
    auto t = std::make_unique<Node>(NodeType::Text);
    t->id = doc->nextId(QStringLiteral("dimt"));
    t->name = QStringLiteral("Measurement");
    t->text.kind = TextData::Point;
    t->text.text = text;
    t->text.size = 11.0;
    t->text.anchor = QStringLiteral("middle");
    t->text.pos = pos;
    t->style.fill = Paint::solid(col);
    t->style.stroke.paint = Paint::none();
    return t;
}

static QString encodeDimParams(const QList<qreal> &params) {
    QStringList parts;
    parts.reserve(params.size());
    for (qreal v : params) parts << QString::number(v, 'f', 3);
    return parts.join(QLatin1Char(','));
}

bool Backend::parseDimensionParams(const Node *g, QString *kindOut, QList<qreal> *paramsOut) {
    if (!g || g->type != NodeType::Group) return false;
    const QString kind = g->extraAttrs.value(QStringLiteral("omavector:dimension"));
    const QString raw = g->extraAttrs.value(QStringLiteral("omavector:dim-params"));
    if (kind.isEmpty() || raw.isEmpty()) return false;
    const QStringList parts = raw.split(QLatin1Char(','));
    QList<qreal> vals;
    vals.reserve(parts.size());
    for (const QString &p : parts) {
        bool ok = false;
        const qreal v = p.trimmed().toDouble(&ok);
        if (!ok || !std::isfinite(v)) return false;
        vals << v;
    }
    const int need = kind == QLatin1String("linear") ? 5 : kind == QLatin1String("radial") ? 4 : kind == QLatin1String("angular") ? 7 : 0;
    if (need == 0 || vals.size() < need) return false;
    if (kindOut) *kindOut = kind;
    if (paramsOut) *paramsOut = vals;
    return true;
}

bool Backend::rebuildDimensionGroup(Node *g, const QString &kind, const QList<qreal> &params) const {
    if (!m_doc || !g || g->type != NodeType::Group) return false;
    const QColor col(0x1E, 0x29, 0x3B);
    if (kind == QLatin1String("linear")) {
        if (params.size() < 5) return false;
        const QPointF p1(params[0], params[1]), p2(params[2], params[3]);
        const qreal offset = params[4];
        const QPointF d = p2 - p1;
        const qreal len = std::hypot(d.x(), d.y());
        if (len < 1e-3) return false;
        const QPointF u = d / len;
        const QPointF n(-u.y(), u.x());
        const QPointF q1 = p1 + n * offset;
        const QPointF q2 = p2 + n * offset;
        const QPointF extOver = n * (offset >= 0 ? 5.0 : -5.0);
        const qreal uVal = len / std::max<qreal>(unitScale(), 1e-6);
        const QString label = QStringLiteral("%1 %2").arg(uVal, 0, 'f', std::clamp(unitDecimals(), 0, 3)).arg(unitLabel());
        g->name = QStringLiteral("Dimension (%1)").arg(label);
        g->extraAttrs.insert(QStringLiteral("omavector:dimension"), QStringLiteral("linear"));
        g->extraAttrs.insert(QStringLiteral("omavector:dim-params"), encodeDimParams({p1.x(), p1.y(), p2.x(), p2.y(), offset}));
        g->children.clear();
        QPainterPath ext1; ext1.moveTo(p1); ext1.lineTo(q1 + extOver);
        QPainterPath ext2; ext2.moveTo(p2); ext2.lineTo(q2 + extOver);
        QPainterPath shaft; shaft.moveTo(q1); shaft.lineTo(q2);
        g->appendChild(makeDimLine(m_doc, QStringLiteral("Ext 1"), ext1, col, 0.75));
        g->appendChild(makeDimLine(m_doc, QStringLiteral("Ext 2"), ext2, col, 0.75));
        g->appendChild(makeDimLine(m_doc, QStringLiteral("Shaft"), shaft, col, 1.0));
        g->appendChild(makeDimArrow(m_doc, q1, -u, col));
        g->appendChild(makeDimArrow(m_doc, q2, u, col));
        g->appendChild(makeDimLabel(m_doc, (q1 + q2) * 0.5 + n * (offset >= 0 ? 12.0 : -6.0), label, col));
        return true;
    }
    if (kind == QLatin1String("radial")) {
        if (params.size() < 4) return false;
        const QPointF c(params[0], params[1]);
        const qreal radius = std::max<qreal>(0.5, params[2]);
        const qreal angleDeg = params[3];
        const qreal rad = qDegreesToRadians(angleDeg);
        const QPointF dir(std::cos(rad), std::sin(rad));
        const QPointF edge = c + dir * radius;
        const QPointF tail = edge + dir * 24.0;
        const qreal uVal = radius / std::max<qreal>(unitScale(), 1e-6);
        const QString label = QStringLiteral("R %1 %2").arg(uVal, 0, 'f', std::clamp(unitDecimals(), 0, 3)).arg(unitLabel());
        g->name = QStringLiteral("Radial Dimension (%1)").arg(label);
        g->extraAttrs.insert(QStringLiteral("omavector:dimension"), QStringLiteral("radial"));
        g->extraAttrs.insert(QStringLiteral("omavector:dim-params"), encodeDimParams({c.x(), c.y(), radius, angleDeg}));
        g->children.clear();
        QPainterPath leader; leader.moveTo(c); leader.lineTo(tail);
        QPainterPath cross; cross.moveTo(c.x() - 4, c.y()); cross.lineTo(c.x() + 4, c.y()); cross.moveTo(c.x(), c.y() - 4); cross.lineTo(c.x(), c.y() + 4);
        g->appendChild(makeDimLine(m_doc, QStringLiteral("Center"), cross, col, 0.75));
        g->appendChild(makeDimLine(m_doc, QStringLiteral("Leader"), leader, col, 1.0));
        g->appendChild(makeDimArrow(m_doc, edge, dir, col));
        g->appendChild(makeDimLabel(m_doc, tail + QPointF(0, -6), label, col));
        return true;
    }
    if (kind == QLatin1String("angular")) {
        if (params.size() < 7) return false;
        const QPointF v(params[0], params[1]), p1(params[2], params[3]), p2(params[4], params[5]);
        const qreal a1 = std::atan2(p1.y() - v.y(), p1.x() - v.x());
        const qreal a2 = std::atan2(p2.y() - v.y(), p2.x() - v.x());
        qreal sweep = qRadiansToDegrees(a2 - a1);
        while (sweep <= -180.0) sweep += 360.0;
        while (sweep > 180.0) sweep -= 360.0;
        const qreal r = std::max<qreal>(12.0, params[6]);
        const QString label = QStringLiteral("%1°").arg(std::abs(sweep), 0, 'f', 1);
        g->name = QStringLiteral("Angular Dimension (%1)").arg(label);
        g->extraAttrs.insert(QStringLiteral("omavector:dimension"), QStringLiteral("angular"));
        g->extraAttrs.insert(QStringLiteral("omavector:dim-params"), encodeDimParams({v.x(), v.y(), p1.x(), p1.y(), p2.x(), p2.y(), r}));
        g->children.clear();
        QPainterPath rays;
        rays.moveTo(v); rays.lineTo(v + QPointF(std::cos(a1), std::sin(a1)) * (r + 10));
        rays.moveTo(v); rays.lineTo(v + QPointF(std::cos(a2), std::sin(a2)) * (r + 10));
        QPainterPath arc;
        const int steps = 24;
        for (int i = 0; i <= steps; ++i) {
            const qreal ang = a1 + qDegreesToRadians(sweep) * (qreal(i) / steps);
            const QPointF pt = v + QPointF(std::cos(ang), std::sin(ang)) * r;
            if (i == 0) arc.moveTo(pt); else arc.lineTo(pt);
        }
        const qreal midAng = a1 + qDegreesToRadians(sweep * 0.5);
        g->appendChild(makeDimLine(m_doc, QStringLiteral("Rays"), rays, col, 0.75));
        g->appendChild(makeDimLine(m_doc, QStringLiteral("Arc"), arc, col, 1.0));
        g->appendChild(makeDimLabel(m_doc, v + QPointF(std::cos(midAng), std::sin(midAng)) * (r + 14.0), label, col));
        return true;
    }
    return false;
}

bool Backend::updateDimensionParams(const QString &id, const QVariantList &params) {
    if (!m_doc) return false;
    Node *g = m_doc->find(id);
    QString kind;
    QList<qreal> cur;
    if (!parseDimensionParams(g, &kind, &cur)) return false;
    QList<qreal> next;
    next.reserve(params.size());
    for (const QVariant &v : params) {
        bool ok = false;
        const qreal d = v.toDouble(&ok);
        if (!ok || !std::isfinite(d)) return false;
        next << d;
    }
    auto repl = g->clone();
    if (!rebuildDimensionGroup(repl.get(), kind, next)) return false;
    m_doc->undoStack()->push(new ReplaceNodeCommand(m_doc, id, std::move(repl), QStringLiteral("Edit Dimension")));
    return true;
}

QString Backend::addLinearDimension(qreal x1, qreal y1, qreal x2, qreal y2, qreal offset) {
    if (!m_doc) return QString();
    auto g = std::make_unique<Node>(NodeType::Group);
    g->id = m_doc->nextId(QStringLiteral("dimension"));
    if (!rebuildDimensionGroup(g.get(), QStringLiteral("linear"), {x1, y1, x2, y2, offset})) return QString();
    const QString label = g->name;
    const QString id = addShape(std::move(g), QStringLiteral("Add Linear Dimension"));
    selectIds({id});
    setStatus(tr("Added %1").arg(label));
    return id;
}

QString Backend::addRadialDimension(qreal cx, qreal cy, qreal radius, qreal angleDeg) {
    if (!m_doc || radius < 0.5) return QString();
    auto g = std::make_unique<Node>(NodeType::Group);
    g->id = m_doc->nextId(QStringLiteral("dimension"));
    if (!rebuildDimensionGroup(g.get(), QStringLiteral("radial"), {cx, cy, radius, angleDeg})) return QString();
    const QString label = g->name;
    const QString id = addShape(std::move(g), QStringLiteral("Add Radial Dimension"));
    selectIds({id});
    setStatus(tr("Added %1").arg(label));
    return id;
}

QString Backend::addAngularDimension(qreal vx, qreal vy, qreal x1, qreal y1, qreal x2, qreal y2, qreal arcRadius) {
    if (!m_doc) return QString();
    auto g = std::make_unique<Node>(NodeType::Group);
    g->id = m_doc->nextId(QStringLiteral("dimension"));
    if (!rebuildDimensionGroup(g.get(), QStringLiteral("angular"), {vx, vy, x1, y1, x2, y2, arcRadius})) return QString();
    const QString label = g->name;
    const QString id = addShape(std::move(g), QStringLiteral("Add Angular Dimension"));
    selectIds({id});
    setStatus(tr("Added %1").arg(label));
    return id;
}

QString Backend::addDimensionForSelection(const QString &kind) {
    if (!m_doc) return QString();
    const auto sel = selectedNodes();
    if (sel.empty()) return QString();
    QRectF box;
    for (const Node *n : sel) box = box.united(n->worldBounds());
    if (!box.isValid() || box.isEmpty()) return QString();
    if (kind == QLatin1String("radial"))
        return addRadialDimension(box.center().x(), box.center().y(), std::min(box.width(), box.height()) * 0.5, -35.0);
    if (kind == QLatin1String("angular"))
        return addAngularDimension(box.bottomLeft().x(), box.bottomLeft().y(), box.bottomRight().x(), box.bottomRight().y(), box.topRight().x(), box.topRight().y(), std::min(box.width(), box.height()) * 0.45);
    if (kind == QLatin1String("height"))
        return addLinearDimension(box.right(), box.top(), box.right(), box.bottom(), -22.0);
    return addLinearDimension(box.left(), box.top(), box.right(), box.top(), -22.0);
}

// ── Width Profile Presets & Bristle Brush ────────────────────────────────

static QList<QPointF> builtInProfile(const QString &name) {
    if (name == QLatin1String("taper-both")) return {{0.0, 0.05}, {0.5, 1.4}, {1.0, 0.05}};
    if (name == QLatin1String("taper-end")) return {{0.0, 1.2}, {0.7, 0.7}, {1.0, 0.05}};
    if (name == QLatin1String("taper-start")) return {{0.0, 0.05}, {0.3, 0.7}, {1.0, 1.2}};
    if (name == QLatin1String("bulge")) return {{0.0, 0.4}, {0.25, 1.3}, {0.5, 0.6}, {0.75, 1.3}, {1.0, 0.4}};
    if (name == QLatin1String("double-wave")) return {{0.0, 0.1}, {0.2, 1.2}, {0.5, 0.3}, {0.8, 1.2}, {1.0, 0.1}};
    if (name == QLatin1String("wedge")) return {{0.0, 1.6}, {1.0, 0.05}};
    return {};
}

QStringList Backend::widthProfilePresets() const {
    QStringList out{QStringLiteral("uniform"), QStringLiteral("taper-both"), QStringLiteral("taper-end"),
                    QStringLiteral("taper-start"), QStringLiteral("bulge"), QStringLiteral("double-wave"), QStringLiteral("wedge")};
    QSettings st;
    st.beginGroup(QStringLiteral("widthProfiles"));
    for (const QString &k : st.childKeys()) if (!out.contains(k)) out << k;
    st.endGroup();
    return out;
}

QString Backend::selectionWidthProfile() const {
    for (const Node *n : selectedNodes()) {
        if (!n->style.stroke.variable()) return QStringLiteral("uniform");
        for (const QString &p : widthProfilePresets()) {
            if (p == QLatin1String("uniform")) continue;
            if (n->style.stroke.profile == builtInProfile(p)) return p;
        }
        return QStringLiteral("custom");
    }
    return QStringLiteral("uniform");
}

void Backend::applyWidthProfilePreset(const QString &preset) {
    if (!m_doc) return;
    QList<QPointF> prof = builtInProfile(preset);
    if (prof.isEmpty() && preset != QLatin1String("uniform")) {
        QSettings st;
        const QString raw = st.value(QStringLiteral("widthProfiles/") + preset).toString();
        for (const QString &part : raw.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
            const QStringList xy = part.split(QLatin1Char(','));
            if (xy.size() == 2) prof << QPointF(xy[0].toDouble(), xy[1].toDouble());
        }
    }
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || !n->isShape()) continue;
        NodeProps after = n->props();
        after.style.stroke.profile = prof;
        if (after.style.stroke.paint.kind == Paint::None) {
            after.style.stroke.paint = Paint::solid(Qt::black);
            if (after.style.stroke.width <= 0) after.style.stroke.width = 4.0;
        }
        if (after != n->props()) changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Width Profile")));
    setStatus(tr("Applied width profile “%1”").arg(preset));
}

void Backend::saveCustomWidthProfile(const QString &name) {
    // A "/" would nest the settings key and a built-in's name would be shadowed: neither is ever listed.
    QString key = name.trimmed();
    key.replace(QLatin1Char('/'), QLatin1Char('-')).replace(QLatin1Char('\\'), QLatin1Char('-'));
    if (key.isEmpty()) return;
    if (key == QLatin1String("uniform") || key == QLatin1String("custom") || !builtInProfile(key).isEmpty()) key += QStringLiteral("-custom");
    for (const Node *n : selectedNodes()) {
        if (!n->style.stroke.variable()) continue;
        QStringList enc;
        for (const QPointF &pt : n->style.stroke.profile)
            enc << QStringLiteral("%1,%2").arg(pt.x(), 0, 'f', 4).arg(pt.y(), 0, 'f', 4);
        QSettings st;
        st.setValue(QStringLiteral("widthProfiles/") + key, enc.join(QLatin1Char(';')));
        emit prefsChanged();
        setStatus(tr("Saved custom width profile “%1”").arg(key));
        return;
    }
}

bool Backend::selectionHasBristle() const {
    for (const Node *n : selectedNodes())
        if (n && n->brush.kind == QLatin1String("bristle")) return true;
    return false;
}

void Backend::applyBristleBrush(int bristles, qreal width, qreal thickness) {
    if (!m_doc) return;
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || !n->isShape()) continue;
        NodeProps after = n->props();
        after.brush.kind = QStringLiteral("bristle");
        after.brush.symbol.clear();
        after.brush.size = std::clamp<qreal>(width, 2.0, 200.0);
        after.brush.spacing = std::clamp(bristles, 3, 25);
        after.brush.rotation = std::clamp<qreal>(thickness * 100.0, 10.0, 100.0);
        if (after.style.stroke.paint.kind == Paint::None) after.style.stroke.paint = Paint::solid(Qt::black);
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Apply Bristle Brush")));
    setStatus(tr("Applied Bristle Brush (%1 bristles)").arg(std::clamp(bristles, 3, 25)));
}

void Backend::removeBristleBrush() {
    if (!m_doc) return;
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || n->brush.kind != QLatin1String("bristle")) continue;
        NodeProps after = n->props();
        after.brush = {};
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Remove Bristle Brush")));
}

// ── Artboard Commands & Mockup Surface Wrapping ─────────────────────────

// The artboard a fit acts on when none is named: the one holding most of the
// selection, else the nearest to it, else the first.
static int artboardForBounds(const QList<Artboard> &boards, const QRectF &bounds) {
    if (!bounds.isValid() || bounds.isEmpty()) return 0;
    int best = 0;
    qreal bestArea = 0, bestDist = -1;
    for (int i = 0; i < boards.size(); ++i) {
        const QRectF hit = boards[i].rect.intersected(bounds);
        const qreal area = hit.isValid() ? hit.width() * hit.height() : 0;
        const QPointF d = boards[i].rect.center() - bounds.center();
        const qreal dist = d.x() * d.x() + d.y() * d.y();
        if (area > bestArea || (bestArea <= 0 && area <= 0 && (bestDist < 0 || dist < bestDist))) { best = i; bestArea = std::max(bestArea, area); bestDist = dist; }
    }
    return best;
}

static bool usableArtboardRect(const QRectF &r) {
    return std::isfinite(r.x()) && std::isfinite(r.y()) && std::isfinite(r.width()) && std::isfinite(r.height()) && r.width() >= 1.0 && r.height() >= 1.0;
}

bool Backend::fitArtboardToArtwork(int index, qreal margin) {
    if (!m_doc || m_doc->artboards.isEmpty() || !m_doc->root()) return false;
    QRectF selBounds;
    for (const Node *n : selectedNodes()) {
        const QRectF b = n->worldBounds();
        if (b.isValid() && !b.isEmpty()) selBounds = selBounds.united(b);
    }
    const int idx = (index >= 0 && index < m_doc->artboards.size()) ? index : artboardForBounds(m_doc->artboards, selBounds);
    std::vector<Node *> all;
    m_doc->root()->collect(all);
    QRectF bounds;
    for (const Node *n : all) {
        if (!n || n->isContainer() || !n->visible || n->isGuide) continue;
        const QRectF b = n->worldBounds();
        if (b.isValid() && !b.isEmpty()) bounds = bounds.united(b);
    }
    if (!bounds.isValid() || bounds.isEmpty()) return false;
    bounds.adjust(-margin, -margin, margin, margin);
    if (!usableArtboardRect(bounds)) { setStatus(tr("That margin leaves no artboard to fit")); return false; }
    QList<Artboard> after = m_doc->artboards;
    after[idx].rect = bounds;
    m_doc->undoStack()->push(new SetArtboardsCommand(m_doc, after, QStringLiteral("Fit Artboard to Artwork")));
    setStatus(tr("Fitted artboard to artwork bounds"));
    return true;
}

bool Backend::fitArtboardToSelection(int index, qreal margin) {
    if (!m_doc || m_doc->artboards.isEmpty()) return false;
    const auto sel = selectedNodes();
    if (sel.empty()) return false;
    QRectF bounds;
    for (const Node *n : sel) {
        const QRectF b = n->worldBounds();
        if (b.isValid() && !b.isEmpty()) bounds = bounds.united(b);
    }
    if (!bounds.isValid() || bounds.isEmpty()) return false;
    const int idx = (index >= 0 && index < m_doc->artboards.size()) ? index : artboardForBounds(m_doc->artboards, bounds);
    bounds.adjust(-margin, -margin, margin, margin);
    if (!usableArtboardRect(bounds)) { setStatus(tr("That margin leaves no artboard to fit")); return false; }
    QList<Artboard> after = m_doc->artboards;
    after[idx].rect = bounds;
    m_doc->undoStack()->push(new SetArtboardsCommand(m_doc, after, QStringLiteral("Fit Artboard to Selection")));
    setStatus(tr("Fitted artboard to selection bounds"));
    return true;
}

int Backend::convertSelectionToArtboards() {
    if (!m_doc) return 0;
    const auto sel = selectedNodes();
    if (sel.empty()) return 0;
    QList<Artboard> after = m_doc->artboards;
    int added = 0;
    for (const Node *n : sel) {
        const QRectF b = n->worldBounds();
        if (!b.isValid() || b.width() < 2.0 || b.height() < 2.0) continue;
        Artboard ab;
        const auto idTaken = [&](const QString &id) { for (const Artboard &o : after) if (o.id == id) return true; return false; };
        int serial = int(after.size()) + 1;
        while (idTaken(QStringLiteral("ab-%1").arg(serial))) ++serial;
        ab.id = QStringLiteral("ab-%1").arg(serial);
        ab.name = n->name.isEmpty() ? QStringLiteral("Artboard %1").arg(after.size() + 1) : n->name;
        ab.rect = b;
        after << ab;
        ++added;
    }
    if (added == 0) return 0;
    m_doc->undoStack()->push(new SetArtboardsCommand(m_doc, after, QStringLiteral("Convert to Artboards")));
    setStatus(tr("Created %1 artboard(s) from selection").arg(added));
    return added;
}

bool Backend::makeMockup(const QString &surfacePreset) {
    if (!m_doc) return false;
    const auto sel = selectedNodes();
    if (sel.empty()) return false;

    // If 2+ objects are selected and one is an Image (the mockup photo), fit the artwork onto the photo's inner surface.
    Node *surface = nullptr;
    QList<Node *> artwork;
    if (sel.size() >= 2) {
        for (Node *n : sel) {
            if (!surface && n->type == NodeType::Image) surface = n;
            else artwork << n;
        }
        if (!surface) { surface = sel.front(); artwork.clear(); for (size_t i = 1; i < sel.size(); ++i) artwork << sel[i]; }
    } else {
        artwork << sel.front();
    }
    if (artwork.isEmpty()) return false;

    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : artwork) {
        if (!n || n->effectivelyLocked() || !n->isShape()) continue;
        const QRectF localBox = n->localPath().controlPointRect();
        if (localBox.width() < 1e-3 || localBox.height() < 1e-3) continue;
        MeshGradient mesh = MeshGradient::grid(localBox, 1, 1, Qt::white);
        const qreal w = localBox.width(), h = localBox.height();
        if (surfacePreset == QLatin1String("cylinder-mug")) {
            // Cylindrical bow: middle arches downward/outward gently like a wrapped mug label
            mesh.hEdges[0].h1 += QPointF(0, h * 0.14);
            mesh.hEdges[0].h2 += QPointF(0, h * 0.14);
            mesh.hEdges[1].h1 += QPointF(0, h * 0.14);
            mesh.hEdges[1].h2 += QPointF(0, h * 0.14);
            mesh.corners[0].pos += QPointF(w * 0.06, 0);
            mesh.corners[1].pos += QPointF(-w * 0.06, 0);
            mesh.corners[2].pos += QPointF(w * 0.06, 0);
            mesh.corners[3].pos += QPointF(-w * 0.06, 0);
        } else if (surfacePreset == QLatin1String("curved-poster")) {
            mesh.vEdges[0].h1 += QPointF(-w * 0.10, 0);
            mesh.vEdges[0].h2 += QPointF(w * 0.08, 0);
            mesh.vEdges[1].h1 += QPointF(-w * 0.08, 0);
            mesh.vEdges[1].h2 += QPointF(w * 0.10, 0);
        } else if (surfacePreset == QLatin1String("tshirt-drape")) {
            mesh.hEdges[0].h1 += QPointF(0, -h * 0.06);
            mesh.hEdges[0].h2 += QPointF(0, h * 0.07);
            mesh.hEdges[1].h1 += QPointF(0, h * 0.08);
            mesh.hEdges[1].h2 += QPointF(0, -h * 0.05);
        } else {
            // perspective-card
            mesh.corners[0].pos += QPointF(w * 0.12, h * 0.06);
            mesh.corners[1].pos += QPointF(-w * 0.08, 0);
            mesh.corners[3].pos += QPointF(w * 0.06, -h * 0.06);
        }

        NodeProps after = n->props();
        after.style.effects.removeIf([](const Effect &e) { return e.type == QLatin1String("envelope"); });
        Effect env = Effects::make(QStringLiteral("envelope"));
        Effects::setEnvelopeMesh(env, mesh);
        after.style.effects.append(env);
        // Remember what the wrap replaces so Release Mockup can put it back; a re-wrap keeps the first record.
        if (surface && !after.extraAttrs.contains(QStringLiteral("omavector:mockup-blend"))) {
            const QTransform t = n->transform;
            after.extraAttrs.insert(QStringLiteral("omavector:mockup-blend"), n->style.blend.isEmpty() ? QStringLiteral("normal") : n->style.blend);
            after.extraAttrs.insert(QStringLiteral("omavector:mockup-transform"), QStringLiteral("%1 %2 %3 %4 %5 %6").arg(t.m11(), 0, 'g', 12).arg(t.m12(), 0, 'g', 12).arg(t.m21(), 0, 'g', 12).arg(t.m22(), 0, 'g', 12).arg(t.dx(), 0, 'g', 12).arg(t.dy(), 0, 'g', 12));
        }
        if (surface) {
            // Center & fit artwork onto the mockup surface's central 55% area with Multiply blend so lighting shines through.
            const QRectF sb = surface->worldBounds();
            const QRectF ab = n->worldBounds();
            if (sb.isValid() && ab.isValid() && ab.width() > 1e-3 && ab.height() > 1e-3) {
                const qreal fitScale = std::min((sb.width() * 0.55) / ab.width(), (sb.height() * 0.55) / ab.height());
                const QPointF ac = ab.center(), sc = sb.center();
                QTransform move;
                move.translate(sc.x(), sc.y());
                move.scale(fitScale, fitScale);
                move.translate(-ac.x(), -ac.y());
                const QTransform parentInv = n->parent ? n->parent->worldTransform().inverted() : QTransform();
                after.transform = (n->worldTransform() * move) * parentInv;
            }
            after.style.blend = QStringLiteral("multiply");
        }
        after.extraAttrs.insert(QStringLiteral("omavector:mockup"), surfacePreset);
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return false;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Wrap Mockup Surface")));
    setStatus(tr("Wrapped artwork onto %1 mockup surface").arg(surfacePreset));
    return true;
}

void Backend::releaseMockup() {
    if (!m_doc) return;
    QList<SetManyPropsCommand::Change> changes;
    for (Node *n : selectedNodes()) {
        if (!n || n->effectivelyLocked() || !n->extraAttrs.contains(QStringLiteral("omavector:mockup"))) continue;
        NodeProps after = n->props();
        after.style.effects.removeIf([](const Effect &e) { return e.type == QLatin1String("envelope"); });
        // Only a wrap onto a photo changed the blend mode and the placement; put both back as they were.
        if (after.extraAttrs.contains(QStringLiteral("omavector:mockup-blend"))) {
            const QString blend = after.extraAttrs.take(QStringLiteral("omavector:mockup-blend"));
            after.style.blend = blend == QLatin1String("normal") ? QString() : blend;
        }
        if (after.extraAttrs.contains(QStringLiteral("omavector:mockup-transform"))) {
            const QStringList m = after.extraAttrs.take(QStringLiteral("omavector:mockup-transform")).split(QLatin1Char(' '), Qt::SkipEmptyParts);
            bool ok = m.size() == 6;
            double v[6] = {1, 0, 0, 1, 0, 0};
            for (int i = 0; ok && i < 6; ++i) { v[i] = m[i].toDouble(&ok); ok = ok && std::isfinite(v[i]); }
            if (ok) after.transform = QTransform(v[0], v[1], v[2], v[3], v[4], v[5]);
        }
        after.extraAttrs.remove(QStringLiteral("omavector:mockup"));
        changes.append({n->id, n->props(), after});
    }
    if (changes.isEmpty()) return;
    m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, QStringLiteral("Release Mockup")));
    setStatus(tr("Released mockup warp"));
}
