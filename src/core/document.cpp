#include <QScopedValueRollback>
#include "readbudget.h"
#include "document.h"
#include "characterbridge.h"
#include "renderer.h"
#include "exporter.h"
#include "svgio.h"
#include "brushes.h"
#include "artworkimport.h"
#include "pdfimport.h"
#include "psimport.h"
#include "dxf.h"
#include "importtask.h"
#include "rasterlayers.h"
#include <QFile>
#include <QDir>
#include <QUrl>
#include <QCryptographicHash>
#include <QFileInfo>
#include <QSaveFile>
#include <QXmlStreamReader>
#include <functional>
#include <algorithm>

Document::Document(QObject *parent) : QObject(parent), m_root(std::make_unique<Node>(NodeType::Group)), m_undo(this), m_sessionUndo(this) {
    m_root->id = QStringLiteral("__root");
    m_root->name = QStringLiteral("Document");
    m_root->owner = this;
    m_root->isDocumentRoot = true;
    hookUndo(&m_undo);
    hookUndo(&m_sessionUndo);
    // In-tree clones used by a brush can change without replacing a
    // symbol definition. Their dependent brush geometry must be rebuilt.
    connect(this, &Document::nodeChanged, this, [](const QString &) { Brushes::clearCache(); });
    connect(this, &Document::structureChanged, this, [] { Brushes::clearCache(); });
}

void Document::hookUndo(QUndoStack *st) {
    connect(st, &QUndoStack::indexChanged, this, [this, st] { if (st == undoStack()) emit undoIndexChanged(); });
    connect(st, &QUndoStack::cleanChanged, this, [this, st] { if (st == undoStack() || st == &m_undo) emit undoCleanChanged(); });
}

Document::~Document() {
    // Detach root ownership before teardown so ~Node() skips index invalidation.
    if (m_root) { m_root->isDocumentRoot = false; m_root->owner = nullptr; }
    if (m_isolation) { m_isolation->isDocumentRoot = false; m_isolation->owner = nullptr; }
    // Definition content can be shared with a copy that outlives this document.
    auto drop = [this](const std::shared_ptr<Node> &content) { if (content && content->owner == this) content->owner = nullptr; };
    for (const auto &d : std::as_const(symbols)) drop(d.content);
    for (const auto &d : std::as_const(patterns)) drop(d.content);
    for (const auto &d : std::as_const(clips)) drop(d.content);
}

void Document::ensureIdIndexLocked() const {
    if (!m_idIndexDirty.load(std::memory_order_acquire)) return;
    m_idIndex.clear();
    if (const Node *r = root()) {
        std::vector<Node *> pending{const_cast<Node *>(r)};
        while (!pending.empty()) {
            Node *node = pending.back(); pending.pop_back();
            if (!m_idIndex.contains(node->id)) m_idIndex.insert(node->id, node);
            for (auto it = node->children.rbegin(); it != node->children.rend(); ++it)
                pending.push_back(it->get());
        }
    }
    m_idIndexDirty.store(false, std::memory_order_release);
}

Node *Document::find(const QString &id) {
    QMutexLocker lock(&m_idIndexMutex);
    ensureIdIndexLocked();
    auto it = m_idIndex.constFind(id);
    if (it != m_idIndex.cend()) {
        if (it.value()->id == id) return it.value();
        m_idIndexDirty.store(true, std::memory_order_release);
        ensureIdIndexLocked();
        it = m_idIndex.constFind(id);
        return it != m_idIndex.cend() ? it.value() : nullptr;
    }
    return nullptr;
}

const Node *Document::find(const QString &id) const {
    return const_cast<Document *>(this)->find(id);
}

std::vector<Node *> Document::findMany(const QStringList &ids) {
    std::vector<Node *> result;
    if (ids.isEmpty()) return result;
    result.reserve(size_t(ids.size()));
    QMutexLocker lock(&m_idIndexMutex);
    ensureIdIndexLocked();
    for (const QString &id : ids) {
        auto it = m_idIndex.constFind(id);
        if (it != m_idIndex.cend()) {
            if (it.value()->id != id) {
                m_idIndexDirty.store(true, std::memory_order_release);
                ensureIdIndexLocked();
                it = m_idIndex.constFind(id);
                if (it != m_idIndex.cend()) result.push_back(it.value());
            } else {
                result.push_back(it.value());
            }
        }
    }
    return result;
}

std::vector<const Node *> Document::findMany(const QStringList &ids) const {
    std::vector<const Node *> result;
    if (ids.isEmpty()) return result;
    result.reserve(size_t(ids.size()));
    QMutexLocker lock(&m_idIndexMutex);
    ensureIdIndexLocked();
    for (const QString &id : ids) {
        auto it = m_idIndex.constFind(id);
        if (it != m_idIndex.cend()) {
            if (it.value()->id != id) {
                m_idIndexDirty.store(true, std::memory_order_release);
                ensureIdIndexLocked();
                it = m_idIndex.constFind(id);
                if (it != m_idIndex.cend()) result.push_back(it.value());
            } else {
                result.push_back(it.value());
            }
        }
    }
    return result;
}

bool Document::hasTextWrapNodes() const {
    int state = m_textWrapState;
    if (state < 0) {
        state = 0;
        std::vector<const Node *> pending{root()};
        while (!pending.empty() && !state) {
            const Node *n = pending.back(); pending.pop_back();
            if (!n) continue;
            if (n->textWrap) state = 1;
            for (const auto &c : n->children) pending.push_back(c.get());
        }
        m_textWrapState = state;
    }
    return state > 0;
}

