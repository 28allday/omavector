#include "backend.h"
#include "core/effects.h"
#include "core/renderer.h"
#include "core/pdfblend.h"
#include "color/colorpipeline.h"
#include <QBuffer>
#include <QPointer>
#include <QUuid>
#include <algorithm>

namespace {
QString colorKey(const QColor &c) { return c.toRgb().name(QColor::HexRgb); }
struct Change { QString id; NodeProps before, after; };
struct Reference { QString id; QMap<QString, QString> parts; };

// Snapshot native values directly: no SVG rounding, font relayout through an
// importer, or sharing of mutable definition owners with the real document.
std::unique_ptr<Document> snapshot(const Document &source) {
    auto d = std::make_unique<Document>();
    d->root()->setProps(source.root()->props());
    d->root()->children.clear();
    for (const auto &n : source.root()->children) d->root()->appendChild(n->clone());
    d->artboards = source.artboards;
    d->gradients = source.gradients;
    d->globalColors = source.globalColors;
    d->foreignIds = source.foreignIds;
    d->colorProfile = source.colorProfile; d->colorConfig = source.colorConfig; d->colorConfigHash = source.colorConfigHash;
    d->assetBaseDir = source.resourceBaseDir(); d->filePath = source.filePath;
    for (auto it = source.symbols.cbegin(); it != source.symbols.cend(); ++it) d->symbols.insert(it.key(), it->deepCopy());
    for (auto it = source.patterns.cbegin(); it != source.patterns.cend(); ++it) d->patterns.insert(it.key(), it->deepCopy());
    for (auto it = source.clips.cbegin(); it != source.clips.cend(); ++it) d->clips.insert(it.key(), it->deepCopy());
    d->claimDefs();
    return d;
}

class Plan {
    const Document &doc;
    QMap<QString, QColor> replacements;
    QSet<QString> active, reserved;
    QMap<QString, Reference> references;
    int serial = 0, visits = 0;