void Document::initBlank(const QSizeF &size, const QString &artboardName) {
    illustratorData = {};
    m_textWrapState = -1;
    invalidateIdIndex();
    if (m_isolation) { m_isolation->isDocumentRoot = false; m_isolation->owner = nullptr; }
    m_isolation.reset();
    if (m_root) { m_root->isDocumentRoot = false; m_root->owner = nullptr; }
    m_sessionUndo.clear();
    m_root = std::make_unique<Node>(NodeType::Group);
    m_root->id = QStringLiteral("__root");
    m_root->owner = this;
    m_root->isDocumentRoot = true;
    artboards.clear(); units = UnitSettings{};
    guides.clear(); guidesLocked = false; guidesVisible = true; savedSelections.clear();
    textStyles.clear(); paragraphStyleResources = {}; characterStyleResources = {}; brushPresets.clear();
    m_paragraphResolver.reset(); m_characterResolver.reset(); m_resolvedParagraphTable = {}; m_resolvedCharacterTable = {};
    colorProfile = QStringLiteral("sRGB"); colorConfig = QStringLiteral("oma-design-v2"); colorConfigHash.clear();
    Artboard ab;
    ab.id = QStringLiteral("artboard1");
    ab.name = artboardName;
    ab.rect = QRectF(QPointF(0, 0), size);
    artboards.append(ab);
    auto layer = std::make_unique<Node>(NodeType::Layer);
    layer->id = QStringLiteral("layer1");
    layer->name = QStringLiteral("Layer 1");
    activeLayerId = layer->id;
    m_root->appendChild(std::move(layer));
    m_idCounter = 1;
    rootAttrs.clear(); namespaces.clear(); defsXml.clear(); gradients.clear(); clips.clear(); patterns.clear(); symbols.clear(); foreignIds.clear(); metadataXml.clear(); preservedTopLevel.clear();
    m_undo.clear();
    filePath.clear(); assetBaseDir.clear(); diskFingerprint.clear();
    emit structureChanged(); emit artboardsChanged(); emit unitsChanged(); emit guidesChanged(); emit changed(); emit filePathChanged();
}

int Document::guideIndex(const QString &id) const {
    for (int i = 0; i < guides.size(); ++i) if (guides[i].id == id) return i;
    return -1;
}

const Node *Document::findReferencedNode(const QString &id) const {
    if (id.isEmpty()) return nullptr;
    if (const Node *n = find(id)) return n;
    if (m_isolation) if (const Node *n = m_root->find(id)) return n;
    for (const auto &def : symbols) if (def.content) if (const Node *n = def.content->find(id)) return n;
    for (const auto &def : patterns) if (def.content) if (const Node *n = def.content->find(id)) return n;
    for (const auto &def : clips) if (def.content) if (const Node *n = def.content->find(id)) return n;
    return nullptr;
}

QPainterPath Document::definitionPath(const QString &id) const {
    QMutexLocker lock(&m_definitionPathsMutex);
    if (m_pathDefsXml != defsXml) {
        m_definitionPaths.clear();
        QXmlStreamReader xml(QStringLiteral("<defs>") + defsXml + QStringLiteral("</defs>"));
        xml.setNamespaceProcessing(false);
        QList<QTransform> transforms{QTransform()};
        while (!xml.atEnd()) {
            ReadBudget::checkpoint();
            xml.readNext();
            if (xml.isStartElement()) {
                const auto attrs = xml.attributes();
                const QTransform transform = SvgIo::parseTransform(attrs.value("transform").toString()) * transforms.last();
                transforms.append(transform);
                const QString pathId = attrs.value("id").toString();
                if (xml.name() == QLatin1String("path") && !pathId.isEmpty() && !m_definitionPaths.contains(pathId))
                    m_definitionPaths.insert(pathId, transform.map(PathData::parse(attrs.value("d").toString()).toPainterPath()));
            } else if (xml.isEndElement() && transforms.size() > 1) transforms.removeLast();
        }
        if (xml.hasError()) m_definitionPaths.clear();
        m_pathDefsXml = defsXml;
    }
    return m_definitionPaths.value(id);
}

int Document::textStyleIndex(const QString &name) const {
    for (int i = 0; i < textStyles.size(); ++i) if (textStyles[i].name == name) return i;
    return -1;
}

int Document::sliceIndex(const QString &id) const {
    for (int i = 0; i < slices.size(); ++i) if (slices[i].id == id) return i;
    return -1;
}

int Document::globalColorIndex(const QString &name) const {
    for (int i = 0; i < globalColors.size(); ++i) if (globalColors[i].name == name) return i;
    return -1;
}

int Document::graphicStyleIndex(const QString &name) const {
    for (int i = 0; i < graphicStyles.size(); ++i) if (graphicStyles[i].name == name) return i;
    return -1;
}

QString Document::nextGuideId() const {
    int n = guides.size() + 1;
    while (guideIndex(QStringLiteral("guide%1").arg(n)) >= 0) ++n;
    return QStringLiteral("guide%1").arg(n);
}

QString Document::nextId(const QString &prefix) {
    QString id;
    do { id = prefix + QString::number(++m_idCounter); } while (idInUse(id) || id == QLatin1String("__root"));
    return id;
}

bool Document::anyTreeHas(const QString &id) const {
    if (find(id) || (m_isolation && m_root && m_root->find(id))) return true;
    for (const auto &d : symbols) if (d.content && d.content->find(id)) return true;
    for (const auto &d : clips) if (d.content && d.content->find(id)) return true;
    for (const auto &d : patterns) if (d.content && d.content->find(id)) return true;
    return false;
}