    QString freshId() {
        QString id;
        do { id = QStringLiteral("recolor%1").arg(++serial); } while (doc.idInUse(id) || reserved.contains(id));
        reserved.insert(id); return id;
    }
    void color(QColor &c) {
        if (!c.isValid() || c.alphaF() <= 0) return;
        const QString key = colorKey(c);
        ++palette[key];
        if (palette.size() > 4096) { error = Backend::tr("Select artwork with at most 4096 colours."); return; }
        const auto it = replacements.constFind(key);
        if (it == replacements.cend() || colorKey(*it) == key) return;
        QColor next = *it; next.setAlphaF(c.alphaF()); c = next;
    }
    void effects(QList<Effect> &list) { for (Effect &e : list) if (Effects::hasColor(e.type)) color(e.color); }
    void paint(Paint &p, int depth) {
        if (p.kind == Paint::Color) {
            const QColor before = p.color; color(p.color);
            if (before != p.color) p.global.clear();
        } else if (p.isGradient()) {
            const auto before = p.stops;
            for (GradientStop &s : p.stops) color(s.color);
            if (before != p.stops) p.ref.clear(); // never rewrite a shared gradient definition
        } else if (p.isMesh()) {
            const auto before = p.mesh.corners;
            for(int i=0;i<p.mesh.corners.size();++i){QColor desired=p.mesh.corners[i].color;color(desired);if(desired!=p.mesh.corners[i].color && !PdfBlend::setMeshColor(p,i,desired,doc.defsXml,&error))return;}
            if (before != p.mesh.corners) p.ref.clear();
        } else if (p.isFreeform()) {
            const auto before=p.freeform.points;
            for (auto &point : p.freeform.points) color(point.color);
            if (before!=p.freeform.points) p.ref.clear();
        } else if (p.isPattern()) p.ref = reference(QStringLiteral("pattern:"), p.ref, depth).id;
        else if (p.kind == Paint::Reference) foreign = true;
    }
    void style(Style &s, bool own, int depth) {
        if (own) { paint(s.fill, depth); paint(s.stroke.paint, depth); }
        effects(s.effects); effects(s.fillEffects); effects(s.strokeEffects);
        for (AppearanceItem &a : s.extras) { paint(a.activePaint(), depth); effects(a.effects); }
    }
    // A copied definition needs fresh part ids as well as its own id. Keep
    // in-definition clones, text baselines and instance overrides connected.
    QMap<QString, QString> renameTree(Node *root) {
        QMap<QString, QString> ids;
        std::vector<Node *> nodes{root}; root->collect(nodes);
        for (Node *n : nodes) if (!n->id.isEmpty()) ids.insert(n->id, freshId());
        for (Node *n : nodes) {
            n->id = ids.value(n->id, n->id);
            if (n->href.startsWith('#') && ids.contains(n->href.mid(1))) n->href = '#' + ids.value(n->href.mid(1));
            n->text.pathRef = ids.value(n->text.pathRef, n->text.pathRef);
            n->text.linkNext = ids.value(n->text.linkNext, n->text.linkNext);
            n->text.linkPrev = ids.value(n->text.linkPrev, n->text.linkPrev);
            QMap<QString, NodeProps::PartOverride> overrides;
            for (auto it = n->overrides.cbegin(); it != n->overrides.cend(); ++it) overrides.insert(ids.value(it.key(), it.key()), it.value());
            n->overrides = overrides;
        }
        return ids;
    }
    Reference reference(const QString &kind, const QString &id, int depth) {
        if (id.isEmpty()) return {id, {}};
        const QString key = kind + id;
        if (references.contains(key)) return references.value(key);
        if (depth >= 64 || active.contains(key)) { error = Backend::tr("This selection contains cyclic or excessively nested artwork references."); return {id, {}}; }
        active.insert(key);
        std::shared_ptr<Node> content;
        SymbolDef symbol; PatternDef pattern;
        if (kind == QLatin1String("pattern:") && doc.patterns.contains(id)) { pattern = doc.patterns.value(id).deepCopy(); content = pattern.content; }
        else if (kind == QLatin1String("symbol:") && doc.symbols.contains(id)) { symbol = doc.symbols.value(id).deepCopy(); content = symbol.content; }
        else if (kind == QLatin1String("clone:")) {
            if (const Node *n = doc.findReferencedNode(id)) {
                symbol.content = std::make_shared<Node>(NodeType::Group);
                symbol.content->appendChild(n->clone()); content = symbol.content;
            }
        }
        Reference out{id, {}};
        if (content) {
            const bool changed = tree(content.get(), depth + 1, false);
            if (changed && error.isEmpty()) {
                std::vector<Node *> nodes{content.get()}; content->collect(nodes);
                if (std::any_of(nodes.cbegin(), nodes.cend(), [](const Node *n) { return n->type == NodeType::Unknown; })) {
                    error = Backend::tr("This shared artwork contains unsupported SVG content. Expand or simplify it before recolouring.");
                    active.remove(key); return out;
                }
                out.id = freshId(); out.parts = renameTree(content.get());
                // Overrides on an outer instance can address a part inside
                // a nested symbol. Carry those renamed ids up to the caller.
                for (const auto &ref : references) for (auto it = ref.parts.cbegin(); it != ref.parts.cend(); ++it)
                    out.parts.insert(it.key(), it.value());
                if (kind == QLatin1String("pattern:")) patterns.insert(out.id, pattern);
                else {
                    symbol.content->name = symbol.content->name.isEmpty() ? Backend::tr("Recoloured artwork") : Backend::tr("%1 (recoloured)").arg(symbol.content->name);
                    symbols.insert(out.id, symbol);
                }
            }
        } else foreign = true;
        active.remove(key); references.insert(key, out); return out;
    }
    bool tree(Node *n, int depth, bool inDocument) {
        if (!n || n->locked) return false;
        if (++visits > 200000 || depth >= 128) { error = Backend::tr("This selection is too complex to recolour in one operation."); return false; }
        if (n->type == NodeType::Unknown) { foreign = true; return false; }
        const NodeProps before = n->props();
        style(n->style, n->hasOwnStyle() && n->type != NodeType::Image, depth);
        if (n->type == NodeType::Image) pixels = true;
        if (n->type == NodeType::Text) {
            for (TextRun &run : n->text.runs) if (run.props.contains(QStringLiteral("fill"))) {
                QColor c(run.props.value(QStringLiteral("fill")).toString()); const QColor old = c; color(c);
                if (c != old) run.props.insert(QStringLiteral("fill"), c.name(c.alpha() == 255 ? QColor::HexRgb : QColor::HexArgb));
            }
            if (inDocument) {
                for (const QString &id : {n->text.linkNext, n->text.linkPrev})
                    if (!id.isEmpty() && !selected.contains(id)) error = Backend::tr("Select every frame of a linked text story before recolouring it.");
            }
        }
        if (n->isUse()) {
            if (n->tintAmount > 0) color(n->tint);
            const bool isSymbol = !n->symbolRef.isEmpty();
            const QString ref = isSymbol ? n->symbolRef : n->href.startsWith('#') ? n->href.mid(1) : QString();
            const Reference r = reference(isSymbol ? QStringLiteral("symbol:") : QStringLiteral("clone:"), ref, depth);
            if (r.id != ref) { n->symbolRef = r.id; n->href.clear(); }
            QMap<QString, NodeProps::PartOverride> overrides;
            for (auto it = n->overrides.cbegin(); it != n->overrides.cend(); ++it) {
                auto o = it.value(); if (o.fill) paint(*o.fill, depth); if (o.stroke) paint(*o.stroke, depth);
                overrides.insert(r.parts.value(it.key(), it.key()), o);
            }
            n->overrides = overrides;
        }
        if (n->brush.isValid() && !n->brush.symbol.isEmpty()) n->brush.symbol = reference(QStringLiteral("symbol:"), n->brush.symbol, depth).id;
        bool changed = n->props() != before;
        if (changed && inDocument) changes << Change{n->id, before, n->props()};
        for (const auto &c : n->children) changed = tree(c.get(), depth + 1, inDocument) || changed;
        return changed;
    }
public:
    QMap<QString, int> palette;
    QList<Change> changes;
    QMap<QString, SymbolDef> symbols;
    QMap<QString, PatternDef> patterns;
    QSet<QString> selected;
    QString error;
    bool pixels = false, foreign = false;
    Plan(const Document &d, const QStringList &roots, const QVariantMap &map) : doc(d) {
        for (auto it = map.cbegin(); it != map.cend(); ++it) {
            const QColor from(it.key()), to(it.value().toString());
            if (!from.isValid() || !to.isValid() || to.alpha() != 255) { error = Backend::tr("Enter an opaque replacement colour such as #336699. Existing transparency is preserved."); return; }
            replacements.insert(colorKey(from), to.toRgb());
        }
        for (const QString &id : roots) if (const Node *n = doc.find(id)) {
            std::vector<Node *> all{const_cast<Node *>(n)}; const_cast<Node *>(n)->collect(all);
            for (const Node *c : all) if (!c->effectivelyLocked()) selected.insert(c->id);
        }
        for (const QString &id : roots) if (const Node *n = doc.find(id)) {
            auto copy = n->clone(); tree(copy.get(), 0, true);
        }
        for (auto it = replacements.cbegin(); it != replacements.cend(); ++it)
            if (!palette.contains(it.key())) error = Backend::tr("The colour mapping no longer matches this selection. Reopen Recolour Artwork.");
    }
    void apply(Document &d) const {
        for (const auto &c : changes) if (Node *n = d.find(c.id)) n->setProps(c.after);
        for (auto it = symbols.cbegin(); it != symbols.cend(); ++it) d.symbols.insert(it.key(), it->deepCopy());
        for (auto it = patterns.cbegin(); it != patterns.cend(); ++it) d.patterns.insert(it.key(), it->deepCopy());
        d.claimDefs();
    }
};

class RecolorCommand : public QUndoCommand {
    Document *doc;
    QList<Change> changes;
    QMap<QString, SymbolDef> beforeSymbols, afterSymbols;
    QMap<QString, PatternDef> beforePatterns, afterPatterns;
    void apply(bool forward) {
        for (const auto &c : changes) if (Node *n = doc->find(c.id)) n->setProps(forward ? c.after : c.before);
        doc->symbols = forward ? afterSymbols : beforeSymbols;
        doc->patterns = forward ? afterPatterns : beforePatterns;
        doc->claimDefs(); SceneRenderer::clearTileCache(); doc->notifyStructureChanged();
    }
public:
    RecolorCommand(Document *d, const Plan &p) : QUndoCommand(Backend::tr("Recolour Artwork")), doc(d), changes(p.changes),
        beforeSymbols(d->symbols), afterSymbols(d->symbols), beforePatterns(d->patterns), afterPatterns(d->patterns) {
        for (auto it = p.symbols.cbegin(); it != p.symbols.cend(); ++it) afterSymbols.insert(it.key(), it->deepCopy());
        for (auto it = p.patterns.cbegin(); it != p.patterns.cend(); ++it) afterPatterns.insert(it.key(), it->deepCopy());
    }
    void undo() override { apply(false); }
    void redo() override { apply(true); }
};

// Retain the selected nodes' ancestors so masks, opacity and group effects
// appear in the preview. Referenced artwork resolves against the full snapshot.
std::unique_ptr<Node> previewTree(const Node *n, const QSet<QString> &roots) {
    if (roots.contains(n->id)) return n->clone();
    auto copy = std::make_unique<Node>(n->type); copy->setProps(n->props());
    for (const auto &c : n->children) if (auto child = previewTree(c.get(), roots)) copy->appendChild(std::move(child));
    return copy->children.empty() ? nullptr : std::move(copy);
}
QString previewImage(const Document &d, const QStringList &roots, const QRectF &bounds) {
    if (bounds.isEmpty()) return {};
    auto tree = previewTree(d.root(), QSet<QString>(roots.cbegin(), roots.cend()));
    if (!tree) return {};
    tree->owner = &d;
    const QSize size(720, 480);
    const qreal scale = std::min(680.0 / bounds.width(), 440.0 / bounds.height());
    if (!std::isfinite(scale) || scale <= 0) return {};
    RenderOptions opt; opt.drawArtboards = false; opt.checkerboard = false; opt.rootOverride = tree.get();
    opt.view = QTransform::fromTranslate(-bounds.center().x(), -bounds.center().y()) * QTransform::fromScale(scale, scale) * QTransform::fromTranslate(360, 240);
    QImage img(size, OmaColor::PaintFormat); img.fill(Qt::transparent);
    SceneRenderer::renderImage(img, d, opt, SceneRenderer::Engine::Qt);
    img = OmaColor::display(img, OmaColor::linearSpace(d.colorProfile)).convertToFormat(QImage::Format_ARGB32);
    QByteArray png; QBuffer buffer(&png); buffer.open(QIODevice::WriteOnly); img.save(&buffer, "PNG");
    return QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
}
}