void Document::assignMissingIds(const std::vector<Node *> &nodes) {
    // Imported texture artwork can contain tens of thousands of anonymous
    // paths. Scanning the whole document for each fresh ID is quadratic.
    QSet<QString> used=foreignIds;used.insert("__root");
    for(const auto *n:nodes)if(!n->id.isEmpty())used.insert(n->id);
    for(const auto &mapKeys:{gradients.keys(),clips.keys(),patterns.keys(),symbols.keys()})
        for(const auto &id:mapKeys)used.insert(id);
    for(const auto &ab:artboards)used.insert(ab.id);
    for(auto *n:nodes){
        ReadBudget::checkpoint();
        if(!n->id.isEmpty())continue;
        auto prefix=svgTagFor(n->type);if(prefix.isEmpty())prefix="el";
        QString id;do{id=prefix+QString::number(++m_idCounter);}while(used.contains(id));
        used.insert(id);n->id=id;
    }
    invalidateIdIndex();
}

void Document::reserveIds(const Node *subtree) {
    // Keep the counter above any numeric suffix already in use.
    std::vector<Node *> all;
    const_cast<Node *>(subtree)->collect(all);
    for (const Node *n : all) {
        int i = n->id.size();
        while (i > 0 && n->id[i - 1].isDigit()) --i;
        if (i < n->id.size()) m_idCounter = std::max(m_idCounter, n->id.mid(i).toInt());
    }
    for (const Artboard &ab : artboards) {
        int i = ab.id.size();
        while (i > 0 && ab.id[i - 1].isDigit()) --i;
        if (i < ab.id.size()) m_idCounter = std::max(m_idCounter, ab.id.mid(i).toInt());
    }
}

QRectF Document::artboardsBounds() const {
    QRectF r;
    for (const Artboard &ab : artboards) r = r.isNull() ? ab.rect : r.united(ab.rect);
    return r.isNull() ? QRectF(0, 0, 800, 600) : r;
}

int Document::artboardAt(const QPointF &p) const {
    for (int i = artboards.size() - 1; i >= 0; --i) if (artboards[i].rect.contains(p)) return i;
    return -1;
}

QString Document::title() const {
    return filePath.isEmpty() ? QStringLiteral("Untitled") : QFileInfo(filePath).fileName();
}

Node *Document::activeLayer() {
    if (Node *n = find(activeLayerId); n && n->type == NodeType::Layer) return n;
    Node *f = firstLayer();
    activeLayerId = f ? f->id : QString();
    return f;
}

Node *Document::firstLayer() {
    for (const auto &c : root()->children) if (c->type == NodeType::Layer) return c.get();
    return nullptr;
}

QString Document::toSvg() const { return SvgIo::write(*this); }

QString Document::resourceBaseDir() const {
    return !assetBaseDir.isEmpty() ? assetBaseDir : filePath.isEmpty() ? QDir::currentPath() : QFileInfo(filePath).absolutePath();
}
QString Document::imagePath(const QString &href) const {
    if (href.isEmpty() || href.startsWith(QLatin1String("data:")) || href.startsWith(QLatin1Char('#'))) return {};
    const QUrl url(href);
    if (url.isLocalFile()) return QDir::cleanPath(url.toLocalFile());
    if (!url.scheme().isEmpty()) return {};
    return QDir::cleanPath(QDir(resourceBaseDir()).absoluteFilePath(QUrl::fromPercentEncoding(href.toUtf8())));
}

bool Document::fromSvg(const QByteArray &data, QString *error) {
    Document parsed;
    parsed.filePath = filePath;
    parsed.assetBaseDir = filePath.isEmpty() ? assetBaseDir : QFileInfo(filePath).absolutePath(); parsed.diskFingerprint = diskFingerprint;
    parsed.m_root->name.clear();
    if (!SvgIo::read(parsed, data, error)) return false;
    replaceWith(parsed);
    return true;
}

bool Document::setParagraphStyleResources(const ParagraphStyles::Table &table, QString *error) {
    return setNamedTextStyleResources(table, characterStyleResources, error);
}
bool Document::setCharacterStyleResources(const CharacterStyles::Table &table, QString *error) {
    return setNamedTextStyleResources(paragraphStyleResources, table, error);
}
bool Document::bindTextStyles(QString *error) {
    return setNamedTextStyleResources(paragraphStyleResources, characterStyleResources, error);
}
bool Document::prepareTextStyleResolvers(QString *error) const {
    if (m_paragraphResolver && m_characterResolver && m_resolvedParagraphTable == paragraphStyleResources
        && m_resolvedCharacterTable == characterStyleResources) return true;
    const auto paragraphs = ParagraphStyles::Resolver::fromTable(paragraphStyleResources, error);
    if (!paragraphs) return false;
    const auto characters = CharacterStyles::Resolver::fromTable(characterStyleResources, error);
    if (!characters) return false;
    m_resolvedParagraphTable = paragraphStyleResources; m_resolvedCharacterTable = characterStyleResources;
    m_paragraphResolver = *paragraphs; m_characterResolver = *characters; return true;
}
namespace {
bool textStyleValuesInTrees(const QList<Node *> &roots, QList<TextData *> &values, QString *error) {
    QList<Node *> pending = roots; QSet<Node *> visited;
    while (!pending.isEmpty()) {
        auto *node = pending.takeLast(); if (!node || visited.contains(node)) continue;
        // Validation must accept the same bounded tree as the SVG reader,
        // including the wrappers retained around imported PDF artwork.
        if (visited.size() >= ReadBudget::ElementLimit) { if (error) *error = QStringLiteral("Named text traversal exceeds node limit"); return false; }
        visited.insert(node); for (const auto &child : node->children) pending.append(child.get());
        if (node->type == NodeType::Text || !node->text.paragraphStyleBindings.isEmpty() || node->text.hasNamedCharacterStyles()) values.append(&node->text);
    }
    return true;
}
template <typename Definition>
bool detachTextStyleDefinitions(QMap<QString, Definition> &definitions, QList<Node *> &roots, QString *error) {
    for (auto it = definitions.begin(); it != definitions.end(); ++it) {
        if (!it->content) continue;
        QList<TextData *> values;
        if (!textStyleValuesInTrees({it->content.get()}, values, error)) return false;
        const bool associated = std::any_of(values.cbegin(), values.cend(), [](const TextData *text) {
            return !text->paragraphStyleBindings.isEmpty() || text->hasNamedCharacterStyles();
        });
        if (!associated) continue;
        // Definition content may also belong to an undo entry or snapshot.
        // Reprojection must publish a fresh tree rather than mutate that copy.
        it.value() = it->deepCopy(); roots.append(it->content.get());
    }
    return true;
}
template <typename Definition>
bool resolveDefinitionTextStyles(const Document &document, QMap<QString, Definition> &definitions, QString *error) {
    auto next = definitions; QList<Node *> roots;
    if (!detachTextStyleDefinitions(next, roots, error) || !document.resolveTextStylesInTrees(roots, error)) return false;
    definitions = std::move(next); return true;
}
}
bool Document::resolveTextStylesInTrees(const QList<Node *> &roots, QString *error) const {
    QList<TextData *> targets; if (!textStyleValuesInTrees(roots, targets, error)) return false;
    QList<TextData> values; values.reserve(targets.size()); for (const auto *text : targets) values.append(*text);
    if (!resolveTextStyles(values, error)) return false;
    for (qsizetype i = 0; i < targets.size(); ++i) *targets[i] = std::move(values[i]);
    return true;
}
bool Document::resolveTextStylesInDefinitions(QMap<QString, ClipDef> &definitions, QString *error) const {
    return resolveDefinitionTextStyles(*this, definitions, error);
}
bool Document::resolveTextStylesInDefinitions(QMap<QString, PatternDef> &definitions, QString *error) const {
    return resolveDefinitionTextStyles(*this, definitions, error);
}
bool Document::resolveTextStylesInDefinitions(QMap<QString, SymbolDef> &definitions, QString *error) const {
    return resolveDefinitionTextStyles(*this, definitions, error);
}
bool Document::resolveTextStyles(TextData &text, QString *error) const {
    QList<TextData> values{text};
    if (!resolveTextStyles(values, error)) return false;
    text = std::move(values[0]); return true;
}
bool Document::resolveTextStyles(QList<TextData> &texts, QString *error) const {
    if (!prepareTextStyleResolvers(error)) return false;
    auto next = texts; std::unique_ptr<CharacterStyles::DrawingContext> context;
    for (auto &text : next) {
        if (!m_paragraphResolver->bind(text, error)) return false;
        text.characterStyleResolver = *m_characterResolver;
        if (!characterStyleResources.isEmpty() || text.hasNamedCharacterStyles()) {
            text.characterStyleDefinitions = defsXml; text.characterStyleColorProfile = colorProfile;
        } else { text.characterStyleDefinitions.clear(); text.characterStyleColorProfile = QStringLiteral("sRGB"); }
        if (text.hasNamedCharacterStyles()) {
            try { if (!context) context = std::make_unique<CharacterStyles::DrawingContext>(defsXml, colorProfile); }
            catch (const std::exception &exception) { if (error) *error = QString::fromUtf8(exception.what()); return false; }
            if (!CharacterStyles::project(text, *context, error)) return false;
        }
    }
    texts = std::move(next); return true;
}
bool Document::setNamedTextStyleResources(const ParagraphStyles::Table &paragraphs,
                                         const CharacterStyles::Table &characters, QString *error) {
    return setNamedTextStyleContext(paragraphs, characters, defsXml, error);
}
bool Document::setNamedTextStyleContext(const ParagraphStyles::Table &paragraphs,
                                      const CharacterStyles::Table &characters, const QString &definitions, QString *error) {
    return applyNamedTextStyleContext(paragraphs, characters, definitions, colorProfile, error);
}
bool Document::setTextStyleState(const TextStyleState &state, QString *error) {
    return applyNamedTextStyleContext(paragraphStyleResources, state.characters, defsXml, colorProfile, error, true, &state);
}
bool Document::setWorkingColorProfile(const QString &workingProfile, QString *error) {
    return setColorContext(workingProfile, colorConfig, colorConfigHash, error);
}
bool Document::setColorContext(const QString &workingProfile, const QString &config, const QString &fingerprint, QString *error) {
    if (workingProfile == colorProfile && config == colorConfig && fingerprint == colorConfigHash) return true;
    if (!applyNamedTextStyleContext(paragraphStyleResources, characterStyleResources, defsXml, workingProfile, error, false)) return false;
    colorConfig = config; colorConfigHash = fingerprint;
    SceneRenderer::clearImageCache(); SceneRenderer::clearTileCache(); Brushes::clearCache();
    notifyTextStylesChanged(); notifyArtboardsChanged(); return true;
}
bool Document::applyNamedTextStyleContext(const ParagraphStyles::Table &paragraphs,
                                        const CharacterStyles::Table &characters, const QString &definitions,
                                        const QString &workingProfile, QString *error, bool notify, const TextStyleState *state) {
    const auto paragraphResolver = ParagraphStyles::Resolver::fromTable(paragraphs, error);
    if (!paragraphResolver) return false;
    const auto characterResolver = CharacterStyles::Resolver::fromTable(characters, error);
    if (!characterResolver) return false;
    auto nextSymbols = state ? state->symbols : symbols;
    auto nextPatterns = state ? state->patterns : patterns;
    auto nextClips = state ? state->clips : clips;
    QHash<const TextData *, const TextData *> overrides;
    if (state) {
        for (auto it = state->texts.cbegin(); it != state->texts.cend(); ++it) {
            auto *node = find(it.key());
            if (!node && baseRoot() != root()) node = baseRoot()->find(it.key());
            if (!node || node->type != NodeType::Text) { if (error) *error = QStringLiteral("Text style transaction refers to a missing text node"); return false; }
            overrides.insert(&node->text, &it.value());
        }
        for (const auto &preset : state->presets)
            if (!preset.props.paragraphStyleBindings.isEmpty() || preset.props.hasNamedCharacterStyles()) {
                if (error) *error = QStringLiteral("A saved text preset cannot associate document resources"); return false;
            }
    }
    QList<Node *> roots{baseRoot(), root()};
    if (!detachTextStyleDefinitions(nextSymbols, roots, error) || !detachTextStyleDefinitions(nextPatterns, roots, error)
        || !detachTextStyleDefinitions(nextClips, roots, error)) return false;
    QList<TextData *> targets; if (!textStyleValuesInTrees(roots, targets, error)) return false;
    std::unique_ptr<CharacterStyles::DrawingContext> context;
    QList<TextData> values; values.reserve(targets.size());
    bool changed = state || paragraphs != paragraphStyleResources || characters != characterStyleResources || definitions != defsXml || workingProfile != colorProfile;
    QSet<const TextData *> usedOverrides;
    for (const auto *target : targets) {
        const auto override = overrides.value(target, nullptr);
        if (override) usedOverrides.insert(target);
        auto text = override ? *override : *target;
        if (!paragraphResolver->bind(text, error)) return false;
        text.characterStyleResolver = *characterResolver;
        text.characterStyleDefinitions = definitions; text.characterStyleColorProfile = workingProfile;
        if (text.hasNamedCharacterStyles()) {
            try { if (!context) context = std::make_unique<CharacterStyles::DrawingContext>(definitions, workingProfile); }
            catch (const std::exception &exception) { if (error) *error = QString::fromUtf8(exception.what()); return false; }
            if (!CharacterStyles::project(text, *context, error)) return false;
        }
        changed |= text != *target; values.append(std::move(text));
    }
    if (usedOverrides.size() != overrides.size()) {
        if (error) *error = QStringLiteral("Text style transaction override is outside the current root trees"); return false;
    }
    // Publish the graph, colour context and fresh definition trees together.
    paragraphStyleResources = paragraphs; characterStyleResources = characters; defsXml = definitions; colorProfile = workingProfile;
    m_resolvedParagraphTable = paragraphs; m_resolvedCharacterTable = characters;
    m_paragraphResolver = *paragraphResolver; m_characterResolver = *characterResolver;
    for (qsizetype i = 0; i < targets.size(); ++i) *targets[i] = std::move(values[i]);
    symbols = std::move(nextSymbols); patterns = std::move(nextPatterns); clips = std::move(nextClips); claimDefs();
    if (state) textStyles = state->presets;
    if (changed) { SceneRenderer::clearTileCache(); if (notify) notifyTextStylesChanged(); }
    return true;
}