struct RecolorWork {
    QPointer<Document> source;
    std::unique_ptr<Document> document;
    QString token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QStringList selection, roots;
    QRectF bounds;
    bool valid = true;
    QMetaObject::Connection changed;
    ~RecolorWork() { QObject::disconnect(changed); }
};

QVariantMap Backend::beginRecolorArtwork() {
    m_recolorWork.reset();
    if (m_doc->isolating() || editing() || scriptRunning() || nativeRunning())
        return {{"error", tr("Finish the current edit before recolouring artwork.")}};
    const QString colorError = OmaColor::validate(m_doc->colorConfig, m_doc->colorProfile, m_doc->colorConfigHash);
    if (!colorError.isEmpty()) return {{"error", colorError}};
    auto w = std::make_shared<RecolorWork>(); w->source = m_doc; w->selection = m_selection;
    for (Node *n : selectedNodes()) {
        if (n->effectivelyLocked() || !n->effectivelyVisible()) continue;
        bool covered = false;
        for (const Node *p = n->parent; p; p = p->parent) if (m_selection.contains(p->id)) { covered = true; break; }
        if (!covered) {
            w->roots << n->id;
            w->bounds = w->bounds.united(n->worldTransform().mapRect(SceneRenderer::visualLocalBounds(n)));
        }
    }
    if (w->roots.isEmpty()) return {{"error", tr("Select the artwork you want to recolour.")}};
    w->document = snapshot(*m_doc);
    Plan plan(*w->document, w->roots, {});
    if (!plan.error.isEmpty()) return {{"error", plan.error}};
    if (plan.palette.isEmpty()) return {{"error", tr("This selection has no editable vector colours. Trace pixel images first.")}};
    QVariantList rows;
    QList<QString> keys = plan.palette.keys();
    std::stable_sort(keys.begin(), keys.end(), [&](const QString &a, const QString &b) { return plan.palette.value(a) > plan.palette.value(b); });
    for (const QString &key : keys) rows << QVariantMap{{"color", key}, {"uses", plan.palette.value(key)}};
    std::weak_ptr<RecolorWork> weak = w;
    w->changed = connect(m_doc, &Document::changed, this, [weak] { if (auto p = weak.lock()) p->valid = false; });
    m_recolorWork = w;
    QStringList notes;
    if (plan.pixels) notes << tr("Pixel images keep their original colours.");
    if (plan.foreign) notes << tr("Unsupported SVG content keeps its original colours.");
    return {{"token", w->token}, {"colors", rows}, {"before", previewImage(*w->document, w->roots, w->bounds)}, {"notice", notes.join(' ')}};
}