void Document::replaceWith(Document &parsed) {
    if (m_isolation) { m_isolation->isDocumentRoot = false; m_isolation->owner = nullptr; }
    if (m_root) { m_root->isDocumentRoot = false; m_root->owner = nullptr; }
    m_isolation.reset(); m_sessionUndo.clear(); m_undo.clear();
    m_textWrapState = -1;
    invalidateIdIndex();
    m_root = std::move(parsed.m_root); m_root->owner = this; m_root->isDocumentRoot = true;
    m_idCounter = parsed.m_idCounter;
    artboards = std::move(parsed.artboards); units = parsed.units;
    guides = std::move(parsed.guides); guidesLocked = parsed.guidesLocked; guidesVisible = parsed.guidesVisible;
    savedSelections = std::move(parsed.savedSelections);
    textStyles = std::move(parsed.textStyles); paragraphStyleResources = std::move(parsed.paragraphStyleResources);
    characterStyleResources = std::move(parsed.characterStyleResources);
    m_paragraphResolver.reset(); m_characterResolver.reset();
    graphicStyles = std::move(parsed.graphicStyles);
    brushPresets = std::move(parsed.brushPresets); swatches = std::move(parsed.swatches);
    slices = std::move(parsed.slices); colorProfile = std::move(parsed.colorProfile);
    grids = std::move(parsed.grids); activeGrid = parsed.activeGrid;
    colorConfig = std::move(parsed.colorConfig); colorConfigHash = std::move(parsed.colorConfigHash);
    globalColors = std::move(parsed.globalColors);
    variablesCsv = std::move(parsed.variablesCsv);
    exportAssets = std::move(parsed.exportAssets);
    rootAttrs = std::move(parsed.rootAttrs); namespaces = std::move(parsed.namespaces);
    defsXml = std::move(parsed.defsXml); gradients = std::move(parsed.gradients);
    clips = std::move(parsed.clips); patterns = std::move(parsed.patterns); symbols = std::move(parsed.symbols);
    foreignIds = std::move(parsed.foreignIds); metadataXml = std::move(parsed.metadataXml);
    preservedTopLevel = std::move(parsed.preservedTopLevel);
    illustratorData = std::move(parsed.illustratorData);
    activeLayerId = std::move(parsed.activeLayerId); filePath = std::move(parsed.filePath);
    assetBaseDir = std::move(parsed.assetBaseDir); diskFingerprint = std::move(parsed.diskFingerprint);
    claimDefs();
    emit structureChanged(); emit artboardsChanged(); emit unitsChanged(); emit guidesChanged(); emit changed(); emit filePathChanged();
}

namespace {
// Pictures and layered images open as a new, unsaved document built around
// them (the file itself is never written back); detected by content.
QString pictureKind(const QByteArray &head, const QString &suffix) {
    if (head.startsWith("\x89PNG\r\n\x1a\n")) return QStringLiteral("PNG");
    if (head.startsWith("\xff\xd8\xff")) return QStringLiteral("JPEG");
    if (head.startsWith("RIFF") && head.mid(8, 4) == "WEBP") return QStringLiteral("WebP");
    if (head.startsWith("II*") || head.startsWith(QByteArray("MM\0*", 4))) return QStringLiteral("TIFF");
    if (head.startsWith("GIF87a") || head.startsWith("GIF89a")) return QStringLiteral("GIF");
    if (head.startsWith("8BPS")) return QStringLiteral("PSD");
    if (head.startsWith("PK\x03\x04") && head.mid(30, 24) == "mimetypeimage/openraster") return QStringLiteral("ORA");
    if (head.startsWith("BM") && suffix == QLatin1String("bmp")) return QStringLiteral("BMP");
    return {};
}
}

QString Document::reopenWarning(qint64 svgBytes) {
    if (svgBytes <= SvgOpenLimit) return {};
    return QObject::tr("Saved, but this document is %1 MiB as SVG and OmaVector opens SVG documents up to %2 MiB, so it cannot be opened again as it is. "
        "Keep working in the open window, or reduce the artwork (fewer or smaller embedded images, simpler meshes) and save again.")
        .arg((svgBytes + (1 << 20) - 1) >> 20).arg(SvgOpenLimit >> 20);
}

bool Document::readInput(const QString &path, Input &input, QString *error, bool *isolate) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) { if (error) *error=f.errorString(); return false; }
    const auto suffix=QFileInfo(path).suffix().toLower();
    {
        // Classify from the first bytes, as below: only an SVG/SVGZ document
        // may use the larger limit.
        const QByteArray head=f.peek(1024);
        const bool converted=suffix=="ai" || suffix=="pdf" || suffix=="eps" || suffix=="dxf" || PdfImport::looksLikePdf(head)
            || PsImport::looksLikePostScript(head.left(64)) || DxfIO::looksLikeDxf(head.left(256)) || !pictureKind(head.left(64),suffix).isEmpty();
        const qint64 limit=converted ? SourceOpenLimit : SvgOpenLimit;
        if (f.size() > limit) { if (error) *error=QObject::tr("Opening supports %1 files up to %2 MiB.").arg(converted ? QObject::tr("source") : QObject::tr("SVG")).arg(limit >> 20); return false; }
    }
    if (isolate && f.size() > 64 * 1024 * 1024) {
        // A large file that needs a reader is handed over from its first
        // bytes; the reader checks the whole file itself.
        const QByteArray head=f.peek(1024);
        if (suffix=="ai" || suffix=="pdf" || suffix=="eps" || suffix=="dxf" || PdfImport::looksLikePdf(head) || PsImport::looksLikePostScript(head.left(64))
            || DxfIO::looksLikeDxf(head.left(256)) || !pictureKind(head.left(64),suffix).isEmpty()) { *isolate=true; return false; }
    }
    // In the reader process a large file is mapped, not copied: its bytes
    // stay on disk until they are needed. The view lasts as long as `f`.
    QByteArray data;
    if (uchar *mapped = !isolate && f.size() > 64 * 1024 * 1024 ? f.map(0, f.size()) : nullptr)
        data = QByteArray::fromRawData(reinterpret_cast<const char *>(mapped), f.size());
    else data = f.readAll();
    if (data.size() >= 4 && data[0] == '\x00' && data[1] == '\x05' && data[2] == '\x16' && data[3] == '\x07') {
        if (error) *error = QObject::tr("This is a macOS metadata file, not artwork. Open the matching file without the ._ prefix.");
        return false;
    }
    input.fingerprint=QCryptographicHash::hash(data,QCryptographicHash::Sha256);
    input.artwork=suffix=="ai" || suffix=="pdf" || suffix=="eps" || PdfImport::looksLikePdf(data.left(1024)) || PsImport::looksLikePostScript(data.left(64));
    const bool dxf=!input.artwork && (suffix=="dxf" || DxfIO::looksLikeDxf(data.left(256)));
    const QString picture=input.artwork || dxf ? QString() : pictureKind(data.left(64),suffix);
    // The decision uses the bytes just read, so a file swapped after it
    // cannot reach a reader in this process.
    if (isolate && (input.artwork || dxf || !picture.isEmpty())) { *isolate=true; return false; }
    const QString name=QFileInfo(path).fileName();
    if (input.artwork) input.svg=ArtworkImport::toSvg(data,name,error,&input.report).toUtf8();
    else if (dxf) {
        input.artwork=true;
        input.svg=DxfIO::toSvg(data,error,name,&input.report).toUtf8();
    }
    else if (!picture.isEmpty()) {
        // Like opened PDF/AI/EPS artwork: untitled, and saving asks for an SVG.
        input.artwork=true; input.report={name,picture,1};
        input.svg=(picture=="PSD" ? RasterLayers::psdToSvg(data,error,name,name)
                 : picture=="ORA" ? RasterLayers::oraToSvg(data,error,name,name)
                 : RasterLayers::pictureToSvg(data,picture,error,name)).toUtf8();
    }
    else if (suffix=="svgz" || data.startsWith("\x1f\x8b")) input.svg=Exporter::gunzip(data,error);
    else input.svg=QByteArray(data.constData(), data.size());   // owned: outlives the mapping
    return !input.svg.isEmpty();
}
bool Document::load(const QString &path, QString *error) {
    Input input; bool isolate=false;
    if (!readInput(path,input,error,&isolate) && isolate) {
        auto read=ImportTask::readIsolated(path);
        if (!read.document) { if (error) *error=read.failure; return false; }
        replaceWith(*read.document);
        importReport=std::move(read.report); assetBaseDir=QFileInfo(path).absolutePath();
        filePath.clear(); diskFingerprint.clear();
        emit filePathChanged(); return true;
    }
    if (input.svg.isEmpty() || !fromSvg(input.svg,error)) return false;
    importReport=std::move(input.report); assetBaseDir=QFileInfo(path).absolutePath();
    filePath=input.artwork?QString():path; diskFingerprint=input.artwork?QByteArray():input.fingerprint;
    emit filePathChanged(); return true;
}