QVariantMap Backend::previewRecolorArtwork(const QString &token, const QVariantMap &colors) {
    const auto w = m_recolorWork;
    if (!w || w->token != token || !w->valid || w->source != m_doc || w->selection != m_selection || m_doc->isolating())
        return {{"error", tr("The document or selection changed. Reopen Recolour Artwork.")}};
    Plan plan(*w->document, w->roots, colors);
    if (!plan.error.isEmpty()) return {{"error", plan.error}};
    auto preview = snapshot(*w->document); plan.apply(*preview);
    return {{"image", previewImage(*preview, w->roots, w->bounds)}, {"changed", !plan.changes.isEmpty()}};
}

bool Backend::applyRecolorArtwork(const QString &token, const QVariantMap &colors) {
    const auto w = m_recolorWork;
    if (!w || w->token != token || !w->valid || w->source != m_doc || w->selection != m_selection || m_doc->isolating()) {
        setStatus(tr("The document or selection changed. Reopen Recolour Artwork.")); return false;
    }
    Plan plan(*w->document, w->roots, colors);
    if (!plan.error.isEmpty()) { setStatus(plan.error); return false; }
    if (!plan.changes.isEmpty()) m_doc->undoStack()->push(new RecolorCommand(m_doc, plan));
    m_recolorWork.reset();
    setStatus(plan.changes.isEmpty() ? tr("No colours changed.") : tr("Recoloured the selected artwork. Undo restores its original colours."));
    return true;
}

void Backend::cancelRecolorArtwork(const QString &token) {
    if (m_recolorWork && m_recolorWork->token == token) m_recolorWork.reset();
}