bool Document::save(const QString &path, QString *error, QString *warning) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == "ai" || suffix == "pdf" || suffix == "eps" || suffix == "dxf") { if (error) *error = QStringLiteral("Save an SVG document; use Export for AI, PDF, EPS or DXF artwork."); return false; }
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) { if (error) *error = f.errorString(); return false; }
    QByteArray data = SvgIo::write(*this, path).toUtf8();
    const QString tooLarge = reopenWarning(data.size());
    if (path.endsWith(QLatin1String(".svgz"), Qt::CaseInsensitive)) { data = Exporter::gzip(data, error); if (data.isEmpty()) return false; }
    if (f.write(data) != data.size()) { if (error) *error = f.errorString(); return false; }
    if (!f.commit()) { if (error) *error = f.errorString(); return false; }
    if (assetBaseDir.isEmpty()) assetBaseDir = resourceBaseDir();
    diskFingerprint = QCryptographicHash::hash(data, QCryptographicHash::Sha256);
    if (filePath != path) { filePath = path; emit filePathChanged(); }
    m_undo.setClean();
    if (warning) *warning = tooLarge;
    return true;
}

// ── clipping and masking ────────────────────────────────────────────────

const ClipDef *Document::clipFor(const Node *n, bool mask) const {
    if (!n) return nullptr;
    const QString &ref = mask ? n->maskRef : n->clipRef;
    if (ref.isEmpty()) return nullptr;
    auto it = clips.constFind(ref);
    if (it == clips.constEnd() || it->isMask != mask || !it->content) return nullptr;
    return &it.value();
}

QPainterPath Document::clipRegion(const Node *n) const {
    QPainterPath region;
    for (const Node *a = n; a; a = a->parent) {
        const ClipDef *def = clipFor(a, false);
        if (!def) continue;
        QPainterPath p = def->unitedPath();
        // An empty clipPath hides its target; a degenerate rect says so in a
        // way isEmpty() can still tell apart from "no clip".
        if (p.isEmpty()) p.addRect(QRectF(0, 0, 1e-9, 1e-9));
        // Clip content lives in the user space the element establishes, so
        // the element's own transform applies (matches browsers).
        QTransform space = a->worldTransform();
        if (def->objectBounds) {
            const QRectF bb = a->localPath().controlPointRect();
            space = QTransform(bb.width(), 0, 0, bb.height(), bb.x(), bb.y()) * space;
        }
        p = space.map(p);
        region = region.isEmpty() ? p : region.intersected(p);
    }
    return region;
}

bool Document::clipAllows(const Node *n, const QPointF &docPoint) const {
    const QPainterPath region = clipRegion(n);
    return region.isEmpty() ? true : region.contains(docPoint);
}

// ── symbols ─────────────────────────────────────────────────────────────

const SymbolDef *Document::symbolFor(const QString &id) const {
    auto it = symbols.constFind(id);
    return it == symbols.constEnd() || !it->content ? nullptr : &it.value();
}

const Node *Document::useTarget(const Node *use) const {
    if (!use || use->type != NodeType::Use) return nullptr;
    if (!use->symbolRef.isEmpty()) { const SymbolDef *d = symbolFor(use->symbolRef); return d ? d->content.get() : nullptr; }
    // An in-tree clone (Inkscape's clones are <use href="#element">).
    if (!use->href.startsWith(QLatin1Char('#'))) return nullptr;
    const QString id = use->href.mid(1);
    const Node *t = m_root->find(id);
    if (!t && m_isolation) t = m_isolation->find(id);
    return t == use || (t && t->isAncestorOf(use)) ? nullptr : t;
}

QTransform Document::useTransform(const Node *use) const {
    QTransform t = QTransform::fromTranslate(use->rect.x(), use->rect.y());
    const SymbolDef *d = use->symbolRef.isEmpty() ? nullptr : symbolFor(use->symbolRef);
    if (d && d->viewBox.isValid() && d->viewBox.width() > 0 && d->viewBox.height() > 0 && use->rect.width() > 0 && use->rect.height() > 0) {
        // width/height on the instance fit the viewBox into that box
        // (preserveAspectRatio xMidYMid meet, the SVG default).
        const qreal s = std::min(use->rect.width() / d->viewBox.width(), use->rect.height() / d->viewBox.height());
        const qreal ox = (use->rect.width() - d->viewBox.width() * s) / 2, oy = (use->rect.height() - d->viewBox.height() * s) / 2;
        t = QTransform::fromTranslate(-d->viewBox.x(), -d->viewBox.y()) * QTransform::fromScale(s, s) * QTransform::fromTranslate(ox, oy) * t;
    }
    return t;
}

QSet<QString> Document::referencedSymbolIds() const {
    QSet<QString> used;
    auto scan = [&](const Node *top) {
        std::vector<Node *> all;
        const_cast<Node *>(top)->collect(all);
        for (const Node *n : all) if (n->type == NodeType::Use && !n->symbolRef.isEmpty()) used.insert(n->symbolRef);
    };
    scan(m_root.get());
    if (m_isolation) scan(m_isolation.get());
    for (const auto &d : symbols) if (d.content) scan(d.content.get());
    for (const auto &d : clips) if (d.content) scan(d.content.get());
    for (const auto &d : patterns) if (d.content) scan(d.content.get());
    return used;
}

int Document::symbolInstanceCount(const QString &id) const {
    std::vector<Node *> all;
    m_root->collect(all);
    int c = 0;
    for (const Node *n : all) if (n->type == NodeType::Use && n->symbolRef == id) ++c;
    return c;
}

bool Document::symbolContains(const QString &id, const QString &wanted) const {
    QSet<QString> seen;
    std::function<bool(const QString &)> walk = [&](const QString &sid) {
        if (seen.contains(sid)) return false;
        seen.insert(sid);
        const SymbolDef *d = symbolFor(sid);
        if (!d) return false;
        std::vector<Node *> all;
        d->content->collect(all);
        for (const Node *n : all) {
            if (n->type != NodeType::Use || n->symbolRef.isEmpty()) continue;
            if (n->symbolRef == wanted || walk(n->symbolRef)) return true;
        }
        return false;
    };
    return walk(id);
}

void Document::claimDefs() {
    for (auto &d : symbols) if (d.content) d.content->owner = this;
    for (auto &d : clips) if (d.content) d.content->owner = this;
    for (auto &d : patterns) if (d.content) d.content->owner = this;
}

// ── isolation ───────────────────────────────────────────────────────────

void Document::enterIsolation(std::unique_ptr<Node> tree) {
    if (m_isolation) { m_isolation->isDocumentRoot = false; m_isolation->owner = nullptr; }
    m_isolation = std::move(tree);
    m_isolation->owner = this;
    m_isolation->isDocumentRoot = true;
    m_textWrapState = -1;
    invalidateIdIndex();
    m_sessionUndo.clear();
    emit isolationChanged();
    emit structureChanged(); emit changed();
    emit undoIndexChanged(); emit undoCleanChanged();
}

std::unique_ptr<Node> Document::leaveIsolation() {
    if (m_isolation) { m_isolation->isDocumentRoot = false; m_isolation->owner = nullptr; }
    std::unique_ptr<Node> out = std::move(m_isolation);
    m_isolation.reset();
    m_textWrapState = -1;
    invalidateIdIndex();
    m_sessionUndo.clear();
    emit isolationChanged();
    emit structureChanged(); emit changed();
    emit undoIndexChanged(); emit undoCleanChanged();
    return out;
}

QSet<QString> Document::referencedClipIds() const {
    QSet<QString> used;
    auto scan = [&](const Node *top) {
        std::vector<Node *> all;
        const_cast<Node *>(top)->collect(all);
        for (const Node *n : all) {
            if (!n->clipRef.isEmpty()) used.insert(n->clipRef);
            if (!n->maskRef.isEmpty()) used.insert(n->maskRef);
        }
    };
    scan(m_root.get());
    if (m_isolation) scan(m_isolation.get());
    for (const auto &d : symbols) if (d.content) scan(d.content.get());
    for (const auto &d : patterns) if (d.content) scan(d.content.get());
    return used;
}

void Document::notifyNodeChanged(const QString &id) {
    QScopedValueRollback<const QStringList *> transforms(m_transformChangeIds,nullptr);
    QScopedValueRollback<bool> geometry(m_geometryOnlyChange,false);
    QScopedValueRollback<std::optional<QPointF>> translation(m_transformTranslation,{});
    m_textWrapState = -1;
    invalidateIdIndex();
    emit nodeChanged(id);emit changed();
}
void Document::notifyTransformsChanged(const QStringList &ids,bool geometryOnly,std::optional<QPointF> delta) {
    QScopedValueRollback<const QStringList *> transforms(m_transformChangeIds,&ids);
    QScopedValueRollback<bool> geometry(m_geometryOnlyChange,geometryOnly);
    QScopedValueRollback<std::optional<QPointF>> translation(m_transformTranslation,geometryOnly ? delta : std::nullopt);
    m_textWrapState = -1;
    emit nodeChanged({});emit changed();
}
