#include "core/artworkimport.h"
#include "color/colorpipeline.h"
#include "color/artworkcolors.h"
#include "backend.h"
#include "core/characterbridge.h"
#include "core/pdfblend.h"
#include "core/pdfdevicen.h"
#include "core/printpdf.h"
#include "uigraphics.h"
#include "windowmanager.h"
#include "core/effects.h"
#include "core/brushes.h"
#include "scripting.h"
#include "scriptlibrary.h"
#include "commandregistry.h"
#include "macrorecorder.h"
#include "core/exporter.h"
#include "core/geometry.h"
#include "core/renderer.h"
#include "core/svgio.h"
#include "core/tracer.h"
#include "core/colorproof.h"
#include "core/printcolor.h"
#include "core/pdfimport.h"
#include "core/psimport.h"
#include "core/dxf.h"
#include "core/rasterlayers.h"
#include "core/textlayout.h"
#include "core/hyphenation.h"
#include <QWaitCondition>
#include <QThreadPool>
#include <QMutex>
#include <QFontDatabase>
#include <QRawFont>
#include <QQuickTextDocument>
#include <QTextDocument>
#include <QTextCursor>
#include <QTextBlock>
#include <QTextLayout>
#include <QInputMethodEvent>
#include <unicode/uchar.h>
#include "historymodel.h"
#include "objectmodel.h"
#include <QBuffer>
#include <QClipboard>
#include <QRegularExpression>
#include <QImageReader>
#include <QPainterPathStroker>
#include <QFileInfo>
#include <QImageWriter>
#include <QGuiApplication>
#include <QMimeData>
#include <QSaveFile>
#include <QScopedValueRollback>
#include <QLockFile>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QSettings>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QTimer>
#include <QSet>
#include <QtMath>
#include <algorithm>
#include <limits>
#include <functional>
#include <unistd.h>

namespace {
// Numeric entry points reachable from QML, scripts and the CLI take any
// double; std::clamp and friends pass NaN straight through.
bool allFinite(std::initializer_list<qreal> values) { for (qreal v : values) if (!std::isfinite(v)) return false; return true; }
bool finiteTransform(const QTransform &t) { return allFinite({t.m11(), t.m12(), t.m13(), t.m21(), t.m22(), t.m23(), t.m31(), t.m32(), t.m33()}); }
bool nonUnitCharacterScaleProps(const QVariantMap &props) {
    for (const auto &key : {QStringLiteral("characterScaleX"), QStringLiteral("characterScaleY")}) {
        const auto it = props.constFind(key);
        if (it != props.cend() && it->isValid() && !it->isNull() && it->toDouble() != 100) return true;
    }
    return false;
}
bool nonUnitCharacterScales(const TextData &text) {
    return text.characterScaleX != 100 || text.characterScaleY != 100
        || (text.terminalProps && nonUnitCharacterScaleProps(*text.terminalProps))
        || std::any_of(text.runs.cbegin(), text.runs.cend(), [](const TextRun &run) { return nonUnitCharacterScaleProps(run.props); });
}
void retainReferencePointLayout(const TextData &before, TextData &after) {
    if (after.pointLayoutVersion == 0 && before != after
        && (before.usesReferencePointLayout() || after.hasCharacterScaleFormatting()))
        after.pointLayoutVersion = 1;
}

const QMap<QString, QString> kToolLabels = {
    {QStringLiteral("roundedrect"), QStringLiteral("Rounded Rectangle")},
    {QStringLiteral("arc"), QStringLiteral("Arc")},
    {QStringLiteral("rectgrid"), QStringLiteral("Rectangular Grid")},
    {QStringLiteral("polargrid"), QStringLiteral("Polar Grid")},
    {QStringLiteral("scissors"), QStringLiteral("Scissors")},
    {QStringLiteral("addanchor"), QStringLiteral("Add Anchor Point")},
    {QStringLiteral("deleteanchor"), QStringLiteral("Delete Anchor Point")},
    {QStringLiteral("anchorconvert"), QStringLiteral("Anchor Point")},
    {QStringLiteral("magicwand"), QStringLiteral("Magic Wand")},

    {QStringLiteral("select"), QStringLiteral("Selection")}, {QStringLiteral("node"), QStringLiteral("Direct Selection")},
    {QStringLiteral("pen"), QStringLiteral("Pen")}, {QStringLiteral("rect"), QStringLiteral("Rectangle")},
    {QStringLiteral("ellipse"), QStringLiteral("Ellipse")}, {QStringLiteral("line"), QStringLiteral("Line")},
    {QStringLiteral("text"), QStringLiteral("Type")}, {QStringLiteral("hand"), QStringLiteral("Hand")},
    {QStringLiteral("zoom"), QStringLiteral("Zoom")}, {QStringLiteral("artboard"), QStringLiteral("Artboard")},
    {QStringLiteral("gradient"), QStringLiteral("Gradient")}, {QStringLiteral("mesh"), QStringLiteral("Gradient Mesh")}, {QStringLiteral("polygon"), QStringLiteral("Polygon")}, {QStringLiteral("spiral"), QStringLiteral("Spiral")}, {QStringLiteral("arrow"), QStringLiteral("Arrow")}, {QStringLiteral("callout"), QStringLiteral("Callout")},
    {QStringLiteral("star"), QStringLiteral("Star")}, {QStringLiteral("pencil"), QStringLiteral("Pencil")},
    {QStringLiteral("curvature"), QStringLiteral("Curvature")}, {QStringLiteral("brush"), QStringLiteral("Paintbrush")},
    {QStringLiteral("knife"), QStringLiteral("Knife")}, {QStringLiteral("eraser"), QStringLiteral("Eraser")}, {QStringLiteral("blob"), QStringLiteral("Blob Brush")}, {QStringLiteral("smooth"), QStringLiteral("Smooth")}, {QStringLiteral("calligraphy"), QStringLiteral("Calligraphy")}, {QStringLiteral("reshape"), QStringLiteral("Reshape")}, {QStringLiteral("eyedropper"), QStringLiteral("Eyedropper")},
    {QStringLiteral("width"), QStringLiteral("Width")}, {QStringLiteral("lasso"), QStringLiteral("Lasso")}, {QStringLiteral("measure"), QStringLiteral("Measure")},
    {QStringLiteral("rotate"), QStringLiteral("Rotate")}, {QStringLiteral("scale"), QStringLiteral("Scale")},
    {QStringLiteral("shear"), QStringLiteral("Shear")}, {QStringLiteral("reflect"), QStringLiteral("Reflect")},
    {QStringLiteral("freetransform"), QStringLiteral("Free Transform")},
    {QStringLiteral("shapebuilder"), QStringLiteral("Shape Builder")}, {QStringLiteral("livepaint"), QStringLiteral("Live Paint")}, {QStringLiteral("livepaintselect"), QStringLiteral("Live Paint Selection")}, {QStringLiteral("touchtype"), QStringLiteral("Touch Type")}, {QStringLiteral("envelope"), QStringLiteral("Envelope")}, {QStringLiteral("puppet"), QStringLiteral("Puppet Warp")}, {QStringLiteral("perspective"), QStringLiteral("Perspective Grid")}, {QStringLiteral("perspectiveselect"), QStringLiteral("Perspective Selection")},
    {QStringLiteral("liquify"), QStringLiteral("Liquify")}, {QStringLiteral("join"), QStringLiteral("Join")}, {QStringLiteral("shaper"), QStringLiteral("Shaper")}, {QStringLiteral("blend"), QStringLiteral("Blend")}, {QStringLiteral("symbolspray"), QStringLiteral("Symbol Sprayer")}, {QStringLiteral("slice"), QStringLiteral("Slice")}, {QStringLiteral("graph"), QStringLiteral("Graph")}
};
}

Backend::Backend(QObject *parent) : QObject(parent), m_doc(new Document(this)) {
    connect(this, &Backend::documentChanged, this, [this] { if (m_doc) noteRecentFile(m_doc->filePath); });
    connect(this, &Backend::sceneChanged, this, [this] {
        const auto previousBounds = m_selectionBoundsCache;
        ++m_sceneChangeSerial; m_selectionBoundsCache.reset(); m_selectionExportBoundsCache.reset();
        const auto translation = committedTranslation();
        const auto committed = committedTransformIds();
        if (translation && previousBounds) {
            const auto &ids = committed;
            if (ids.size() == m_selection.size()
                && (ids == m_selection
                    || QSet<QString>(ids.cbegin(), ids.cend()) == QSet<QString>(m_selection.cbegin(), m_selection.cend())))
                m_selectionBoundsCache = previousBounds->translated(*translation);
        }
        // Verified transform commits preserve node identities just as live
        // transforms do. Ordinary changes still discard pointers immediately.
        if (!transformSceneChange() && committed.isEmpty()) {
            m_selectionLookup.reset(); m_documentColorsCache.reset();
        }
        if (!transformSceneChange()) { m_editBounds.clear(); m_editTranslationBounds.reset(); }
        else if (m_editTranslationBounds && m_editTransform.type() <= QTransform::TxTranslate)
            m_selectionBoundsCache = m_editTranslationBounds->translated(m_editTransform.dx(), m_editTransform.dy());
    });
    // QML sequence/model reads can call the getter many times per binding.
    // Invalidate before model observers run, not on ordinary selection changes.
    connect(this, &Backend::structureChanged, this, [this] { m_documentColorsCache.reset(); });
    connect(this, &Backend::selectionChanged, this, [this] { m_selectionBoundsCache.reset(); m_selectionExportBoundsCache.reset(); });
    connect(this, &Backend::selectionChanged, this, &Backend::selectionGeometryChanged);
    connect(this, &Backend::selectionChanged, this, &Backend::tabContextChanged);
    connect(this, &Backend::selectionChanged, this, [this] { if (m_hasPivot && m_selection != m_pivotSelection) clearTransformPivot(); });
    connect(this, &Backend::selectionChanged, this, [this] { if (!m_partInstance.isEmpty() && !m_selection.contains(m_partInstance)) { m_partInstance.clear(); m_partId.clear(); emit appearanceChanged(); } });
    connect(this, &Backend::documentAboutToChange, this, [this] { m_selectionLookup.reset(); m_documentColorsCache.reset(); });
    m_default.fill = Paint::solid(Qt::white);
    m_default.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13));
    m_default.stroke.width = 1;
    m_objects = new ObjectModel(this, this);
    m_history = new HistoryModel(this, this);
    loadExportQueue();
    loadPreferences();
    m_statusTimer = new QTimer(this);
    m_statusTimer->setSingleShot(true);
    connect(m_statusTimer, &QTimer::timeout, this, [this] {
        if (m_statusHeld || m_status.isEmpty()) return;
        m_status.clear();
        emit statusChanged();
    });
    m_autosaveTimer = new QTimer(this);
    {
        bool ok = false;
        const int ms = qEnvironmentVariableIntValue("OMAVECTOR_AUTOSAVE_MS", &ok);
        m_autosaveTimer->setInterval(ok && ms > 0 ? ms : m_autosaveMinutes * 60000);
    }
    connect(m_autosaveTimer, &QTimer::timeout, this, [this] { requestBackgroundSave(true); });
    m_autosaveTimer->start();
    scanRecovery();
    scanLibraries();
    scanTemplates();
    m_scriptLibrary = new ScriptLibrary(this);
    m_doc->initBlank(QSizeF(1920, 1080));
    m_documents << makeSession(m_doc);
    activeSession().initialSvg = m_doc->toSvg();
    hookDocument(m_doc);
    connect(this, &Backend::documentChanged, this, &Backend::documentsChanged);
    m_macroRecorder = new MacroRecorder(this);
    startExternalMonitoring();
}

Backend::~Backend() { stopTextDraft(); stopFileAction(); stopSessionRestore(); stopExternalMonitoring(); stopForegroundSave(); stopBackgroundSave(); stopImport(); stopNativeJob(); stopExport(); stopPackage(); }

void Backend::hookDocument(Document *doc) {
    // Resource descriptors are independent of verified geometry changes. Keep
    // invalidation before observers that might synchronously request a scan,
    // and listen to every document, including inactive tabs.
    auto resourcesChanged = [this, doc] { invalidateExternalResources(doc); };
    connect(doc, &Document::structureChanged, this, resourcesChanged);
    connect(doc, &Document::isolationChanged, this, resourcesChanged);
    connect(doc, &Document::filePathChanged, this, resourcesChanged);
    connect(doc, &Document::nodeChanged, this, [this, doc] {
        if (!doc->geometryOnlyChange()) invalidateExternalResources(doc);
    });
    auto changed = [this, doc] {
        for (const auto &session : m_documents) if (session->doc == doc) { session->snapshotDirty = true; ++session->snapshotRevision; }
        requestSessionSave();
    };
    connect(doc, &Document::changed, this, changed);
    connect(doc, &Document::filePathChanged, this, changed);
    connect(doc, &Document::structureChanged, this, [this, doc] { if (doc != m_doc) return; m_selectionLookup.reset(); pruneSelection(); emit structureChanged(); emit sceneChanged(); emit selectionChanged(); emit appearanceChanged(); });
    connect(doc, &Document::nodeChanged, this, [this, doc] {
        if (doc != m_doc) return;
        // Only the next notification from a verified, simple move qualifies.
        // Consume this before calling observers: a reentrant style/tree edit
        // still needs every ordinary inspector and object-model notification.
        const bool geometryOnly = m_geometryCommitPending || doc->geometryOnlyChange(); m_geometryCommitPending = false;
        {
            QScopedValueRollback<quint64> committed(m_committedTransformSerial,
                doc->transformChangeIds().isEmpty() ? 0 : m_sceneChangeSerial+1);
            emit sceneChanged();
        }
        if (geometryOnly) emit selectionGeometryChanged();
        else { emit selectionChanged(); emit appearanceChanged(); emit structureChanged(); }
        if (m_tool == QLatin1String("livepaint")) emit viewChanged();
    });
    connect(doc, &Document::artboardsChanged, this, [this, doc] { if (doc != m_doc) return; emit structureChanged(); emit unitsChanged(); emit sceneChanged(); });
    connect(doc, &Document::gridsChanged, this, [this, doc] { if (doc != m_doc) return; emit structureChanged(); emit viewChanged(); emit sceneChanged(); });
    connect(doc, &Document::unitsChanged, this, [this, doc] { if (doc != m_doc) return; emit unitsChanged(); emit viewChanged(); emit sceneChanged(); });
    connect(doc, &Document::guidesChanged, this, [this, doc] { if (doc != m_doc) return; emit guidesChanged(); emit sceneChanged(); });
    connect(doc, &Document::filePathChanged, this, [this, doc] { emit documentsChanged(); if (doc == m_doc) emit documentChanged(); });
    // The document forwards whichever undo stack is active (its own, or a
    // symbol edit session's).
    connect(doc, &Document::undoIndexChanged, this, [this, doc] { emit documentsChanged(); if (doc != m_doc) return; emit historyChanged(); emit documentChanged(); });
    connect(doc, &Document::undoCleanChanged, this, [this, doc] { emit documentsChanged(); if (doc == m_doc) emit documentChanged(); });
    connect(doc, &Document::isolationChanged, this, [this, doc] { if (doc != m_doc) return; emit symbolEditChanged(); emit historyChanged(); emit documentChanged(); });
}


QString Backend::version() const { return QStringLiteral(OMAVECTOR_VERSION); }
QString Backend::toolLabel() const { return kToolLabels.value(m_tool, m_tool); }

bool Backend::validSessionTool(const QString &tool) { return kToolLabels.contains(tool); }
QStringList Backend::toolNames() { return kToolLabels.keys(); }

void Backend::setTool(const QString &t) {
    if (t == m_tool || !kToolLabels.contains(t)) return;
    if (m_tool == QLatin1String("shapebuilder") || m_tool == QLatin1String("livepaint")) endShapeBuilder();
    if (m_tool == QLatin1String("livepaintselect")) clearLivePaintSelection();
    m_tool = t;
    if (t == QLatin1String("shapebuilder") || t == QLatin1String("livepaint")) beginShapeBuilder();
    if (t == QLatin1String("slice") && !m_showSlices) { m_showSlices = true; emit viewChanged(); }
    emit toolChanged();
    emit sceneChanged();
}

QObject *Backend::scriptLibrary() const { return m_scriptLibrary; }
QObject *Backend::macros() const { return m_macroRecorder; }
bool Backend::scriptRunning() const { return Scripting::running(this); }
void Backend::cancelScript() { Scripting::cancel(this); }
QVariantList Backend::commandRegistry() const { return CommandRegistry::entries(this); }
QVariantMap Backend::executeCommand(const QString &name, const QVariantList &args) {
    if (!CommandRegistry::recordable(name)) return {{"ok", false}, {"error", tr("Unknown macro command: %1").arg(name)}};
    const QString kind = metaObject()->indexOfProperty(name.toLatin1()) >= 0 ? QStringLiteral("set") : QStringLiteral("call");
    auto result = CommandRegistry::invoke(this, kind, name, args);
    if (result.value("ok").toBool() && result.value("value").metaType().id() == QMetaType::Bool && !result.value("value").toBool()) return {{"ok", false}, {"error", tr("Command failed: %1").arg(name)}};
    return result;
}
bool Backend::insertRecordedArtwork(const QString &svg) {
    CommandScope recording(this, QStringLiteral("insertRecordedArtwork"), {svg});
    return importSvg(svg, tr("Insert Artwork"), QString());
}
bool Backend::applyRecordedTransform(const QVariantList &v) {
    if (v.size() != 9) return false;
    qreal a[9];
    for (int i = 0; i < 9; ++i) { bool ok; a[i] = v[i].toDouble(&ok); if (!ok || !qIsFinite(a[i])) return false; }
    CommandScope recording(this, QStringLiteral("applyRecordedTransform"), {v});
    beginEdit(); setEditTransform(QTransform(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8])); endEdit(tr("Transform"));
    return true;
}
QVariantMap Backend::runSavedScript(const QString &id, const QStringList &args) {
    m_scriptLibrary->refresh();
    const auto entry = m_scriptLibrary->entry(id);
    if (entry.isEmpty()) return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), tr("The selected script is no longer available.")}, {QStringLiteral("line"), 0}, {QStringLiteral("output"), QStringList()}};
    return runScript(entry.value(QStringLiteral("source")).toString(), entry.value(QStringLiteral("name")).toString(), args);
}
QVariantMap Backend::runScript(const QString &source, const QString &name, const QStringList &args) { return Scripting::run(this, source, name, args).toMap(); }
QVariantMap Backend::runScriptFile(const QUrl &url, const QStringList &args) { return Scripting::runFile(this, url.isLocalFile() ? url.toLocalFile() : url.toString(), args).toMap(); }
QStringList Backend::commands() const { return Scripting::commands(this); }

void Backend::setStatus(const QString &s) {
    if (s.isEmpty()) {
        if (m_statusTimer) m_statusTimer->stop();
        if (m_status.isEmpty()) return;
        m_status.clear();
        emit statusChanged();
        return;
    }
    const bool changed = (s != m_status);
    m_status = s;
    if (m_statusTimer && !m_statusHeld && m_statusTimeoutMs > 0) m_statusTimer->start(m_statusTimeoutMs);
    if (changed) emit statusChanged();
}
void Backend::setStatusHold(bool hold) {
    if (m_statusHeld == hold) return;
    m_statusHeld = hold;
    if (!m_statusTimer) return;
    if (hold) m_statusTimer->stop();
    else if (!m_status.isEmpty() && m_statusTimeoutMs > 0) m_statusTimer->start(m_statusTimeoutMs);
}
void Backend::setStatusTimeoutMs(int ms) {
    m_statusTimeoutMs = std::max(0, ms);
    if (!m_statusTimer) return;
    if (m_statusTimeoutMs == 0) m_statusTimer->stop();
    else if (!m_status.isEmpty() && !m_statusHeld) m_statusTimer->start(m_statusTimeoutMs);
}

// ── appearance ──────────────────────────────────────────────────────────

namespace {
Node *firstInSubtree(Node *node, bool text) {
    if (text ? node->type == NodeType::Text : node->hasOwnStyle()) return node;
    for (const auto &child : node->children) if (auto *found = firstInSubtree(child.get(), text)) return found;
    return nullptr;
}
}

Node *Backend::firstSelectedShape() const {
    prepareSelectionLookup();
    auto &lookup = *m_selectionLookup;
    if (!lookup.shapeKnown) {
        lookup.shapeKnown = true;
        for (Node *node : lookup.nodes) if ((lookup.shape = firstInSubtree(node, false))) break;
    }
    return lookup.shape;
}

// ── paints & gradients ──────────────────────────────────────────────────

Paint Backend::currentPaint(bool fill) const {
    if (partNode()) return partPaint(fill);
    const Node *n = firstSelectedShape();
    if (fill && n && n->type == NodeType::Text && textHead(const_cast<Node *>(n))->text.hasNamedCharacterStyles()) return currentPaintFor(QStringLiteral("fill"));
    return n ? (fill ? n->style.fill : n->style.stroke.paint) : (fill ? m_default.fill : m_default.stroke.paint);
}

// ── symbol part overrides ───────────────────────────────────────────────

const Node *Backend::partNode() const {
    if (m_partInstance.isEmpty() || m_partId.isEmpty()) return nullptr;
    const Node *inst = m_doc->find(m_partInstance);
    const Node *target = inst ? m_doc->useTarget(inst) : nullptr;
    if (!target) return nullptr;
    return const_cast<Node *>(target)->find(m_partId);
}

Paint Backend::partPaint(bool fill) const {
    const Node *part = partNode();
    if (!part) return Paint();
    const Node *inst = m_doc->find(m_partInstance);
    const auto o = inst->overrides.value(m_partId);
    if (fill && o.fill) return *o.fill;
    if (!fill && o.stroke) return *o.stroke;
    return fill ? part->style.fill : part->style.stroke.paint;
}

void Backend::setPartPaint(bool fill, const Paint &paint, const QString &text) {
    Node *inst = m_doc->find(m_partInstance);
    if (!inst || !partNode()) return;
    const NodeProps before = inst->props();
    NodeProps::PartOverride o = inst->overrides.value(m_partId);
    if (fill) o.fill = paint; else o.stroke = paint;
    inst->overrides.insert(m_partId, o);
    const NodeProps after = inst->props();
    inst->setProps(before);
    if (after != before) commitProps(inst->id, before, after, text);
    emit appearanceChanged();
}

void Backend::selectPart(const QString &instanceId, const QString &partId) {
    const Node *inst = m_doc->find(instanceId);
    if (!inst || !inst->isUse() || partId.isEmpty()) { clearPartSelection(); return; }
    if (!m_selection.contains(instanceId)) setSelection({instanceId});
    m_partInstance = instanceId; m_partId = partId;
    emit selectionChanged(); emit appearanceChanged();
    const Node *part = partNode();
    setStatus(part ? QStringLiteral("Part \"%1\" of this instance: the fill and stroke controls now edit it here only").arg(selectedPartName()) : QStringLiteral("No such part"));
}

void Backend::clearPartSelection() {
    if (m_partInstance.isEmpty() && m_partId.isEmpty()) return;
    m_partInstance.clear(); m_partId.clear();
    emit selectionChanged(); emit appearanceChanged();
}

QString Backend::selectedPartName() const {
    const Node *part = partNode();
    if (!part) return QString();
    return part->name.isEmpty() ? nodeTypeName(part->type) + QStringLiteral(" ") + part->id : part->name;
}

bool Backend::partOverridden() const {
    const Node *inst = m_partInstance.isEmpty() ? nullptr : m_doc->find(m_partInstance);
    return inst && inst->overrides.contains(m_partId) && !inst->overrides.value(m_partId).empty();
}

void Backend::resetPartOverride() {
    Node *inst = m_doc->find(m_partInstance);
    if (!inst || !inst->overrides.contains(m_partId)) return;
    const NodeProps before = inst->props();
    inst->overrides.remove(m_partId);
    const NodeProps after = inst->props();
    inst->setProps(before);
    commitProps(inst->id, before, after, QStringLiteral("Reset Part"));
    emit appearanceChanged();
}

QString Backend::partAt(const QString &instanceId, const QPointF &docPoint, qreal tolerance) const {
    const Node *inst = m_doc->find(instanceId);
    const Node *target = inst ? m_doc->useTarget(inst) : nullptr;
    if (!target || inst->symbolRef.isEmpty()) return QString();
    const QPointF local = (m_doc->useTransform(inst) * inst->worldTransform()).inverted().map(docPoint);
    std::vector<Node *> all; const_cast<Node *>(target)->collect(all);
    for (auto it = all.rbegin(); it != all.rend(); ++it)
        if ((*it)->hasOwnStyle() && (*it)->visible && Geometry::hitTest(*it, local, tolerance)) return (*it)->id;
    return QString();
}

QPainterPath Backend::partOutline() const {
    const Node *part = partNode();
    if (!part) return QPainterPath();
    const Node *inst = m_doc->find(m_partInstance);
    return (part->worldTransform() * m_doc->useTransform(inst) * inst->worldTransform()).map(part->localPath());
}

QString Backend::paintKind(const Paint &p) {
    switch (p.kind) {
    case Paint::None: return QStringLiteral("none");
    case Paint::Color: return QStringLiteral("color");
    case Paint::Linear: return QStringLiteral("linear");
    case Paint::Radial: return QStringLiteral("radial");
    case Paint::Reference: return QStringLiteral("reference");
    case Paint::Pattern: return QStringLiteral("pattern");
    case Paint::Mesh: return QStringLiteral("mesh");
    case Paint::Freeform: return QStringLiteral("freeform");
    }
    return QStringLiteral("none");
}

QVariantList Backend::stopList(const Paint &p) {
    QVariantList out;
    if (p.isGradient()) for (const GradientStop &s : p.stops) out << QVariantMap{{QStringLiteral("offset"), s.offset}, {QStringLiteral("color"), s.color}};
    return out;
}
QVariantList Backend::authoredStopList(const Paint &p) const {
    QVariantList out;
    for (int i:PdfBlend::gradientStopSamples(p,m_doc->defsXml)) {
        const auto &s=p.stops[i];out << QVariantMap{{QStringLiteral("offset"),s.offset},{QStringLiteral("color"),s.color}};
    }
    return out;
}
int Backend::selectedGradientSample(const Paint &p) const {
    const auto samples=PdfBlend::gradientStopSamples(p,m_doc->defsXml);
    return samples.isEmpty() ? 0 : samples[std::clamp(m_selectedStop,0,int(samples.size())-1)];
}

qreal Backend::gradientAngle(const Paint &p) {
    if (!p.isGradient()) return 0;
    const QPointF d = p.g2 - p.g1;
    if (p.kind == Paint::Radial || (d.x() == 0 && d.y() == 0)) return 0;
    qreal a = qRadiansToDegrees(std::atan2(d.y(), d.x()));
    if (a < 0) a += 360;
    return std::round(a * 10) / 10;
}

QRectF Backend::fillBox(const Node *n) { return n->localPath().boundingRect(); }

int Backend::selectedStop() const {
    const Paint p = currentPaint(true);
    if (!p.isGradient() || p.stops.isEmpty()) return 0;
    return std::clamp(m_selectedStop, 0, int(PdfBlend::gradientStopSamples(p,m_doc->defsXml).size()) - 1);
}
void Backend::setSelectedStop(int i) { i = std::max(0, i); if (i == m_selectedStop) return; m_selectedStop = i; emit appearanceChanged(); }

Paint *Backend::paintSlot(Node *n, const QString &target) {
    if (!n) return nullptr;
    if (target == QLatin1String("stroke")) return &n->style.stroke.paint;
    if (target.startsWith(QLatin1String("extra:"))) {
        const int i = target.mid(6).toInt();
        return i >= 0 && i < n->style.extras.size() ? &n->style.extras[i].activePaint() : nullptr;
    }
    return n->type == NodeType::Line ? nullptr : &n->style.fill;
}

Paint Backend::currentPaintFor(const QString &target) const {
    if (partNode() && !target.startsWith(QLatin1String("extra:"))) return partPaint(target != QLatin1String("stroke"));
    if (Node *n = firstSelectedShape()) {
        if (const Paint *p = paintSlot(n, target)) {
            if (target == QLatin1String("fill") && p->kind == Paint::Color && n->type == NodeType::Text && textHead(n)->text.hasNamedCharacterStyles()) {
                const auto properties = characterQueryProperties(textHead(n)->text);
                const QColor color(properties.value(QStringLiteral("fill")).toString());
                if (color.isValid()) {
                    Paint resolved = Paint::solid(color); resolved.pdfSource = properties.value(QStringLiteral("fillSource")).toString();
                    resolved.opacity = p->opacity; resolved.overprint = p->overprint; return resolved;
                }
            }
            return *p;
        }
        return Paint();
    }
    return target == QLatin1String("stroke") ? m_default.stroke.paint : m_default.fill;
}

void Backend::mutatePaint(const QString &target, const std::function<void(Paint &)> &fn, const QString &text) {
    if (partNode()) {
        // A selected part: the edit lands in this instance's override, not the symbol.
        if (target.startsWith(QLatin1String("extra:"))) return;
        const bool fill = target != QLatin1String("stroke");
        Paint p = partPaint(fill);
        fn(p);
        setPartPaint(fill, p, text);
        return;
    }
    if (m_selection.isEmpty()) {
        if (target.startsWith(QLatin1String("extra:"))) return;
        fn(target == QLatin1String("stroke") ? m_default.stroke.paint : m_default.fill);
        emit appearanceChanged();
        return;
    }
    forEachSelectedShape([&](Node *n) { if (Paint *p = paintSlot(n, target)) fn(*p); }, text);
}

void Backend::setPaintKind(const QString &target, const QString &kind) {
    if (kind == QLatin1String("freeform")) { makeFreeform(target); return; }
    CommandScope recording(this, QStringLiteral("setPaintKind"), {QVariant::fromValue(target), QVariant::fromValue(kind)});
    mutatePaint(target, [&](Paint &p) {
        if (kind == QLatin1String("color")) {
            if (p.kind == Paint::Color) return;
            p = Paint::solid(p.representative());
            return;
        }
        const Paint::Kind want = kind == QLatin1String("radial") ? Paint::Radial : Paint::Linear;
        if (p.kind == want) return;
        if (p.isGradient()) { p.kind = want; if (want == Paint::Radial) { p.g1 = p.g2 = QPointF(0.5, 0.5); p.radius = 0.5; } else { p.g1 = QPointF(0, 0.5); p.g2 = QPointF(1, 0.5); } return; }
        const QColor base = p.kind == Paint::Color ? p.color : QColor(Qt::white);
        const QColor other = base.lightnessF() < 0.5 ? QColor(Qt::white) : QColor(0x0B, 0x0E, 0x13);
        const qreal op = p.kind == Paint::None ? 1.0 : p.opacity;
        p = Paint::linear(base, other);
        p.opacity = op;
        if (want == Paint::Radial) { p.kind = Paint::Radial; p.g1 = p.g2 = QPointF(0.5, 0.5); p.radius = 0.5; }
    }, kind == QLatin1String("color") ? QStringLiteral("Solid Colour") : kind == QLatin1String("radial") ? QStringLiteral("Radial Gradient") : QStringLiteral("Linear Gradient"));
}

void Backend::setStopColor(const QString &target, int index, const QColor &c, bool keepAlpha) {
    CommandScope recording(this, QStringLiteral("setStopColor"), {QVariant::fromValue(target), QVariant::fromValue(index), QVariant::fromValue(c), QVariant::fromValue(keepAlpha)});
    mutatePaint(target, [&](Paint &p) { PdfBlend::setGradientStopColor(p,index,c,keepAlpha,m_doc->defsXml); }, QStringLiteral("Stop Colour"));
}

void Backend::setStopOffset(const QString &target, int index, qreal offset) {
    CommandScope recording(this, QStringLiteral("setStopOffset"), {QVariant::fromValue(target), QVariant::fromValue(index), QVariant::fromValue(offset)});
    if (!std::isfinite(offset)) return;
    offset = std::clamp<qreal>(offset, 0, 1);
    mutatePaint(target, [&](Paint &p) { PdfBlend::setGradientStopOffset(p,index,offset,m_doc->defsXml); }, QStringLiteral("Move Stop"));
}

int Backend::addStop(const QString &target, qreal offset) {
    if (!std::isfinite(offset)) return -1;
    offset = std::clamp<qreal>(offset, 0, 1);
    int newIndex = -1;
    mutatePaint(target, [&](Paint &p) {
        newIndex=PdfBlend::addGradientStop(p,offset,m_doc->defsXml);
    }, QStringLiteral("Add Stop"));
    if (newIndex >= 0) setSelectedStop(newIndex);
    return newIndex;
}

void Backend::removeStop(const QString &target, int index) {
    CommandScope recording(this, QStringLiteral("removeStop"), {QVariant::fromValue(target), QVariant::fromValue(index)});
    bool removed = false;
    mutatePaint(target, [&](Paint &p) { removed |= PdfBlend::removeGradientStop(p,index,m_doc->defsXml); }, QStringLiteral("Delete Stop"));
    if (removed && m_selectedStop >= index && m_selectedStop > 0) setSelectedStop(m_selectedStop - 1);
}

void Backend::setGradientAngle(const QString &target, qreal degrees) {
    CommandScope recording(this, QStringLiteral("setGradientAngle"), {QVariant::fromValue(target), QVariant::fromValue(degrees)});
    if (!std::isfinite(degrees)) return;
    const qreal rad = qDegreesToRadians(degrees);
    mutatePaint(target, [&](Paint &p) {
        if (p.kind != Paint::Linear) return;
        const QPointF c = (p.g1 + p.g2) / 2;
        const qreal len = p.objectBounds ? 1.0 : QLineF(p.g1, p.g2).length();
        const QPointF d(std::cos(rad) * len / 2, std::sin(rad) * len / 2);
        p.g1 = c - d; p.g2 = c + d;
    }, QStringLiteral("Gradient Angle"));
}

void Backend::setGradientSpread(const QString &target, int spread) {
    CommandScope recording(this, QStringLiteral("setGradientSpread"), {QVariant::fromValue(target), QVariant::fromValue(spread)});
    mutatePaint(target, [&](Paint &p) { if (p.isGradient()) p.spread = Paint::Spread(std::clamp(spread, 0, 2)); }, QStringLiteral("Gradient Spread"));
}

void Backend::reverseGradient(const QString &target) {
    mutatePaint(target, [&](Paint &p) { PdfBlend::reverseGradient(p,m_doc->defsXml); }, QStringLiteral("Reverse Gradient"));
}

bool Backend::applyGradient(const QString &target, const QVariantList &stops, const QString &kind) {
    if (kind != QLatin1String("linear") && kind != QLatin1String("radial")) { setStatus(tr("Unknown gradient kind “%1”: use linear or radial.").arg(kind)); return false; }
    QList<GradientStop> gs;
    for (const QVariant &v : stops) {
        const QVariantMap m = v.toMap();
        if (m.isEmpty()) { const QVariantList pair = v.toList(); if (pair.size() == 2) gs.append({pair[0].toDouble(), pair[1].value<QColor>()}); continue; }
        gs.append({m.value(QStringLiteral("offset")).toDouble(), m.value(QStringLiteral("color")).value<QColor>()});
    }
    bool valid = gs.size() >= 2;
    for (const GradientStop &g : gs) valid = valid && std::isfinite(g.offset) && g.color.isValid();
    if (!valid) { setStatus(tr("A gradient needs at least two stops, each with a finite offset and a colour.")); return false; }
    mutatePaint(target, [&](Paint &p) {
        const qreal op = p.kind == Paint::None ? 1.0 : p.opacity;
        if (!p.isGradient()) { p = Paint::linear(Qt::white, Qt::black); }
        p.kind = kind == QLatin1String("radial") ? Paint::Radial : Paint::Linear;
        p.stops = gs; p.opacity = op; p.pdfSource.clear();
    }, QStringLiteral("Apply Gradient"));
    return true;
}

QVariantList Backend::gradientLine(const QString &target) const {
    const Node *n = firstSelectedShape();
    if (!n) return {};
    const Paint *pp = paintSlot(const_cast<Node *>(n), target);
    if (!pp || !pp->isGradient()) return {};
    const Paint &p = *pp;
    const QRectF box = fillBox(n);
    const QTransform w = n->worldTransform();
    const QPointF a = w.map(p.toLocal(p.g1, box));
    const QPointF b = w.map(p.toLocal(p.kind == Paint::Linear ? p.g2 : p.g1 + QPointF(p.radius, 0), box));
    return {a.x(), a.y(), b.x(), b.y()};
}

void Backend::applyGradientLine(Node *n, bool fill, const QPointF &aDoc, const QPointF &bDoc) {
    Paint &p = fill ? n->style.fill : n->style.stroke.paint;
    if (!p.isGradient()) return;
    const QRectF box = fillBox(n);
    const QTransform inv = n->worldTransform().inverted();
    const QPointF a = p.fromLocal(inv.map(aDoc), box), b = p.fromLocal(inv.map(bDoc), box);
    if (p.kind == Paint::Linear) { p.g1 = a; p.g2 = b; }
    else { p.g1 = p.g2 = a; p.radius = std::max<qreal>(QLineF(a, b).length(), 1e-3); }
}

void Backend::setGradientLine(const QString &target, const QPointF &a, const QPointF &b) {
    const bool fill = target != QLatin1String("stroke");
    forEachSelectedShape([&](Node *n) { applyGradientLine(n, fill, a, b); }, QStringLiteral("Gradient"));
}

QVariantList Backend::documentGradients() const {
    QVariantList out; QSet<QString> seen;
    std::vector<Node *> all; m_doc->root()->collect(all);
    auto add = [&](const Paint &p) {
        if (!p.isGradient() || p.stops.size() < 2) return;
        QVariantList stops = stopList(p);
        QString key; for (const GradientStop &s : p.stops) key += QStringLiteral("%1:%2;").arg(s.offset).arg(s.color.name(QColor::HexArgb));
        if (seen.contains(key)) return;
        seen.insert(key);
        out << QVariantMap{{QStringLiteral("stops"), stops}, {QStringLiteral("kind"), paintKind(p)}};
    };
    for (Node *n : all) { add(n->style.fill); add(n->style.stroke.paint); }
    for (auto it = m_doc->gradients.cbegin(); it != m_doc->gradients.cend(); ++it) add(it.value());
    return out;
}

QColor Backend::fill() const {
    const Paint p = currentPaint(true);
    if (p.isFreeform() && p.freeform.isValid()) return p.freeform.points[std::clamp(m_selectedFreeform,0,int(p.freeform.points.size())-1)].color;
    if (p.isGradient() && !p.stops.isEmpty()) { QColor c = p.stops[selectedGradientSample(p)].color; c.setAlpha(255); return c; }
    if (p.isMesh() && !p.mesh.corners.isEmpty()) { QColor c = p.mesh.corners[std::clamp(m_selectedCorner, 0, int(p.mesh.corners.size()) - 1)].color; c.setAlpha(255); return c; }
    return p.kind == Paint::Color ? p.color : QColor(0x80, 0x80, 0x80);
}
bool Backend::fillNone() const { const Node *n = firstSelectedShape(); return (n ? n->style.fill : m_default.fill).kind == Paint::None; }
QColor Backend::stroke() const {
    const Paint p = currentPaint(false);
    if (p.isFreeform() && p.freeform.isValid()) return p.freeform.points[std::clamp(m_selectedFreeform,0,int(p.freeform.points.size())-1)].color;
    if (p.isGradient() && !p.stops.isEmpty()) { QColor c = p.stops[selectedGradientSample(p)].color; c.setAlpha(255); return c; }
    if (p.isMesh() && !p.mesh.corners.isEmpty()) { QColor c = p.mesh.corners[std::clamp(m_selectedCorner, 0, int(p.mesh.corners.size()) - 1)].color; c.setAlpha(255); return c; }
    return p.kind == Paint::Color ? p.color : QColor(0x80, 0x80, 0x80);
}
bool Backend::strokeNone() const { const Node *n = firstSelectedShape(); return (n ? n->style.stroke.paint : m_default.stroke.paint).kind == Paint::None; }
qreal Backend::strokeWidth() const { const Node *n = firstSelectedShape(); return n ? n->style.stroke.width : m_default.stroke.width; }
qreal Backend::opacity() const { const auto sel = selectedNodes(); return sel.empty() ? m_default.opacity : sel.front()->style.opacity; }
int Backend::strokeCap() const { const Node *n = firstSelectedShape(); const Qt::PenCapStyle c = n ? n->style.stroke.cap : m_default.stroke.cap; return c == Qt::RoundCap ? 1 : c == Qt::SquareCap ? 2 : 0; }
int Backend::strokeJoin() const { const Node *n = firstSelectedShape(); const Qt::PenJoinStyle j = n ? n->style.stroke.join : m_default.stroke.join; return j == Qt::RoundJoin ? 1 : j == Qt::BevelJoin ? 2 : 0; }
QString Backend::blend() const { const auto sel = selectedNodes(); const QString b = sel.empty() ? m_default.blend : sel.front()->style.blend; return b.isEmpty() ? QStringLiteral("normal") : b; }
bool Backend::dashed() const { const Node *n = firstSelectedShape(); return !(n ? n->style.stroke.dash : m_default.stroke.dash).isEmpty(); }
qreal Backend::cornerRadius() const {
    const Node *n = firstSelectedShape();
    if (!n || n->type != NodeType::Rect) return 0;
    // Per-corner radii replace rx: report the one they share, or the largest.
    const qreal corners = *std::max_element(n->cornerRadii.begin(), n->cornerRadii.end());
    return corners > 1e-6 ? corners : std::max(n->rx, n->ry);
}

bool Backend::forEachSelectedShape(const std::function<void(Node *)> &fn, const QString &text, bool guardCharacterScale, bool authorCharacterFill) {
    if (m_selection.isEmpty()) return false;
    std::vector<Node *> targets;
    for (Node *n : selectedNodes()) {
        if (n->hasOwnStyle()) targets.push_back(n);
        else if (!n->isUse()) { std::vector<Node *> all; n->collect(all); for (Node *c : all) if (c->hasOwnStyle()) targets.push_back(c); }
    }
    if (targets.empty()) return false;    // nothing paintable (an instance alone): no empty step
    guardCharacterScale |= std::any_of(targets.cbegin(), targets.cend(), [](const Node *n) {
        return n->type == NodeType::Text && (n->text.usesReferencePointLayout() || n->text.hasNamedCharacterStyles());
    });
    if (guardCharacterScale) {
        QList<SetManyPropsCommand::Change> changes;
        for (Node *n : targets) {
            const NodeProps before = n->props(); fn(n);
            if (n->parent && n->parent->isLivePaint()) {
                if (n->livePaintSource > 0) n->style.fill = Paint::none();
                if (n->isLivePaintFace()) n->style.stroke.paint = Paint::none();
            }
            NodeProps after = n->props(); n->setProps(before);
            if (after.type == NodeType::Text && after.text.hasNamedCharacterStyles()) {
                auto previousPaint = before.style.fill; const auto &paint = after.style.fill;
                previousPaint.opacity = paint.opacity; previousPaint.overprint = paint.overprint;
                const bool changedPaint = previousPaint != paint;
                if ((authorCharacterFill || changedPaint) && paint.kind != Paint::None) {
                    if (paint.kind != Paint::Color || !paint.color.isValid() || paint.color.alpha() != 255 || !paint.global.isEmpty()) {
                        setStatus(tr("Named character styles support opaque process fill colours; this paint cannot be applied.")); return false;
                    }
                    // Toggling an object fill back on reveals its retained
                    // character colours; explicit colour edits author locals.
                    if (authorCharacterFill || (changedPaint && before.style.fill.kind != Paint::None)) {
                        const QVariantMap patch{{"fill", paint.color.name(QColor::HexArgb)}, {"fillSource", paint.pdfSource}}; QString error;
                        if (!CharacterStyles::formatLegacy(after.text, 0, int(after.text.text.size()), patch, &error)) { setStatus(error); return false; }
                        CharacterStyles::Insertion terminal;
                        if (!CharacterStyles::prepareInsertion(after.text, int(after.text.text.size()), 0, patch, terminal, &error)) { setStatus(error); return false; }
                        after.text.characterStyleBindings.terminal() = terminal.association;
                        if (!CharacterStyles::project(after.text, &error)) { setStatus(error); return false; }
                    }
                }
            }
            if (after.type == NodeType::Text) retainReferencePointLayout(before.text, after.text);
            if (after.type == NodeType::Text && !allowTextCandidate(after.text)) return false;
            if (before != after) changes.append({n->id, before, after});
        }
        if (changes.empty()) return true;
        m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, text)); return true;
    }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(text);
    for (Node *n : targets) {
        const NodeProps before = n->props();
        fn(n);
        if (n->parent && n->parent->isLivePaint()) {
            if (n->livePaintSource > 0) n->style.fill = Paint::none();
            if (n->isLivePaintFace()) n->style.stroke.paint = Paint::none();
        }
        const NodeProps after = n->props();
        n->setProps(before);
        if (before != after) st->push(new SetPropsCommand(m_doc, n->id, before, after, text));
    }
    st->endMacro();
    return true;
}

void Backend::setFill(const QColor &c) {
    CommandScope recording(this, QStringLiteral("fill"), {QVariant::fromValue(c)});
    { const Paint p=currentPaint(true); if (p.isFreeform()) { setFreeformPointColor(QStringLiteral("fill"), std::clamp(m_selectedFreeform,0,std::max(0,int(p.freeform.points.size())-1)), c); return; } }
    if (partNode() && currentPaint(true).isGradient()) { setStopColor(QStringLiteral("fill"),selectedStop(),c); return; }
    if (partNode()) { mutatePaint(QStringLiteral("fill"), [&](Paint &p) { const qreal op = p.kind == Paint::None ? 1.0 : p.opacity; p = Paint::solid(c); p.opacity = op; }, QStringLiteral("Fill")); return; }
    if (formatRangeIf(QStringLiteral("fill"), c.name(c.alpha() == 255 ? QColor::HexRgb : QColor::HexArgb).toUpper(), QStringLiteral("Fill"))) return;
    if (currentPaint(true).isGradient()) { setStopColor(QStringLiteral("fill"), selectedStop(), c); return; }
    if (currentPaint(true).isMesh()) { setMeshCornerColor(QStringLiteral("fill"), selectedMeshCorner(), c); return; }
    if (m_tool == QLatin1String("livepaintselect") && !m_lpSelectedFaces.isEmpty()) { m_default.fill = Paint::solid(c); applyFillToLivePaintSelection(); emit appearanceChanged(); return; }
    if (!firstSelectedShape()) { m_default.fill = Paint::solid(c); emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { if (n->type != NodeType::Line) { n->style.fill.kind = Paint::Color; n->style.fill.color = c; n->style.fill.global.clear(); n->style.fill.pdfSource.clear(); } }, QStringLiteral("Fill"), false, true);
}
void Backend::setFillNone(bool none) {
    CommandScope recording(this, QStringLiteral("fillNone"), {QVariant::fromValue(none)});
    if (partNode()) { mutatePaint(QStringLiteral("fill"), [&](Paint &p) { if (none) p = Paint::none(); else if (p.kind == Paint::None) p = Paint::solid(Qt::white); }, none ? QStringLiteral("No Fill") : QStringLiteral("Fill")); return; }
    if (m_selection.isEmpty()) { if (none) m_default.fill = Paint::none(); else if (m_default.fill.kind == Paint::None) m_default.fill = Paint::solid(Qt::white); emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { if (none) n->style.fill.kind = Paint::None; else if (n->style.fill.kind == Paint::None) n->style.fill = Paint::solid(Qt::white); }, none ? QStringLiteral("No Fill") : QStringLiteral("Fill"));
}
void Backend::setStroke(const QColor &c) {
    CommandScope recording(this, QStringLiteral("stroke"), {QVariant::fromValue(c)});
    { const Paint p=currentPaint(false); if (p.isFreeform()) { setFreeformPointColor(QStringLiteral("stroke"), std::clamp(m_selectedFreeform,0,std::max(0,int(p.freeform.points.size())-1)), c); return; } }
    { const Paint p=currentPaint(false); if (p.isGradient()) { setStopColor(QStringLiteral("stroke"),std::clamp(m_selectedStop,0,std::max(0,int(authoredStopList(p).size())-1)),c); return; } }
    if (partNode()) { mutatePaint(QStringLiteral("stroke"), [&](Paint &p) { const qreal op = p.kind == Paint::None ? 1.0 : p.opacity; p = Paint::solid(c); p.opacity = op; }, QStringLiteral("Stroke")); return; }
    { const Paint p = currentPaint(false); if (p.isMesh()) { setMeshCornerColor(QStringLiteral("stroke"), selectedMeshCorner(), c); return; } }
    if (m_tool == QLatin1String("livepaintselect") && !m_lpSelectedEdges.isEmpty()) { m_default.stroke.paint = Paint::solid(c); if (m_default.stroke.width <= 0) m_default.stroke.width = 1; applyStrokeToLivePaintSelection(); emit appearanceChanged(); return; }
    if (!firstSelectedShape()) { m_default.stroke.paint = Paint::solid(c); emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { n->style.stroke.paint.kind = Paint::Color; n->style.stroke.paint.color = c; n->style.stroke.paint.global.clear(); if (n->style.stroke.width <= 0) n->style.stroke.width = 1; }, QStringLiteral("Stroke"));
}
void Backend::setStrokeNone(bool none) {
    CommandScope recording(this, QStringLiteral("strokeNone"), {QVariant::fromValue(none)});
    if (partNode()) { mutatePaint(QStringLiteral("stroke"), [&](Paint &p) { if (none) p = Paint::none(); else if (p.kind == Paint::None) p = Paint::solid(Qt::black); }, none ? QStringLiteral("No Stroke") : QStringLiteral("Stroke")); return; }
    if (m_selection.isEmpty()) { if (none) m_default.stroke.paint = Paint::none(); else if (m_default.stroke.paint.kind == Paint::None) m_default.stroke.paint = Paint::solid(Qt::black); emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { if (none) n->style.stroke.paint.kind = Paint::None; else if (n->style.stroke.paint.kind == Paint::None) n->style.stroke.paint = Paint::solid(Qt::black); }, none ? QStringLiteral("No Stroke") : QStringLiteral("Stroke"));
}
void Backend::setStrokeWidth(qreal w) {
    CommandScope recording(this, QStringLiteral("strokeWidth"), {QVariant::fromValue(w)});
    if (!std::isfinite(w)) return;
    w = std::max<qreal>(0, w);
    if (!firstSelectedShape()) { m_default.stroke.width = w; emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { n->style.stroke.width = w; }, QStringLiteral("Stroke Width"));
}
void Backend::setOpacity(qreal o) {
    CommandScope recording(this, QStringLiteral("opacity"), {QVariant::fromValue(o)});
    if (!std::isfinite(o)) return;
    o = std::clamp<qreal>(o, 0, 1);
    if (m_selection.isEmpty()) { m_default.opacity = o; emit appearanceChanged(); return; }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Opacity"));
    for (Node *n : selectedNodes()) { NodeProps b = n->props(), a = b; a.style.opacity = o; if (a != b) st->push(new SetPropsCommand(m_doc, n->id, b, a, QStringLiteral("Opacity"))); }
    st->endMacro();
}
void Backend::setStrokeCap(int c) {
    CommandScope recording(this, QStringLiteral("strokeCap"), {QVariant::fromValue(c)});
    const Qt::PenCapStyle cap = c == 1 ? Qt::RoundCap : c == 2 ? Qt::SquareCap : Qt::FlatCap;
    if (!firstSelectedShape()) { m_default.stroke.cap = cap; emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { n->style.stroke.cap = cap; }, QStringLiteral("Stroke Cap"));
}
void Backend::setStrokeJoin(int j) {
    CommandScope recording(this, QStringLiteral("strokeJoin"), {QVariant::fromValue(j)});
    const Qt::PenJoinStyle join = j == 1 ? Qt::RoundJoin : j == 2 ? Qt::BevelJoin : Qt::MiterJoin;
    if (!firstSelectedShape()) { m_default.stroke.join = join; emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { n->style.stroke.join = join; }, QStringLiteral("Stroke Join"));
}
void Backend::setBlend(const QString &b) {
    CommandScope recording(this, QStringLiteral("blend"), {QVariant::fromValue(b)});
    const QString v = b == QLatin1String("normal") ? QString() : b;
    if (m_selection.isEmpty()) { m_default.blend = v; emit appearanceChanged(); return; }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Blend Mode"));
    for (Node *n : selectedNodes()) { NodeProps bf = n->props(), a = bf; a.style.blend = v; if (a != bf) st->push(new SetPropsCommand(m_doc, n->id, bf, a, QStringLiteral("Blend Mode"))); }
    st->endMacro();
}
void Backend::setDashed(bool d) {
    CommandScope recording(this, QStringLiteral("dashed"), {QVariant::fromValue(d)});
    auto apply = [d](StrokeStyle &s) { if (d) { if (s.dash.isEmpty()) s.dash = {std::max<qreal>(s.width * 3, 3), std::max<qreal>(s.width * 2, 2)}; } else s.dash.clear(); };
    if (m_selection.isEmpty()) { apply(m_default.stroke); emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { apply(n->style.stroke); }, QStringLiteral("Dashes"));
}
static void setDashEntry(StrokeStyle &s, int at, qreal v) {
    v = std::clamp<qreal>(v, 0.01, 10000);
    if (s.dash.isEmpty()) s.dash = {std::max<qreal>(s.width * 3, 3), std::max<qreal>(s.width * 2, 2)};
    else if (s.dash.size() == 1) s.dash << s.dash.first();
    s.dash[at] = v;
}
qreal Backend::dashLength() const { const Node *n = firstSelectedShape(); const auto &d = (n ? n->style.stroke : m_default.stroke).dash; return d.isEmpty() ? 0 : d.first(); }
qreal Backend::dashGap() const { const Node *n = firstSelectedShape(); const auto &d = (n ? n->style.stroke : m_default.stroke).dash; return d.isEmpty() ? 0 : d.size() > 1 ? d.at(1) : d.first(); }
void Backend::setDashLength(qreal v) {
    CommandScope recording(this, QStringLiteral("dashLength"), {QVariant::fromValue(v)});
    if (m_selection.isEmpty()) { setDashEntry(m_default.stroke, 0, v); emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { setDashEntry(n->style.stroke, 0, v); }, QStringLiteral("Dash Length"));
}
void Backend::setDashGap(qreal v) {
    CommandScope recording(this, QStringLiteral("dashGap"), {QVariant::fromValue(v)});
    if (m_selection.isEmpty()) { setDashEntry(m_default.stroke, 1, v); emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { setDashEntry(n->style.stroke, 1, v); }, QStringLiteral("Dash Gap"));
}
static const int kRecentFiles = 12;
QVariantList Backend::recentFiles() const {
    QVariantList out;
    const QStringList paths = QSettings().value(QStringLiteral("recentFiles")).toStringList();
    for (const QString &path : paths) {
        const QFileInfo info(path);
        if (!info.isFile()) continue;
        QString folder = info.absolutePath(); const QString home = QDir::homePath();
        if (folder == home) folder = QStringLiteral("~"); else if (folder.startsWith(home + QLatin1Char('/'))) folder = QLatin1Char('~') + folder.mid(home.size());
        out << QVariantMap{{QStringLiteral("name"), info.fileName()}, {QStringLiteral("folder"), folder}, {QStringLiteral("path"), path}, {QStringLiteral("url"), QUrl::fromLocalFile(path)}};
    }
    return out;
}
void Backend::clearRecentFiles() { QSettings().remove(QStringLiteral("recentFiles")); emit recentFilesChanged(); }
void Backend::noteRecentFile(const QString &pathIn) {
    // Only documents a person opened or saved in a window: command-line and scripted work leaves no trace.
    if (!m_windowManager || pathIn.isEmpty()) return;
    const QFileInfo info(pathIn);
    if (!info.isFile()) return;
    const QString path = info.absoluteFilePath();
    QSettings st; QStringList paths = st.value(QStringLiteral("recentFiles")).toStringList();
    if (!paths.isEmpty() && paths.first() == path) return;
    paths.removeAll(path); paths.prepend(path);
    while (paths.size() > kRecentFiles) paths.removeLast();
    st.setValue(QStringLiteral("recentFiles"), paths); emit recentFilesChanged();
}
QString Backend::hitTestText(const QPointF &p, qreal tol) const {
    for (int li = m_doc->root()->childCount() - 1; li >= 0; --li) {
        Node *layer = m_doc->root()->child(li);
        if (!layer->visible || layer->locked) continue;
        std::vector<Node *> all; layer->collect(all);
        for (auto it = all.rbegin(); it != all.rend(); ++it) {
            Node *n = *it;
            if (!n->isShape() || !n->effectivelyVisible() || n->effectivelyLocked()) continue;
            if (!Geometry::hitTest(n, p, tol) || !m_doc->clipAllows(n, p)) continue;
            if (n->type != NodeType::Text) return {};
            for (Node *a = n->parent; a && a != m_doc->root(); a = a->parent) if (a->isCompound()) return {};
            return n->id;
        }
    }
    return {};
}
namespace { const Node *firstEllipse(const std::vector<Node *> &nodes) { for (const Node *n : nodes) if (n->type == NodeType::Ellipse) return n; return nullptr; } }
qreal Backend::arcStart() const { const Node *n = firstEllipse(selectedNodes()); return n ? n->arcStart : 0; }
qreal Backend::arcEnd() const { const Node *n = firstEllipse(selectedNodes()); return n ? n->arcEnd : 0; }
QString Backend::arcKind() const { const Node *n = firstEllipse(selectedNodes()); return n && !n->arcKind.isEmpty() ? n->arcKind : QStringLiteral("slice"); }
void Backend::setArcStart(qreal a) { setArc(a, arcEnd(), arcKind()); }
void Backend::setArcEnd(qreal a) { setArc(arcStart(), a, arcKind()); }
void Backend::setArcKind(const QString &k) { setArc(arcStart(), arcEnd(), k); }
void Backend::setArc(qreal start, qreal end, const QString &kindIn) {
    CommandScope recording(this, QStringLiteral("setArc"), {QVariant::fromValue(start), QVariant::fromValue(end), QVariant::fromValue(kindIn)});
    if (!std::isfinite(start) || !std::isfinite(end)) return;
    const auto wrap = [](qreal a) { a = std::fmod(a, 360.0); if (a < 0) a += 360; return a; };
    const QString kind = kindIn == QLatin1String("chord") || kindIn == QLatin1String("arc") ? kindIn : QString();
    forEachSelectedShape([&](Node *n) { if (n->type == NodeType::Ellipse) { n->arcStart = wrap(start); n->arcEnd = wrap(end); n->arcKind = kind; } }, QStringLiteral("Arc"));
    emit appearanceChanged();
}

namespace {
QString markerThumb(const QString &key) {
    static QMap<QString, QString> cache;
    if (cache.contains(key)) return cache[key];
    QImage img(96, 40, QImage::Format_ARGB32_Premultiplied); img.fill(Qt::transparent);
    { QPainter p(&img); p.setRenderHint(QPainter::Antialiasing, true);
      StrokeStyle ss; ss.paint = Paint::solid(QColor(0xE6, 0xEA, 0xF2)); ss.width = 3; ss.markerEnd = key;
      QPainterPath line; line.moveTo(10, 20); line.lineTo(64, 20);
      p.setPen(QPen(ss.paint.color, ss.width)); p.drawPath(line);
      p.setPen(Qt::NoPen); p.setBrush(ss.paint.color); p.drawPath(Geometry::markerPaths(line, ss)); }
    QByteArray png; QBuffer buf(&png); buf.open(QIODevice::WriteOnly); img.save(&buf, "PNG");
    return cache[key] = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
}
}
QString Backend::markerStart() const { const Node *n = firstSelectedShape(); return n ? n->style.stroke.markerStart : m_default.stroke.markerStart; }
QString Backend::markerEnd() const { const Node *n = firstSelectedShape(); return n ? n->style.stroke.markerEnd : m_default.stroke.markerEnd; }
qreal Backend::markerScale() const { const Node *n = firstSelectedShape(); return n ? n->style.stroke.markerScale : m_default.stroke.markerScale; }
void Backend::setMarkerStart(const QString &key) { setMarkers(key, markerEnd()); }
void Backend::setMarkerEnd(const QString &key) { setMarkers(markerStart(), key); }
void Backend::setMarkers(const QString &startIn, const QString &endIn) {
    CommandScope recording(this, QStringLiteral("setMarkers"), {QVariant::fromValue(startIn), QVariant::fromValue(endIn)});
    const QString start = Geometry::markerPresets().contains(startIn) ? startIn : QString(), end = Geometry::markerPresets().contains(endIn) ? endIn : QString();
    if (!firstSelectedShape()) { m_default.stroke.markerStart = start; m_default.stroke.markerEnd = end; emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { if (n->type != NodeType::Text && n->type != NodeType::Image) { n->style.stroke.markerStart = start; n->style.stroke.markerEnd = end; } }, QStringLiteral("Arrowheads"));
    emit appearanceChanged();
}
void Backend::setMarkerScale(qreal s) {
    if (!std::isfinite(s)) return;
    s = std::clamp<qreal>(s, 0.1, 10);
    if (!firstSelectedShape()) { m_default.stroke.markerScale = s; emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { n->style.stroke.markerScale = s; }, QStringLiteral("Arrowhead Scale"));
    emit appearanceChanged();
}
QVariantList Backend::markerPresets() const {
    QVariantList out;
    for (const QString &key : Geometry::markerPresets()) out << QVariantMap{{QStringLiteral("id"), key}, {QStringLiteral("name"), Geometry::markerPresetName(key)}, {QStringLiteral("thumb"), markerThumb(key)}};
    return out;
}

void Backend::setCornerRadius(qreal r) {
    CommandScope recording(this, QStringLiteral("cornerRadius"), {QVariant::fromValue(r)});
    if (!std::isfinite(r)) return;
    r = std::max<qreal>(0, r);
    // One radius for the whole rectangle: per-corner radii would otherwise
    // go on overriding rx. A corner style other than round lives in them.
    forEachSelectedShape([&](Node *n) {
        if (n->type != NodeType::Rect) return;
        if (n->cornerStyle.isEmpty() || n->cornerStyle == QLatin1String("round")) { n->rx = n->ry = r; n->cornerRadii = {0, 0, 0, 0}; return; }
        const qreal fitted = std::min(r, std::min(n->rect.width(), n->rect.height()) * 0.5);
        n->rx = n->ry = 0; n->cornerRadii = {fitted, fitted, fitted, fitted};
    }, QStringLiteral("Corner Radius"));
}

void Backend::swapFillStroke() {
    CommandScope recording(this, QStringLiteral("swapFillStroke"), {});
    if (m_selection.isEmpty()) { std::swap(m_default.fill, m_default.stroke.paint); emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { std::swap(n->style.fill, n->style.stroke.paint); if (n->style.stroke.paint.kind != Paint::None && n->style.stroke.width <= 0) n->style.stroke.width = 1; }, QStringLiteral("Swap Fill and Stroke"));
}
void Backend::resetColors() {
    if (!firstSelectedShape()) { m_default.fill = Paint::solid(Qt::white); m_default.stroke.paint = Paint::solid(Qt::black); m_default.stroke.width = 1; emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { n->style.fill = Paint::solid(Qt::white); n->style.stroke.paint = Paint::solid(Qt::black); n->style.stroke.width = 1; }, QStringLiteral("Default Fill and Stroke"), false, true);
}

// ── selection ───────────────────────────────────────────────────────────

void Backend::prepareSelectionLookup() const {
    if (m_selectionLookup && m_selectionLookup->document == m_doc && m_selectionLookup->root == m_doc->root()
        && m_selectionLookup->ids == m_selection) return;
    SelectionLookup lookup;
    lookup.document = m_doc; lookup.root = m_doc->root(); lookup.ids = m_selection;
    lookup.nodes = m_doc->findMany(m_selection);
    m_selectionLookup = std::move(lookup);
}

std::vector<Node *> Backend::selectedNodes() const {
    prepareSelectionLookup();
    return m_selectionLookup->nodes;
}

void Backend::pruneSelection() {
    QStringList keep;
    for (const Node *node : selectedNodes()) keep << node->id;
    if (keep != m_selection) { m_selection = keep; if (m_tool == QLatin1String("livepaint")) beginShapeBuilder(); }
}

void Backend::setSelection(const QStringList &ids) {
    if (ids != m_selection) {
        if (m_textDraftDocument) invalidateTextDraft(QStringLiteral("The text draft's selection changed."));
        m_paragraphEditContext = false; m_insertionProps.reset(); m_insertionAuthoredProps.reset();
        if (m_editRangeLength > 0 || m_editRangeStart > 0) { m_editRangeStart = 0; m_editRangeLength = 0; }
        emit editRangeChanged();
    }
    QStringList clean;
    QSet<QString> seen;
    // The root is never a selectable object, and neither is the container
    // layer of a definition edit session (deleting or grouping it would
    // break the session); scripts and the CLI reach this directly. Other
    // layers stay selectable here: a plain SVG's top-level groups import as
    // layers and scripts copy, duplicate and recolour them as objects.
    const Node *root = m_doc->root();
    for (const Node *node : m_doc->findMany(ids)) {
        if (node == root || (m_doc->isolating() && node->parent == root)) continue;
        if (!seen.contains(node->id)) { seen.insert(node->id); clean << node->id; }
    }
    if (clean == m_selection) return;
    m_selection = clean;
    m_tabParagraph = -1;
    // The Shape Builder works over the selection, so a new selection is a
    // new arrangement.
    if (m_tool == QLatin1String("shapebuilder") || m_tool == QLatin1String("livepaint")) beginShapeBuilder();
    emit selectionChanged();
    emit appearanceChanged();
}

namespace {
Node *selectionAncestor(Node *n, const Node *root, const Node *inside) {
    // The selectable unit is the outermost group below the layer, or below the
    // isolated group when working inside one.
    if (inside && !inside->isAncestorOf(n)) inside = nullptr;
    Node *pick = n;
    for (Node *p = n->parent; p && p != inside && p->type != NodeType::Layer && p != root; p = p->parent) pick = p;
    return pick;
}
}

Node *Backend::selectableAncestor(Node *n) const {
    const Node *inside = !m_isolatedGroup.isEmpty() && m_isolatedDoc == m_doc ? m_doc->find(m_isolatedGroup) : nullptr;
    return selectionAncestor(n, m_doc->root(), inside);
}

QString Backend::isolatedGroup() const {
    if (m_isolatedGroup.isEmpty() || m_isolatedDoc != m_doc || !m_doc->find(m_isolatedGroup)) return {};
    return m_isolatedGroup;
}

bool Backend::isolateGroup(const QString &id) {
    const Node *g = m_doc->find(id);
    if (!g || g->type != NodeType::Group || g->childCount() == 0) return false;
    m_isolatedGroup = id; m_isolatedDoc = m_doc;
    clearSelection();
    setStatus(tr("Working inside %1 — double-click outside it or press Escape to leave").arg(g->displayName()));
    emit isolationChanged();
    return true;
}

void Backend::exitIsolation() {
    if (m_isolatedGroup.isEmpty()) return;
    const QString id = isolatedGroup();
    m_isolatedGroup.clear(); m_isolatedDoc = nullptr;
    if (!id.isEmpty()) selectIds({id});
    setStatus(tr("Left the group"));
    emit isolationChanged();
}

QRectF Backend::editBounds(const Node *node, bool visual) const {
    const auto world = node->worldTransform();
    const bool reusable = m_editing && m_editSnapshot.contains(node->id) && !m_editBoundsExcluded.contains(node->id);
    if (!reusable) return visual ? world.mapRect(SceneRenderer::visualLocalBounds(node)) : node->worldBounds();
    auto &cached = m_editBounds[node->id];
    if (visual) {
        if (!cached.hasVisual) { cached.visual = SceneRenderer::visualLocalBounds(node); cached.hasVisual = true; }
        return world.mapRect(cached.visual);
    }
    // Translation preserves the exact path bounds. Rotation/shear/scale must
    // recalculate them: transforming a bounding box would make it too large.
    const auto &old = cached.world;
    if (cached.hasGeometry && world.isAffine() && old.isAffine()
        && world.m11() == old.m11() && world.m12() == old.m12()
        && world.m21() == old.m21() && world.m22() == old.m22())
        return cached.geometry.translated(world.dx()-old.dx(), world.dy()-old.dy());
    cached.world = world; cached.geometry = node->worldBounds(); cached.hasGeometry = true;
    return cached.geometry;
}

QRectF Backend::selectionBounds() const {
    if (m_selectionBoundsCache) return *m_selectionBoundsCache;
    QRectF r;
    for (Node *n : selectedNodes()) {
        QRectF b = editBounds(n, false);
        // An area text frame is the object, even while it is empty.
        if (n->type == NodeType::Text && n->text.kind == TextData::Area) b = n->worldTransform().mapRect(n->text.box).united(b.isNull() ? n->worldTransform().mapRect(n->text.box) : b);
        // A clipped object is only as big as the part that shows.
        const QPainterPath region = m_doc->clipRegion(n);
        if (!region.isEmpty()) b = b.intersected(region.controlPointRect());
        if (b.isNull() && n->childCount() == 0 && n->type != NodeType::Text) continue;
        r = r.isNull() ? b : r.united(b);
    }
    m_selectionBoundsCache = r;
    return r;
}

QRectF Backend::selectionExportBounds() const {
    if (m_selectionExportBoundsCache) return *m_selectionExportBoundsCache;
    QRectF r;
    for (const Node *n : selectedNodes()) {
        QRectF b = editBounds(n, true);
        const QPainterPath clip = m_doc->clipRegion(n);
        if (!clip.isEmpty()) b = b.intersected(clip.controlPointRect());
        if (b.isValid()) r = r.isValid() ? r.united(b) : b;
    }
    m_selectionExportBoundsCache = r;
    return r;
}

QString Backend::selectionName() const { const auto s = selectedNodes(); return s.size() == 1 ? s.front()->displayName() : s.empty() ? QString() : QStringLiteral("%1 objects").arg(s.size()); }
QString Backend::selectionType() const { const auto s = selectedNodes(); return s.size() == 1 ? (s.front()->isCompound() ? QStringLiteral("Compound Shape") : nodeTypeName(s.front()->type)) : s.empty() ? QString() : QStringLiteral("Mixed"); }
QString Backend::selectionText() const { const auto s = selectedNodes(); return s.size() == 1 && s.front()->type == NodeType::Text ? textHead(s.front())->text.text : QString(); }
void Backend::setSelectionText(const QString &t) {
    CommandScope recording(this, QStringLiteral("selectionText"), {QVariant::fromValue(t)});
    const auto s = selectedNodes();
    if (s.size() != 1 || s.front()->type != NodeType::Text) return;
    Node *head = textHead(s.front());
    if (head->text.text == t) return;
    NodeProps b = head->props(), a = b; a.text.replaceText(t);
    if (!allowTextCandidate(a.text)) return;
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, b.id, b, a, QStringLiteral("Edit Text"), 1001));
}
bool Backend::editSelectionText(const QString &storyId, const QString &base, const QVariantList &edits, const QString &expected) {
    const auto selected = selectedNodes();
    if (selected.size() != 1 || selected.front()->type != NodeType::Text) return false;
    Node *head = textHead(selected.front());
    if (head->id != storyId) { setStatus(QStringLiteral("The selected text is not this draft's story.")); return false; }
    if (head->text.text != base) { setStatus(QStringLiteral("The text changed while this draft was being edited.")); return false; }
    const NodeProps before = head->props(); NodeProps after = before;
    if (!after.text.applyTextEdits(edits) || after.text.text != expected) {
        setStatus(QStringLiteral("The text edit ranges do not match the draft.")); return false;
    }
    if (!allowTextCandidate(after.text)) return false;
    // The first words typed into a text just placed belong to the step that
    // placed it: undo takes the whole text away, redo brings it back typed.
    if (before != after && before.text.text.isEmpty() && head->id == m_freshTextId && freshTextOnTop()) {
        NodeProps typed = after;
        if (m_doc->resolveTextStyles(typed.text)) {
            m_freshTextId.clear();
            head->setProps(typed); m_doc->notifyNodeChanged(head->id);
            if (m_doc->undoStack()->isClean()) m_doc->markDirty();
            return true;
        }
    }
    if (before != after) m_doc->undoStack()->push(new SetPropsCommand(m_doc, head->id, before, after, QStringLiteral("Edit Text")));
    return true;
}
void Backend::noteFreshText(const QString &id) {
    const Node *n = m_doc->find(id);
    m_freshTextId = n && n->type == NodeType::Text && n->text.text.isEmpty() ? id : QString();
    m_freshTextDoc = m_doc; m_freshTextIndex = m_doc->undoStack()->index();
}
// The text the Type tool placed last still sits on top of the history:
// nothing was done since, nothing is waiting in Redo.
bool Backend::freshTextOnTop() const {
    if (m_freshTextId.isEmpty() || m_freshTextDoc != m_doc) return false;
    const UndoStack *st = m_doc->undoStack();
    const Node *n = m_doc->find(m_freshTextId);
    return n && n->type == NodeType::Text && m_freshTextIndex > 0 && st->index() == m_freshTextIndex && st->count() == m_freshTextIndex;
}
namespace {
QString draftDocumentText(const QTextDocument *document) {
    // toPlainText normalizes both soft breaks and NBSP. Only Qt's structural
    // paragraph separator is a hard paragraph boundary in our text model.
    QString text = document->toRawText();
    return text.replace(QChar::ParagraphSeparator, QLatin1Char('\n'));
}
}
bool Backend::textDraftSourceCurrent() const {
    if (!m_textDraftDocument) return false;
    const auto selected = selectedNodes();
    if (selected.size() != 1 || selected.front()->type != NodeType::Text) return false;
    const Node *head = textHead(selected.front());
    return head->id == m_textDraftStoryId && head->text == m_textDraftBase;
}
void Backend::stopTextDraft() {
    disconnect(m_textDraftChangeConnection); disconnect(m_textDraftDestroyConnection); disconnect(m_textDraftReplaceConnection);
    if (m_textDraftEditor) m_textDraftEditor->removeEventFilter(this);
    m_textDraftEditor.clear();
    if (m_textDraftDocument) m_textDraftDocument->setUndoRedoEnabled(m_textDraftUndoEnabled);
    m_textDraftDocument.clear(); m_textDraftStoryId.clear();
    m_textDraftHistory.clear(); m_textDraftHistoryIndex = 0;
    m_textDraftHistoryStops.clear();
    m_textDraftPendingEdit.reset(); ++m_textDraftPendingGeneration;
    m_textDraftBase = TextData(); m_textDraftCurrent = TextData();
}
void Backend::invalidateTextDraft(const QString &reason) {
    stopTextDraft(); setStatus(reason); emit textDraftInvalidated(reason);
}
bool Backend::observeTextDraft(QObject *object, const QString &storyId, const QString &base) {
    stopTextDraft();
    auto *quick = qobject_cast<QQuickTextDocument *>(object);
    auto *document = quick ? quick->textDocument() : qobject_cast<QTextDocument *>(object);
    const auto selected = selectedNodes();
    if (!document || selected.size() != 1 || selected.front()->type != NodeType::Text) return false;
    const Node *head = textHead(selected.front());
    if (head->id != storyId || head->text.text != base || draftDocumentText(document) != base) return false;
    document->documentLayout(); // Ensure contentsChange is active for standalone documents too.
    m_textDraftDocument = document; m_textDraftStoryId = storyId;
    m_textDraftBase = head->text; m_textDraftCurrent = head->text;
    if (quick) { m_textDraftEditor = quick->parent(); if (m_textDraftEditor) m_textDraftEditor->installEventFilter(this); }
    m_textDraftUndoEnabled = document->isUndoRedoEnabled(); document->setUndoRedoEnabled(false);
    m_textDraftChangeConnection = connect(document, &QTextDocument::contentsChange, this,
        [this](int start, int removed, int added) {
            if (m_textDraftUpdating || !m_textDraftDocument) return;
            if (!textDraftSourceCurrent()) { invalidateTextDraft(QStringLiteral("The source story changed while its draft was being edited.")); return; }
            const QString next = draftDocumentText(m_textDraftDocument);
            const QString previous = m_textDraftCurrent.text;
            m_textDraftPendingEdit.reset();
            const quint64 generation = ++m_textDraftPendingGeneration;
            if (start < 0 || removed < 0 || added < 0 || start > previous.size() || start > next.size()) {
                invalidateTextDraft(QStringLiteral("The editor reported an invalid text change.")); return;
            }
            // Some Qt control operations coalesce formatting with content
            // into a whole-document, sentinel-inclusive range. Explicit
            // paste/IME routes retain their actual intent; never infer it
            // by flattening such an ambiguous implicit range.
            if (removed > previous.size() - start || added > next.size() - start) {
                if (next == previous) return;
                invalidateTextDraft(QStringLiteral("The editor change needs an explicit text replacement range.")); return;
            }
            const QString inserted = next.mid(start, added);
            QString expected = previous; expected.replace(start, removed, inserted);
            if (expected != next || m_textDraftHistoryIndex >= 100000) {
                invalidateTextDraft(QStringLiteral("The editor change could not be represented as an exact text range.")); return;
            }
            const auto packet = textEditRecord(m_textDraftCurrent, start, removed, inserted, m_insertionProps);
            if (!packet) { invalidateTextDraft(QStringLiteral("The insertion format is invalid.")); return; }
            const QVariantMap edit = *packet;
            if (next == previous) {
                // The same range signal can represent either formatting or
                // a replacement by identical characters. QML textEdited is
                // the separate, actual-user-edit gate for this case.
                if (removed || added) {
                    m_textDraftPendingEdit = edit;
                    QTimer::singleShot(0, this, [this, generation] {
                        if (generation == m_textDraftPendingGeneration) m_textDraftPendingEdit.reset();
                    });
                }
                return;
            }
            recordTextDraftEdit(edit, next);
        });
    m_textDraftDestroyConnection = connect(document, &QObject::destroyed, this, [this] {
        m_textDraftDocument.clear();
        invalidateTextDraft(QStringLiteral("The text editor was closed."));
    });
    if (quick) m_textDraftReplaceConnection = connect(quick, &QQuickTextDocument::textDocumentChanged, this, [this] {
        invalidateTextDraft(QStringLiteral("The text editor's document was replaced."));
    });
    return true;
}
std::optional<QVariantMap> Backend::textEditRecord(const TextData &text, int start, int removed, const QString &inserted,
    const std::optional<QVariantMap> &props, const std::optional<CharacterStyles::Insertion> &origin) const {
    QVariantMap result{{QStringLiteral("start"), start}, {QStringLiteral("removed"), removed}, {QStringLiteral("inserted"), inserted}};
    if (props) result.insert(QStringLiteral("props"), *props);
    if ((text.hasNamedCharacterStyles() || origin) && (props || origin)) {
        CharacterStyles::Insertion insertion;
        if (!CharacterStyles::prepareInsertion(text, start, removed, m_insertionAuthoredProps.value_or(QVariantMap{}), insertion, nullptr, origin)) return {};
        result.insert(QStringLiteral("characterProperties"), QVariantMap{}); // Full drawing properties above are derived.
        const auto data = CharacterStyles::bindingData(CharacterStyles::Bindings{{}, insertion.association});
        result.insert(QStringLiteral("characterAssociation"), insertion.association ? data.value("terminal").toObject().toVariantMap() : QVariant());
    }
    return result;
}
bool Backend::recordTextDraftEdit(const QVariantMap &edit, const QString &next) {
    return recordTextDraftEdits({edit}, next);
}
bool Backend::recordTextDraftEdits(const QVariantList &edits, const QString &next) {
    if (!textDraftSourceCurrent() || edits.isEmpty() || edits.size() > 100000 - m_textDraftHistoryIndex) return false;
    TextData candidate = m_textDraftCurrent;
    if (!candidate.applyTextEdits(edits) || candidate.text != next) {
        invalidateTextDraft(QStringLiteral("The editor change has invalid text or character properties.")); return false;
    }
    const QString scaleProblem = TextLayout::characterScaleProblem(candidate);
    if (!scaleProblem.isEmpty()) { invalidateTextDraft(scaleProblem); return false; }
    m_textDraftHistory = m_textDraftHistory.mid(0, m_textDraftHistoryIndex);
    while (!m_textDraftHistoryStops.isEmpty() && m_textDraftHistoryStops.last() > m_textDraftHistoryIndex) m_textDraftHistoryStops.removeLast();
    m_textDraftHistory.append(edits); m_textDraftHistoryIndex += edits.size();
    m_textDraftHistoryStops.append(m_textDraftHistoryIndex);
    m_textDraftCurrent = std::move(candidate);
    emit textDraftChanged(m_textDraftStoryId, m_textDraftHistory, next,
        edits.size() == 1 ? edits.first().toMap() : QVariantMap{{QStringLiteral("edits"), edits}}, -1);
    return true;
}
bool Backend::confirmTextDraftEdit() {
    if (!m_textDraftPendingEdit || !textDraftSourceCurrent()) return false;
    const auto edit = *m_textDraftPendingEdit; m_textDraftPendingEdit.reset(); ++m_textDraftPendingGeneration;
    return recordTextDraftEdit(edit, draftDocumentText(m_textDraftDocument));
}
bool Backend::eventFilter(QObject *object, QEvent *event) {
    if (object != m_textDraftEditor || event->type() != QEvent::InputMethod || m_textDraftDispatching)
        return QObject::eventFilter(object, event);
    if (!textDraftSourceCurrent()) { invalidateTextDraft(QStringLiteral("The source story changed during input composition.")); return true; }
    auto *input = static_cast<QInputMethodEvent *>(event);
    const int start = object->property("selectionStart").toInt(), end = object->property("selectionEnd").toInt();
    const int position = object->property("cursorPosition").toInt();
    const QTextBlock block = m_textDraftDocument->findBlock(position);
    const QString previousPreedit = block.isValid() && block.layout() ? block.layout()->preeditAreaText() : QString();
    const bool gettingInput = !input->commitString().isEmpty() || input->replacementLength() > 0 || input->preeditString() != previousPreedit;
    TextData candidate = m_textDraftCurrent;
    QVariantList edits;
    const auto append = [&](int at, int removed, const QString &inserted, const std::optional<QVariantMap> &props,
                            const std::optional<CharacterStyles::Insertion> &origin = std::nullopt) {
        const auto packet = textEditRecord(candidate, at, removed, inserted, props, origin);
        if (!packet || !candidate.applyTextEdits({*packet})) return false;
        edits.append(*packet); return true;
    };
    const auto fail = [&] { invalidateTextDraft(QStringLiteral("The input-method replacement did not match the editable story.")); return true; };
    if (start < 0 || end < start || end > candidate.text.size() || position < 0 || position > candidate.text.size()) return fail();
    // Qt removes a selection before applying the replacement relative to
    // its collapsed cursor, even when only the preedit display changes.
    std::optional<CharacterStyles::Insertion> selectedAssociation;
    if (gettingInput && end > start && candidate.hasNamedCharacterStyles())
        selectedAssociation = CharacterStyles::Insertion{CharacterStyles::insertionBinding(candidate.text, candidate.characterStyleBindings, start, end - start)};
    const int cursor = gettingInput && end > start ? start : position;
    if (gettingInput && end > start && !append(start, end - start, QString(), std::nullopt)) return fail();
    if (!input->commitString().isEmpty() || input->replacementLength() > 0) {
        const qint64 at = qint64(cursor) + input->replacementStart();
        QString inserted = input->commitString();
        inserted.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
        inserted.replace(QLatin1Char('\r'), QLatin1Char('\n')); inserted.replace(QChar::ParagraphSeparator, QLatin1Char('\n'));
        auto props = m_insertionProps;
        if (!props && gettingInput && end > start && input->replacementStart() == 0)
            props = m_textDraftCurrent.propsAt(start);
        if (at < 0 || at > std::numeric_limits<int>::max() || !append(int(at), input->replacementLength(), inserted, props, input->replacementStart() == 0 ? selectedAssociation : std::nullopt)) return fail();
    }
    m_textDraftPendingEdit.reset(); ++m_textDraftPendingGeneration;
    {
        QScopedValueRollback<bool> dispatch(m_textDraftDispatching, true);
        QScopedValueRollback<bool> update(m_textDraftUpdating, true);
        QCoreApplication::sendEvent(object, event);
    }
    if (!m_textDraftDocument || draftDocumentText(m_textDraftDocument) != candidate.text) return fail();
    if (!edits.isEmpty() && !recordTextDraftEdits(edits, candidate.text)) return fail();
    return true;
}
bool Backend::moveTextDraftHistory(int index) {
    if (!textDraftSourceCurrent()) { if (m_textDraftDocument) invalidateTextDraft(QStringLiteral("The source story changed while its draft was being edited.")); return false; }
    if (index < 0 || index > m_textDraftHistory.size() || index == m_textDraftHistoryIndex) return false;
    m_textDraftPendingEdit.reset(); ++m_textDraftPendingGeneration;
    const auto edits = m_textDraftHistory.mid(0, index);
    TextData next = m_textDraftBase;
    if (!next.applyTextEdits(edits)) return false;
    const bool undoing = index < m_textDraftHistoryIndex;
    const auto last = m_textDraftHistory[undoing ? index : index - 1].toMap();
    const int caret = last.value(QStringLiteral("start")).toInt()
        + (undoing ? last.value(QStringLiteral("removed")).toInt() : last.value(QStringLiteral("inserted")).toString().size());
    m_textDraftCurrent = std::move(next); m_textDraftHistoryIndex = index;
    {
        QScopedValueRollback<bool> guard(m_textDraftUpdating, true);
        m_textDraftDocument->setPlainText(m_textDraftCurrent.text);
    }
    emit textDraftChanged(m_textDraftStoryId, edits, m_textDraftCurrent.text, {}, caret);
    return true;
}
bool Backend::undoTextDraft() {
    const auto it = std::lower_bound(m_textDraftHistoryStops.cbegin(), m_textDraftHistoryStops.cend(), m_textDraftHistoryIndex);
    return m_textDraftHistoryIndex > 0 && moveTextDraftHistory(it == m_textDraftHistoryStops.cbegin() ? 0 : *(it - 1));
}
bool Backend::redoTextDraft() {
    const auto it = std::upper_bound(m_textDraftHistoryStops.cbegin(), m_textDraftHistoryStops.cend(), m_textDraftHistoryIndex);
    return it != m_textDraftHistoryStops.cend() && moveTextDraftHistory(*it);
}
bool Backend::insertTextDraft(int start, int length, const QString &text) {
    if (!textDraftSourceCurrent() || m_textDraftHistoryIndex >= 100000) return false;
    TextData candidate = m_textDraftCurrent;
    const auto packet = textEditRecord(candidate, start, length, text, m_insertionProps);
    if (!packet || !candidate.applyTextEdits({*packet})) return false;
    const QVariantMap edit = *packet;
    m_textDraftPendingEdit.reset(); ++m_textDraftPendingGeneration;
    {
        QScopedValueRollback<bool> guard(m_textDraftUpdating, true);
        QTextCursor cursor(m_textDraftDocument.data());
        cursor.setPosition(start); cursor.setPosition(start + length, QTextCursor::KeepAnchor);
        cursor.insertText(text);
    }
    if (!m_textDraftDocument || draftDocumentText(m_textDraftDocument) != candidate.text) {
        invalidateTextDraft(QStringLiteral("The editor did not preserve the inserted text.")); return false;
    }
    return recordTextDraftEdit(edit, candidate.text);
}
bool Backend::pasteTextDraft(int start, int length) {
    const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
    if (!mime || !mime->hasText()) return false;
    QString text = mime->text();
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n")); text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    return insertTextDraft(start, length, text);
}

// A value set on a whole text object replaces what ranges of it were given earlier.
static void dropRunOverride(TextData &t, const QString &key) { if (t.hasRuns()) t.applyRun(0, int(t.text.size()), {{key, QVariant()}}); }
qreal Backend::selectionFontSize() const {
    const Node *n = firstSelectedShape(); if (!n || n->type != NodeType::Text) return 24;
    const auto &t = textHead(const_cast<Node *>(n))->text;
    return t.hasNamedCharacterStyles() ? characterQueryProperties(t).value("size", t.size).toDouble() : t.size;
}
void Backend::setSelectionFontSize(qreal sz) {
    CommandScope recording(this, QStringLiteral("selectionFontSize"), {QVariant::fromValue(sz)}); if (formatRangeIf(QStringLiteral("size"), std::max<qreal>(1, sz), QStringLiteral("Font Size"))) return; if (formatNamedCharacterSelection({{"size", std::max<qreal>(1, sz)}}, QStringLiteral("Font Size"))) return; forEachSelectedShape([&](Node *n) { if (n->type == NodeType::Text) { n->text.size = std::max<qreal>(1, sz); dropRunOverride(n->text, QStringLiteral("size")); } }, QStringLiteral("Font Size")); }
QString Backend::selectionFontFamily() const {
    const Node *n = firstSelectedShape(); if (!n || n->type != NodeType::Text) return QStringLiteral("Inter");
    const auto &t = textHead(const_cast<Node *>(n))->text;
    return t.hasNamedCharacterStyles() ? characterQueryProperties(t).value("family", t.family).toString() : t.family;
}
void Backend::setSelectionFontFamily(const QString &f) {
    CommandScope recording(this, QStringLiteral("selectionFontFamily"), {QVariant::fromValue(f)}); if (formatRangeIf(QStringLiteral("family"), f, QStringLiteral("Font"))) return; if (formatNamedCharacterSelection({{"family", f}}, QStringLiteral("Font"))) return; forEachSelectedShape([&](Node *n) { if (n->type == NodeType::Text) { n->text.family = f; dropRunOverride(n->text, QStringLiteral("family")); } }, QStringLiteral("Font")); }
int Backend::selectionFontWeight() const {
    const Node *n = firstSelectedShape(); if (!n || n->type != NodeType::Text) return 400;
    const auto &t = textHead(const_cast<Node *>(n))->text;
    return t.hasNamedCharacterStyles() ? characterQueryProperties(t).value("weight", t.weight).toInt() : t.weight;
}
void Backend::setSelectionFontWeight(int w) {
    CommandScope recording(this, QStringLiteral("selectionFontWeight"), {QVariant::fromValue(w)}); if (formatRangeIf(QStringLiteral("weight"), w, QStringLiteral("Font Weight"))) return; if (formatNamedCharacterSelection({{"weight", w}}, QStringLiteral("Font Weight"))) return; forEachSelectedShape([&](Node *n) { if (n->type == NodeType::Text) { n->text.weight = w; if (n->text.axes.contains(QStringLiteral("wght"))) n->text.axes[QStringLiteral("wght")] = w; dropRunOverride(n->text, QStringLiteral("weight")); } }, QStringLiteral("Font Weight")); }
int Backend::anchorCount() const { int c = 0; for (Node *n : selectedNodes()) if (n->type == NodeType::Path) c += n->path.anchorCount(); return c; }
bool Backend::selectionIsGroup() const { for (Node *n : selectedNodes()) if (n->type == NodeType::Group) return true; return false; }
bool Backend::selectionIsPath() const { const auto s = selectedNodes(); return !s.empty() && std::all_of(s.begin(), s.end(), [](Node *n) { return n->type == NodeType::Path; }); }
bool Backend::selectionIsText() const { const auto s = selectedNodes(); return s.size() == 1 && s.front()->type == NodeType::Text; }
bool Backend::selectionAllText() const { const auto s = selectedNodes(); return !s.empty() && std::all_of(s.begin(), s.end(), [](Node *n) { return n->type == NodeType::Text; }); }
bool Backend::selectionIsEllipse() const { const auto s = selectedNodes(); return !s.empty() && std::all_of(s.begin(), s.end(), [](Node *n) { return n->type == NodeType::Ellipse; }); }
bool Backend::selectionIsRect() const { const auto s = selectedNodes(); return !s.empty() && std::all_of(s.begin(), s.end(), [](Node *n) { return n->type == NodeType::Rect; }); }

void Backend::select(const QString &id, bool toggle) {
    Node *n = m_doc->find(id);
    if (!n || n == m_doc->root()) { if (!toggle) clearSelection(); return; }
    if (n->type == NodeType::Layer) { setActiveLayer(id); if (!toggle) clearSelection(); return; }
    QStringList ids = toggle ? m_selection : QStringList();
    if (toggle && ids.contains(id)) ids.removeAll(id); else ids << id;
    setSelection(ids);
}

void Backend::selectIds(const QStringList &ids) { setSelection(ids); }

// The selectable objects of every shown, unlocked layer, sublayers included
// (a hidden or locked layer takes its sublayers with it).
static void layerMembers(const Node *container, std::vector<Node *> &out) {
    for (const auto &c : container->children) {
        if (!c->visible || c->locked) continue;
        if (c->type == NodeType::Layer) layerMembers(c.get(), out);
        else if (c->type != NodeType::Unknown) out.push_back(c.get());
    }
}

void Backend::selectAll() {
    QStringList ids;
    // Inside an isolated group only its own members are in reach.
    const QString inside = isolatedGroup();
    std::vector<Node *> members; layerMembers(inside.isEmpty() ? m_doc->root() : m_doc->find(inside), members);
    for (Node *c : members) ids << c->id;
    setSelection(ids);
}

void Backend::clearSelection() { setSelection({}); }

void Backend::selectInRect(const QRectF &r, bool additive) {
    QStringList ids = additive ? m_selection : QStringList();
    QSet<QString> seen(ids.cbegin(), ids.cend());
    const QString inside = isolatedGroup();
    std::vector<Node *> members; layerMembers(inside.isEmpty() ? m_doc->root() : m_doc->find(inside), members);
    for (Node *c : members) {
        QRectF b = c->worldBounds();
        // A dead-straight line has no height (or width) and QRectF says
        // it intersects nothing; give it a hair so the marquee finds it.
        if (b.width() <= 0) b.adjust(-0.5, 0, 0.5, 0);
        if (b.height() <= 0) b.adjust(0, -0.5, 0, 0.5);
        if (r.intersects(b) && !seen.contains(c->id)) { seen.insert(c->id); ids << c->id; }
    }
    setSelection(ids);
}

QString Backend::hitTest(const QPointF &p, qreal tol, bool throughCompounds) const {
    // Top-most first: layers back to front, children back to front.
    for (int li = m_doc->root()->childCount() - 1; li >= 0; --li) {
        Node *layer = m_doc->root()->child(li);
        if (!layer->visible || layer->locked) continue;
        std::vector<Node *> all;
        layer->collect(all);
        QHash<Node *, bool> compoundHit;   // one Boolean per compound shape, however many parts it has
        for (auto it = all.rbegin(); it != all.rend(); ++it) {
            Node *n = *it;
            if (!n->isShape() || !n->effectivelyVisible() || n->effectivelyLocked()) continue;
            if (throughCompounds && n->isLivePaintFace()) continue;
            // A part of a compound shape is picked through the shape it
            // builds: a Minus Front hole is empty, a subtracted part paints
            // nothing, so neither picks the group.
            Node *compound = nullptr;
            for (Node *a = n->parent; a && a != layer && a != m_doc->root(); a = a->parent) if (a->isCompound()) compound = a;
            if (compound && !throughCompounds) {
                auto found = compoundHit.find(compound);
                if (found == compoundHit.end()) found = compoundHit.insert(compound, Geometry::hitTest(compound, p, tol) && m_doc->clipAllows(compound, p));
                if (found.value()) return selectableAncestor(compound)->id;
                continue;
            }
            // Clipped-away parts of an object are not pickable.
            if (Geometry::hitTest(n, p, tol) && m_doc->clipAllows(n, p)) return selectableAncestor(n)->id;
        }
    }
    return QString();
}

void Backend::selectSame(const QString &what) {
    if (what == QLatin1String("symbol")) { const QString id = selectionSymbolId(); if (!id.isEmpty()) selectSymbolInstances(id); return; }
    const Node *ref = firstSelectedShape();
    if (!ref) return;
    QStringList ids;
    QSet<QString> seen;
    // Resolve the isolation boundary once for this read-only selection walk.
    const Node *inside = !m_isolatedGroup.isEmpty() && m_isolatedDoc == m_doc ? m_doc->find(m_isolatedGroup) : nullptr;
    std::vector<Node *> all; m_doc->root()->collect(all);
    // "Magic" select: a colour within the preference's RGB distance counts as the same.
    auto similar = [&](const Paint &a, const Paint &b) {
        if (a.kind == Paint::None || b.kind == Paint::None) return a.kind == b.kind;
        const QColor ca = a.representative(), cb = b.representative();
        return std::hypot(std::hypot(ca.red() - cb.red(), ca.green() - cb.green()), ca.blue() - cb.blue()) <= m_magicTolerance;
    };
    for (Node *n : all) {
        if (!n->isShape() || !n->effectivelyVisible() || n->effectivelyLocked()) continue;
        bool same = what == QLatin1String("fill") ? n->style.fill == ref->style.fill
                  : what == QLatin1String("fill-similar") ? similar(n->style.fill, ref->style.fill)
                  : what == QLatin1String("stroke-similar") ? similar(n->style.stroke.paint, ref->style.stroke.paint)
                  : what == QLatin1String("stroke-weight") ? (n->style.stroke.paint.kind != Paint::None) == (ref->style.stroke.paint.kind != Paint::None) && (ref->style.stroke.paint.kind == Paint::None || n->style.stroke.width == ref->style.stroke.width)
                  : what == QLatin1String("stroke") ? n->style.stroke.paint == ref->style.stroke.paint && n->style.stroke.width == ref->style.stroke.width
                  : what == QLatin1String("appearance") ? n->style == ref->style
                  : what == QLatin1String("opacity") ? n->style.opacity == ref->style.opacity && n->style.blend == ref->style.blend
                  : n->type == ref->type;
        if (same) { const QString id = selectionAncestor(n, m_doc->root(), inside)->id; if (!seen.contains(id)) { seen.insert(id); ids << id; } }
    }
    setSelection(ids);
}

// ── document lifecycle ──────────────────────────────────────────────────

QVariantList Backend::documentPresets() {
    // Sizes are given in the preset's own unit, so paper stays exact.
    struct Preset { const char *id, *label; QString name; const char *width, *height, *unit; };
    const Preset presets[] = {
        {"full-hd", "Full HD", tr("Full HD 1920 × 1080"), "1920px", "1080px", "px"},
        {"a4", "A4", tr("A4 portrait 210 × 297 mm"), "210mm", "297mm", "mm"},
        {"a4-landscape", "A4 landscape", tr("A4 landscape 297 × 210 mm"), "297mm", "210mm", "mm"},
        {"a3", "A3", tr("A3 portrait 297 × 420 mm"), "297mm", "420mm", "mm"},
        {"a3-landscape", "A3 landscape", tr("A3 landscape 420 × 297 mm"), "420mm", "297mm", "mm"},
        {"a5", "A5", tr("A5 portrait 148 × 210 mm"), "148mm", "210mm", "mm"},
        {"letter", "Letter", tr("US Letter 8.5 × 11 in"), "8.5in", "11in", "in"},
        {"legal", "Legal", tr("US Legal 8.5 × 14 in"), "8.5in", "14in", "in"},
        {"tabloid", "Tabloid", tr("Tabloid 11 × 17 in"), "11in", "17in", "in"},
        {"square-1080", "Square 1080", tr("Square 1080 × 1080"), "1080px", "1080px", "px"},
        {"instagram-story", "Instagram story", tr("Instagram story 1080 × 1920"), "1080px", "1920px", "px"},
        {"icon-512", "Icon 512", tr("Icon 512 × 512"), "512px", "512px", "px"}};
    QVariantList out;
    for (const Preset &p : presets)
        out << QVariantMap{{QStringLiteral("id"), QString::fromLatin1(p.id)}, {QStringLiteral("label"), QString::fromLatin1(p.label)}, {QStringLiteral("name"), p.name},
                           {QStringLiteral("width"), SvgIo::parseLength(QString::fromLatin1(p.width))}, {QStringLiteral("height"), SvgIo::parseLength(QString::fromLatin1(p.height))},
                           {QStringLiteral("unit"), QString::fromLatin1(p.unit)}};
    return out;
}

QVariantMap Backend::documentPreset(const QString &name) {
    static const QRegularExpression separators(QStringLiteral("[\\s_]+"));
    auto key = [](QString s) { return s.trimmed().toLower().replace(separators, QStringLiteral("-")); };
    for (const QVariant &v : documentPresets()) {
        const QVariantMap p = v.toMap();
        if (key(name) == p.value(QStringLiteral("id")).toString() || key(name) == key(p.value(QStringLiteral("label")).toString())) return p;
    }
    return {};
}

void Backend::newDocument(qreal w, qreal h, const QString &preset, const QString &unit) {
    if (!std::isfinite(w) || !std::isfinite(h) || w <= 0 || h <= 0 || !std::isfinite(unitFactor(unit))) return;
    if (m_macroRecorder) m_macroRecorder->unsupported(QStringLiteral("New Document"));
    if (Scripting::rejectOperation(this, tr("New document"))) return;
    if (!documentOperationAllowed(tr("New document"))) return;
    auto *incoming = new Document(this);
    incoming->initBlank(QSizeF(w, h), preset.isEmpty() ? QStringLiteral("Artboard 1") : preset);
    if (unit == QLatin1String("custom")) incoming->units = m_doc->units;
    incoming->units.unit = unit; incoming->units.origin = {}; incoming->units.originArtboard.clear();
    adoptDocument(incoming);
    setStatus(QStringLiteral("New document %1 × %2 px").arg(formatNumber(w), formatNumber(h)));
    emit documentChanged(); emit structureChanged(); emit sceneChanged(); emit historyChanged();
}

bool Backend::open(const QUrl &url) { return openPath(url.isLocalFile() ? url.toLocalFile() : url.toString()); }

bool Backend::openPath(const QString &path) {
    if (m_macroRecorder) m_macroRecorder->unsupported(QStringLiteral("Open Document"));
    if (Scripting::rejectOperation(this, tr("Open document"))) return false;
    if (!documentOperationAllowed(tr("Open document"))) return false;
    if (m_windowManager) { const QString id = m_windowManager->documentAtPath(path); if (!id.isEmpty()) return m_windowManager->focusDocument(id); }
    const QString canonical = QFileInfo(path).canonicalFilePath();
    if (!canonical.isEmpty()) for (const auto &session : m_documents)
        if (!session->doc->filePath.isEmpty() && QFileInfo(session->doc->filePath).canonicalFilePath() == canonical) return activateDocument(session->id);
    QString err;
    auto incoming = std::make_unique<Document>();
    if (!incoming->load(path, &err)) {
        emit error(QStringLiteral("Could not open %1: %2").arg(QFileInfo(path).fileName(), err));
        setStatus(QStringLiteral("Open failed: %1").arg(err));
        return false;
    }
    adoptDocument(incoming.release());
    noteRecentFile(path);
    if (m_doc->filePath.isEmpty()) {
        activeSession().name = QFileInfo(path).completeBaseName();
        activeSession().importedFrom = path;
        publishImportReport(m_doc->importReport);
        setStatus(tr("Imported %1 locally — %2 artboard(s). Save as SVG to keep editing, or Save As an AI, PDF or EPS copy; the original file is unchanged.").arg(QFileInfo(path).fileName()).arg(m_doc->artboards.size()));
        emit documentsChanged(); emit documentChanged(); emit structureChanged(); emit sceneChanged(); emit historyChanged();
        return true;
    }
    const int refs = referencePaints();
    setStatus(refs > 0 ? QStringLiteral("Opened %1 — %2 gradient/pattern paint(s) shown as grey until gradients are built").arg(QFileInfo(path).fileName()).arg(refs)
                       : QStringLiteral("Opened %1").arg(QFileInfo(path).fileName()));
    emit documentChanged(); emit structureChanged(); emit sceneChanged(); emit historyChanged();
    return true;
}

bool Backend::canSaveInPlace() const {
    const QString suffix = QFileInfo(m_doc->filePath).suffix().toLower();
    return !m_doc->filePath.isEmpty() && suffix != "ai" && suffix != "pdf" && suffix != "eps" && suffix != "dxf";
}

bool Backend::save() {
    if (saving() || nativeRunning()) return false;
    if (!canSaveInPlace()) { emit error(tr("Save the document as SVG to keep it editable. Save As also writes an Illustrator-compatible AI, PDF or EPS copy.")); return false; }
    if (!canSaveDocument(m_doc->filePath)) return false;
    exitSymbolEdit(true);
    QString err, warn;
    if (!m_doc->save(m_doc->filePath, &err, &warn)) { emit error(QStringLiteral("Save failed: %1").arg(err)); return false; }
    acceptSavedDocument();
    if (!warn.isEmpty()) emit warning(warn);
    dropOwnRecovery();
    setStatus(QStringLiteral("Saved %1").arg(m_doc->title()));
    emit documentChanged();
    return true;
}

bool Backend::isInterchangeFile(const QUrl &url) {
    const QString suffix = QFileInfo(url.isLocalFile() ? url.toLocalFile() : url.toString()).suffix().toLower();
    return suffix == QLatin1String("ai") || suffix == QLatin1String("pdf") || suffix == QLatin1String("eps");
}

bool Backend::saveInterchangeCopy(const QString &path) {
    const QFileInfo target(path);
    const auto identity = [](const QFileInfo &file) { return file.exists() ? file.canonicalFilePath() : file.absoluteFilePath(); };
    // The file the artwork came from keeps what only its own application can
    // read; a copy written over it would be all that is left of it.
    for (const QString &source : {activeSession().importedFrom, m_doc->filePath})
        if (!source.isEmpty() && identity(QFileInfo(source)) == identity(target)) {
            emit error(tr("Choose another name. %1 is the file this artwork was opened from, and the copy would replace it.").arg(target.fileName())); return false;
        }
    exitSymbolEdit(true);
    const QString format = target.suffix().toLower();
    // A page per artboard, as opening made an artboard per page; EPS is one picture.
    if (!startExportJob({{QStringLiteral("format"), format}, {QStringLiteral("target"), format == QLatin1String("eps") ? QStringLiteral("document") : QStringLiteral("artboards")},
                         {QStringLiteral("folder"), target.absolutePath()}, {QStringLiteral("pattern"), target.completeBaseName()}})) {
        emit error(tr("Another export or operation is still running. Try again when it has finished.")); return false;
    }
    setStatus(format == QLatin1String("ai") ? tr("Saving an Illustrator-compatible copy, %1. The document itself is still an SVG.").arg(target.fileName())
                                            : tr("Saving a copy, %1. The document itself is still an SVG.").arg(target.fileName()));
    return true;
}

bool Backend::saveCopy(const QUrl &url) {
    if (!documentOperationAllowed(tr("Save a Copy"))) return false;
    QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    if (path.isEmpty()) return false;
    if (isInterchangeFile(url)) return saveInterchangeCopy(path);
    if (!path.endsWith(".svg", Qt::CaseInsensitive) && !path.endsWith(".svgz", Qt::CaseInsensitive)) path += QStringLiteral(".svg");
    const QFileInfo target(path);
    const QString identity = target.exists() ? target.canonicalFilePath() : target.absoluteFilePath();
    for (auto *peer : documentPeers()) for (const auto &session : peer->m_documents) if (!session->doc->filePath.isEmpty()) {
        const QFileInfo other(session->doc->filePath);
        if ((other.exists() ? other.canonicalFilePath() : other.absoluteFilePath()) == identity) {
            emit error(tr("Choose a different filename for the copy; that file is open in a tab.")); return false;
        }
    }
    exitSymbolEdit(true);
    QString err;
    QByteArray data = SvgIo::write(*m_doc, path).toUtf8();
    const QString warn = Document::reopenWarning(data.size());
    if (path.endsWith(".svgz", Qt::CaseInsensitive)) data = Exporter::gzip(data, &err);
    if (data.isEmpty()) { emit error(tr("Save copy failed: %1").arg(err)); return false; }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit()) {
        emit error(tr("Save copy failed: %1").arg(file.errorString())); return false;
    }
    setStatus(tr("Saved copy %1").arg(QFileInfo(path).fileName()));
    if (!warn.isEmpty()) emit warning(warn);
    return true; // Keep the working filename, clean marker and recovery data.
}

bool Backend::saveAs(const QUrl &url) {
    if (saving() || nativeRunning()) return false;
    QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    // Not a save: the caller must not treat the document as kept (Main.qml asks first).
    if (isInterchangeFile(url)) return documentOperationAllowed(tr("Save As")) && saveInterchangeCopy(path);
    if (!path.endsWith(QLatin1String(".svg"), Qt::CaseInsensitive) && !path.endsWith(QLatin1String(".svgz"), Qt::CaseInsensitive)) path += QStringLiteral(".svg");
    const QFileInfo target(path);
    const QString identity = target.exists() ? target.canonicalFilePath() : target.absoluteFilePath();
    for (auto *peer : documentPeers()) for (const auto &session : peer->m_documents) if (session->doc != m_doc && !session->doc->filePath.isEmpty()) {
        const QFileInfo other(session->doc->filePath);
        if ((other.exists() ? other.canonicalFilePath() : other.absoluteFilePath()) == identity) {
            emit error(tr("That file is already open in another tab. Choose another filename.")); return false;
        }
    }
    QString err;
    if (!canSaveDocument(path)) return false;
    exitSymbolEdit(true);
    QString warn;
    if (!m_doc->save(path, &err, &warn)) { emit error(QStringLiteral("Save failed: %1").arg(err)); return false; }
    acceptSavedDocument();
    if (!warn.isEmpty()) emit warning(warn);
    dropOwnRecovery();
    setStatus(QStringLiteral("Saved %1").arg(m_doc->title()));
    emit documentChanged();
    return true;
}

bool Backend::exportSvg(const QUrl &url) {
    exitSymbolEdit(true);
    QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    if (!path.endsWith(QLatin1String(".svg"), Qt::CaseInsensitive)) path += QStringLiteral(".svg");
    Exporter::SvgOptions options; options.outputPath = path;
    QString failure; const QByteArray bytes = Exporter::svgText(*m_doc, options, &failure).toUtf8();
    if (bytes.isEmpty()) { emit error(failure); return false; }
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size() || !f.commit()) { emit error(f.errorString()); return false; }
    setStatus(QStringLiteral("Exported %1").arg(QFileInfo(path).fileName()));
    return true;
}

bool Backend::exportImage(const QUrl &url, const QString &target, int artboardIndex, qreal scale, bool transparent, int quality) {
    const auto colorErrors = colorAssetErrors();
    if (!colorErrors.isEmpty()) { emit error(colorErrors.join(QLatin1Char('\n'))); return false; }
    exitSymbolEdit(true);
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    QRectF area;
    bool artboardFills = true;
    if (target == QLatin1String("selection")) { area = selectionExportBounds(); artboardFills = false; }
    else if (target == QLatin1String("artboard") && artboardIndex >= 0 && artboardIndex < m_doc->artboards.size()) area = m_doc->artboards[artboardIndex].rect;
    else area = m_doc->artboardsBounds();
    if (area.isEmpty()) { emit error(QStringLiteral("Nothing to export.")); return false; }
    QImage img = Exporter::renderArea(*m_doc, area, std::max<qreal>(scale, 0.01), transparent ? QColor(0, 0, 0, 0) : QColor(Qt::white), artboardFills && !transparent);
    img = OmaColor::output(img, OmaColor::linearSpace(m_doc->colorProfile), m_doc->colorProfile);
    QString err;
    if (!Exporter::writeImage(img, path, quality, &err)) { emit error(QStringLiteral("Export failed: %1").arg(err)); return false; }
    setStatus(QStringLiteral("Exported %1 (%2 × %3)").arg(QFileInfo(path).fileName()).arg(img.width()).arg(img.height()));
    return true;
}

// ── structure ───────────────────────────────────────────────────────────

QVariantList Backend::artboardList() const {
    QVariantList out;
    int i = 0;
    for (const Artboard &ab : m_doc->artboards) {
        QVariantMap row{{QStringLiteral("index"), i++}, {QStringLiteral("id"), ab.id}, {QStringLiteral("name"), ab.name},
                           {QStringLiteral("x"), ab.rect.x()}, {QStringLiteral("y"), ab.rect.y()}, {QStringLiteral("width"), ab.rect.width()}, {QStringLiteral("height"), ab.rect.height()},
                           {QStringLiteral("background"), ab.transparent ? QStringLiteral("none") : ab.background.name().toUpper()},
                           {QStringLiteral("bleed"), ab.bleed}, {QStringLiteral("margin"), ab.margin}};
        if (ab.rulerOrigin.x()!=0 || ab.rulerOrigin.y()!=0)
            row.insert(QStringLiteral("rulerOrigin"),QVariantList{ab.rulerOrigin.x(),ab.rulerOrigin.y()});
        if (ab.rulerPAR!=1) row.insert(QStringLiteral("rulerPAR"),ab.rulerPAR);
        if (ab.displayMark!=0) {
            row.insert(QStringLiteral("displayMark"),ab.displayMark);
            row.insert(QStringLiteral("showCenter"),bool(ab.displayMark&1));
            row.insert(QStringLiteral("showCrossHairs"),bool(ab.displayMark&2));
            row.insert(QStringLiteral("showSafeAreas"),bool(ab.displayMark&4));
        }
        out << row;
    }
    return out;
}

int Backend::objectCount() const { std::vector<Node *> all; m_doc->root()->collect(all); int c = 0; for (Node *n : all) if (n->isShape()) ++c; return c; }

void Backend::setActiveLayer(const QString &id) {
    Node *n = m_doc->find(id);
    if (!n || n->type != NodeType::Layer || m_doc->activeLayerId == id) return;
    m_doc->activeLayerId = id;
    emit structureChanged();
}

QVariantList Backend::documentColors() const {
    if (m_documentColorsCache && m_documentColorsCache->document == m_doc
        && m_documentColorsCache->root == m_doc->root()) return m_documentColorsCache->values;
    QSet<QString> seen; QVariantList out;
    std::vector<Node *> all; m_doc->root()->collect(all);
    for (Node *n : all) {
        for (const Paint *p : {&n->style.fill, &n->style.stroke.paint}) {
            QStringList hexes;
            if (p->kind == Paint::Color) hexes << p->toSvg();
            else if (p->isGradient()) for (const GradientStop &s : p->stops) hexes << Paint::solid(s.color).toSvg();
            else if (p->isFreeform()) for (const auto &point : p->freeform.points) hexes << Paint::solid(point.color).toSvg();
            for (const QString &hex : hexes) { if (seen.contains(hex)) continue; seen.insert(hex); out << hex; }
        }
    }
    m_documentColorsCache = DocumentColorsCache{m_doc, m_doc->root(), out};
    return out;
}

int Backend::referencePaints() const {
    int c = 0; std::vector<Node *> all; m_doc->root()->collect(all);
    for (Node *n : all) { if (n->style.fill.kind == Paint::Reference) ++c; if (n->style.stroke.paint.kind == Paint::Reference) ++c; }
    return c;
}

void Backend::setOutlineMode(bool b) { if (b == m_outline) return; m_outline = b; emit viewChanged(); emit sceneChanged(); }
void Backend::setPixelPreview(bool b) { if (b == m_pixelPreview) return; m_pixelPreview = b; emit viewChanged(); emit sceneChanged(); }
void Backend::setShowGrid(bool b) { if (b == m_showGrid) return; m_showGrid = b; emit viewChanged(); emit sceneChanged(); }
void Backend::setSnapToGrid(bool b) { if (b == m_snapGrid) return; m_snapGrid = b; emit viewChanged(); }
void Backend::setRoundedRectRadius(qreal value) { if (!qIsFinite(value)) return; value = std::clamp<qreal>(value, 0, 10000); if (value == m_roundedRectRadius) return; m_roundedRectRadius = value; emit viewChanged(); }
void Backend::setArcBend(qreal value) { if (!qIsFinite(value)) return; value = std::clamp<qreal>(value, -1, 1); if (value == m_arcBend) return; m_arcBend = value; emit viewChanged(); }
void Backend::setRectGridRows(int value) { value = std::clamp<int>(value, 0, 100); if (value == m_rectGridRows) return; m_rectGridRows = value; emit viewChanged(); }
void Backend::setRectGridColumns(int value) { value = std::clamp<int>(value, 0, 100); if (value == m_rectGridColumns) return; m_rectGridColumns = value; emit viewChanged(); }
void Backend::setPolarGridRings(int value) { value = std::clamp<int>(value, 1, 100); if (value == m_polarGridRings) return; m_polarGridRings = value; emit viewChanged(); }
void Backend::setPolarGridSpokes(int value) { value = std::clamp<int>(value, 0, 180); if (value == m_polarGridSpokes) return; m_polarGridSpokes = value; emit viewChanged(); }

void Backend::setPolygonSides(int n) { n = std::clamp(n, 3, 100); if (n == m_polygonSides) return; m_polygonSides = n; emit viewChanged(); }
void Backend::setSpiralSegments(int n) { n = std::clamp(n, 1, 400); if (n == m_spiralSegments) return; m_spiralSegments = n; emit viewChanged(); }
void Backend::setSpiralDecay(int d) { d = std::clamp(d, 5, 99); if (d == m_spiralDecay) return; m_spiralDecay = d; emit viewChanged(); }
void Backend::setArrowHead(qreal v) { v = std::clamp<qreal>(v, 1, 1000); if (v == m_arrowHead) return; m_arrowHead = v; emit viewChanged(); }
void Backend::setArrowHeadWidth(qreal v) { v = std::clamp<qreal>(v, 1, 1000); if (v == m_arrowHeadWidth) return; m_arrowHeadWidth = v; emit viewChanged(); }
void Backend::setArrowShaft(qreal v) { v = std::clamp<qreal>(v, 0.5, 1000); if (v == m_arrowShaft) return; m_arrowShaft = v; emit viewChanged(); }
void Backend::setCalloutRadius(qreal v) { v = std::clamp<qreal>(v, 0, 1000); if (v == m_calloutRadius) return; m_calloutRadius = v; emit viewChanged(); }
void Backend::setStarPoints(int n) { n = std::clamp(n, 3, 100); if (n == m_starPoints) return; m_starPoints = n; emit viewChanged(); }
void Backend::setStarRatio(qreal r) { r = std::clamp<qreal>(r, 0.05, 0.95); if (r == m_starRatio) return; m_starRatio = r; emit viewChanged(); }
void Backend::setPencilSmoothing(qreal s) { s = std::clamp<qreal>(s, 0, 20); if (s == m_pencilSmoothing) return; m_pencilSmoothing = s; savePreference(QStringLiteral("pencilSmoothing"), s); emit viewChanged(); }
void Backend::setSmartGuides(bool b) { if (b == m_smartGuides) return; m_smartGuides = b; savePreference(QStringLiteral("smartGuides"), b); emit viewChanged(); }
void Backend::setSnapToGuides(bool b) { if (b == m_snapGuides) return; m_snapGuides = b; emit viewChanged(); }
void Backend::setGuidesVisible(bool b) { if (b == m_doc->guidesVisible) return; m_doc->undoStack()->push(new SetGuidesCommand(m_doc, m_doc->guides, m_doc->guidesLocked, b, b ? QStringLiteral("Show Guides") : QStringLiteral("Hide Guides"))); }
void Backend::setGuidesLocked(bool b) { if (b == m_doc->guidesLocked) return; m_doc->undoStack()->push(new SetGuidesCommand(m_doc, m_doc->guides, b, m_doc->guidesVisible, b ? QStringLiteral("Lock Guides") : QStringLiteral("Unlock Guides"))); }

QVariantList Backend::guideList() const {
    QVariantList out;
    for (const Guide &g : m_doc->guides) out << QVariantMap{{QStringLiteral("id"), g.id}, {QStringLiteral("horizontal"), g.horizontal}, {QStringLiteral("pos"), g.pos}, {QStringLiteral("color"), g.color.isValid() ? g.color.name(QColor::HexRgb).toUpper() : QString()}, {QStringLiteral("locked"), g.locked}};
    return out;
}
void Backend::setGuideColor(const QString &id, const QColor &color) {
    const int i = m_doc->guideIndex(id);
    if (i < 0 || m_doc->guides[i].color == color) return;
    QList<Guide> gs = m_doc->guides; gs[i].color = color.isValid() ? QColor(color.rgb()) : QColor();
    m_doc->undoStack()->push(new SetGuidesCommand(m_doc, gs, m_doc->guidesLocked, m_doc->guidesVisible, QStringLiteral("Guide Colour")));
}
void Backend::setGuideLocked(const QString &id, bool locked) {
    const int i = m_doc->guideIndex(id);
    if (i < 0 || m_doc->guides[i].locked == locked) return;
    QList<Guide> gs = m_doc->guides; gs[i].locked = locked;
    m_doc->undoStack()->push(new SetGuidesCommand(m_doc, gs, m_doc->guidesLocked, m_doc->guidesVisible, locked ? QStringLiteral("Lock Guide") : QStringLiteral("Unlock Guide")));
}

QString Backend::addGuide(bool horizontal, qreal pos) {
    if (!std::isfinite(pos)) return {};
    QList<Guide> gs = m_doc->guides;
    Guide g; g.id = m_doc->nextGuideId(); g.horizontal = horizontal; g.pos = pos;
    gs.append(g);
    m_doc->undoStack()->push(new SetGuidesCommand(m_doc, gs, m_doc->guidesLocked, true, QStringLiteral("Add Guide")));
    return g.id;
}

void Backend::setGuidePos(const QString &id, qreal pos) {
    const int i = m_doc->guideIndex(id);
    if (i < 0 || !std::isfinite(pos) || m_doc->guides[i].pos == pos) return;
    QList<Guide> gs = m_doc->guides; gs[i].pos = pos;
    m_doc->undoStack()->push(new SetGuidesCommand(m_doc, gs, m_doc->guidesLocked, m_doc->guidesVisible, QStringLiteral("Move Guide")));
}

void Backend::removeGuide(const QString &id) {
    const int i = m_doc->guideIndex(id);
    if (i < 0) return;
    QList<Guide> gs = m_doc->guides; gs.removeAt(i);
    m_doc->undoStack()->push(new SetGuidesCommand(m_doc, gs, m_doc->guidesLocked, m_doc->guidesVisible, QStringLiteral("Delete Guide")));
}

void Backend::clearGuides() {
    if (m_doc->guides.isEmpty()) return;
    m_doc->undoStack()->push(new SetGuidesCommand(m_doc, {}, m_doc->guidesLocked, m_doc->guidesVisible, QStringLiteral("Clear Guides")));
}

void Backend::guidesFromSelection() {
    const QRectF b = selectionBounds();
    if (b.isNull()) return;
    QList<Guide> gs = m_doc->guides;
    auto add = [&](bool h, qreal pos) {
        for (const Guide &g : gs) if (g.horizontal == h && std::abs(g.pos - pos) < 1e-6) return;
        Guide g; g.horizontal = h; g.pos = pos;
        int n = gs.size() + 1;
        auto used = [&](const QString &id) { for (const Guide &x : gs) if (x.id == id) return true; return false; };
        while (used(QStringLiteral("guide%1").arg(n))) ++n;
        g.id = QStringLiteral("guide%1").arg(n);
        gs.append(g);
    };
    add(false, b.left()); add(false, b.right()); add(true, b.top()); add(true, b.bottom());
    if (gs.size() == m_doc->guides.size()) return;
    m_doc->undoStack()->push(new SetGuidesCommand(m_doc, gs, m_doc->guidesLocked, true, QStringLiteral("Make Guides")));
}

void Backend::commitGuides(const QList<Guide> &before, const QList<Guide> &after, const QString &text) {
    m_doc->guides = before;
    if (before == after) { m_doc->notifyGuidesChanged(); return; }
    m_doc->undoStack()->push(new SetGuidesCommand(m_doc, after, m_doc->guidesLocked, m_doc->guidesVisible, text));
}
// The active named grid answers for the grid properties; without one the
// application preferences do.
qreal Backend::gridSize() const { const int i = activeGridIndex(); return i >= 0 ? m_doc->grids[i].size : m_gridSize; }
QString Backend::gridKind() const { const int i = activeGridIndex(); return i >= 0 ? m_doc->grids[i].kind : m_gridKind; }
qreal Backend::gridAngle() const { const int i = activeGridIndex(); return i >= 0 ? m_doc->grids[i].angle : m_gridAngle; }
int Backend::gridDivisions() const { const int i = activeGridIndex(); return i >= 0 ? m_doc->grids[i].divisions : m_gridDivisions; }
QColor Backend::gridColor() const { const int i = activeGridIndex(); return i >= 0 ? m_doc->grids[i].color : QColor(); }
void Backend::commitGrids(const QList<Grid> &next, const QString &active, const QString &text) {
    if (next == m_doc->grids && active == m_doc->activeGrid) return;
    m_doc->undoStack()->push(new SetGridsCommand(m_doc, next, active, text));
}
void Backend::setGridSize(qreal g) {
    g = std::max<qreal>(1, g);
    if (const int i = activeGridIndex(); i >= 0) { QList<Grid> next = m_doc->grids; next[i].size = g; commitGrids(next, m_doc->activeGrid, QStringLiteral("Grid Size")); return; }
    if (g == m_gridSize) return; m_gridSize = g; savePreference(QStringLiteral("gridSize"), g); emit viewChanged(); emit sceneChanged();
}
void Backend::setGridKind(const QString &k) {
    if (k == QLatin1String("perspective1") || k == QLatin1String("perspective2")) { makePerspectiveGrid(k.endsWith(QLatin1Char('1')) ? 1 : 2); return; }
    const QString v = k == QLatin1String("iso") || k == QLatin1String("polar") ? k : QStringLiteral("rect");
    if (const int i = activeGridIndex(); i >= 0) { QList<Grid> next = m_doc->grids; next[i].kind = v; commitGrids(next, m_doc->activeGrid, QStringLiteral("Grid Kind")); return; }
    if (v == m_gridKind) return; m_gridKind = v; savePreference(QStringLiteral("gridKind"), v); emit viewChanged(); emit sceneChanged();
}
void Backend::setGridAngle(qreal a) {
    a = std::clamp<qreal>(a, 5, 85);
    if (const int i = activeGridIndex(); i >= 0) { QList<Grid> next = m_doc->grids; next[i].angle = a; commitGrids(next, m_doc->activeGrid, QStringLiteral("Grid Angle")); return; }
    if (a == m_gridAngle) return; m_gridAngle = a; savePreference(QStringLiteral("gridAngle"), a); emit viewChanged(); emit sceneChanged();
}
void Backend::setGridDivisions(int d) {
    d = std::clamp(d, 2, 90);
    if (const int i = activeGridIndex(); i >= 0) { QList<Grid> next = m_doc->grids; next[i].divisions = d; commitGrids(next, m_doc->activeGrid, QStringLiteral("Grid Divisions")); return; }
    if (d == m_gridDivisions) return; m_gridDivisions = d; savePreference(QStringLiteral("gridDivisions"), d); emit viewChanged(); emit sceneChanged();
}
QPointF Backend::gridCenter() const {
    if (const int i = activeGridIndex(); i >= 0 && m_doc->grids[i].hasOrigin) return m_doc->grids[i].origin;
    return m_doc->artboards.isEmpty() ? QPointF(0, 0) : m_doc->artboards.first().rect.center();
}
QVariantList Backend::gridList() const {
    QVariantList out; int i = 0;
    for (const Grid &g : m_doc->grids)
        out << QVariantMap{{QStringLiteral("index"), i++}, {QStringLiteral("id"), g.id}, {QStringLiteral("name"), g.name}, {QStringLiteral("kind"), g.kind}, {QStringLiteral("size"), g.size}, {QStringLiteral("angle"), g.angle}, {QStringLiteral("divisions"), g.divisions},
                          {QStringLiteral("active"), g.id == m_doc->activeGrid}, {QStringLiteral("hasOrigin"), g.hasOrigin}, {QStringLiteral("ox"), g.origin.x()}, {QStringLiteral("oy"), g.origin.y()}, {QStringLiteral("color"), g.color.isValid() ? g.color.name(QColor::HexRgb).toUpper() : QString()}};
    return out;
}
QString Backend::addGrid(const QString &kind, const QString &name) {
    if (kind == QLatin1String("perspective1") || kind == QLatin1String("perspective2")) { makePerspectiveGrid(kind.endsWith(QLatin1Char('1')) ? 1 : 2); if (!name.trimmed().isEmpty()) renameGrid(activeGridIndex(),name); return activeGridId(); }
    Grid g;
    g.id = m_doc->nextGridId();
    g.kind = kind == QLatin1String("iso") || kind == QLatin1String("polar") ? kind : QStringLiteral("rect");
    g.name = name.trimmed().isEmpty() ? QStringLiteral("%1 %2").arg(g.kind == QLatin1String("iso") ? QStringLiteral("Isometric") : g.kind == QLatin1String("polar") ? QStringLiteral("Polar") : QStringLiteral("Grid")).arg(m_doc->grids.size() + 1) : name.trimmed();
    // It starts from whatever grid is showing, so nothing jumps.
    g.size = gridSize(); g.angle = gridAngle(); g.divisions = gridDivisions();
    QList<Grid> next = m_doc->grids; next << g;
    commitGrids(next, g.id, QStringLiteral("New Grid"));
    return g.id;
}
void Backend::renameGrid(int i, const QString &name) { if (i < 0 || i >= m_doc->grids.size() || name.trimmed().isEmpty()) return; QList<Grid> next = m_doc->grids; next[i].name = name.trimmed(); commitGrids(next, m_doc->activeGrid, QStringLiteral("Rename Grid")); }
void Backend::deleteGrid(int i) {
    if (i < 0 || i >= m_doc->grids.size()) return;
    QList<Grid> next = m_doc->grids;
    const QString gone = next[i].id;
    next.removeAt(i);
    QString active = m_doc->activeGrid;
    if (active == gone) active = next.isEmpty() ? QString() : next[std::min(i, int(next.size()) - 1)].id;
    commitGrids(next, active, QStringLiteral("Delete Grid"));
}
void Backend::setActiveGrid(const QString &id) { if (!id.isEmpty() && m_doc->gridIndex(id) < 0) return; commitGrids(m_doc->grids, id, QStringLiteral("Use Grid")); }
void Backend::setGridOrigin(int i, qreal x, qreal y, bool use) { if (i < 0 || i >= m_doc->grids.size() || !std::isfinite(x) || !std::isfinite(y)) return; QList<Grid> next = m_doc->grids; next[i].hasOrigin = use; next[i].origin = QPointF(x, y); commitGrids(next, m_doc->activeGrid, QStringLiteral("Grid Origin")); }
void Backend::setGridColor(int i, const QColor &color) { if (i < 0 || i >= m_doc->grids.size()) return; QList<Grid> next = m_doc->grids; next[i].color = color; commitGrids(next, m_doc->activeGrid, QStringLiteral("Grid Colour")); }
void Backend::setShowArtboardLabels(bool b) { if (b == m_artboardLabels) return; m_artboardLabels = b; emit overlaysChanged(); }
void Backend::setSmoothPreview(bool b) { if (b == m_smooth) return; m_smooth = b; emit viewChanged(); emit sceneChanged(); }

// ── edits ───────────────────────────────────────────────────────────────

void Backend::applyDefault(Node *n) const {
    n->style = m_default;
    if (n->type == NodeType::Line) n->style.fill = Paint::none();
    if (n->type == NodeType::Text) { n->style.stroke.paint = Paint::none(); if (n->style.fill.kind == Paint::None || (n->style.fill.kind == Paint::Color && n->style.fill.color == QColor(Qt::white))) n->style.fill = Paint::solid(QColor(0x0B, 0x0E, 0x13)); }
}

QString Backend::addShape(std::unique_ptr<Node> node, const QString &text) {
    Node *layer = m_doc->activeLayer();
    if (!layer) { addLayer(); layer = m_doc->activeLayer(); }
    if (!layer) return QString();
    // A hidden or locked layer takes no new artwork (it could be neither
    // seen nor selected): the nearest layer that is shown and unlocked does.
    if (!layer->effectivelyVisible() || layer->effectivelyLocked()) {
        std::vector<Node *> layers;
        std::function<void(Node *)> walk = [&](Node *c) { for (const auto &k : c->children) if (k->type == NodeType::Layer) { layers.push_back(k.get()); walk(k.get()); } };
        walk(m_doc->root());
        const int at = int(std::find(layers.begin(), layers.end(), layer) - layers.begin()), count = int(layers.size());
        Node *open = nullptr;
        for (int d = 1; d < count && !open; ++d)
            for (const int i : {at + d, at - d}) if (i >= 0 && i < count && layers[i]->effectivelyVisible() && !layers[i]->effectivelyLocked()) { open = layers[i]; break; }
        const QString why = layer->effectivelyLocked() ? tr("locked") : tr("hidden");
        if (!open) { setSelection({}); setStatus(tr("%1 is %2 and no other layer can take new artwork: show or unlock a layer first").arg(layer->displayName(), why)); return QString(); }
        setStatus(tr("%1 is %2: the new object went to %3").arg(layer->displayName(), why, open->displayName()));
        layer = open; setActiveLayer(open->id);
    }
    if (node->id.isEmpty()) node->id = m_doc->nextId(svgTagFor(node->type));
    if (node->style == Style()) applyDefault(node.get());
    CommandScope recording(this, QStringLiteral("insertRecordedArtwork"),
        m_macroRecorder && m_macroRecorder->recording() ? QVariantList{SvgIo::writeFragment({node.get()}, m_doc)} : QVariantList{});

    // Drawing Mode: Draw Inside — insert new artwork clipped inside the designated target shape.
    if (m_drawMode == QLatin1String("inside")) {
        Node *target = m_drawInsideTargetId.isEmpty() ? nullptr : m_doc->find(m_drawInsideTargetId);
        if (!target || !target->parent || target->effectivelyLocked()) {
            m_drawMode = QStringLiteral("normal");
            m_drawInsideTargetId.clear();
            emit viewChanged();
        } else {
            Node *clipGroup = (target->parent && target->parent->type == NodeType::Group
                               && !target->parent->clipRef.isEmpty()
                               && target->parent->extraAttrs.value(QStringLiteral("omavector:draw-inside")) == target->id)
                ? target->parent : nullptr;
            if (clipGroup) {
                node->transform = node->transform * clipGroup->worldTransform().inverted();
                auto *cmd = new InsertNodeCommand(m_doc, clipGroup->id, -1, std::move(node), text);
                const QString id = cmd->nodeId();
                m_doc->undoStack()->push(cmd);
                setSelection({id});
                return id;
            }
            // First shape drawn inside target: wrap target in a clipping group clipped to target's outline.
            Node *parent = target->parent;
            const int targetIndex = target->indexInParent();
            const QString targetId = target->id;
            const QTransform parentInv = parent->worldTransform().inverted();
            auto clipShape = target->clone();
            clipShape->id = m_doc->nextId(QStringLiteral("clip-shape"));
            clipShape->transform = target->worldTransform() * parentInv;
            auto holder = std::make_unique<Node>(NodeType::Group);
            holder->appendChild(std::move(clipShape));
            ClipDef def;
            def.isMask = false;
            def.content = std::shared_ptr<Node>(holder.release());
            const QString clipId = m_doc->nextId(QStringLiteral("clip"));
            QMap<QString, ClipDef> clips = m_doc->clips;
            clips.insert(clipId, def);

            auto cg = std::make_unique<Node>(NodeType::Group);
            cg->id = m_doc->nextId(QStringLiteral("draw-inside"));
            cg->name = tr("%1 (Inside)").arg(target->displayName());
            cg->clipRef = clipId;
            cg->extraAttrs.insert(QStringLiteral("omavector:draw-inside"), targetId);
            const QString cgId = cg->id;
            node->transform = node->transform * parentInv;

            UndoStack *st = m_doc->undoStack();
            st->beginMacro(text);
            st->push(new SetClipsCommand(m_doc, clips, text));
            st->push(new InsertNodeCommand(m_doc, parent->id, targetIndex, std::move(cg), text));
            st->push(new MoveNodeCommand(m_doc, targetId, cgId, 0, text));
            auto *ins = new InsertNodeCommand(m_doc, cgId, -1, std::move(node), text);
            const QString id = ins->nodeId();
            st->push(ins);
            st->endMacro();
            setSelection({id});
            return id;
        }
    }

    // Drawing Mode: Draw Behind — insert at the bottom of the active layer (or behind the lowest selected object).
    QString parentId = layer->id;
    int insertIndex = -1;
    if (m_drawMode == QLatin1String("behind")) {
        insertIndex = 0;
        const auto sel = selectedNodes();
        if (!sel.empty()) {
            Node *first = sel.front();
            if (first && first->parent && !first->parent->effectivelyLocked()) {
                parentId = first->parent->id;
                insertIndex = first->indexInParent();
                for (Node *s : sel)
                    if (s->parent == first->parent) insertIndex = std::min(insertIndex, s->indexInParent());
                node->transform = node->transform * first->parent->worldTransform().inverted();
            }
        }
    }

    auto *cmd = new InsertNodeCommand(m_doc, parentId, insertIndex, std::move(node), text);
    const QString id = cmd->nodeId();
    m_doc->undoStack()->push(cmd);
    setSelection({id});
    return id;
}

void Backend::addTextAt(const QPointF &p, const QString &text) {
    auto n = std::make_unique<Node>(NodeType::Text);
    n->text.text = text;
    n->text.pos = p;
    n->text.size = 24;
    applyDefault(n.get());
    n->name.clear();
    addShape(std::move(n), QStringLiteral("Add Text"));
}

void Backend::deleteSelection() {
    CommandScope recording(this, QStringLiteral("deleteSelection"), {});
    if (m_selection.isEmpty()) return;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(m_selection.size() == 1 ? QStringLiteral("Delete") : QStringLiteral("Delete %1 objects").arg(m_selection.size()));
    for (const QString &id : QStringList(m_selection)) st->push(new RemoveNodeCommand(m_doc, id, QStringLiteral("Delete")));
    st->endMacro();
    setSelection({});
}

std::vector<Node *> Backend::duplicationSources(const QStringList &selection, int *additionalFrames) const {
    std::vector<Node *> sources;
    for (const QString &id : selection) if (Node *node = m_doc->find(id)) sources.push_back(node);
    const QSet<QString> selected(selection.cbegin(), selection.cend());
    sources.erase(std::remove_if(sources.begin(), sources.end(), [&](const Node *node) {
        if (!node->parent) return true;
        for (const Node *parent = node->parent; parent; parent = parent->parent)
            if (selected.contains(parent->id)) return true;
        return false;
    }), sources.end());
    if (sources.empty()) return sources;
    // A linked story is one copy unit. Include the remaining frames even
    // when only its head, continuation or enclosing group was selected.
    std::vector<Node *> pending;
    QSet<Node *> covered;
    const auto cover = [&](Node *root) {
        std::vector<Node *> nodes{root}; root->collect(nodes);
        for (Node *node : nodes) if (!covered.contains(node)) { covered.insert(node); pending.push_back(node); }
    };
    for (Node *source : sources) cover(source);
    if (additionalFrames) *additionalFrames = 0;
    for (size_t i = 0; i < pending.size(); ++i) {
        const Node *node = pending[i];
        if (node->type != NodeType::Text || node->text.kind != TextData::Area) continue;
        for (const QString &id : {node->text.linkPrev, node->text.linkNext}) {
            Node *linked = id.isEmpty() ? nullptr : m_doc->find(id);
            if (!linked || !linked->parent || linked->type != NodeType::Text || linked->text.kind != TextData::Area || covered.contains(linked)) continue;
            sources.push_back(linked); cover(linked); if (additionalFrames) ++*additionalFrames;
        }
    }
    return sources;
}

bool Backend::canRepeatTransform() const {
    return !m_editing && !m_selection.isEmpty() && activeSession().hasLastTransform;
}

void Backend::repeatTransform() {
    if (!canRepeatTransform()) return;
    const QTransform delta = activeSession().lastTransform;
    const bool copy = activeSession().lastTransformCopy;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(tr("Transform Again"));
    if (copy) duplicateSelection();
    beginEdit(copy); setEditTransform(delta); endEdit(tr("Transform Again"));
    st->endMacro();
}

void Backend::duplicateSelection() {
    CommandScope recording(this, QStringLiteral("duplicateSelection"), {});
    int additionalFrames = 0;
    const auto sources = duplicationSources(m_selection, &additionalFrames);
    if (sources.empty()) return;
    std::vector<std::unique_ptr<Node>> copies;
    QMap<QString, QString> ids;
    QMap<const Node *, int> liveSourceNumbers;
    // Allocate every id before reconnecting links: a path and its text may
    // be separate selected roots, or siblings inside one selected group.
    for (Node *source : sources) {
        auto copy = source->clone();
        if (source->parent && source->parent->isLivePaint()) {
            if (source->isLivePaintFace()) { copy->livePaintFace.clear(); copy->livePaintOrder=0; }
            else if (source->livePaintSource>0) {
                int &number=liveSourceNumbers[source->parent];
                if (!number) for (const auto &c : source->parent->children) {
                    number=std::max(number,c->livePaintSource);
                    auto matches=QRegularExpression(QStringLiteral("[ce]([0-9]+)")).globalMatch(c->livePaintFace);
                    while (matches.hasNext()) number=std::max(number,matches.next().captured(1).toInt());
                }
                copy->livePaintSource=++number;
            }
        }
        std::vector<Node *> nodes{copy.get()}; copy->collect(nodes);
        for (Node *node : nodes) {
            const QString tag = svgTagFor(node->type);
            const QString fresh = m_doc->nextId(tag.isEmpty() ? QStringLiteral("el") : tag);
            if (!node->id.isEmpty()) ids.insert(node->id, fresh);
            node->id = fresh;
        }
        copies.push_back(std::move(copy));
    }
    // A clipping definition can refer to visible artwork inside the copied
    // group. Give that definition its own copy so later edits follow the new
    // mask rather than the original path.
    QMap<QString,ClipDef> clips=m_doc->clips;
    QMap<QString,QString> clipIds;
    for(const auto &copy:copies) {
        std::vector<Node *> nodes{copy.get()};copy->collect(nodes);
        for(Node *node:nodes)for(QString *ref:{&node->clipRef,&node->maskRef}) {
            if(clipIds.contains(*ref)){*ref=clipIds.value(*ref);continue;}
            const auto found=m_doc->clips.constFind(*ref);
            if(found==m_doc->clips.cend() || !found->content)continue;
            std::vector<Node *> parts{found->content.get()};found->content->collect(parts);
            const bool linked=std::any_of(parts.cbegin(),parts.cend(),[&](const Node *part){
                return part->type==NodeType::Use && part->href.startsWith(QLatin1Char('#')) && ids.contains(part->href.mid(1));
            });
            if(!linked)continue;
            ClipDef def=found->deepCopy();parts={def.content.get()};def.content->collect(parts);
            QMap<QString,QString> targets=ids;
            for(Node *part:parts)if(!part->id.isEmpty()) {
                const QString fresh=m_doc->nextId(QStringLiteral("clipPart"));targets.insert(part->id,fresh);part->id=fresh;
            }
            for(Node *part:parts)if(part->type==NodeType::Use && part->href.startsWith(QLatin1Char('#')) && targets.contains(part->href.mid(1)))
                part->href=QLatin1Char('#')+targets.value(part->href.mid(1));
            const QString fresh=m_doc->nextId(def.isMask ? QStringLiteral("mask") : QStringLiteral("clip"));
            clips.insert(fresh,def);clipIds.insert(*ref,fresh);*ref=fresh;
        }
    }
    for (const auto &copy : copies) {
        std::vector<Node *> nodes{copy.get()}; copy->collect(nodes);
        for (Node *node : nodes) {
            if (ids.contains(node->text.pathRef)) node->text.pathRef = ids.value(node->text.pathRef);
            if (ids.contains(node->text.linkPrev)) node->text.linkPrev = ids.value(node->text.linkPrev);
            if (ids.contains(node->text.linkNext)) node->text.linkNext = ids.value(node->text.linkNext);
            if (node->type == NodeType::Use && node->href.startsWith(QLatin1Char('#')) && ids.contains(node->href.mid(1)))
                node->href = QLatin1Char('#') + ids.value(node->href.mid(1));
        }
    }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Duplicate"));
    if(!clipIds.isEmpty())st->push(new SetClipsCommand(m_doc,clips,QStringLiteral("Duplicate")));
    QStringList newIds;
    for (size_t i = 0; i < sources.size(); ++i) {
        Node *n = sources[i];
        auto *cmd = new InsertNodeCommand(m_doc, n->parent->id, n->indexInParent() + 1, std::move(copies[i]), QStringLiteral("Duplicate"));
        newIds << cmd->nodeId();
        st->push(cmd);
    }
    st->endMacro();
    setSelection(newIds);
    if (additionalFrames == 1) setStatus(tr("Included one additional linked text frame in the copy."));
    else if (additionalFrames > 1) setStatus(tr("Included %1 additional linked text frames in the copy.").arg(additionalFrames));
}

void Backend::groupSelection() {
    CommandScope recording(this, QStringLiteral("groupSelection"), {});
    const auto sel = selectedNodes();
    if (sel.size() < 1) return;
    // Group lands where the top-most selected object was, in its parent.
    Node *top = sel.front();
    for (Node *n : sel) if (n->parent == top->parent && n->indexInParent() > top->indexInParent()) top = n;
    Node *parent = top->parent;
    auto g = std::make_unique<Node>(NodeType::Group);
    g->id = m_doc->nextId(QStringLiteral("g"));
    const QString gid = g->id;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Group"));
    st->push(new InsertNodeCommand(m_doc, parent->id, top->indexInParent() + 1, std::move(g), QStringLiteral("Group")));
    // Preserve document order inside the group.
    std::vector<Node *> ordered = sel;
    std::sort(ordered.begin(), ordered.end(), [](Node *a, Node *b) {
        std::vector<Node *> all; Node *r = a; while (r->parent) r = r->parent; r->collect(all);
        return std::find(all.begin(), all.end(), a) < std::find(all.begin(), all.end(), b);
    });
    for (Node *n : ordered) {
        // Keep world position when the parent differs.
        const QTransform world = n->worldTransform();
        st->push(new MoveNodeCommand(m_doc, n->id, gid, -1, QStringLiteral("Group")));
        Node *moved = m_doc->find(n->id);
        const QTransform parentWorld = moved->parent->worldTransform();
        NodeProps b = moved->props(), a = b; a.transform = world * parentWorld.inverted();
        if (a != b) st->push(new SetPropsCommand(m_doc, moved->id, b, a, QStringLiteral("Group")));
    }
    st->endMacro();
    setSelection({gid});
}

void Backend::ungroupSelection() {
    CommandScope recording(this, QStringLiteral("ungroupSelection"), {});
    for (Node *n : selectedNodes()) if (n->isLivePaint()) { setStatus(tr("Expand or Release the Live Paint group before ungrouping it")); return; }
    QStringList result;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Ungroup"));
    for (Node *g : selectedNodes()) {
        if (g->type != NodeType::Group) { result << g->id; continue; }
        const QString parentId = g->parent->id;
        int at = g->indexInParent();
        const QTransform gt = g->transform;
        QStringList childIds;
        for (const auto &c : g->children) childIds << c->id;
        for (const QString &cid : childIds) {
            Node *c = m_doc->find(cid);
            NodeProps b = c->props(), a = b; a.transform = b.transform * gt;
            if (a != b) st->push(new SetPropsCommand(m_doc, cid, b, a, QStringLiteral("Ungroup")));
            st->push(new MoveNodeCommand(m_doc, cid, parentId, ++at, QStringLiteral("Ungroup")));
            result << cid;
        }
        st->push(new RemoveNodeCommand(m_doc, g->id, QStringLiteral("Ungroup")));
    }
    st->endMacro();
    setSelection(result);
}

void Backend::arrange(const QString &op) {
    CommandScope recording(this, QStringLiteral("arrange"), {QVariant::fromValue(op)});
    UndoStack *st = m_doc->undoStack();
    const QString text = op == QLatin1String("front") ? QStringLiteral("Bring to Front") : op == QLatin1String("forward") ? QStringLiteral("Bring Forward") : op == QLatin1String("backward") ? QStringLiteral("Send Backward") : QStringLiteral("Send to Back");
    st->beginMacro(text);
    auto sel = selectedNodes();
    const bool up = op == QLatin1String("front") || op == QLatin1String("forward");
    std::sort(sel.begin(), sel.end(), [up](Node *a, Node *b) { return up ? a->indexInParent() > b->indexInParent() : a->indexInParent() < b->indexInParent(); });
    for (Node *n : sel) {
        const int i = n->indexInParent(), count = n->parent->childCount();
        int to = op == QLatin1String("front") ? count : op == QLatin1String("forward") ? std::min(count, i + 2) : op == QLatin1String("backward") ? std::max(0, i - 1) : 0;
        st->push(new MoveNodeCommand(m_doc, n->id, n->parent->id, to, text));
    }
    st->endMacro();
}

void Backend::align(const QString &edge, bool toArtboard) {
    CommandScope recording(this, QStringLiteral("align"), {QVariant::fromValue(edge), QVariant::fromValue(toArtboard)});
    auto sel = selectedNodes();
    if (sel.empty()) return;
    QRectF ref;
    if (toArtboard || sel.size() == 1) {
        const int ai = m_doc->artboardAt(selectionBounds().center());
        ref = ai >= 0 ? m_doc->artboards[ai].rect : m_doc->artboardsBounds();
    } else ref = selectionBounds();
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Align"));
    for (Node *n : sel) {
        const QRectF b = n->worldBounds();
        QPointF d;
        if (edge == QLatin1String("left")) d.setX(ref.left() - b.left());
        else if (edge == QLatin1String("hcenter")) d.setX(ref.center().x() - b.center().x());
        else if (edge == QLatin1String("right")) d.setX(ref.right() - b.right());
        else if (edge == QLatin1String("top")) d.setY(ref.top() - b.top());
        else if (edge == QLatin1String("vcenter")) d.setY(ref.center().y() - b.center().y());
        else if (edge == QLatin1String("bottom")) d.setY(ref.bottom() - b.bottom());
        if (d.isNull()) continue;
        const QTransform parentWorld = n->parent->worldTransform();
        NodeProps bf = n->props(), a = bf;
        a.transform = bf.transform * parentWorld * QTransform::fromTranslate(d.x(), d.y()) * parentWorld.inverted();
        st->push(new SetPropsCommand(m_doc, n->id, bf, a, QStringLiteral("Align")));
    }
    st->endMacro();
}

void Backend::distribute(const QString &axis) {
    CommandScope recording(this, QStringLiteral("distribute"), {QVariant::fromValue(axis)});
    auto sel = selectedNodes();
    if (sel.size() < 3) return;
    const bool h = axis == QLatin1String("h");
    std::sort(sel.begin(), sel.end(), [h](Node *a, Node *b) { return h ? a->worldBounds().center().x() < b->worldBounds().center().x() : a->worldBounds().center().y() < b->worldBounds().center().y(); });
    const qreal first = h ? sel.front()->worldBounds().center().x() : sel.front()->worldBounds().center().y();
    const qreal last = h ? sel.back()->worldBounds().center().x() : sel.back()->worldBounds().center().y();
    const qreal step = (last - first) / (sel.size() - 1);
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Distribute"));
    for (size_t i = 1; i + 1 < sel.size(); ++i) {
        Node *n = sel[i];
        const QPointF c = n->worldBounds().center();
        const QPointF d = h ? QPointF(first + step * i - c.x(), 0) : QPointF(0, first + step * i - c.y());
        const QTransform pw = n->parent->worldTransform();
        NodeProps b = n->props(), a = b;
        a.transform = b.transform * pw * QTransform::fromTranslate(d.x(), d.y()) * pw.inverted();
        st->push(new SetPropsCommand(m_doc, n->id, b, a, QStringLiteral("Distribute")));
    }
    st->endMacro();
}

namespace {
QString pathfinderLabel(const QString &op) {
    static const QMap<QString, QString> k = {{QStringLiteral("unite"), QStringLiteral("Unite")}, {QStringLiteral("minusFront"), QStringLiteral("Minus Front")}, {QStringLiteral("intersect"), QStringLiteral("Intersect")}, {QStringLiteral("exclude"), QStringLiteral("Exclude")},
                                             {QStringLiteral("divide"), QStringLiteral("Divide")}, {QStringLiteral("trim"), QStringLiteral("Trim")}, {QStringLiteral("merge"), QStringLiteral("Merge")}, {QStringLiteral("crop"), QStringLiteral("Crop")}, {QStringLiteral("outline"), QStringLiteral("Outline")}, {QStringLiteral("minusBack"), QStringLiteral("Minus Back")}};
    return k.value(op, QStringLiteral("Unite"));
}
bool realPiece(const QPainterPath &p) { return !p.isEmpty() && Geometry::area(p) > 0.05; }
}

// The selected shapes, back to front, that a pathfinder can work on.
static std::vector<Node *> pathfinderShapes(Backend *b, Document *doc) {
    std::vector<Node *> shapes;
    for (Node *n : b->selectedNodes()) if ((n->isShape() && n->type != NodeType::Text && n->type != NodeType::Image && n->type != NodeType::Use) || n->isCompound()) shapes.push_back(n);
    std::vector<Node *> all; doc->root()->collect(all);
    std::sort(shapes.begin(), shapes.end(), [&](Node *a, Node *c) { return std::find(all.begin(), all.end(), a) < std::find(all.begin(), all.end(), c); });
    return shapes;
}

QList<Backend::PathfinderPiece> Backend::pathfinderPieces(const QString &op, const std::vector<Node *> &shapes) const {
    QList<PathfinderPiece> out;
    if (shapes.size() < 2) return out;
    QList<QPainterPath> paths;
    for (Node *n : shapes) paths << n->worldPath();
    const Style &frontStyle = shapes.back()->style;
    if (op == QLatin1String("divide") || op == QLatin1String("outline")) {
        // Every distinct region, painted like the top-most shape that covers it;
        // Outline keeps only the edges, in that shape's fill colour.
        for (const Geometry::Region &r : Geometry::buildRegions(paths)) {
            if (!realPiece(r.path) || r.sources.isEmpty()) continue;
            PathfinderPiece p{r.path, shapes[size_t(r.sources.last())]->style};
            if (op == QLatin1String("outline")) {
                const QColor c = p.style.fill.kind == Paint::None ? p.style.stroke.paint.representative() : p.style.fill.representative();
                p.style.fill = Paint::none();
                p.style.stroke.paint = Paint::solid(c.isValid() ? c : QColor(Qt::black));
                p.style.stroke.width = std::max<qreal>(p.style.stroke.width, 1);
                p.style.extras.clear(); p.style.effects.clear();
            }
            out << p;
        }
    } else if (op == QLatin1String("trim") || op == QLatin1String("merge")) {
        // What each shape still shows once everything above it is taken away.
        for (size_t i = 0; i < shapes.size(); ++i) {
            QPainterPath visible = paths[int(i)];
            for (size_t j = i + 1; j < shapes.size() && !visible.isEmpty(); ++j) visible = Geometry::boolean(Geometry::BoolOp::MinusFront, visible, paths[int(j)]);
            if (realPiece(visible)) out << PathfinderPiece{visible, shapes[i]->style};
        }
        if (op == QLatin1String("merge")) {
            // Pieces painted the same fill become one.
            QList<PathfinderPiece> merged;
            for (const PathfinderPiece &p : out) {
                bool joined = false;
                for (PathfinderPiece &m : merged) if (m.style.fill == p.style.fill) { m.path = Geometry::boolean(Geometry::BoolOp::Unite, m.path, p.path); joined = true; break; }
                if (!joined) merged << p;
            }
            out = merged;
        }
    } else if (op == QLatin1String("crop")) {
        // The front shape is the cookie cutter for everything under it, then goes.
        for (size_t i = 0; i + 1 < shapes.size(); ++i) {
            const QPainterPath p = Geometry::boolean(Geometry::BoolOp::Intersect, paths[int(i)], paths.last());
            if (realPiece(p)) out << PathfinderPiece{p, shapes[i]->style};
        }
    } else if (op == QLatin1String("minusBack")) {
        QPainterPath acc = paths.last();
        for (int i = 0; i + 1 < paths.size() && !acc.isEmpty(); ++i) acc = Geometry::boolean(Geometry::BoolOp::MinusFront, acc, paths[i]);
        if (realPiece(acc)) out << PathfinderPiece{acc, frontStyle};
    } else {
        const Geometry::BoolOp bop = op == QLatin1String("minusFront") ? Geometry::BoolOp::MinusFront : op == QLatin1String("intersect") ? Geometry::BoolOp::Intersect : op == QLatin1String("exclude") ? Geometry::BoolOp::Exclude : Geometry::BoolOp::Unite;
        QPainterPath acc = paths.first();
        for (int i = 1; i < paths.size(); ++i) acc = Geometry::boolean(bop, acc, paths[i]);
        if (!acc.isEmpty()) out << PathfinderPiece{acc, frontStyle};
    }
    return out;
}

void Backend::pathfinder(const QString &op) {
    if (Scripting::running(this) && pathfinderShapes(this, m_doc).size() >= 2) { Scripting::nativeCall(this, "pathfinder", {{"op", op}}); return; }
    CommandScope recording(this, QStringLiteral("pathfinder"), {QVariant::fromValue(op)});
    clearPathfinderPreview();
    const std::vector<Node *> shapes = pathfinderShapes(this, m_doc);
    if (shapes.size() < 2) { setStatus(QStringLiteral("Pathfinder needs two or more shapes")); return; }
    const QList<PathfinderPiece> pieces = pathfinderPieces(op, shapes);
    if (pieces.isEmpty()) { setStatus(QStringLiteral("%1 leaves nothing — the shapes do not overlap that way").arg(pathfinderLabel(op))); return; }
    // The result takes the front-most object's place: one path, or a group
    // of pieces in back-to-front order.
    Node *front = shapes.back();
    const QTransform pw = front->parent->worldTransform();
    const QString text = pathfinderLabel(op);
    auto makePath = [&](const PathfinderPiece &pc) {
        auto r = std::make_unique<Node>(NodeType::Path);
        r->id = m_doc->nextId(QStringLiteral("path"));
        r->style = pc.style;
        r->path = PathData::fromPainterPath(pw.inverted().map(pc.path));
        return r;
    };
    std::unique_ptr<Node> result;
    if (pieces.size() == 1) result = makePath(pieces.first());
    else {
        result = std::make_unique<Node>(NodeType::Group);
        result->id = m_doc->nextId(QStringLiteral("g"));
        result->name = text;
        for (const PathfinderPiece &pc : pieces) result->appendChild(makePath(pc));
    }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(text);
    auto *ins = new InsertNodeCommand(m_doc, front->parent->id, front->indexInParent() + 1, std::move(result), text);
    const QString newId = ins->nodeId();
    st->push(ins);
    for (Node *n : shapes) st->push(new RemoveNodeCommand(m_doc, n->id, text));
    st->endMacro();
    setSelection({newId});
    setStatus(pieces.size() == 1 ? QStringLiteral("%1 — one path").arg(text) : QStringLiteral("%1 — %2 pieces in a group").arg(text).arg(pieces.size()));
}

void Backend::previewPathfinder(const QString &op) {
    const std::vector<Node *> shapes = pathfinderShapes(this, m_doc);
    QList<QPainterPath> next;
    if (shapes.size() >= 2) for (const PathfinderPiece &pc : pathfinderPieces(op, shapes)) next << pc.path;
    if (next.isEmpty() && m_pfPreview.isEmpty()) return;
    m_pfPreview = next;
    emit sceneChanged();
}
void Backend::clearPathfinderPreview() { stopNativePreview(); if (m_pfPreview.isEmpty()) return; m_pfPreview.clear(); emit sceneChanged(); }

void Backend::createOutlines(bool keepText) {
    CommandScope recording(this, QStringLiteral("createOutlines"), {QVariant::fromValue(keepText)});
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Create Outlines"));
    if (keepText) {
        // An editable copy of every selected text, hidden, right behind the outlines.
        for (Node *n : selectedNodes()) {
            if (n->type != NodeType::Text || !n->parent) continue;
            auto copy = n->clone();
            copy->id = m_doc->nextId(QStringLiteral("text"));
            copy->visible = false;
            copy->name = n->displayName() + QStringLiteral(" (text)");
            copy->text.linkNext.clear(); copy->text.linkPrev.clear();
            st->push(new InsertNodeCommand(m_doc, n->parent->id, n->indexInParent(), std::move(copy), QStringLiteral("Create Outlines")));
        }
    }
    convertToPath();
    st->endMacro();
}

void Backend::convertToPath() {
    CommandScope recording(this, QStringLiteral("convertToPath"), {});
    // An instance expands to its artwork first (Illustrator's Expand); both
    // steps are one undo.
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Convert to Path"));
    if (selectionIsSymbol()) breakSymbolLink();
    // Text whose runs carry their own fills becomes a group with one path per colour.
    QStringList replaced;
    for (Node *n : selectedNodes()) {
        if (n->type != NodeType::Text || !n->parent || !n->text.hasRuns()) continue;
        const TextLayoutResult lay = n->textLayout();
        bool coloured = false;
        for (const TextPiece &tp : lay.pieces) if (tp.color.isValid()) coloured = true;
        if (!coloured) continue;
        QMap<QString, QPainterPath> byColour; QStringList order;
        for (const TextPiece &tp : lay.pieces) {
            const QString key = tp.color.isValid() ? tp.color.name(QColor::HexArgb) : QString();
            if (!byColour.contains(key)) order << key;
            byColour[key].addPath(tp.path);
        }
        auto group = std::make_unique<Node>(NodeType::Group);
        group->name = n->name.isEmpty() ? QStringLiteral("Text") : n->name;
        group->transform = n->transform; group->visible = n->visible; group->locked = n->locked;
        for (const QString &key : order) {
            auto piece = std::make_unique<Node>(NodeType::Path);
            piece->id = m_doc->nextId(QStringLiteral("path"));
            piece->style = n->style;
            if (!key.isEmpty()) { piece->style.fill = Paint::solid(QColor(key)); }
            piece->path = PathData::fromPainterPath(byColour.value(key));
            piece->name = nodeTypeName(NodeType::Path);
            group->appendChild(std::move(piece));
        }
        replaced << n->id;
        st->push(new ReplaceNodeCommand(m_doc, n->id, std::move(group), QStringLiteral("Convert to Path")));
    }
    forEachSelectedShape([&](Node *n) {
        if (n->type == NodeType::Path || n->type == NodeType::Image || replaced.contains(n->id)) return;
        n->path = PathData::fromPainterPath(n->localPath());
        if (n->type == NodeType::Text) { n->text = TextData(); n->innerXml.clear(); n->extraAttrs.remove(QStringLiteral("__textsig")); }
        if (n->name.isEmpty()) n->name = nodeTypeName(n->type);
        n->type = NodeType::Path;
    }, QStringLiteral("Convert to Path"));
    st->endMacro();
}

void Backend::distortSelection(const QPolygonF &from, const QPolygonF &to, const QString &text) {
    if (from.size() != 4 || to.size() != 4 || m_selection.isEmpty() || from == to) return;
    QTransform proj;
    if (!QTransform::quadToQuad(from, to, proj)) return;
    // The affine map through the top-left, top-right and bottom-left corners.
    QTransform affine;
    {
        const QPointF u = from[1] - from[0], v = from[3] - from[0], u2 = to[1] - to[0], v2 = to[3] - to[0];
        const QTransform a(u.x(), u.y(), v.x(), v.y(), from[0].x(), from[0].y());
        const QTransform b(u2.x(), u2.y(), v2.x(), v2.y(), to[0].x(), to[0].y());
        affine = a.inverted() * b;
    }
    std::vector<Node *> targets;
    for (Node *n : selectedNodes()) {
        if (n->isShape()) targets.push_back(n);
        else { std::vector<Node *> all; n->collect(all); for (Node *c : all) if (c->isShape()) targets.push_back(c); }
    }
    if (targets.empty()) return;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(text);
    for (Node *n : targets) {
        const NodeProps before = n->props();
        const QTransform pw = n->parent ? n->parent->worldTransform() : QTransform();
        const bool reshape = n->type == NodeType::Path || n->type == NodeType::Rect || n->type == NodeType::Ellipse || n->type == NodeType::Line;
        if (reshape) {
            // Geometry goes to document space, through the map, and back into the parent's space; the node's own transform is baked.
            PathData pd = n->type == NodeType::Path ? n->path : PathData::fromPainterPath(n->localPath());
            pd.transform(n->worldTransform());
            pd.transform(proj);
            pd.transform(pw.inverted());
            const qreal s = std::sqrt(std::abs(n->transform.determinant()));
            if (n->type != NodeType::Path && n->name.isEmpty()) n->name = nodeTypeName(n->type);
            n->path = pd;
            n->type = NodeType::Path;
            n->transform = QTransform();
            if (s > 1e-6 && std::abs(s - 1) > 1e-6) n->style.stroke.width *= s;   // the stroke keeps its painted weight
        } else {
            n->transform = before.transform * pw * affine * pw.inverted();
        }
        const NodeProps after = n->props();
        n->setProps(before);
        st->push(new SetPropsCommand(m_doc, n->id, before, after, text));
    }
    st->endMacro();
}

bool Backend::selectionIsCompound() const { const auto s = selectedNodes(); return s.size() == 1 && s.front()->isCompound(); }
QString Backend::selectionCompoundOp() const { const auto s = selectedNodes(); return s.size() == 1 ? s.front()->compound : QString(); }

void Backend::makeCompound(const QString &op) {
    CommandScope recording(this, QStringLiteral("makeCompound"), {QVariant::fromValue(op)});
    clearPathfinderPreview();
    const std::vector<Node *> shapes = pathfinderShapes(this, m_doc);
    if (shapes.size() < 2) { setStatus(QStringLiteral("A compound shape needs two or more shapes")); return; }
    const Style style = shapes.back()->style;        // the front-most object's look, as Illustrator does
    QStringList ids; for (Node *n : shapes) ids << n->id;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Make Compound Shape"));
    setSelection(ids);
    groupSelection();
    Node *g = m_selection.size() == 1 ? m_doc->find(m_selection.first()) : nullptr;
    if (g && g->type == NodeType::Group) {
        NodeProps before = g->props(), after = before;
        after.compound = op == QLatin1String("minusFront") || op == QLatin1String("intersect") || op == QLatin1String("exclude") ? op : QStringLiteral("unite");
        after.style = style;
        after.name = QStringLiteral("Compound Shape");
        st->push(new SetPropsCommand(m_doc, g->id, before, after, QStringLiteral("Make Compound Shape")));
    }
    st->endMacro();
    setStatus(QStringLiteral("Compound shape: the parts stay editable (Direct Selection); Expand bakes it, Release gives the parts back"));
}

void Backend::setCompoundOp(const QString &op) {
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Compound Mode"));
    for (Node *g : selectedNodes()) {
        if (!g->isCompound() || g->compound == op) continue;
        NodeProps before = g->props(), after = before; after.compound = op;
        st->push(new SetPropsCommand(m_doc, g->id, before, after, QStringLiteral("Compound Mode")));
    }
    st->endMacro();
}

void Backend::releaseCompound() {
    CommandScope recording(this, QStringLiteral("releaseCompound"), {});
    QStringList groups;
    for (Node *g : selectedNodes()) if (g->isCompound()) groups << g->id;
    if (groups.isEmpty()) return;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Release Compound Shape"));
    for (const QString &id : groups) {
        Node *g = m_doc->find(id);
        NodeProps before = g->props(), after = before; after.compound.clear(); after.style = Style(); after.name.clear();
        st->push(new SetPropsCommand(m_doc, id, before, after, QStringLiteral("Release Compound Shape")));
    }
    setSelection(groups);
    ungroupSelection();
    st->endMacro();
}

void Backend::expandCompound() {
    CommandScope recording(this, QStringLiteral("expandCompound"), {});
    QStringList groups;
    for (Node *g : selectedNodes()) if (g->isCompound()) groups << g->id;
    if (groups.isEmpty()) return;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Expand Compound Shape"));
    QStringList result;
    for (const QString &id : groups) {
        Node *g = m_doc->find(id);
        auto r = std::make_unique<Node>(NodeType::Path);
        r->id = m_doc->nextId(QStringLiteral("path"));
        r->name = g->name == QLatin1String("Compound Shape") ? QString() : g->name;
        r->style = g->style;
        r->transform = g->transform;
        r->clipRef = g->clipRef; r->maskRef = g->maskRef;
        r->path = PathData::fromPainterPath(g->compoundPath());
        auto *ins = new InsertNodeCommand(m_doc, g->parent->id, g->indexInParent() + 1, std::move(r), QStringLiteral("Expand Compound Shape"));
        result << ins->nodeId();
        st->push(ins);
        st->push(new RemoveNodeCommand(m_doc, id, QStringLiteral("Expand Compound Shape")));
    }
    st->endMacro();
    setSelection(result);
}

void Backend::reversePath() {
    CommandScope recording(this, QStringLiteral("reversePath"), {}); forEachSelectedShape([](Node *n) { if (n->type == NodeType::Path) n->path.reverse(); }, QStringLiteral("Reverse Path")); }

void Backend::flip(const QString &axis) {
    CommandScope recording(this, QStringLiteral("flip"), {QVariant::fromValue(axis)});
    const QRectF b = selectionBounds();
    if (b.isNull()) return;
    QTransform d = QTransform::fromTranslate(-b.center().x(), -b.center().y()) * (axis == QLatin1String("h") ? QTransform::fromScale(-1, 1) : QTransform::fromScale(1, -1)) * QTransform::fromTranslate(b.center().x(), b.center().y());
    beginEdit(); setEditTransform(d); endEdit(axis == QLatin1String("h") ? QStringLiteral("Flip Horizontal") : QStringLiteral("Flip Vertical"));
}

void Backend::rotateSelection(qreal deg) {
    CommandScope recording(this, QStringLiteral("rotateSelection"), {QVariant::fromValue(deg)});
    if (!std::isfinite(deg)) return;
    const QRectF b = selectionBounds();
    if (b.isNull()) return;
    QTransform d; d.translate(b.center().x(), b.center().y()); d.rotate(deg); d.translate(-b.center().x(), -b.center().y());
    beginEdit(); setEditTransform(d); endEdit(QStringLiteral("Rotate"));
}

namespace {
// Only independent, reference-free selections can translate without changing
// dependent geometry or inspector properties.
bool independentTranslation(const std::vector<Node *> &selected) {
    // Selected objects usually share a few ancestors: visit each ancestor once
    // and test the selection against those, not a set of every selected node.
    QSet<const Node *> ancestors;
    QHash<const Node *, QTransform> parentWorld;
    std::vector<const Node *> subtree;
    for (const auto *node : selected) {
        auto world = parentWorld.constFind(node->parent);
        if (world == parentWorld.cend()) {
            for (auto *parent = node->parent; parent && !ancestors.contains(parent); parent = parent->parent) {
                if (!parent->clipRef.isEmpty() || !parent->maskRef.isEmpty()) return false;
                ancestors.insert(parent);
            }
            world = parentWorld.insert(node->parent, node->parent ? node->parent->worldTransform() : QTransform());
        }
        if (!(node->transform * world.value()).isInvertible()) return false;
        subtree.clear(); subtree.push_back(node);
        for (size_t i = 0; i < subtree.size(); ++i) {
            const auto *part = subtree[i];
            if (!part->clipRef.isEmpty() || !part->maskRef.isEmpty() || !part->text.pathRef.isEmpty()
                || part->type == NodeType::Use || part->isLivePaint()) return false;
            for (const auto &child : part->children) subtree.push_back(child.get());
        }
    }
    for (const auto *node : selected) if (ancestors.contains(node)) return false;
    return true;
}
}

void Backend::nudge(qreal dx, qreal dy) {
    CommandScope recording(this, QStringLiteral("nudge"), {QVariant::fromValue(dx), QVariant::fromValue(dy)});
    if (m_selection.isEmpty() || !allFinite({dx, dy})) return;
    const auto delta = QTransform::fromTranslate(dx, dy);
    const auto selected = selectedNodes();
    if (!m_editing && !m_doc->isolating() && independentTranslation(selected)) {
        // A discrete move never changes styles or paths. Build the transform
        // undo record directly, without snapshotting and restoring NodeProps.
        QList<SetTransformsCommand::Change> changes;
        changes.reserve(selected.size());
        std::vector<Node *> changed;
        changed.reserve(selected.size());
        QHash<const Node *, QTransform> localDeltas;
        for (auto *node : selected) {
            auto it = localDeltas.constFind(node->parent);
            if (it == localDeltas.cend()) {
                const auto parent = node->parent ? node->parent->worldTransform() : QTransform();
                it = localDeltas.insert(node->parent, parent * delta * parent.inverted());
            }
            const auto after = node->transform * it.value();
            // Validate every result before the command changes any node.
            if (!finiteTransform(after)) return;
            if (after != node->transform) { changes.append({node->id, node->transform, after}); changed.push_back(node); }
        }
        if (changes.isEmpty()) return;
        auto &session = activeSession();
        session.lastTransform = delta;
        session.hasLastTransform = true; session.lastTransformCopy = false;
        m_doc->undoStack()->push(new SetTransformsCommand(m_doc, std::move(changes), QStringLiteral("Move"), true, QPointF(dx, dy), std::move(changed)));
        return;
    }
    beginEdit(); setEditTransform(delta); endEdit(QStringLiteral("Move"));
}

void Backend::setSelectionBounds(qreal x, qreal y, qreal w, qreal h, bool keepRatio) {
    CommandScope recording(this, QStringLiteral("setSelectionBounds"), {QVariant::fromValue(x), QVariant::fromValue(y), QVariant::fromValue(w), QVariant::fromValue(h), QVariant::fromValue(keepRatio)});
    if (!allFinite({x, y, w, h})) return;
    const QRectF b = selectionBounds();
    if (b.isNull()) return;
    if (w <= 0) w = b.width();
    if (h <= 0) h = b.height();
    if (keepRatio && b.width() > 0 && b.height() > 0) { if (w != b.width()) h = w * b.height() / b.width(); else if (h != b.height()) w = h * b.width() / b.height(); }
    QTransform d = QTransform::fromTranslate(-b.x(), -b.y()) * QTransform::fromScale(b.width() > 0 ? w / b.width() : 1, b.height() > 0 ? h / b.height() : 1) * QTransform::fromTranslate(x, y);
    beginEdit(); setEditTransform(d); endEdit(QStringLiteral("Transform"));
}

void Backend::setSelectionName(const QString &name) {
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Rename"));
    for (Node *n : selectedNodes()) setNodeName(n->id, name);
    st->endMacro();
}

void Backend::setNodeVisible(const QString &id, bool v) {
    Node *n = m_doc->find(id); if (!n || n->visible == v) return;
    NodeProps b = n->props(), a = b; a.visible = v;
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, id, b, a, v ? QStringLiteral("Show") : QStringLiteral("Hide")));
    if (!v) dropFromSelection(n);
}
// Hiding or locking a layer or group also lets go of what is selected inside it.
void Backend::dropFromSelection(const Node *n) {
    QStringList s = m_selection;
    s.erase(std::remove_if(s.begin(), s.end(), [&](const QString &id) { const Node *x = m_doc->find(id); return x && (x == n || n->isAncestorOf(x)); }), s.end());
    if (s != m_selection) setSelection(s);
}
void Backend::setNodeLocked(const QString &id, bool l) {
    Node *n = m_doc->find(id); if (!n || n->locked == l) return;
    NodeProps b = n->props(), a = b; a.locked = l;
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, id, b, a, l ? QStringLiteral("Lock") : QStringLiteral("Unlock")));
    if (l) dropFromSelection(n);
}
void Backend::setNodeName(const QString &id, const QString &name) {
    Node *n = m_doc->find(id); if (!n || n->name == name) return;
    NodeProps b = n->props(), a = b; a.name = name;
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, id, b, a, QStringLiteral("Rename")));
}

bool Backend::moveNode(const QString &id, const QString &targetId, const QString &where) {
    auto refuse = [this](const QString &why) { setStatus(why); return false; };
    Node *n = m_doc->find(id); Node *t = m_doc->find(targetId);
    if (!n || !t || n == m_doc->root() || t == m_doc->root()) return refuse(tr("Object not found."));
    if (where != QLatin1String("before") && where != QLatin1String("after") && where != QLatin1String("into")) return refuse(tr("Move an object before, after or into another."));
    if (n == t || n->isAncestorOf(t)) return refuse(tr("An object cannot move into or beside itself."));
    // A layer lives at the top level or inside another layer (a sublayer),
    // never inside a group.
    const bool into = where == QLatin1String("into") && t->isContainer();
    const Node *home = into ? t : t->parent;
    if (n->type == NodeType::Layer && home != m_doc->root() && home->type != NodeType::Layer) return refuse(tr("Layers go at the top level or inside another layer, not inside a group."));
    if (n->type != NodeType::Layer && home == m_doc->root()) return refuse(tr("Objects stay inside layers: move it into a layer, or before or after an object."));
    const QTransform world = n->worldTransform();
    QString parentId; int index;
    if (into) { parentId = t->id; index = 0; }
    else { parentId = t->parent->id; index = t->indexInParent() + (where == QLatin1String("after") ? 1 : 0); }
    // Objects panel lists front-most first, so "before" in the panel means above = higher index.
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Reorder"));
    st->push(new MoveNodeCommand(m_doc, id, parentId, index, QStringLiteral("Reorder")));
    Node *moved = m_doc->find(id);
    if (moved && moved->parent) {
        const QTransform pw = moved->parent->worldTransform();
        NodeProps b = moved->props(), a = b; a.transform = world * pw.inverted();
        if (a != b) st->push(new SetPropsCommand(m_doc, id, b, a, QStringLiteral("Reorder")));
    }
    st->endMacro();
    return true;
}

void Backend::lockSelection() {
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Lock"));
    for (const QString &id : QStringList(m_selection)) setNodeLocked(id, true);
    st->endMacro();
}
void Backend::hideSelection() {
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Hide"));
    for (const QString &id : QStringList(m_selection)) setNodeVisible(id, false);
    st->endMacro();
}
void Backend::unlockAll() {
    std::vector<Node *> all; m_doc->root()->collect(all);
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Unlock All"));
    QStringList ids;
    for (Node *n : all) if (n->locked && n->type != NodeType::Layer) { setNodeLocked(n->id, false); ids << n->id; }
    st->endMacro();
    if (!ids.isEmpty()) setSelection(ids);
}
void Backend::showAll() {
    std::vector<Node *> all; m_doc->root()->collect(all);
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Show All"));
    QStringList ids;
    for (Node *n : all) if (!n->visible) { setNodeVisible(n->id, true); if (n->type != NodeType::Layer) ids << n->id; }
    st->endMacro();
    if (!ids.isEmpty()) setSelection(ids);
}

QString Backend::addLayer() {
    auto l = std::make_unique<Node>(NodeType::Layer);
    l->id = m_doc->nextId(QStringLiteral("layer"));
    int n = 0; for (const auto &c : m_doc->root()->children) if (c->type == NodeType::Layer) ++n;
    l->name = QStringLiteral("Layer %1").arg(n + 1);
    const QString id = l->id;
    m_doc->undoStack()->push(new InsertNodeCommand(m_doc, m_doc->root()->id, -1, std::move(l), QStringLiteral("New Layer")));
    setActiveLayer(id);
    return id;
}

// A sublayer goes on top inside the named layer, else the layer holding the
// selection, else the active layer; it becomes the active layer.
QString Backend::addSublayer(const QString &parentId) {
    Node *parent = parentId.isEmpty() ? nullptr : m_doc->find(parentId);
    if (!parentId.isEmpty() && (!parent || parent->type != NodeType::Layer)) { setStatus(tr("A sublayer goes inside a layer.")); return {}; }
    if (!parent) for (Node *s : selectedNodes()) { for (Node *p = s->parent; p && p != m_doc->root(); p = p->parent) if (p->type == NodeType::Layer) { parent = p; break; } if (parent) break; }
    if (!parent) parent = m_doc->activeLayer();
    if (!parent) return {};
    auto l = std::make_unique<Node>(NodeType::Layer);
    l->id = m_doc->nextId(QStringLiteral("layer"));
    int n = 0; for (const auto &c : parent->children) if (c->type == NodeType::Layer) ++n;
    l->name = tr("Sublayer %1").arg(n + 1);
    const QString id = l->id;
    m_doc->undoStack()->push(new InsertNodeCommand(m_doc, parent->id, -1, std::move(l), tr("New Sublayer")));
    setActiveLayer(id);
    return id;
}

bool Backend::deleteLayer(const QString &id) {
    Node *n = m_doc->find(id);
    if (!n || n->type != NodeType::Layer) { setStatus(tr("No such layer.")); return false; }
    // Only the top level must keep a layer; a sublayer can always go.
    int layers = 0; for (const auto &c : m_doc->root()->children) if (c->type == NodeType::Layer) ++layers;
    if (n->parent == m_doc->root() && layers <= 1) { setStatus(QStringLiteral("A document keeps at least one layer")); return false; }
    const QString parentLayer = n->parent && n->parent->type == NodeType::Layer ? n->parent->id : QString();
    const Node *active = m_doc->find(m_doc->activeLayerId);
    const bool losesActive = active && (active == n || n->isAncestorOf(active));
    dropFromSelection(n);   // selected objects inside the layer go with it
    m_doc->undoStack()->push(new RemoveNodeCommand(m_doc, id, QStringLiteral("Delete Layer")));
    if (losesActive) { m_doc->activeLayerId = parentLayer; m_doc->activeLayer(); }
    emit structureChanged();
    return true;
}

// ── clipping and opacity masks ──────────────────────────────────────────

// Painted clipping groups keep one visible mask beside clipped content.
// Fill-only native masks precede the content; stroke-only masks follow it.
// The SVG clip uses that same editable path in either order.
static Node *linkedClipArtwork(Document *doc, Node *n, Node **linkedContent=nullptr) {
    if(!n)return nullptr;
    Node *content=n;
    if(content->clipRef.isEmpty()) {
        if(!n->isContainer() || n->children.size()!=2)return nullptr;
        const bool first=!n->children.front()->clipRef.isEmpty(),last=!n->children.back()->clipRef.isEmpty();
        if(first==last)return nullptr;
        content=(first ? n->children.front() : n->children.back()).get();
    }
    const ClipDef *def=doc->clipFor(content,false);
    if(!def || def->objectBounds || !def->content || !def->content->transform.isIdentity()
        || !content->transform.isIdentity() || def->content->children.size()!=1)return nullptr;
    const Node *use=def->content->children.front().get(),*target=doc->useTarget(use);
    if(!target || target->type!=NodeType::Path || target->parent!=content->parent
        || !use->transform.isIdentity() || !use->rect.topLeft().isNull())return nullptr;
    if(target==content || (n!=content && target->parent!=n))return nullptr;
    if(linkedContent)*linkedContent=content;
    return doc->find(target->id);
}

bool Backend::selectionClipped() const {
    for (Node *n : selectedNodes()) if (m_doc->clipFor(n, false) || linkedClipArtwork(m_doc,n)) return true;
    return false;
}

bool Backend::selectionMasked() const {
    for (Node *n : selectedNodes()) if (m_doc->clipFor(n, true)) return true;
    return false;
}

bool Backend::canMakeClip() const { return selectedNodes().size() >= 2; }

// The top-most selected object becomes the clip/mask; everything else below
// it becomes the clipped content, grouped when there is more than one.
void Backend::makeClip(bool mask) {
    auto sel = selectedNodes();
    if (sel.size() < 2) {
        setStatus(QStringLiteral("Select the shape to use as the %1 and the objects below it").arg(mask ? QStringLiteral("mask") : QStringLiteral("clip")));
        return;
    }
    // Document order: the last one in a preorder walk is front-most.
    std::vector<Node *> all;
    m_doc->root()->collect(all);
    auto order = [&](const Node *n) { return int(std::find(all.begin(), all.end(), n) - all.begin()); };
    std::sort(sel.begin(), sel.end(), [&](Node *a, Node *b) { return order(a) < order(b); });
    Node *shape = sel.back();
    if (shape->effectivelyLocked()) { setStatus(QStringLiteral("The top object is locked")); return; }
    std::vector<Node *> content(sel.begin(), sel.end() - 1);

    // The clip content is stored in the user space the clipped node
    // establishes, so bake the shape's world transform in now and take the
    // target's own transform back out once we know it.
    auto clipNode = shape->clone();
    clipNode->transform = shape->worldTransform();
    const QString shapeId = shape->id;
    QStringList contentIds;
    for (Node *n : content) contentIds << n->id;

    UndoStack *st = m_doc->undoStack();
    const QString label = mask ? QStringLiteral("Make Opacity Mask") : QStringLiteral("Make Clipping Mask");
    st->beginMacro(label);
    st->push(new RemoveNodeCommand(m_doc, shapeId, label));
    QString targetId;
    if (contentIds.size() == 1) {
        targetId = contentIds.first();
    } else {
        setSelection(contentIds);
        groupSelection();                      // pushes its own commands into the macro
        targetId = m_selection.isEmpty() ? QString() : m_selection.first();
    }
    Node *target = targetId.isEmpty() ? nullptr : m_doc->find(targetId);
    if (!target) { st->endMacro(); st->undo(); setStatus(QStringLiteral("Could not build the clip group")); return; }

    ClipDef def;
    def.isMask = mask;
    auto holder = std::make_unique<Node>(NodeType::Group);
    clipNode->transform = clipNode->transform * target->worldTransform().inverted();
    holder->appendChild(std::move(clipNode));
    def.content = std::shared_ptr<Node>(holder.release());

    QMap<QString, ClipDef> clips = m_doc->clips;
    const QString defId = m_doc->nextId(mask ? QStringLiteral("mask") : QStringLiteral("clip"));
    clips.insert(defId, def);
    st->push(new SetClipsCommand(m_doc, clips, label));

    NodeProps before = target->props(), after = before;
    (mask ? after.maskRef : after.clipRef) = defId;
    st->push(new SetPropsCommand(m_doc, targetId, before, after, label));
    st->endMacro();
    setSelection({targetId});
    setStatus(mask ? QStringLiteral("Opacity mask applied") : QStringLiteral("Clipping mask applied"));
}

// Put the clip/mask shapes back into the drawing above the object they were
// clipping, and drop the definition once nothing references it.
void Backend::releaseClip(bool mask) {
    const auto sel = selectedNodes();
    UndoStack *st = m_doc->undoStack();
    const QString label = mask ? QStringLiteral("Release Opacity Mask") : QStringLiteral("Release Clipping Mask");
    QStringList released;
    QMap<QString, ClipDef> clips = m_doc->clips;
    bool started = false;
    for (Node *n : sel) {
        Node *content=nullptr;
        Node *linked=mask ? nullptr : linkedClipArtwork(m_doc,n,&content);
        if(linked)n=content;
        const ClipDef *def = m_doc->clipFor(n, mask);
        if (!def || !n->parent) continue;
        if (!started) { st->beginMacro(label); started = true; }
        const QString nodeId = n->id, parentId = n->parent->id;
        const QString ref = mask ? n->maskRef : n->clipRef;
        // Content space → the parent's space, so the shapes stay put.
        const QTransform toParent = n->transform;
        int at = n->indexInParent();
        NodeProps before = n->props(), after = before;
        (mask ? after.maskRef : after.clipRef).clear();
        st->push(new SetPropsCommand(m_doc, nodeId, before, after, label));
        if(linked) {
            if(linked->parent->extraAttrs.contains(QStringLiteral("omavector:ai-clip-order"))) {
                NodeProps oldGroup=linked->parent->props(),newGroup=oldGroup;
                newGroup.extraAttrs.remove(QStringLiteral("omavector:ai-clip-order"));
                st->push(new SetPropsCommand(m_doc,linked->parent->id,oldGroup,newGroup,label));
            }
            released<<linked->id;
        }
        else for (const auto &c : def->content->children) {
            auto copy = c->clone();
            copy->transform = QTransform(copy->transform) * def->content->transform * toParent;
            copy->id = m_doc->nextId(svgTagFor(copy->type).isEmpty() ? QStringLiteral("el") : svgTagFor(copy->type));
            std::vector<Node *> sub; copy->collect(sub);
            for (Node *g : sub) g->id = m_doc->nextId(svgTagFor(g->type).isEmpty() ? QStringLiteral("el") : svgTagFor(g->type));
            auto *cmd = new InsertNodeCommand(m_doc, parentId, ++at, std::move(copy), label);
            released << cmd->nodeId();
            st->push(cmd);
        }
        clips.remove(ref);
    }
    if (!started) { setStatus(mask ? QStringLiteral("Nothing with an opacity mask is selected") : QStringLiteral("Nothing with a clipping mask is selected")); return; }
    // Keep any def another object still points at.
    for (auto it = m_doc->clips.cbegin(); it != m_doc->clips.cend(); ++it)
        if (!clips.contains(it.key()) && m_doc->referencedClipIds().contains(it.key())) clips.insert(it.key(), it.value());
    st->push(new SetClipsCommand(m_doc, clips, label));
    st->endMacro();
    if (!released.isEmpty()) setSelection(released);
    setStatus(mask ? QStringLiteral("Opacity mask released") : QStringLiteral("Clipping mask released"));
}

// ── patterns ────────────────────────────────────────────────────────────

QStringList Backend::patternPresets() {
    return {QStringLiteral("stripes"), QStringLiteral("stripes-diagonal"), QStringLiteral("dots"),
            QStringLiteral("grid"), QStringLiteral("hatch"), QStringLiteral("checks"),
            QStringLiteral("crosses"), QStringLiteral("waves")};
}

// Presets are ordinary pattern definitions in user space, so applying one
// writes plain SVG that any renderer understands.
PatternDef Backend::presetPattern(const QString &preset) {
    PatternDef d;
    d.objectBounds = false;
    d.tile = QRectF(0, 0, 16, 16);
    auto holder = std::make_unique<Node>(NodeType::Group);
    const QColor ink(0x0B, 0x0E, 0x13);
    auto rect = [&](qreal x, qreal y, qreal w, qreal h) {
        auto n = std::make_unique<Node>(NodeType::Rect);
        n->rect = QRectF(x, y, w, h);
        n->style.fill = Paint::solid(ink);
        n->style.stroke.paint = Paint::none();
        return n;
    };
    auto stroke = [&](const QString &d2, qreal width) {
        auto n = std::make_unique<Node>(NodeType::Path);
        n->path = PathData::parse(d2);
        n->style.fill = Paint::none();
        n->style.stroke.paint = Paint::solid(ink);
        n->style.stroke.width = width;
        return n;
    };
    if (preset == QLatin1String("stripes")) {
        holder->appendChild(rect(0, 0, 8, 16));
    } else if (preset == QLatin1String("stripes-diagonal")) {
        d.patternTransform = QTransform().rotate(45);
        holder->appendChild(rect(0, 0, 8, 16));
    } else if (preset == QLatin1String("dots")) {
        auto c = std::make_unique<Node>(NodeType::Ellipse);
        c->rect = QRectF(4, 4, 8, 8);
        c->style.fill = Paint::solid(ink);
        c->style.stroke.paint = Paint::none();
        holder->appendChild(std::move(c));
    } else if (preset == QLatin1String("grid")) {
        holder->appendChild(stroke(QStringLiteral("M0 0 L16 0 M0 0 L0 16"), 1.5));
    } else if (preset == QLatin1String("hatch")) {
        holder->appendChild(stroke(QStringLiteral("M0 16 L16 0 M-4 4 L4 -4 M12 20 L20 12"), 1.5));
    } else if (preset == QLatin1String("checks")) {
        holder->appendChild(rect(0, 0, 8, 8));
        holder->appendChild(rect(8, 8, 8, 8));
    } else if (preset == QLatin1String("crosses")) {
        holder->appendChild(stroke(QStringLiteral("M8 4 L8 12 M4 8 L12 8"), 1.5));
    } else {
        d.tile = QRectF(0, 0, 24, 12);
        holder->appendChild(stroke(QStringLiteral("M0 6 C4 0 8 12 12 6 C16 0 20 12 24 6"), 1.5));
    }
    d.content = std::shared_ptr<Node>(holder.release());
    return d;
}

void Backend::resetPatternTransform(const QString &target) {
    mutatePaint(target, [](Paint &p) { if (p.isPattern()) p.patternTransform = QTransform(); }, QStringLiteral("Reset Pattern"));
}

void Backend::applyPattern(const QString &target, const QString &id) {
    if (!m_doc->patterns.contains(id)) return;
    mutatePaint(target, [&](Paint &p) {
        const qreal op = p.kind == Paint::None ? 1.0 : p.opacity;
        p = Paint();
        p.kind = Paint::Pattern;
        p.ref = id;
        p.opacity = op;
    }, QStringLiteral("Apply Pattern"));
}

void Backend::applyPatternPreset(const QString &target, const QString &preset) {
    // Reuse an identical preset already in the document rather than piling
    // up copies of the same tile.
    QString id;
    for (auto it = m_doc->patterns.cbegin(); it != m_doc->patterns.cend(); ++it)
        if (it->extraAttrs.value(QStringLiteral("omavector:preset")) == preset) { id = it.key(); break; }
    if (id.isEmpty()) {
        PatternDef d = presetPattern(preset);
        d.extraAttrs.insert(QStringLiteral("omavector:preset"), preset);
        id = m_doc->nextId(QStringLiteral("pattern"));
        // Patterns are document state like clips: the map is snapshotted.
        QMap<QString, PatternDef> next = m_doc->patterns;
        next.insert(id, d);
        m_doc->undoStack()->beginMacro(QStringLiteral("Pattern"));
        m_doc->undoStack()->push(new SetPatternsCommand(m_doc, next, QStringLiteral("Pattern")));
        applyPattern(target, id);
        m_doc->undoStack()->endMacro();
        return;
    }
    applyPattern(target, id);
}


// ── symbols ─────────────────────────────────────────────────

QVariantList Backend::documentSymbols() const {
    QVariantList out;
    for (auto it = m_doc->symbols.cbegin(); it != m_doc->symbols.cend(); ++it) {
        const QRectF b = it->bounds();
        out << QVariantMap{{QStringLiteral("id"), it.key()}, {QStringLiteral("name"), it->name().isEmpty() ? it.key() : it->name()},
                           {QStringLiteral("instances"), m_doc->symbolInstanceCount(it.key())},
                           {QStringLiteral("width"), b.width()}, {QStringLiteral("height"), b.height()}};
    }
    return out;
}

QString Backend::symbolName(const QString &id) const { const SymbolDef *d = m_doc->symbolFor(id); return d ? (d->name().isEmpty() ? id : d->name()) : QString(); }
QRectF Backend::symbolBounds(const QString &id) const { const SymbolDef *d = m_doc->symbolFor(id); return d ? d->bounds() : QRectF(); }
QString Backend::editingSymbolName() const { return m_editSymbol.isEmpty() ? QString() : symbolName(m_editSymbol); }

bool Backend::selectionIsSymbol() const { for (Node *n : selectedNodes()) if (n->isUse() && !n->symbolRef.isEmpty()) return true; return false; }
QString Backend::selectionSymbolId() const { for (Node *n : selectedNodes()) if (n->isUse() && !n->symbolRef.isEmpty()) return n->symbolRef; return QString(); }

std::unique_ptr<Node> Backend::freshClone(const Node *n) const {
    auto c = n->clone();
    c->id = m_doc->nextId(svgTagFor(c->type).isEmpty() ? QStringLiteral("el") : svgTagFor(c->type));
    std::vector<Node *> sub; c->collect(sub);
    for (Node *k : sub) k->id = m_doc->nextId(svgTagFor(k->type).isEmpty() ? QStringLiteral("el") : svgTagFor(k->type));
    return c;
}

QColor Backend::selectionTint() const { for (Node *n : selectedNodes()) if (n->isUse()) return n->tint.isValid() ? n->tint : QColor(0x27, 0xC2, 0xFF); return QColor(0x27, 0xC2, 0xFF); }
qreal Backend::selectionTintAmount() const { for (Node *n : selectedNodes()) if (n->isUse()) return n->tintAmount; return 0; }
void Backend::setSelectionTint(const QColor &color, qreal amount) {
    amount = std::clamp<qreal>(amount, 0, 1);
    std::vector<Node *> targets;
    for (Node *n : selectedNodes()) if (n->isUse()) targets.push_back(n);
    if (targets.empty()) { setStatus(QStringLiteral("Select a symbol instance to tint it")); return; }
    UndoStack *st = m_doc->undoStack();
    const QString text = amount > 0 ? QStringLiteral("Tint Symbol") : QStringLiteral("Clear Tint");
    st->beginMacro(text);
    for (Node *n : targets) {
        NodeProps before = n->props(), after = before;
        after.tint = amount > 0 && color.isValid() ? QColor(color.rgb()) : QColor();
        after.tintAmount = amount > 0 && color.isValid() ? amount : 0;
        if (before != after) st->push(new SetPropsCommand(m_doc, n->id, before, after, text));
    }
    st->endMacro();
    emit appearanceChanged(); emit sceneChanged();
}

// True when any instance inside the selection is, or contains, `symbolId`
// — turning that selection into symbolId's content would make a loop.
bool Backend::selectionWouldCycle(const QString &symbolId, const std::vector<Node *> &sel) const {
    if (symbolId.isEmpty()) return false;
    for (Node *n : sel) {
        std::vector<Node *> all{n}; n->collect(all);
        for (const Node *k : all) {
            if (k->type != NodeType::Use || k->symbolRef.isEmpty()) continue;
            if (k->symbolRef == symbolId || m_doc->symbolContains(k->symbolRef, symbolId)) return true;
        }
    }
    return false;
}

// The selection, in document order, copied into a content group whose
// origin is the selection's top-left corner (so an instance placed with a
// plain translate lands exactly where the artwork was).
bool Backend::buildSymbolContent(const std::vector<Node *> &selIn, SymbolDef &def, QPointF *origin) const {
    std::vector<Node *> sel = selIn;
    if (sel.empty()) return false;
    std::vector<Node *> all; m_doc->root()->collect(all);
    auto order = [&](const Node *n) { return int(std::find(all.begin(), all.end(), n) - all.begin()); };
    std::sort(sel.begin(), sel.end(), [&](Node *a, Node *b) { return order(a) < order(b); });
    QRectF bounds;
    for (Node *n : sel) { const QRectF b = n->worldBounds(); if (b.isNull() && n->childCount() == 0) continue; bounds = bounds.isNull() ? b : bounds.united(b); }
    const QPointF o = bounds.topLeft();
    auto holder = std::make_unique<Node>(NodeType::Group);
    for (Node *n : sel) {
        auto c = n->clone();   // ids stay: the originals leave the tree in the same step
        c->transform = n->worldTransform() * QTransform::fromTranslate(-o.x(), -o.y());
        holder->appendChild(std::move(c));
    }
    def.content = std::shared_ptr<Node>(holder.release());
    def.content->owner = m_doc;
    if (origin) *origin = o;
    return true;
}

QString Backend::makeSymbol(const QString &nameIn) {
    auto sel = selectedNodes();
    if (sel.empty()) { setStatus(QStringLiteral("Select the artwork to turn into a symbol")); return QString(); }
    for (Node *n : sel) if (n->effectivelyLocked()) { setStatus(QStringLiteral("The selection is locked")); return QString(); }
    if (!m_editSymbol.isEmpty() && selectionWouldCycle(m_editSymbol, sel)) { setStatus(QStringLiteral("A symbol cannot contain itself")); return QString(); }
    SymbolDef def;
    QPointF origin;
    if (!buildSymbolContent(sel, def, &origin)) return QString();
    QString name = nameIn.trimmed();
    if (name.isEmpty()) {
        int n = m_doc->symbols.size() + 1;
        auto taken = [&](const QString &x) { for (const auto &d : m_doc->symbols) if (d.name() == x) return true; return false; };
        while (taken(QStringLiteral("Symbol %1").arg(n))) ++n;
        name = QStringLiteral("Symbol %1").arg(n);
    }
    def.content->name = name;
    const QString defId = m_doc->nextId(QStringLiteral("symbol"));
    // The instance lands where the front-most selected object was.
    std::vector<Node *> all; m_doc->root()->collect(all);
    Node *top = sel.front();
    for (Node *n : sel) if (std::find(all.begin(), all.end(), n) > std::find(all.begin(), all.end(), top)) top = n;
    auto use = std::make_unique<Node>(NodeType::Use);
    use->id = m_doc->nextId(QStringLiteral("use"));
    use->symbolRef = defId;
    use->style.fill = Paint::solid(Qt::black); use->style.stroke.paint = Paint::none();
    // Content space → the parent's space: undo the parent's transform.
    use->transform = QTransform::fromTranslate(origin.x(), origin.y()) * top->parent->worldTransform().inverted();
    const QString useId = use->id, parentId = top->parent->id;
    const int at = top->indexInParent() + 1;
    QStringList removeIds; for (Node *n : sel) removeIds << n->id;

    QMap<QString, SymbolDef> next = m_doc->symbols;
    next.insert(defId, def);
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Make Symbol"));
    st->push(new SetSymbolsCommand(m_doc, next, QStringLiteral("Make Symbol")));
    st->push(new InsertNodeCommand(m_doc, parentId, at, std::move(use), QStringLiteral("Make Symbol")));
    for (const QString &id : removeIds) st->push(new RemoveNodeCommand(m_doc, id, QStringLiteral("Make Symbol")));
    st->endMacro();
    setSelection({useId});
    setStatus(QStringLiteral("Symbol “%1” created — place more from the Symbols tab, double-click an instance to edit the source").arg(name));
    return defId;
}

QString Backend::placeSymbol(const QString &id) {
    const int ab = m_doc->artboards.isEmpty() ? -1 : 0;
    const QRectF area = ab >= 0 ? m_doc->artboards[ab].rect : m_doc->artboardsBounds();
    return placeSymbolAt(id, area.center());
}

QString Backend::placeSymbolAt(const QString &id, const QPointF &docPoint) {
    const SymbolDef *d = m_doc->symbolFor(id);
    if (!d) return QString();
    if (!m_editSymbol.isEmpty() && (id == m_editSymbol || m_doc->symbolContains(id, m_editSymbol))) { setStatus(QStringLiteral("A symbol cannot contain itself")); return QString(); }
    Node *layer = m_doc->activeLayer();
    if (!layer) return QString();
    auto use = std::make_unique<Node>(NodeType::Use);
    use->symbolRef = id;
    use->style.fill = Paint::solid(Qt::black); use->style.stroke.paint = Paint::none();
    const QRectF b = d->bounds();
    const QPointF c = b.isNull() ? QPointF() : b.center();
    use->transform = QTransform::fromTranslate(docPoint.x() - c.x(), docPoint.y() - c.y()) * layer->worldTransform().inverted();
    const QString useId = addShape(std::move(use), QStringLiteral("Place Symbol"));
    setStatus(QStringLiteral("Placed “%1”").arg(symbolName(id)));
    return useId;
}

// One instance → its artwork, as siblings at the instance's place (grouped
// when the symbol has more than one object). Returns the new ids.
QStringList Backend::expandUse(Node *use, UndoStack *st, const QString &label) {
    QStringList out;
    const Node *target = m_doc->useTarget(use);
    if (!target || !use->parent) return out;
    const QTransform space = m_doc->useTransform(use) * use->transform;
    const QString parentId = use->parent->id;
    int at = use->indexInParent();
    std::vector<std::unique_ptr<Node>> pieces;
    if (!use->symbolRef.isEmpty()) {
        // The instance's part overrides are baked into the copies (the clone has fresh ids, so walk both trees together).
        std::function<void(const Node *, Node *)> bake = [&](const Node *src, Node *dst) {
            if (use->overrides.contains(src->id)) {
                const NodeProps::PartOverride &o = use->overrides.value(src->id);
                if (o.fill) dst->style.fill = *o.fill;
                if (o.stroke) { dst->style.stroke.paint = *o.stroke; if (dst->style.stroke.width <= 0 && o.stroke->kind != Paint::None) dst->style.stroke.width = 1; }
            }
            for (size_t i = 0; i < src->children.size() && i < dst->children.size(); ++i) bake(src->children[i].get(), dst->children[i].get());
        };
        for (const auto &c : target->children) { auto k = freshClone(c.get()); bake(c.get(), k.get()); k->transform = QTransform(k->transform) * target->transform; pieces.push_back(std::move(k)); }
    } else {
        auto k = freshClone(target); pieces.push_back(std::move(k));
    }
    if (pieces.empty()) return out;
    if (pieces.size() == 1) {
        pieces.front()->transform = QTransform(pieces.front()->transform) * space;
        if (use->style.opacity < 1) pieces.front()->style.opacity *= use->style.opacity;
        auto *cmd = new InsertNodeCommand(m_doc, parentId, ++at, std::move(pieces.front()), label);
        out << cmd->nodeId(); st->push(cmd);
    } else {
        auto g = std::make_unique<Node>(NodeType::Group);
        g->id = m_doc->nextId(QStringLiteral("g"));
        g->name = use->name.isEmpty() ? symbolName(use->symbolRef) : use->name;
        g->transform = space;
        g->style.opacity = use->style.opacity;
        g->style.blend = use->style.blend;
        for (auto &k : pieces) g->appendChild(std::move(k));
        auto *cmd = new InsertNodeCommand(m_doc, parentId, ++at, std::move(g), label);
        out << cmd->nodeId(); st->push(cmd);
    }
    st->push(new RemoveNodeCommand(m_doc, use->id, label));
    return out;
}

void Backend::breakSymbolLink() {
    QStringList uses;
    for (Node *n : selectedNodes()) if (n->isUse() && m_doc->useTarget(n)) uses << n->id;
    if (uses.isEmpty()) { setStatus(QStringLiteral("Select a symbol instance to break its link")); return; }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Break Link to Symbol"));
    QStringList result;
    for (const QString &id : uses) if (Node *u = m_doc->find(id)) result << expandUse(u, st, QStringLiteral("Break Link to Symbol"));
    st->endMacro();
    setSelection(result);
    setStatus(QStringLiteral("Link broken — the artwork is ordinary objects again"));
}

void Backend::redefineSymbol(const QString &id) {
    const SymbolDef *old = m_doc->symbolFor(id);
    auto sel = selectedNodes();
    if (!old || sel.empty()) { setStatus(QStringLiteral("Select the new artwork, then redefine the symbol")); return; }
    if (selectionWouldCycle(id, sel)) { setStatus(QStringLiteral("A symbol cannot contain itself")); return; }
    SymbolDef def = *old;
    def.revision = PatternDef::nextRevision();
    QPointF origin;
    if (!buildSymbolContent(sel, def, &origin)) return;
    def.content->name = old->name();
    std::vector<Node *> all; m_doc->root()->collect(all);
    Node *top = sel.front();
    for (Node *n : sel) if (std::find(all.begin(), all.end(), n) > std::find(all.begin(), all.end(), top)) top = n;
    auto use = std::make_unique<Node>(NodeType::Use);
    use->id = m_doc->nextId(QStringLiteral("use"));
    use->symbolRef = id;
    use->style.fill = Paint::solid(Qt::black); use->style.stroke.paint = Paint::none();
    use->transform = QTransform::fromTranslate(origin.x(), origin.y()) * top->parent->worldTransform().inverted();
    const QString useId = use->id, parentId = top->parent->id;
    const int at = top->indexInParent() + 1;
    QStringList removeIds; for (Node *n : sel) removeIds << n->id;
    QMap<QString, SymbolDef> next = m_doc->symbols;
    next.insert(id, def);
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Redefine Symbol"));
    st->push(new SetSymbolsCommand(m_doc, next, QStringLiteral("Redefine Symbol")));
    st->push(new InsertNodeCommand(m_doc, parentId, at, std::move(use), QStringLiteral("Redefine Symbol")));
    for (const QString &rid : removeIds) st->push(new RemoveNodeCommand(m_doc, rid, QStringLiteral("Redefine Symbol")));
    st->endMacro();
    setSelection({useId});
    setStatus(QStringLiteral("“%1” redefined — %2 instance(s) updated").arg(symbolName(id)).arg(m_doc->symbolInstanceCount(id)));
}

void Backend::renameSymbol(const QString &id, const QString &name) {
    const SymbolDef *old = m_doc->symbolFor(id);
    const QString n = name.trimmed();
    if (!old || n.isEmpty() || old->name() == n) return;
    SymbolDef def = old->deepCopy();
    def.content->name = n;
    QMap<QString, SymbolDef> next = m_doc->symbols;
    next.insert(id, def);
    m_doc->undoStack()->push(new SetSymbolsCommand(m_doc, next, QStringLiteral("Rename Symbol")));
    if (id == m_editSymbol) emit symbolEditChanged();
}

QString Backend::duplicateSymbol(const QString &id) {
    const SymbolDef *old = m_doc->symbolFor(id);
    if (!old) return QString();
    SymbolDef def = old->deepCopy();
    def.content->name = (old->name().isEmpty() ? id : old->name()) + QStringLiteral(" copy");
    const QString newId = m_doc->nextId(QStringLiteral("symbol"));
    QMap<QString, SymbolDef> next = m_doc->symbols;
    next.insert(newId, def);
    m_doc->undoStack()->push(new SetSymbolsCommand(m_doc, next, QStringLiteral("Duplicate Symbol")));
    return newId;
}

void Backend::deleteSymbol(const QString &id) {
    if (!m_doc->symbolFor(id)) return;
    for (const BrushPreset &preset : m_doc->brushPresets) if (preset.brush.symbol == id) {
        setStatus(QStringLiteral("“%1” is used by brush preset “%2” — delete that preset first").arg(symbolName(id), preset.name)); return;
    }
    // While a definition is being edited, root() is the session's tree: the
    // document's own instances are out of reach, so they could not be
    // expanded. Deleting waits for the session to end.
    if (m_doc->isolating()) { setStatus(QStringLiteral("Finish editing the symbol, pattern or mask before deleting “%1”").arg(symbolName(id))); return; }
    // Another definition using it would be left dangling; say so instead.
    for (auto it = m_doc->symbols.cbegin(); it != m_doc->symbols.cend(); ++it)
        if (it.key() != id && m_doc->symbolContains(it.key(), id)) { setStatus(QStringLiteral("“%1” is used inside “%2” — edit that symbol first").arg(symbolName(id), symbolName(it.key()))); return; }
    auto usedIn = [&](const Node *content) {
        if (!content) return false;
        std::vector<Node *> all; const_cast<Node *>(content)->collect(all);
        for (const Node *n : all) if (n->isUse() && n->symbolRef == id) return true;
        return false;
    };
    for (auto it = m_doc->clips.cbegin(); it != m_doc->clips.cend(); ++it)
        if (usedIn(it->content.get())) { setStatus(QStringLiteral("“%1” is used inside the clipping path or mask “%2” — edit that first").arg(symbolName(id), it.key())); return; }
    for (auto it = m_doc->patterns.cbegin(); it != m_doc->patterns.cend(); ++it)
        if (usedIn(it->content.get())) { setStatus(QStringLiteral("“%1” is used inside the pattern “%2” — edit that pattern first").arg(symbolName(id), it.key())); return; }
    QStringList uses;
    { std::vector<Node *> all; m_doc->baseRoot()->collect(all); for (Node *n : all) if (n->isUse() && n->symbolRef == id) uses << n->id; }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Delete Symbol"));
    for (const QString &u : uses) if (Node *n = m_doc->find(u)) expandUse(n, st, QStringLiteral("Delete Symbol"));
    QMap<QString, SymbolDef> next = m_doc->symbols;
    next.remove(id);
    st->push(new SetSymbolsCommand(m_doc, next, QStringLiteral("Delete Symbol")));
    st->endMacro();
    setSelection({});
    setStatus(uses.isEmpty() ? QStringLiteral("Symbol deleted") : QStringLiteral("Symbol deleted — %1 instance(s) expanded to artwork").arg(uses.size()));
}

void Backend::selectSymbolInstances(const QString &id) {
    QStringList ids;
    QSet<QString> seen;
    // Resolve the isolation boundary once for this read-only selection walk.
    const Node *inside = !m_isolatedGroup.isEmpty() && m_isolatedDoc == m_doc ? m_doc->find(m_isolatedGroup) : nullptr;
    std::vector<Node *> all; m_doc->root()->collect(all);
    for (Node *n : all) {
        if (!n->isUse() || n->symbolRef != id || !n->effectivelyVisible() || n->effectivelyLocked()) continue;
        const QString pick = selectionAncestor(n, m_doc->root(), inside)->id;
        if (!seen.contains(pick)) { seen.insert(pick); ids << pick; }
    }
    setSelection(ids);
    setStatus(QStringLiteral("%1 instance(s) of “%2” selected").arg(ids.size()).arg(symbolName(id)));
}

// ── document-level state across a definition edit session ──────────────

namespace {
// Saved selections and the preserved <defs> text are document state with no
// command of their own in core; these keep them on the undo stack too.
class SetSavedSelectionsCommand final : public QUndoCommand {
public:
    SetSavedSelectionsCommand(Document *doc, const QList<Document::SavedSelection> &after, const QString &text)
        : QUndoCommand(text), m_doc(doc), m_before(doc->savedSelections), m_after(after) {}
    void undo() override { m_doc->savedSelections = m_before; m_doc->notifyStructureChanged(); }
    void redo() override { m_doc->savedSelections = m_after; m_doc->notifyStructureChanged(); }
private:
    Document *m_doc; QList<Document::SavedSelection> m_before, m_after;
};
class SetDefsXmlCommand final : public QUndoCommand {
public:
    SetDefsXmlCommand(Document *doc, const QString &after, const QString &text) : QUndoCommand(text), m_doc(doc), m_before(doc->defsXml), m_after(after) {}
    void undo() override { m_doc->defsXml = m_before; m_doc->notifyStructureChanged(); }
    void redo() override { m_doc->defsXml = m_after; m_doc->notifyStructureChanged(); }
private:
    Document *m_doc; QString m_before, m_after;
};
}

struct Backend::IsolationDocState {
    QList<Artboard> artboards;
    QList<Guide> guides; bool guidesLocked = false, guidesVisible = true;
    QList<Grid> grids; QString activeGrid;
    UnitSettings units;
    QList<TextStyle> textStyles;
    ParagraphStyles::Table paragraphStyleResources;
    CharacterStyles::Table characterStyleResources;
    QList<GraphicStyle> graphicStyles;
    QList<BrushPreset> brushPresets;
    QList<GlobalColor> globalColors;
    QList<Slice> slices;
    QString colorProfile;
    QList<Document::SavedSelection> savedSelections;
    QString defsXml;
    QString activeLayerId;

    explicit IsolationDocState(const Document &d)
        : artboards(d.artboards), guides(d.guides), guidesLocked(d.guidesLocked), guidesVisible(d.guidesVisible),
          grids(d.grids), activeGrid(d.activeGrid), units(d.units), textStyles(d.textStyles),
          paragraphStyleResources(d.paragraphStyleResources), characterStyleResources(d.characterStyleResources), graphicStyles(d.graphicStyles),
          brushPresets(d.brushPresets), globalColors(d.globalColors), slices(d.slices), colorProfile(d.colorProfile),
          savedSelections(d.savedSelections), defsXml(d.defsXml), activeLayerId(d.activeLayerId) {}
    bool guidesSame(const Document &d) const { return guides == d.guides && guidesLocked == d.guidesLocked && guidesVisible == d.guidesVisible; }
    bool gridsSame(const Document &d) const { return grids == d.grids && activeGrid == d.activeGrid; }
    bool sameAs(const Document &d) const {
        return artboards == d.artboards && guidesSame(d) && gridsSame(d) && units == d.units && textStyles == d.textStyles
            && paragraphStyleResources == d.paragraphStyleResources && characterStyleResources == d.characterStyleResources
            && graphicStyles == d.graphicStyles && brushPresets == d.brushPresets && globalColors == d.globalColors
            && slices == d.slices && colorProfile == d.colorProfile && savedSelections == d.savedSelections && defsXml == d.defsXml;
    }
    // Puts the document back to this state without touching any stack.
    void restoreInto(Document &d) const {
        const bool boards = artboards != d.artboards || colorProfile != d.colorProfile, guideChange = !guidesSame(d), gridChange = !gridsSame(d),
                   unitChange = units != d.units, other = !sameAs(d);
        d.artboards = artboards; d.guides = guides; d.guidesLocked = guidesLocked; d.guidesVisible = guidesVisible;
        d.grids = grids; d.activeGrid = activeGrid; d.units = units; d.textStyles = textStyles; d.graphicStyles = graphicStyles;
        d.brushPresets = brushPresets; d.globalColors = globalColors; d.slices = slices; d.colorProfile = colorProfile;
        d.savedSelections = savedSelections; d.defsXml = defsXml;
        d.setNamedTextStyleContext(paragraphStyleResources, characterStyleResources, defsXml);
        if (boards) d.notifyArtboardsChanged();
        if (guideChange) d.notifyGuidesChanged();
        if (gridChange) d.notifyGridsChanged();
        if (unitChange) d.notifyUnitsChanged();
        if (other) d.notifyTextStylesChanged();
    }
    // Moves the document from its current state to this one with commands.
    void pushChanges(Document *d, UndoStack *st, const QString &label) const {
        if (artboards != d->artboards) st->push(new SetArtboardsCommand(d, artboards, label));
        if (!guidesSame(*d)) st->push(new SetGuidesCommand(d, guides, guidesLocked, guidesVisible, label));
        if (!gridsSame(*d)) st->push(new SetGridsCommand(d, grids, activeGrid, label));
        if (units != d->units) st->push(new SetUnitsCommand(d, units, label));
        if (textStyles != d->textStyles) st->push(new SetTextStylesCommand(d, textStyles, label));
        if (paragraphStyleResources != d->paragraphStyleResources || characterStyleResources != d->characterStyleResources || defsXml != d->defsXml)
            st->push(new SetNamedTextStyleResourcesCommand(d, paragraphStyleResources, characterStyleResources, defsXml, label));
        if (graphicStyles != d->graphicStyles) st->push(new SetGraphicStylesCommand(d, graphicStyles, label));
        if (brushPresets != d->brushPresets) st->push(new SetBrushPresetsCommand(d, brushPresets, label));
        if (globalColors != d->globalColors) st->push(new SetGlobalColorsCommand(d, globalColors, label));
        if (slices != d->slices) st->push(new SetSlicesCommand(d, slices, label));
        if (colorProfile != d->colorProfile) st->push(new SetColorProfileCommand(d, colorProfile, label));
        if (savedSelections != d->savedSelections) st->push(new SetSavedSelectionsCommand(d, savedSelections, label));

    }
};

void Backend::beginIsolationDocState() { m_editDocBefore = std::make_shared<IsolationDocState>(*m_doc); }

// Called once the session tree is gone: returns the state the session left
// and puts the document back as it was when the session opened, so the
// caller can fold the difference into one command, or drop it on Cancel.
std::shared_ptr<Backend::IsolationDocState> Backend::endIsolationDocState() {
    auto before = std::move(m_editDocBefore);
    m_editDocBefore.reset();
    if (!before) return nullptr;
    auto after = std::make_shared<IsolationDocState>(*m_doc);
    before->restoreInto(*m_doc);
    if (m_doc->baseRoot()->find(before->activeLayerId)) m_doc->activeLayerId = before->activeLayerId;
    else m_doc->activeLayerId.clear();
    return after;
}

bool Backend::isolationDocChanged(const std::shared_ptr<IsolationDocState> &after) const { return after && !after->sameAs(*m_doc); }

void Backend::pushIsolationDocChanges(const std::shared_ptr<IsolationDocState> &after, UndoStack *st, const QString &label) {
    if (after) after->pushChanges(m_doc, st, label);
}

// ── symbol edit session (isolation) ─────────────────────────────────────

void Backend::editSymbol(const QString &idIn) {
    if (Scripting::rejectOperation(this, tr("Symbol isolation"))) return;
    QString id = idIn;
    Node *instance = nullptr;
    for (Node *n : selectedNodes()) if (n->isUse() && !n->symbolRef.isEmpty() && (id.isEmpty() || n->symbolRef == id)) { instance = n; id = n->symbolRef; break; }
    if (!m_doc->symbolFor(id)) { setStatus(QStringLiteral("Select a symbol instance to edit its source")); return; }
    // The content is edited where the chosen instance sits, so it is seen in
    // context; without one it sits at the symbol's own origin. Everything
    // needed from the instance is taken now: leaving an open session below
    // destroys the tree it may live in.
    QTransform place;
    if (instance) place = m_doc->useTransform(instance) * instance->worldTransform();
    const QString instanceId = instance ? instance->id : QString();
    instance = nullptr;
    if (!m_editSymbol.isEmpty() || !m_editClip.isEmpty() || !m_editPattern.isEmpty()) exitSymbolEdit(true);
    cancelEdit();
    // The def maps were replaced by leaving; look the symbol up again.
    const SymbolDef *d = m_doc->symbolFor(id);
    if (!d || !d->content) { setStatus(QStringLiteral("Select a symbol instance to edit its source")); return; }
    m_editInstance = m_doc->baseRoot()->find(instanceId) ? instanceId : QString();
    m_editInstances = m_doc->symbolInstanceCount(id);
    beginIsolationDocState();
    m_editSymbolsBefore = m_doc->symbols;
    m_editClipsBefore = m_doc->clips;
    m_editPatternsBefore = m_doc->patterns;
    auto root = std::make_unique<Node>(NodeType::Group);
    root->id = QStringLiteral("__root");
    auto layer = std::make_unique<Node>(NodeType::Layer);
    layer->id = QStringLiteral("__symbol");
    layer->name = QStringLiteral("Symbol: %1").arg(symbolName(id));
    layer->transform = QTransform(d->content->transform) * place;
    for (const auto &c : d->content->children) layer->appendChild(c->clone());
    // Every node needs an id to be selectable and undoable.
    std::vector<Node *> all; layer->collect(all);
    for (Node *n : all) if (n->id.isEmpty()) n->id = m_doc->nextId(svgTagFor(n->type).isEmpty() ? QStringLiteral("el") : svgTagFor(n->type));
    root->appendChild(std::move(layer));
    m_editSymbol = id;
    clearSelection();
    m_doc->enterIsolation(std::move(root));
    m_doc->activeLayerId = QStringLiteral("__symbol");
    emit symbolEditChanged(); emit structureChanged(); emit sceneChanged(); emit selectionChanged(); emit appearanceChanged();
    setStatus(QStringLiteral("Editing symbol “%1” — Esc or Exit applies the changes to %2 instance(s)").arg(symbolName(id)).arg(m_editInstances));
}

void Backend::exitSymbolEdit(bool apply) {
    if (!m_editClip.isEmpty()) { exitClipEdit(apply); return; }
    if (!m_editPattern.isEmpty()) { exitPatternEdit(apply); return; }
    if (m_editSymbol.isEmpty() || !m_doc->isolating()) { m_editSymbol.clear(); return; }
    cancelEdit();
    clearSelection();
    const QString id = m_editSymbol;
    const QString instance = m_editInstance;
    const bool touched = m_doc->undoStack()->index() > 0;
    m_editSymbol.clear();
    std::unique_ptr<Node> tree = m_doc->leaveIsolation();
    // Whatever the session did to the def maps is gathered up here; the
    // maps go back to how they were and ONE command on the main stack moves
    // them forward again, so a single undo reverts the whole session.
    QMap<QString, SymbolDef> symbolsAfter = m_doc->symbols;
    QMap<QString, ClipDef> clipsAfter = m_doc->clips;
    QMap<QString, PatternDef> patternsAfter = m_doc->patterns;
    m_doc->symbols = m_editSymbolsBefore;
    m_doc->clips = m_editClipsBefore;
    m_doc->patterns = m_editPatternsBefore;
    m_doc->claimDefs();
    const auto docAfter = endIsolationDocState();
    if (apply && touched && m_editSymbolsBefore.contains(id)) {
        SymbolDef def = m_editSymbolsBefore.value(id);
        def.revision = PatternDef::nextRevision();
        auto holder = std::make_unique<Node>(NodeType::Group);
        holder->name = def.name();
        Node *layer = tree ? tree->child(0) : nullptr;
        if (layer) while (layer->childCount() > 0) holder->appendChild(layer->takeChild(0));
        def.content = std::shared_ptr<Node>(holder.release());
        def.content->owner = m_doc;
        symbolsAfter.insert(id, def);
        auto sameDefs = [](const auto &a, const auto &b) {
            if (a.keys() != b.keys()) return false;
            for (auto it = a.cbegin(); it != a.cend(); ++it) if (it->content.get() != b.value(it.key()).content.get()) return false;
            return true;
        };
        UndoStack *st = m_doc->undoStack();
        const QString label = QStringLiteral("Edit Symbol “%1”").arg(def.name());
        st->beginMacro(label);
        // Install resources before their users; undo removes users first.
        pushIsolationDocChanges(docAfter, st, label);
        if (!sameDefs(clipsAfter, m_editClipsBefore)) st->push(new SetClipsCommand(m_doc, clipsAfter, label));
        if (!sameDefs(patternsAfter, m_editPatternsBefore)) st->push(new SetPatternsCommand(m_doc, patternsAfter, label));
        st->push(new SetSymbolsCommand(m_doc, symbolsAfter, label));
        st->endMacro();
        setStatus(QStringLiteral("“%1” updated — %2 instance(s) follow").arg(def.name()).arg(m_doc->symbolInstanceCount(id)));
    } else if (apply && isolationDocChanged(docAfter)) {
        UndoStack *st = m_doc->undoStack();
        const QString label = QStringLiteral("Edit Symbol “%1”").arg(symbolName(id));
        st->beginMacro(label);
        pushIsolationDocChanges(docAfter, st, label);
        st->endMacro();
        m_doc->notifyClipsChanged();
        setStatus(QStringLiteral("Symbol unchanged"));
    } else {
        m_doc->notifyClipsChanged();
        setStatus(apply ? QStringLiteral("Symbol unchanged") : QStringLiteral("Symbol edit cancelled"));
    }
    m_editSymbolsBefore.clear(); m_editClipsBefore.clear(); m_editPatternsBefore.clear();
    m_editInstance.clear();
    if (!instance.isEmpty() && m_doc->find(instance)) setSelection({instance});
    emit symbolEditChanged(); emit structureChanged(); emit sceneChanged(); emit selectionChanged(); emit appearanceChanged(); emit historyChanged(); emit documentChanged();
}

// ── clip editing ────────────────────────────────────────────────────────

QString Backend::editingClipName() const {
    if (m_editClip.isEmpty()) return {};
    const Node *n = m_doc->baseRoot()->find(m_editClip);
    return n ? n->displayName() : m_editClip;
}

void Backend::editClipPath(const QString &nodeId, bool mask) {
    if (Scripting::rejectOperation(this, tr("Clip isolation"))) return;
    Node *n = nodeId.isEmpty() ? nullptr : m_doc->find(nodeId);
    if (!n) for (Node *s : selectedNodes()) if (m_doc->clipFor(s, mask) || (!mask && linkedClipArtwork(m_doc,s))) { n = s; break; }
    if(!mask)if(Node *artwork=linkedClipArtwork(m_doc,n)) {
        const QString id=artwork->id;cancelEdit();setSelection({id});setTool(QStringLiteral("node"));
        setStatus(QStringLiteral("Editing the clipping path — its visible paint follows the same anchors"));return;
    }
    const ClipDef *def = n ? m_doc->clipFor(n, mask) : nullptr;
    if (!def) { setStatus(mask ? QStringLiteral("Select an object with an opacity mask to edit it") : QStringLiteral("Select a clipped object to edit its clipping path")); return; }
    // The def's content lives in the user space the clipped object
    // establishes (plus the unit box when it uses objectBoundingBox); the
    // session lays it out there so the shape sits where it clips. All of it
    // is taken now: leaving an open session below destroys the tree the
    // object may live in and replaces the def maps.
    QTransform space = n->worldTransform();
    if (def->objectBounds) { const QRectF bb = n->localPath().controlPointRect(); space = QTransform(bb.width(), 0, 0, bb.height(), bb.x(), bb.y()) * space; }
    const QString targetId = n->id, ref = mask ? n->maskRef : n->clipRef, targetName = n->displayName();
    n = nullptr; def = nullptr;
    if (!m_editSymbol.isEmpty() || !m_editClip.isEmpty() || !m_editPattern.isEmpty()) exitSymbolEdit(true);
    cancelEdit();
    auto defIt = m_doc->clips.constFind(ref);
    if (defIt == m_doc->clips.constEnd() || !defIt->content) { setStatus(mask ? QStringLiteral("Select an object with an opacity mask to edit it") : QStringLiteral("Select a clipped object to edit its clipping path")); return; }
    def = &defIt.value();
    m_editClip = targetId;
    m_editClipMask = mask;
    m_editClipRef = ref;
    beginIsolationDocState();
    m_editSymbolsBefore = m_doc->symbols;
    m_editClipsBefore = m_doc->clips;
    m_editPatternsBefore = m_doc->patterns;
    auto root = std::make_unique<Node>(NodeType::Group);
    root->id = QStringLiteral("__root");
    auto layer = std::make_unique<Node>(NodeType::Layer);
    layer->id = QStringLiteral("__clip");
    layer->name = (mask ? QStringLiteral("Opacity mask of %1") : QStringLiteral("Clipping path of %1")).arg(targetName);
    layer->transform = QTransform(def->content->transform) * space;
    for (const auto &c : def->content->children) layer->appendChild(c->clone());
    std::vector<Node *> all; layer->collect(all);
    for (Node *k : all) if (k->id.isEmpty()) k->id = m_doc->nextId(svgTagFor(k->type).isEmpty() ? QStringLiteral("el") : svgTagFor(k->type));
    QStringList shapes; for (const auto &c : layer->children) shapes << c->id;
    root->appendChild(std::move(layer));
    clearSelection();
    m_doc->enterIsolation(std::move(root));
    m_doc->activeLayerId = QStringLiteral("__clip");
    emit clipEditChanged(); emit structureChanged(); emit sceneChanged(); emit selectionChanged(); emit appearanceChanged();
    if (!shapes.isEmpty()) setSelection(shapes);
    setStatus(mask ? QStringLiteral("Editing the opacity mask — move or reshape it; Esc or Exit applies it") : QStringLiteral("Editing the clipping path — move or reshape it; Esc or Exit applies it"));
}

void Backend::exitClipEdit(bool apply) {
    if (m_editClip.isEmpty() || !m_doc->isolating()) { m_editClip.clear(); return; }
    cancelEdit();
    clearSelection();
    const QString nodeId = m_editClip, ref = m_editClipRef;
    const bool mask = m_editClipMask;
    const bool touched = m_doc->undoStack()->index() > 0;
    m_editClip.clear();
    std::unique_ptr<Node> tree = m_doc->leaveIsolation();
    QMap<QString, SymbolDef> symbolsAfter = m_doc->symbols;
    QMap<QString, ClipDef> clipsAfter = m_doc->clips;
    QMap<QString, PatternDef> patternsAfter = m_doc->patterns;
    m_doc->symbols = m_editSymbolsBefore;
    m_doc->clips = m_editClipsBefore;
    m_doc->patterns = m_editPatternsBefore;
    m_doc->claimDefs();
    const auto docAfter = endIsolationDocState();
    const QString what = mask ? QStringLiteral("Opacity Mask") : QStringLiteral("Clipping Path");
    if (apply && touched && m_editClipsBefore.contains(ref)) {
        // The session's shapes become the def's content again, in the same
        // content space; the def is replaced whole, never mutated.
        ClipDef def = m_editClipsBefore.value(ref).deepCopy();
        auto holder = std::make_unique<Node>(NodeType::Group);
        holder->transform = def.content->transform;
        Node *layer = tree ? tree->child(0) : nullptr;
        if (layer) while (layer->childCount() > 0) holder->appendChild(layer->takeChild(0));
        def.content = std::shared_ptr<Node>(holder.release());
        def.content->owner = m_doc;
        clipsAfter.insert(ref, def);
        auto sameDefs = [](const auto &a, const auto &b) {
            if (a.keys() != b.keys()) return false;
            for (auto it = a.cbegin(); it != a.cend(); ++it) if (it->content.get() != b.value(it.key()).content.get()) return false;
            return true;
        };
        UndoStack *st = m_doc->undoStack();
        const QString label = QStringLiteral("Edit %1").arg(what);
        st->beginMacro(label);
        // Install resources before their users; undo removes users first.
        pushIsolationDocChanges(docAfter, st, label);
        st->push(new SetClipsCommand(m_doc, clipsAfter, label));
        if (!sameDefs(patternsAfter, m_editPatternsBefore)) st->push(new SetPatternsCommand(m_doc, patternsAfter, label));
        if (!sameDefs(symbolsAfter, m_editSymbolsBefore)) st->push(new SetSymbolsCommand(m_doc, symbolsAfter, label));
        st->endMacro();
        setStatus(QStringLiteral("%1 updated").arg(what));
    } else if (apply && isolationDocChanged(docAfter)) {
        UndoStack *st = m_doc->undoStack();
        const QString label = QStringLiteral("Edit %1").arg(what);
        st->beginMacro(label);
        pushIsolationDocChanges(docAfter, st, label);
        st->endMacro();
        m_doc->notifyClipsChanged();
        setStatus(QStringLiteral("%1 unchanged").arg(what));
    } else {
        m_doc->notifyClipsChanged();
        setStatus(apply ? QStringLiteral("%1 unchanged").arg(what) : QStringLiteral("%1 edit cancelled").arg(what));
    }
    m_editSymbolsBefore.clear(); m_editClipsBefore.clear(); m_editPatternsBefore.clear();
    m_editClipRef.clear();
    if (m_doc->find(nodeId)) setSelection({nodeId});
    emit clipEditChanged(); emit structureChanged(); emit sceneChanged(); emit selectionChanged(); emit appearanceChanged(); emit historyChanged(); emit documentChanged();
}

// ── pattern tile editing ────────────────────────────────────────────────

void Backend::editPattern(const QString &patternId) {
    if (Scripting::rejectOperation(this, tr("Pattern isolation"))) return;
    auto it = m_doc->patterns.constFind(patternId);
    if (it == m_doc->patterns.constEnd() || !it->content) { setStatus(QStringLiteral("Presets are not editable — apply one first, then edit the document's copy")); return; }
    if (!m_editSymbol.isEmpty() || !m_editClip.isEmpty() || !m_editPattern.isEmpty()) exitSymbolEdit(true);
    cancelEdit();
    // Leaving a session replaces the def maps: find the pattern again.
    it = m_doc->patterns.constFind(patternId);
    if (it == m_doc->patterns.constEnd() || !it->content) { setStatus(QStringLiteral("Presets are not editable — apply one first, then edit the document's copy")); return; }
    const PatternDef def = it.value();
    // The tile is edited where the first object painted with the pattern
    // shows it, so the edit is seen in context; with no user it sits at the
    // origin over a 100-unit box.
    QRectF bbox(0, 0, 100, 100);
    QTransform place;
    {
        std::vector<Node *> all; m_doc->root()->collect(all);
        auto uses = [&](const Paint &p) { return p.kind == Paint::Pattern && p.ref == patternId; };
        for (Node *n : all) {
            if (!n->isShape()) continue;
            bool hit = uses(n->style.fill) || uses(n->style.stroke.paint);
            for (const AppearanceItem &x : n->style.extras) if (uses(x.activePaint())) hit = true;
            if (!hit) continue;
            bbox = n->paintPath().boundingRect();
            place = n->worldTransform();
            break;
        }
    }
    const QTransform space = def.contentTransform(bbox) * place;
    m_editTile = space.map(QPolygonF(def.tileRect(bbox)));
    if (def.viewBox.isValid() && def.viewBox.width() > 0) m_editTile = (QTransform(def.content->transform) * space).map(QPolygonF(def.viewBox));
    m_editPattern = patternId;
    beginIsolationDocState();
    m_editSymbolsBefore = m_doc->symbols;
    m_editClipsBefore = m_doc->clips;
    m_editPatternsBefore = m_doc->patterns;
    auto root = std::make_unique<Node>(NodeType::Group);
    root->id = QStringLiteral("__root");
    auto layer = std::make_unique<Node>(NodeType::Layer);
    layer->id = QStringLiteral("__pattern");
    layer->name = QStringLiteral("Pattern tile: %1").arg(patternId);
    layer->transform = QTransform(def.content->transform) * space;
    for (const auto &c : def.content->children) layer->appendChild(c->clone());
    std::vector<Node *> all; layer->collect(all);
    for (Node *k : all) if (k->id.isEmpty()) k->id = m_doc->nextId(svgTagFor(k->type).isEmpty() ? QStringLiteral("el") : svgTagFor(k->type));
    root->appendChild(std::move(layer));
    clearSelection();
    m_doc->enterIsolation(std::move(root));
    m_doc->activeLayerId = QStringLiteral("__pattern");
    emit patternEditChanged(); emit structureChanged(); emit sceneChanged(); emit selectionChanged(); emit appearanceChanged();
    setStatus(QStringLiteral("Editing the tile of “%1” — draw inside the dashed tile; Esc or Exit applies it everywhere the pattern is used").arg(patternId));
}

void Backend::exitPatternEdit(bool apply) {
    if (m_editPattern.isEmpty() || !m_doc->isolating()) { m_editPattern.clear(); return; }
    cancelEdit();
    clearSelection();
    const QString id = m_editPattern;
    const bool touched = m_doc->undoStack()->index() > 0;
    m_editPattern.clear();
    m_editTile.clear();
    std::unique_ptr<Node> tree = m_doc->leaveIsolation();
    QMap<QString, SymbolDef> symbolsAfter = m_doc->symbols;
    QMap<QString, ClipDef> clipsAfter = m_doc->clips;
    QMap<QString, PatternDef> patternsAfter = m_doc->patterns;
    m_doc->symbols = m_editSymbolsBefore;
    m_doc->clips = m_editClipsBefore;
    m_doc->patterns = m_editPatternsBefore;
    m_doc->claimDefs();
    const auto docAfter = endIsolationDocState();
    const bool tilingChanged = m_editPatternsBefore.contains(id) && patternsAfter.contains(id)
        && (patternsAfter.value(id).tileType != m_editPatternsBefore.value(id).tileType
            || std::abs(patternsAfter.value(id).brickOffset - m_editPatternsBefore.value(id).brickOffset) > 1e-6);
    if (apply && (touched || tilingChanged) && m_editPatternsBefore.contains(id)) {
        PatternDef def = m_editPatternsBefore.value(id).deepCopy();   // a fresh revision: every tile cache misses
        if (patternsAfter.contains(id)) {
            def.tileType = patternsAfter.value(id).tileType;
            def.brickOffset = patternsAfter.value(id).brickOffset;
        }
        auto holder = std::make_unique<Node>(NodeType::Group);
        holder->transform = def.content->transform;
        Node *layer = tree ? tree->child(0) : nullptr;
        if (layer) while (layer->childCount() > 0) holder->appendChild(layer->takeChild(0));
        def.content = std::shared_ptr<Node>(holder.release());
        def.content->owner = m_doc;
        patternsAfter.insert(id, def);
        auto sameDefs = [](const auto &a, const auto &b) {
            if (a.keys() != b.keys()) return false;
            for (auto it = a.cbegin(); it != a.cend(); ++it) if (it->content.get() != b.value(it.key()).content.get()) return false;
            return true;
        };
        UndoStack *st = m_doc->undoStack();
        const QString label = QStringLiteral("Edit Pattern “%1”").arg(id);
        st->beginMacro(label);
        // Install resources before their users; undo removes users first.
        pushIsolationDocChanges(docAfter, st, label);
        st->push(new SetPatternsCommand(m_doc, patternsAfter, label));
        if (!sameDefs(clipsAfter, m_editClipsBefore)) st->push(new SetClipsCommand(m_doc, clipsAfter, label));
        if (!sameDefs(symbolsAfter, m_editSymbolsBefore)) st->push(new SetSymbolsCommand(m_doc, symbolsAfter, label));
        st->endMacro();
        setStatus(QStringLiteral("Pattern “%1” updated everywhere it is used").arg(id));
    } else if (apply && isolationDocChanged(docAfter)) {
        UndoStack *st = m_doc->undoStack();
        const QString label = QStringLiteral("Edit Pattern “%1”").arg(id);
        st->beginMacro(label);
        pushIsolationDocChanges(docAfter, st, label);
        st->endMacro();
        m_doc->notifyClipsChanged();
        setStatus(QStringLiteral("Pattern unchanged"));
    } else {
        m_doc->notifyClipsChanged();
        setStatus(apply ? QStringLiteral("Pattern unchanged") : QStringLiteral("Pattern edit cancelled"));
    }
    m_editSymbolsBefore.clear(); m_editClipsBefore.clear(); m_editPatternsBefore.clear();
    SceneRenderer::clearTileCache();
    emit patternEditChanged(); emit structureChanged(); emit sceneChanged(); emit selectionChanged(); emit appearanceChanged(); emit historyChanged(); emit documentChanged();
}


// ── typography ──────────────────────────────────────────────

Node *Backend::firstSelectedText() const {
    prepareSelectionLookup();
    auto &lookup = *m_selectionLookup;
    if (!lookup.textKnown) {
        lookup.textKnown = true;
        for (Node *node : lookup.nodes) if ((lookup.text = firstInSubtree(node, true))) break;
    }
    return lookup.text;
}

Node *Backend::textHead(Node *n) const {
    int guard = 0;
    while (n && n->type == NodeType::Text && !n->text.linkPrev.isEmpty() && guard++ < 64) { Node *p = m_doc->find(n->text.linkPrev); if (!p || p->type != NodeType::Text) break; n = p; }
    return n;
}

// Read the same association that typing will inherit, using the already
// projected drawing values. Querying the inspector never resolves fonts again.
int Backend::characterQueryIndex(const TextData &text) const {
    if (!m_paragraphEditContext && !rangeActive()) return text.text.isEmpty() ? int(text.text.size()) : 0;
    const int start = std::clamp(m_editRangeStart, 0, int(text.text.size()));
    if (m_editRangeLength || !text.hasNamedCharacterStyles()) return start;
    if (start == text.text.size()) {
        if (text.characterStyleBindings.terminal() || !CharacterStyles::insertionBinding(text.text, text.characterStyleBindings, start, 0)) return start;
        return start - 1;
    }
    return start > 0 && text.text[start - 1] != QLatin1Char('\n') ? start - 1 : start;
}
QVariantMap Backend::characterQueryProperties(const TextData &text) const {
    if ((m_paragraphEditContext || rangeActive()) && !m_editRangeLength && m_insertionProps) return *m_insertionProps;
    const int index = characterQueryIndex(text);
    return index == text.text.size() ? text.terminalCharacterProps() : text.propsAt(index);
}
bool Backend::formatNamedCharacterSelection(const QVariantMap &properties, const QString &label) {
    std::vector<Node *> targets;
    for (Node *selected : selectedNodes()) {
        std::vector<Node *> nodes{selected}; selected->collect(nodes);
        for (Node *node : nodes) if (node->type == NodeType::Text) {
            auto *head = textHead(node); if (std::find(targets.begin(), targets.end(), head) == targets.end()) targets.push_back(head);
        }
    }
    if (std::none_of(targets.cbegin(), targets.cend(), [](const Node *n) { return n->text.hasNamedCharacterStyles(); })) return false;
    QList<SetManyPropsCommand::Change> changes;
    for (Node *node : targets) {
        const auto before = node->props(); auto after = before; auto patch = properties;
        if (properties.contains("baselineShift")) { after.text.baselineShift = properties["baselineShift"].toDouble(); patch["baselineShift"] = 0.; }
        if (properties.contains("family")) after.text.family = properties["family"].toString();
        if (properties.contains("size")) after.text.size = properties["size"].toDouble();
        if (properties.contains("weight")) after.text.weight = properties["weight"].toInt();
        if (properties.contains("italic")) after.text.italic = properties["italic"].toBool();
        if (!after.text.applyRun(0, int(after.text.text.size()), patch)) { setStatus(QStringLiteral("Unsupported character format.")); return true; }
        if (after.text.hasNamedCharacterStyles()) {
            CharacterStyles::Insertion insertion;
            if (!CharacterStyles::prepareInsertion(after.text, int(after.text.text.size()), 0, patch, insertion)) { setStatus(QStringLiteral("Unsupported terminal character format.")); return true; }
            after.text.characterStyleBindings.terminal() = insertion.association;
            if (!CharacterStyles::project(after.text)) { setStatus(QStringLiteral("Unsupported terminal character format.")); return true; }
        } else {
            auto terminal = after.text.terminalCharacterProps();
            for (auto it = patch.cbegin(); it != patch.cend(); ++it) { if (it->isValid() && !it->isNull()) terminal[it.key()] = it.value(); else terminal.remove(it.key()); }
            after.text.terminalProps = terminal;
        }
        if (!allowTextCandidate(after.text)) return true;
        if (before != after) changes.append({node->id, before, after});
    }
    if (!changes.isEmpty()) m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, label));
    return true;
}
bool Backend::transformSelectedText(const std::function<bool(TextData &, QString *)> &transform, const QString &label) {
    QList<SetManyPropsCommand::Change> changes; QSet<Node *> seen;
    for (auto *selected : selectedNodes()) {
        std::vector<Node *> nodes{selected}; selected->collect(nodes);
        for (auto *node : nodes) if (node->type == NodeType::Text) {
            auto *head = textHead(node); if (seen.contains(head)) continue; seen.insert(head);
            const auto before = head->props(); auto after = before; QString error;
            if (!transform(after.text, &error)) { setStatus(error.isEmpty() ? tr("The text format is not supported for this story.") : error); return false; }
            retainReferencePointLayout(before.text, after.text);
            if (!allowTextCandidate(after.text)) return false;
            if (before != after) changes.append({head->id, before, after});
        }
    }
    if (!changes.isEmpty()) m_doc->undoStack()->push(new SetManyPropsCommand(m_doc, changes, label));
    return true;
}
// Formatting lives with the story: a continuation frame edits its head.
void Backend::forEachSelectedText(const std::function<void(TextData &)> &fn, const QString &text, bool guardCharacterScale) {
    if (m_selection.isEmpty()) return;
    std::vector<Node *> targets;
    for (Node *n : selectedNodes()) {
        std::vector<Node *> all{n}; n->collect(all);
        for (Node *c : all) if (c->type == NodeType::Text) { Node *h = textHead(c); if (std::find(targets.begin(), targets.end(), h) == targets.end()) targets.push_back(h); }
    }
    if (targets.empty()) return;
    guardCharacterScale |= std::any_of(targets.cbegin(), targets.cend(), [](const Node *n) { return n->text.usesReferencePointLayout() || !n->text.paragraphStyleBindings.isEmpty(); });
    if (guardCharacterScale) {
        struct Change { Node *node; NodeProps before, after; };
        std::vector<Change> changes;
        for (Node *n : targets) {
            const NodeProps before = n->props(); NodeProps after = before; fn(after.text);
            retainReferencePointLayout(before.text, after.text);
            if (!allowTextCandidate(after.text)) return;
            if (before != after) changes.push_back({n, before, after});
        }
        if (changes.empty()) return;
        auto *st = m_doc->undoStack(); st->beginMacro(text);
        for (const auto &change : changes) st->push(new SetPropsCommand(m_doc, change.node->id, change.before, change.after, text));
        st->endMacro(); return;
    }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(text);
    for (Node *n : targets) {
        const NodeProps before = n->props();
        fn(n->text);
        const NodeProps after = n->props();
        n->setProps(before);
        if (before != after) st->push(new SetPropsCommand(m_doc, n->id, before, after, text));
    }
    st->endMacro();
}

QString Backend::selectionTextKind() const {
    const Node *n = firstSelectedText();
    if (!n) return QString();
    return n->text.kind == TextData::Area ? QStringLiteral("area") : n->text.kind == TextData::OnPath ? QStringLiteral("path") : QStringLiteral("point");
}
bool Backend::selectionItalic() const {
    const Node *n = firstSelectedText(); if (!n) return false; const auto &t = textHead(const_cast<Node *>(n))->text;
    return t.hasNamedCharacterStyles() ? characterQueryProperties(t).value("italic", t.italic).toBool() : t.italic;
}
void Backend::setSelectionItalic(bool i) {
    CommandScope recording(this, QStringLiteral("selectionItalic"), {QVariant::fromValue(i)}); if (formatRangeIf(QStringLiteral("italic"), i, i ? QStringLiteral("Italic") : QStringLiteral("Regular"))) return; if (formatNamedCharacterSelection({{"italic", i}}, QStringLiteral("Italic"))) return; forEachSelectedText([&](TextData &t) { t.italic = i; dropRunOverride(t, QStringLiteral("italic")); }, i ? QStringLiteral("Italic") : QStringLiteral("Regular")); }
qreal Backend::selectionLeading() const {
    const Node *n = firstSelectedText(); if (!n) return 0; const auto &t = textHead(const_cast<Node *>(n))->text;
    const auto props = characterQueryProperties(t); const int index = characterQueryIndex(t);
    return props.value("autoLeading", t.autoLeadingAt(index)).toBool() ? 0. : props.value("leading", t.storedLeadingAt(index)).toDouble();
}
qreal Backend::selectionAutoLeading() const {
    const Node *n = firstSelectedText(); if (!n) return 0; const auto &t = textHead(const_cast<Node *>(n))->text;
    const auto props = characterQueryProperties(t); const int index = characterQueryIndex(t);
    if (!props.value("autoLeading", t.autoLeadingAt(index)).toBool()) return props.value("leading", t.storedLeadingAt(index)).toDouble();
    const int paragraphIndex = m_paragraphEditContext || rangeActive() ? std::clamp(m_editRangeStart, 0, int(t.text.size())) : 0;
    return props.value("size", t.size).toDouble() * t.paragraphStyleAt(paragraphIndex).autoLeadingPercent / 100;
}
bool Backend::selectionLeadingAutomatic() const {
    const Node *n = firstSelectedText(); if (!n) return true; const auto &t = textHead(const_cast<Node *>(n))->text;
    return characterQueryProperties(t).value("autoLeading", t.autoLeadingAt(characterQueryIndex(t))).toBool();
}
bool Backend::selectionLeadingMixed() const {
    const Node *n = firstSelectedText(); if (!n) return false;
    const auto &t = textHead(const_cast<Node *>(n))->text;
    const int start = m_paragraphEditContext || rangeActive() ? std::clamp(m_editRangeStart, 0, int(t.text.size())) : 0;
    const int end = m_paragraphEditContext || rangeActive() ? std::min(int(t.text.size()), start + m_editRangeLength) : int(t.text.size());
    QSet<int> boundaries;
    for (const auto &run : t.runs) { boundaries.insert(run.start); boundaries.insert(run.start + run.length); }
    for (int index : t.segmentStarts()) boundaries.insert(index);
    for (int i : boundaries) {
        if (i <= start || i >= end) continue;
        if (t.autoLeadingAt(i) != t.autoLeadingAt(start) || t.effectiveLeadingAt(i) != t.effectiveLeadingAt(start)) return true;
    }
    if (!m_paragraphEditContext && !rangeActive() && t.hasNamedCharacterStyles()
        && (t.autoLeadingAt(int(t.text.size())) != t.autoLeadingAt(start) || t.effectiveLeadingAt(int(t.text.size())) != t.effectiveLeadingAt(start))) return true;
    return false;
}
void Backend::setSelectionLeading(qreal l) {
    CommandScope recording(this, QStringLiteral("selectionLeading"), {QVariant::fromValue(l)});
    if (!std::isfinite(l) || l < 0 || l > 100000) return;
    if (l == 0) { setSelectionLeadingAutomatic(true); return; }
    if (formatCharacterSelection({{QStringLiteral("leading"), l}, {QStringLiteral("autoLeading"), false}}, QStringLiteral("Leading"))) return;
    if (formatNamedCharacterSelection({{"leading", l}, {"autoLeading", false}}, QStringLiteral("Leading"))) return;
    forEachSelectedText([&](TextData &t) {
        t.lineHeight = l; if (t.autoLeading) t.autoLeading = false;
        t.applyRun(0, int(t.text.size()), {{QStringLiteral("leading"), QVariant()}, {QStringLiteral("autoLeading"), QVariant()}});
        if (t.terminalProps) { t.terminalProps->remove(QStringLiteral("leading")); t.terminalProps->remove(QStringLiteral("autoLeading")); }
    }, QStringLiteral("Leading"));
}
void Backend::setSelectionLeadingAutomatic(bool automatic) {
    if (!automatic) {
        const Node *n = firstSelectedText(); if (!n) return;
        const auto &t = textHead(const_cast<Node *>(n))->text;
        const qreal retained = t.storedLeadingAt(m_paragraphEditContext || rangeActive() ? m_editRangeStart : 0);
        setSelectionLeading(retained > 0 ? retained : selectionAutoLeading());
        return;
    }
    if (formatCharacterSelection({{QStringLiteral("autoLeading"), true}}, QStringLiteral("Automatic Leading"))) return;
    if (formatNamedCharacterSelection({{"autoLeading", true}}, QStringLiteral("Automatic Leading"))) return;
    forEachSelectedText([](TextData &t) {
        if (t.lineHeight > 0 || t.autoLeading) t.autoLeading = true;
        // Keep each run's inactive manual amount while changing its mode.
        t.applyRun(0, int(t.text.size()), {{QStringLiteral("autoLeading"), QVariant()}});
        if (t.terminalProps) t.terminalProps->remove(QStringLiteral("autoLeading"));
    }, QStringLiteral("Automatic Leading"));
}
qreal Backend::selectionTracking() const {
    const Node *n = firstSelectedText(); if (!n) return 0; const auto &t = textHead(const_cast<Node *>(n))->text;
    return t.hasNamedCharacterStyles() ? characterQueryProperties(t).value("tracking", t.letterSpacing).toDouble() : t.letterSpacing;
}
void Backend::setSelectionTracking(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionTracking"), {QVariant::fromValue(v)}); if (formatRangeIf(QStringLiteral("tracking"), v, QStringLiteral("Tracking"))) return; if (formatNamedCharacterSelection({{"tracking", v}}, QStringLiteral("Tracking"))) return; forEachSelectedText([&](TextData &t) { t.letterSpacing = v; dropRunOverride(t, QStringLiteral("tracking")); }, QStringLiteral("Tracking")); }
qreal Backend::selectionWordSpacing() const { const Node *n = firstSelectedText(); return n ? n->text.wordSpacing : 0; }
void Backend::setSelectionWordSpacing(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionWordSpacing"), {QVariant::fromValue(v)}); forEachSelectedText([&](TextData &t) { t.wordSpacing = v; }, QStringLiteral("Word Spacing")); }
qreal Backend::selectionBaselineShift() const {
    const Node *n = firstSelectedText(); if (!n) return 0; const auto &t = textHead(const_cast<Node *>(n))->text;
    return t.baselineShift + (t.hasNamedCharacterStyles() ? characterQueryProperties(t).value("baselineShift", 0.).toDouble() : 0.);
}
void Backend::setSelectionBaselineShift(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionBaselineShift"), {QVariant::fromValue(v)}); if (formatRangeIf(QStringLiteral("baselineShift"), v, QStringLiteral("Baseline Shift"))) return; if (formatNamedCharacterSelection({{"baselineShift", v}}, QStringLiteral("Baseline Shift"))) return; forEachSelectedText([&](TextData &t) { t.baselineShift = v; }, QStringLiteral("Baseline Shift")); }
qreal Backend::selectionScaleX() const { const Node *n = firstSelectedText(); return n ? n->text.scaleX : 100; }
void Backend::setSelectionScaleX(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionScaleX"), {QVariant::fromValue(v)}); forEachSelectedText([&](TextData &t) { t.scaleX = std::clamp<qreal>(v, 1, 1000); }, QStringLiteral("Horizontal Scale")); }
qreal Backend::selectionScaleY() const { const Node *n = firstSelectedText(); return n ? n->text.scaleY : 100; }
void Backend::setSelectionScaleY(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionScaleY"), {QVariant::fromValue(v)}); forEachSelectedText([&](TextData &t) { t.scaleY = std::clamp<qreal>(v, 1, 1000); }, QStringLiteral("Vertical Scale")); }

Backend::CharacterScaleSelection Backend::characterScaleSelection() const {
    CharacterScaleSelection result;
    bool seen = false;
    const auto include = [&](const QPointF &scale) {
        if (!seen) { result.value = scale; seen = true; }
        else { result.mixedX |= scale.x() != result.value.x(); result.mixedY |= scale.y() != result.value.y(); }
    };
    const auto selection = selectedNodes();
    const bool characterContext = selection.size() == 1 && selection.front()->type == NodeType::Text
        && (rangeActive() || m_paragraphEditContext);
    QSet<Node *> visited;
    for (Node *selected : selection) {
        std::vector<Node *> nodes{selected}; selected->collect(nodes);
        for (Node *node : nodes) {
            if (node->type != NodeType::Text) continue;
            Node *head = textHead(node);
            if (visited.contains(head)) continue;
            visited.insert(head);
            const auto &t = head->text;
            const int start = characterContext ? std::clamp(m_editRangeStart, 0, int(t.text.size())) : 0;
            const int end = characterContext ? start + std::min(m_editRangeLength, int(t.text.size()) - start) : int(t.text.size());
            if (characterContext && start == end) {
                const auto props = characterQueryProperties(t);
                include({props.value("characterScaleX", t.characterScaleX).toDouble(), props.value("characterScaleY", t.characterScaleY).toDouble()});
            } else include(t.characterScaleAt(start));
            for (const auto &run : t.runs) {
                if (run.start > start && run.start < end) include(t.characterScaleAt(run.start));
                const int runEnd = run.start + run.length;
                if (runEnd > start && runEnd < end) include(t.characterScaleAt(runEnd));
            }
            // A visible character selection excludes the virtual terminal;
            // the whole-story control includes its independently retained style.
            if (!characterContext) include(t.characterScaleAt(t.text.size()));
        }
    }
    return result;
}

qreal Backend::selectionCharacterScaleX() const { return characterScaleSelection().value.x(); }
qreal Backend::selectionCharacterScaleY() const { return characterScaleSelection().value.y(); }
bool Backend::selectionCharacterScaleXMixed() const { return characterScaleSelection().mixedX; }
bool Backend::selectionCharacterScaleYMixed() const { return characterScaleSelection().mixedY; }

bool Backend::allowTextCandidate(const TextData &text) {
    TextData resolved = text; QString resourceProblem;
    if (!m_doc->resolveTextStyles(resolved, &resourceProblem)) {
        setStatus(resourceProblem); emit selectionChanged(); return false;
    }
    if (!text.hasValidCharacterScales()) { setStatus(QStringLiteral("Invalid character scale.")); emit selectionChanged(); return false; }
    const QString problem = TextLayout::characterScaleProblem(resolved);
    if (!problem.isEmpty()) { setStatus(problem); emit selectionChanged(); return false; }
    return true;
}

bool Backend::allowCharacterScaleFormat(const QVariantMap &props) {
    if (!nonUnitCharacterScaleProps(props)) return true;
    for (Node *selected : selectedNodes()) {
        std::vector<Node *> nodes{selected}; selected->collect(nodes);
        for (Node *node : nodes) if (node->type == NodeType::Text && textHead(node)->text.kind != TextData::Point) {
            setStatus(QStringLiteral("Character scaling is supported for point text only.")); emit selectionChanged(); return false;
        }
    }
    return true;
}

void Backend::setSelectionCharacterScaleX(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionCharacterScaleX"), {QVariant::fromValue(v)});
    if (!TextData::validCharacterScale(v)) { setStatus(QStringLiteral("Character scale must be positive and at most 10000%.")); emit selectionChanged(); return; }
    const QString key = QStringLiteral("characterScaleX");
    if (!allowCharacterScaleFormat({{key, v}})) return;
    if (formatCharacterSelection({{key, v}}, QStringLiteral("Horizontal Character Scale"))) return;
    if (formatNamedCharacterSelection({{key, v}}, QStringLiteral("Horizontal Character Scale"))) return;
    forEachSelectedText([&](TextData &t) {
        t.characterScaleX = v;
        t.applyRun(0, int(t.text.size()), {{key, QVariant()}});
        if (t.terminalProps) t.terminalProps->remove(key);
    }, QStringLiteral("Horizontal Character Scale"), true);
}

void Backend::setSelectionCharacterScaleY(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionCharacterScaleY"), {QVariant::fromValue(v)});
    if (!TextData::validCharacterScale(v)) { setStatus(QStringLiteral("Character scale must be positive and at most 10000%.")); emit selectionChanged(); return; }
    const QString key = QStringLiteral("characterScaleY");
    if (!allowCharacterScaleFormat({{key, v}})) return;
    if (formatCharacterSelection({{key, v}}, QStringLiteral("Vertical Character Scale"))) return;
    if (formatNamedCharacterSelection({{key, v}}, QStringLiteral("Vertical Character Scale"))) return;
    forEachSelectedText([&](TextData &t) {
        t.characterScaleY = v;
        t.applyRun(0, int(t.text.size()), {{key, QVariant()}});
        if (t.terminalProps) t.terminalProps->remove(key);
    }, QStringLiteral("Vertical Character Scale"), true);
}

// One alignment control for every kind: point text has an anchor, area
// text a paragraph alignment; both are kept in step.
QString Backend::selectionTextAlign() const {
    return paragraphFormat(m_paragraphEditContext ? m_editRangeStart : 0).value(QStringLiteral("align"), QStringLiteral("left")).toString();
}
void Backend::setSelectionTextAlign(const QString &a) {
    CommandScope recording(this, QStringLiteral("selectionTextAlign"), {QVariant::fromValue(a)});
    TextParagraphOverride style; style.align = a; formatSelectedParagraph(style, QStringLiteral("Align Text"));
}
QString Backend::selectionDecoration() const {
    const Node *n = firstSelectedText(); if (!n) return QString(); const auto &t = textHead(const_cast<Node *>(n))->text;
    return t.hasNamedCharacterStyles() ? characterQueryProperties(t).value("decoration", t.decoration).toString() : t.decoration;
}
void Backend::setSelectionDecoration(const QString &d) {
    CommandScope recording(this, QStringLiteral("selectionDecoration"), {QVariant::fromValue(d)}); if (formatRangeIf(QStringLiteral("decoration"), d == QLatin1String("none") ? QVariant() : QVariant(d), QStringLiteral("Text Decoration"))) return; if (formatNamedCharacterSelection({{"decoration", d == "none" ? QString() : d}}, QStringLiteral("Text Decoration"))) return; forEachSelectedText([&](TextData &t) { t.decoration = d == QLatin1String("none") ? QString() : d; dropRunOverride(t, QStringLiteral("decoration")); }, QStringLiteral("Text Decoration")); }
QString Backend::selectionCase() const { const Node *n = firstSelectedText(); return n ? n->text.transformCase : QString(); }
void Backend::setSelectionCase(const QString &c) {
    CommandScope recording(this, QStringLiteral("selectionCase"), {QVariant::fromValue(c)}); forEachSelectedText([&](TextData &t) { t.transformCase = c == QLatin1String("none") ? QString() : c; }, QStringLiteral("Change Case")); }
QString Backend::selectionLanguage() const { const Node *n = firstSelectedText(); return n ? textHead(const_cast<Node *>(n))->text.language : QString(); }
void Backend::setSelectionLanguage(const QString &l) {
    CommandScope recording(this, QStringLiteral("selectionLanguage"), {QVariant::fromValue(l)}); forEachSelectedText([&](TextData &t) { t.language = l.trimmed(); }, QStringLiteral("Language")); }
qreal Backend::selectionStartOffset() const { const Node *n = firstSelectedText(); return n ? n->text.startOffset : 0; }
void Backend::setSelectionStartOffset(qreal o) {
    CommandScope recording(this, QStringLiteral("selectionStartOffset"), {QVariant::fromValue(o)}); forEachSelectedText([&](TextData &t) { t.startOffset = std::clamp<qreal>(o, 0, 1); }, QStringLiteral("Start Offset")); }
QVariantMap Backend::selectionFeatures() const {
    QVariantMap m; const Node *n = firstSelectedText();
    if (n) {
        const auto &t = textHead(const_cast<Node *>(n))->text;
        const auto features = t.featuresFor(t.hasNamedCharacterStyles() ? characterQueryProperties(t) : t.propsAt(0));
        for(auto it=features.cbegin();it!=features.cend();++it)m.insert(it.key(),it.value());
    }
    return m;
}
QVariantMap Backend::selectionAxes() const {
    QVariantMap m; const Node *n = firstSelectedText();
    if (n) for (auto it = n->text.axes.cbegin(); it != n->text.axes.cend(); ++it) m.insert(it.key(), it.value());
    return m;
}
bool Backend::selectionTextOverflow() const { const Node *n = firstSelectedText(); return n && n->text.kind != TextData::Point && n->textLayout().overflow; }
QRectF Backend::selectionTextBox() const { const Node *n = firstSelectedText(); return n ? n->text.box : QRectF(); }
int Backend::selectionLineCount() const { const Node *n = firstSelectedText(); return n ? n->textLayout().lines.size() : 0; }

void Backend::setSelectionFeature(const QString &tag, bool on) {
    if (tag.size() != 4) return;
    const QVariantMap properties{{"features", QVariantMap{{tag, on}}}};
    const auto label = QStringLiteral("OpenType %1").arg(featureName(tag));
    const auto *selectedText = firstSelectedText();
    if (selectedText && textHead(const_cast<Node *>(selectedText))->text.hasNamedCharacterStyles() && formatCharacterSelection(properties, label)) return;
    if (formatNamedCharacterSelection(properties, label)) return;
    // Kerning, ligatures and contextual alternates are on unless the file says
    // "tag" 0, so switching one off must be stored; other features simply drop.
    static const QStringList defaultOn{QStringLiteral("kern"), QStringLiteral("liga"), QStringLiteral("calt"), QStringLiteral("clig")};
    forEachSelectedText([&](TextData &t) {
        if (on) t.features.insert(tag, 1); else if (defaultOn.contains(tag)) t.features.insert(tag, 0); else t.features.remove(tag);
        // This command sets the whole selected story, including imported
        // per-character and insertion-point overrides of this feature.
        const auto clear=[&](QVariantMap &props) {
            auto features=props.value(QStringLiteral("features")).toMap();
            features.remove(tag);
            if(features.isEmpty())props.remove(QStringLiteral("features"));
            else props.insert(QStringLiteral("features"),features);
        };
        for(auto &run:t.runs)clear(run.props);
        if(t.terminalProps)clear(*t.terminalProps);
    }, QStringLiteral("OpenType %1").arg(featureName(tag)));
}
void Backend::setSelectionAxis(const QString &tag, qreal value) {
    if (tag.size() != 4) return;
    forEachSelectedText([&](TextData &t) {
        t.axes.insert(tag, value);
        // The weight axis and the weight property are the same thing to Qt; keep them together.
        if (tag == QLatin1String("wght")) t.weight = int(std::clamp<qreal>(value, 1, 1000));
    }, QStringLiteral("Axis %1").arg(tag));
}
void Backend::clearSelectionAxes() { forEachSelectedText([&](TextData &t) { t.axes.clear(); }, QStringLiteral("Reset Axes")); }

void Backend::insertGlyph(const QString &text) {
    if (text.isEmpty() || !firstSelectedText()) { setStatus(QStringLiteral("Select a text object to insert into")); return; }
    forEachSelectedText([&](TextData &t) { t.replaceText(t.text + text); }, QStringLiteral("Insert Glyph"));
}

void Backend::setSelectionTextBox(qreal x, qreal y, qreal w, qreal h) {
    forEachSelectedText([&](TextData &t) { if (t.kind == TextData::Area) t.box = QRectF(x, y, std::max<qreal>(w, 1), std::max<qreal>(h, 1)); }, QStringLiteral("Text Frame"));
}

void Backend::setSelectionTextKind(const QString &kind) {
    CommandScope recording(this, QStringLiteral("setSelectionTextKind"), {QVariant::fromValue(kind)});
    const TextData::Kind want = kind == QLatin1String("area") ? TextData::Area : TextData::Point;
    if (want != TextData::Point) for (Node *selected : selectedNodes()) {
        std::vector<Node *> nodes{selected}; selected->collect(nodes);
        for (Node *node : nodes) if (node->type == NodeType::Text && node->text.kind != want && nonUnitCharacterScales(textHead(node)->text)) {
            setStatus(QStringLiteral("This text cannot currently be converted to area text.")); return;
        }
    }
    forEachSelectedShape([&](Node *n) {
        if (n->type != NodeType::Text || n->text.kind == want) return;
        TextData &t = n->text;
        const TextLayoutResult lay = n->textLayout();
        if (want == TextData::Area) {
            // A frame that just holds the lines as they are, with some room to type.
            QRectF b = lay.bounds.isValid() ? lay.bounds : QRectF(t.pos, QSizeF(t.size * 8, t.size));
            b.setTop(std::min(b.top(), t.pos.y() - lay.ascent));
            b.adjust(0, 0, t.size, lay.lineHeight);
            if (t.anchor == QLatin1String("middle")) t.align = QStringLiteral("center"); else if (t.anchor == QLatin1String("end")) t.align = QStringLiteral("right");
            t.box = b;
            t.kind = TextData::Area;
        } else {
            t.pos = lay.lines.isEmpty() ? t.box.topLeft() + QPointF(0, lay.ascent) : lay.lines.first().origin;
            if (t.align == QLatin1String("center")) { t.anchor = QStringLiteral("middle"); t.pos.setX(t.box.center().x()); }
            else if (t.align == QLatin1String("right")) { t.anchor = QStringLiteral("end"); t.pos.setX(t.box.right()); }
            else t.anchor = QStringLiteral("start");
            t.pathRef.clear();
            t.kind = TextData::Point;
        }
    }, want == TextData::Area ? QStringLiteral("Convert to Area Text") : QStringLiteral("Convert to Point Text"));
}

bool Backend::canTextOnPath() const {
    const auto sel = selectedNodes();
    if (sel.size() != 2) return false;
    const bool a = sel[0]->type == NodeType::Text && sel[1]->isShape() && sel[1]->type != NodeType::Text;
    const bool b = sel[1]->type == NodeType::Text && sel[0]->isShape() && sel[0]->type != NodeType::Text;
    return a || b;
}

void Backend::textOnPath() {
    if (!canTextOnPath()) { setStatus(QStringLiteral("Select one text object and one path")); return; }
    auto sel = selectedNodes();
    Node *text = sel[0]->type == NodeType::Text ? sel[0] : sel[1];
    Node *path = text == sel[0] ? sel[1] : sel[0];
    TextData candidate = text->text; candidate.kind = TextData::OnPath; candidate.pathRef = path->id;
    if (!allowTextCandidate(candidate)) return;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Text on Path"));
    {
        NodeProps b = path->props(), a = b;
        // The path becomes the invisible guide, as in every other tool.
        a.style.fill = Paint::none(); a.style.stroke.paint = Paint::none();
        if (a != b) st->push(new SetPropsCommand(m_doc, path->id, b, a, QStringLiteral("Text on Path")));
    }
    {
        NodeProps b = text->props(), a = b;
        a.text.kind = TextData::OnPath; a.text.pathRef = path->id; a.text.startOffset = 0;
        st->push(new SetPropsCommand(m_doc, text->id, b, a, QStringLiteral("Text on Path")));
    }
    st->endMacro();
    setSelection({text->id});
    setStatus(QStringLiteral("Text follows the path — drag the Start Offset to slide it along"));
}

void Backend::releaseTextPath() {
    forEachSelectedShape([&](Node *n) {
        if (n->type != NodeType::Text || n->text.kind != TextData::OnPath) return;
        const QPainterPath g = n->textPathGeometry();
        TextData &t = n->text;
        if (!g.isEmpty()) t.pos = g.pointAtPercent(std::clamp<qreal>(t.startOffset, 0, 1));
        t.kind = TextData::Point; t.pathRef.clear(); t.startOffset = 0;
    }, QStringLiteral("Release Text from Path"));
}

QString Backend::addAreaTextAt(const QRectF &docRect) {
    auto n = std::make_unique<Node>(NodeType::Text);
    n->text.kind = TextData::Area;
    n->text.box = docRect.normalized();
    n->text.size = 24;
    applyDefault(n.get());
    n->name.clear();
    return addShape(std::move(n), QStringLiteral("Add Area Text"));
}

// ── fonts ───────────────────────────────────────────────────────────────

QStringList Backend::fontFamilies() {
    QStringList f = QFontDatabase::families(QFontDatabase::Any);
    f.erase(std::remove_if(f.begin(), f.end(), [](const QString &x) { return x.startsWith(QLatin1Char('.')) || QFontDatabase::isPrivateFamily(x); }), f.end());
    return f;
}

QStringList Backend::fontStyles(const QString &family) { return QFontDatabase::styles(family); }

namespace {
quint16 be16(const QByteArray &b, int at) { return at + 1 < b.size() ? quint16((quint8(b[at]) << 8) | quint8(b[at + 1])) : 0; }
qint32 be32(const QByteArray &b, int at) { return at + 3 < b.size() ? qint32((quint32(quint8(b[at])) << 24) | (quint32(quint8(b[at + 1])) << 16) | (quint32(quint8(b[at + 2])) << 8) | quint32(quint8(b[at + 3]))) : 0; }
QString tag4(const QByteArray &b, int at) { return at + 3 < b.size() ? QString::fromLatin1(b.mid(at, 4)) : QString(); }
}

// The variable axes straight from the font's `fvar` table (Qt exposes no
// API for listing them, only for setting them).
QVariantList Backend::fontAxes(const QString &family) {
    QVariantList out;
    if (family.isEmpty()) return out;
    const QRawFont rf = QRawFont::fromFont(QFont(family));
    const QByteArray fvar = rf.fontTable("fvar");
    if (fvar.size() < 16) return out;
    const int axesOffset = be16(fvar, 4), axisCount = be16(fvar, 8), axisSize = be16(fvar, 10);
    static const QMap<QString, QString> names = {{QStringLiteral("wght"), QStringLiteral("Weight")}, {QStringLiteral("wdth"), QStringLiteral("Width")}, {QStringLiteral("opsz"), QStringLiteral("Optical Size")},
                                                 {QStringLiteral("slnt"), QStringLiteral("Slant")}, {QStringLiteral("ital"), QStringLiteral("Italic")}, {QStringLiteral("GRAD"), QStringLiteral("Grade")},
                                                 {QStringLiteral("XTRA"), QStringLiteral("Counter Width")}, {QStringLiteral("YOPQ"), QStringLiteral("Thin Stroke")}, {QStringLiteral("CASL"), QStringLiteral("Casual")},
                                                 {QStringLiteral("MONO"), QStringLiteral("Monospace")}, {QStringLiteral("CRSV"), QStringLiteral("Cursive")}};
    for (int i = 0; i < axisCount && i < 32; ++i) {
        const int at = axesOffset + i * std::max(axisSize, 20);
        if (at + 20 > fvar.size()) break;
        const QString tag = tag4(fvar, at);
        const qreal mn = be32(fvar, at + 4) / 65536.0, def = be32(fvar, at + 8) / 65536.0, mx = be32(fvar, at + 12) / 65536.0;
        const bool hidden = be16(fvar, at + 16) & 0x0001;
        if (hidden) continue;
        out << QVariantMap{{QStringLiteral("tag"), tag}, {QStringLiteral("name"), names.value(tag, tag)}, {QStringLiteral("min"), mn}, {QStringLiteral("def"), def}, {QStringLiteral("max"), mx}};
    }
    return out;
}

// Feature tags the font declares in GSUB and GPOS.
QStringList Backend::fontFeatures(const QString &family) {
    QStringList tags;
    if (family.isEmpty()) return tags;
    const QRawFont rf = QRawFont::fromFont(QFont(family));
    for (const char *table : {"GSUB", "GPOS"}) {
        const QByteArray t = rf.fontTable(table);
        if (t.size() < 10) continue;
        const int featureList = be16(t, 6);
        const int count = be16(t, featureList);
        for (int i = 0; i < count && i < 256; ++i) {
            const QString tag = tag4(t, featureList + 2 + i * 6);
            if (!tag.isEmpty() && !tags.contains(tag)) tags << tag;
        }
    }
    tags.sort();
    return tags;
}

QString Backend::featureName(const QString &tag) {
    static const QMap<QString, QString> names = {
        {QStringLiteral("liga"), QStringLiteral("Standard ligatures")}, {QStringLiteral("dlig"), QStringLiteral("Discretionary ligatures")},
        {QStringLiteral("clig"), QStringLiteral("Contextual ligatures")}, {QStringLiteral("hlig"), QStringLiteral("Historical ligatures")},
        {QStringLiteral("calt"), QStringLiteral("Contextual alternates")}, {QStringLiteral("salt"), QStringLiteral("Stylistic alternates")},
        {QStringLiteral("smcp"), QStringLiteral("Small caps")}, {QStringLiteral("c2sc"), QStringLiteral("Caps to small caps")},
        {QStringLiteral("case"), QStringLiteral("Case-sensitive forms")}, {QStringLiteral("cpsp"), QStringLiteral("Capital spacing")},
        {QStringLiteral("onum"), QStringLiteral("Oldstyle figures")}, {QStringLiteral("lnum"), QStringLiteral("Lining figures")},
        {QStringLiteral("tnum"), QStringLiteral("Tabular figures")}, {QStringLiteral("pnum"), QStringLiteral("Proportional figures")},
        {QStringLiteral("frac"), QStringLiteral("Fractions")}, {QStringLiteral("afrc"), QStringLiteral("Alternative fractions")},
        {QStringLiteral("ordn"), QStringLiteral("Ordinals")}, {QStringLiteral("sups"), QStringLiteral("Superscript")}, {QStringLiteral("subs"), QStringLiteral("Subscript")},
        {QStringLiteral("numr"), QStringLiteral("Numerators")}, {QStringLiteral("dnom"), QStringLiteral("Denominators")},
        {QStringLiteral("zero"), QStringLiteral("Slashed zero")}, {QStringLiteral("kern"), QStringLiteral("Kerning")},
        {QStringLiteral("swsh"), QStringLiteral("Swashes")}, {QStringLiteral("titl"), QStringLiteral("Titling")}, {QStringLiteral("unic"), QStringLiteral("Unicase")},
        {QStringLiteral("locl"), QStringLiteral("Localized forms")}, {QStringLiteral("ccmp"), QStringLiteral("Glyph composition")}, {QStringLiteral("mark"), QStringLiteral("Mark positioning")}, {QStringLiteral("mkmk"), QStringLiteral("Mark-to-mark")},
        {QStringLiteral("aalt"), QStringLiteral("All alternates")}, {QStringLiteral("rvrn"), QStringLiteral("Required variation alternates")}};
    if (names.contains(tag)) return names.value(tag);
    if (tag.startsWith(QLatin1String("ss")) && tag.size() == 4) return QStringLiteral("Stylistic set %1").arg(tag.mid(2).toInt());
    if (tag.startsWith(QLatin1String("cv")) && tag.size() == 4) return QStringLiteral("Character variant %1").arg(tag.mid(2).toInt());
    return tag;
}

// The blocks the Glyphs panel shows, by name, in panel order.
static const QList<QPair<QString, QList<QPair<uint, uint>>>> &glyphBlocks() {
    static const QList<QPair<QString, QList<QPair<uint, uint>>>> blocks = {
        {QStringLiteral("Basic Latin"), {{0x21u, 0x7Eu}}},
        {QStringLiteral("Latin-1"), {{0xA1u, 0xFFu}}},
        {QStringLiteral("Latin Extended"), {{0x100u, 0x24Fu}}},
        {QStringLiteral("Greek & Cyrillic"), {{0x370u, 0x3FFu}, {0x400u, 0x4FFu}}},
        {QStringLiteral("Punctuation"), {{0x2010u, 0x206Fu}}},
        {QStringLiteral("Currency & Letterlike"), {{0x20A0u, 0x20CFu}, {0x2100u, 0x214Fu}}},
        {QStringLiteral("Arrows & Maths"), {{0x2190u, 0x21FFu}, {0x2200u, 0x22FFu}}},
        {QStringLiteral("Shapes & Symbols"), {{0x25A0u, 0x27BFu}}}};
    return blocks;
}

QStringList Backend::glyphSections() {
    QStringList out; for (const auto &b : glyphBlocks()) out << b.first; return out;
}

QStringList Backend::glyphs(const QString &family, const QString &section, const QString &filter) {
    QStringList out;
    if (family.isEmpty()) return out;
    const QRawFont rf = QRawFont::fromFont(QFont(family));
    // A search looks through every block; otherwise the chosen block shows.
    QList<QPair<uint, uint>> ranges;
    for (const auto &b : glyphBlocks()) if (!filter.trimmed().isEmpty() || b.first == section) ranges << b.second;
    if (ranges.isEmpty()) ranges = glyphBlocks().first().second;
    const QString want = filter.trimmed().toLower();
    const QStringList words = want.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    // "U+00e9" or two or more hex digits look for a code point; one letter
    // such as "a" is that character, not every code containing an a.
    static const QRegularExpression hexDigits(QStringLiteral("^[0-9a-f]{2,}$"));
    const bool byCode = want.startsWith(QLatin1String("u+")) || hexDigits.match(want).hasMatch();
    // The Unicode character name ("RIGHTWARDS ARROW", "GREEK SMALL LETTER
    // ALPHA") matches when it contains every word searched for. A single
    // letter searches for that character only, not every name holding it.
    const auto nameMatches = [&](uint c) {
        if (want.size() < 2) return false;
        char buf[128]; UErrorCode err = U_ZERO_ERROR;
        const int32_t n = u_charName(UChar32(c), U_UNICODE_CHAR_NAME, buf, sizeof buf, &err);
        if (U_FAILURE(err) || n <= 0) return false;
        const QString name = QString::fromLatin1(buf, n).toLower();
        for (const QString &w : words) if (!name.contains(w)) return false;
        return true;
    };
    for (const auto &r : ranges) {
        for (uint c = r.first; c <= r.second; ++c) {
            const QChar ch(c);
            if (!ch.isPrint() || ch.isSpace() || !rf.supportsCharacter(c)) continue;
            if (!want.isEmpty() && !QString(ch).toLower().contains(want) && !(byCode && QStringLiteral("U+%1").arg(c, 4, 16, QLatin1Char('0')).toLower().contains(want)) && !nameMatches(c)) continue;
            out << QString(ch);
            if (out.size() >= 512) return out;
        }
    }
    return out;
}

// ── text styles ─────────────────────────────────────────────

TextStyle Backend::presetTextStyle(const QString &name) {
    TextStyle st; st.name = name;
    TextData &t = st.props;
    t.family = QStringLiteral("Inter");
    if (name == QLatin1String("Heading")) { t.size = 64; t.weight = 700; t.letterSpacing = -1; t.lineHeight = 68; }
    else if (name == QLatin1String("Subheading")) { t.size = 32; t.weight = 600; t.letterSpacing = 2; t.transformCase = QStringLiteral("uppercase"); t.lineHeight = 40; }
    else if (name == QLatin1String("Body")) { t.size = 16; t.weight = 400; t.lineHeight = 24; }
    else if (name == QLatin1String("Caption")) { t.size = 12; t.weight = 500; t.letterSpacing = 1; t.transformCase = QStringLiteral("uppercase"); t.lineHeight = 16; }
    else if (name == QLatin1String("Small")) { t.size = 10; t.weight = 400; t.lineHeight = 14; }
    else st.name.clear();
    return st;
}

QVariantList Backend::documentTextStyles() const {
    QVariantList out;
    auto add = [&](const TextStyle &st, bool preset) {
        out << QVariantMap{{QStringLiteral("name"), st.name}, {QStringLiteral("family"), st.props.family}, {QStringLiteral("size"), st.props.size},
                           {QStringLiteral("weight"), st.props.weight}, {QStringLiteral("italic"), st.props.italic}, {QStringLiteral("case"), st.props.transformCase},
                           {QStringLiteral("tracking"), st.props.letterSpacing}, {QStringLiteral("preset"), preset}};
    };
    for (const TextStyle &st : m_doc->textStyles) add(st, false);
    for (const char *n : {"Heading", "Subheading", "Body", "Caption", "Small"})
        if (m_doc->textStyleIndex(QString::fromLatin1(n)) < 0) add(presetTextStyle(QString::fromLatin1(n)), true);
    return out;
}

void Backend::applyTextStyle(const QString &name) {
    const int i = m_doc->textStyleIndex(name);
    const TextStyle st = i >= 0 ? m_doc->textStyles[i] : presetTextStyle(name);
    if (st.name.isEmpty()) return;
    if (!firstSelectedText()) { setStatus(QStringLiteral("Select a text object to apply “%1”").arg(name)); return; }
    if (!TextData::validCharacterScale(st.props.characterScaleX) || !TextData::validCharacterScale(st.props.characterScaleY)) {
        setStatus(QStringLiteral("The text style has invalid character scaling.")); return;
    }
    if (!allowCharacterScaleFormat({{QStringLiteral("characterScaleX"), st.props.characterScaleX}, {QStringLiteral("characterScaleY"), st.props.characterScaleY}})) return;
    transformSelectedText([&](TextData &t, QString *error) {
        const TextData &p = st.props;
        t.family = p.family; t.size = p.size; t.weight = p.weight; t.italic = p.italic;
        t.autoLeading = p.autoLeading; t.autoLeadingPercent = p.autoLeadingPercent; t.leadingType = p.leadingType;
        t.lineHeight = p.lineHeight; t.letterSpacing = p.letterSpacing; t.wordSpacing = p.wordSpacing; t.baselineShift = p.baselineShift;
        t.scaleX = p.scaleX; t.scaleY = p.scaleY; t.decoration = p.decoration; t.transformCase = p.transformCase; t.language = p.language;
        t.characterScaleX = p.characterScaleX; t.characterScaleY = p.characterScaleY;
        t.features = p.features; t.axes = p.axes;
        if (t.kind == TextData::Area) t.align = p.align; else t.anchor = p.anchor;
        t.indentLeft = p.indentLeft; t.indentRight = p.indentRight; t.indentFirst = p.indentFirst;
        t.spaceBefore = p.spaceBefore; t.spaceAfter = p.spaceAfter;
        if (t.hasNamedCharacterStyles()) {
            QVariantMap features; const CharacterStyles::Resolved defaults;
            for (auto it = defaults.features.cbegin(); it != defaults.features.cend(); ++it) features[it.key()] = int(it.value());
            for (auto it = p.features.cbegin(); it != p.features.cend(); ++it) if (defaults.features.contains(it.key())) features[it.key()] = it.value();
            const QVariantMap properties{{"family", p.family}, {"weight", p.weight}, {"italic", p.italic}, {"size", p.size},
                {"leading", p.lineHeight}, {"autoLeading", p.autoLeading.value_or(p.lineHeight <= 0)}, {"tracking", p.letterSpacing},
                {"baselineShift", 0.}, {"decoration", p.decoration}, {"characterScaleX", p.characterScaleX}, {"characterScaleY", p.characterScaleY}, {"features", features}};
            if (!CharacterStyles::formatLegacy(t, 0, int(t.text.size()), properties, error)) return false;
            CharacterStyles::Insertion terminal;
            if (!CharacterStyles::prepareInsertion(t, int(t.text.size()), 0, properties, terminal, error)) return false;
            t.characterStyleBindings.terminal() = terminal.association;
            if (!CharacterStyles::project(t, error)) return false;
        }
        { // Apply the uniform paragraph values through both legacy and named overrides.
            TextParagraphOverride local;
            local.align = t.kind == TextData::Area ? p.align : p.anchor == QLatin1String("middle")
                ? QStringLiteral("center") : p.anchor == QLatin1String("end") ? QStringLiteral("right") : QStringLiteral("left");
            local.indentLeft = p.indentLeft; local.indentRight = p.indentRight; local.indentFirst = p.indentFirst;
            local.spaceBefore = p.spaceBefore; local.spaceAfter = p.spaceAfter; local.autoLeadingPercent = p.autoLeadingPercent; local.leadingType = p.leadingType;
            if (!t.applyParagraphStyle(0, int(t.text.size()), local) || !t.applyParagraphStyle(int(t.text.size()), 0, local)) return false;
        }
        return true;
    }, QStringLiteral("Apply Style “%1”").arg(name));
}

void Backend::saveTextStyle(const QString &nameIn) {
    const Node *n = firstSelectedText();
    const QString name = nameIn.trimmed();
    if (!n || name.isEmpty()) { setStatus(QStringLiteral("Select a text object and name the style")); return; }
    TextStyle st; st.name = name; st.props = textHead(const_cast<Node *>(n))->text;
    const auto source = st.props; const int index = characterQueryIndex(source);
    const auto properties = characterQueryProperties(source);
    st.props.family = properties.value("family", source.family).toString(); st.props.size = properties.value("size", source.size).toDouble();
    st.props.weight = properties.value("weight", source.weight).toInt(); st.props.italic = properties.value("italic", source.italic).toBool();
    st.props.letterSpacing = properties.value("tracking", source.letterSpacing).toDouble();
    st.props.baselineShift = source.baselineShift + properties.value("baselineShift", 0.).toDouble();
    st.props.lineHeight = properties.value("leading", source.storedLeadingAt(index)).toDouble();
    st.props.autoLeading = properties.value("autoLeading", source.autoLeadingAt(index)).toBool();
    st.props.characterScaleX = properties.value("characterScaleX", source.characterScaleX).toDouble(); st.props.characterScaleY = properties.value("characterScaleY", source.characterScaleY).toDouble();
    st.props.decoration = properties.value("decoration", source.decoration).toString(); st.props.features = source.featuresFor(properties);
    { // A uniform preset captures the selected effective paragraph, including point alignment.
        const int paragraphIndex = m_paragraphEditContext || rangeActive() ? std::clamp(m_editRangeStart, 0, int(source.text.size())) : 0;
        const auto paragraph = source.paragraphStyleAt(paragraphIndex);
        st.props.align = paragraph.align;
        st.props.anchor = paragraph.align == QLatin1String("center") ? QStringLiteral("middle")
            : paragraph.align == QLatin1String("right") ? QStringLiteral("end") : QStringLiteral("start");
        st.props.indentLeft = paragraph.indentLeft; st.props.indentRight = paragraph.indentRight; st.props.indentFirst = paragraph.indentFirst;
        st.props.spaceBefore = paragraph.spaceBefore; st.props.spaceAfter = paragraph.spaceAfter;
        st.props.autoLeadingPercent = paragraph.autoLeadingPercent; st.props.leadingType = paragraph.leadingType;
    }
    st.props.text.clear(); st.props.pos = QPointF(); st.props.box = QRectF(); st.props.pathRef.clear(); st.props.kind = TextData::Point; st.props.startOffset = 0;
    st.props.pointLayoutVersion = 0; // Rendering choice is not a character preset.
    st.props.paragraphStyleBindings.clear(); st.props.characterStyleBindings = {}; // Presets copy values; they do not associate resources.
    st.props.runs.clear(); st.props.terminalProps.reset(); st.props.paragraphStyles.clear(); st.props.paragraphTabs.clear(); st.props.svgPositions.clear();
    st.props.vertical = false; st.props.direction.clear(); st.props.firstBaselineMode = -1; st.props.firstBaselineMin = 0; st.props.tabs.clear(); st.props.hyphenate = false;
    st.props.linkPrev.clear(); st.props.linkNext.clear(); st.props.characterStyleResolver = {}; st.props.characterStyleDefinitions.clear(); st.props.characterStyleColorProfile = QStringLiteral("sRGB");
    QList<TextStyle> next = m_doc->textStyles;
    const int i = m_doc->textStyleIndex(name);
    if (i >= 0) next[i] = st; else next.append(st);
    m_doc->undoStack()->push(new SetTextStylesCommand(m_doc, next, i >= 0 ? QStringLiteral("Update Style “%1”").arg(name) : QStringLiteral("New Style “%1”").arg(name)));
    setStatus(QStringLiteral("Style “%1” saved with the document").arg(name));
}

void Backend::deleteTextStyle(const QString &name) {
    const int i = m_doc->textStyleIndex(name);
    if (i < 0) return;
    QList<TextStyle> next = m_doc->textStyles;
    next.removeAt(i);
    m_doc->undoStack()->push(new SetTextStylesCommand(m_doc, next, QStringLiteral("Delete Style “%1”").arg(name)));
}

// ── Shape Builder ───────────────────────────────────────────────────────

void Backend::setShapeGap(qreal g) {
    if (!std::isfinite(g)) return;
    if (Node *group = selectedLivePaintGroup(); group && group->effectivelyLocked()) return;
    g = std::clamp<qreal>(g, 0, 200);
    if (qFuzzyCompare(shapeGap() + 1, g + 1)) return;
    m_shapeGap = g;
    if (m_tool == QLatin1String("livepaint")) {
        if (Node *group = selectedLivePaintGroup()) {
            NodeProps before = group->props(), after = before; after.livePaintGap = g;
            m_doc->undoStack()->push(new SetPropsCommand(m_doc, group->id, before, after, tr("Live Paint Gap")));
        }
        beginShapeBuilder();
        emit sceneChanged();
    }
    emit viewChanged();
}

// Cut the selected shapes into the regions the pointer can address. Text
// and groups are converted on the fly (their fill outline is what counts),
// so anything with an area takes part.
bool Backend::beginShapeBuilder() {
    endShapeBuilder();
    if (m_tool == QLatin1String("livepaint")) return beginLivePaint();
    QList<QPainterPath> paths;
    QStringList ids;
    // Back to front, so region sources read in stacking order.
    std::vector<Node *> all;
    m_doc->root()->collect(all);
    for (Node *n : all) {
        if (!m_selection.contains(n->id) || !n->isShape() || n->type == NodeType::Line) continue;
        if (!n->effectivelyVisible() || n->effectivelyLocked()) continue;
        QPainterPath p = n->worldPath();
        if (m_shapeGap > 0) p = Geometry::closeGaps(p, m_shapeGap);
        if (Geometry::area(p) <= 0.05) continue;
        paths << p;
        ids << n->id;
    }
    // Live Paint fills the inside of a single shape too.
    if (paths.size() < (m_tool == QLatin1String("livepaint") ? 1 : 2)) {
        setStatus(m_tool == QLatin1String("livepaint") ? QStringLiteral("Live Paint: select the shapes whose regions you want to fill, then click a region") : QStringLiteral("Shape Builder needs two or more overlapping shapes"));
        return false;
    }
    qreal total = 0;
    for (const QPainterPath &p : std::as_const(paths)) total += Geometry::area(p);
    // Booleans between a curve and a straight edge leave slivers, so the
    // "is anything really here" threshold scales with the artwork.
    m_regionEpsilon = std::max<qreal>(0.05, total / paths.size() * 0.002);
    m_regions = Geometry::buildRegions(paths, m_regionEpsilon);
    m_regionSources = ids;
    if (m_regions.isEmpty()) { setStatus(QStringLiteral("Those shapes do not overlap")); return false; }
    setStatus(m_tool == QLatin1String("livepaint") ? QStringLiteral("Live Paint: click a region to fill it with the default fill; Alt+click samples a region's colour") : QStringLiteral("Shape Builder: drag across regions to merge, Alt to erase"));
    return true;
}

void Backend::endShapeBuilder() { m_regions.clear(); m_regionSources.clear(); m_regionKeys.clear(); m_livePaintPreview.reset(); m_regionEpsilon = 0.05; }

const QPainterPath &Backend::shapeRegionPath(int i) const {
    refreshLivePaintRegions();
    static const QPainterPath empty;
    return i >= 0 && i < m_regions.size() ? m_regions[i].path : empty;
}

int Backend::shapeRegionAt(const QPointF &docPoint) const {
    refreshLivePaintRegions();
    // Front-most region wins where they touch along an edge.
    for (int i = m_regions.size() - 1; i >= 0; --i) if (m_regions[i].path.contains(docPoint)) return i;
    return -1;
}

// Merge takes the chosen regions out of the shapes that own them and puts
// them back as one new path; erase just takes them out. Either way each
// source shape keeps whatever of it was not consumed, and a shape reduced
// to nothing is removed. One undo step.
void Backend::applyShapeBuilder(const QList<int> &regions, bool erase) {
    QList<int> picked;
    for (int i : regions) if (i >= 0 && i < m_regions.size() && !picked.contains(i)) picked << i;
    if (picked.isEmpty()) return;

    QPainterPath consumed;
    QSet<int> touched;
    for (int i : std::as_const(picked)) {
        consumed = consumed.isEmpty() ? m_regions[i].path : consumed.united(m_regions[i].path);
        for (int srcIndex : m_regions[i].sources) touched.insert(srcIndex);
    }
    consumed = consumed.simplified();
    if (Geometry::area(consumed) <= m_regionEpsilon) return;

    // Style and stacking position of the result: the front-most shape that
    // covered the first region the drag entered.
    const QList<int> &firstSources = m_regions[picked.first()].sources;
    const int styleIndex = firstSources.isEmpty() ? touched.values().first() : firstSources.last();
    Node *styleNode = m_doc->find(m_regionSources.value(styleIndex));
    if (!styleNode || !styleNode->parent) return;
    const NodeProps styleProps = styleNode->props();
    const QString parentId = styleNode->parent->id;
    const int insertAt = styleNode->indexInParent() + 1;

    UndoStack *st = m_doc->undoStack();
    const QString label = erase ? QStringLiteral("Shape Builder Erase") : QStringLiteral("Shape Builder");
    st->beginMacro(label);
    QStringList removed;
    for (int srcIndex : std::as_const(touched)) {
        Node *n = m_doc->find(m_regionSources.value(srcIndex));
        if (!n) continue;
        const QPainterPath whole = n->worldPath();
        const QPainterPath left = whole.subtracted(consumed).simplified();
        if (Geometry::area(left) <= std::max(m_regionEpsilon, Geometry::area(whole) * 0.005)) { removed << n->id; continue; }
        NodeProps before = n->props(), after = before;
        // The remainder is a path in document space, so the node loses its
        // own transform and its shape-specific fields with it.
        after.type = NodeType::Path;
        after.path = PathData::fromPainterPath(n->worldTransform().inverted().map(left));
        after.extraAttrs.remove(QStringLiteral("omavector:shape"));
        after.extraAttrs.remove(QStringLiteral("omavector:sides"));
        after.extraAttrs.remove(QStringLiteral("omavector:ratio"));
        st->push(new SetPropsCommand(m_doc, n->id, before, after, label));
    }
    QString newId;
    if (!erase) {
        auto result = std::make_unique<Node>(NodeType::Path);
        result->style = styleProps.style;
        result->name = styleProps.name;
        result->path = PathData::fromPainterPath(consumed);
        auto *cmd = new InsertNodeCommand(m_doc, parentId, insertAt, std::move(result), label);
        newId = cmd->nodeId();
        st->push(cmd);
    }
    for (const QString &id : std::as_const(removed)) st->push(new RemoveNodeCommand(m_doc, id, label));
    st->endMacro();
    if (!newId.isEmpty()) setSelection({newId});
    else { QStringList keep = m_selection; for (const QString &id : std::as_const(removed)) keep.removeAll(id); setSelection(keep); }
    setStatus(erase ? QStringLiteral("Erased %1 region(s)").arg(picked.size()) : QStringLiteral("Merged %1 region(s)").arg(picked.size()));
    endShapeBuilder();
}

void Backend::makeClippingMask() { makeClip(false); }
void Backend::releaseClippingMask() { releaseClip(false); }
void Backend::makeOpacityMask() { makeClip(true); }
void Backend::releaseOpacityMask() { releaseClip(true); }

void Backend::undo() {
    if (m_macroRecorder) m_macroRecorder->unsupported(QStringLiteral("Undo"));
    if (Scripting::rejectOperation(this, tr("Undo"))) return;
    // A gesture or a path being drawn takes the key first: the canvas that
    // spent it there says so, and the history stays where it is.
    m_historyRequest = -1; m_historyRequestConsumed = false;
    emit interactionCancelRequested();
    m_historyRequest = 0;
    if (m_historyRequestConsumed) return;
    cancelEdit();
    // A new text abandoned while still empty was never made: its step goes
    // from the history altogether rather than to Redo.
    bool forget = false;
    if (freshTextOnTop()) { forget = m_doc->find(m_freshTextId)->text.text.isEmpty(); m_freshTextId.clear(); }
    UndoStack *stack = m_doc->undoStack(); const int was = stack->index();
    stack->undo();
    // An obsolete step is dropped without being run, so it is undone first and dropped from Redo.
    if (forget && stack->index() == was - 1 && stack->count() > stack->index()) { const_cast<QUndoCommand *>(stack->command(stack->index()))->setObsolete(true); stack->redo(); }
    // Linked-image edits undone: the resource list follows. Undo changes no
    // file on disk, so known files keep their stamps; new ones are hashed.
    scheduleExternalScan(false);
}
void Backend::redo() {
    if (m_macroRecorder) m_macroRecorder->unsupported(QStringLiteral("Redo"));
    if (Scripting::rejectOperation(this, tr("Redo"))) return;
    m_historyRequest = 1; m_historyRequestConsumed = false;
    emit interactionCancelRequested();
    m_historyRequest = 0;
    if (m_historyRequestConsumed) return;
    cancelEdit(); m_doc->undoStack()->redo();
    scheduleExternalScan(false);
}

void Backend::copy() {
    const auto sel = selectedNodes();
    if (sel.empty()) return;
    QList<const Node *> nodes; for (Node *n : sel) nodes << n;
    const QString svg = SvgIo::writeFragment(nodes, m_doc);
    auto *mime = new QMimeData;
    mime->setData(QStringLiteral("image/svg+xml"), svg.toUtf8());
    mime->setText(svg);
    QGuiApplication::clipboard()->setMimeData(mime);
    setStatus(QStringLiteral("Copied %1 object(s) as SVG").arg(sel.size()));
}

void Backend::cut() { copy(); deleteSelection(); }

bool Backend::importSvg(const QString &svg, const QString &label, const QString &groupName, const QString &placement) {
    Document tmp;
    QString err;
    if (!tmp.fromSvg(svg.toUtf8(), &err)) { setStatus(QStringLiteral("%1 is not SVG: %2").arg(groupName.isEmpty() ? QStringLiteral("Clipboard") : groupName, err)); return false; }
    return importDocument(tmp, label, groupName, placement);
}
bool Backend::importDocument(Document &tmp, const QString &label, const QString &groupName, const QString &placement) {
    const QString colorFailure = convertImportedColors(tmp, *m_doc);
    if (!colorFailure.isEmpty()) { setStatus(colorFailure); emit error(colorFailure); return false; }
    // Resolve identity collisions before comparing or reusing any definition.
    // Text in clips, masks, patterns and symbols belongs to the same graph.
    QString paragraphFailure;
    const auto paragraphMerge = ParagraphStyles::merge(m_doc->paragraphStyleResources, tmp.paragraphStyleResources, &paragraphFailure);
    if (!paragraphMerge) { setStatus(paragraphFailure); emit error(paragraphFailure); return false; }
    const auto characterMerge = CharacterStyles::merge(m_doc->characterStyleResources, tmp.characterStyleResources, &paragraphFailure);
    if (!characterMerge) { setStatus(paragraphFailure); emit error(paragraphFailure); return false; }
    std::vector<Node *> resourceNodes{tmp.baseRoot()};
    for (const auto &def : tmp.symbols) if (def.content) resourceNodes.push_back(def.content.get());
    for (const auto &def : tmp.patterns) if (def.content) resourceNodes.push_back(def.content.get());
    for (const auto &def : tmp.clips) if (def.content) resourceNodes.push_back(def.content.get());
    QSet<Node *> visitedResources;
    for (size_t i = 0; i < resourceNodes.size(); ++i) {
        Node *node = resourceNodes[i];
        if (visitedResources.contains(node)) continue;
        visitedResources.insert(node);
        if (node->type == NodeType::Text && !ParagraphStyles::remap(node->text, paragraphMerge->resourceIds, &paragraphFailure)) {
            setStatus(paragraphFailure); emit error(paragraphFailure); return false;
        }
        if (node->type == NodeType::Text && !CharacterStyles::remap(node->text.characterStyleBindings, characterMerge->resourceIds, &paragraphFailure)) {
            setStatus(paragraphFailure); emit error(paragraphFailure); return false;
        }
        for (const auto &child : node->children) resourceNodes.push_back(child.get());
    }
    tmp.paragraphStyleResources = paragraphMerge->table; tmp.characterStyleResources = characterMerge->table;
    if (!ParagraphStyles::bindDocument(tmp, &paragraphFailure)) { setStatus(paragraphFailure); emit error(paragraphFailure); return false; }
    // A placed file's relative images belong beside that source, even when
    // the destination document is saved elsewhere. Definitions travel too.
    if (!tmp.resourceBaseDir().isEmpty()) {
        std::vector<Node *> nodes{tmp.baseRoot()};
        for (const auto &def : tmp.symbols) if (def.content) nodes.push_back(def.content.get());
        for (const auto &def : tmp.patterns) if (def.content) nodes.push_back(def.content.get());
        for (const auto &def : tmp.clips) if (def.content) nodes.push_back(def.content.get());
        for (size_t i=0; i<nodes.size(); ++i) {
            auto *node = nodes[i];
            if (node->type == NodeType::Image && !node->href.startsWith("data:")) {
                const auto path = tmp.imagePath(node->href); if (!path.isEmpty()) node->href = QUrl::fromLocalFile(path).toString();
            }
            for (const auto &child : node->children) nodes.push_back(child.get());
        }
    }
    Node *layer = m_doc->activeLayer();
    int insertion = -1;
    if (placement == QLatin1String("front") || placement == QLatin1String("back")) {
        const auto selected = selectedNodes();
        if (!selected.empty() && selected.front()->parent) {
            Node *parent = selected.front()->parent;
            const bool sameParent = std::all_of(selected.begin(), selected.end(), [parent](const Node *n) { return n->parent == parent; });
            if (sameParent) {
                layer = parent;
                insertion = selected.front()->indexInParent();
                for (const Node *n : selected) insertion = placement == QLatin1String("front") ? std::max(insertion, n->indexInParent()) : std::min(insertion, n->indexInParent());
                if (placement == QLatin1String("front")) ++insertion;
            }
        }
        if (insertion < 0 && placement == QLatin1String("back")) insertion = 0;
    }
    if (!layer) return false;
    bool invertible = false;
    const QTransform toParent = layer->worldTransform().inverted(&invertible);
    if (!placement.isEmpty() && !invertible) { setStatus(tr("Cannot paste into a group with a zero scale.")); return false; }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(label);
    QStringList ids;
    std::vector<std::unique_ptr<Node>> incoming;
    QList<const Node*> artwork;
    // Pasted artwork lands inside a layer as objects: its layers and
    // sublayers become groups.
    const auto asGroups = [](Node *k) { std::vector<Node *> all{k}; k->collect(all); for (Node *x : all) if (x->type == NodeType::Layer) x->type = NodeType::Group; };
    for(const auto &layer:tmp.root()->children) {
        // SVG parsing promotes top-level groups to layers. PDF page/context
        // groups still carry composition semantics and must travel intact.
        if(layer->extraAttrs.contains("omavector:pdf-group"))artwork.append(layer.get());
        else for(const auto &child:layer->children)artwork.append(child.get());
    }
    if (groupName.isEmpty()) {
        for (const Node *c:artwork) { auto k = c->clone(); asGroups(k.get()); k->transform = c->worldTransform(); incoming.push_back(std::move(k)); }
    } else {
        // One group holds everything, fitted into the artboard and centred (a page of vectors keeps its own scale when it fits).
        auto g = std::make_unique<Node>(NodeType::Group);
        g->name = groupName;
        g->style.fill = Paint::none(); g->style.stroke.paint = Paint::none();
        QRectF bounds;
        for (const Node *c:artwork) {
            auto k = c->clone(); asGroups(k.get()); k->transform = c->worldTransform();
            const QRectF b = c->worldBounds();
            if (b.isValid()) bounds = bounds.isValid() ? bounds.united(b) : b;
            k->parent = g.get();
            g->children.push_back(std::move(k));
        }
        if (g->children.empty()) { st->endMacro(); setStatus(QStringLiteral("%1 has no artwork to place").arg(groupName)); return false; }
        QRectF board = m_doc->artboards.isEmpty() ? bounds : m_doc->artboards.first().rect;
        if (!m_selection.isEmpty()) { const int at = m_doc->artboardAt(selectionBounds().center()); if (at >= 0) board = m_doc->artboards[at].rect; }
        if (bounds.isValid() && bounds.width() > 0 && bounds.height() > 0) {
            const qreal fit = std::min({1.0, (board.width() * 0.9) / bounds.width(), (board.height() * 0.9) / bounds.height()});
            const QPointF c = board.center();
            g->transform = QTransform::fromTranslate(-bounds.center().x(), -bounds.center().y()) * QTransform::fromScale(fit, fit) * QTransform::fromTranslate(c.x(), c.y());
        }
        incoming.push_back(std::move(g));
    }
    // Registries and their retained colour definitions form one undo step.
    QString textDefinitions = m_doc->defsXml;
    const auto existingTextDefinitions = PdfBlend::retainedDefinitions(textDefinitions), incomingTextDefinitions = PdfBlend::retainedDefinitions(tmp.defsXml);
    for (auto it = incomingTextDefinitions.cbegin(); it != incomingTextDefinitions.cend(); ++it)
        if (!existingTextDefinitions.contains(it.key())) textDefinitions += it.value();
    if (paragraphMerge->table != m_doc->paragraphStyleResources || characterMerge->table != m_doc->characterStyleResources || textDefinitions != m_doc->defsXml)
        st->push(new SetNamedTextStyleResourcesCommand(m_doc, paragraphMerge->table, characterMerge->table, textDefinitions, label));
    // Clip and mask defs the fragment carried get fresh ids in this document.
    QMap<QString, ClipDef> clips = m_doc->clips;
    QMap<QString, QString> remapped;
    for (auto it = tmp.clips.cbegin(); it != tmp.clips.cend(); ++it) {
        const QString id = m_doc->nextId(it->isMask ? QStringLiteral("mask") : QStringLiteral("clip"));
        clips.insert(id, it->deepCopy());
        remapped.insert(it.key(), id);
    }
    QMap<QString, PatternDef> pats = m_doc->patterns;
    QMap<QString, QString> patRemap;
    for (auto it = tmp.patterns.cbegin(); it != tmp.patterns.cend(); ++it) {
        // An identical pattern already here is reused rather than copied.
        QString existing;
        for (auto j = pats.cbegin(); j != pats.cend(); ++j)
            if (j.key() == it.key() && j->tile == it->tile && j->objectBounds == it->objectBounds
                && bool(j->content) == bool(it->content)
                && (!j->content || SvgIo::writeFragment({j->content.get()}, nullptr) == SvgIo::writeFragment({it->content.get()}, nullptr))) { existing = j.key(); break; }
        if (!existing.isEmpty()) { patRemap.insert(it.key(), existing); continue; }
        const QString id = m_doc->nextId(QStringLiteral("pattern"));
        pats.insert(id, it->deepCopy());
        patRemap.insert(it.key(), id);
    }
    if (!patRemap.isEmpty()) st->push(new SetPatternsCommand(m_doc, pats, label));
    // Symbols: a def with the same id and the same content is the same
    // symbol (copy/paste within a document keeps instances linked); anything
    // else comes in under a fresh id, nested references remapped too.
    QMap<QString, SymbolDef> syms = m_doc->symbols;
    QMap<QString, QString> symRemap;
    for (auto it = tmp.symbols.cbegin(); it != tmp.symbols.cend(); ++it) {
        auto here = syms.constFind(it.key());
        if (here != syms.constEnd() && here->content && it->content
            && SvgIo::writeFragment({here->content.get()}, nullptr) == SvgIo::writeFragment({it->content.get()}, nullptr)) { symRemap.insert(it.key(), it.key()); continue; }
        const QString id = m_doc->nextId(QStringLiteral("symbol"));
        SymbolDef d = it->deepCopy();
        syms.insert(id, d);
        symRemap.insert(it.key(), id);
    }
    for (auto it = symRemap.cbegin(); it != symRemap.cend(); ++it) {
        if (it.key() == it.value()) continue;
        std::vector<Node *> sub; syms[it.value()].content->collect(sub);
        for (Node *c : sub) if (c->type == NodeType::Use && symRemap.contains(c->symbolRef)) c->symbolRef = symRemap.value(c->symbolRef);
    }
    bool newSymbols = false;
    for (auto it = symRemap.cbegin(); it != symRemap.cend(); ++it) if (it.key() != it.value()) newSymbols = true;
    if (newSymbols) st->push(new SetSymbolsCommand(m_doc, syms, label));
    // Global colours the fragment carried: one already here by that name
    // is the one the paste links to; the rest are added.
    {
        QList<GlobalColor> globals = m_doc->globalColors;
        bool added = false;
        for (const GlobalColor &g : tmp.globalColors) if (m_doc->globalColorIndex(g.name) < 0 && !g.name.isEmpty() && g.color.isValid()) { globals << g; added = true; }
        if (added) st->push(new SetGlobalColorsCommand(m_doc, globals, label));
    }
    // Fresh ids first, so references between the pasted objects (text on
    // a path, linked frames, in-tree clones) can follow them.
    QMap<QString, QString> idRemap;
    for (auto &k : incoming) {
        std::vector<Node *> all; k->collect(all);
        all.insert(all.begin(), k.get());
        for (Node *c : all) { const QString fresh = m_doc->nextId(svgTagFor(c->type).isEmpty() ? QStringLiteral("el") : svgTagFor(c->type)); if (!c->id.isEmpty()) idRemap.insert(c->id, fresh); c->id = fresh; }
    }
    for(const QString &ref:remapped) {
        auto &def=clips[ref];if(!def.content)continue;
        std::vector<Node *> parts{def.content.get()};def.content->collect(parts);
        for(Node *part:parts)if(part->type==NodeType::Use && part->href.startsWith(QLatin1Char('#')) && idRemap.contains(part->href.mid(1)))
            part->href=QLatin1Char('#')+idRemap.value(part->href.mid(1));
    }
    if(!remapped.isEmpty())st->push(new SetClipsCommand(m_doc,clips,label));
    int refused = 0;
    for (auto &k : incoming) {
        std::vector<Node *> all; k->collect(all);
        all.insert(all.begin(), k.get());
        bool cycle = false;
        for (Node *c : all) {
            if (c->type == NodeType::Text) {
                // On a path that came along: still on it; on one that did not: point text again.
                if (!c->text.pathRef.isEmpty()) { if (idRemap.contains(c->text.pathRef)) c->text.pathRef = idRemap.value(c->text.pathRef); else { c->text.pathRef.clear(); if (c->text.kind == TextData::OnPath) c->text.kind = TextData::Point; } }
                if (!c->text.linkNext.isEmpty()) c->text.linkNext = idRemap.value(c->text.linkNext);
                if (!c->text.linkPrev.isEmpty()) c->text.linkPrev = idRemap.value(c->text.linkPrev);
            }
            if (c->type == NodeType::Use && c->symbolRef.isEmpty() && c->href.startsWith(QLatin1Char('#')) && idRemap.contains(c->href.mid(1))) c->href = QLatin1Char('#') + idRemap.value(c->href.mid(1));
            // A brushed path keeps its brush when the symbol came along (or is here already).
            if (c->brush.isValid() && !Brushes::isProcedural(c->brush.kind)) { if (symRemap.contains(c->brush.symbol)) c->brush.symbol = symRemap.value(c->brush.symbol); else if (!m_doc->symbols.contains(c->brush.symbol)) c->brush = BrushSpec(); }
            for (Paint *p : {&c->style.fill, &c->style.stroke.paint}) if (!p->global.isEmpty()) { const int gi = m_doc->globalColorIndex(p->global); if (gi >= 0) p->color = m_doc->globalColors[gi].color; else p->global.clear(); }
            if (remapped.contains(c->clipRef)) c->clipRef = remapped.value(c->clipRef); else c->clipRef.clear();
            if (remapped.contains(c->maskRef)) c->maskRef = remapped.value(c->maskRef); else c->maskRef.clear();
            std::vector<Paint *> paints{&c->style.fill, &c->style.stroke.paint};
            for (auto &o : c->overrides) { if (o.fill) paints.push_back(&*o.fill); if (o.stroke) paints.push_back(&*o.stroke); }
            for (Paint *p : paints)
                if (p->kind == Paint::Pattern) { if (patRemap.contains(p->ref)) p->ref = patRemap.value(p->ref); else p->kind = Paint::Reference; }
            if (c->type == NodeType::Use && !c->symbolRef.isEmpty()) {
                c->symbolRef = symRemap.value(c->symbolRef);
                // Pasting an instance of the symbol being edited into its own content would loop.
                if (!m_editSymbol.isEmpty() && (c->symbolRef == m_editSymbol || m_doc->symbolContains(c->symbolRef, m_editSymbol))) cycle = true;
            }
        }
        if (cycle) { ++refused; continue; }
        if (!placement.isEmpty()) k->transform *= toParent;
        auto *cmd = new InsertNodeCommand(m_doc, layer->id, insertion, std::move(k), label);
        if (insertion >= 0) ++insertion;
        ids << cmd->nodeId();
        st->push(cmd);
    }
    if (refused) setStatus(QStringLiteral("%1 object(s) skipped: a symbol cannot contain itself").arg(refused));
    st->endMacro();
    setSelection(ids);
    if (groupName.isEmpty()) setStatus(QStringLiteral("Pasted %1 object(s)").arg(ids.size()));
    return !ids.isEmpty();
}

bool Backend::canPlacePdf() { return !QStandardPaths::findExecutable(QStringLiteral("pdftocairo")).isEmpty(); }
bool Backend::canPlaceEps() { return canPlacePdf() && !QStandardPaths::findExecutable(QStringLiteral("gs")).isEmpty(); }

// ── gradient mesh ───────────────────────────────────────────────────────

namespace {
QColor gradientColorAt(const Paint &p, qreal t) {
    QList<GradientStop> st = p.stops;
    std::stable_sort(st.begin(), st.end(), [](const GradientStop &a, const GradientStop &b) { return a.offset < b.offset; });
    if (st.isEmpty()) return Qt::white;
    if (t <= st.first().offset) return st.first().color;
    for (int i = 1; i < st.size(); ++i) {
        if (t > st[i].offset) continue;
        const qreal span = st[i].offset - st[i - 1].offset;
        const qreal u = span > 1e-9 ? (t - st[i - 1].offset) / span : 1;
        const QColor &a = st[i - 1].color, &b = st[i].color;
        return QColor::fromRgbF(a.redF() + (b.redF() - a.redF()) * u, a.greenF() + (b.greenF() - a.greenF()) * u, a.blueF() + (b.blueF() - a.blueF()) * u, a.alphaF() + (b.alphaF() - a.alphaF()) * u);
    }
    return st.last().color;
}
bool meshable(const Node *n) { return n && n->hasOwnStyle() && n->type != NodeType::Line && n->type != NodeType::Image && n->type != NodeType::Use; }
// Document point → the mesh's own space for a node's mesh paint.
QPointF toMeshSpace(const Node *n, const Paint &p, const QPointF &doc) { return (p.gradientTransform * n->worldTransform()).inverted().map(doc); }
}

// The fill's mesh when it has one, else the stroke's: what the Mesh tool
// and the mesh commands work on.
QString Backend::meshTargetFor(const Node *n) {
    if (n && !n->style.fill.isMesh() && n->style.stroke.paint.isMesh()) return QStringLiteral("stroke");
    return QStringLiteral("fill");
}
QString Backend::meshTarget() const { return meshTargetFor(firstSelectedShape()); }

bool Backend::meshSmooth() const { const Paint p = currentPaint(meshTarget() != QLatin1String("stroke")); return p.isMesh() && p.mesh.bicubic; }
void Backend::setMeshSmooth(bool on) {
    mutatePaint(meshTarget(), [&](Paint &p) { if(p.isMesh() && p.mesh.bicubic!=on){QString error;if(PdfBlend::rebuildMeshSource(p,m_doc->defsXml,&error))p.mesh.bicubic=on;else emit this->error(error);} }, QStringLiteral("Mesh Smoothing"));
}

int Backend::selectedMeshCorner() const {
    const Paint p = currentPaint(meshTarget() != QLatin1String("stroke"));
    const int n = p.isMesh() ? int(p.mesh.corners.size()) : 0;
    return n > 0 ? std::clamp(m_selectedCorner, 0, n - 1) : 0;
}
void Backend::setSelectedMeshCorner(int i) { i = std::max(0, i); if (i == m_selectedCorner) return; m_selectedCorner = i; emit appearanceChanged(); }
void Backend::setMeshRows(int r) { r = std::clamp(r, 1, 50); if (r == m_meshRows) return; m_meshRows = r; emit toolChanged(); }
void Backend::setMeshCols(int c) { c = std::clamp(c, 1, 50); if (c == m_meshCols) return; m_meshCols = c; emit toolChanged(); }

void Backend::makeMesh(const QString &target, int rows, int cols) {
    rows = std::clamp(rows, 1, 50); cols = std::clamp(cols, 1, 50);
    if (m_selection.isEmpty() || partNode()) { setStatus(QStringLiteral("Select a shape to give it a gradient mesh")); return; }
    forEachSelectedShape([&](Node *n) {
        if (!meshable(n)) return;
        Paint *p = paintSlot(n, target);
        if (!p) return;
        const QRectF box = n->paintPath().boundingRect();
        if (box.isEmpty()) return;
        const QColor base = p->kind == Paint::None ? QColor(Qt::white) : p->representative();
        Paint q;
        q.kind = Paint::Mesh; q.objectBounds = false;
        q.opacity = p->kind == Paint::None ? 1.0 : p->opacity;
        q.mesh = MeshGradient::grid(box, rows, cols, base);
        if (p->isGradient() && p->stops.size() >= 2)
            for (int r = 0; r <= rows; ++r) for (int c = 0; c <= cols; ++c) q.mesh.corner(r, c).color = gradientColorAt(*p, qreal(c) / cols);
        *p = q;
    }, QStringLiteral("Gradient Mesh"));
    m_selectedCorner = 0;
    emit appearanceChanged();
    setStatus(QStringLiteral("Gradient mesh: the Mesh tool (U) picks a point, the colour controls colour it; click inside to add lines, Alt+click a point to remove its lines"));
}

void Backend::meshAt(const QString &id, const QPointF &docPoint) {
    Node *n = m_doc->find(id);
    if (!meshable(n)) return;
    if (n->style.fill.isMesh() || n->style.stroke.paint.isMesh()) { meshAddLines(id, docPoint, true, true); return; }
    const NodeProps before = n->props();
    Paint &p = n->style.fill;
    const QRectF box = n->paintPath().boundingRect();
    if (box.isEmpty()) return;
    const QColor base = p.kind == Paint::None ? QColor(Qt::white) : p.representative();
    Paint q; q.kind = Paint::Mesh; q.objectBounds = false; q.opacity = p.kind == Paint::None ? 1.0 : p.opacity;
    q.mesh = MeshGradient::grid(box, 1, 1, base);
    if (p.isGradient() && p.stops.size() >= 2) { q.mesh.corner(0, 1).color = q.mesh.corner(1, 1).color = gradientColorAt(p, 1); q.mesh.corner(0, 0).color = q.mesh.corner(1, 0).color = gradientColorAt(p, 0); }
    p = q;
    const QPointF local = toMeshSpace(n, p, docPoint);
    int r = 0, c = 0; qreal u = 0.5, v = 0.5;
    if (p.mesh.patchAt(local, &r, &c, &u, &v)) { p.mesh.splitColumn(c, u); p.mesh.splitRow(r, v); }
    const NodeProps after = n->props();
    n->setProps(before);
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, id, before, after, QStringLiteral("Gradient Mesh")));
    m_selectedCorner = n->style.fill.mesh.cornerIndex(std::min(1, n->style.fill.mesh.rows), std::min(1, n->style.fill.mesh.cols));
    emit appearanceChanged();
}

void Backend::meshAddLines(const QString &id, const QPointF &docPoint, bool row, bool col) {
    Node *n = m_doc->find(id);
    if (!n || (!row && !col)) return;
    Paint *mp = paintSlot(n, meshTargetFor(n));
    if (!mp || !mp->isMesh()) return;
    const NodeProps before = n->props();
    MeshGradient &m = mp->mesh;
    const QPointF local = toMeshSpace(n, *mp, docPoint);
    int r = 0, c = 0; qreal u = 0.5, v = 0.5;
    if (!m.patchAt(local, &r, &c, &u, &v)) return;
    if (col) m.splitColumn(c, u);
    if (row) { if (col && !m.patchAt(local, &r, &c, &u, &v)) return; m.splitRow(r, v); }
    // The new point under the pointer becomes the one to colour.
    int best = 0; qreal bd = std::numeric_limits<qreal>::max();
    for (int i = 0; i < m.corners.size(); ++i) { const qreal d = QLineF(m.corners[i].pos, local).length(); if (d < bd) { bd = d; best = i; } }
    const NodeProps after = n->props();
    n->setProps(before);
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, id, before, after, QStringLiteral("Add Mesh Lines")));
    m_selectedCorner = best;
    emit appearanceChanged();
}

void Backend::meshRemoveLines(const QString &id, int cornerIndex) {
    Node *n = m_doc->find(id);
    Paint *mp = n ? paintSlot(n, meshTargetFor(n)) : nullptr;
    if (!mp || !mp->isMesh()) return;
    MeshGradient &m = mp->mesh;
    if (cornerIndex < 0 || cornerIndex >= m.corners.size()) return;
    const int r = cornerIndex / (m.cols + 1), c = cornerIndex % (m.cols + 1);
    if ((r <= 0 || r >= m.rows) && (c <= 0 || c >= m.cols)) { setStatus(QStringLiteral("The outer mesh points stay: remove an inner point's lines")); return; }
    const NodeProps before = n->props();
    QString failure;
    if(r>0 && r<m.rows)PdfBlend::removeMeshLine(*mp,true,r,m_doc->defsXml,&failure);
    if(c>0 && c<mp->mesh.cols)PdfBlend::removeMeshLine(*mp,false,c,m_doc->defsXml,&failure);
    if(!failure.isEmpty())emit error(failure);
    const NodeProps after = n->props();
    n->setProps(before);
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, id, before, after, QStringLiteral("Remove Mesh Lines")));
    m_selectedCorner = 0;
    emit appearanceChanged();
}

void Backend::setMeshCornerColor(const QString &target, int index, const QColor &c) {
    mutatePaint(target, [&](Paint &p) {
        if (!p.isMesh() || index < 0 || index >= p.mesh.corners.size()) return;
        QString failure;if(!PdfBlend::setMeshColor(p,index,c,m_doc->defsXml,&failure) && !failure.isEmpty())emit error(failure);
    }, QStringLiteral("Mesh Point Colour"));
}

// ── named selections ────────────────────────────────────────────────────

QStringList Backend::savedSelections() const { QStringList out; for (const auto &s : m_doc->savedSelections) out << s.name; return out; }

void Backend::saveSelection(const QString &rawName) {
    const QString name = rawName.trimmed();
    if (name.isEmpty() || m_selection.isEmpty()) return;
    Document::SavedSelection ss; ss.name = name; ss.ids = m_selection;
    const int i = m_doc->savedSelectionIndex(name);
    QList<Document::SavedSelection> next = m_doc->savedSelections;
    if (i >= 0) next[i] = ss; else next << ss;
    if (next != m_doc->savedSelections) m_doc->undoStack()->push(new SetSavedSelectionsCommand(m_doc, next, QStringLiteral("Save Selection")));
    setStatus(QStringLiteral("Saved selection \"%1\" (%2 object%3) — Select ▸ Saved brings it back").arg(name).arg(ss.ids.size()).arg(ss.ids.size() == 1 ? QString() : QStringLiteral("s")));
}

void Backend::selectSaved(const QString &name) {
    const int i = m_doc->savedSelectionIndex(name);
    if (i < 0) return;
    QStringList ids;
    for (const QString &id : m_doc->savedSelections[i].ids) if (const Node *n = m_doc->find(id); n && (n->isShape() || n->type == NodeType::Group)) ids << id;
    selectIds(ids);
    if (ids.size() < m_doc->savedSelections[i].ids.size()) setStatus(QStringLiteral("\"%1\": %2 of %3 objects still exist").arg(name).arg(ids.size()).arg(m_doc->savedSelections[i].ids.size()));
}

void Backend::deleteSavedSelection(const QString &name) {
    const int i = m_doc->savedSelectionIndex(name);
    if (i < 0) return;
    QList<Document::SavedSelection> next = m_doc->savedSelections;
    next.removeAt(i);
    m_doc->undoStack()->push(new SetSavedSelectionsCommand(m_doc, next, QStringLiteral("Delete Saved Selection")));
}

// ── envelope distort ────────────────────────────────────────────────────

int Backend::envelopeIndex(const Node *n) {
    if (!n) return -1;
    for (int i = n->style.effects.size() - 1; i >= 0; --i) if (n->style.effects[i].type == QLatin1String("envelope") && n->style.effects[i].enabled) return i;
    return -1;
}
bool Backend::selectionHasEnvelope() const { for (const Node *n : selectedNodes()) if (envelopeIndex(n) >= 0) return true; return false; }

// ── brushes ─────────────────────────────────────────────────────────────

namespace {
QVariantMap brushMap(const BrushSpec &b) {
    return QVariantMap{{QStringLiteral("kind"), b.kind}, {QStringLiteral("symbol"), b.symbol}, {QStringLiteral("size"), b.size}, {QStringLiteral("spacing"), b.spacing},
                       {QStringLiteral("rotation"), b.rotation}, {QStringLiteral("along"), b.along}, {QStringLiteral("flip"), b.flip}, {QStringLiteral("colorize"), b.colorize},
                       {QStringLiteral("sizeVariation"), b.sizeVariation}, {QStringLiteral("spacingVariation"), b.spacingVariation}, {QStringLiteral("scatter"), b.scatter},
                       {QStringLiteral("rotationVariation"), b.rotationVariation}, {QStringLiteral("seed"), b.seed}};
}
BrushSpec brushFromMap(const QVariantMap &m) {
    BrushSpec b;
    b.kind = m.value(QStringLiteral("kind")).toString(); b.symbol = m.value(QStringLiteral("symbol")).toString();
    b.size = m.value(QStringLiteral("size"), 1.0).toDouble();
    b.spacing = m.value(QStringLiteral("spacing"), 1.0).toDouble();
    b.rotation = m.value(QStringLiteral("rotation"), 0.0).toDouble();
    b.along = m.value(QStringLiteral("along"), true).toBool(); b.flip = m.value(QStringLiteral("flip"), false).toBool();
    { const QString cz = m.value(QStringLiteral("colorize")).toString(); b.colorize = cz == QLatin1String("tints") || cz == QLatin1String("hue") ? cz : QString(); }
    b.sizeVariation = m.value(QStringLiteral("sizeVariation"), 0.0).toDouble();
    b.spacingVariation = m.value(QStringLiteral("spacingVariation"), 0.0).toDouble();
    b.scatter = m.value(QStringLiteral("scatter"), 0.0).toDouble();
    b.rotationVariation = m.value(QStringLiteral("rotationVariation"), 0.0).toDouble();
    bool seedOk = false;
    const qint64 seed = m.value(QStringLiteral("seed"), 1).toLongLong(&seedOk);
    if (seedOk) b.seed = quint32(std::clamp<qint64>(seed, 0, 0x7fffffff));
    b.normalize();
    if (!Brushes::kindValid(b.kind)) b = BrushSpec();
    return b;
}
bool brushable(const Node *n) { return n && n->type != NodeType::Image && n->type != NodeType::Use && !n->isCompound(); }
bool brushAvailable(const Document &doc, const BrushSpec &b) {
    return b.isValid() && (b.kind == QLatin1String("bristle") || doc.symbols.contains(b.symbol));
}
const QList<BrushPreset> &builtInBrushPresets() {
    static const QList<BrushPreset> list = [] {
        auto bristle = [](const QString &name, qreal width, int strands, qreal thicknessPct, quint32 seed) {
            BrushSpec b;
            b.kind = QStringLiteral("bristle");
            b.size = width;
            b.spacing = strands;
            b.rotation = thicknessPct;
            b.seed = seed;
            b.normalize();
            return BrushPreset{name, b};
        };
        return QList<BrushPreset>{
            bristle(QStringLiteral("Fine Bristle"), 6.0, 5, 40.0, 1),
            bristle(QStringLiteral("Round Bristle"), 14.0, 9, 52.0, 2),
            bristle(QStringLiteral("Flat Bristle"), 24.0, 15, 58.0, 3),
            bristle(QStringLiteral("Dry Charcoal"), 20.0, 19, 26.0, 7),
            bristle(QStringLiteral("Soft Wash"), 32.0, 11, 72.0, 11),
        };
    }();
    return list;
}
const BrushPreset *findBuiltInBrushPreset(const QString &name) {
    for (const BrushPreset &p : builtInBrushPresets()) if (p.name == name) return &p;
    return nullptr;
}
}

bool Backend::selectionHasBrush() const { for (const Node *n : selectedNodes()) if (n->brush.isValid()) return true; return false; }
QVariantMap Backend::selectionBrush() const { for (const Node *n : selectedNodes()) if (n->brush.isValid()) return brushMap(n->brush); return brushMap(BrushSpec()); }

void Backend::applyBrush(const QString &kind, const QString &symbol, qreal size, qreal spacing, qreal rotation, bool along, bool flip) {
    BrushSpec b; b.kind = kind; b.symbol = symbol; b.size = size; b.spacing = spacing; b.rotation = rotation; b.along = along; b.flip = flip;
    applyBrushSettings(brushMap(b));
}

void Backend::applyBrushSettings(const QVariantMap &settings) {
    const BrushSpec b = brushFromMap(settings);
    if (!brushAvailable(*m_doc, b)) { setStatus(QStringLiteral("Pick a brush kind and a symbol to paint with")); return; }
    if (m_selection.isEmpty()) { setStatus(QStringLiteral("Select a path to apply the brush to")); return; }
    int applied = 0;
    forEachSelectedShape([&](Node *n) { if (!brushable(n)) return; n->brush = b; ++applied; }, QStringLiteral("Apply Brush"));
    if (applied) setStatus(QStringLiteral("%1 brush along %2 path%3 — Properties ▸ Brush tunes it, Object ▸ Brush expands or removes it").arg(b.kind == QLatin1String("bristle") ? QStringLiteral("Bristle") : b.kind == QLatin1String("art") ? QStringLiteral("Art") : b.kind == QLatin1String("pattern") ? QStringLiteral("Pattern") : QStringLiteral("Scatter")).arg(applied).arg(applied == 1 ? QString() : QStringLiteral("s")));
    Brushes::clearCache();
    emit appearanceChanged();
}

void Backend::setBrushParam(const QString &key, const QVariant &value) {
    forEachSelectedShape([&](Node *n) {
        if (!n->brush.isValid()) return;
        QVariantMap m = brushMap(n->brush);
        const QString prevKind = n->brush.kind;
        m.insert(key, value);
        if (key == QLatin1String("kind")) {
            const QString nextKind = value.toString();
            if (nextKind == QLatin1String("bristle") && prevKind != QLatin1String("bristle")) {
                m.insert(QStringLiteral("symbol"), QString());
                m.insert(QStringLiteral("size"), 12.0);
                m.insert(QStringLiteral("spacing"), 7.0);
                m.insert(QStringLiteral("rotation"), 45.0);
            } else if (nextKind != QLatin1String("bristle") && prevKind == QLatin1String("bristle")) {
                if (m_doc->symbols.isEmpty()) return;
                if (!m_doc->symbols.contains(m.value(QStringLiteral("symbol")).toString()))
                    m.insert(QStringLiteral("symbol"), m_doc->symbols.firstKey());
                m.insert(QStringLiteral("size"), 1.0);
                m.insert(QStringLiteral("spacing"), 1.0);
                m.insert(QStringLiteral("rotation"), 0.0);
            }
        }
        const BrushSpec b = brushFromMap(m);
        if (brushAvailable(*m_doc, b)) n->brush = b;
    }, QStringLiteral("Brush"));
    emit appearanceChanged();
}

void Backend::removeBrush() {
    forEachSelectedShape([&](Node *n) { n->brush = BrushSpec(); }, QStringLiteral("Remove Brush"));
    emit appearanceChanged();
}

void Backend::expandBrush() {
    std::vector<Node *> targets;
    for (Node *n : selectedNodes()) if (n->brush.isValid()) targets.push_back(n);
    if (targets.empty()) { setStatus(QStringLiteral("Nothing to expand — the selection carries no brush")); return; }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Expand Brush"));
    QStringList ids;
    QString failure;
    for (Node *n : targets) {
        // Use the complete appearance walk so fills, extra rows, copies,
        // clipping and row effects survive along with the brush artwork.
        auto g = expandedNode(n, &failure);
        if (!g) continue;
        g->name = n->displayName() + QStringLiteral(" (brush)");
        Node *parent = n->parent;
        const int index = n->indexInParent();
        st->push(new RemoveNodeCommand(m_doc, n->id, QStringLiteral("Expand Brush")));
        auto *ins = new InsertNodeCommand(m_doc, parent->id, index, std::move(g), QStringLiteral("Expand Brush"));
        ids << ins->nodeId();
        st->push(ins);
    }
    st->endMacro();
    if (!ids.isEmpty()) setSelection(ids);
    if (!failure.isEmpty()) setStatus(failure);
    emit appearanceChanged();
}

void Backend::setCurrentBrush(const QVariantMap &b) {
    const BrushSpec spec = brushFromMap(b);
    const QVariantMap m = spec.isValid() ? brushMap(spec) : QVariantMap();
    if (m == m_currentBrush) return;
    m_currentBrush = m;
    emit prefsChanged(); emit appearanceChanged(); emit sceneChanged();
}

void Backend::setCurrentBrushParam(const QString &key, const QVariant &value) {
    if (m_currentBrush.isEmpty() || !m_currentBrush.contains(key)) return;
    QVariantMap next = m_currentBrush; next.insert(key, value);
    setCurrentBrush(next);
}

QColor Backend::brushColor() const {
    if (m_default.stroke.paint.kind != Paint::None) return m_default.stroke.paint.representative();
    if (m_currentBrush.isEmpty() && m_default.fill.kind != Paint::None) return m_default.fill.representative();
    return QColor(0x0B, 0x0E, 0x13);
}

void Backend::setBrushColor(const QColor &color) {
    if (!color.isValid()) return;
    const Paint paint = Paint::solid(color);
    if (m_default.stroke.paint == paint && m_default.stroke.width > 0) return;
    m_default.stroke.paint = paint;
    if (m_default.stroke.width <= 0) m_default.stroke.width = 1;
    emit appearanceChanged(); emit sceneChanged();
}

bool Backend::useSelectedBrush() {
    for (const Node *n : selectedNodes()) if (brushAvailable(*m_doc, n->brush)) {
        setCurrentBrush(brushMap(n->brush));
        if (n->style.stroke.paint.kind != Paint::None) setBrushColor(n->style.stroke.paint.representative());
        setTool(QStringLiteral("brush"));
        setStatus(QStringLiteral("Paintbrush now uses the selected stroke's brush settings"));
        return true;
    }
    setStatus(QStringLiteral("Select a brushed path with an available source symbol"));
    return false;
}

namespace {
constexpr qreal kMinPressure = 0.15;   // the width left at zero pressure
// Resamples a polyline at an even spacing, carrying a pressure per point
// along with it (interpolated between the raw points).
void resampleStroke(const QList<QPointF> &raw, const QList<qreal> &pressures, qreal spacing, QList<QPointF> &pts, QList<qreal> &ps) {
    const bool withP = pressures.size() == raw.size();
    pts.clear(); ps.clear();
    pts << raw.first(); ps << (withP ? pressures.first() : 1.0);
    qreal carry = 0;
    for (int i = 1; i < raw.size(); ++i) {
        const QPointF a = raw[i - 1], b = raw[i];
        const qreal len = QLineF(a, b).length();
        if (len <= 0) continue;
        qreal d = spacing - carry;
        while (d <= len) {
            pts << a + (b - a) * (d / len);
            ps << (withP ? pressures[i - 1] + (pressures[i] - pressures[i - 1]) * (d / len) : 1.0);
            d += spacing;
        }
        carry = len - (d - spacing);
    }
    if (QLineF(pts.last(), raw.last()).length() > spacing * 0.3) { pts << raw.last(); ps << (withP ? pressures.last() : 1.0); }
}
}

qreal Backend::pressureFactor(qreal p) { return kMinPressure + (1 - kMinPressure) * std::clamp<qreal>(p, 0, 1); }

QPainterPath Backend::nibShape(const QList<QPointF> &points, qreal width, const QList<qreal> &pressures) {
    QPainterPath shape;
    if (points.isEmpty()) return shape;
    bool varying = pressures.size() == points.size();
    if (varying) { varying = false; for (qreal p : pressures) if (p < 0.999) { varying = true; break; } }
    if (!varying) {
        if (points.size() < 2) { shape.addEllipse(points.first(), width / 2, width / 2); return shape; }
        QPainterPath sweep; sweep.moveTo(points.first());
        for (int i = 1; i < points.size(); ++i) sweep.lineTo(points[i]);
        QPainterPathStroker stroker; stroker.setWidth(width); stroker.setCapStyle(Qt::RoundCap); stroker.setJoinStyle(Qt::RoundJoin);
        return stroker.createStroke(sweep);
    }
    // The width follows the pressure: an even resample, then the two
    // sides offset by each point's own half width, round ends added, and
    // the lot united so a sharp turn's overlap is one shape.
    QList<QPointF> pts; QList<qreal> ps;
    resampleStroke(points, pressures, std::max<qreal>(0.75, width / 4), pts, ps);
    const int n = pts.size();
    if (n < 2) { shape.addEllipse(pts.first(), width / 2 * pressureFactor(ps.first()), width / 2 * pressureFactor(ps.first())); return shape; }
    QList<QPointF> left, right;
    for (int i = 0; i < n; ++i) {
        QPointF tan = pts[std::min(i + 1, n - 1)] - pts[std::max(i - 1, 0)];
        const qreal lt = std::hypot(tan.x(), tan.y());
        if (lt <= 0) continue;
        tan /= lt;
        const QPointF nrm(-tan.y(), tan.x());
        const qreal h = width / 2 * pressureFactor(ps[i]);
        left << pts[i] + nrm * h; right << pts[i] - nrm * h;
    }
    if (left.size() < 2) return shape;
    QPolygonF poly(left);
    for (int i = right.size() - 1; i >= 0; --i) poly << right[i];
    shape.addPolygon(poly); shape.closeSubpath();
    const qreal r0 = width / 2 * pressureFactor(ps.first()), r1 = width / 2 * pressureFactor(ps.last());
    shape.addEllipse(pts.first(), r0, r0);
    shape.addEllipse(pts.last(), r1, r1);
    shape.setFillRule(Qt::WindingFill);
    return Geometry::simplified(shape);
}

PathData Backend::brushOutline(const QList<QPointF> &raw, qreal zoom, const QList<qreal> &pressures) const {
    if (raw.size() < 2) return {};
    zoom = std::max<qreal>(zoom, 1e-3);
    // Even spacing first, so the width profile and normals are steady.
    QList<QPointF> pts; QList<qreal> ps;
    resampleStroke(raw, m_pressureEnabled ? pressures : QList<qreal>(), std::max<qreal>(0.5, 3.0 / zoom), pts, ps);
    const int n = pts.size();
    if (n < 2) return {};
    const qreal W = m_brushWidth;
    QList<QPointF> left, right;
    for (int i = 0; i < n; ++i) {
        QPointF tan = pts[std::min(i + 1, n - 1)] - pts[std::max(i - 1, 0)];
        const qreal lt = std::hypot(tan.x(), tan.y());
        if (lt <= 0) continue;
        tan /= lt;
        const QPointF nrm(-tan.y(), tan.x());
        const qreal t = qreal(i) / (n - 1);
        const qreal taper = std::min({1.0, t * 4, (1 - t) * 4});    // pointed ends over the first and last quarter
        const qreal h = W / 2 * (0.12 + 0.88 * taper) * pressureFactor(ps[i]);
        left << pts[i] + nrm * h;
        right << pts[i] - nrm * h;
    }
    QList<QPointF> outline = left;
    for (int i = right.size() - 1; i >= 0; --i) outline << right[i];
    return PathData::fromPolyline(outline, true, std::max<qreal>(0.3, 0.8 / zoom), true);
}

PathData Backend::calligraphyOutline(const QList<QPointF> &raw, qreal zoom, const QList<qreal> &pressures, const QList<qreal> &angles) const {
    if (raw.size() < 2) return {};
    zoom = std::max<qreal>(zoom, 1e-3);
    QList<QPointF> pts; QList<qreal> ps;
    resampleStroke(raw, m_pressureEnabled ? pressures : QList<qreal>(), std::max<qreal>(0.5, 2.0 / zoom), pts, ps);
    const int n = pts.size();
    if (n < 2) return {};
    const qreal W = m_calligraphyWidth, thin = m_calligraphyThinness, fix = m_calligraphyFixation;
    const qreal rad = m_calligraphyAngle * M_PI / 180;
    const QPointF heldFixed(std::cos(rad), std::sin(rad));   // the nib as it is held
    // Per-sample tilt: the direction nearest along the raw stroke by arc length.
    QList<QPointF> tiltAt;
    if (m_calligraphyTilt && angles.size() == raw.size()) {
        QList<qreal> arc{0}; for (int i = 1; i < raw.size(); ++i) arc << arc.last() + QLineF(raw[i - 1], raw[i]).length();
        QList<qreal> sampleArc{0}; for (int i = 1; i < n; ++i) sampleArc << sampleArc.last() + QLineF(pts[i - 1], pts[i]).length();
        int j = 0;
        for (int i = 0; i < n; ++i) {
            while (j + 1 < arc.size() && arc[j + 1] < sampleArc[i]) ++j;
            const qreal a0 = angles[j], a1 = angles[std::min(j + 1, int(angles.size()) - 1)];
            const qreal span = std::max<qreal>(1e-9, arc[std::min(j + 1, int(arc.size()) - 1)] - arc[j]);
            const qreal t = std::clamp<qreal>((sampleArc[i] - arc[j]) / span, 0, 1);
            const QPointF d0(std::cos(a0 * M_PI / 180), std::sin(a0 * M_PI / 180)), d1(std::cos(a1 * M_PI / 180), std::sin(a1 * M_PI / 180));
            QPointF d = d0 * (1 - t) + d1 * t; const qreal l = std::hypot(d.x(), d.y());
            tiltAt << (l > 1e-9 ? d / l : d0);
        }
    }
    QList<QPointF> left, right;
    QPointF lastNib;
    for (int i = 0; i < n; ++i) {
        const QPointF held = tiltAt.isEmpty() ? heldFixed : tiltAt[i];
        QPointF tan = pts[std::min(i + 1, n - 1)] - pts[std::max(i - 1, 0)];
        const qreal lt = std::hypot(tan.x(), tan.y());
        if (lt <= 0) continue;
        tan /= lt;
        QPointF nrm(-tan.y(), tan.x());
        // Fixation blends the held nib with one square to the stroke, the
        // square one taken on the held nib's side so the blend never flips.
        if (QPointF::dotProduct(nrm, held) < 0) nrm = -nrm;
        QPointF nib = held * fix + nrm * (1 - fix);
        const qreal ln = std::hypot(nib.x(), nib.y());
        nib = ln > 1e-9 ? nib / ln : nrm;
        // The nib never leaves less than `thin` of the width across the
        // stroke: push it out square to the travel until it does.
        const QPointF perp(-tan.y(), tan.x());
        const qreal across = QPointF::dotProduct(nib, perp);
        if (std::abs(across) < thin) nib += perp * ((across < 0 ? -thin : thin) - across);
        if (i > 0 && QPointF::dotProduct(nib, lastNib) < 0) nib = -nib;   // keep left on the left through a reversal
        lastNib = nib;
        const qreal h = W / 2 * pressureFactor(ps[i]);
        left << pts[i] + nib * h;
        right << pts[i] - nib * h;
    }
    if (left.size() < 2) return {};
    QList<QPointF> outline = left;
    for (int i = right.size() - 1; i >= 0; --i) outline << right[i];
    PathData pd = PathData::fromPolyline(outline, true, std::max<qreal>(0.3, 0.8 / zoom), true);
    // The nib's edges are square: a sharp turn in the outline (the caps,
    // a reversal) is a corner, or the smooth fit would bulge past it.
    for (SubPath &sp : pd.subs) {
        const int cnt = sp.anchors.size();
        if (cnt < 3) continue;
        for (int i = 0; i < cnt; ++i) {
            Anchor &a = sp.anchors[i];
            const QPointF in = a.p - sp.anchors[(i + cnt - 1) % cnt].p, out = sp.anchors[(i + 1) % cnt].p - a.p;
            const qreal li = std::hypot(in.x(), in.y()), lo = std::hypot(out.x(), out.y());
            if (li <= 1e-9 || lo <= 1e-9) continue;
            const qreal cosTurn = QPointF::dotProduct(in, out) / (li * lo);
            if (cosTurn < 0.5) { a.in = a.out = a.p; a.type = Anchor::Corner; }   // more than 60° of turn
        }
    }
    return pd;
}

QString Backend::addCalligraphyStroke(const QList<QPointF> &pts, qreal zoom, const QList<qreal> &pressures, const QList<qreal> &angles) {
    if (pts.size() < 2) return QString();
    auto n = std::make_unique<Node>(NodeType::Path);
    n->style = m_default;
    n->path = calligraphyOutline(pts, zoom, pressures, angles);
    if (n->path.anchorCount() < 3) return QString();
    // Ink, as the paintbrush: the stroke colour becomes the fill.
    if (n->style.stroke.paint.kind != Paint::None) n->style.fill = n->style.stroke.paint;
    if (n->style.fill.kind == Paint::None) n->style.fill = Paint::solid(QColor(0x0B, 0x0E, 0x13));
    n->style.stroke.paint = Paint::none();
    n->name = QStringLiteral("Calligraphic Stroke");
    return addShape(std::move(n), QStringLiteral("Calligraphic Stroke"));
}

QString Backend::addBrushStroke(const QList<QPointF> &pts, qreal zoom, const QList<qreal> &pressures) {
    if (pts.size() < 2) return QString();
    const BrushSpec current = brushFromMap(m_currentBrush);
    if (current.isValid() && !brushAvailable(*m_doc, current)) {
        setStatus(QStringLiteral("This brush's source symbol is missing — choose another source or preset"));
        return {};
    }
    auto n = std::make_unique<Node>(NodeType::Path);
    n->style = m_default;
    if (brushAvailable(*m_doc, current)) {
        // The centreline carries the brush; the stroke underneath is what
        // plain SVG shows, so it keeps a paint.
        n->path = PathData::fromPolyline(pts, false, std::max<qreal>(0.5, 1.5 / std::max<qreal>(zoom, 1e-3)), true);
        if (n->path.anchorCount() < 2) return QString();
        n->style.fill = Paint::none();
        if (n->style.stroke.paint.kind == Paint::None) n->style.stroke.paint = Paint::solid(brushColor());
        if (n->style.stroke.width <= 0) n->style.stroke.width = 1;
        n->brush = current;
        n->name = QStringLiteral("Brush Stroke");
        return addShape(std::move(n), QStringLiteral("Brush Stroke"));
    }
    n->path = brushOutline(pts, zoom, pressures);
    if (n->path.anchorCount() < 3) return QString();
    // A brush stroke is ink: the stroke colour becomes the fill.
    if (n->style.stroke.paint.kind != Paint::None) n->style.fill = n->style.stroke.paint;
    if (n->style.fill.kind == Paint::None) n->style.fill = Paint::solid(QColor(0x0B, 0x0E, 0x13));
    n->style.stroke.paint = Paint::none();
    n->name = QStringLiteral("Brush Stroke");
    return addShape(std::move(n), QStringLiteral("Brush Stroke"));
}

// ── shape commands (scripts) ────────────────────────────────────────────

QString Backend::addRect(qreal x, qreal y, qreal w, qreal h, qreal radius) {
    auto n = std::make_unique<Node>(NodeType::Rect);
    n->rect = QRectF(x, y, std::max<qreal>(w, 0), std::max<qreal>(h, 0)).normalized();
    n->rx = n->ry = std::max<qreal>(radius, 0);
    n->style = m_default;
    return addShape(std::move(n), QStringLiteral("Rectangle"));
}
QString Backend::addEllipse(qreal x, qreal y, qreal w, qreal h) {
    auto n = std::make_unique<Node>(NodeType::Ellipse);
    n->rect = QRectF(x, y, std::max<qreal>(w, 0), std::max<qreal>(h, 0)).normalized();
    n->style = m_default;
    return addShape(std::move(n), QStringLiteral("Ellipse"));
}
QString Backend::addLine(qreal x1, qreal y1, qreal x2, qreal y2) {
    auto n = std::make_unique<Node>(NodeType::Line);
    n->p1 = QPointF(x1, y1); n->p2 = QPointF(x2, y2);
    n->style = m_default;
    if (n->style.stroke.paint.kind == Paint::None) { n->style.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13)); n->style.stroke.width = std::max<qreal>(n->style.stroke.width, 1); }
    return addShape(std::move(n), QStringLiteral("Line"));
}
QString Backend::addPath(const QString &d) {
    bool ok = false;
    PathData pd = PathData::parse(d, &ok);
    if (!ok || pd.anchorCount() < 2) { setStatus(QStringLiteral("addPath: not SVG path data")); return QString(); }
    auto n = std::make_unique<Node>(NodeType::Path);
    n->path = pd;
    n->style = m_default;
    return addShape(std::move(n), QStringLiteral("Path"));
}
QString Backend::addText(qreal x, qreal y, const QString &text) {
    addTextAt(QPointF(x, y), text);
    return m_selection.isEmpty() ? QString() : m_selection.first();
}

void Backend::addEnvelope(int rows, int cols) {
    rows = std::clamp(rows, 1, 20); cols = std::clamp(cols, 1, 20);
    if (m_selection.isEmpty() || partNode()) { setStatus(QStringLiteral("Select an object to put in an envelope")); return; }
    forEachSelectedShape([&](Node *n) {
        if (!meshable(n)) return;
        const QRectF box = Effects::pathWithEffects(n->localPath(), n->style.effects).controlPointRect();
        if (box.isEmpty()) return;
        Effect e = Effects::make(QStringLiteral("envelope"));
        Effects::setEnvelopeMesh(e, MeshGradient::grid(box, rows, cols, Qt::white));
        n->style.effects.append(e);
    }, QStringLiteral("Envelope Distort"));
    setStatus(QStringLiteral("Envelope: the Envelope tool pulls its points and handles; Path ▸ Envelope Distort releases or expands it"));
}

void Backend::releaseEnvelope() {
    forEachSelectedShape([&](Node *n) { for (int i = n->style.effects.size() - 1; i >= 0; --i) if (n->style.effects[i].type == QLatin1String("envelope")) n->style.effects.removeAt(i); }, QStringLiteral("Release Envelope"));
}

void Backend::expandEnvelope() {
    const Node *n = firstSelectedShape();
    const int i = envelopeIndex(n);
    if (i >= 0) expandEffect(i);
}

// Artwork readers run only in the sandboxed import worker, never in this
// process: these synchronous forms wait for it without processing events.
#include "importtask.h"
#include <QEventLoop>
#include <QThread>
int Backend::artworkPageCount(const QUrl &url) const {
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix != QLatin1String("pdf") && suffix != QLatin1String("ai")) return 1;
    // The worker answers a page count for placement page 0. As in
    // ImportTask::readIsolated, the task and its event loop live on a private
    // thread and this one only waits, within the task's own time limit.
    int pages = 0;
    std::unique_ptr<QThread> runner(QThread::create([&path, &pages] {
        QEventLoop loop; bool done = false;
        ImportTask task; task.setPlacementPage(0); task.setWarmCaches(false);
        QObject::connect(&task, &ImportTask::finished, &loop, [&](const QString &failure, bool cancelled) {
            if (failure.isEmpty() && !cancelled) pages = task.pageCount();
            done = true; loop.quit();
        });
        task.start(path); if (!done) loop.exec();
    }));
    runner->start(); runner->wait();
    return std::max(1, pages);
}

QString Backend::artworkAsSvg(const QUrl &url, int page) { return readArtworkSvg(url, page, nullptr); }

QString Backend::readArtworkSvg(const QUrl &url, int page, ImportReport *report) {
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    auto read = ImportTask::readIsolated(path, -1, std::max(1, page));
    if (!read.failure.isEmpty()) { emit error(read.failure); return {}; }
    if (report) *report = std::move(read.report);
    return QString::fromUtf8(read.svg);
}

QString Backend::placeArtwork(const QUrl &url, int page) {
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    auto read = ImportTask::readIsolated(path, std::max(1, page));
    if (!read.document) { emit error(read.failure); return {}; }
    Document &incoming = *read.document; ImportReport report = std::move(read.report);
    if (!importDocument(incoming, tr("Place Artwork"), QFileInfo(path).fileName())) return {};
    report.placementId = m_selection.value(0); const auto id = report.placementId;
    publishImportReport(std::move(report));
    setStatus(tr("Placed %1 as editable artwork.").arg(QFileInfo(path).fileName()));
    return id;
}

void Backend::publishImportReport(ImportReport report) {
    if (report.placementId.isEmpty() && report.artboardIds.isEmpty())
        for (const auto &board : m_doc->artboards) report.artboardIds << board.id;
    m_doc->importReport = std::move(report);
    emit documentChanged();
    if (m_doc->importReport.hasIssues()) emit importReportReady();
}

void Backend::copyImportReport() {
    const auto &r = m_doc->importReport; if (!r.isValid()) return;
    QString text = tr("Import report: %1 (%2)\n").arg(r.source, r.format);
    if (!r.hasIssues()) text += tr("No import issues detected.\n");
    for (const auto &i : r.issues) text += (i.page ? tr("Page %1 · ").arg(i.page) : QString()) + i.location + QStringLiteral(" — ") + i.message + (i.count > 1 ? tr(" (%1 occurrences)").arg(i.count) : QString()) + QLatin1Char('\n');
    if (r.omitted) text += tr("%1 additional findings omitted from this report.\n").arg(r.omitted);
    QGuiApplication::clipboard()->setText(text);
}

void Backend::paste(const QString &placement) {
    if (placement == QLatin1String("all-artboards")) { pasteOnAllArtboards(); return; }
    if (!placement.isEmpty() && placement != QLatin1String("front") && placement != QLatin1String("back") && placement != QLatin1String("place")) return;
    const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
    if (!mime) return;
    if (mime->hasFormat(QStringLiteral("image/svg+xml"))) { pasteSvg(QString::fromUtf8(mime->data(QStringLiteral("image/svg+xml"))), placement); return; }
    if (mime->hasText() && mime->text().contains(QLatin1String("<svg"))) { pasteSvg(mime->text(), placement); return; }
    if (!placement.isEmpty()) { setStatus(tr("Copy vector artwork to paste it in front, behind or in place.")); return; }
    if (mime->hasImage()) {
        // Pixels copied from another program land as an embedded image.
        const QImage img = qvariant_cast<QImage>(mime->imageData());
        if (!img.isNull()) { placeImageData(img, QStringLiteral("Pasted image"), QStringLiteral("Paste")); return; }
    }
    if (mime->hasText() && !mime->text().trimmed().isEmpty()) {
        const QRectF ab = m_doc->artboardsBounds();
        addTextAt(QPointF(ab.x() + 40, ab.y() + 60), mime->text().trimmed().left(200));
        return;
    }
    setStatus(QStringLiteral("Nothing on the clipboard that OmaVector can paste"));
}

void Backend::addArtboard(qreal w, qreal h, const QString &name) {
    if (!allFinite({w, h}) || w <= 0 || h <= 0) { setStatus(tr("An artboard needs a positive width and height")); return; }
    QList<Artboard> abs = m_doc->artboards;
    Artboard ab;
    ab.id = m_doc->nextId(QStringLiteral("artboard"));
    ab.name = name.isEmpty() ? QStringLiteral("Artboard %1").arg(abs.size() + 1) : name;
    const QRectF all = abs.isEmpty() ? QRectF(0, 0, 0, 0) : m_doc->artboardsBounds();
    ab.rect = QRectF(abs.isEmpty() ? 0 : all.right() + 40, abs.isEmpty() ? 0 : all.top(), w, h);
    abs.append(ab);
    m_doc->undoStack()->push(new SetArtboardsCommand(m_doc, abs, QStringLiteral("Add Artboard")));
}
void Backend::deleteArtboard(int i) {
    if (i < 0 || i >= m_doc->artboards.size() || m_doc->artboards.size() <= 1) return;
    pinArtboardReferences();
    QList<Artboard> abs = m_doc->artboards; abs.removeAt(i);
    m_doc->undoStack()->push(new SetArtboardsCommand(m_doc, abs, QStringLiteral("Delete Artboard")));
}
void Backend::renameArtboard(int i, const QString &name) {
    if (i < 0 || i >= m_doc->artboards.size()) return;
    QList<Artboard> abs = m_doc->artboards; abs[i].name = name;
    m_doc->undoStack()->push(new SetArtboardsCommand(m_doc, abs, QStringLiteral("Rename Artboard")));
}
void Backend::setArtboardRect(int i, qreal x, qreal y, qreal w, qreal h) {
    if (i < 0 || i >= m_doc->artboards.size() || !allFinite({x, y, w, h}) || w <= 0 || h <= 0) return;
    QList<Artboard> abs = m_doc->artboards; abs[i].rect = QRectF(x, y, std::max<qreal>(1, w), std::max<qreal>(1, h));
    m_doc->undoStack()->push(new SetArtboardsCommand(m_doc, abs, QStringLiteral("Resize Artboard")));
}
void Backend::setArtboardBleed(int i, qreal bleed, qreal margin) {
    if (i < 0 || i >= m_doc->artboards.size() || !std::isfinite(bleed) || !std::isfinite(margin)) return;
    QList<Artboard> abs = m_doc->artboards;
    abs[i].bleed = std::max<qreal>(0, bleed); abs[i].margin = std::max<qreal>(0, margin);
    if (abs == m_doc->artboards) return;
    m_doc->undoStack()->push(new SetArtboardsCommand(m_doc, abs, QStringLiteral("Artboard Bleed")));
}
void Backend::setShowBleed(bool b) { if (b == m_showBleed) return; m_showBleed = b; savePreference(QStringLiteral("showBleed"), b); emit viewChanged(); }
void Backend::setArtboardBackground(int i, const QColor &c, bool transparent) {
    if (i < 0 || i >= m_doc->artboards.size()) return;
    QList<Artboard> abs = m_doc->artboards; abs[i].background = c; abs[i].transparent = transparent;
    m_doc->undoStack()->push(new SetArtboardsCommand(m_doc, abs, QStringLiteral("Artboard Background")));
}

// ── interactive edits ───────────────────────────────────────────────────

void Backend::beginEdit(bool copy) {
    m_editTranslationBounds.reset();
    const auto selected = selectedNodes();
    if (independentTranslation(selected)) m_editTranslationBounds = selectionBounds();
    m_selectionBoundsCache.reset(); m_selectionExportBoundsCache.reset();
    m_editBounds.clear(); m_editBoundsExcluded.clear();
    // A selected ancestor's content changes when a descendant is also moved.
    for (const Node *n : selected) for (auto *p = n->parent; p; p = p->parent) m_editBoundsExcluded.insert(p->id);
    m_editCopy = copy; m_editHasTransform = false; m_editTransform.reset();
    m_editSnapshot.clear();
    for (Node *n : selected) m_editSnapshot.insert(n->id, n->props());
    m_editing = true;
}

void Backend::setEditTransform(const QTransform &delta) {
    if (!finiteTransform(delta)) return;
    if (!m_editing) beginEdit();
    m_editTransform = delta; m_editHasTransform = true;
    for (Node *n : m_doc->findMany(m_editSnapshot.keys())) {
        const QTransform pw = n->parent ? n->parent->worldTransform() : QTransform();
        n->transform = m_editSnapshot.constFind(n->id).value().transform * pw * delta * pw.inverted();
    }
    { QScopedValueRollback<quint64> transformChange(m_transformSceneSerial, m_sceneChangeSerial + 1); emit sceneChanged(); }
    emit selectionGeometryChanged();
}

void Backend::endEdit(const QString &text) {
    if (!m_editing) return;
    const auto nodes = m_doc->findMany(m_editSnapshot.keys());
    // A live edit that ended in a non-finite matrix would poison the file
    // and every bounds query after it: drop it instead of committing.
    for (const Node *node : nodes) if (!finiteTransform(node->transform)) { cancelEdit(); return; }
    m_editing = false;
    UndoStack *st = m_doc->undoStack();
    // Validate against the entire property snapshot, so a mixed path/style
    // edit can never be mistaken for a transform-only undo record.
    bool transformOnly = m_editHasTransform && !m_editTransform.isIdentity();
    if (transformOnly) for (const Node *node : nodes)
        if (!node->equals(m_editSnapshot.constFind(node->id).value(), true)) { transformOnly=false; break; }
    QList<SetTransformsCommand::Change> transforms;
    QList<std::tuple<QString, NodeProps, NodeProps>> changes;
    if (transformOnly) transforms.reserve(nodes.size());
    else changes.reserve(nodes.size());
    for (Node *node : nodes) {
        const auto &before = m_editSnapshot.constFind(node->id).value();
        if (transformOnly) {
            if (node->transform != before.transform) {
                transforms.append({node->id,before.transform,node->transform});
                node->transform=before.transform;
            }
        } else if (static_cast<const NodeProps &>(*node) != before) {
            changes.append({node->id,before,node->props()}); node->setProps(before);
        }
    }
    m_editSnapshot.clear();
    if (changes.isEmpty() && transforms.isEmpty()) { emit sceneChanged(); emit selectionChanged(); return; }
    std::unique_ptr<CommandScope> recording;
    if (transformOnly) {
        auto &session = activeSession();
        session.lastTransform = m_editTransform;
        session.hasLastTransform = true; session.lastTransformCopy = m_editCopy;
        if (m_macroRecorder && m_macroRecorder->recording()) {
            const auto &d = m_editTransform;
            const QVariantList matrix{d.m11(), d.m12(), d.m13(), d.m21(), d.m22(), d.m23(), d.m31(), d.m32(), d.m33()};
            recording = std::make_unique<CommandScope>(this, QStringLiteral("applyRecordedTransform"), QVariantList{matrix});
        }
    }
    // A translated selection with no dependent geometry changes no layer,
    // palette or typography properties. Rebuilding all of those on release
    // would be most of the undo commit for a large drawing. Keep full refreshes for
    // definition editing, mixed edits and moves with clips/references.
    QScopedValueRollback<bool> geometryCommit(m_geometryCommitPending,
        transformOnly && !m_doc->isolating() && m_editTranslationBounds.has_value()
        && m_editTransform.type() <= QTransform::TxTranslate);
    if (transformOnly) st->push(new SetTransformsCommand(m_doc, std::move(transforms), text, m_geometryCommitPending));
    else if (changes.size() == 1) {
        const auto &[id, before, after] = changes.first();
        st->push(new SetPropsCommand(m_doc, id, before, after, text));
    } else {
        QList<SetManyPropsCommand::Change> batch; batch.reserve(changes.size());
        for (const auto &[id, before, after] : changes) batch.append({id, before, after});
        st->push(new SetManyPropsCommand(m_doc, std::move(batch), text));
    }
}

void Backend::cancelEdit() {
    if (!m_editing) return;
    m_editing = false;
    for (Node *n : m_doc->findMany(m_editSnapshot.keys())) n->setProps(m_editSnapshot.constFind(n->id).value());
    m_editSnapshot.clear();
    emit sceneChanged(); emit selectionChanged();
}

void Backend::commitProps(const QString &id, const NodeProps &before, const NodeProps &after, const QString &text) {
    if (before == after) return;
    if (Node *n = m_doc->find(id)) n->setProps(before);
    m_doc->undoStack()->push(new SetPropsCommand(m_doc, id, before, after, text));
}

// ── appearance stack ─────────────────────────────────────────

QVariantMap Backend::paintInfo(const QString &target) const {
    if (target.startsWith(QLatin1String("global:"))) {
        const int i = m_doc->globalColorIndex(target.mid(7));
        const QColor c = i >= 0 ? m_doc->globalColors[i].color : QColor(0x80, 0x80, 0x80);
        return QVariantMap{{QStringLiteral("color"), c}, {QStringLiteral("none"), false}, {QStringLiteral("kind"), QStringLiteral("color")}, {QStringLiteral("stops"), QVariantList()},
                           {QStringLiteral("patternId"), QString()}, {QStringLiteral("angle"), 0}, {QStringLiteral("spread"), 0}, {QStringLiteral("opacity"), 1.0}, {QStringLiteral("global"), target.mid(7)}};
    }
    const Paint p = target == QLatin1String("brush") ? Paint::solid(brushColor()) : currentPaintFor(target);
    QVariantMap m;
    QColor c = p.kind == Paint::Color ? p.color : QColor(0x80, 0x80, 0x80);
    if (p.isGradient() && !p.stops.isEmpty()) { c = p.stops[selectedGradientSample(p)].color; c.setAlpha(255); }
    if (p.isMesh() && !p.mesh.corners.isEmpty()) { c = p.mesh.corners[std::clamp(m_selectedCorner, 0, int(p.mesh.corners.size()) - 1)].color; c.setAlpha(255); }
    m.insert(QStringLiteral("meshCorners"), p.isMesh() ? int(p.mesh.corners.size()) : 0);
    m.insert(QStringLiteral("meshCorner"), p.isMesh() ? std::clamp(m_selectedCorner, 0, std::max(0, int(p.mesh.corners.size()) - 1)) : 0);
    m.insert(QStringLiteral("meshRows"), p.isMesh() ? p.mesh.rows : 0);
    m.insert(QStringLiteral("meshCols"), p.isMesh() ? p.mesh.cols : 0);
    QVariantList freeformPoints;
    if (p.isFreeform()) for (const auto &point : p.freeform.points) freeformPoints<<QVariantMap{{"x",point.pos.x()},{"y",point.pos.y()},{"color",point.color},{"spread",point.spread}};
    const int freeformIndex=std::clamp(m_selectedFreeform,0,std::max(0,int(p.freeform.points.size())-1));
    if (p.isFreeform() && p.freeform.isValid()) { c=p.freeform.points[freeformIndex].color; c.setAlpha(255); }
    m.insert(QStringLiteral("freeformPoints"),freeformPoints); m.insert(QStringLiteral("freeformPoint"),freeformIndex);
    m.insert(QStringLiteral("color"), c);
    m.insert(QStringLiteral("none"), p.kind == Paint::None);
    m.insert(QStringLiteral("kind"), paintKind(p));
    const auto authored=authoredStopList(p);
    m.insert(QStringLiteral("stops"), authored);
    m.insert(QStringLiteral("previewStops"), stopList(p));
    m.insert(QStringLiteral("selectedStop"), std::clamp(m_selectedStop,0,std::max(0,int(authored.size())-1)));
    m.insert(QStringLiteral("patternId"), p.kind == Paint::Pattern ? p.ref : QString());
    m.insert(QStringLiteral("angle"), gradientAngle(p));
    m.insert(QStringLiteral("spread"), int(p.spread));
    m.insert(QStringLiteral("overprint"),p.overprint);
    m.insert(QStringLiteral("inkTint"),p.inkTint);
    const auto retained = PdfDeviceN::paint(p);
    const int inkSample = p.isGradient() ? selectedGradientSample(p)
                        : p.isMesh() ? std::clamp(m_selectedCorner, 0, std::max(0, int(p.mesh.corners.size()) - 1))
                        : 0;
    QVariantList inkChannels;
    if (retained.valid() && target != "brush")
        for (int i = 0; i < retained.names.size(); ++i)
            if (retained.names[i] != "None")
                inkChannels.append(QVariantMap{{"name", retained.names[i]},
                                               {"tint", retained.samples[inkSample][i]}});
    m.insert(QStringLiteral("inkChannels"), inkChannels);
    m.insert(QStringLiteral("inkSample"), inkSample);
    QString global=p.kind==Paint::Color ? p.global : QString();
    if (p.isGradient()) {
        const auto stop=PdfBlend::gradientStopLink(p,std::clamp(m_selectedStop,0,std::max(0,int(authored.size())-1)),m_doc->defsXml);
        global=stop.name;m.insert(QStringLiteral("inkTint"),stop.tint);
    }
    const int inkIndex=m_doc->globalColorIndex(global); m.insert(QStringLiteral("spot"),inkIndex>=0 && m_doc->globalColors[inkIndex].spot);
    m.insert(QStringLiteral("opacity"), p.opacity);
    m.insert(QStringLiteral("global"), global);
    return m;
}

void Backend::setPaintColor(const QString &target, const QColor &c) {
    CommandScope recording(this, QStringLiteral("setPaintColor"), {QVariant::fromValue(target), QVariant::fromValue(c)});
    if (target == QLatin1String("brush")) { setBrushColor(c); return; }
    if (target.startsWith(QLatin1String("global:"))) { setGlobalColor(target.mid(7), c); return; }
    if (target == QLatin1String("fill")) { setFill(c); return; }
    if (target == QLatin1String("stroke")) { setStroke(c); return; }
    const Paint p = currentPaintFor(target);
    if (p.isGradient()) { setStopColor(target, std::clamp(m_selectedStop, 0, std::max(0,int(authoredStopList(p).size()) - 1)), c); return; }
    if (p.isMesh()) { setMeshCornerColor(target, selectedMeshCorner(), c); return; }
    if (p.isFreeform()) { setFreeformPointColor(target, std::clamp(m_selectedFreeform,0,std::max(0,int(p.freeform.points.size())-1)), c); return; }
    mutatePaint(target, [&](Paint &q) { q.kind = Paint::Color; q.color = c; }, QStringLiteral("Colour"));
}

void Backend::setPaintNone(const QString &target, bool none) {
    CommandScope recording(this, QStringLiteral("setPaintNone"), {QVariant::fromValue(target), QVariant::fromValue(none)});
    if (target == QLatin1String("fill")) { setFillNone(none); return; }
    if (target == QLatin1String("stroke")) { setStrokeNone(none); return; }
    mutatePaint(target, [&](Paint &q) { if (none) q.kind = Paint::None; else if (q.kind == Paint::None) q = Paint::solid(Qt::white); }, none ? QStringLiteral("No Paint") : QStringLiteral("Paint"));
}

void Backend::setPaintOpacity(const QString &target, qreal o) {
    o = std::clamp<qreal>(o, 0, 1);
    mutatePaint(target, [&](Paint &q) { q.opacity = o; }, QStringLiteral("Paint Opacity"));
}

QVariantList Backend::appearanceExtras() const {
    QVariantList out;
    const Node *n = firstSelectedShape();
    if (!n) return out;
    for (int i = 0; i < n->style.extras.size(); ++i) {
        const AppearanceItem &it = n->style.extras[i];
        const Paint &p = it.activePaint();
        QVariantMap m;
        m.insert(QStringLiteral("index"), i);
        m.insert(QStringLiteral("kind"), it.kind == AppearanceItem::Fill ? QStringLiteral("fill") : QStringLiteral("stroke"));
        m.insert(QStringLiteral("enabled"), it.enabled);
        m.insert(QStringLiteral("color"), p.representative());
        m.insert(QStringLiteral("none"), p.kind == Paint::None);
        m.insert(QStringLiteral("paintKind"), paintKind(p));
        m.insert(QStringLiteral("stops"), stopList(p));
        m.insert(QStringLiteral("patternId"), p.kind == Paint::Pattern ? p.ref : QString());
        m.insert(QStringLiteral("opacity"), p.opacity);
        m.insert(QStringLiteral("blend"), it.blend.isEmpty() ? QStringLiteral("normal") : it.blend);
        m.insert(QStringLiteral("width"), it.stroke.width);
        m.insert(QStringLiteral("cap"), it.stroke.cap == Qt::RoundCap ? 1 : it.stroke.cap == Qt::SquareCap ? 2 : 0);
        m.insert(QStringLiteral("join"), it.stroke.join == Qt::RoundJoin ? 1 : it.stroke.join == Qt::BevelJoin ? 2 : 0);
        m.insert(QStringLiteral("dashed"), !it.stroke.dash.isEmpty());
        out << m;
    }
    return out;
}

QVariantList Backend::appearanceEffects() const {
    QVariantList out;
    Node *n = nullptr;
    for (Node *s : selectedNodes()) { n = s; break; }
    if (!n) return out;
    if (!n->hasOwnStyle() && !n->isContainer() && !n->isUse()) n = firstSelectedShape();
    if (!n) return out;
    for (int i = 0; i < n->style.effects.size(); ++i) out << effectEntry(n->style.effects[i], i);
    return out;
}

QVariantMap Backend::effectEntry(const Effect &e, int i) {
    QVariantMap m;
    m.insert(QStringLiteral("index"), i);
    m.insert(QStringLiteral("type"), e.type);
    m.insert(QStringLiteral("label"), Effects::label(e.type));
    m.insert(QStringLiteral("enabled"), e.enabled);
    QColor c = e.color; c.setAlpha(255);
    m.insert(QStringLiteral("color"), c);
    m.insert(QStringLiteral("opacity"), e.color.alphaF());
    m.insert(QStringLiteral("hasColor"), Effects::hasColor(e.type));
    m.insert(QStringLiteral("group"), Effects::isPath(e.type) ? QStringLiteral("path") : Effects::isCopies(e.type) ? QStringLiteral("copies") : QStringLiteral("raster"));
    QVariantMap params; for (auto it = e.params.cbegin(); it != e.params.cend(); ++it) params.insert(it.key(), it.value());
    m.insert(QStringLiteral("params"), params);
    m.insert(QStringLiteral("specs"), effectParamSpecs(e.type));
    QStringList bits;
    for (const Effects::ParamSpec &sp : Effects::paramSpecs(e.type)) {
        const qreal v = e.param(sp.key);
        if (sp.key == QLatin1String("round")) continue;
        bits << QString::number(v, 'f', v == std::floor(v) ? 0 : 1) + sp.suffix.trimmed();
    }
    m.insert(QStringLiteral("summary"), bits.join(QStringLiteral(" · ")));
    return m;
}

QVariantList Backend::itemEffects(const QString &target) const {
    QVariantList out;
    const Node *n = firstSelectedShape();
    if (!n) return out;
    const QList<Effect> *list = n->style.itemEffects(target);
    if (!list) return out;
    for (int i = 0; i < list->size(); ++i) out << effectEntry(list->at(i), i);
    return out;
}

void Backend::forEachSelectedEffects(const QString &target, const std::function<void(QList<Effect> &)> &fn, const QString &text) {
    if (target.isEmpty()) { forEachSelectedAppearance([&](Node *n) { fn(n->style.effects); }, text); return; }
    forEachSelectedShape([&](Node *n) { if (QList<Effect> *list = n->style.itemEffects(target)) fn(*list); }, text);
}

bool Backend::strokeBelow() const { const Node *n = firstSelectedShape(); return n ? n->style.strokeBelow : m_default.strokeBelow; }
void Backend::setStrokeBelow(bool below) {
    if (!firstSelectedShape()) { m_default.strokeBelow = below; emit appearanceChanged(); return; }
    forEachSelectedShape([&](Node *n) { n->style.strokeBelow = below; }, below ? QStringLiteral("Stroke Below Fill") : QStringLiteral("Stroke Above Fill"));
}
bool Backend::selectionHasStack() const {
    for (Node *n : selectedNodes()) if (n->style.hasStack() || n->style.strokeBelow) return true;
    const Node *s = firstSelectedShape();
    return s && (s->style.hasStack() || s->style.strokeBelow);
}

void Backend::forEachSelectedAppearance(const std::function<void(Node *)> &fn, const QString &text) {
    if (m_selection.isEmpty()) return;
    std::vector<Node *> targets;
    for (Node *n : selectedNodes()) if (n->hasOwnStyle() || n->isContainer() || n->isUse()) targets.push_back(n);
    if (targets.empty()) return;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(text);
    for (Node *n : targets) {
        const NodeProps before = n->props();
        fn(n);
        const NodeProps after = n->props();
        n->setProps(before);
        if (before != after) st->push(new SetPropsCommand(m_doc, n->id, before, after, text));
    }
    st->endMacro();
}

void Backend::addFill() {
    CommandScope recording(this, QStringLiteral("addFill"), {});
    forEachSelectedShape([&](Node *n) {
        if (n->type == NodeType::Line) return;
        AppearanceItem it; it.kind = AppearanceItem::Fill;
        it.paint = n->style.fill.kind == Paint::None ? Paint::solid(QColor(0x27, 0x9A, 0xF0)) : n->style.fill;
        if (it.paint.kind == Paint::Color) it.paint.opacity = 0.6;   // visible as a second layer at once
        n->style.extras.append(it);
    }, QStringLiteral("Add New Fill"));
}

void Backend::addStroke() {
    CommandScope recording(this, QStringLiteral("addStroke"), {});
    forEachSelectedShape([&](Node *n) {
        AppearanceItem it; it.kind = AppearanceItem::Stroke;
        it.stroke = n->style.stroke;
        if (it.stroke.paint.kind == Paint::None) { it.stroke.paint = Paint::solid(Qt::black); it.stroke.width = std::max<qreal>(n->style.stroke.width, 1); }
        else it.stroke.width = std::max<qreal>(n->style.stroke.width * 2, n->style.stroke.width + 2);
        n->style.extras.append(it);
    }, QStringLiteral("Add New Stroke"));
}

void Backend::removeExtra(int i) {
    CommandScope recording(this, QStringLiteral("removeExtra"), {QVariant::fromValue(i)}); forEachSelectedShape([&](Node *n) { if (i >= 0 && i < n->style.extras.size()) n->style.extras.removeAt(i); }, QStringLiteral("Remove Item")); }
void Backend::duplicateExtra(int i) {
    CommandScope recording(this, QStringLiteral("duplicateExtra"), {QVariant::fromValue(i)}); forEachSelectedShape([&](Node *n) { if (i >= 0 && i < n->style.extras.size()) n->style.extras.insert(i + 1, n->style.extras[i]); }, QStringLiteral("Duplicate Item")); }
void Backend::moveExtra(int i, int delta) {
    CommandScope recording(this, QStringLiteral("moveExtra"), {QVariant::fromValue(i), QVariant::fromValue(delta)});
    forEachSelectedShape([&](Node *n) {
        const int j = i + delta;
        if (i < 0 || i >= n->style.extras.size() || j < 0 || j >= n->style.extras.size()) return;
        n->style.extras.move(i, j);
    }, QStringLiteral("Reorder Appearance"));
}
void Backend::setExtraEnabled(int i, bool on) { forEachSelectedShape([&](Node *n) { if (i >= 0 && i < n->style.extras.size()) n->style.extras[i].enabled = on; }, on ? QStringLiteral("Enable Item") : QStringLiteral("Bypass Item")); }
void Backend::setExtraStrokeWidth(int i, qreal w) { forEachSelectedShape([&](Node *n) { if (i >= 0 && i < n->style.extras.size()) n->style.extras[i].stroke.width = std::max<qreal>(0, w); }, QStringLiteral("Stroke Width")); }
void Backend::setExtraStrokeCap(int i, int c) { const Qt::PenCapStyle cap = c == 1 ? Qt::RoundCap : c == 2 ? Qt::SquareCap : Qt::FlatCap; forEachSelectedShape([&](Node *n) { if (i >= 0 && i < n->style.extras.size()) n->style.extras[i].stroke.cap = cap; }, QStringLiteral("Stroke Cap")); }
void Backend::setExtraStrokeJoin(int i, int j) { const Qt::PenJoinStyle join = j == 1 ? Qt::RoundJoin : j == 2 ? Qt::BevelJoin : Qt::MiterJoin; forEachSelectedShape([&](Node *n) { if (i >= 0 && i < n->style.extras.size()) n->style.extras[i].stroke.join = join; }, QStringLiteral("Stroke Join")); }
void Backend::setExtraDashed(int i, bool d) {
    forEachSelectedShape([&](Node *n) {
        if (i < 0 || i >= n->style.extras.size()) return;
        StrokeStyle &s = n->style.extras[i].stroke;
        if (d) { if (s.dash.isEmpty()) s.dash = {std::max<qreal>(s.width * 3, 3), std::max<qreal>(s.width * 2, 2)}; } else s.dash.clear();
    }, QStringLiteral("Dashes"));
}
void Backend::setExtraBlend(int i, const QString &b) { const QString v = b == QLatin1String("normal") ? QString() : b; forEachSelectedShape([&](Node *n) { if (i >= 0 && i < n->style.extras.size()) n->style.extras[i].blend = v; }, QStringLiteral("Blend Mode")); }
void Backend::setExtraOpacity(int i, qreal o) { o = std::clamp<qreal>(o, 0, 1); forEachSelectedShape([&](Node *n) { if (i >= 0 && i < n->style.extras.size()) n->style.extras[i].activePaint().opacity = o; }, QStringLiteral("Item Opacity")); }

QStringList Backend::effectTypes() { return Effects::types(); }
QString Backend::effectLabel(const QString &t) { return Effects::label(t); }
bool Backend::effectHasColor(const QString &t) { return Effects::hasColor(t); }
QVariantList Backend::effectParamSpecs(const QString &t) {
    QVariantList out;
    for (const Effects::ParamSpec &s : Effects::paramSpecs(t))
        out << QVariantMap{{QStringLiteral("key"), s.key}, {QStringLiteral("label"), s.label}, {QStringLiteral("min"), s.min}, {QStringLiteral("max"), s.max}, {QStringLiteral("suffix"), s.suffix}};
    return out;
}

void Backend::addEffect(const QString &type, const QString &target) {
    CommandScope recording(this, QStringLiteral("addEffect"), {QVariant::fromValue(type), QVariant::fromValue(target)});
    if (!Effects::types().contains(type)) return;
    if (!target.isEmpty() && Effects::isCopies(type)) { setStatus(tr("Transform Copies apply to the whole object, not one fill or stroke")); return; }
    forEachSelectedEffects(target, [&](QList<Effect> &list) { list.append(Effects::make(type)); }, Effects::label(type));
    setStatus(target.isEmpty() ? tr("%1 added — edit it in the Appearance panel").arg(Effects::label(type)) : tr("%1 added to the %2 — edit it under that row").arg(Effects::label(type), target.startsWith(QLatin1String("extra")) ? tr("item") : target));
}
void Backend::removeEffect(int i, const QString &target) {
    CommandScope recording(this, QStringLiteral("removeEffect"), {QVariant::fromValue(i), QVariant::fromValue(target)}); forEachSelectedEffects(target, [&](QList<Effect> &l) { if (i >= 0 && i < l.size()) l.removeAt(i); }, QStringLiteral("Remove Effect")); }
void Backend::duplicateEffect(int i, const QString &target) {
    CommandScope recording(this, QStringLiteral("duplicateEffect"), {QVariant::fromValue(i), QVariant::fromValue(target)}); forEachSelectedEffects(target, [&](QList<Effect> &l) { if (i >= 0 && i < l.size()) l.insert(i + 1, l[i]); }, QStringLiteral("Duplicate Effect")); }
void Backend::moveEffect(int i, int delta, const QString &target) {
    forEachSelectedEffects(target, [&](QList<Effect> &l) {
        const int j = i + delta;
        if (i < 0 || i >= l.size() || j < 0 || j >= l.size()) return;
        l.move(i, j);
    }, QStringLiteral("Reorder Effects"));
}
void Backend::setEffectEnabled(int i, bool on, const QString &target) {
    CommandScope recording(this, QStringLiteral("setEffectEnabled"), {QVariant::fromValue(i), QVariant::fromValue(on), QVariant::fromValue(target)}); forEachSelectedEffects(target, [&](QList<Effect> &l) { if (i >= 0 && i < l.size()) l[i].enabled = on; }, on ? QStringLiteral("Enable Effect") : QStringLiteral("Bypass Effect")); }
void Backend::setEffectParam(int i, const QString &key, qreal v, const QString &target) {
    CommandScope recording(this, QStringLiteral("setEffectParam"), {QVariant::fromValue(i), QVariant::fromValue(key), QVariant::fromValue(v), QVariant::fromValue(target)});
    forEachSelectedEffects(target, [&](QList<Effect> &l) {
        if (i < 0 || i >= l.size()) return;
        Effect &e = l[i];
        for (const Effects::ParamSpec &s : Effects::paramSpecs(e.type)) if (s.key == key) v = std::clamp(v, s.min, s.max);
        e.params.insert(key, v);
    }, QStringLiteral("Effect Setting"));
}
void Backend::setEffectColor(int i, const QColor &c, const QString &target) {
    CommandScope recording(this, QStringLiteral("setEffectColor"), {QVariant::fromValue(i), QVariant::fromValue(c), QVariant::fromValue(target)}); forEachSelectedEffects(target, [&](QList<Effect> &l) { if (i >= 0 && i < l.size()) { const int a = l[i].color.alpha(); l[i].color = c; l[i].color.setAlpha(a); } }, QStringLiteral("Effect Colour")); }
void Backend::setEffectOpacity(int i, qreal o, const QString &target) {
    CommandScope recording(this, QStringLiteral("setEffectOpacity"), {QVariant::fromValue(i), QVariant::fromValue(o), QVariant::fromValue(target)}); o = std::clamp<qreal>(o, 0, 1); forEachSelectedEffects(target, [&](QList<Effect> &l) { if (i >= 0 && i < l.size()) l[i].color.setAlphaF(o); }, QStringLiteral("Effect Opacity")); }

void Backend::clearAppearance() {
    CommandScope recording(this, QStringLiteral("clearAppearance"), {});
    forEachSelectedAppearance([&](Node *n) { n->style.extras.clear(); n->style.effects.clear(); n->style.fillEffects.clear(); n->style.strokeEffects.clear(); }, QStringLiteral("Clear Appearance"));
}
void Backend::reduceToBasicAppearance() {
    CommandScope recording(this, QStringLiteral("reduceToBasicAppearance"), {});
    forEachSelectedAppearance([&](Node *n) { n->style.extras.clear(); n->style.effects.clear(); n->style.fillEffects.clear(); n->style.strokeEffects.clear(); n->style.strokeBelow = false; n->style.opacity = 1; n->style.blend.clear(); }, QStringLiteral("Reduce to Basic Appearance"));
}

// The expanded form of a shape: a group of plain paths, one per painted
// item per transform copy; or, when a raster effect is involved, one image
// rendered at twice document resolution (the effect cannot be a path).
std::unique_ptr<Node> Backend::expandedNode(const Node *n, QString *failure) {
    const Style &st = n->style;
    bool raster = Effects::anyRaster(st.effects) || Effects::anyRaster(st.fillEffects) || Effects::anyRaster(st.strokeEffects);
    for (const AppearanceItem &it : st.extras) if (it.enabled && Effects::anyRaster(it.effects)) raster = true;
    if (n->brush.isValid()) {
        if (Brushes::hasRasterArtwork(n, *m_doc)) raster = true;
        // Expanding the stroke changes the object's bounding box. A clip
        // or mask expressed in that box must keep its original coverage.
        const ClipDef *clip = m_doc->clipFor(n, false), *mask = m_doc->clipFor(n, true);
        if ((clip && clip->objectBounds) || (mask && (mask->objectBounds || mask->regionObjectBounds))) raster = true;
    }
    if (raster) return rasterizedNode(n, 2.0, QColor(0, 0, 0, 0), failure);
    const QPainterPath path = n->paintPath();
    if (path.isEmpty()) return nullptr;
    Brushes::Expansion brush;
    if (n->brush.isValid() && st.stroke.paint.kind != Paint::None && st.stroke.width > 0)
        brush = Brushes::expand(n, *m_doc, [&](const QString &prefix) { return m_doc->nextId(prefix); });
    auto g = std::make_unique<Node>(NodeType::Group);
    g->name = n->displayName() + QStringLiteral(" (expanded)");
    g->transform = n->transform;
    g->style.opacity = st.opacity; g->style.blend = st.blend;
    g->clipRef = n->clipRef; g->maskRef = n->maskRef;
    const QList<QTransform> copies = Effects::copyTransforms(st.effects, path.boundingRect());
    int fills = 0, strokes = 0;
    auto add = [&](const QPainterPath &geom, const Paint &paint, const QString &label, const QString &blend, const QTransform &t, qreal opacity = 1) {
        if (paint.kind == Paint::None || geom.isEmpty()) return;
        auto c = std::make_unique<Node>(NodeType::Path);
        c->path = PathData::fromPainterPath(geom);
        c->style.fill = paint; c->style.stroke.paint = Paint::none(); c->style.blend = blend;
        c->style.fillRule = geom.fillRule();
        c->style.opacity = opacity;
        c->name = label;
        c->transform = t;
        g->appendChild(std::move(c));
    };
    for (const QTransform &t : copies) {
        // A row's own path effects are baked into that row's geometry.
        auto fill = [&](const Paint &p, const QString &blend, const QList<Effect> &fx) { add(Effects::pathWithEffects(path, fx), p, ++fills == 1 ? QStringLiteral("Fill") : QStringLiteral("Fill %1").arg(fills), blend, t); };
        auto stroke = [&](const StrokeStyle &s, const QString &blend, const QList<Effect> &fx) {
            if (s.paint.kind == Paint::None || s.width <= 0) return;
            if (&s == &st.stroke && Brushes::available(n->brush, *m_doc)) {
                for (const auto &piece : brush.nodes) {
                    auto copy = freshClone(piece.get());
                    copy->transform = piece->transform * t;
                    g->appendChild(std::move(copy));
                }
            } else {
                const QPainterPath route = Effects::pathWithEffects(path, fx);
                add(s.variable() ? Geometry::variableStrokeOutline(route, s) : Geometry::strokeOutline(route, s), s.paint, ++strokes == 1 ? QStringLiteral("Stroke") : QStringLiteral("Stroke %1").arg(strokes), blend, t);
            }
        };
        if (n->type == NodeType::Line) stroke(st.stroke, QString(), st.strokeEffects);
        else if (st.strokeBelow) { stroke(st.stroke, QString(), st.strokeEffects); fill(st.fill, QString(), st.fillEffects); }
        else { fill(st.fill, QString(), st.fillEffects); stroke(st.stroke, QString(), st.strokeEffects); }
        for (const AppearanceItem &it : st.extras) {
            if (!it.enabled) continue;
            if (it.kind == AppearanceItem::Fill) fill(it.paint, it.blend, it.effects); else stroke(it.stroke, it.blend, it.effects);
        }
    }
    if (g->childCount() == 0) return nullptr;
    // The caller's Expand macro includes these coordinate-frozen defs, so
    // undo removes them together with the detached stamps.
    if (!brush.clips.isEmpty()) {
        auto clips = m_doc->clips;
        for (auto it = brush.clips.cbegin(); it != brush.clips.cend(); ++it) clips.insert(it.key(), it.value());
        m_doc->undoStack()->push(new SetClipsCommand(m_doc, clips, QStringLiteral("Expand Brush Coverage")));
    }
    if (!brush.patterns.isEmpty()) {
        auto patterns = m_doc->patterns;
        for (auto it = brush.patterns.cbegin(); it != brush.patterns.cend(); ++it) patterns.insert(it.key(), it.value());
        m_doc->undoStack()->push(new SetPatternsCommand(m_doc, patterns, QStringLiteral("Expand Brush Paint")));
    }
    return g;
}

void Backend::expandAppearance() {
    CommandScope recording(this, QStringLiteral("expandAppearance"), {});
    std::vector<Node *> targets;
    for (Node *n : selectedNodes()) if (n->hasOwnStyle() && (n->style.hasStack() || n->style.strokeBelow || n->brush.isValid())) targets.push_back(n);
    if (targets.empty()) { setStatus(tr("Nothing to expand — the selection has a basic appearance")); return; }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Expand Appearance"));
    QStringList ids;
    QString failure;
    for (Node *n : targets) {
        auto repl = expandedNode(n, &failure);
        if (!repl) continue;
        Node *parent = n->parent;
        const int index = n->indexInParent();
        st->push(new RemoveNodeCommand(m_doc, n->id, QStringLiteral("Expand Appearance")));
        auto *ins = new InsertNodeCommand(m_doc, parent->id, index, std::move(repl), QStringLiteral("Expand Appearance"));
        ids << ins->nodeId();
        st->push(ins);
    }
    st->endMacro();
    if (!ids.isEmpty()) setSelection(ids);
    if (!failure.isEmpty()) setStatus(failure);
}

void Backend::expandEffect(int i, const QString &target) {
    // A row's effect cannot bake into the geometry every row shares; say so
    // instead of expanding the whole appearance behind the user's back.
    if (!target.isEmpty()) { setStatus(tr("A row's effect shares the object's geometry: use Expand Appearance to bake every row")); return; }
    Node *n = firstSelectedShape();
    if (!n || i < 0 || i >= n->style.effects.size()) return;
    const Effect e = n->style.effects[i];
    if (!Effects::isPath(e.type)) { expandAppearance(); return; }
    // A path effect bakes into the geometry; the object becomes a path.
    forEachSelectedShape([&](Node *m) {
        if (i >= m->style.effects.size() || m->style.effects[i].type != e.type) return;
        if (m->type == NodeType::Image || m->type == NodeType::Use) return;
        m->path = PathData::fromPainterPath(Effects::applyPath(m->localPath(), m->style.effects[i]));
        if (m->type == NodeType::Text) { m->text = TextData(); m->innerXml.clear(); m->extraAttrs.remove(QStringLiteral("__textsig")); }
        if (m->name.isEmpty()) m->name = nodeTypeName(m->type);
        m->type = NodeType::Path;
        m->style.effects.removeAt(i);
    }, QStringLiteral("Expand %1").arg(Effects::label(e.type)));
}

QList<GraphicStyle> Backend::graphicStylePresets() {
    QList<GraphicStyle> out;
    auto mk = [&](const QString &name, const std::function<void(Style &)> &fn) { GraphicStyle g; g.name = name; g.style.fill = Paint::solid(QColor(0x27, 0x9A, 0xF0)); g.style.stroke.paint = Paint::none(); fn(g.style); out << g; };
    mk(QStringLiteral("Soft Shadow"), [](Style &s) { Effect e = Effects::make(QStringLiteral("drop-shadow")); e.params[QStringLiteral("dx")] = 0; e.params[QStringLiteral("dy")] = 6; e.params[QStringLiteral("blur")] = 12; e.color = QColor(0, 0, 0, 102); s.effects << e; });
    mk(QStringLiteral("Sticker"), [](Style &s) { s.stroke.paint = Paint::solid(Qt::white); s.stroke.width = 8; s.stroke.join = Qt::RoundJoin; s.strokeBelow = true; Effect e = Effects::make(QStringLiteral("drop-shadow")); e.params[QStringLiteral("dx")] = 2; e.params[QStringLiteral("dy")] = 3; e.params[QStringLiteral("blur")] = 4; s.effects << e; });
    mk(QStringLiteral("Double Outline"), [](Style &s) { s.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13)); s.stroke.width = 2; AppearanceItem o; o.kind = AppearanceItem::Stroke; o.stroke.paint = Paint::solid(QColor(0x0B, 0x0E, 0x13)); o.stroke.width = 8; o.stroke.join = Qt::RoundJoin; AppearanceItem w; w.kind = AppearanceItem::Stroke; w.stroke.paint = Paint::solid(Qt::white); w.stroke.width = 5; w.stroke.join = Qt::RoundJoin; s.extras << o << w; });
    mk(QStringLiteral("Neon"), [](Style &s) { s.fill = Paint::solid(QColor(0xFF, 0x3D, 0xA6)); s.stroke.paint = Paint::solid(Qt::white); s.stroke.width = 1.5; Effect g = Effects::make(QStringLiteral("outer-glow")); g.params[QStringLiteral("blur")] = 14; g.color = QColor(0xFF, 0x3D, 0xA6, 230); s.effects << g; });
    mk(QStringLiteral("Emboss"), [](Style &s) { s.fill = Paint::solid(QColor(0xE6, 0xE8, 0xEC)); Effect a = Effects::make(QStringLiteral("inner-shadow")); a.params[QStringLiteral("dx")] = 2; a.params[QStringLiteral("dy")] = 2; a.params[QStringLiteral("blur")] = 3; a.color = QColor(0, 0, 0, 120); Effect b = Effects::make(QStringLiteral("inner-glow")); b.params[QStringLiteral("blur")] = 4; b.color = QColor(255, 255, 255, 200); s.effects << a << b; });
    return out;
}

QVariantList Backend::documentGraphicStyles() const {
    QVariantList out;
    for (const GraphicStyle &g : m_doc->graphicStyles) out << QVariantMap{{QStringLiteral("name"), g.name}, {QStringLiteral("preset"), false}, {QStringLiteral("color"), g.style.fill.representative()}, {QStringLiteral("effects"), g.style.effects.size()}, {QStringLiteral("extras"), g.style.extras.size()}};
    for (const GraphicStyle &g : graphicStylePresets()) if (m_doc->graphicStyleIndex(g.name) < 0) out << QVariantMap{{QStringLiteral("name"), g.name}, {QStringLiteral("preset"), true}, {QStringLiteral("color"), g.style.fill.representative()}, {QStringLiteral("effects"), g.style.effects.size()}, {QStringLiteral("extras"), g.style.extras.size()}};
    return out;
}

void Backend::applyGraphicStyle(const QString &name) {
    const GraphicStyle *found = nullptr;
    const int i = m_doc->graphicStyleIndex(name);
    if (i >= 0) found = &m_doc->graphicStyles[i];
    static const QList<GraphicStyle> presets = graphicStylePresets();
    if (!found) for (const GraphicStyle &g : presets) if (g.name == name) { found = &g; break; }
    if (!found) return;
    const Style st = found->style;
    forEachSelectedAppearance([&](Node *n) {
        if (n->hasOwnStyle()) { n->style = st; if (n->type == NodeType::Line) n->style.fill = Paint::none(); }
        else { n->style.effects = st.effects; n->style.opacity = st.opacity; n->style.blend = st.blend; }
    }, QStringLiteral("Apply Graphic Style"));
}

void Backend::saveGraphicStyle(const QString &name) {
    const Node *n = firstSelectedShape();
    if (!n || name.trimmed().isEmpty()) return;
    QList<GraphicStyle> next = m_doc->graphicStyles;
    GraphicStyle g; g.name = name.trimmed(); g.style = n->style;
    const int i = m_doc->graphicStyleIndex(g.name);
    if (i >= 0) next[i] = g; else next.append(g);
    m_doc->undoStack()->push(new SetGraphicStylesCommand(m_doc, next, QStringLiteral("Save Graphic Style")));
}

void Backend::deleteGraphicStyle(const QString &name) {
    const int i = m_doc->graphicStyleIndex(name);
    if (i < 0) return;
    QList<GraphicStyle> next = m_doc->graphicStyles;
    next.removeAt(i);
    m_doc->undoStack()->push(new SetGraphicStylesCommand(m_doc, next, QStringLiteral("Delete Graphic Style")));
}

// ── export jobs ─────────────────────────────────────────────

QStringList Backend::exportTokens() {
    return {QStringLiteral("{document}"), QStringLiteral("{artboard}"), QStringLiteral("{slice}"), QStringLiteral("{scale}"), QStringLiteral("{suffix}"), QStringLiteral("{width}"), QStringLiteral("{height}"), QStringLiteral("{format}")};
}

QString Backend::exportFolder() const {
    if (!m_doc->filePath.isEmpty()) return QFileInfo(m_doc->filePath).absolutePath();
    return QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
}

QVariantMap Backend::defaultExportJob() const {
    return QVariantMap{
        {QStringLiteral("target"), QStringLiteral("document")}, {QStringLiteral("artboardIndex"), 0},
        {QStringLiteral("format"), QStringLiteral("png")}, {QStringLiteral("scale"), 1.0},
        {QStringLiteral("transparent"), false}, {QStringLiteral("quality"), 92}, {QStringLiteral("colorSpace"), QString()},
        {QStringLiteral("folder"), exportFolder()}, {QStringLiteral("pattern"), QStringLiteral("{document}{artboard}{suffix}")},
        {QStringLiteral("outlineText"), false}, {QStringLiteral("minify"), false}, {QStringLiteral("aiLegacy"), false}, {QStringLiteral("aiColorMode"), QStringLiteral("auto")},
        {QStringLiteral("pdfDpi"), 300.0}, {QStringLiteral("bleed"), 0.0}, {QStringLiteral("pdfFonts"), QStringLiteral("embed")}, {QStringLiteral("pdfColor"), QStringLiteral("rgb")}, {QStringLiteral("cropMarks"), false},
        {QStringLiteral("status"), QStringLiteral("queued")}, {QStringLiteral("message"), QString()}, {QStringLiteral("output"), QString()}};
}

namespace {
QString slug(const QString &s) {
    QString out;
    for (const QChar &c : s.simplified()) out += c.isLetterOrNumber() ? c.toLower() : QLatin1Char('-');
    while (out.contains(QLatin1String("--"))) out.replace(QLatin1String("--"), QLatin1String("-"));
    while (out.startsWith(QLatin1Char('-'))) out.remove(0, 1);
    while (out.endsWith(QLatin1Char('-'))) out.chop(1);
    return out;
}
QString extFor(const QString &format) { return format == QLatin1String("jpg") ? QStringLiteral("jpg") : format; }
bool isRaster(const QString &f) { return f == QLatin1String("png") || f == QLatin1String("jpg") || f == QLatin1String("webp") || f == QLatin1String("tif"); }
QString fmtScale(qreal s) { QString t = QString::number(s, 'f', 2); while (t.endsWith(QLatin1Char('0'))) t.chop(1); if (t.endsWith(QLatin1Char('.'))) t.chop(1); return t; }
}

QList<int> Backend::exportArtboardIndices(const QVariantMap &job) const {
    QList<int> out;
    const QStringList ids = job.value(QStringLiteral("artboardIds")).toStringList();
    for (int i = 0; i < m_doc->artboards.size(); ++i) if (ids.isEmpty() || ids.contains(m_doc->artboards[i].id)) out << i;
    return out;
}

QString Backend::expandExportName(const QVariantMap &job, int artboardIndex) const {
    const QString target = job.value(QStringLiteral("target")).toString();
    QString format = job.value(QStringLiteral("format"), QStringLiteral("png")).toString();
    const bool aiFile = format == QLatin1String("ai");   // an Illustrator-compatible PDF with an .ai name, or the Illustrator 8 file
    const bool aiLegacy = aiFile && job.value(QStringLiteral("aiLegacy")).toBool();
    if (aiFile) format = aiLegacy ? QStringLiteral("eps") : QStringLiteral("pdf");
    const qreal scale = job.value(QStringLiteral("scale"), 1.0).toDouble();
    int ab = artboardIndex >= 0 ? artboardIndex : target == QLatin1String("artboard") ? exportArtboardIndex(job) : job.value(QStringLiteral("artboardIndex"), 0).toInt();
    QString pattern = job.value(QStringLiteral("pattern")).toString();
    if (pattern.trimmed().isEmpty()) pattern = QStringLiteral("{document}{artboard}{suffix}");
    // Every artboard (or slice) to its own file needs the name in it, or they overwrite each other.
    if (target == QLatin1String("artboards") && format != QLatin1String("pdf") && !pattern.contains(QLatin1String("{artboard}"))) pattern += QStringLiteral("{artboard}");
    if (target == QLatin1String("slices") && format != QLatin1String("pdf") && !pattern.contains(QLatin1String("{slice}"))) pattern += QStringLiteral("{slice}");
    QString sliceName;
    if (target == QLatin1String("slices") && ab >= 0 && ab < m_doc->slices.size()) sliceName = slug(m_doc->slices[ab].name.isEmpty() ? m_doc->slices[ab].id : m_doc->slices[ab].name);
    const QString docName = m_doc->filePath.isEmpty() ? QStringLiteral("untitled") : QFileInfo(m_doc->filePath).completeBaseName();
    QString abName;
    if ((target == QLatin1String("artboard") || target == QLatin1String("artboards")) && ab >= 0 && ab < m_doc->artboards.size()) abName = slug(m_doc->artboards[ab].name);
    QRectF area;
    if (target == QLatin1String("selection")) area = selectionExportBounds();
    else if ((target == QLatin1String("artboard") || target == QLatin1String("artboards")) && ab >= 0 && ab < m_doc->artboards.size()) area = m_doc->artboards[ab].rect;
    else if (target == QLatin1String("slices") && ab >= 0 && ab < m_doc->slices.size()) area = m_doc->slices[ab].rect;
    else area = m_doc->artboardsBounds();
    const bool vector = !isRaster(format);
    QString out = pattern;
    out.replace(QLatin1String("{document}"), docName);
    out.replace(QLatin1String("{artboard}"), abName.isEmpty() ? QString() : (pattern.startsWith(QLatin1String("{artboard}")) ? abName : QLatin1Char('-') + abName));
    out.replace(QLatin1String("{slice}"), sliceName.isEmpty() ? QString() : (pattern.startsWith(QLatin1String("{slice}")) ? sliceName : QLatin1Char('-') + sliceName));
    out.replace(QLatin1String("{scale}"), fmtScale(scale) + QLatin1Char('x'));
    out.replace(QLatin1String("{suffix}"), (scale != 1.0 && !vector) ? QStringLiteral("@%1x").arg(fmtScale(scale)) : QString());
    out.replace(QLatin1String("{width}"), QString::number(int(std::lround(area.width() * (vector ? 1 : scale)))));
    out.replace(QLatin1String("{height}"), QString::number(int(std::lround(area.height() * (vector ? 1 : scale)))));
    out.replace(QLatin1String("{format}"), format);
    out.replace(QLatin1Char('/'), QLatin1Char('-'));
    out = out.trimmed();
    if (out.isEmpty()) out = docName;
    const QString extension = aiFile ? QStringLiteral("ai") : extFor(format);
    // An export never replaces the document it is made from: a name that
    // would land on the open file takes a suffix instead.
    QString folder = job.value(QStringLiteral("folder")).toString();
    if (folder.isEmpty()) folder = exportFolder();
    if (isDocumentFile(QDir(folder).filePath(out + QLatin1Char('.') + extension))) out += QStringLiteral("-export");
    return out + QLatin1Char('.') + extension;
}
bool Backend::isDocumentFile(const QString &path) const {
    if (m_doc->filePath.isEmpty()) return false;
    const QFileInfo own(m_doc->filePath), other(path);
    if (QDir::cleanPath(own.absoluteFilePath()) == QDir::cleanPath(other.absoluteFilePath())) return true;
    const QString canonical = own.canonicalFilePath();
    return !canonical.isEmpty() && canonical == other.canonicalFilePath();
}

namespace {
// The nearest existing folder above a missing one, where it would be created.
QFileInfo creationParent(const QString &folder) {
    QFileInfo parent(QFileInfo(folder).absoluteFilePath());
    while (!parent.exists() && !parent.isRoot()) parent = QFileInfo(parent.absolutePath());
    return parent;
}
Exporter::PdfOptions pdfOptionsForJob(const Document &doc, const QVariantMap &job, const QList<int> &chosen) {
    const QString target = job.value(QStringLiteral("target"), QStringLiteral("document")).toString();
    Exporter::PdfOptions po;
    po.nativeWholeDocument = target == QLatin1String("document");
    po.dpi = job.value(QStringLiteral("pdfDpi"), 300).toDouble();
    po.bleed = job.value(QStringLiteral("bleed"), 0).toDouble();
    // With no bleed set on the job, every artboard page gets its own.
    if (po.bleed <= 0 && target != QLatin1String("slices")) {
        if (target == QLatin1String("artboards")) { for (int i : chosen) po.pageBleeds << doc.artboards[i].bleed; }
        else { const int i = job.value(QStringLiteral("artboardIndex"), 0).toInt(); if (i >= 0 && i < doc.artboards.size()) po.pageBleeds << doc.artboards[i].bleed; }
    }
    po.cropMarks = job.value(QStringLiteral("cropMarks")).toBool();
    po.artboardBackgrounds = target == QLatin1String("document") && !job.value(QStringLiteral("transparent")).toBool();
    po.embedFonts = job.value(QStringLiteral("pdfFonts"), QStringLiteral("embed")).toString() != QLatin1String("outline");
    po.editable = job.value(QStringLiteral("format")).toString() == QLatin1String("ai");
    po.cmyk = job.value(QStringLiteral("pdfColor")).toString() == QLatin1String("cmyk");
    po.pdfX4 = job.value(QStringLiteral("pdfX4")).toBool();
    po.title = doc.title();
    return po;
}
}

QStringList Backend::exportBlockers(const QVariantMap &job) const {
    QStringList out;
    QString format = job.value(QStringLiteral("format"), QStringLiteral("png")).toString();
    if (format == QLatin1String("ai")) format = QStringLiteral("pdf");
    const QString folder = job.value(QStringLiteral("folder")).toString();
    if (!folder.isEmpty() && !QFileInfo::exists(folder)) {
        if (const QFileInfo parent = creationParent(folder); !parent.isDir() || !parent.isWritable()) out << tr("The folder %1 cannot be created: %2 is not a writable folder.").arg(folder, parent.absoluteFilePath());
    }
    // The pixel budgets writeExportJob enforces for raster and layered files.
    if (!QStringList{QStringLiteral("svg"), QStringLiteral("svgz"), QStringLiteral("pdf"), QStringLiteral("eps"), QStringLiteral("dxf")}.contains(format)) {
        const bool layered = format == QLatin1String("ora") || format == QLatin1String("psd");
        const int megapixels = layered ? 64 : int(Exporter::MaxOutputPixels >> 20);
        const qreal side = layered ? 30000 : 32768, scale = std::max<qreal>(job.value(QStringLiteral("scale"), 1.0).toDouble(), 0.01);
        const QString target = job.value(QStringLiteral("target"), QStringLiteral("document")).toString();
        QList<QRectF> areas;
        if (target == QLatin1String("selection")) areas << selectionExportBounds();
        else if (target == QLatin1String("artboard")) { const int i = exportArtboardIndex(job); if (i >= 0) areas << m_doc->artboards[i].rect; }
        else if (target == QLatin1String("artboards")) for (int i : exportArtboardIndices(job)) areas << m_doc->artboards[i].rect;
        else if (target == QLatin1String("slices")) for (const auto &slice : m_doc->slices) areas << slice.rect;
        else areas << m_doc->artboardsBounds();
        for (const QRectF &area : areas) {
            const qreal width = area.width() * scale, height = area.height() * scale;
            if (std::isfinite(width) && std::isfinite(height) && width <= side && height <= side && width * height <= megapixels * 1024.0 * 1024) continue;
            out << tr("At %1× this export is %2 × %3 pixels, over the limit of %5 megapixels and %4 pixels per side. Reduce its size or scale.")
                       .arg(formatNumber(scale, 2)).arg(std::llround(std::min(width, 1e15))).arg(std::llround(std::min(height, 1e15))).arg(side).arg(megapixels);
            break;
        }
    }
    return out;
}

QStringList Backend::validateExport(const QVariantMap &job) const {
    QStringList w = exportBlockers(job);
    if (!m_doc->textStyles.isEmpty() && (job.value(QStringLiteral("format")).toString() == QLatin1String("ai") || job.value(QStringLiteral("format")).toString() == QLatin1String("eps")))
        w << tr("Saved text presets are not included in this AI/EPS copy. Keep the SVG to reuse them.");
    w << colorAssetErrors();
    if (!job.value(QStringLiteral("colorSpace")).toString().isEmpty() && !colorProfiles().contains(job.value(QStringLiteral("colorSpace")).toString())) w << tr("Unsupported export colour space.");
    const QString target = job.value(QStringLiteral("target")).toString();
    QString format = job.value(QStringLiteral("format"), QStringLiteral("png")).toString();
    const bool aiFile = format == QLatin1String("ai");   // an Illustrator-compatible PDF with an .ai name, or the Illustrator 8 file
    const bool aiLegacy = aiFile && job.value(QStringLiteral("aiLegacy")).toBool();
    if (aiFile) format = aiLegacy ? QStringLiteral("eps") : QStringLiteral("pdf");
    const bool pdfLayers=!job.value(QStringLiteral("pdfX4")).toBool();
    const bool inkPdf=format==QLatin1String("pdf") && (PrintPdf::needed(*m_doc,pdfLayers) || job.value(QStringLiteral("pdfX4")).toBool());
    QByteArray inkProfile;
    if (inkPdf && !job.value(QStringLiteral("pdfX4")).toBool() && job.value(QStringLiteral("pdfColor")).toString()!=QLatin1String("cmyk")) {
        // Normal copies preserve an imported document's authoring condition.
        // Use the same choice as the writer when explaining its ink support.
        if (Exporter::aiNativeCmykDocument(*m_doc)) inkProfile=Exporter::aiNativeCmykProfile(*m_doc);
        else if (PrintPdf::nativeRgbSupported(*m_doc,pdfLayers)) inkProfile=PrintPdf::nativeRgbProfile(*m_doc,pdfLayers);
    }
    const auto inkRefused=inkPdf ? PrintPdf::preflight(*m_doc,inkProfile,pdfLayers) : QStringList();
    if (inkPdf) {
        QStringList names; for (const auto &g : m_doc->globalColors) if (g.spot && globalColorUses(g.name)>0) names << g.name;
        if (!names.isEmpty()) w << tr("Named inks in the document: %1.").arg(names.join(QStringLiteral(", ")));
        const auto &refused = inkRefused; w << refused;
        if (refused.isEmpty()) {
            w << tr("Print PDF preserves named ink plates and overprint. Text is outlined. View → Overprint Preview shows ink overlap; use a separation proof to inspect the exported plates.");
            if (PrintPdf::hasProcessRaster(*m_doc,pdfLayers)) w << tr("Effects on ordinary-colour artwork are embedded as CMYK images at Raster dpi. Other artwork retains its named inks and overprint.");
            if (PrintPdf::hasSpotRaster(*m_doc,pdfLayers)) w << tr("Supported named-ink effects are embedded with separate process and named-ink planes at Raster dpi. Uniform spot blur and feather retain tint and overprint; unaffected objects keep their original inks and overprint.");
        } else if (!aiFile || job.value(QStringLiteral("pdfX4")).toBool())
            w << tr("This print export cannot preserve the artwork's ink instructions. Resolve the listed conversion errors before exporting.");
    }
    if (job.value(QStringLiteral("pdfX4")).toBool()) w<<(PrintColor::usingProfile()?tr("PDF/X-4 export runs internal checks for output intent, page boxes and metadata. Obtain a printer proof before production."):tr("PDF/X-4 requires a CMYK ICC press profile in Colour Settings."));
    if (format == QLatin1String("pdf") && !aiFile && !inkPdf && Exporter::pdfNeedsRaster(*m_doc)) w << tr("PDF pages will be rendered at Raster dpi with 16-bit colour to preserve image, transparency and effect compositing.");
    const bool cmykPdf = format == QLatin1String("pdf") && job.value(QStringLiteral("pdfColor")).toString() == QLatin1String("cmyk");
    if (aiFile && inkPdf && !job.value(QStringLiteral("pdfX4")).toBool()) if (const auto &refused = inkRefused; !refused.isEmpty())
        w << tr("Named inks and overprint are written as ordinary colour in this copy, because the separations writer cannot take this artwork (%1)").arg(refused.first());
    if (aiLegacy) {
        w << tr("Illustrator 8 format: layers, gradients, plain-path patterns and supported text stay editable. Illustrator uses fonts installed on its own machine. Path text becomes positioned characters. Simple transparency becomes opaque paths; complex transparency, masks and effects become images. Expensive artwork may use a lower raster resolution.");
    } else if (aiFile) {
        const QList<int> chosen = exportArtboardIndices(job);
        QList<QRectF> pages;
        QVariantMap previewJob = job;
        if (target == QLatin1String("selection")) pages << selectionExportBounds();
        else if (target == QLatin1String("artboards")) { for (int i : chosen) pages << m_doc->artboards[i].rect; }
        else if (target == QLatin1String("slices")) { for (const auto &slice : m_doc->slices) pages << slice.rect; }
        else if (target == QLatin1String("artboard")) {
            const int i = exportArtboardIndex(job);
            previewJob[QStringLiteral("artboardIndex")] = i;
            if (i >= 0) pages << m_doc->artboards[i].rect;
        } else pages << m_doc->artboardsBounds();
        const QString fallback = Exporter::aiNativeFallbackReason(*m_doc, pages, pdfOptionsForJob(*m_doc, previewJob, chosen));
        const bool native = fallback.isEmpty();
        if (native)
            w << tr("This AI copy keeps native Illustrator layers, supported paths, text, gradients, opacity and named inks editable. Illustrator uses fonts installed on its own machine. Supported shared symbols keep their definitions and instances. Live path and brush effects are expanded; keep the SVG to edit their settings.");
        else
            w << tr("This AI copy uses PDF artwork for %1. Supported vectors remain editable, but Illustrator layer and shared-symbol organization may be expanded. Keep the SVG for the original editing structure.").arg(fallback);
        if (!native && !inkPdf && !Exporter::pdfNeedsRaster(*m_doc)) w << tr("Supported text stays editable with fonts embedded; paths, gradients and groups remain vector artwork. Custom variable-font designs are outlined to prevent font substitution.");
        if (!native && !inkPdf && Exporter::pdfNeedsRaster(*m_doc) && job.value(QStringLiteral("pdfColor")).toString() != QLatin1String("cmyk")) {
            if (m_doc->rootAttrs.value(QStringLiteral("omavector:svg-compositing")) == QLatin1String("sRGB"))
                w << tr("Supported SVG paths, gradients, text and transparency remain editable. Raster effects are embedded at Raster dpi. Mesh and freeform shading is non-native artwork in Illustrator; keep the SVG to edit its control points.");
            else w << tr("Opaque paths, strokes and text remain editable. Native transparency, masks and effects are embedded with their backdrop at Raster dpi to preserve their appearance in Illustrator. Mesh and freeform shading is non-native artwork in Illustrator; keep the SVG to edit its control points.");
        }
        else if (!native && !inkPdf && Exporter::pdfNeedsRaster(*m_doc)) w << tr("Transparency, blend modes, masks or raster effects make the page render to pixels, which Illustrator cannot edit. Expand or remove them for an editable file.");
    }
    if(aiFile || format==QLatin1String("eps")) {
        const auto focal=[](const Paint &p){return p.kind==Paint::Radial && p.g1!=p.g2;};
        QSet<const Node *> seen;QList<const Node *> pending{m_doc->root()};bool outlined=false;
        while(!pending.isEmpty() && !outlined) {
            const Node *n=pending.takeLast();if(!n || seen.contains(n))continue;seen.insert(n);
            outlined=n->style.stroke.width>0 && focal(n->style.stroke.paint);
            for(const auto &row:n->style.extras)if(row.enabled && row.kind==AppearanceItem::Stroke && row.stroke.width>0)outlined|=focal(row.stroke.paint);
            for(const auto &override:n->overrides)if(override.stroke)outlined|=focal(*override.stroke);
            for(const auto &child:n->children)pending.append(child.get());
            if(n->type==NodeType::Use)pending.append(m_doc->useTarget(n));
            if(n->brush.isValid())if(const auto *symbol=m_doc->symbolFor(n->brush.symbol))pending.append(symbol->content.get());
        }
        if(outlined)w<<tr("Radial strokes with an offset focal point become filled vector paths to preserve their appearance in Illustrator. Keep the SVG to edit their stroke width.");
    }
    if (cmykPdf) w << (PrintColor::usingProfile() ? tr("CMYK through %1 (%2) — Colour Settings chooses the press profile and rendering intent; the profile is named as the output intent.").arg(PrintColor::profileName(), PrintColor::renderingIntentNames().value(PrintColor::renderingIntent()).toLower())
                                                  : tr("No CMYK ICC profile was found, so the built-in formula converts colours. Put a press profile in ~/.local/share/color/icc for a real proof."));
    if (format == QLatin1String("pdf")) {
        QStringList spots;
        for (const GlobalColor &g : m_doc->globalColors) if (g.spot && globalColorUses(g.name) > 0) spots << g.name;
        if (!spots.isEmpty() && !inkPdf) w << tr("Spot colour(s) %1 print as process %2 — no separation plates are written.").arg(spots.join(QStringLiteral(", ")), cmykPdf ? QStringLiteral("CMYK") : QStringLiteral("RGB"));
    } else if (format == QLatin1String("eps")) {
        // Solid spot fills and strokes are written as separations; report
        // only the artwork that the printable EPS converts to process colour.
        if (const QStringList spots = Exporter::epsProcessSpots(*m_doc); !spots.isEmpty())
            w << tr("Spot colour(s) %1 in flattened, gradient or mixed-ink artwork print as process colour in this EPS. Solid spot fills and strokes keep their separation plates.").arg(spots.join(QStringLiteral(", ")));
    }
    if ((format == QLatin1String("svg") || format == QLatin1String("svgz"))
        && m_doc->rootAttrs.value(QStringLiteral("omavector:svg-compositing")) != QLatin1String("sRGB"))
        w << tr("SVG keeps supported paths and gradients editable. Linear-light transparency and effects are embedded with their backdrop to preserve appearance in external editors. Keep the original document to edit those effects.");
    if (format == QLatin1String("svg") || format == QLatin1String("svgz"))
        w << tr("SVG preserves pattern placement with shared tile instances; complex or very dense patterned objects use an embedded image. Text with negative tracking or variable-font axes is outlined for matching appearance in Illustrator. Keep the original document for text and pattern editing.");
    if ((format == QLatin1String("svg") || format == QLatin1String("svgz") || aiFile) && SceneRenderer::hasSvgLinearComposition(*m_doc))
        w << tr("Mixed SVG colour-space compositing is embedded with its backdrop to preserve appearance. The original objects remain editable in this document.");
    const QString folder = job.value(QStringLiteral("folder")).toString();
    if (target == QLatin1String("artboard") && exportArtboardIndex(job) < 0) w << tr("The export artboard is no longer available. Choose another artboard.");
    if (target == QLatin1String("selection") && m_selection.isEmpty()) w << tr("Nothing is selected — the job has nothing to export.");
    if (m_doc->artboards.isEmpty() && target != QLatin1String("selection")) w << tr("The document has no artboard.");
    if (target == QLatin1String("slices") && m_doc->slices.isEmpty()) w << tr("There are no slices — Object ▸ Slices ▸ Make Slice from Selection.");
    if (target == QLatin1String("artboards") && !job.value(QStringLiteral("artboardIds")).toStringList().isEmpty()) {
        const int n = exportArtboardIndices(job).size();
        if (n == 0) w << tr("None of the chosen artboards is in the document any more. Choose again.");
        else if (n < job.value(QStringLiteral("artboardIds")).toStringList().size()) w << tr("%1 of the chosen artboards are no longer in the document; the rest export.").arg(job.value(QStringLiteral("artboardIds")).toStringList().size() - n);
    }
    if (target == QLatin1String("slices") && (format == QLatin1String("svg") || format == QLatin1String("svgz"))) w << tr("SVG is the whole document; slices only cut rasters and PDF pages.");
    if (folder.isEmpty()) w << tr("No destination folder.");
    else {
        const QFileInfo fi(folder);
        if (!fi.exists()) { if (const QFileInfo parent = creationParent(folder); parent.isDir() && parent.isWritable()) w << tr("The folder %1 does not exist — it will be created.").arg(folder); }
        else if (!fi.isDir() || !fi.isWritable()) w << tr("The folder %1 is not writable.").arg(folder);
        else {
            const QStorageInfo st(folder);
            if (st.isValid() && st.bytesAvailable() >= 0 && st.bytesAvailable() < qint64(50) * 1024 * 1024) w << tr("Less than 50 MB free where the file is going.");
        }
        if (!m_doc->filePath.isEmpty() && format != QLatin1String("pdf")) {
            // The name the job would have had without the rule that spares the open document.
            const QString name = expandExportName(job), own = QFileInfo(m_doc->filePath).fileName();
            if (name == QFileInfo(own).completeBaseName() + QStringLiteral("-export.") + QFileInfo(own).suffix() && isDocumentFile(QDir(folder).filePath(own)))
                w << tr("An export never replaces the open document: this copy will be named %1.").arg(name);
        }
    }
    if (format == QLatin1String("jpg") && job.value(QStringLiteral("transparent")).toBool()) w << tr("JPEG has no transparency — the background will be white.");
    if (m_doc->colorProfile != QLatin1String("sRGB") && (format == QLatin1String("svg") || format == QLatin1String("svgz"))) w << tr("SVG carries no colour profile — the %1 numbers will be read as sRGB by other viewers.").arg(m_doc->colorProfile);
    if (m_doc->colorProfile != QLatin1String("sRGB") && format == QLatin1String("eps")) w << tr("EPS carries no colour profile — the %1 numbers will be read as device RGB.").arg(m_doc->colorProfile);
    if (format == QLatin1String("ora") || format == QLatin1String("psd")) {
        w << tr("%1 keeps each top-level layer as its own pixel layer (name, visibility and blend mode kept) at the chosen scale, plus the merged picture. Everything inside a layer flattens; text and vectors stop being editable.").arg(format == QLatin1String("ora") ? QStringLiteral("OpenRaster") : QStringLiteral("Photoshop PSD"));
        if (format == QLatin1String("psd")) w << tr("PSD is written as 8-bit RGB; layer opacity is baked into the pixels.");
    }
    if (format == QLatin1String("dxf")) {
        int images = 0, gradients = 0;
        std::vector<Node *> everything; m_doc->root()->collect(everything);
        for (Node *n : everything) { if (n->type == NodeType::Image) ++images; if (n->style.fill.isGradient() || n->style.stroke.paint.isGradient()) ++gradients; }
        w << tr("DXF is written in millimetres for CAD: paths become splines and polylines, fills solid hatches, text TEXT entities on one DXF layer per layer.");
        if (images) w << tr("%n placed image(s) are left out — DXF carries no pixels.", "", images);
        if (gradients) w << tr("%n gradient(s) flatten to their first colour.", "", gradients);
    }
    if (format == QLatin1String("eps")) {
        if (job.value(QStringLiteral("transparent")).toBool()) w << tr("EPS has no transparency — flattened regions will sit on white.");
        if (const int flat = Exporter::epsFlattenCount(*m_doc)) w << tr("%n object(s) use linear gradients, transparency, blend modes, masks, patterns or raster effects. Printable EPS flattens those to images at %1 dpi; supported native Illustrator editing data retains the original objects.", "", flat).arg(job.value(QStringLiteral("pdfDpi"), 300).toInt());
    }
    // Fonts, effects, references and images across the document.
    QSet<QString> refs;
    int rasterFx = 0, otherFx = 0, imagesMissing = 0, brushes = 0, brushesMissing = 0;
    std::vector<Node *> all; m_doc->root()->collect(all);
    for (const SymbolDef &d : m_doc->symbols) if (d.content) d.content->collect(all);
    for (Node *n : all) {
        if (n->brush.isValid() && n->style.stroke.paint.kind != Paint::None && n->style.stroke.width > 0) {
            if (Brushes::available(n->brush, *m_doc)) ++brushes;
            else ++brushesMissing;
        }
        for (const Effect &e : n->style.effects) { if (!e.enabled) continue; if (Effects::isRaster(e.type)) ++rasterFx; else ++otherFx; }
        for (const Paint *p : {&n->style.fill, &n->style.stroke.paint}) if (p->kind == Paint::Reference) refs.insert(p->ref);
        if (n->type == NodeType::Image && !n->href.startsWith(QLatin1String("data:"))) {
            const QString path = m_doc->imagePath(n->href);
            if (path.isEmpty() || !QFileInfo::exists(path)) ++imagesMissing;
        }
    }
    for (const QVariant &row : documentFonts()) { const auto font = row.toMap(); if (font.value(QStringLiteral("missing")).toBool())
        w << tr("Font \"%1\" is not installed — a fallback face will be used.").arg(font.value(QStringLiteral("family")).toString()); }
    const QVariantMap fonts = documentFontDiagnostics();
    for (const QVariant &row : fonts.value(QStringLiteral("faces")).toList()) {
        const auto face = row.toMap();
        if (face.value(QStringLiteral("problem")).toBool() && !face.value(QStringLiteral("missingFamily")).toBool())
            w << tr("Font \"%1\" (%2): %3 See Type → Document Fonts.").arg(face.value(QStringLiteral("family")).toString(), face.value(QStringLiteral("requested")).toString(), face.value(QStringLiteral("messages")).toStringList().join(QLatin1Char(' ')));
    }
    if (const int count = fonts.value(QStringLiteral("missingOccurrences")).toInt())
        w << tr("%n text fragment(s) have missing glyphs and may show boxes. See Type → Document Fonts.", "", count);
    if (const int count = fonts.value(QStringLiteral("fallbackOccurrences")).toInt())
        w << tr("%n text fragment(s) use fallback fonts. See Type → Document Fonts for the characters and resolved faces.", "", count);
    if (rasterFx && format == QLatin1String("pdf")) w << tr("%n raster effect(s) will be embedded at %1 dpi.", "", rasterFx).arg(job.value(QStringLiteral("pdfDpi"), 300).toInt());
    if (rasterFx && (format == QLatin1String("svg") || format == QLatin1String("svgz"))) w << tr("%n raster effect(s). Brush appearances are exported automatically; other objects use SVG filters where supported.", "", rasterFx);
    if (otherFx && (format == QLatin1String("svg") || format == QLatin1String("svgz"))) w << tr("%n live path or copy effect(s). Effects outside expanded brushes may need Expand Appearance for other SVG viewers.", "", otherFx);
    if (brushes && (format == QLatin1String("svg") || format == QLatin1String("svgz"))) w << tr("%n brush(es) expand automatically for SVG export. Complex brush appearances become images; save the document to keep its brushes editable.", "", brushes);
    if (brushesMissing) w << tr("%n brush(es) reference missing symbols — the plain stroke will be used.", "", brushesMissing);
    if (!refs.isEmpty()) w << tr("%n paint(s) reference definitions that are not in the document and will draw grey.", "", refs.size());
    if (imagesMissing) w << tr("%n linked image(s) cannot be found.", "", imagesMissing);
    return w;
}

QStringList Backend::runExportJob(const QVariantMap &requested) {
    if (Scripting::running(this)) return Scripting::nativeCall(this, "export", requested).value("files").toStringList();
    return writeExportJob(requested, {});
}

QStringList Backend::writeExportJob(const QVariantMap &requested, const QString &stage, const std::function<void(int, int, const QString &)> &progress) {
    QVariantMap job = requested;
    if (!job.contains("target")) job["target"] = "document";
    if (job.value(QStringLiteral("target")).toString() == QLatin1String("artboard")) {
        const int index = exportArtboardIndex(job);
        if (index < 0) { emit error(tr("The export artboard is no longer available. Choose another artboard.")); return {}; }
        job[QStringLiteral("artboardIndex")] = index;
    }
    const auto colorErrors = colorAssetErrors();
    if (!colorErrors.isEmpty()) { emit error(colorErrors.join(QLatin1Char('\n'))); return {}; }
    const QString outputSpace = job.value(QStringLiteral("colorSpace")).toString().isEmpty() ? m_doc->colorProfile : job.value(QStringLiteral("colorSpace")).toString();
    if (!colorProfiles().contains(outputSpace)) { emit error(tr("Unsupported export colour space.")); return {}; }
    // Exporting never applies an open definition edit behind the user's
    // back. (The export queue renders from a snapshot that already includes
    // the session, so only this direct path has to refuse.)
    if (m_doc->isolating()) { emit error(tr("Finish editing the symbol, pattern or mask before exporting directly, or use Export, which includes the open edit.")); return {}; }
    const QString target = job.value(QStringLiteral("target")).toString();
    QString format = job.value(QStringLiteral("format"), QStringLiteral("png")).toString();
    const bool aiFile = format == QLatin1String("ai");   // an Illustrator-compatible PDF with an .ai name, or the Illustrator 8 file
    const bool aiLegacy = aiFile && job.value(QStringLiteral("aiLegacy")).toBool();
    if (aiFile) format = aiLegacy ? QStringLiteral("eps") : QStringLiteral("pdf");
    const qreal scale = std::max<qreal>(job.value(QStringLiteral("scale"), 1.0).toDouble(), 0.01);
    const bool transparent = job.value(QStringLiteral("transparent")).toBool();
    const int quality = job.value(QStringLiteral("quality"), 92).toInt();
    QString folder = job.value(QStringLiteral("folder")).toString();
    if (folder.isEmpty()) folder = exportFolder();
    if (!QDir().mkpath(folder)) { emit error(QStringLiteral("Cannot create %1").arg(folder)); return {}; }
    QStringList written;
    const QList<int> chosen = exportArtboardIndices(job);
    const int total = (format == "pdf" || format == "svg" || format == "svgz") ? 1 : target == "artboards" ? chosen.size() : target == "slices" ? m_doc->slices.size() : 1;
    if ((!QStringList{"svg", "svgz", "pdf", "eps", "dxf", "ora", "psd"}.contains(format) && !QImageWriter::supportedImageFormats().contains(format.toLatin1())) || !QStringList{"document", "selection", "artboard", "artboards", "slices"}.contains(target)
        || !std::isfinite(scale) || !std::isfinite(job.value("pdfDpi", 300).toDouble()) || !std::isfinite(job.value("bleed", 0).toDouble()) || total < 1 || total > 4096) {
        emit error(tr("Invalid export format, target, size or resolution.")); return {};
    }
    auto outputPath = [&](const QString &finalPath) {
        if (progress) progress(written.size(), total, QFileInfo(finalPath).fileName());
        return stage.isEmpty() ? finalPath : QDir(stage).filePath(QFileInfo(finalPath).fileName());
    };
    // Resuming a paused export: a file already staged in full is kept, not rendered again.
    const bool resume = !stage.isEmpty() && job.value(QStringLiteral("resume")).toBool();
    auto staged = [&](const QString &path) { return resume && QFileInfo(path).isFile() && QFileInfo(path).size() > 0; };
    auto areaFor = [&](int ab, QColor *bg) {
        if (target == QLatin1String("selection")) { if (bg) *bg = transparent ? QColor(0, 0, 0, 0) : QColor(Qt::white); return selectionExportBounds(); }
        if ((target == QLatin1String("artboard") || target == QLatin1String("artboards")) && ab >= 0 && ab < m_doc->artboards.size()) {
            const Artboard &a = m_doc->artboards[ab];
            if (bg) *bg = (transparent || a.transparent) ? QColor(0, 0, 0, 0) : a.background;
            return a.rect;
        }
        if (target == QLatin1String("slices") && ab >= 0 && ab < m_doc->slices.size()) {
            if (bg) *bg = transparent ? QColor(0, 0, 0, 0) : QColor(Qt::white);
            return m_doc->slices[ab].rect;
        }
        if (bg) *bg = transparent ? QColor(0, 0, 0, 0) : QColor(Qt::white);
        return m_doc->artboardsBounds();
    };
    if (format == QLatin1String("svg") || format == QLatin1String("svgz")) {
        Exporter::SvgOptions so; so.outlineText = job.value(QStringLiteral("outlineText")).toBool(); so.minify = job.value(QStringLiteral("minify")).toBool();
        const QString finalPath = QDir(folder).filePath(expandExportName(job));
        const QString path = outputPath(finalPath);
        so.outputPath = finalPath;
        if (staged(path)) { written << path; return written; }
        QString err;
        QByteArray bytes = Exporter::svgText(*m_doc, so, &err).toUtf8();
        if (bytes.isEmpty()) { emit error(err); return {}; }
        if (format == QLatin1String("svgz")) { bytes = Exporter::gzip(bytes, &err); if (bytes.isEmpty()) { emit error(err); return {}; } }
        QSaveFile f(path);
        if (!f.open(QIODevice::WriteOnly)) { emit error(f.errorString()); return {}; }
        f.write(bytes);
        if (!f.commit()) { emit error(f.errorString()); return {}; }
        written << path;
    } else if (format == QLatin1String("pdf")) {
        QList<QRectF> pages; QList<QColor> bgs;
        if (target == QLatin1String("artboards")) { for (int i : chosen) { QColor bg; pages << areaFor(i, &bg); bgs << bg; } }
        else if (target == QLatin1String("slices")) { for (int i = 0; i < m_doc->slices.size(); ++i) { QColor bg; pages << areaFor(i, &bg); bgs << bg; } }
        else { QColor bg; pages << areaFor(job.value(QStringLiteral("artboardIndex"), 0).toInt(), &bg); bgs << bg; }
        for (const QRectF &r : pages) if (r.isEmpty()) { emit error(QStringLiteral("Nothing to export.")); return {}; }
        const Exporter::PdfOptions po = pdfOptionsForJob(*m_doc, job, chosen);
        const QString path = outputPath(QDir(folder).filePath(expandExportName(job, (target == QLatin1String("artboards") || target == QLatin1String("slices")) ? -1 : job.value(QStringLiteral("artboardIndex"), 0).toInt())));
        QString err;
        if (!staged(path) && !(aiFile ? Exporter::writeAi(*m_doc, pages, bgs, path, po, &err) : Exporter::writePdf(*m_doc, pages, bgs, path, po, &err))) { emit error(QStringLiteral("PDF export failed: %1").arg(err)); return {}; }
        written << path;
        if(job.value(QStringLiteral("pdfPlates")).toBool()) {
            const auto plates=PrintPdf::separations(path,std::clamp<qreal>(po.dpi,36,600),&err);
            if(plates.isEmpty()){emit error(tr("Plate proof failed: %1").arg(err));return {};}
            int proofIndex=0;
            for(const auto &plate:plates){
                QString name=plate.name; name.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9()._-]")),QStringLiteral("_"));
                const QString platePath=outputPath(QDir(folder).filePath(QFileInfo(path).completeBaseName()+QStringLiteral("-%1-").arg(++proofIndex,3,10,QLatin1Char('0'))+name));
                QSaveFile file(platePath);if(!file.open(QIODevice::WriteOnly) || file.write(plate.tiff)!=plate.tiff.size() || !file.commit()){emit error(file.errorString());return {};}
                written<<platePath;
            }
        }
    } else if (format == QLatin1String("ora") || format == QLatin1String("psd")) {
        // One rendered image per layer plus the merged picture, from a copy so
        // no layer's visibility changes in the open document.
        QList<int> indices;
        if (target == QLatin1String("artboards")) indices = chosen;
        else if (target == QLatin1String("slices")) for (int i = 0; i < m_doc->slices.size(); ++i) indices << i;
        else indices << job.value(QStringLiteral("artboardIndex"), 0).toInt();
        Document copy; QString parseError;
        copy.filePath = m_doc->filePath; copy.assetBaseDir = m_doc->resourceBaseDir();
        if (!copy.fromSvg(m_doc->toSvg().toUtf8(), &parseError)) { emit error(parseError); return {}; }
        for (int ab : indices) {
            QColor bg;
            const QRectF area = areaFor(ab, &bg);
            if (area.isEmpty()) { emit error(QStringLiteral("Nothing to export.")); return {}; }
            const qreal width = area.width() * scale, height = area.height() * scale;
            if (!std::isfinite(width) || !std::isfinite(height) || width > 30000 || height > 30000 || width * height > 64.0 * 1024 * 1024) { emit error(tr("The layered export exceeds 64 megapixels or 30000 pixels per side. Reduce its scale.")); return {}; }
            const QString path = outputPath(QDir(folder).filePath(expandExportName(job, ab)));
            if (staged(path)) { written << path; continue; }
            QList<RasterLayers::LayerImage> layers;
            // One picture per layer, bottom to top. The files hold a flat
            // list, so a sublayer is its own entry named "Parent / Child", and
            // a layer's own objects between its sublayers make entries of their
            // own so the stacking survives.
            struct Entry { QString name; Node *layer; QList<Node *> members; };
            std::vector<Entry> entries;
            std::function<void(Node *, const QString &)> gather = [&](Node *layer, const QString &name) {
                Entry run{name, layer, {}}; bool sublayers = false; int index = 0;
                for (const auto &c : layer->children) {
                    if (c->type != NodeType::Layer) { run.members << c.get(); continue; }
                    if (!run.members.isEmpty()) { entries.push_back(run); run.members.clear(); }
                    sublayers = true; ++index;
                    gather(c.get(), name + QStringLiteral(" / ") + (c->name.isEmpty() ? QStringLiteral("Sublayer %1").arg(index) : c->name));
                }
                if (!run.members.isEmpty() || !sublayers) entries.push_back(run);
            };
            {
                int index = 0;
                for (const auto &l : copy.root()->children) { ++index; gather(l.get(), l->name.isEmpty() ? QStringLiteral("Layer %1").arg(index) : l->name); }
            }
            std::vector<Node *> all; copy.root()->collect(all);
            std::vector<std::pair<bool, QString>> saved; for (Node *n : all) saved.emplace_back(n->visible, n->style.blend);
            const auto restore = [&] { for (size_t k = 0; k < all.size(); ++k) { all[k]->visible = saved[k].first; all[k]->style.blend = saved[k].second; } };
            for (const Entry &e : entries) {
                QSet<const Node *> chain; bool shown = true; QString blend;
                for (Node *p = e.layer; p && p != copy.root(); p = p->parent) {
                    chain.insert(p); shown = shown && p->visible;
                    if (blend.isEmpty()) blend = p->style.blend;
                    p->style.blend.clear();   // the file's own blend mode composites it
                }
                // Only this entry's layers and objects draw: its layer chain is
                // forced on, everything else beside it is off.
                for (Node *n : all) {
                    if (n->parent != copy.root() && n->parent->type != NodeType::Layer) continue;
                    if (chain.contains(n)) n->visible = true;
                    else if (!e.members.contains(n)) n->visible = false;
                }
                QImage img = Exporter::renderArea(copy, area, scale, QColor(0, 0, 0, 0), false);
                img = OmaColor::output(img, OmaColor::linearSpace(copy.colorProfile), QStringLiteral("sRGB")).convertToFormat(QImage::Format_ARGB32);
                restore();
                RasterLayers::LayerImage layer;
                layer.name = e.name; layer.image = img; layer.visible = shown; layer.blend = blend;
                layers << layer;
            }
            QImage merged = Exporter::renderArea(copy, area, scale, bg, target != QLatin1String("selection") && !transparent);
            merged = OmaColor::output(merged, OmaColor::linearSpace(copy.colorProfile), QStringLiteral("sRGB")).convertToFormat(QImage::Format_ARGB32);
            QString err;
            const QSize canvas = merged.size();
            const QByteArray bytes = format == QLatin1String("ora") ? RasterLayers::writeOra(layers, merged, canvas, 72 * scale, &err) : RasterLayers::writePsd(layers, merged, canvas, 72 * scale, &err);
            if (bytes.isEmpty()) { emit error(QStringLiteral("%1 export failed: %2").arg(format.toUpper(), err)); return {}; }
            QSaveFile f(path);
            if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size() || !f.commit()) { emit error(QStringLiteral("Cannot write %1").arg(path)); return {}; }
            written << path;
        }
    } else if (format == QLatin1String("dxf")) {
        QList<int> indices;
        if (target == QLatin1String("artboards")) indices = chosen;
        else if (target == QLatin1String("slices")) for (int i = 0; i < m_doc->slices.size(); ++i) indices << i;
        else indices << job.value(QStringLiteral("artboardIndex"), 0).toInt();
        for (int ab : indices) {
            const QRectF area = areaFor(ab, nullptr);
            if (area.isEmpty()) { emit error(QStringLiteral("Nothing to export.")); return {}; }
            const QString path = outputPath(QDir(folder).filePath(expandExportName(job, ab)));
            if (staged(path)) { written << path; continue; }
            QString err; int skipped = 0;
            const QByteArray bytes = DxfIO::fromDocument(*m_doc, area, &err, &skipped);
            if (bytes.isEmpty()) { emit error(QStringLiteral("DXF export failed: %1").arg(err)); return {}; }
            QSaveFile f(path);
            if (!f.open(QIODevice::WriteOnly) || f.write(bytes) != bytes.size() || !f.commit()) { emit error(QStringLiteral("Cannot write %1").arg(path)); return {}; }
            written << path;
        }
    } else if (format == QLatin1String("eps")) {
        QList<int> indices;
        if (target == QLatin1String("artboards")) indices = chosen;
        else if (target == QLatin1String("slices")) for (int i = 0; i < m_doc->slices.size(); ++i) indices << i;
        else indices << job.value(QStringLiteral("artboardIndex"), 0).toInt();
        for (int ab : indices) {
            QColor bg;
            const QRectF area = areaFor(ab, &bg);
            if (area.isEmpty()) { emit error(QStringLiteral("Nothing to export.")); return {}; }
            Exporter::EpsOptions eo;
            eo.nativeWholeDocument = target == QLatin1String("document");
            eo.dpi = job.value(QStringLiteral("pdfDpi"), 300).toDouble();
            eo.title = m_doc->title();
            eo.artboardBackgrounds = target != QLatin1String("selection") && !transparent;
            eo.liveText = !job.value(QStringLiteral("outlineText")).toBool();
            const QString colorMode = job.value(QStringLiteral("aiColorMode")).toString();
            eo.colorMode = colorMode == QLatin1String("cmyk") ? 1 : colorMode == QLatin1String("rgb") ? 2 : 0;
            const QString path = outputPath(QDir(folder).filePath(expandExportName(job, ab)));
            if (staged(path)) { written << path; continue; }
            QString err;
            if (!Exporter::writeEps(*m_doc, area, bg, path, eo, &err)) { emit error(QStringLiteral("EPS export failed: %1").arg(err)); return {}; }
            written << path;
        }
    } else {
        QList<int> indices;
        if (target == QLatin1String("artboards")) indices = chosen;
        else if (target == QLatin1String("slices")) for (int i = 0; i < m_doc->slices.size(); ++i) indices << i;
        else indices << job.value(QStringLiteral("artboardIndex"), 0).toInt();
        struct RasterTask {
            QRectF area;
            QColor bg;
            QString finalPath;
            QString path;
            qint64 pixels = 0;
            bool alreadyStaged = false;
        };
        QList<RasterTask> tasks;
        tasks.reserve(indices.size());
        int pendingCount = 0;
        for (int ab : indices) {
            RasterTask task;
            task.area = areaFor(ab, &task.bg);
            if (task.area.isEmpty()) { emit error(QStringLiteral("Nothing to export.")); return {}; }
            const qreal width = task.area.width() * scale, height = task.area.height() * scale;
            if (!std::isfinite(width) || !std::isfinite(height) || width > Exporter::MaxOutputSide || height > Exporter::MaxOutputSide || width * height > double(Exporter::MaxOutputPixels)) {
                emit error(tr("The raster export exceeds 192 megapixels or 32768 pixels per side. Reduce its size or scale, or export the artboards separately."));
                return {};
            }
            task.finalPath = QDir(folder).filePath(expandExportName(job, ab));
            task.path = stage.isEmpty() ? task.finalPath : QDir(stage).filePath(QFileInfo(task.finalPath).fileName());
            task.pixels = std::max<qint64>(1, qint64(std::ceil(width)) * qint64(std::ceil(height)));
            task.alreadyStaged = staged(task.path);
            if (!task.alreadyStaged) ++pendingCount;
            tasks.append(std::move(task));
        }
        const bool artboardFills = target != QLatin1String("selection") && !transparent;
        const QString linear = OmaColor::linearSpace(m_doc->colorProfile);
        if (pendingCount <= 1 || QThread::idealThreadCount() < 2) {
            for (const RasterTask &task : tasks) {
                if (progress) progress(written.size(), total, QFileInfo(task.finalPath).fileName());
                if (task.alreadyStaged) { written << task.path; continue; }
                const QImage img = Exporter::renderOutput(*m_doc, task.area, scale, task.bg, artboardFills, linear, outputSpace, QFileInfo(task.path).suffix().toLower());
                QString err;
                if (!Exporter::writeEncodable(img, task.path, quality, &err)) { emit error(QStringLiteral("Export failed: %1").arg(err)); return {}; }
                written << task.path;
            }
        } else {
            // Qt's font layout/glyph cache is not safe to invoke concurrently across
            // threads; keep rendering on the caller thread when text is present and
            // pipeline colour-management + file encoding across workers.
            auto treeHasText = [](const Node *root) {
                if (!root) return false;
                std::vector<const Node *> stack{root};
                while (!stack.empty()) {
                    const Node *n = stack.back(); stack.pop_back();
                    // Live Paint and Blend groups build their geometry on first use,
                    // into a cache on the node that is not safe to fill from two threads.
                    if (n->type == NodeType::Text || n->isLivePaint() || n->isLiveBlend()) return true;
                    for (const auto &c : n->children) stack.push_back(c.get());
                }
                return false;
            };
            bool hasText = treeHasText(m_doc->root());
            for (const auto &d : std::as_const(m_doc->symbols)) if (!hasText && treeHasText(d.content.get())) hasText = true;
            for (const auto &d : std::as_const(m_doc->patterns)) if (!hasText && treeHasText(d.content.get())) hasText = true;
            for (const auto &d : std::as_const(m_doc->clips)) if (!hasText && treeHasText(d.content.get())) hasText = true;
            // Warm the persistent ID index before read-only worker access.
            (void)m_doc->find(QString());
            const int maxWorkers = std::min(pendingCount, std::clamp(QThread::idealThreadCount() / 2, 1, 8));
            constexpr qint64 PixelBudget = 64LL * 1024 * 1024;
            QMutex stateMutex;
            QWaitCondition budgetCv;
            qint64 activePixels = 0;
            QString firstError;
            // Declared last: its destructor waits for the workers, which use the state above.
            QThreadPool exportPool;
            exportPool.setMaxThreadCount(maxWorkers);
            if (!hasText) {
                for (int i = 0; i < tasks.size(); ++i) {
                    const RasterTask &task = tasks[i];
                    if (task.alreadyStaged) continue;
                    {
                        QMutexLocker lock(&stateMutex);
                        while (firstError.isEmpty() && activePixels > 0 && activePixels + task.pixels > PixelBudget)
                            budgetCv.wait(&stateMutex);
                        if (!firstError.isEmpty()) break;
                        activePixels += task.pixels;
                    }
                    exportPool.start([&, i] {
                        const RasterTask &t = tasks[i];
                        QString err;
                        try {
                            const QImage img = Exporter::renderOutput(*m_doc, t.area, scale, t.bg, artboardFills, linear, outputSpace, QFileInfo(t.path).suffix().toLower());
                            if (!Exporter::writeEncodable(img, t.path, quality, &err) && err.isEmpty())
                                err = QStringLiteral("Cannot write %1").arg(t.path);
                        } catch (const std::exception &e) {
                            err = QString::fromUtf8(e.what());
                        }
                        QMutexLocker lock(&stateMutex);
                        if (!err.isEmpty() && firstError.isEmpty()) firstError = err;
                        activePixels -= t.pixels;
                        budgetCv.wakeAll();
                    });
                }
                exportPool.waitForDone();
            } else {
                for (int i = 0; i < tasks.size(); ++i) {
                    const RasterTask &task = tasks[i];
                    if (task.alreadyStaged) continue;
                    {
                        QMutexLocker lock(&stateMutex);
                        while (firstError.isEmpty() && activePixels > 0 && activePixels + task.pixels > PixelBudget)
                            budgetCv.wait(&stateMutex);
                        if (!firstError.isEmpty()) break;
                        activePixels += task.pixels;
                    }
                    const bool strips = task.pixels > Exporter::StripPixels;
                    QImage rendered = strips ? Exporter::renderOutput(*m_doc, task.area, scale, task.bg, artboardFills, linear, outputSpace, QFileInfo(task.path).suffix().toLower())
                                             : Exporter::renderArea(*m_doc, task.area, scale, task.bg, artboardFills);
                    exportPool.start([&, i, strips, img = std::move(rendered)]() mutable {
                        const RasterTask &t = tasks[i];
                        QString err;
                        try {
                            if (!strips) img = Exporter::encodable(OmaColor::output(img, linear, outputSpace), QFileInfo(t.path).suffix().toLower());
                            if (!Exporter::writeEncodable(img, t.path, quality, &err) && err.isEmpty())
                                err = QStringLiteral("Cannot write %1").arg(t.path);
                        } catch (const std::exception &e) {
                            err = QString::fromUtf8(e.what());
                        }
                        QMutexLocker lock(&stateMutex);
                        if (!err.isEmpty() && firstError.isEmpty()) firstError = err;
                        activePixels -= t.pixels;
                        budgetCv.wakeAll();
                    });
                }
                exportPool.waitForDone();
            }
            if (!firstError.isEmpty()) { emit error(QStringLiteral("Export failed: %1").arg(firstError)); return {}; }
            for (const RasterTask &task : tasks) {
                if (progress) progress(written.size(), total, QFileInfo(task.finalPath).fileName());
                written << task.path;
            }
        }
    }
    setStatus(written.size() == 1 ? QStringLiteral("Exported %1").arg(QFileInfo(written.first()).fileName()) : QStringLiteral("Exported %1 files to %2").arg(written.size()).arg(QDir(folder).dirName()));
    return written;
}

// ── the queue ───────────────────────────────────────────────────────────

void Backend::saveExportQueue() const {
    QSettings s;
    s.setValue(QStringLiteral("export/queue"), QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(m_queue)).toJson(QJsonDocument::Compact)));
}

void Backend::loadExportQueue() {
    QSettings s;
    const QJsonDocument d = QJsonDocument::fromJson(s.value(QStringLiteral("export/queue")).toString().toUtf8());
    m_queue = d.array().toVariantList();
    for (QVariant &v : m_queue) { QVariantMap m = v.toMap(); if (m.value(QStringLiteral("status")) == QLatin1String("rendering")) m.insert(QStringLiteral("status"), QStringLiteral("queued")); v = m; }
}

namespace {
QVariantList readExportPresets() {
    QSettings s;
    return QJsonDocument::fromJson(s.value(QStringLiteral("export/presets")).toString().toUtf8()).array().toVariantList();
}
void writeExportPresets(const QVariantList &presets) {
    QSettings s;
    s.setValue(QStringLiteral("export/presets"), QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(presets)).toJson(QJsonDocument::Compact)));
}
// What a preset keeps of a job: the settings, not the document it came from.
QVariantMap presetJob(const QVariantMap &job) {
    QVariantMap out = job;
    for (const char *key : {"documentId", "selectionIds", "artboardId", "artboardIndex", "artboardIds", "folder", "status", "message", "output", "resumeStage", "resume", "sourceTitle", "documentTitle"}) out.remove(QLatin1String(key));
    if (out.value(QStringLiteral("target")) == QLatin1String("selection") || out.value(QStringLiteral("target")) == QLatin1String("artboard")) out[QStringLiteral("target")] = QStringLiteral("document");
    return out;
}
}
QVariantList Backend::exportPresets() const { return readExportPresets(); }
bool Backend::saveExportPreset(const QString &nameIn, const QVariantList &jobs) {
    const QString name = nameIn.trimmed();
    if (name.isEmpty() || jobs.isEmpty()) return false;
    QVariantList kept;
    for (const QVariant &j : jobs) { const QVariantMap m = presetJob(j.toMap()); if (!m.value(QStringLiteral("format")).toString().isEmpty()) kept << m; }
    if (kept.isEmpty()) return false;
    QVariantList presets = readExportPresets();
    for (int i = presets.size() - 1; i >= 0; --i) if (presets[i].toMap().value(QStringLiteral("name")) == name) presets.removeAt(i);
    presets << QVariantMap{{QStringLiteral("name"), name}, {QStringLiteral("jobs"), kept}};
    writeExportPresets(presets);
    emit exportPresetsChanged();
    setStatus(QStringLiteral("Saved export preset \"%1\" (%2 job(s))").arg(name).arg(kept.size()));
    return true;
}
int Backend::applyExportPreset(const QString &name) {
    if (exportRunning()) return 0;
    int added = 0;
    for (const QVariant &p : readExportPresets()) {
        if (p.toMap().value(QStringLiteral("name")) != name) continue;
        for (const QVariant &j : p.toMap().value(QStringLiteral("jobs")).toList()) { addExportJob(j.toMap()); ++added; }
    }
    if (added) setStatus(QStringLiteral("Added %1 job(s) from \"%2\"").arg(added).arg(name));
    return added;
}
void Backend::deleteExportPreset(const QString &name) {
    QVariantList presets = readExportPresets();
    for (int i = presets.size() - 1; i >= 0; --i) if (presets[i].toMap().value(QStringLiteral("name")) == name) presets.removeAt(i);
    writeExportPresets(presets);
    emit exportPresetsChanged();
}

void Backend::addExportJob(const QVariantMap &job) {
    if (exportRunning()) return;
    QVariantMap m = defaultExportJob();
    for (auto it = job.cbegin(); it != job.cend(); ++it) m.insert(it.key(), it.value());
    // A resume stage is only ever recorded by pausing the queue; a caller
    // cannot name a folder for the queue to adopt (and later delete).
    m.remove(QStringLiteral("resumeStage")); m.remove(QStringLiteral("resume"));
    m.insert(QStringLiteral("status"), QStringLiteral("queued"));
    m.insert(QStringLiteral("message"), QString());
    m.insert(QStringLiteral("output"), QString());
    if (m.value(QStringLiteral("target")).toString() == QLatin1String("artboard") && !m.contains(QStringLiteral("artboardId"))) {
        const int index = exportArtboardIndex(m);
        m.insert(QStringLiteral("artboardId"), index < 0 ? QString() : m_doc->artboards[index].id);
    }
    m.insert(QStringLiteral("name"), expandExportName(m));
    m.insert(QStringLiteral("documentId"), activeDocumentId());
    m.insert(QStringLiteral("selectionIds"), m_selection);
    m_queue << m;
    saveExportQueue();
    emit exportQueueChanged();
}
bool Backend::isOwnExportStage(const QString &stage, const QString &folder) {
    if (stage.isEmpty()) return false;
    const QFileInfo fi(stage);
    // QTemporaryDir replaces the XXXXXX with six letters or digits.
    static const QRegularExpression name(QStringLiteral("^\\.omavector-export-[A-Za-z0-9]{6}$"));
    if (!fi.isAbsolute() || fi.isSymLink() || !fi.isDir() || !name.match(fi.fileName()).hasMatch()) return false;
    if (fi.ownerId() != ::getuid()) return false;
    if (!folder.isEmpty()) {
        const QString parent = QFileInfo(fi.absolutePath()).canonicalFilePath(), wanted = QFileInfo(folder).canonicalFilePath();
        if (parent.isEmpty() || parent != wanted) return false;
    }
    return true;
}
namespace {
// A paused job's kept stage goes when the job does.
void discardResumeStage(const QVariantMap &job) {
    const QString stage = job.value(QStringLiteral("resumeStage")).toString();
    if (!Backend::isOwnExportStage(stage, job.value(QStringLiteral("folder")).toString())) return;
    QDir(stage).removeRecursively();
}
}
void Backend::removeExportJob(int i) { if (exportRunning()) return; if (i < 0 || i >= m_queue.size()) return; discardResumeStage(m_queue[i].toMap()); m_queue.removeAt(i); saveExportQueue(); emit exportQueueChanged(); }
void Backend::moveExportJob(int i, int delta) { if (exportRunning()) return; const int j = i + delta; if (i < 0 || i >= m_queue.size() || j < 0 || j >= m_queue.size()) return; m_queue.move(i, j); saveExportQueue(); emit exportQueueChanged(); }
void Backend::duplicateExportJob(int i) { if (exportRunning()) return; if (i < 0 || i >= m_queue.size()) return; QVariantMap m = m_queue[i].toMap(); m.insert(QStringLiteral("status"), QStringLiteral("queued")); m.insert(QStringLiteral("message"), QString()); m.insert(QStringLiteral("output"), QString()); m_queue.insert(i + 1, m); saveExportQueue(); emit exportQueueChanged(); }
void Backend::retryExportJob(int i) { if (exportRunning()) return; if (i < 0 || i >= m_queue.size()) return; QVariantMap m = m_queue[i].toMap(); m.insert(QStringLiteral("status"), QStringLiteral("queued")); m.insert(QStringLiteral("message"), QString()); m_queue[i] = m; saveExportQueue(); emit exportQueueChanged(); }
void Backend::clearExportQueue(bool finishedOnly) { if (exportRunning()) return;
    for (const QVariant &v : m_queue) { const QVariantMap job = v.toMap(); const QString st = job.value(QStringLiteral("status")).toString(); if (!finishedOnly || st == QLatin1String("complete") || st == QLatin1String("warning")) discardResumeStage(job); }
    if (!finishedOnly) m_queue.clear();
    else for (int i = m_queue.size() - 1; i >= 0; --i) { const QString st = m_queue[i].toMap().value(QStringLiteral("status")).toString(); if (st == QLatin1String("complete") || st == QLatin1String("warning") || st == QLatin1String("cancelled")) m_queue.removeAt(i); }
    saveExportQueue();
    emit exportQueueChanged();
}

void Backend::revealExport(const QString &path) {
    const QFileInfo fi(path);
    const QString dir = fi.isDir() ? fi.absoluteFilePath() : fi.absolutePath();
    if (!QDesktopServices::openUrl(QUrl::fromLocalFile(dir))) QProcess::startDetached(QStringLiteral("xdg-open"), {dir});
}

// ── autosave and recovery ───────────────────────────────────────────────

QString Backend::recoveryDir() {
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/recovery");
}

bool Backend::autosaveNow() {
    invalidateBackgroundSave();
    if (m_sessionFinished) return true;
    if (!QDir().mkpath(recoveryDir())) return false;
    storeDocumentState();
    bool ok = true;
    for (const auto &session : m_documents) {
        Document *doc = session->doc;
        if (doc != m_doc && !doc->isDirty()) continue;
        if (session->recoveryId.isEmpty()) session->recoveryId = session->id;
        if (doc == m_doc) m_recoveryId = session->recoveryId;
        const QString base = recoveryDir() + QLatin1Char('/') + session->recoveryId;
        QSaveFile f(base + QStringLiteral(".svg"));
        const QByteArray svg = snapshotSvg(doc).toUtf8();
        if (svg.isEmpty()) { ok = false; continue; }
        if (!f.open(QIODevice::WriteOnly) || f.write(svg) != svg.size() || !f.commit()) { ok = false; continue; }
        QJsonObject meta{{"documentId", session->id}, {"revision", QString::number(session->snapshotRevision)}, {QStringLiteral("path"), doc->filePath}, {QStringLiteral("diskFingerprint"), QString::fromLatin1((session->diskAccepted.isEmpty() ? doc->diskFingerprint : session->diskAccepted).toHex())}, {QStringLiteral("title"), doc->filePath.isEmpty() ? session->name : doc->title()},
            {QStringLiteral("savedAt"), QDateTime::currentDateTime().toString(Qt::ISODate)}, {QStringLiteral("pid"), qint64(QCoreApplication::applicationPid())}};
        QSaveFile j(base + QStringLiteral(".json")); const QByteArray json = QJsonDocument(meta).toJson(QJsonDocument::Compact);
        if (!j.open(QIODevice::WriteOnly) || j.write(json) != json.size() || !j.commit()) { ok = false; continue; }
        emit autosaved(base + QStringLiteral(".svg"));
    }
    if (sessionEnabled() && !saveSessionNow()) ok = false;
    return ok;
}

void Backend::dropOwnRecovery() {
    invalidateBackgroundSave();
    if (m_recoveryId.isEmpty()) return;
    QFile::remove(recoveryDir() + QLatin1Char('/') + m_recoveryId + QStringLiteral(".svg"));
    QFile::remove(recoveryDir() + QLatin1Char('/') + m_recoveryId + QStringLiteral(".json"));
    m_recoveryId.clear();
    activeSession().recoveryId.clear();
}

void Backend::scanRecovery() {
    QVariantList out;
    const QDir dir(recoveryDir());
    QSet<QString> seen;
    for (const QFileInfo &entry : dir.entryInfoList({QStringLiteral("*.svg"), QStringLiteral("*.json")}, QDir::Files, QDir::Time)) {
        const QString id = entry.completeBaseName();
        if (seen.contains(id)) continue;
        seen.insert(id);
        const QFileInfo fi(recoverySvgPath(id));
        if (!fi.exists() || !fi.isFile()) continue;
        if ((m_windowManager && m_windowManager->ownsRecovery(id)) || id == m_recoveryId || std::any_of(m_documents.begin(), m_documents.end(), [&](const auto &s) { return s->recoveryId == id; })) continue;
        QJsonObject meta;
        QFile j(dir.filePath(id + QStringLiteral(".json")));
        if (j.open(QIODevice::ReadOnly)) meta = QJsonDocument::fromJson(j.readAll()).object();
        const QString path = meta.value(QStringLiteral("path")).toString();
        QString title = meta.value(QStringLiteral("title")).toString();
        if (title.endsWith(QLatin1Char('*'))) title.chop(1);
        if (title.isEmpty()) title = path.isEmpty() ? QStringLiteral("Untitled") : QFileInfo(path).fileName();
        out << QVariantMap{{QStringLiteral("id"), id}, {QStringLiteral("path"), path}, {QStringLiteral("title"), title},
                           {QStringLiteral("savedAt"), meta.value(QStringLiteral("savedAt")).toString()}, {QStringLiteral("file"), fi.absoluteFilePath()}};
    }
    if (out != m_recovery) { m_recovery = out; emit recoveryChanged(); }
}

bool Backend::recover(const QString &id) {
    if (m_macroRecorder) m_macroRecorder->unsupported(QStringLiteral("Recover Document"));
    if (Scripting::rejectOperation(this, tr("Recover document"))) return false;
    if (!documentOperationAllowed(tr("Recover document"))) return false;
    for (auto *peer : documentPeers()) for (const auto &s : peer->m_documents) if (s->recoveryId == id || (s->doc == peer->m_doc && peer->m_recoveryId == id)) return m_windowManager ? m_windowManager->focusDocument(s->id) : activateDocument(s->id);
    const QString svgPath = recoverySvgPath(id);
    QFile f(svgPath);
    if (!f.open(QIODevice::ReadOnly)) { emit error(QStringLiteral("The recovery file is gone.")); scanRecovery(); return false; }
    QString origPath, baseDir; QByteArray originalFingerprint;
    { QFile j(recoveryDir() + QLatin1Char('/') + id + QStringLiteral(".json")); if (j.open(QIODevice::ReadOnly)) { const auto metadata = QJsonDocument::fromJson(j.readAll()).object(); origPath = metadata.value(QStringLiteral("path")).toString(); baseDir = metadata.value(QStringLiteral("baseDir")).toString(); originalFingerprint = QByteArray::fromHex(metadata.value(QStringLiteral("diskFingerprint")).toString().toLatin1()); } }
    QString err;
    Document incoming;
    if (!incoming.fromSvg(f.readAll(), &err)) { emit error(QStringLiteral("Could not read the recovery file: %1").arg(err)); return false; }
    incoming.filePath = origPath;
    incoming.diskFingerprint = originalFingerprint;
    incoming.assetBaseDir = !baseDir.isEmpty() ? baseDir : origPath.isEmpty() ? QDir::currentPath() : QFileInfo(origPath).absolutePath();
    // A recovered version of a live file remains a separate unsaved document.
    for (auto *peer : documentPeers()) for (const auto &s : peer->m_documents) if (!origPath.isEmpty() && !s->doc->filePath.isEmpty() && QFileInfo(s->doc->filePath).absoluteFilePath() == QFileInfo(origPath).absoluteFilePath()) { origPath.clear(); break; }
    auto *doc = new Document(this); doc->replaceWith(incoming); doc->filePath = origPath; doc->markDirty();
    adoptDocument(doc);
    m_recoveryId = id; activeSession().recoveryId = id;
    setStatus(origPath.isEmpty() ? QStringLiteral("Recovered unsaved work — save it somewhere") : QStringLiteral("Recovered unsaved changes to %1 — Ctrl+S keeps them").arg(QFileInfo(origPath).fileName()));
    emit documentChanged(); emit structureChanged(); emit sceneChanged(); emit historyChanged();
    scanRecovery();
    return true;
}

void Backend::discardRecovery(const QString &id) {
    if (recoverySvgPath(id).isEmpty()) return;
    if (id == m_recoveryId || std::any_of(m_documents.begin(), m_documents.end(), [&](const auto &s) { return s->recoveryId == id; })) return;
    QFile::remove(recoveryDir() + QLatin1Char('/') + id + QStringLiteral(".svg"));
    QFile::remove(recoveryDir() + QLatin1Char('/') + id + QStringLiteral(".json"));
    scanRecovery();
}

void Backend::discardCurrentRecovery() { dropOwnRecovery(); }

// ── Path menu ───────────────────────────────────────────────────────────

void Backend::setBrushWidth(qreal w) { w = std::clamp<qreal>(w, 0.5, 400); if (w == m_brushWidth) return; m_brushWidth = w; savePreference(QStringLiteral("brushWidth"), w); emit viewChanged(); }
void Backend::setEraserWidth(qreal w) { w = std::clamp<qreal>(w, 0.5, 400); if (w == m_eraserWidth) return; m_eraserWidth = w; savePreference(QStringLiteral("eraserWidth"), w); emit viewChanged(); }
void Backend::setCalligraphyWidth(qreal w) { w = std::clamp<qreal>(w, 0.5, 400); if (w == m_calligraphyWidth) return; m_calligraphyWidth = w; savePreference(QStringLiteral("calligraphyWidth"), w); emit viewChanged(); }
void Backend::setCalligraphyAngle(qreal a) { a = std::clamp<qreal>(a, -180, 180); if (a == m_calligraphyAngle) return; m_calligraphyAngle = a; savePreference(QStringLiteral("calligraphyAngle"), a); emit viewChanged(); }
void Backend::setCalligraphyThinness(qreal t) { t = std::clamp<qreal>(t, 0.02, 1); if (t == m_calligraphyThinness) return; m_calligraphyThinness = t; savePreference(QStringLiteral("calligraphyThinness"), t); emit viewChanged(); }
void Backend::setCalligraphyFixation(qreal f) { f = std::clamp<qreal>(f, 0, 1); if (f == m_calligraphyFixation) return; m_calligraphyFixation = f; savePreference(QStringLiteral("calligraphyFixation"), f); emit viewChanged(); }
void Backend::setCalligraphyTilt(bool on) { if (on == m_calligraphyTilt) return; m_calligraphyTilt = on; savePreference(QStringLiteral("calligraphyTilt"), on); emit viewChanged(); }
void Backend::setStrokeStabilisation(qreal s) { s = std::clamp<qreal>(s, 0, 0.95); if (s == m_strokeStabilisation) return; m_strokeStabilisation = s; savePreference(QStringLiteral("strokeStabilisation"), s); emit viewChanged(); }
void Backend::setPressureEnabled(bool on) { if (on == m_pressureEnabled) return; m_pressureEnabled = on; savePreference(QStringLiteral("brushPressure"), on); emit viewChanged(); }
void Backend::setReshapeRadius(qreal r) { r = std::clamp<qreal>(r, 1, 4000); if (r == m_reshapeRadius) return; m_reshapeRadius = r; savePreference(QStringLiteral("reshapeRadius"), r); emit viewChanged(); }
void Backend::setBlobWidth(qreal w) { w = std::clamp<qreal>(w, 0.5, 400); if (w == m_blobWidth) return; m_blobWidth = w; savePreference(QStringLiteral("blobWidth"), w); emit viewChanged(); }
void Backend::setEyedropperMode(const QString &m) { if (m == m_eyedropperMode) return; m_eyedropperMode = m; emit viewChanged(); }
void Backend::setFreeTransformMode(const QString &m) { if (m == m_freeTransformMode) return; m_freeTransformMode = m; emit viewChanged(); }

namespace {
// Open sub-path ends, with handles trimmed where a join or split leaves a loose end.
void dropIn(Anchor &a) { a.in = a.p; }
void dropOut(Anchor &a) { a.out = a.p; }
}

void Backend::joinPaths() {
    CommandScope recording(this, QStringLiteral("joinPaths"), {});
    std::vector<Node *> paths;
    for (Node *n : selectedNodes()) if (n->type == NodeType::Path && n->path.subs.size() == 1 && !n->path.subs.first().closed && n->path.subs.first().anchors.size() >= 2) paths.push_back(n);
    if (paths.size() == 1) {
        forEachSelectedShape([&](Node *n) { if (n == paths[0]) n->path.subs.first().closed = true; }, QStringLiteral("Close Path"));
        return;
    }
    if (paths.size() != 2) { setStatus(QStringLiteral("Join needs one open path to close, or two open paths to connect")); return; }
    Node *a = paths[0], *b = paths[1];
    // Work in document space so paths with different transforms still meet.
    PathData pa = a->path, pb = b->path;
    pa.transform(a->worldTransform()); pb.transform(b->worldTransform());
    SubPath &sa = pa.subs.first(); SubPath &sb = pb.subs.first();
    // Pick the orientation that brings the joined ends closest.
    const QPointF aS = sa.anchors.first().p, aE = sa.anchors.last().p, bS = sb.anchors.first().p, bE = sb.anchors.last().p;
    const qreal dEE = QLineF(aE, bS).length(), dES = QLineF(aE, bE).length(), dSS = QLineF(aS, bS).length(), dSE = QLineF(aS, bE).length();
    const qreal best = std::min({dEE, dES, dSS, dSE});
    if (best == dSS || best == dSE) { pa.reverse(); }
    if (best == dES || best == dSS) { pb.reverse(); }
    SubPath joined = pa.subs.first();
    dropOut(joined.anchors.last());
    SubPath tail = pb.subs.first();
    dropIn(tail.anchors.first());
    // Ends that already touch become one anchor carrying the tail's outgoing handle.
    if (QLineF(joined.anchors.last().p, tail.anchors.first().p).length() < 0.01) { joined.anchors.last().out = tail.anchors.first().out; tail.anchors.removeFirst(); }
    joined.anchors += tail.anchors;
    PathData result; result.subs << joined;
    // Back into a's own space.
    result.transform(a->worldTransform().inverted());
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Join"));
    { NodeProps before = a->props(), after = before; after.path = result; st->push(new SetPropsCommand(m_doc, a->id, before, after, QStringLiteral("Join"))); }
    st->push(new RemoveNodeCommand(m_doc, b->id, QStringLiteral("Join")));
    st->endMacro();
    setSelection({a->id});
}

void Backend::outlineStroke() {
    CommandScope recording(this, QStringLiteral("outlineStroke"), {});
    std::vector<Node *> targets;
    for (Node *n : selectedNodes()) if (n->hasOwnStyle() && n->type != NodeType::Image && n->style.stroke.paint.kind != Paint::None && n->style.stroke.width > 0) targets.push_back(n);
    if (targets.empty()) { setStatus(QStringLiteral("Outline Stroke needs a stroked object")); return; }
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Outline Stroke"));
    QStringList ids;
    for (Node *n : targets) {
        QPainterPath outline = Geometry::variableStrokeOutline(n->paintPath(), n->style.stroke);
        if (n->style.stroke.hasMarkers()) outline = Geometry::boolean(Geometry::BoolOp::Unite, outline, Geometry::markerPaths(n->paintPath(), n->style.stroke));   // the arrowheads bake in too
        auto strokeNode = std::make_unique<Node>(NodeType::Path);
        strokeNode->path = PathData::fromPainterPath(outline);
        strokeNode->style = n->style;
        strokeNode->style.fill = n->style.stroke.paint;
        strokeNode->style.stroke.paint = Paint::none();
        strokeNode->style.extras.clear();
        strokeNode->style.effects.clear();
        strokeNode->style.fillRule = Qt::WindingFill;
        strokeNode->transform = n->transform;
        strokeNode->name = n->displayName() + QStringLiteral(" (stroke)");
        const bool keepFill = n->type != NodeType::Line && n->style.fill.kind != Paint::None;
        Node *parent = n->parent;
        const int index = n->indexInParent();
        if (keepFill) {
            // The fill stays as its own object under the outlined stroke, grouped.
            auto g = std::make_unique<Node>(NodeType::Group);
            g->name = n->displayName();
            auto fillNode = std::make_unique<Node>(NodeType::Path);
            fillNode->path = PathData::fromPainterPath(n->paintPath());
            fillNode->style = n->style; fillNode->style.stroke.paint = Paint::none(); fillNode->style.effects.clear();
            fillNode->transform = n->transform;
            fillNode->name = n->displayName() + QStringLiteral(" (fill)");
            g->appendChild(std::move(fillNode));
            g->appendChild(std::move(strokeNode));
            st->push(new RemoveNodeCommand(m_doc, n->id, QStringLiteral("Outline Stroke")));
            auto *ins = new InsertNodeCommand(m_doc, parent->id, index, std::move(g), QStringLiteral("Outline Stroke"));
            ids << ins->nodeId(); st->push(ins);
        } else {
            st->push(new RemoveNodeCommand(m_doc, n->id, QStringLiteral("Outline Stroke")));
            auto *ins = new InsertNodeCommand(m_doc, parent->id, index, std::move(strokeNode), QStringLiteral("Outline Stroke"));
            ids << ins->nodeId(); st->push(ins);
        }
    }
    st->endMacro();
    setSelection(ids);
}

void Backend::offsetPath(qreal distance, bool roundJoins) {
    std::vector<Node *> targets;
    for (Node *n : selectedNodes()) if (n->hasOwnStyle() && n->type != NodeType::Image) targets.push_back(n);
    if (targets.empty() || std::abs(distance) < 1e-6) return;
    Effect e = Effects::make(QStringLiteral("offset"));
    e.params[QStringLiteral("distance")] = distance;
    e.params[QStringLiteral("round")] = roundJoins ? 1 : 0;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Offset Path"));
    QStringList ids;
    for (Node *n : targets) {
        auto c = std::make_unique<Node>(NodeType::Path);
        c->path = PathData::fromPainterPath(Effects::applyPath(n->paintPath(), e));
        c->style = n->style;
        c->style.effects.clear();
        c->transform = n->transform;
        c->name = n->displayName() + QStringLiteral(" (offset)");
        auto *ins = new InsertNodeCommand(m_doc, n->parent->id, n->indexInParent() + 1, std::move(c), QStringLiteral("Offset Path"));
        ids << ins->nodeId(); st->push(ins);
    }
    st->endMacro();
    setSelection(ids);
}

void Backend::simplifyPath(qreal tolerance) {
    if (Scripting::running(this) && !m_selection.isEmpty()) { Scripting::nativeCall(this, "simplify", {{"tolerance", tolerance}}); return; }
    CommandScope recording(this, QStringLiteral("simplifyPath"), {QVariant::fromValue(tolerance)});
    tolerance = std::max<qreal>(tolerance, 0.05);
    forEachSelectedShape([&](Node *n) {
        if (n->type != NodeType::Path) return;
        PathData out;
        for (const SubPath &sp : n->path.subs) {
            // Flatten the sub-path to a dense polyline, then fit it again with fewer anchors.
            PathData one; one.subs << sp;
            const QPainterPath pp = one.toPainterPath();
            QList<QPointF> pts;
            const qreal len = pp.length();
            if (!std::isfinite(len) || len > 2000000) { setStatus(tr("Path is too long to simplify at this resolution.")); return; }
            const int steps = std::max(8, int(len / 2));
            for (int i = 0; i <= steps; ++i) pts << pp.pointAtPercent(qreal(i) / steps);
            PathData fitted = PathData::fromPolyline(pts, sp.closed, tolerance, true);
            if (!fitted.subs.isEmpty()) { fitted.subs.first().name = sp.name; out.subs << fitted.subs.first(); }
        }
        if (out.anchorCount() >= 2) n->path = out;
    }, QStringLiteral("Simplify"));
}

QString Backend::splitPathAt(const QString &id, const QPointF &docPoint) {
    Node *n = m_doc->find(id);
    if (n && n->hasOwnStyle() && n->type != NodeType::Path && n->type != NodeType::Text && n->type != NodeType::Image && !n->isUse()) { selectIds({id}); convertToPath(); n = m_doc->find(id); }
    if (!n || n->type != NodeType::Path) return {};
    const QPointF local = n->worldTransform().inverted().map(docPoint);
    int sub = -1, idx = -1; qreal t = 0;
    Geometry::nearestOnPath(n->path, local, &sub, &idx, &t);
    if (sub < 0) return {};
    PathData pd = n->path;
    SubPath &sp = pd.subs[sub];
    int cut;
    // Refinement can return a tiny nonzero t even at an exact endpoint.
    // Compare positions too, so an existing anchor is never duplicated.
    if (QLineF(local, sp.anchors[idx].p).length() <= 1e-6 || t <= 1e-6) cut = idx;
    else if (QLineF(local, sp.anchors[(idx+1)%sp.anchors.size()].p).length() <= 1e-6 || t >= 1-1e-6) cut = (idx + 1) % sp.anchors.size();
    else { pd.insertAnchor(sub, idx, t); cut = idx + 1; }
    UndoStack *st = m_doc->undoStack();
    QString newId;
    st->beginMacro(QStringLiteral("Split Path"));
    if (sp.closed) {
        // A closed path opens at the cut: the cut anchor starts and ends it.
        SubPath open; open.name = sp.name;
        const int cnt = sp.anchors.size();
        for (int k = 0; k <= cnt; ++k) open.anchors << sp.anchors[(cut + k) % cnt];
        dropIn(open.anchors.first());
        dropOut(open.anchors.last());
        open.closed = false;
        pd.subs[sub] = open;
        NodeProps before = n->props(), after = before; after.path = pd;
        st->push(new SetPropsCommand(m_doc, n->id, before, after, QStringLiteral("Split Path")));
    } else if (cut > 0 && cut < sp.anchors.size() - 1) {
        SubPath head, tail; head.name = tail.name = sp.name;
        head.anchors = sp.anchors.mid(0, cut + 1);
        tail.anchors = sp.anchors.mid(cut);
        dropOut(head.anchors.last());
        dropIn(tail.anchors.first());
        pd.subs[sub] = head;
        NodeProps before = n->props(), after = before; after.path = pd;
        st->push(new SetPropsCommand(m_doc, n->id, before, after, QStringLiteral("Split Path")));
        auto c = std::make_unique<Node>(NodeType::Path);
        // Both pieces retain the same clipping, brush and document metadata.
        NodeProps tailProps = before; tailProps.id.clear(); tailProps.path.subs = {tail};
        c->setProps(tailProps);
        auto *ins = new InsertNodeCommand(m_doc, n->parent->id, n->indexInParent() + 1, std::move(c), QStringLiteral("Split Path"));
        newId = ins->nodeId();
        st->push(ins);
    }
    st->endMacro();
    if (!newId.isEmpty()) setSelection({n->id, newId}); else setSelection({n->id});
    return newId;
}

namespace {
// A subtracted path comes back as a flat list of sub-paths. Regroup them the
// way a shape reads: each outer loop with the holes that sit inside it.
QList<QPainterPath> piecesOf(const QPainterPath &cut) {
    QList<QPainterPath> subs;
    QPainterPath cur;
    for (int i = 0; i < cut.elementCount(); ++i) {
        const QPainterPath::Element e = cut.elementAt(i);
        if (e.type == QPainterPath::MoveToElement) { if (!cur.isEmpty()) subs << cur; cur = QPainterPath(); cur.moveTo(e.x, e.y); }
        else if (e.type == QPainterPath::LineToElement) cur.lineTo(e.x, e.y);
        else if (e.type == QPainterPath::CurveToElement) { const auto c1 = cut.elementAt(i + 1), c2 = cut.elementAt(i + 2); cur.cubicTo(QPointF(e.x, e.y), QPointF(c1.x, c1.y), QPointF(c2.x, c2.y)); i += 2; }
    }
    if (!cur.isEmpty()) subs << cur;
    for (QPainterPath &sp : subs) sp.closeSubpath();
    QList<int> owner(subs.size(), -1);
    for (int i = 0; i < subs.size(); ++i)
        for (int j = 0; j < subs.size(); ++j) {
            if (i == j) continue;
            if (subs[j].contains(subs[i].pointAtPercent(0)) && std::abs(Geometry::area(subs[j])) > std::abs(Geometry::area(subs[i]))) { owner[i] = j; break; }
        }
    QList<QPainterPath> pieces;
    QMap<int, int> pieceOf;
    for (int i = 0; i < subs.size(); ++i) if (owner[i] < 0) { pieceOf.insert(i, pieces.size()); pieces << subs[i]; }
    for (int i = 0; i < subs.size(); ++i) if (owner[i] >= 0 && pieceOf.contains(owner[i])) pieces[pieceOf[owner[i]]].addPath(subs[i]);
    return pieces;
}
}

QStringList Backend::knifeCut(const QList<QPointF> &polyline) {
    if (polyline.size() < 2) return {};
    QPainterPath blade; blade.moveTo(polyline.first());
    for (int i = 1; i < polyline.size(); ++i) blade.lineTo(polyline[i]);
    QPainterPathStroker stroker; stroker.setWidth(0.05); stroker.setCapStyle(Qt::FlatCap); stroker.setJoinStyle(Qt::MiterJoin);
    const QPainterPath band = stroker.createStroke(blade);
    // The selection if there is one, otherwise every closed shape the blade crosses.
    std::vector<Node *> targets;
    auto closedShape = [](const Node *n) { return n->hasOwnStyle() && n->type != NodeType::Image && n->type != NodeType::Line && n->type != NodeType::Text; };
    if (!m_selection.isEmpty()) { for (Node *n : selectedNodes()) if (closedShape(n)) targets.push_back(n); }
    else { std::vector<Node *> all; m_doc->root()->collect(all); for (Node *n : all) if (closedShape(n) && n->effectivelyVisible() && !n->effectivelyLocked() && n->worldPath().intersects(band)) targets.push_back(n); }
    UndoStack *st = m_doc->undoStack();
    QStringList ids;
    st->beginMacro(QStringLiteral("Knife"));
    for (Node *n : targets) {
        QPainterPath world = n->worldPath();
        world.setFillRule(n->style.fillRule);
        if (!world.intersects(band)) continue;
        const QList<QPainterPath> pieces = piecesOf(world.subtracted(band));
        if (pieces.size() < 2) continue;
        Node *parent = n->parent;
        const int index = n->indexInParent();
        const QTransform inv = n->worldTransform().inverted();
        st->push(new RemoveNodeCommand(m_doc, n->id, QStringLiteral("Knife")));
        int k = 0;
        for (const QPainterPath &piece : pieces) {
            auto c = std::make_unique<Node>(NodeType::Path);
            c->path = PathData::fromPainterPath(inv.map(piece));
            c->style = n->style;
            c->transform = n->transform;
            c->name = n->displayName() + QStringLiteral(" %1").arg(++k);
            auto *ins = new InsertNodeCommand(m_doc, parent->id, index + k - 1, std::move(c), QStringLiteral("Knife"));
            ids << ins->nodeId();
            st->push(ins);
        }
    }
    st->endMacro();
    if (!ids.isEmpty()) setSelection(ids);
    return ids;
}

// The eraser takes the swept nib out of whatever it crosses: what is left of a
// shape stays one object where it can, splits where the stroke went right
// through, and goes altogether when nothing is left. Strokes and text are left
// alone — there is nothing to subtract from an outline the renderer generates.
QStringList Backend::erase(const QList<QPointF> &polyline, qreal width, const QList<qreal> &pressures) {
    if (polyline.size() < 2) return {};
    width = std::clamp<qreal>(width, 0.5, 400);
    const QPainterPath nib = nibShape(polyline, width, m_pressureEnabled ? pressures : QList<qreal>());
    if (nib.isEmpty()) return {};
    auto erasable = [](const Node *n) { return n->hasOwnStyle() && n->type != NodeType::Image && n->type != NodeType::Line && n->type != NodeType::Text; };
    std::vector<Node *> targets;
    if (!m_selection.isEmpty()) { for (Node *n : selectedNodes()) if (erasable(n)) targets.push_back(n); }
    else { std::vector<Node *> all; m_doc->root()->collect(all); for (Node *n : all) if (erasable(n) && n->effectivelyVisible() && !n->effectivelyLocked() && n->worldPath().intersects(nib)) targets.push_back(n); }
    UndoStack *st = m_doc->undoStack();
    QStringList ids;
    bool changed = false;
    st->beginMacro(tr("Erase"));
    for (Node *n : targets) {
        QPainterPath world = n->worldPath();
        world.setFillRule(n->style.fillRule);
        if (!world.intersects(nib)) continue;
        const QList<QPainterPath> pieces = piecesOf(world.subtracted(nib));
        const QTransform inv = n->worldTransform().inverted();
        changed = true;
        if (pieces.isEmpty()) { st->push(new RemoveNodeCommand(m_doc, n->id, tr("Erase"))); continue; }
        if (pieces.size() == 1) {
            // Still one shape: keep the object, its style and its place. A
            // rectangle or ellipse becomes a path, since what is left of it is
            // no longer describable by its own parameters.
            NodeProps before = n->props(), after = before;
            after.path = PathData::fromPainterPath(inv.map(pieces.first()));
            after.type = NodeType::Path;
            if (after.name.isEmpty()) after.name = nodeTypeName(n->type);
            st->push(new SetPropsCommand(m_doc, n->id, before, after, tr("Erase")));
            ids << n->id;
            continue;
        }
        Node *parent = n->parent;
        const int index = n->indexInParent();
        st->push(new RemoveNodeCommand(m_doc, n->id, tr("Erase")));
        int k = 0;
        for (const QPainterPath &piece : pieces) {
            auto c = std::make_unique<Node>(NodeType::Path);
            c->path = PathData::fromPainterPath(inv.map(piece));
            c->style = n->style;
            c->transform = n->transform;
            c->name = n->displayName() + QStringLiteral(" %1").arg(++k);
            auto *ins = new InsertNodeCommand(m_doc, parent->id, index + k - 1, std::move(c), tr("Erase"));
            ids << ins->nodeId();
            st->push(ins);
        }
    }
    st->endMacro();
    if (!changed) return {};
    if (!m_selection.isEmpty() && !ids.isEmpty()) setSelection(ids);
    return ids;
}

// ── blob brush ──────────────────────────────────────────────────────────

QColor Backend::blobColor() const {
    if (m_default.stroke.paint.kind != Paint::None) return m_default.stroke.paint.representative();
    if (m_default.fill.kind != Paint::None) return m_default.fill.representative();
    return QColor(0x0B, 0x0E, 0x13);
}

QString Backend::blobStroke(const QList<QPointF> &polyline, qreal zoom, const QList<qreal> &pressures) {
    if (polyline.size() < 2) return {};
    zoom = std::max<qreal>(zoom, 1e-3);
    // Ink follows the paintbrush's rule: the stroke colour when there is
    // one, else the fill, else black. The result is a filled shape.
    Paint ink = m_default.stroke.paint.kind != Paint::None ? m_default.stroke.paint : m_default.fill;
    if (ink.kind == Paint::None) ink = Paint::solid(QColor(0x0B, 0x0E, 0x13));
    const PathData centre = PathData::fromPolyline(polyline, false, std::max<qreal>(0.5, 1.5 / zoom), true);
    QPainterPath shape;
    bool varying = m_pressureEnabled && pressures.size() == polyline.size();
    if (varying) { varying = false; for (qreal p : pressures) if (p < 0.999) { varying = true; break; } }
    if (varying && centre.anchorCount() >= 2) {
        // A stylus stroke: the nib's width follows the pressure along the raw drag.
        shape = nibShape(polyline, m_blobWidth, pressures);
    } else if (centre.anchorCount() < 2) {
        // A dab: the nib where it landed.
        shape.addEllipse(polyline.first(), m_blobWidth / 2, m_blobWidth / 2);
    } else {
        QPainterPathStroker stroker; stroker.setWidth(m_blobWidth); stroker.setCapStyle(Qt::RoundCap); stroker.setJoinStyle(Qt::RoundJoin);
        shape = Geometry::simplified(stroker.createStroke(centre.toPainterPath()));
    }
    if (shape.isEmpty()) return {};
    const QPainterPath nib = shape;
    // What it merges with: a shape already wearing this fill and no stroke,
    // visible, unlocked, and touched by the nib. Text, images, lines and
    // compounds keep to themselves.
    std::vector<Node *> all; m_doc->root()->collect(all);
    std::vector<Node *> merged;
    for (Node *n : all) {
        if (!n->isShape() || n->type == NodeType::Use || n->type == NodeType::Image || n->type == NodeType::Line || n->type == NodeType::Text) continue;
        if (!(n->style.fill == ink) || n->style.stroke.paint.kind != Paint::None || n->brush.isValid()) continue;
        if (!n->effectivelyVisible() || n->effectivelyLocked()) continue;
        QPainterPath world = n->worldPath(); world.setFillRule(n->style.fillRule);
        if (!world.intersects(nib)) continue;
        shape = Geometry::boolean(Geometry::BoolOp::Unite, world, shape);
        merged.push_back(n);
    }
    if (merged.empty()) {
        auto n = std::make_unique<Node>(NodeType::Path);
        n->style = m_default;
        n->style.fill = ink;
        n->style.stroke.paint = Paint::none();
        n->path = PathData::fromPainterPath(shape);
        if (n->path.anchorCount() < 3) return {};
        n->name = QStringLiteral("Blob Stroke");
        return addShape(std::move(n), QStringLiteral("Blob Brush"));
    }
    // The united shape lives on in the topmost of what it touched, which
    // keeps that object's id, style and place in the stack; the rest go.
    Node *host = merged.back();
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(tr("Blob Brush"));
    NodeProps before = host->props(), after = before;
    after.path = PathData::fromPainterPath(host->worldTransform().inverted().map(shape));
    after.type = NodeType::Path;
    if (after.name.isEmpty()) after.name = nodeTypeName(host->type);
    st->push(new SetPropsCommand(m_doc, host->id, before, after, tr("Blob Brush")));
    const QString id = host->id;
    for (size_t i = 0; i + 1 < merged.size(); ++i) st->push(new RemoveNodeCommand(m_doc, merged[i]->id, tr("Blob Brush")));
    st->endMacro();
    setSelection({id});
    return id;
}

// ── smooth tool ─────────────────────────────────────────────────────────

namespace {
bool sameAnchors(const QList<Anchor> &a, const QList<Anchor> &b) {
    if (a.size() != b.size()) return false;
    for (int i = 0; i < a.size(); ++i) if (a[i].p != b[i].p || a[i].in != b[i].in || a[i].out != b[i].out || a[i].type != b[i].type) return false;
    return true;
}
qreal distanceToPolyline(const QPointF &p, const QList<QPointF> &poly) {
    if (poly.isEmpty()) return std::numeric_limits<qreal>::infinity();
    qreal best = QLineF(p, poly.first()).length();
    for (int i = 1; i < poly.size(); ++i) {
        const QPointF a = poly[i - 1], b = poly[i], ab = b - a;
        const qreal len2 = QPointF::dotProduct(ab, ab);
        const qreal t = len2 <= 0 ? 0 : std::clamp<qreal>(QPointF::dotProduct(p - a, ab) / len2, 0, 1);
        best = std::min(best, QLineF(p, a + ab * t).length());
    }
    return best;
}
// The cubic leaving anchor i of a sub-path, sampled finely enough to refit.
void sampleSegment(const SubPath &sp, int i, QList<QPointF> &out) {
    const int n = sp.anchors.size();
    const Anchor &a = sp.anchors[i], &b = sp.anchors[(i + 1) % n];
    const QPointF c[4] = {a.p, a.out, b.in, b.p};
    const qreal approx = QLineF(c[0], c[1]).length() + QLineF(c[1], c[2]).length() + QLineF(c[2], c[3]).length();
    const int steps = std::clamp(int(approx / 2), 4, 400);
    for (int k = 1; k <= steps; ++k) out << PathData::cubicAt(c, qreal(k) / steps);
}
// Takes the wobble out of a sampled curve before it is refitted: a
// triangular blur over `tolerance` worth of samples (they sit ~2 units
// apart), the ends of an open run pinned, a closed loop wrapping round.
void relaxSamples(QList<QPointF> &pts, qreal tolerance, bool closed) {
    const int n = pts.size();
    const int w = std::clamp(int(std::lround(tolerance)), 1, std::max(1, n / 4));
    if (n < 3) return;
    for (int pass = 0; pass < 2; ++pass) {
        QList<QPointF> out = pts;
        for (int i = 0; i < n; ++i) {
            if (!closed && (i == 0 || i == n - 1)) continue;
            QPointF sum; int count = 0;
            for (int k = -w; k <= w; ++k) {
                int j = i + k;
                if (closed) j = (j % n + n) % n; else j = std::clamp(j, 0, n - 1);
                sum += pts[j]; ++count;
            }
            out[i] = sum / count;
        }
        pts = out;
    }
}
// Refits anchors s..e (inclusive) of an open run: the ends stay put and keep
// their outer handles; what lies between is a fresh smooth fit.
bool refitRun(SubPath &sp, int s, int e, qreal tolerance) {
    if (e <= s) return false;
    QList<QPointF> pts; pts << sp.anchors[s].p;
    for (int i = s; i < e; ++i) sampleSegment(sp, i, pts);
    relaxSamples(pts, tolerance, false);
    const PathData fitted = PathData::fromPolyline(pts, false, tolerance, true);
    if (fitted.subs.isEmpty() || fitted.subs.first().anchors.size() < 2) return false;
    QList<Anchor> f = fitted.subs.first().anchors;
    Anchor first = sp.anchors[s], last = sp.anchors[e];
    first.out = f.first().out; if (first.type == Anchor::Corner && first.hasIn()) first.type = Anchor::Smooth;
    last.in = f.last().in;     if (last.type == Anchor::Corner && last.hasOut()) last.type = Anchor::Smooth;
    QList<Anchor> next = sp.anchors.mid(0, s);
    next << first;
    for (int i = 1; i + 1 < f.size(); ++i) next << f[i];
    next << last;
    next << sp.anchors.mid(e + 1);
    const bool changed = !sameAnchors(next, sp.anchors);
    sp.anchors = next;
    return changed;
}
}

int Backend::smoothSelection(const QList<QPointF> &polyline, qreal radius, qreal tolerance) {
    if (polyline.isEmpty()) return 0;
    tolerance = std::max<qreal>(tolerance, 0.05);
    int changedPaths = 0;
    forEachSelectedShape([&](Node *n) {
        if (n->type != NodeType::Path && n->type != NodeType::Rect && n->type != NodeType::Ellipse) return;
        const QTransform inv = n->worldTransform().inverted();
        QList<QPointF> local; for (const QPointF &p : polyline) local << inv.map(p);
        const qreal r = radius * std::sqrt(std::abs(inv.determinant()));
        const qreal tol = tolerance * std::sqrt(std::abs(inv.determinant()));
        PathData pd = n->type == NodeType::Path ? n->path : PathData::fromPainterPath(inv.map(n->worldPath()));
        bool changed = false;
        for (SubPath &sp : pd.subs) {
            const int cnt = sp.anchors.size();
            if (cnt < 3) continue;
            QList<int> hit;
            for (int i = 0; i < cnt; ++i) if (distanceToPolyline(sp.anchors[i].p, local) <= r) hit << i;
            if (hit.isEmpty()) continue;
            if (hit.size() >= cnt - (sp.closed ? 0 : 2)) {
                // The whole thing: refit it as one curve.
                QList<QPointF> pts; pts << sp.anchors.first().p;
                for (int i = 0; i < (sp.closed ? cnt : cnt - 1); ++i) sampleSegment(sp, i, pts);
                if (sp.closed) pts.removeLast();   // the loop's first point again
                relaxSamples(pts, tol, sp.closed);
                const PathData fitted = PathData::fromPolyline(pts, sp.closed, tol, true);
                if (fitted.subs.isEmpty() || fitted.subs.first().anchors.size() < 2) continue;
                SubPath next = fitted.subs.first(); next.closed = sp.closed;
                if (!sameAnchors(next.anchors, sp.anchors)) { sp = next; changed = true; }
                continue;
            }
            // Runs of touched anchors, spliced from the back so indices hold.
            QList<QPair<int, int>> runs;
            for (int k = 0; k < hit.size(); ++k) {
                if (!runs.isEmpty() && runs.last().second == hit[k] - 1) runs.last().second = hit[k];
                else runs << qMakePair(hit[k], hit[k]);
            }
            for (int k = runs.size() - 1; k >= 0; --k) {
                const int s = std::max(runs[k].first - 1, 0), e = std::min(runs[k].second + 1, int(sp.anchors.size()) - 1);
                if (refitRun(sp, s, e, tol)) changed = true;
            }
        }
        if (!changed) return;
        n->path = pd;
        if (n->type != NodeType::Path) { n->type = NodeType::Path; if (n->name.isEmpty()) n->name = QStringLiteral("Path"); }
        ++changedPaths;
    }, tr("Smooth"));
    return changedPaths;
}

// ── eyedropper ──────────────────────────────────────────────────────────

namespace {
Node *leafAt(Backend *b, const QPointF &docPoint, qreal tol) {
    const QString id = b->hitTest(docPoint, tol);
    if (id.isEmpty()) return nullptr;
    Node *top = b->document()->find(id);
    if (!top) return nullptr;
    if (top->hasOwnStyle()) return top;
    std::vector<Node *> all; top->collect(all);
    for (auto it = all.rbegin(); it != all.rend(); ++it) if ((*it)->hasOwnStyle() && Geometry::hitTest(*it, docPoint, tol)) return *it;
    return nullptr;
}
void copyLook(const Node *from, Node *to, const QString &mode) {
    if (mode == QLatin1String("fill")) { if (to->type != NodeType::Line) to->style.fill = from->style.fill; return; }
    if (mode == QLatin1String("stroke")) { to->style.stroke = from->style.stroke; return; }
    if (mode == QLatin1String("text")) {
        if (from->type != NodeType::Text || to->type != NodeType::Text) return;
        TextData t = from->text;
        if (t.paragraphStyleBindings.isEmpty()) t.text = to->text.text;
        else t.replaceText(to->text.text); // Preserve sampled identity through UTF-16/paragraph remapping.
        t.pos = to->text.pos; t.box = to->text.box; t.kind = to->text.kind; t.pathRef = to->text.pathRef; t.startOffset = to->text.startOffset;
        to->text = t;
        to->style.fill = from->style.fill;
        return;
    }
    // appearance: the whole style, and the text formatting when both are text
    const bool lineTarget = to->type == NodeType::Line;
    const Paint keepFill = to->style.fill;
    to->style = from->style;
    if (lineTarget) to->style.fill = keepFill;
    if (from->type == NodeType::Text && to->type == NodeType::Text) copyLook(from, to, QStringLiteral("text"));
}
}

bool Backend::sampleAppearance(const QPointF &docPoint, const QString &modeIn) {
    const QString mode = modeIn.isEmpty() ? m_eyedropperMode : modeIn;
    Node *src = leafAt(this, docPoint, 3.0);
    if (!src) { setStatus(QStringLiteral("Nothing to sample there")); return false; }
    if (m_selection.isEmpty()) {
        if (mode == QLatin1String("fill")) m_default.fill = src->style.fill;
        else if (mode == QLatin1String("stroke")) m_default.stroke = src->style.stroke;
        else m_default = src->style;
        setStatus(QStringLiteral("Sampled %1 — new shapes take it").arg(src->displayName()));
        emit appearanceChanged();
        return true;
    }
    int targets = 0;
    if (!forEachSelectedShape([&](Node *n) { if (n != src) { copyLook(src, n, mode); ++targets; } }, QStringLiteral("Eyedropper"),
        src->type == NodeType::Text && src->text.usesReferencePointLayout())) return false;
    if (!targets) { setStatus(tr("%1 is the selection itself: nothing else to give its appearance to").arg(src->displayName())); return false; }
    setStatus(QStringLiteral("Sampled %1").arg(src->displayName()));
    return true;
}

bool Backend::applyAppearanceTo(const QPointF &docPoint, const QString &modeIn) {
    const QString mode = modeIn.isEmpty() ? m_eyedropperMode : modeIn;
    Node *dst = leafAt(this, docPoint, 3.0);
    const Node *src = firstSelectedShape();
    if (!dst || !src || dst == src) return false;
    NodeProps before = dst->props(), after = before;
    Node tmp; tmp.setProps(before); copyLook(src, &tmp, mode); after = tmp.props();
    if (after.type == NodeType::Text) retainReferencePointLayout(before.text, after.text);
    if (after.type == NodeType::Text && !allowTextCandidate(after.text)) return false;
    if (before != after) m_doc->undoStack()->push(new SetPropsCommand(m_doc, dst->id, before, after, QStringLiteral("Eyedropper")));
    return true;
}

// ── images, rasterise, preferences ──────────────────────────────────────

std::unique_ptr<Node> Backend::rasterizedNode(const Node *n, qreal scale, const QColor &background, QString *failure) const {
    auto fail = [&](const QString &why) -> std::unique_ptr<Node> { if (failure) *failure = why; return nullptr; };
    QRectF world = n->worldTransform().mapRect(SceneRenderer::visualLocalBounds(n)).adjusted(-1, -1, 1, 1);
    if (!world.isValid() || world.isEmpty() || !allFinite({world.x(), world.y(), world.width(), world.height()})) return nullptr;
    if (!std::isfinite(scale)) return fail(tr("The rasterise resolution is not a number."));
    scale = std::clamp<qreal>(scale, 0.05, 16);
    // The same budget as a raster export: at 16 bytes a pixel in the paint
    // format, anything larger is gigabytes for one object.
    const qreal pw = std::ceil(world.width() * scale) + 1, ph = std::ceil(world.height() * scale) + 1;
    if (!std::isfinite(pw) || !std::isfinite(ph) || pw > 32768 || ph > 32768 || pw * ph > 64.0 * 1024 * 1024)
        return fail(tr("“%1” would rasterise to more than 64 megapixels or 32768 pixels per side at %2×. Lower the resolution.").arg(n->displayName(), formatNumber(scale, 2)));
    const QRect pixels = QTransform::fromScale(scale, scale).mapRect(world).toAlignedRect();
    world = QRectF(pixels.x() / scale, pixels.y() / scale, pixels.width() / scale, pixels.height() / scale);
    QImage img(pixels.size(), OmaColor::PaintFormat);
    if (img.isNull()) return fail(tr("Not enough memory to rasterise “%1”.").arg(n->displayName()));
    img.fill(OmaColor::linearColor(background, m_doc->colorProfile));
    {
        Node holder(NodeType::Group);
        holder.owner = m_doc;
        holder.appendChild(n->clone());
        holder.child(0)->transform = n->worldTransform();
        QPainter p(&img);
        RenderOptions opt;
        opt.view = QTransform::fromScale(scale, scale);
        opt.view.translate(-world.x(), -world.y());
        opt.drawArtboards = false;
        opt.checkerboard = false;
        opt.rootOverride = &holder;
        opt.baseDir = m_doc->resourceBaseDir();
        SceneRenderer::render(p, *m_doc, opt);
    }
    img = img.convertToFormat(QImage::Format_RGBA64);
    if (img.isNull()) return fail(tr("Not enough memory to rasterise “%1”.").arg(n->displayName()));
    img.setColorSpace(OmaColor::iccSpace(OmaColor::linearSpace(m_doc->colorProfile)));
    QByteArray png; bool encoded = false; { QBuffer b(&png); encoded = b.open(QIODevice::WriteOnly) && img.save(&b, "PNG"); }
    if (!encoded || png.isEmpty()) return fail(tr("“%1” could not be encoded as an image.").arg(n->displayName()));
    auto im = std::make_unique<Node>(NodeType::Image);
    im->name = n->displayName() + QStringLiteral(" (rasterised)");
    im->href = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
    const QTransform parentInv = n->parent ? n->parent->worldTransform().inverted() : QTransform();
    im->rect = world;
    im->transform = parentInv;
    im->style.fill = Paint::none(); im->style.stroke.paint = Paint::none();
    return im;
}

void Backend::rasterizeSelection(qreal scale, bool transparent) {
    std::vector<Node *> targets;
    for (Node *n : selectedNodes()) if (n->type != NodeType::Unknown) targets.push_back(n);
    if (targets.empty()) return;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Rasterize"));
    QStringList ids;
    QString failure;
    for (Node *n : targets) {
        auto im = rasterizedNode(n, scale, transparent ? QColor(0, 0, 0, 0) : QColor(Qt::white), &failure);
        if (!im) continue;
        Node *parent = n->parent; const int index = n->indexInParent();
        st->push(new RemoveNodeCommand(m_doc, n->id, QStringLiteral("Rasterize")));
        auto *ins = new InsertNodeCommand(m_doc, parent->id, index, std::move(im), QStringLiteral("Rasterize"));
        ids << ins->nodeId(); st->push(ins);
    }
    st->endMacro();
    if (ids.isEmpty()) { if (!failure.isEmpty()) setStatus(failure); return; }
    setSelection(ids);
    setStatus(failure.isEmpty() ? QStringLiteral("Rasterised at %1× — %2 px per unit").arg(formatNumber(scale, 2), formatNumber(scale, 2)) : failure);
}

QString Backend::placeImage(const QUrl &url, bool embed) {
    const QString path = url.isLocalFile() ? url.toLocalFile() : url.toString();
    QImageReader reader(path);
    reader.setAutoTransform(true);
    const QSize size = reader.size();
    if (!size.isValid()) { emit error(QStringLiteral("Cannot read %1 as an image").arg(QFileInfo(path).fileName())); return {}; }
    auto n = std::make_unique<Node>(NodeType::Image);
    n->name = QFileInfo(path).fileName();
    n->style.fill = Paint::none(); n->style.stroke.paint = Paint::none();
    if (embed) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) { emit error(f.errorString()); return {}; }
        const QString suffix = QFileInfo(path).suffix().toLower();
        const QString mime = suffix == QLatin1String("jpg") || suffix == QLatin1String("jpeg") ? QStringLiteral("image/jpeg") : suffix == QLatin1String("webp") ? QStringLiteral("image/webp") : suffix == QLatin1String("gif") ? QStringLiteral("image/gif") : suffix == QLatin1String("svg") ? QStringLiteral("image/svg+xml") : QStringLiteral("image/png");
        n->href = QStringLiteral("data:%1;base64,").arg(mime) + QString::fromLatin1(f.readAll().toBase64());
    } else {
        if (m_doc->assetBaseDir.isEmpty()) m_doc->assetBaseDir = m_doc->resourceBaseDir();
        n->href = QString::fromLatin1(QUrl::toPercentEncoding(QDir(m_doc->resourceBaseDir()).relativeFilePath(QFileInfo(path).absoluteFilePath()), "/"));
    }
    // Natural size, fitted inside the active artboard and centred on it.
    const int ai = m_doc->activeLayer() ? 0 : 0;
    QRectF board = m_doc->artboards.isEmpty() ? QRectF(0, 0, size.width(), size.height()) : m_doc->artboards[std::min(ai, int(m_doc->artboards.size()) - 1)].rect;
    if (!m_selection.isEmpty()) { const QRectF sb = selectionBounds(); const int at = m_doc->artboardAt(sb.center()); if (at >= 0) board = m_doc->artboards[at].rect; }
    qreal w = size.width(), h = size.height();
    const qreal fit = std::min({1.0, (board.width() * 0.9) / w, (board.height() * 0.9) / h});
    w *= fit; h *= fit;
    n->rect = QRectF(board.center().x() - w / 2, board.center().y() - h / 2, w, h);
    const QString id = addShape(std::move(n), QStringLiteral("Place Image"));
    scanExternalFiles(true);
    setStatus(QStringLiteral("Placed %1 (%2 × %3%4)").arg(QFileInfo(path).fileName()).arg(size.width()).arg(size.height()).arg(embed ? QStringLiteral(", embedded") : QStringLiteral(", linked")));
    return id;
}

QString Backend::placeImageData(const QImage &image, const QString &name, const QString &label) {
    if (image.isNull()) { emit error(QStringLiteral("No image to place")); return {}; }
    auto n = std::make_unique<Node>(NodeType::Image);
    n->name = name;
    n->style.fill = Paint::none(); n->style.stroke.paint = Paint::none();
    QByteArray png; { QBuffer buf(&png); buf.open(QIODevice::WriteOnly); image.save(&buf, "PNG"); }
    n->href = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
    QRectF board = m_doc->artboards.isEmpty() ? QRectF(0, 0, image.width(), image.height()) : m_doc->artboards.first().rect;
    if (!m_selection.isEmpty()) { const QRectF sb = selectionBounds(); const int at = m_doc->artboardAt(sb.center()); if (at >= 0) board = m_doc->artboards[at].rect; }
    qreal w = image.width(), h = image.height();
    const qreal fit = std::min({1.0, (board.width() * 0.9) / w, (board.height() * 0.9) / h});
    w *= fit; h *= fit;
    n->rect = QRectF(board.center().x() - w / 2, board.center().y() - h / 2, w, h);
    const QString id = addShape(std::move(n), label);
    setStatus(QStringLiteral("Placed %1 (%2 × %3, embedded)").arg(name).arg(image.width()).arg(image.height()));
    return id;
}

void Backend::loadPreferences() {
    QSettings s;
    s.beginGroup(QStringLiteral("prefs"));
    m_autosaveMinutes = std::clamp(s.value(QStringLiteral("autosaveMinutes"), 1).toInt(), 1, 60);
    m_embedImages = s.value(QStringLiteral("embedImages"), true).toBool();
    m_printProfile = s.value(QStringLiteral("printProfile")).toString(); PrintColor::setProfilePath(m_printProfile);
    PrintColor::setRenderingIntent(s.value(QStringLiteral("printIntent"), 1).toInt());
    m_nudgeStep = std::clamp(s.value(QStringLiteral("nudgeStep"), 1.0).toDouble(), 0.1, 100.0);
    m_magicTolerance = std::clamp(s.value(QStringLiteral("magicTolerance"), 40).toInt(), 0, 255);
    m_renderEngine = SceneRenderer::engineName(SceneRenderer::engineFromName(s.value(QStringLiteral("renderEngine"), SceneRenderer::engineName(SceneRenderer::defaultEngine())).toString()));
    m_gridSize = std::clamp(s.value(QStringLiteral("gridSize"), 10.0).toDouble(), 1.0, 1000.0);
    { const QString k = s.value(QStringLiteral("gridKind"), QStringLiteral("rect")).toString(); m_gridKind = k == QLatin1String("iso") || k == QLatin1String("polar") ? k : QStringLiteral("rect"); }
    m_gridAngle = std::clamp(s.value(QStringLiteral("gridAngle"), 30.0).toDouble(), 5.0, 85.0);
    m_gridDivisions = std::clamp(s.value(QStringLiteral("gridDivisions"), 12).toInt(), 2, 90);
    m_smartGuides = s.value(QStringLiteral("smartGuides"), true).toBool();
    m_pencilSmoothing = std::clamp(s.value(QStringLiteral("pencilSmoothing"), 2.0).toDouble(), 0.0, 20.0);
    m_brushWidth = std::clamp(s.value(QStringLiteral("brushWidth"), 12.0).toDouble(), 0.5, 400.0);
    m_eraserWidth = std::clamp(s.value(QStringLiteral("eraserWidth"), 24.0).toDouble(), 0.5, 400.0);
    m_blobWidth = std::clamp(s.value(QStringLiteral("blobWidth"), 20.0).toDouble(), 0.5, 400.0);
    m_reshapeRadius = std::clamp(s.value(QStringLiteral("reshapeRadius"), 80.0).toDouble(), 1.0, 4000.0);
    m_pressureEnabled = s.value(QStringLiteral("brushPressure"), true).toBool();
    m_showBleed = s.value(QStringLiteral("showBleed"), true).toBool();
    m_calligraphyTilt = s.value(QStringLiteral("calligraphyTilt"), true).toBool();
    m_strokeStabilisation = std::clamp(s.value(QStringLiteral("strokeStabilisation"), 0.0).toDouble(), 0.0, 0.95);
    m_calligraphyWidth = std::clamp(s.value(QStringLiteral("calligraphyWidth"), 16.0).toDouble(), 0.5, 400.0);
    m_calligraphyAngle = std::clamp(s.value(QStringLiteral("calligraphyAngle"), 30.0).toDouble(), -180.0, 180.0);
    m_calligraphyThinness = std::clamp(s.value(QStringLiteral("calligraphyThinness"), 0.15).toDouble(), 0.02, 1.0);
    m_calligraphyFixation = std::clamp(s.value(QStringLiteral("calligraphyFixation"), 1.0).toDouble(), 0.0, 1.0);
}
void Backend::savePreference(const QString &key, const QVariant &value) { QSettings s; s.setValue(QStringLiteral("prefs/") + key, value); }
void Backend::setAutosaveMinutes(int m) {
    m = std::clamp(m, 1, 60);
    if (m == m_autosaveMinutes) return;
    m_autosaveMinutes = m;
    savePreference(QStringLiteral("autosaveMinutes"), m);
    if (m_autosaveTimer && !qEnvironmentVariableIsSet("OMAVECTOR_AUTOSAVE_MS")) m_autosaveTimer->setInterval(m * 60000);
    emit prefsChanged();
}
void Backend::setEmbedImages(bool e) { if (e == m_embedImages) return; m_embedImages = e; savePreference(QStringLiteral("embedImages"), e); emit prefsChanged(); }
void Backend::setMagicTolerance(int t) { t = std::clamp(t, 0, 255); if (t == m_magicTolerance) return; m_magicTolerance = t; savePreference(QStringLiteral("magicTolerance"), t); emit prefsChanged(); }
bool Backend::hasSkia() const { return SceneRenderer::hasSkia(); }
void Backend::setRenderEngine(const QString &e) {
    const QString name = SceneRenderer::engineName(SceneRenderer::engineFromName(e));
    if (name == m_renderEngine) return;
    m_renderEngine = name;
    savePreference(QStringLiteral("renderEngine"), name);
    emit prefsChanged(); emit sceneChanged();
}
void Backend::setNudgeStep(qreal st) { st = std::clamp<qreal>(st, 0.1, 100); if (st == m_nudgeStep) return; m_nudgeStep = st; savePreference(QStringLiteral("nudgeStep"), st); emit prefsChanged(); }
void Backend::resetPreferences() {
    { QSettings s; s.remove(QStringLiteral("prefs")); }
    loadPreferences();
    if (m_autosaveTimer && !qEnvironmentVariableIsSet("OMAVECTOR_AUTOSAVE_MS")) m_autosaveTimer->setInterval(m_autosaveMinutes * 60000);
    emit prefsChanged(); emit viewChanged();
}

// ── paragraph and threads ───────────────────────────────────────────────

namespace {
const TextData *headText(const Backend *b, const Node *n) { return n ? &b->textHead(const_cast<Node *>(n))->text : nullptr; }
QVariantMap paragraphValues(const TextParagraphStyle &style) {
    return {{QStringLiteral("align"), style.align}, {QStringLiteral("indentLeft"), style.indentLeft},
        {QStringLiteral("indentRight"), style.indentRight}, {QStringLiteral("indentFirst"), style.indentFirst},
        {QStringLiteral("spaceBefore"), style.spaceBefore}, {QStringLiteral("spaceAfter"), style.spaceAfter},
        {QStringLiteral("autoLeadingPercent"), style.autoLeadingPercent}, {QStringLiteral("leadingType"), style.leadingType}};
}
}
QVariantMap Backend::paragraphFormat(int index) const {
    const TextData *t = headText(this, firstSelectedText());
    return paragraphValues(t ? t->paragraphStyleAt(index) : TextParagraphStyle());
}
QVariantMap Backend::selectionParagraphFormat() const {
    const TextData *t = headText(this, firstSelectedText());
    const int start = t && (m_paragraphEditContext) ? std::clamp(m_editRangeStart, 0, int(t->text.size())) : 0;
    auto result = paragraphFormat(start); QStringList mixed;
    if (t) {
        const int end = m_paragraphEditContext ? std::min(int(t->text.size()), start + m_editRangeLength) : int(t->text.size());
        for (int index : t->segmentStarts()) {
            if (index <= start || index >= end) continue;
            const auto current = paragraphValues(t->paragraphStyleAt(index));
            for (auto it = current.cbegin(); it != current.cend(); ++it)
                if (result.value(it.key()) != it.value() && !mixed.contains(it.key())) mixed << it.key();
        }
    }
    result.insert(QStringLiteral("mixed"), mixed); return result;
}
void Backend::setParagraphEditContext(bool active) {
    if (active == m_paragraphEditContext) return;
    m_paragraphEditContext = active; m_insertionProps.reset(); m_insertionAuthoredProps.reset();
    emit editRangeChanged(); emit selectionChanged();
}
void Backend::formatSelectedParagraph(const TextParagraphOverride &style, const QString &label) {
    if (!TextParagraphOverride::fromMap(style.toMap())) return;
    if (m_paragraphEditContext) {
        formatParagraphs(m_editRangeStart, m_editRangeLength, style.toMap()); return;
    }
    forEachSelectedText([&](TextData &t) {
        if (!t.applyParagraphStyle(0, 0, TextParagraphOverride())) return;
        if (style.align) {
            t.align = *style.align;
            t.anchor = *style.align == QLatin1String("center") ? QStringLiteral("middle") : *style.align == QLatin1String("right") ? QStringLiteral("end") : QStringLiteral("start");
        }
#define PARAGRAPH_FIELD(field) if (style.field) t.field = *style.field
        PARAGRAPH_FIELD(indentLeft); PARAGRAPH_FIELD(indentRight); PARAGRAPH_FIELD(indentFirst);
        PARAGRAPH_FIELD(spaceBefore); PARAGRAPH_FIELD(spaceAfter); PARAGRAPH_FIELD(autoLeadingPercent); PARAGRAPH_FIELD(leadingType);
#undef PARAGRAPH_FIELD
        // Bound paragraphs retain their identity; whole-story setters are
        // sparse local overrides, including the virtual terminal paragraph.
        if (!t.paragraphStyleBindings.isEmpty()) {
            t.applyParagraphStyle(0, int(t.text.size()), style);
            if (!t.text.isEmpty() && t.text.endsWith(QLatin1Char('\n'))) t.applyParagraphStyle(int(t.text.size()), 0, style);
        }
        const auto fields = style.toMap();
        for (auto it = t.paragraphStyles.begin(); it != t.paragraphStyles.end();) {
            auto retained = it.value().toMap();
            for (auto field = fields.cbegin(); field != fields.cend(); ++field) retained.remove(field.key());
            if (retained.isEmpty()) it = t.paragraphStyles.erase(it);
            else { it.value() = *TextParagraphOverride::fromMap(retained); ++it; }
        }
    }, label);
}
bool Backend::formatParagraphs(int start, int length, const QVariantMap &props) {
    const auto style = TextParagraphOverride::fromMap(props); const auto selected = selectedNodes();
    if (!style || selected.size() != 1 || selected.front()->type != NodeType::Text) return false;
    Node *head = textHead(selected.front()); const NodeProps before = head->props(); NodeProps after = before;
    if (!after.text.applyParagraphStyle(start, length, *style)) return false;
    if (!allowTextCandidate(after.text)) return false;
    if (after != before) m_doc->undoStack()->push(new SetPropsCommand(m_doc, head->id, before, after, QStringLiteral("Format Paragraphs")));
    emit selectionChanged(); emit appearanceChanged(); return true;
}
bool Backend::clearParagraphFormatting(int start, int length) {
    const auto selected = selectedNodes(); if (selected.size() != 1 || selected.front()->type != NodeType::Text) return false;
    Node *head = textHead(selected.front()); const NodeProps before = head->props(); NodeProps after = before;
    if (!after.text.clearParagraphStyles(start, length)) return false;
    if (!allowTextCandidate(after.text)) return false;
    if (after != before) m_doc->undoStack()->push(new SetPropsCommand(m_doc, head->id, before, after, QStringLiteral("Use Paragraph Defaults")));
    emit selectionChanged(); emit appearanceChanged(); return true;
}
qreal Backend::selectionIndentLeft() const { return paragraphFormat(m_paragraphEditContext ? m_editRangeStart : 0).value(QStringLiteral("indentLeft")).toDouble(); }
qreal Backend::selectionIndentRight() const { return paragraphFormat(m_paragraphEditContext ? m_editRangeStart : 0).value(QStringLiteral("indentRight")).toDouble(); }
qreal Backend::selectionIndentFirst() const { return paragraphFormat(m_paragraphEditContext ? m_editRangeStart : 0).value(QStringLiteral("indentFirst")).toDouble(); }
qreal Backend::selectionSpaceBefore() const { return paragraphFormat(m_paragraphEditContext ? m_editRangeStart : 0).value(QStringLiteral("spaceBefore")).toDouble(); }
qreal Backend::selectionSpaceAfter() const { return paragraphFormat(m_paragraphEditContext ? m_editRangeStart : 0).value(QStringLiteral("spaceAfter")).toDouble(); }
qreal Backend::selectionAutoLeadingPercent() const { return paragraphFormat(m_paragraphEditContext ? m_editRangeStart : 0).value(QStringLiteral("autoLeadingPercent")).toDouble(); }
int Backend::selectionLeadingType() const { return paragraphFormat(m_paragraphEditContext ? m_editRangeStart : 0).value(QStringLiteral("leadingType")).toInt(); }
void Backend::setSelectionAutoLeadingPercent(qreal percent) { TextParagraphOverride style; style.autoLeadingPercent = percent; formatSelectedParagraph(style, QStringLiteral("Automatic Leading Percentage")); }
void Backend::setSelectionLeadingType(int type) { TextParagraphOverride style; style.leadingType = type; formatSelectedParagraph(style, QStringLiteral("Leading Method")); }
bool Backend::selectionHyphenate() const { const TextData *t = headText(this, firstSelectedText()); return t && t->hyphenate; }
bool Backend::selectionVertical() const { const TextData *t = headText(this, firstSelectedText()); return t && t->vertical; }
QString Backend::selectionDirection() const { const TextData *t = headText(this, firstSelectedText()); return t ? t->direction : QString(); }
void Backend::setSelectionDirection(const QString &dIn) {
    const QString d = dIn == QLatin1String("ltr") || dIn == QLatin1String("rtl") ? dIn : QString();
    CommandScope recording(this, QStringLiteral("selectionDirection"), {QVariant::fromValue(d)});
    forEachSelectedText([&](TextData &t) { t.direction = d; }, QStringLiteral("Writing Direction"));
}
void Backend::setSelectionIndentLeft(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionIndentLeft"), {QVariant::fromValue(v)}); TextParagraphOverride style; style.indentLeft = v; formatSelectedParagraph(style, QStringLiteral("Left Indent")); }
void Backend::setSelectionIndentRight(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionIndentRight"), {QVariant::fromValue(v)}); TextParagraphOverride style; style.indentRight = v; formatSelectedParagraph(style, QStringLiteral("Right Indent")); }
void Backend::setSelectionIndentFirst(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionIndentFirst"), {QVariant::fromValue(v)}); TextParagraphOverride style; style.indentFirst = v; formatSelectedParagraph(style, QStringLiteral("First-line Indent")); }
void Backend::setSelectionSpaceBefore(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionSpaceBefore"), {QVariant::fromValue(v)}); TextParagraphOverride style; style.spaceBefore = v; formatSelectedParagraph(style, QStringLiteral("Space Before")); }
void Backend::setSelectionSpaceAfter(qreal v) {
    CommandScope recording(this, QStringLiteral("selectionSpaceAfter"), {QVariant::fromValue(v)}); TextParagraphOverride style; style.spaceAfter = v; formatSelectedParagraph(style, QStringLiteral("Space After")); }
void Backend::setSelectionHyphenate(bool on) {
    CommandScope recording(this, QStringLiteral("selectionHyphenate"), {QVariant::fromValue(on)}); forEachSelectedText([&](TextData &t) {
        t.hyphenate = on;
        for (auto &binding : t.paragraphStyleBindings) {
            if (!binding.local) binding.local = ParagraphStyles::Properties{};
            binding.local->hyphenate = on;
        }
        if (on && t.language.isEmpty()) t.language = QStringLiteral("en-GB");
    }, on ? QStringLiteral("Hyphenate") : QStringLiteral("No Hyphenation")); }
QVariantList Backend::hyphenationLanguages() const {
    QVariantList out;
    for (const QString &language : Hyphenation::languages()) out << QVariantMap{{QStringLiteral("language"), language}, {QStringLiteral("name"), Hyphenation::languageName(language)}};
    return out;
}
QVariantMap Backend::selectionHyphenationDictionary() const {
    const QString requested = selectionLanguage();
    const auto dict = Hyphenation::dictionaryInfo(requested);
    QString message;
    if (dict.available()) message = tr("Dictionary: %1").arg(Hyphenation::languageName(dict.language));
    else if (dict.language.isEmpty()) message = tr("No dictionary for %1. Automatic hyphenation is unavailable; manual soft hyphens still work.").arg(requested);
    else message = tr("Dictionary %1 could not be loaded. Manual soft hyphens still work.").arg(dict.language);
    return {{QStringLiteral("available"), dict.available()}, {QStringLiteral("language"), dict.language}, {QStringLiteral("message"), message}};
}
void Backend::setSelectionVertical(bool on) {
    CommandScope recording(this, QStringLiteral("selectionVertical"), {QVariant::fromValue(on)}); forEachSelectedText([&](TextData &t) { t.vertical = on; }, on ? QStringLiteral("Vertical Text") : QStringLiteral("Horizontal Text")); }

bool Backend::selectionLinked() const { const Node *n = firstSelectedText(); return n && (!n->text.linkNext.isEmpty() || !n->text.linkPrev.isEmpty()); }
bool Backend::canLinkTextFrames() const {
    int areas = 0;
    for (Node *n : selectedNodes()) if (n->type == NodeType::Text && n->text.kind == TextData::Area) ++areas;
    return areas >= 2;
}
QString Backend::selectionThreadInfo() const {
    const Node *n = firstSelectedText();
    if (!n || (n->text.linkNext.isEmpty() && n->text.linkPrev.isEmpty())) return QString();
    int pos = 1, total = 1;
    const Node *h = textHead(const_cast<Node *>(n));
    int guard = 0;
    for (const Node *f = h; f && !f->text.linkNext.isEmpty() && guard++ < 64; f = m_doc->find(f->text.linkNext)) { ++total; }
    guard = 0;
    for (const Node *f = h; f && f != n && guard++ < 64; f = m_doc->find(f->text.linkNext)) ++pos;
    return tr("Frame %1 of %2 in the thread").arg(pos).arg(total);
}

void Backend::linkTextFrames() {
    std::vector<Node *> picked;
    for (const QString &id : m_selection) { Node *n = m_doc->find(id); if (n && n->type == NodeType::Text && n->text.kind == TextData::Area) picked.push_back(n); }
    if (picked.size() < 2) { setStatus(QStringLiteral("Select two or more area text frames to thread them — the first selected is the head")); return; }
    // An existing thread joins whole, in its own order, whichever of its
    // frames were selected; threads come first (in selection order, so a
    // second thread continues the first) and unthreaded frames follow them
    // in selection order. Linking a thread with new frames therefore
    // extends it at its end and never drops or reorders a frame.
    std::vector<Node *> frames, loose;
    int threads = 0;
    {
        QSet<const Node *> placed;
        for (Node *f : picked) {
            if (placed.contains(f)) continue;
            if (f->text.linkNext.isEmpty() && f->text.linkPrev.isEmpty()) { loose.push_back(f); placed.insert(f); continue; }
            ++threads;
            for (Node *c = textHead(f); c && c->type == NodeType::Text && !placed.contains(c) && frames.size() < 64; c = c->text.linkNext.isEmpty() ? nullptr : m_doc->find(c->text.linkNext)) { placed.insert(c); frames.push_back(c); }
        }
        if (frames.empty()) frames = loose;
        else frames.insert(frames.end(), loose.begin(), loose.end());
    }
    if (frames.size() < 2 || (threads == 1 && loose.empty())) { setStatus(QStringLiteral("These frames are already one thread — add an unlinked area text frame to extend it")); return; }
    for (const Node *frame : frames) if (!allowTextCandidate(frame->text)) return;
    Node *head = frames[0];
    TextData story = head->text;
    for (size_t i = 1; i < frames.size(); ++i) {
        const TextData &tail = frames[i]->text;
        if (tail.text.isEmpty()) continue;
        if (story.text.isEmpty()) {
            const QRectF box = story.box; const QPointF pos = story.pos;
            const QString previous = story.linkPrev, next = story.linkNext;
            story = tail; story.box = box; story.pos = pos; story.linkPrev = previous; story.linkNext = next;
            if (frames[i]->style.fill != head->style.fill && frames[i]->style.fill.kind == Paint::Color) {
                const QVariantMap fill{{QStringLiteral("fill"), frames[i]->style.fill.color.name(QColor::HexArgb)},
                    {QStringLiteral("fillSource"), frames[i]->style.fill.pdfSource}};
                int cursor = 0;
                const auto previousRuns = story.runs;
                for (const auto &run : previousRuns) {
                    if (cursor < run.start) story.applyRun(cursor, run.start - cursor, fill);
                    if (!run.props.contains(QStringLiteral("fill"))) {
                        auto inherited = fill;
                        if (run.props.contains(QStringLiteral("fillSource"))) inherited.remove(QStringLiteral("fillSource"));
                        story.applyRun(run.start, run.length, inherited);
                    }
                    cursor = run.start + run.length;
                }
                if (cursor < story.text.size()) story.applyRun(cursor, int(story.text.size()) - cursor, fill);
                if (story.terminalProps && !story.terminalProps->contains(QStringLiteral("fill"))) {
                    for (auto it = fill.cbegin(); it != fill.cend(); ++it)
                        if (!story.terminalProps->contains(it.key())) story.terminalProps->insert(it.key(), it.value());
                }
            }
            continue;
        }
        const int offset = story.text.size() + (story.text.isEmpty() ? 0 : 1);
        const auto separatorProps = story.terminalCharacterProps();
        story.text += (story.text.isEmpty() ? QString() : QStringLiteral("\n")) + tail.text;
        if (!separatorProps.isEmpty()) story.applyRun(offset - 1, 1, separatorProps);
        for (int start : tail.paragraphStarts()) {
            const auto stops = tail.tabsAt(start);
            if (tail.paragraphTabs.contains(start) || stops != story.tabs) story.paragraphTabs.insert(offset + start, stops);
        }
        // Reify the tail's inherited defaults before moving its ranges into
        // a story with a different base. Its formatting stays editable.
        QVariantMap base;
        if (tail.family != story.family) base.insert(QStringLiteral("family"), tail.family);
        if (tail.size != story.size) base.insert(QStringLiteral("size"), tail.size);
        if (tail.weight != story.weight) base.insert(QStringLiteral("weight"), tail.weight);
        if (tail.italic != story.italic) base.insert(QStringLiteral("italic"), tail.italic);
        if (tail.letterSpacing != story.letterSpacing) base.insert(QStringLiteral("tracking"), tail.letterSpacing);
        if (tail.characterScaleX != story.characterScaleX) base.insert(QStringLiteral("characterScaleX"), tail.characterScaleX);
        if (tail.characterScaleY != story.characterScaleY) base.insert(QStringLiteral("characterScaleY"), tail.characterScaleY);
        if (tail.decoration != story.decoration) base.insert(QStringLiteral("decoration"), tail.decoration);
        const qreal baselineDelta = tail.baselineShift - story.baselineShift;
        if (baselineDelta != 0) base.insert(QStringLiteral("baselineShift"), baselineDelta);
        if (tail.autoLeading.value_or(tail.lineHeight <= 0) != story.autoLeading.value_or(story.lineHeight <= 0))
            base.insert(QStringLiteral("autoLeading"), tail.autoLeading.value_or(tail.lineHeight <= 0));
        if (tail.lineHeight != story.lineHeight) base.insert(QStringLiteral("leading"), tail.lineHeight);
        if (frames[i]->style.fill != head->style.fill && frames[i]->style.fill.kind == Paint::Color) {
            base.insert(QStringLiteral("fill"), frames[i]->style.fill.color.name(QColor::HexArgb));
            base.insert(QStringLiteral("fillSource"), frames[i]->style.fill.pdfSource);
        }
        story.applyRun(offset, int(tail.text.size()), base);
        const auto rebased = [&](const QVariantMap &props) {
            QVariantMap result = base;
            for (auto it = props.cbegin(); it != props.cend(); ++it) result.insert(it.key(), it.value());
            if (baselineDelta != 0 || props.contains(QStringLiteral("baselineShift")))
                result.insert(QStringLiteral("baselineShift"), baselineDelta + props.value(QStringLiteral("baselineShift")).toDouble());
            return result;
        };
        for (const TextRun &run : tail.runs) story.applyRun(offset + run.start, run.length, rebased(run.props));
        story.terminalProps = tail.terminalProps ? std::optional<QVariantMap>(rebased(*tail.terminalProps)) : std::nullopt;
        TextData defaults = story; defaults.paragraphStyles.clear(); defaults.paragraphStyleBindings.clear();
        const auto inherited = paragraphValues(defaults.paragraphStyleAt(0));
        for (int start : tail.segmentStarts()) {
            if (tail.paragraphStyleBindings.contains(start)) {
                story.paragraphStyleBindings.insert(offset + start, tail.paragraphStyleBindings.value(start));
                story.paragraphStyles.remove(offset + start);
                continue;
            }
            const auto effective = paragraphValues(tail.paragraphStyleAt(start));
            QVariantMap override;
            for (auto it = effective.cbegin(); it != effective.cend(); ++it)
                if (inherited.value(it.key()) != it.value()) override.insert(it.key(), it.value());
            // Keep explicitly authored overrides even when their value is
            // currently equal to the head default.
            const auto explicitStyle = tail.paragraphStyles.value(start).toMap();
            for (auto it = explicitStyle.cbegin(); it != explicitStyle.cend(); ++it) override.insert(it.key(), it.value());
            if (!override.isEmpty()) {
                const auto parsed = TextParagraphOverride::fromMap(override);
                if (!parsed) { setStatus(QStringLiteral("Cannot thread text with invalid paragraph formatting.")); return; }
                story.paragraphStyles.insert(offset + start, *parsed);
            }
        }
    }
    if (!allowTextCandidate(story)) return;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Link Text Frames"));
    for (size_t i = 0; i < frames.size(); ++i) {
        NodeProps b = frames[i]->props(), a = b;
        if (i == 0) { a.text = story; a.text.linkPrev.clear(); }
        else { a.text.text.clear(); a.text.runs.clear(); a.text.paragraphTabs.clear(); a.text.paragraphStyles.clear(); a.text.paragraphStyleBindings.clear(); a.text.terminalProps.reset(); a.text.linkPrev = frames[i - 1]->id; }
        a.text.linkNext = i + 1 < frames.size() ? frames[i + 1]->id : QString();
        if (a != b) st->push(new SetPropsCommand(m_doc, b.id, b, a, QStringLiteral("Link Text Frames")));
    }
    st->endMacro();
    setStatus(QStringLiteral("%1 frames threaded — the story flows from the first into the rest").arg(frames.size()));
}

void Backend::unlinkTextFrames() {
    std::vector<Node *> frames;
    for (Node *n : selectedNodes()) if (n->type == NodeType::Text && (!n->text.linkNext.isEmpty() || !n->text.linkPrev.isEmpty())) frames.push_back(n);
    if (frames.empty()) return;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Unlink Text Frames"));
    for (Node *n : frames) {
        // Neighbours close ranks around the removed frame.
        Node *prev = n->text.linkPrev.isEmpty() ? nullptr : m_doc->find(n->text.linkPrev);
        Node *next = n->text.linkNext.isEmpty() ? nullptr : m_doc->find(n->text.linkNext);
        if (prev) { NodeProps b = prev->props(), a = b; a.text.linkNext = next ? next->id : QString(); st->push(new SetPropsCommand(m_doc, b.id, b, a, QStringLiteral("Unlink Text Frames"))); }
        if (next) {
            NodeProps b = next->props(), a = b; a.text.linkPrev = prev ? prev->id : QString();
            if (!prev) {
                const TextData source = textHead(n)->text;
                const QRectF box = a.text.box; const QPointF pos = a.text.pos; const QString linkNext = a.text.linkNext;
                a.text = source; a.text.box = box; a.text.pos = pos; a.text.linkPrev.clear(); a.text.linkNext = linkNext;
            }
            st->push(new SetPropsCommand(m_doc, b.id, b, a, QStringLiteral("Unlink Text Frames")));
        }
        NodeProps b = n->props(), a = b;
        a.text.linkNext.clear(); a.text.linkPrev.clear();
        if (prev) a.text.text.clear();   // its words stay with the story in the head
        else if (next) a.text.text.clear();   // the head stepped out: the story moved to the next frame
        if (a.text.text.isEmpty()) { a.text.runs.clear(); a.text.paragraphTabs.clear(); a.text.paragraphStyles.clear(); a.text.paragraphStyleBindings.clear(); a.text.terminalProps.reset(); }
        st->push(new SetPropsCommand(m_doc, b.id, b, a, QStringLiteral("Unlink Text Frames")));
    }
    st->endMacro();
}

// ── vectorize image ─────────────────────────────────────────

QString Backend::imageFit() const {
    const auto s = selectedNodes();
    if (s.size() != 1 || s.front()->type != NodeType::Image) return QString();
    const QString a = s.front()->aspect.simplified();
    return a.startsWith(QLatin1String("none")) ? QStringLiteral("stretch") : a.endsWith(QLatin1String("slice")) ? QStringLiteral("fill") : QStringLiteral("fit");
}

void Backend::setImageFit(const QString &fit) {
    // A property setter cannot return false; an error fails the request.
    if (!QStringList{QStringLiteral("fit"), QStringLiteral("fill"), QStringLiteral("stretch")}.contains(fit)) { emit error(tr("Unknown image fit “%1”: use fit, fill or stretch.").arg(fit)); return; }
    forEachSelectedShape([&](Node *n) {
        if (n->type != NodeType::Image) return;
        // Keep the file's alignment (xMinYMin…) when it has one.
        const QStringList words = n->aspect.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
        const QString align = words.isEmpty() || words.first() == QLatin1String("none") ? QStringLiteral("xMidYMid") : words.first();
        if (fit == QLatin1String("stretch")) n->aspect = QStringLiteral("none");
        else if (fit == QLatin1String("fill")) n->aspect = align + QStringLiteral(" slice");
        else n->aspect = align == QLatin1String("xMidYMid") ? QString() : align + QStringLiteral(" meet");
    }, QStringLiteral("Image Fit"));
}

bool Backend::selectionIsImage() const { const auto s = selectedNodes(); return s.size() == 1 && s.front()->type == NodeType::Image; }

int Backend::vectorizeImage(const QVariantMap &options) {
    if (Scripting::running(this) && selectionIsImage()) return Scripting::nativeCall(this, "trace", options).value("count").toInt();
    const auto sel = selectedNodes();
    if (sel.size() != 1 || sel.front()->type != NodeType::Image) { setStatus(QStringLiteral("Select one image to vectorise")); return 0; }
    Node *img = sel.front();
    const QString baseDir = m_doc->resourceBaseDir();
    if (!colorError().isEmpty()) { emit error(colorError()); return 0; }
    const QImage source = SceneRenderer::imageFor(img->href, baseDir, m_doc->colorProfile);
    if (source.isNull()) { emit error(QStringLiteral("The image cannot be read")); return 0; }
    Tracer::Options o;
    o.mono = options.value(QStringLiteral("mono")).toBool();
    o.colors = options.value(QStringLiteral("colors"), 8).toInt();
    o.threshold = options.value(QStringLiteral("threshold"), 128).toInt();
    o.maxSide = options.value(QStringLiteral("detail"), 512).toInt();
    o.smoothing = options.value(QStringLiteral("smoothing"), 1.5).toDouble();
    o.speckle = options.value(QStringLiteral("speckle"), 4).toDouble();
    o.stacked = options.value(QStringLiteral("stacked"), true).toBool();
    o.ignoreWhite = options.value(QStringLiteral("ignoreWhite"), false).toBool();
    o.centerline = options.value(QStringLiteral("centerline"), false).toBool();
    const Tracer::Result res = Tracer::trace(source, o);
    if (res.shapes.isEmpty()) { setStatus(QStringLiteral("Nothing traced — try more colours or a lower threshold")); return 0; }
    // Pixel space → the image's rect, in the image's own coordinates.
    QTransform toRect;
    toRect.translate(img->rect.x(), img->rect.y());
    toRect.scale(img->rect.width() / source.width(), img->rect.height() / source.height());
    auto g = std::make_unique<Node>(NodeType::Group);
    g->name = img->displayName() + QStringLiteral(" (traced)");
    g->transform = img->transform;
    for (const Tracer::Shape &s : res.shapes) {
        auto p = std::make_unique<Node>(NodeType::Path);
        p->id = m_doc->nextId(QStringLiteral("path"));
        p->path = PathData::fromPainterPath(toRect.map(s.path));
        p->style.fill = Paint::solid(s.color);
        p->style.fillRule = Qt::OddEvenFill;
        p->style.stroke.paint = Paint::none();
        p->name = s.color.name().toUpper();
        g->appendChild(std::move(p));
    }
    const int count = g->childCount();
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Vectorize Image"));
    auto *ins = new InsertNodeCommand(m_doc, img->parent->id, img->indexInParent() + 1, std::move(g), QStringLiteral("Vectorize Image"));
    const QString gid = ins->nodeId();
    st->push(ins);
    if (options.value(QStringLiteral("removeSource")).toBool()) st->push(new RemoveNodeCommand(m_doc, img->id, QStringLiteral("Vectorize Image")));
    st->endMacro();
    setSelection({gid});
    setStatus(QStringLiteral("Traced %1 shape(s) in %2 colour(s) at %3 × %4").arg(count).arg(res.colorsUsed).arg(res.traced.width()).arg(res.traced.height()));
    return count;
}

// ── generate pattern ────────────────────────────────────────────────────

QString Backend::makePatternFromSelection(qreal spacing, const QString &name, bool removeSource) {
    const auto sel = selectedNodes();
    if (sel.empty()) { setStatus(QStringLiteral("Select the artwork that should repeat")); return {}; }
    QRectF bounds;
    for (Node *n : sel) { const QRectF b = Geometry::visualBounds(n); bounds = bounds.isNull() ? b : bounds.united(b); }
    if (bounds.isEmpty()) return {};
    spacing = std::max<qreal>(0, spacing);
    // The tile starts at the origin; the clones move so the artwork sits
    // `spacing / 2` in from every edge.
    PatternDef d;
    d.objectBounds = false;
    d.contentObjectBounds = false;
    d.tile = QRectF(0, 0, bounds.width() + spacing, bounds.height() + spacing);
    d.content = std::make_shared<Node>(NodeType::Group);
    for (Node *n : sel) {
        auto c = freshClone(n);
        c->transform = n->worldTransform() * QTransform::fromTranslate(-bounds.x() + spacing / 2, -bounds.y() + spacing / 2);
        d.content->appendChild(std::move(c));
    }
    d.content->name = name.trimmed().isEmpty() ? QStringLiteral("Pattern") : name.trimmed();
    d.extraAttrs.insert(QStringLiteral("omavector:name"), d.content->name);
    QString id = name.trimmed().isEmpty() ? QString() : QStringLiteral("pattern-") + name.trimmed().toLower().replace(QRegularExpression(QStringLiteral("[^a-z0-9]+")), QStringLiteral("-"));
    if (id.isEmpty() || m_doc->idInUse(id)) id = m_doc->nextId(QStringLiteral("pattern"));
    QMap<QString, PatternDef> next = m_doc->patterns;
    next.insert(id, d);
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Make Pattern"));
    st->push(new SetPatternsCommand(m_doc, next, QStringLiteral("Make Pattern")));
    if (removeSource) for (const QString &nid : QStringList(m_selection)) st->push(new RemoveNodeCommand(m_doc, nid, QStringLiteral("Make Pattern")));
    st->endMacro();
    if (removeSource) clearSelection();
    setStatus(QStringLiteral("Pattern \"%1\" added — Patterns tab, or Assets").arg(d.content->name));
    return id;
}

// ── width profile ───────────────────────────────────────────────────────

bool Backend::selectionStrokeVariable() const { const Node *n = firstSelectedShape(); return n && n->style.stroke.variable(); }
void Backend::clearStrokeProfile() { forEachSelectedShape([](Node *n) { n->style.stroke.profile.clear(); }, QStringLiteral("Uniform Width")); }

// ── libraries ───────────────────────────────────────────────

QString Backend::libraryDir() { return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/libraries"); }

namespace {
QString brushThumb(const Document &doc, const BrushSpec &brush, const QColor &color = QColor(0x25, 0x7b, 0x6b)) {
    if (!brushAvailable(doc, brush)) return {};
    Node holder(NodeType::Group); holder.owner = &doc;
    auto path = std::make_unique<Node>(NodeType::Path);
    path->path = PathData::parse(QStringLiteral("M 20 50 C 100 0 180 100 260 50"));
    path->style.fill = Paint::none(); path->style.stroke.paint = Paint::solid(color);
    path->brush = brush;
    holder.appendChild(std::move(path));
    const QRectF bounds = Brushes::bounds(holder.children.front().get(), doc);
    if (bounds.isEmpty()) return {};
    const qreal scale = std::min(224 / bounds.width(), 68 / bounds.height());
    RenderOptions opt; opt.drawArtboards = false; opt.checkerboard = false; opt.rootOverride = &holder;
    opt.view = QTransform::fromTranslate(-bounds.center().x(), -bounds.center().y()) * QTransform::fromScale(scale, scale) * QTransform::fromTranslate(120, 40);
    QImage img(240, 80, OmaColor::PaintFormat); img.fill(OmaColor::linearColor(QColor(0xf5, 0xf3, 0xec), doc.colorProfile));
    { QPainter p(&img); SceneRenderer::render(p, doc, opt); }
    img = OmaColor::display(img, OmaColor::linearSpace(doc.colorProfile)).convertToFormat(QImage::Format_ARGB32);
    QByteArray png; { QBuffer b(&png); b.open(QIODevice::WriteOnly); img.save(&b, "PNG"); }
    return QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
}

QVariantList brushPresetList(const Document &doc) {
    QVariantList out;
    for (const BrushPreset &preset : doc.brushPresets) {
        QVariantMap m = brushMap(preset.brush);
        m.insert(QStringLiteral("name"), preset.name);
        m.insert(QStringLiteral("available"), brushAvailable(doc, preset.brush));
        m.insert(QStringLiteral("thumb"), brushThumb(doc, preset.brush));
        out << m;
    }
    return out;
}

QString matchingBrushArtwork(const Document &dest, const BrushSpec &brush, const QString &signature) {
    if (signature.isEmpty()) return {};
    for (auto it = dest.symbols.cbegin(); it != dest.symbols.cend(); ++it) {
        BrushSpec candidate = brush; candidate.symbol = it.key();
        if (Brushes::presetSignature(dest, candidate) == signature) return it.key();
    }
    return {};
}

QString uniqueBrushName(const Document &doc, const QString &name) {
    QString candidate = name; int suffix = 1;
    while (doc.brushPresetIndex(candidate) >= 0) candidate = QStringLiteral("%1 %2").arg(name).arg(++suffix);
    return candidate;
}

QString thumbOf(const Document &doc, const Node *content, const QRectF &bounds, int size) {
    if (!content || !bounds.isValid() || bounds.isEmpty()) return {};
    QImage img(size, size, OmaColor::PaintFormat);
    img.fill(Qt::transparent);
    const qreal sc = std::min((size - 12) / bounds.width(), (size - 12) / bounds.height());
    QPainter p(&img);
    RenderOptions opt;
    opt.view = QTransform::fromTranslate((size - bounds.width() * sc) / 2, (size - bounds.height() * sc) / 2) * QTransform();
    opt.view = QTransform::fromScale(sc, sc) * opt.view;
    opt.view = QTransform::fromTranslate(-bounds.x(), -bounds.y()) * opt.view;
    opt.drawArtboards = false; opt.checkerboard = false;
    Node holder(NodeType::Group);
    holder.owner = &doc;
    for (const auto &c : content->children) holder.appendChild(c->clone());
    opt.rootOverride = &holder;
    SceneRenderer::render(p, doc, opt);
    p.end();
    img = OmaColor::display(img, OmaColor::linearSpace(doc.colorProfile)).convertToFormat(QImage::Format_ARGB32);
    QByteArray png; { QBuffer b(&png); b.open(QIODevice::WriteOnly); img.save(&b, "PNG"); }
    return QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
}
}

QString Backend::templateDir() { return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/templates"); }

void Backend::scanTemplates() {
    static QMap<QString, QPair<QDateTime, QString>> thumbs;   // by path: file time, data URI
    QVariantList out;
    const QDir dir(templateDir());
    for (const QFileInfo &fi : dir.entryInfoList({QStringLiteral("*.svg")}, QDir::Files, QDir::Name)) {
        Document d; QString err;
        QFile f(fi.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly) || !d.fromSvg(f.readAll(), &err)) continue;
        d.assetBaseDir = fi.absolutePath();
        const QRectF board = d.artboards.isEmpty() ? d.artboardsBounds() : d.artboards.first().rect;
        QString thumb = thumbs.value(fi.absoluteFilePath()).first == fi.lastModified() ? thumbs.value(fi.absoluteFilePath()).second : QString();
        if (thumb.isEmpty() && board.width() > 0 && board.height() > 0) {
            const qreal scale = std::min(200.0 / board.width(), 120.0 / board.height());
            const QImage img = Exporter::renderArea(d, board, scale, Qt::white, true);
            QByteArray png; QBuffer buf(&png); buf.open(QIODevice::WriteOnly); img.save(&buf, "PNG");
            thumb = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
            thumbs.insert(fi.absoluteFilePath(), {fi.lastModified(), thumb});
        }
        std::vector<Node *> all; d.root()->collect(all);
        int objects = 0; for (const Node *n : all) if (n->isShape()) ++objects;
        out << QVariantMap{{QStringLiteral("name"), fi.completeBaseName()}, {QStringLiteral("path"), fi.absoluteFilePath()},
                           {QStringLiteral("width"), board.width()}, {QStringLiteral("height"), board.height()}, {QStringLiteral("artboards"), d.artboards.size()},
                           {QStringLiteral("objects"), objects}, {QStringLiteral("thumb"), thumb}};
    }
    m_templates = out;
    emit templatesChanged();
}

namespace {
// Template and library names become file names in their folder. Only a
// plain name is accepted, and the result must still sit directly in it.
QString namedSvgPath(const QString &dir, const QString &name) {
    if (name.isEmpty() || name.startsWith(QLatin1Char('.')) || name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\'))) return {};
    for (const QChar c : name) if (c.category() == QChar::Other_Control || c == QChar(0)) return {};
    const QString base = QDir::cleanPath(QDir(dir).absolutePath());
    const QString path = QDir::cleanPath(base + QLatin1Char('/') + name + QStringLiteral(".svg"));
    if (QFileInfo(path).absolutePath() != base) return {};
    return path;
}
}

bool Backend::saveAsTemplate(const QString &nameIn) {
    const QString name = nameIn.trimmed();
    const QString path = namedSvgPath(templateDir(), name);
    if (path.isEmpty()) { setStatus(QStringLiteral("Give the template a plain name")); return false; }
    if (!QDir().mkpath(templateDir())) { emit error(QStringLiteral("Cannot create %1").arg(templateDir())); return false; }
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) { emit error(QStringLiteral("Cannot write the template")); return false; }
    { ScopedFullPrecision precision; f.write(m_doc->toSvg().toUtf8()); }
    if (!f.commit()) { emit error(QStringLiteral("Cannot write the template")); return false; }
    scanTemplates();
    setStatus(QStringLiteral("Saved template \"%1\"").arg(name));
    return true;
}

void Backend::deleteTemplate(const QString &name) {
    const QString path = namedSvgPath(templateDir(), name);
    if (path.isEmpty()) { setStatus(QStringLiteral("There is no template called \"%1\"").arg(name)); return; }
    if (QFile::remove(path)) { scanTemplates(); setStatus(QStringLiteral("Deleted template \"%1\"").arg(name)); }
}

void Backend::openTemplateFolder() { QDir().mkpath(templateDir()); QDesktopServices::openUrl(QUrl::fromLocalFile(templateDir())); }

bool Backend::newDocumentFromTemplate(const QString &name) {
    if (m_macroRecorder) m_macroRecorder->unsupported(QStringLiteral("New Document"));
    if (Scripting::rejectOperation(this, tr("New document"))) return false;
    if (!documentOperationAllowed(tr("New document"))) return false;
    const QString path = namedSvgPath(templateDir(), name);
    QFile f(path);
    if (path.isEmpty() || !f.open(QIODevice::ReadOnly)) { emit error(QStringLiteral("The template \"%1\" is not there any more").arg(name)); return false; }
    auto *incoming = new Document(this);
    incoming->assetBaseDir = templateDir();   // linked images named relative to the template still resolve
    QString err;
    if (!incoming->fromSvg(f.readAll(), &err)) { delete incoming; emit error(QStringLiteral("The template cannot be read: %1").arg(err)); return false; }
    incoming->filePath.clear();               // untitled: the template itself is never overwritten
    adoptDocument(incoming);
    setStatus(QStringLiteral("New document from template \"%1\"").arg(name));
    emit documentChanged(); emit structureChanged(); emit sceneChanged(); emit historyChanged();
    return true;
}

std::shared_ptr<Document> Backend::libraryDoc(const QString &name) const {
    const QString path = namedSvgPath(libraryDir(), name);
    if (path.isEmpty()) return nullptr;
    auto d = std::make_shared<Document>();
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return nullptr;
    QString err;
    if (!d->fromSvg(f.readAll(), &err)) return nullptr;
    d->filePath = f.fileName();
    return d;
}

void Backend::scanLibraries() {
    QVariantList out;
    const QDir dir(libraryDir());
    for (const QFileInfo &fi : dir.entryInfoList({QStringLiteral("*.svg")}, QDir::Files, QDir::Name)) {
        auto d = libraryDoc(fi.completeBaseName());
        if (!d) continue;
        QVariantMap lib;
        lib.insert(QStringLiteral("name"), fi.completeBaseName());
        lib.insert(QStringLiteral("path"), fi.absoluteFilePath());
        QVariantList symbols;
        for (auto it = d->symbols.cbegin(); it != d->symbols.cend(); ++it) {
            const QRectF b = it->bounds();
            symbols << QVariantMap{{QStringLiteral("id"), it.key()}, {QStringLiteral("name"), it->name().isEmpty() ? it.key() : it->name()}, {QStringLiteral("width"), b.width()}, {QStringLiteral("height"), b.height()}, {QStringLiteral("thumb"), thumbOf(*d, it->content.get(), b, 128)}};
        }
        lib.insert(QStringLiteral("symbols"), symbols);
        QStringList colours;
        for (const QColor &c : d->swatches) colours << c.name(QColor::HexRgb).toUpper();
        lib.insert(QStringLiteral("colours"), colours);
        QVariantList globals;
        for (const GlobalColor &g : d->globalColors) globals << QVariantMap{{QStringLiteral("name"), g.name}, {QStringLiteral("color"), g.color.name(QColor::HexRgb).toUpper()}, {QStringLiteral("spot"), g.spot}};
        lib.insert(QStringLiteral("globalColors"), globals);
        QVariantList gradients;
        for (auto it = d->gradients.cbegin(); it != d->gradients.cend(); ++it) if (it->isGradient() && it->stops.size() >= 2) gradients << QVariantMap{{QStringLiteral("id"), it.key()}, {QStringLiteral("stops"), stopList(it.value())}, {QStringLiteral("kind"), paintKind(it.value())}};
        lib.insert(QStringLiteral("gradients"), gradients);
        QVariantList patterns;
        for (auto it = d->patterns.cbegin(); it != d->patterns.cend(); ++it) patterns << QVariantMap{{QStringLiteral("id"), it.key()}, {QStringLiteral("name"), it->extraAttrs.value(QStringLiteral("omavector:name"), it.key())}, {QStringLiteral("thumb"), thumbOf(*d, it->content.get(), it->tileRect(QRectF(0, 0, 100, 100)), 96)}};
        lib.insert(QStringLiteral("patterns"), patterns);
        QVariantList styles;
        for (const GraphicStyle &g : d->graphicStyles) styles << QVariantMap{{QStringLiteral("name"), g.name}, {QStringLiteral("color"), g.style.fill.representative()}};
        lib.insert(QStringLiteral("styles"), styles);
        const QVariantList brushes = brushPresetList(*d);
        lib.insert(QStringLiteral("brushes"), brushes);
        lib.insert(QStringLiteral("count"), symbols.size() + colours.size() + globals.size() + gradients.size() + patterns.size() + styles.size() + brushes.size());
        out << lib;
    }
    m_libraries = out;
    emit librariesChanged();
}

bool Backend::saveToLibrary(const QString &nameIn, const QVariantMap &what) {
    const QString name = nameIn.trimmed();
    const QString libraryPath = namedSvgPath(libraryDir(), name);
    if (libraryPath.isEmpty()) { setStatus(QStringLiteral("Give the library a plain name")); return false; }
    auto want = [&](const char *k) { return !what.contains(QLatin1String(k)) || what.value(QLatin1String(k)).toBool(); };
    if (!QDir().mkpath(libraryDir())) { emit error(QStringLiteral("Cannot create the library folder")); return false; }
    auto lib = libraryDoc(name);
    if (!lib) { lib = std::make_shared<Document>(); lib->initBlank(QSizeF(200, 200), QStringLiteral("Library")); }
    int added = 0;
    if (want("symbols")) for (auto it = m_doc->symbols.cbegin(); it != m_doc->symbols.cend(); ++it) { if (lib->symbols.contains(it.key())) continue; lib->symbols.insert(it.key(), it->deepCopy()); ++added; }
    if (want("patterns")) for (auto it = m_doc->patterns.cbegin(); it != m_doc->patterns.cend(); ++it) { if (lib->patterns.contains(it.key())) continue; lib->patterns.insert(it.key(), it->deepCopy()); ++added; }
    if (want("gradients")) {
        // Every gradient in use, under its own id or a fresh one.
        QVariantList used = documentGradients();
        int k = 0;
        std::vector<Node *> all; m_doc->root()->collect(all);
        QList<Paint> paints;
        for (Node *n : all) for (const Paint *p : {&n->style.fill, &n->style.stroke.paint}) if (p->isGradient() && p->stops.size() >= 2) { bool dup = false; for (const Paint &q : paints) if (q.sameGradient(*p)) dup = true; if (!dup) paints << *p; }
        for (auto it = m_doc->gradients.cbegin(); it != m_doc->gradients.cend(); ++it) { bool dup = false; for (const Paint &q : paints) if (q.sameGradient(it.value())) dup = true; if (!dup) paints << it.value(); }
        for (const Paint &p : paints) {
            bool have = false;
            for (auto it = lib->gradients.cbegin(); it != lib->gradients.cend(); ++it) if (it->sameGradient(p)) have = true;
            if (have) continue;
            QString id = p.ref.isEmpty() ? QString() : p.ref;
            while (id.isEmpty() || lib->idInUse(id)) id = QStringLiteral("gradient-%1").arg(++k + lib->gradients.size());
            Paint copy = p; copy.ref = id;
            lib->gradients.insert(id, copy);
            ++added;
        }
    }
    if (want("styles")) for (const GraphicStyle &g : m_doc->graphicStyles) { if (lib->graphicStyleIndex(g.name) >= 0) continue; lib->graphicStyles << g; ++added; }
    if (want("colours")) {
        QList<QColor> colours;
        for (const QVariant &v : documentColors()) { const QColor c(v.toString()); if (c.isValid() && !colours.contains(c)) colours << c; }
        // Symbol contents count too: their colours are not in the tree.
        std::vector<Node *> inDefs;
        for (const SymbolDef &d : m_doc->symbols) if (d.content) d.content->collect(inDefs);
        for (Node *n : inDefs) for (const Paint *p : {&n->style.fill, &n->style.stroke.paint}) if (p->kind == Paint::Color && !colours.contains(p->color)) colours << p->color;
        for (const QColor &c : m_doc->swatches) if (!colours.contains(c)) colours << c;
        for (const QColor &c : colours) if (!lib->swatches.contains(c)) { lib->swatches << c; ++added; }
        // Global and spot colours keep their names and ink; a name the
        // library already has keeps the library's definition.
        for (const GlobalColor &g : m_doc->globalColors) if (lib->globalColorIndex(g.name) < 0) { lib->globalColors << g; ++added; }
    }
    if (want("brushes")) for (const BrushPreset &preset : m_doc->brushPresets) {
        const QString signature = Brushes::presetSignature(*m_doc, preset.brush);
        if (signature.isEmpty()) continue;
        bool have = false;
        for (const BrushPreset &p : lib->brushPresets) if (Brushes::presetSignature(*lib, p.brush) == signature) { have = true; break; }
        if (have) continue;
        BrushPreset copy = preset;
        copy.name = uniqueBrushName(*lib, preset.name);
        const bool procedural = Brushes::isProcedural(preset.brush.kind);
        copy.brush.symbol = procedural ? QString() : matchingBrushArtwork(*lib, preset.brush, signature);
        if (!procedural && copy.brush.symbol.isEmpty()) {
            const auto art = Brushes::copyArtwork(*m_doc, preset.brush.symbol, [&](const QString &prefix) { return lib->nextId(prefix); });
            copy.brush.symbol = art.symbol;
            lib->symbols.insert(art.symbols); lib->patterns.insert(art.patterns); lib->clips.insert(art.clips);
        }
        lib->brushPresets << copy;
        ++added;
    }
    lib->claimDefs();
    QString err;
    if (!lib->save(libraryPath, &err)) { emit error(QStringLiteral("Could not save the library: %1").arg(err)); return false; }
    scanLibraries();
    setStatus(added ? QStringLiteral("%1 item(s) saved to the %2 library").arg(added).arg(name) : QStringLiteral("The %1 library already had all of this").arg(name));
    return true;
}

void Backend::deleteLibrary(const QString &name) {
    const QString path = namedSvgPath(libraryDir(), name);
    if (path.isEmpty()) { setStatus(QStringLiteral("There is no library called \"%1\"").arg(name)); return; }
    QFile::remove(path);
    scanLibraries();
}

void Backend::openLibraryFolder() { QDir().mkpath(libraryDir()); revealExport(libraryDir()); }

// Copies a library symbol into the maps that will become this document's,
// with every symbol and pattern it uses, under ids that are free here.
QString Backend::importLibrarySymbol(Document &lib, const QString &symbolId, QMap<QString, SymbolDef> &symbols, QMap<QString, PatternDef> &patterns, QMap<QString, QString> &remap) const {
    if (remap.contains(symbolId)) return remap.value(symbolId);
    const SymbolDef *src = lib.symbolFor(symbolId);
    if (!src || !src->content) return {};
    QString id = symbolId;
    int k = 1;
    while (m_doc->idInUse(id) || symbols.contains(id)) id = QStringLiteral("%1-%2").arg(symbolId).arg(++k);
    remap.insert(symbolId, id);
    SymbolDef copy = src->deepCopy();
    std::vector<Node *> all; copy.content->collect(all);
    for (Node *n : all) {
        if (n->type == NodeType::Use && !n->symbolRef.isEmpty()) n->symbolRef = importLibrarySymbol(lib, n->symbolRef, symbols, patterns, remap);
        for (Paint *p : {&n->style.fill, &n->style.stroke.paint}) {
            if (p->kind != Paint::Pattern || !lib.patterns.contains(p->ref)) continue;
            QString pid = p->ref; int j = 1;
            if (!patterns.contains(pid) || !m_doc->patterns.contains(pid)) { while (m_doc->idInUse(pid) && !patterns.contains(pid)) pid = QStringLiteral("%1-%2").arg(p->ref).arg(++j); patterns.insert(pid, lib.patterns.value(p->ref).deepCopy()); }
            p->ref = pid;
        }
    }
    symbols.insert(id, copy);
    return id;
}

QString Backend::placeLibrarySymbol(const QString &library, const QString &symbolId) {
    auto lib = libraryDoc(library);
    if (!lib) { emit error(QStringLiteral("The %1 library cannot be read").arg(library)); return {}; }
    QMap<QString, SymbolDef> symbols = m_doc->symbols;
    QMap<QString, PatternDef> patterns = m_doc->patterns;
    QMap<QString, QString> remap;
    // An identical symbol already here is reused rather than copied again.
    if (m_doc->symbols.contains(symbolId) && lib->symbols.contains(symbolId) && m_doc->symbols[symbolId].bounds() == lib->symbols[symbolId].bounds()) remap.insert(symbolId, symbolId);
    const QString id = importLibrarySymbol(*lib, symbolId, symbols, patterns, remap);
    if (id.isEmpty()) return {};
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Place Library Symbol"));
    if (patterns.size() != m_doc->patterns.size()) st->push(new SetPatternsCommand(m_doc, patterns, QStringLiteral("Place Library Symbol")));
    if (symbols.size() != m_doc->symbols.size()) st->push(new SetSymbolsCommand(m_doc, symbols, QStringLiteral("Place Library Symbol")));
    const QString placed = placeSymbol(id);
    st->endMacro();
    setStatus(QStringLiteral("Placed %1 from the %2 library").arg(m_doc->symbols.value(id).name(), library));
    return placed;
}

void Backend::applyLibraryPattern(const QString &library, const QString &patternId, const QString &target) {
    auto lib = libraryDoc(library);
    if (!lib || !lib->patterns.contains(patternId)) return;
    QString id = patternId; int k = 1;
    // Reuse an identical tile already in the document.
    bool have = m_doc->patterns.contains(id) && m_doc->patterns[id].tile == lib->patterns[patternId].tile && m_doc->patterns[id].content && lib->patterns[patternId].content && m_doc->patterns[id].content->childCount() == lib->patterns[patternId].content->childCount();
    if (!have) {
        while (m_doc->idInUse(id)) id = QStringLiteral("%1-%2").arg(patternId).arg(++k);
        QMap<QString, PatternDef> next = m_doc->patterns;
        next.insert(id, lib->patterns.value(patternId).deepCopy());
        m_doc->undoStack()->beginMacro(QStringLiteral("Library Pattern"));
        m_doc->undoStack()->push(new SetPatternsCommand(m_doc, next, QStringLiteral("Library Pattern")));
        applyPattern(target, id);
        m_doc->undoStack()->endMacro();
    } else applyPattern(target, id);
}

void Backend::applyLibraryStyle(const QString &library, const QString &name) {
    auto lib = libraryDoc(library);
    if (!lib) return;
    const int i = lib->graphicStyleIndex(name);
    if (i < 0) return;
    if (m_doc->graphicStyleIndex(name) < 0) {
        QList<GraphicStyle> next = m_doc->graphicStyles;
        next << lib->graphicStyles[i];
        m_doc->undoStack()->beginMacro(QStringLiteral("Library Style"));
        m_doc->undoStack()->push(new SetGraphicStylesCommand(m_doc, next, QStringLiteral("Library Style")));
        applyGraphicStyle(name);
        m_doc->undoStack()->endMacro();
    } else applyGraphicStyle(name);
}

QString Backend::applyLibraryGlobalColor(const QString &library, const QString &name, const QString &target) {
    auto lib = libraryDoc(library);
    const int i = lib ? lib->globalColorIndex(name) : -1;
    if (i < 0) { emit error(tr("The %1 library has no global colour named %2").arg(library, name)); return {}; }
    if (!target.isEmpty() && target != QLatin1String("fill") && target != QLatin1String("stroke")) { emit error(tr("Apply a library colour to fill or stroke.")); return {}; }
    const GlobalColor incoming = lib->globalColors[i];
    // The same name with the same definition is reused; a different one
    // arrives under a free name so this document's colour is left alone.
    QString local = incoming.name; int k = 1;
    while (m_doc->globalColorIndex(local) >= 0 && m_doc->globalColors[m_doc->globalColorIndex(local)] != GlobalColor{local, incoming.color, incoming.spot})
        local = QStringLiteral("%1 %2").arg(incoming.name).arg(++k);
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(tr("Library Colour"));
    if (m_doc->globalColorIndex(local) < 0) {
        QList<GlobalColor> next = m_doc->globalColors;
        next << GlobalColor{local, incoming.color, incoming.spot};
        st->push(new SetGlobalColorsCommand(m_doc, next, tr("Library Colour")));
    }
    if (!target.isEmpty()) applyGlobalColor(local, target);
    st->endMacro();
    setStatus(tr("%1 from the %2 library%3").arg(local, library, incoming.spot ? tr(" (spot ink)") : QString()));
    return local;
}

// ── brush presets ──────────────────────────────────────────────────────

QVariantList Backend::documentBrushPresets() const { return brushPresetList(*m_doc); }

QString Backend::currentBrushPreset() const {
    const BrushSpec brush = brushFromMap(m_currentBrush);
    if (!brush.isValid()) return {};
    for (const auto &preset : m_doc->brushPresets) if (preset.brush == brush) return preset.name;
    for (const auto &preset : builtInBrushPresets()) if (preset.brush == brush) return preset.name;
    return {};
}

QString Backend::currentBrushPreview() const { return brushThumb(*m_doc, brushFromMap(m_currentBrush), brushColor()); }

QVariantMap Backend::brushToolChoices() const {
    // The tool's pickers need names, not thumbnail renders and instance counts.
    QVariantList symbols, presets;
    for (auto it = m_doc->symbols.cbegin(); it != m_doc->symbols.cend(); ++it)
        symbols << QVariantMap{{QStringLiteral("id"), it.key()}, {QStringLiteral("name"), it->name().isEmpty() ? it.key() : it->name()}};
    for (const auto &p : m_doc->brushPresets)
        presets << QVariantMap{{QStringLiteral("name"), p.name}, {QStringLiteral("available"), brushAvailable(*m_doc, p.brush)}, {QStringLiteral("builtIn"), false}};
    for (const auto &p : builtInBrushPresets())
        if (m_doc->brushPresetIndex(p.name) < 0)
            presets << QVariantMap{{QStringLiteral("name"), p.name}, {QStringLiteral("available"), true}, {QStringLiteral("builtIn"), true}};
    return {{QStringLiteral("symbols"), symbols}, {QStringLiteral("presets"), presets}};
}

QString Backend::saveBrushPreset(const QString &nameIn, bool fromTool) {
    const QString name = nameIn.trimmed();
    const BrushSpec brush = brushFromMap(fromTool ? m_currentBrush : selectionBrush());
    if (name.isEmpty() || !brushAvailable(*m_doc, brush)) { setStatus(QStringLiteral("Name a brushed selection or the current Paintbrush setup to save a preset")); return {}; }
    QList<BrushPreset> next = m_doc->brushPresets;
    const int i = m_doc->brushPresetIndex(name);
    const BrushPreset preset{name, brush};
    if (i >= 0) next[i] = preset; else next << preset;
    if (next != m_doc->brushPresets) m_doc->undoStack()->push(new SetBrushPresetsCommand(m_doc, next, QStringLiteral("Save Brush Preset")));
    setStatus(QStringLiteral("Brush preset “%1” saved — find it in Assets ▸ Brushes").arg(name));
    return name;
}

void Backend::renameBrushPreset(const QString &name, const QString &newName) {
    const int i = m_doc->brushPresetIndex(name);
    const QString trimmed = newName.trimmed();
    if (i < 0 || trimmed.isEmpty() || trimmed == name) return;
    if (m_doc->brushPresetIndex(trimmed) >= 0) { setStatus(QStringLiteral("A brush preset named “%1” already exists").arg(trimmed)); return; }
    auto next = m_doc->brushPresets; next[i].name = trimmed;
    m_doc->undoStack()->push(new SetBrushPresetsCommand(m_doc, next, QStringLiteral("Rename Brush Preset")));
}

void Backend::deleteBrushPreset(const QString &name) {
    const int i = m_doc->brushPresetIndex(name); if (i < 0) return;
    auto next = m_doc->brushPresets; next.removeAt(i);
    m_doc->undoStack()->push(new SetBrushPresetsCommand(m_doc, next, QStringLiteral("Delete Brush Preset")));
}

bool Backend::applyBrushPreset(const QString &name, bool forTool) {
    const int i = m_doc->brushPresetIndex(name);
    const BrushPreset *builtIn = i < 0 ? findBuiltInBrushPreset(name) : nullptr;
    if (i < 0 && !builtIn) return false;
    const BrushSpec brush = i >= 0 ? m_doc->brushPresets[i].brush : builtIn->brush;
    if (!brushAvailable(*m_doc, brush)) { setStatus(QStringLiteral("The source symbol for “%1” is missing").arg(name)); return false; }
    if (forTool) { setCurrentBrush(brushMap(brush)); setTool(QStringLiteral("brush")); setStatus(QStringLiteral("Paintbrush: %1").arg(name)); }
    else {
        bool canApply = false; for (const Node *n : selectedNodes()) if (brushable(n)) canApply = true;
        if (!canApply) { setStatus(QStringLiteral("Select a path to apply the brush to")); return false; }
        applyBrushSettings(brushMap(brush));
    }
    return true;
}

QString Backend::importLibraryBrush(const QString &library, const QString &name) {
    const auto lib = libraryDoc(library); if (!lib) return {};
    const int index = lib->brushPresetIndex(name); if (index < 0) return {};
    const BrushPreset preset = lib->brushPresets[index];
    const QString signature = Brushes::presetSignature(*lib, preset.brush);
    if (signature.isEmpty()) { setStatus(QStringLiteral("The source symbol for “%1” is missing").arg(name)); return {}; }
    for (const BrushPreset &p : m_doc->brushPresets)
        if (Brushes::presetSignature(*m_doc, p.brush) == signature) return p.name;
    BrushPreset copy = preset; copy.name = uniqueBrushName(*m_doc, name);
    const bool procedural = preset.brush.kind == QLatin1String("bristle");
    copy.brush.symbol = procedural ? QString() : matchingBrushArtwork(*m_doc, preset.brush, signature);
    const QString label = QStringLiteral("Import Brush Preset");
    UndoStack *st = m_doc->undoStack(); st->beginMacro(label);
    if (!procedural && copy.brush.symbol.isEmpty()) {
        const auto art = Brushes::copyArtwork(*lib, preset.brush.symbol, [&](const QString &prefix) { return m_doc->nextId(prefix); });
        copy.brush.symbol = art.symbol;
        auto symbols = m_doc->symbols; symbols.insert(art.symbols);
        auto patterns = m_doc->patterns; patterns.insert(art.patterns);
        auto clips = m_doc->clips; clips.insert(art.clips);
        if (!art.patterns.isEmpty()) st->push(new SetPatternsCommand(m_doc, patterns, label));
        if (!art.clips.isEmpty()) st->push(new SetClipsCommand(m_doc, clips, label));
        st->push(new SetSymbolsCommand(m_doc, symbols, label));
    }
    auto presets = m_doc->brushPresets; presets << copy;
    st->push(new SetBrushPresetsCommand(m_doc, presets, label));
    st->endMacro();
    setStatus(QStringLiteral("Imported brush “%1” from %2").arg(copy.name, library));
    return copy.name;
}

bool Backend::applyLibraryBrush(const QString &library, const QString &name, bool forTool) {
    if (!forTool) { bool canApply = false; for (const Node *n : selectedNodes()) if (brushable(n)) canApply = true; if (!canApply) { setStatus(QStringLiteral("Select a path to apply the brush to")); return false; } }
    const auto lib = libraryDoc(library);
    const int i = lib ? lib->brushPresetIndex(name) : -1;
    if (i < 0 || !brushAvailable(*lib, lib->brushPresets[i].brush)) { setStatus(QStringLiteral("The library has no brush named %1").arg(name)); return false; }
    if (forTool) { const QString imported = importLibraryBrush(library, name); return !imported.isEmpty() && applyBrushPreset(imported, true); }
    UndoStack *st = m_doc->undoStack(); st->beginMacro(QStringLiteral("Library Brush"));
    const QString imported = importLibraryBrush(library, name);
    const bool applied = !imported.isEmpty() && applyBrushPreset(imported, forTool);
    st->endMacro();
    return applied;
}

// ── global colours ──────────────────────────────────────────

namespace {
std::vector<Node *> everyStyledNode(Document *doc) {
    std::vector<Node *> all; doc->root()->collect(all);
    for (const SymbolDef &d : doc->symbols) if (d.content) { all.push_back(d.content.get());d.content->collect(all); }
    for (const PatternDef &d : doc->patterns) if (d.content) { all.push_back(d.content.get());d.content->collect(all); }
    for (const ClipDef &d : doc->clips) if (d.content) { all.push_back(d.content.get());d.content->collect(all); }
    return all;
}
template<class Props, class Visitor>
void visitStyledPaints(Props &props, Visitor visit) {
    visit(props.style.fill); visit(props.style.stroke.paint);
    for (auto &row : props.style.extras) visit(row.activePaint());
    for (auto &part : props.overrides) {
        if (part.fill) visit(*part.fill);
        if (part.stroke) visit(*part.stroke);
    }
}
bool usesGradientInk(Document *doc, const QString &name, bool sourceOnly = false) {
    for (const Node *node : everyStyledNode(doc)) {
        bool found = false;
        visitStyledPaints(*node, [&](const Paint &paint) {
            if ((!sourceOnly || !paint.pdfSource.isEmpty())
                && PdfBlend::processGradientNames(paint,doc->defsXml).contains(name)) found = true;
        });
        if (found) return true;
    }
    return false;
}
template<class Change>
bool validateMixedGradientChange(Document *doc,const QString &name,Change change,bool includeLegacy=false) {
    const PdfBlend::Colors colors(doc->defsXml);
    for (const Node *node:everyStyledNode(doc)) {
        bool valid=true;
        visitStyledPaints(*node,[&](const Paint &paint) {
            if (!paint.isGradient() || paint.pdfSource.isEmpty()
                || !PdfBlend::processGradientNames(paint,doc->defsXml).contains(name)) return;
            if (!includeLegacy && PdfBlend::readInkGradient(paint,colors).stops.isEmpty()) return;
            Paint candidate=paint;if (!change(candidate)) valid=false;
        });
        if (!valid) return false;
    }
    return true;
}
bool usesMixedInk(Document *doc,const QString &name) {
    for(Node *node:everyStyledNode(doc)) {
        if(PdfDeviceN::paint(node->style.fill).names.contains(name)||PdfDeviceN::paint(node->style.stroke.paint).names.contains(name))return true;
        for(const auto &row:node->style.extras)if(PdfDeviceN::paint(row.activePaint()).names.contains(name))return true;
        for(const auto &part:node->overrides)if((part.fill&&PdfDeviceN::paint(*part.fill).names.contains(name))||(part.stroke&&PdfDeviceN::paint(*part.stroke).names.contains(name)))return true;
        if(PdfDeviceN::image(node).names.contains(name))return true;
    }
    return false;
}
}

int Backend::globalColorUses(const QString &name) const {
    int n = 0;
    const auto used=[&](const Paint &paint){return paint.global==name||PdfDeviceN::paint(paint).names.contains(name)||PdfBlend::processGradientNames(paint,m_doc->defsXml).contains(name);};
    for (Node *x : everyStyledNode(m_doc)) {
        n+=used(x->style.fill);n+=used(x->style.stroke.paint);n+=PdfDeviceN::image(x).names.contains(name);
        for(const auto &row:x->style.extras)n+=used(row.activePaint());
        for(const auto &part:x->overrides){if(part.fill)n+=used(*part.fill);if(part.stroke)n+=used(*part.stroke);}
    }
    return n;
}

QVariantList Backend::globalColors() const {
    QVariantList out;
    for (const GlobalColor &g : m_doc->globalColors) out << QVariantMap{{QStringLiteral("name"), g.name}, {QStringLiteral("color"), g.color}, {QStringLiteral("spot"), g.spot}, {QStringLiteral("uses"), globalColorUses(g.name)}};
    return out;
}

QString Backend::addGlobalColor(const QString &nameIn, const QColor &colorIn) {
    QColor c = colorIn.isValid() ? colorIn : currentPaint(true).representative();
    QString base = nameIn.trimmed().isEmpty() ? c.name(QColor::HexRgb).toUpper() : nameIn.trimmed();
    QString name = base; int k = 1;
    while (m_doc->globalColorIndex(name) >= 0) name = QStringLiteral("%1 %2").arg(base).arg(++k);
    QList<GlobalColor> next = m_doc->globalColors;
    next << GlobalColor{name, c};
    m_doc->undoStack()->push(new SetGlobalColorsCommand(m_doc, next, QStringLiteral("New Global Colour")));
    return name;
}

void Backend::setGlobalColor(const QString &name, const QColor &color) {
    const int i = m_doc->globalColorIndex(name);
    if (i < 0 || !color.isValid() || m_doc->globalColors[i].color==color) return;
    if (usesGradientInk(m_doc,name)) for (double value : {double(color.redF()),double(color.greenF()),double(color.blueF())}) {
        if (!std::isfinite(value) || value<0 || value>1) {
            emit error(tr("Choose a colour within the supported RGB range.")); return;
        }
    }
    if(usesMixedInk(m_doc,name)){emit error(tr("This ink belongs to an imported colour mixture. Its colour recipe is retained for printing. Replace the object's colour to change the mixture."));return;}
    if (!validateMixedGradientChange(m_doc,name,[&](Paint &paint){return PdfBlend::updateProcessGradient(paint,name,color,false,m_doc->defsXml);})) {
        emit error(tr("This gradient cannot retain its source ink recipe with that colour."));return;
    }
    QList<GlobalColor> next = m_doc->globalColors;
    next[i].color = color;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Global Colour"));
    st->push(new SetGlobalColorsCommand(m_doc, next, QStringLiteral("Global Colour")));
    const auto follow = [&](NodeProps &props) {
        bool changed = false;
        const auto paint = [&](Paint &p) {
            if (p.kind == Paint::Color && p.global == name && p.color != color) {
                if (!PdfBlend::recolorProcess(p,color,m_doc->defsXml)) p.color=color;
                changed = true;
            }
            changed |= PdfBlend::updateProcessGradient(p,name,color,false,m_doc->defsXml);
        };
        paint(props.style.fill); paint(props.style.stroke.paint);
        for (auto &item : props.style.extras) paint(item.activePaint());
        for (auto &part : props.overrides) {
            if (part.fill) paint(*part.fill);
            if (part.stroke) paint(*part.stroke);
        }
        return changed;
    };
    std::vector<Node *> tree;
    m_doc->root()->collect(tree);
    for (Node *node : tree) {
        const auto before = node->props(); auto after = before;
        if (follow(after)) st->push(new SetPropsCommand(m_doc,node->id,before,after,QStringLiteral("Global Colour")));
    }
    const auto followDefinitions = [&](auto &definitions) {
        bool changed = false;
        for (auto &definition : definitions) if (definition.content) {
            auto copy = definition.deepCopy();
            std::vector<Node *> nodes{copy.content.get()}; copy.content->collect(nodes);
            bool modified = false;
            for (Node *node : nodes) { auto props=node->props(); if (follow(props)) {node->setProps(props);modified=true;} }
            if (modified) { definition=copy; changed=true; }
        }
        return changed;
    };
    auto symbols=m_doc->symbols;
    if (followDefinitions(symbols)) st->push(new SetSymbolsCommand(m_doc,symbols,QStringLiteral("Global Colour")));
    auto patterns=m_doc->patterns;
    if (followDefinitions(patterns)) st->push(new SetPatternsCommand(m_doc,patterns,QStringLiteral("Global Colour")));
    auto clips=m_doc->clips;
    if (followDefinitions(clips)) st->push(new SetClipsCommand(m_doc,clips,QStringLiteral("Global Colour")));
    st->endMacro();
    emit appearanceChanged();
}

void Backend::renameGlobalColor(const QString &name, const QString &newNameIn) {
    const int i = m_doc->globalColorIndex(name);
    const QString newName = newNameIn.trimmed();
    if (i < 0 || newName.isEmpty() || newName == name || m_doc->globalColorIndex(newName) >= 0) return;
    if (newName.toUtf8().size()>512 && usesGradientInk(m_doc,name)) {
        emit error(tr("Choose a gradient ink name of at most 512 UTF-8 bytes.")); return;
    }
    if(usesMixedInk(m_doc,name)&&(QStringList{"None","All","Cyan","Magenta","Yellow","Black"}.contains(newName)||newName.toUtf8().size()>127)){emit error(tr("Choose an ink name of at most 127 UTF-8 bytes, distinct from the reserved process ink names."));return;}
    if (!validateMixedGradientChange(m_doc,name,[&](Paint &paint){return PdfBlend::renameGradientInk(paint,name,newName,m_doc->defsXml);})) {
        emit error(tr("Choose a distinct gradient ink name that is not a reserved process ink name."));return;
    }
    QList<GlobalColor> next = m_doc->globalColors;
    next[i].name = newName;
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Rename Global Colour"));
    st->push(new SetGlobalColorsCommand(m_doc, next, QStringLiteral("Rename Global Colour")));
    const QString renamed=PdfBlend::renamedInkDefinitions(m_doc->defsXml,name,newName);
    if(renamed!=m_doc->defsXml){
        class RenameInkDefinition final:public QUndoCommand {Document *doc;QString before,after;public:RenameInkDefinition(Document *d,const QString &next):doc(d),before(d->defsXml),after(next){}void undo()override{doc->defsXml=before;doc->notifyStructureChanged();}void redo()override{doc->defsXml=after;doc->notifyStructureChanged();}};
        st->push(new RenameInkDefinition(m_doc,renamed));
    }
    const auto renameProps=[&](NodeProps &after) {
        bool ch=false;
        for (Paint *p : {&after.style.fill, &after.style.stroke.paint}) if (p->global == name) { p->global = newName; ch = true; }
        for (AppearanceItem &it : after.style.extras) if (it.activePaint().global == name) { it.activePaint().global = newName; ch = true; }
        const auto rename=[&](Paint &paint) {
            ch |= PdfBlend::renameGradientInk(paint,name,newName,m_doc->defsXml);
            for (auto &stop : paint.stops) if (stop.hasInk() && stop.ink->name == name) {
                auto ink = std::make_shared<GradientInk>(*stop.ink); ink->name = newName;
                stop.ink = std::move(ink); ch = true;
            }
            const auto changed = PdfBlend::renameInkData(paint.pdfSource,name,newName);
            if (changed != paint.pdfSource) { paint.pdfSource = changed; ch = true; }
        };
        rename(after.style.fill);rename(after.style.stroke.paint);for(auto &row:after.style.extras)rename(row.activePaint());
        for(auto &part:after.overrides){if(part.fill){if(part.fill->global==name){part.fill->global=newName;ch=true;}rename(*part.fill);}if(part.stroke){if(part.stroke->global==name){part.stroke->global=newName;ch=true;}rename(*part.stroke);}}
        const QString image=after.extraAttrs.value("omavector:pdf-image-source"),changedImage=PdfBlend::renameInkData(image,name,newName);if(image!=changedImage){after.extraAttrs["omavector:pdf-image-source"]=changedImage;ch=true;}
        return ch;
    };
    std::vector<Node *> tree; m_doc->root()->collect(tree);
    for(Node *n:tree) {
        const auto before=n->props();auto after=before;
        if(renameProps(after))st->push(new SetPropsCommand(m_doc,n->id,before,after,QStringLiteral("Rename Global Colour")));
    }
    const auto renameDefinitions=[&](auto &definitions) {
        bool changed=false;
        for(auto &definition:definitions)if(definition.content) {
            auto copy=definition.deepCopy();std::vector<Node*> nodes{copy.content.get()};copy.content->collect(nodes);bool modified=false;
            for(Node *node:nodes) {auto props=node->props();if(renameProps(props)){node->setProps(props);modified=true;}}
            if(modified){definition=copy;changed=true;}
        }
        return changed;
    };
    auto symbols=m_doc->symbols;if(renameDefinitions(symbols))st->push(new SetSymbolsCommand(m_doc,symbols,QStringLiteral("Rename Global Colour")));
    auto patterns=m_doc->patterns;if(renameDefinitions(patterns))st->push(new SetPatternsCommand(m_doc,patterns,QStringLiteral("Rename Global Colour")));
    auto clips=m_doc->clips;if(renameDefinitions(clips))st->push(new SetClipsCommand(m_doc,clips,QStringLiteral("Rename Global Colour")));
    st->endMacro();
}

void Backend::deleteGlobalColor(const QString &name) {
    const int i = m_doc->globalColorIndex(name);
    if (i < 0) return;
    if(usesMixedInk(m_doc,name)){emit error(tr("This ink is used by an imported colour mixture. Replace the object's colour before deleting the ink."));return;}
    if (!validateMixedGradientChange(m_doc,name,[&](Paint &paint){return PdfBlend::updateProcessGradient(paint,name,QColor(),true,m_doc->defsXml);})) {
        emit error(tr("This gradient cannot resolve the ink into its source process colours."));return;
    }
    QList<GlobalColor> next = m_doc->globalColors;
    next.removeAt(i);
    UndoStack *st = m_doc->undoStack();
    st->beginMacro(QStringLiteral("Delete Global Colour"));
    st->push(new SetGlobalColorsCommand(m_doc, next, QStringLiteral("Delete Global Colour")));
    const auto unlink = [&](NodeProps &after) {
        bool changed = false;
        const auto detach = [&](Paint &paint) {
            changed |= PdfBlend::updateProcessGradient(paint,name,QColor(),true,m_doc->defsXml);
            if (paint.global != name)
                return;
            if (PdfBlend::detachProcess(paint)) { changed=true; return; }
            // Resolve the tint before removing the link. The retained source
            // describes this displayed colour, so printing can keep its recipe.
            if (paint.kind == Paint::Color)
                paint.color = paint.inkColor();
            paint.global.clear();
            paint.inkTint = 1;
            paint.inkPreview = QColor();
            changed = true;
        };
        detach(after.style.fill);
        detach(after.style.stroke.paint);
        for (AppearanceItem &item : after.style.extras)
            detach(item.activePaint());
        for (auto &part : after.overrides) {
            if (part.fill) detach(*part.fill);
            if (part.stroke) detach(*part.stroke);
        }
        return changed;
    };
    std::vector<Node *> tree; m_doc->root()->collect(tree);
    for (Node *n : tree) {
        const NodeProps before = n->props(); NodeProps after = before;
        if (unlink(after)) st->push(new SetPropsCommand(m_doc, n->id, before, after, QStringLiteral("Delete Global Colour")));
    }
    // Definitions follow the colour too (as setting and renaming it do), so
    // nothing is left pointing at a name that no longer exists.
    const auto unlinkDefinitions = [&](auto &definitions) {
        bool changed = false;
        for (auto &definition : definitions) if (definition.content) {
            auto copy = definition.deepCopy(); std::vector<Node *> nodes{copy.content.get()}; copy.content->collect(nodes); bool modified = false;
            for (Node *node : nodes) { auto props = node->props(); if (unlink(props)) { node->setProps(props); modified = true; } }
            if (modified) { definition = copy; changed = true; }
        }
        return changed;
    };
    auto symbols = m_doc->symbols; if (unlinkDefinitions(symbols)) st->push(new SetSymbolsCommand(m_doc, symbols, QStringLiteral("Delete Global Colour")));
    auto patterns = m_doc->patterns; if (unlinkDefinitions(patterns)) st->push(new SetPatternsCommand(m_doc, patterns, QStringLiteral("Delete Global Colour")));
    auto clips = m_doc->clips; if (unlinkDefinitions(clips)) st->push(new SetClipsCommand(m_doc, clips, QStringLiteral("Delete Global Colour")));
    st->endMacro();
    emit appearanceChanged();
}

void Backend::setGlobalColorSpot(const QString &name, bool spot) {
    const int i = m_doc->globalColorIndex(name);
    if (i < 0 || m_doc->globalColors[i].spot == spot) return;
    if(!spot&&usesMixedInk(m_doc,name)){emit error(tr("This ink is used by an imported colour mixture. Replace the object's colour before converting the ink to process colour."));return;}
    QList<GlobalColor> next = m_doc->globalColors;
    next[i].spot = spot;
    // Preflight every mixed recipe, including definitions and overrides. Legacy
    // process ramps still need promotion before they can acquire a spot plane.
    if (!validateMixedGradientChange(m_doc,name,[&](Paint &paint){return PdfBlend::setGradientInkSpot(paint,name,spot,m_doc->defsXml);},spot)) {
        emit error(tr("This gradient's source ink mixture cannot yet be converted to a spot colour.")); return;
    }
    const QString label = spot ? QStringLiteral("Spot Colour") : QStringLiteral("Process Colour");
    auto *stack = m_doc->undoStack(); stack->beginMacro(label);
    stack->push(new SetGlobalColorsCommand(m_doc,next,label));
    const auto follow = [&](NodeProps &props) {
        bool changed = false;
        visitStyledPaints(props,[&](Paint &paint) {
            if (!paint.isGradient()) return;
            if (!paint.pdfSource.isEmpty()) {
                const Paint before=paint;
                if (PdfBlend::setGradientInkSpot(paint,name,spot,m_doc->defsXml)) changed |= paint!=before;
                return;
            }
            for (auto &stop : paint.stops) if (stop.hasInk() && stop.ink->name==name && stop.ink->spot!=spot) {
                auto ink = std::make_shared<GradientInk>(*stop.ink); ink->spot = spot;
                stop.ink = std::move(ink); changed = true;
            }
        });
        return changed;
    };
    std::vector<Node *> nodes; m_doc->root()->collect(nodes);
    for (Node *node : nodes) {
        const auto before = node->props(); auto after = before;
        if (follow(after)) stack->push(new SetPropsCommand(m_doc,node->id,before,after,label));
    }
    const auto followDefinitions = [&](auto &definitions) {
        bool changed = false;
        for (auto &definition : definitions) if (definition.content) {
            auto copy = definition.deepCopy();
            std::vector<Node *> nodes{copy.content.get()}; copy.content->collect(nodes);
            bool modified = false;
            for (Node *node : nodes) { auto props = node->props(); if (follow(props)) { node->setProps(props); modified = true; } }
            if (modified) { definition = copy; changed = true; }
        }
        return changed;
    };
    auto symbols = m_doc->symbols; if (followDefinitions(symbols)) stack->push(new SetSymbolsCommand(m_doc,symbols,label));
    auto patterns = m_doc->patterns; if (followDefinitions(patterns)) stack->push(new SetPatternsCommand(m_doc,patterns,label));
    auto clips = m_doc->clips; if (followDefinitions(clips)) stack->push(new SetClipsCommand(m_doc,clips,label));
    stack->endMacro(); emit appearanceChanged();
}

void Backend::applyGlobalColor(const QString &name, const QString &target) {
    const int i = m_doc->globalColorIndex(name);
    if (i < 0) return;
    const auto global = m_doc->globalColors[i];
    const auto apply = [&](Paint &paint) {
        if (paint.isGradient()) {
            const int count = PdfBlend::gradientStopSamples(paint,m_doc->defsXml).size();
            return PdfBlend::bindGradientStop(paint,std::clamp(m_selectedStop,0,std::max(0,count-1)),
                                              name,global.color,global.spot,m_doc->defsXml);
        }
        const qreal opacity = paint.kind == Paint::None ? 1.0 : paint.opacity;
        paint = Paint::solid(global.color); paint.opacity = opacity; paint.global = name;
        return true;
    };
    // Validate the complete edit before publishing any object or undo step.
    // Instance parts and tool defaults follow the same target as mutatePaint.
    const auto valid = [&](Paint paint) { return apply(paint); };
    bool supported = true;
    if (partNode() || m_selection.isEmpty()) supported = valid(currentPaintFor(target));
    else for (Node *selected : selectedNodes()) {
        std::vector<Node *> nodes;
        if (selected->hasOwnStyle()) nodes.push_back(selected);
        else if (!selected->isUse()) selected->collect(nodes);
        for (Node *node : nodes) if (node->hasOwnStyle())
            if (const Paint *paint = paintSlot(node,target)) supported &= valid(*paint);
    }
    if (!supported) {
        emit error(tr("This gradient's source ink mixture cannot yet be linked to this swatch.")); return;
    }
    const QString label = QStringLiteral("Global Colour %1").arg(name);
    auto *undo = m_doc->undoStack(); undo->beginMacro(label);
    mutatePaint(target,[&](Paint &paint) { apply(paint); },label);
    if (target == QLatin1String("stroke") && !partNode())
        forEachSelectedShape([](Node *node) {
            if (!node->style.stroke.paint.isGradient() && node->style.stroke.width <= 0) node->style.stroke.width = 1;
        },QStringLiteral("Stroke"));
    undo->endMacro();
}

void Backend::unlinkGlobal(const QString &target) {
    mutatePaint(target, [&](Paint &p) {
        if (p.isGradient()) {
            const int count=PdfBlend::gradientStopSamples(p,m_doc->defsXml).size();
            PdfBlend::detachGradientStop(p,std::clamp(m_selectedStop,0,std::max(0,count-1)),m_doc->defsXml);return;
        }
        if (p.kind == Paint::Color && !p.global.isEmpty()) {
            if (PdfBlend::detachProcess(p)) return;
            p.color=p.inkColor(); p.global.clear(); p.inkTint=1; p.inkPreview=QColor();
        }
    }, QStringLiteral("Unlink Global Colour"));
}
QString Backend::paintGlobal(const QString &target) const { return paintInfo(target).value(QStringLiteral("global")).toString(); }

// ── mixed formatting ────────────────────────────────────────────────────

bool Backend::selectionHasRuns() const { const Node *n = firstSelectedText(); return n && textHead(const_cast<Node *>(n))->text.hasRuns(); }

void Backend::setEditRange(int start, int length) {
    start = std::max(0, start); length = std::max(0, length);
    if (start == m_editRangeStart && length == m_editRangeLength) return;
    m_editRangeStart = start; m_editRangeLength = length;
    m_insertionProps.reset(); m_insertionAuthoredProps.reset();
    if (m_tabParagraph >= 0) {
        const Node *n = firstSelectedText();
        if (n) { const TextData &t = textHead(const_cast<Node *>(n))->text; m_tabParagraph = t.paragraphStarts().indexOf(t.paragraphStart(start)); }
        emit tabContextChanged();
    }
    emit editRangeChanged(); emit selectionChanged();
}

bool Backend::rangeActive() const {
    if (m_editRangeLength <= 0) return false;
    const auto s = selectedNodes();
    return s.size() == 1 && s.front()->type == NodeType::Text;
}

bool Backend::formatRangeIf(const QString &key, const QVariant &value, const QString &text) {
    return formatCharacterSelection({{key, value}}, text);
}

bool Backend::formatCharacterSelection(const QVariantMap &props, const QString &label) {
    if (!rangeActive() && !m_paragraphEditContext) return false;
    const auto selected = selectedNodes();
    if (selected.size() != 1 || selected.front()->type != NodeType::Text) return false;
    Node *head = textHead(selected.front());
    const int size = int(head->text.text.size()), start = m_editRangeStart, length = m_editRangeLength;
    TextData validator;
    if (!validator.editText(0, 0, QString(), props) || start < 0 || length < 0 || start > size || length > size - start) {
        setStatus(QStringLiteral("Invalid character format or text range.")); return true;
    }
    if (!allowCharacterScaleFormat(props)) return true;
    const auto merge = [&](QVariantMap base) {
        for (auto it = props.cbegin(); it != props.cend(); ++it) {
            if (it.value().isValid() && !it.value().isNull()) base.insert(it.key(), it.value());
            else base.remove(it.key());
        }
        return base;
    };
    if (!length && start < size) {
        auto original = m_insertionProps;
        if (!original && head->text.hasNamedCharacterStyles()) original = CharacterStyles::insertionProperties(head->text, start);
        if (!original) original = head->text.propsAt(start);
        auto insertion = merge(*original);
        auto authored = m_insertionAuthoredProps.value_or(QVariantMap{});
        for (auto it = props.cbegin(); it != props.cend(); ++it) authored[it.key()] = it.value();
        std::optional<CharacterStyles::Insertion> association;
        if (head->text.hasNamedCharacterStyles()) {
            association = CharacterStyles::Insertion{};
            if (!CharacterStyles::prepareInsertion(head->text, start, 0, authored, *association)) { setStatus(QStringLiteral("Unsupported character format.")); return true; }
        }
        TextData candidate = head->text;
        candidate.terminalProps = insertion;
        if (!candidate.autoLeadingAt(size) && candidate.storedLeadingAt(size) <= 0) {
            setStatus(QStringLiteral("Manual leading must be positive.")); return true;
        }
        if (candidate.usesReferencePointLayout()) {
            // Check a placed insertion, not just a virtual terminal, because
            // a new scale boundary can split a shaped cluster. Actual input
            // is checked again when its exact edit is recorded.
            TextData probe = head->text;
            if (!probe.editText(start, 0, QStringLiteral("M"), insertion, association ? std::optional<CharacterStyles::Properties>(CharacterStyles::Properties{}) : std::nullopt, association) || !allowTextCandidate(probe)) return true;
            if (head->text.hasNamedCharacterStyles()) insertion = probe.propsAt(start);
        }
        m_insertionProps = insertion; m_insertionAuthoredProps = authored;
        emit selectionChanged(); emit appearanceChanged(); return true;
    }
    const NodeProps before = head->props(); NodeProps after = before;
    if (length) { if (!after.text.applyRun(start, length, props)) { setStatus(QStringLiteral("Unsupported character format.")); return true; } }
    else {
        after.text.terminalProps = merge(after.text.terminalCharacterProps());
        if (after.text.hasNamedCharacterStyles()) {
            CharacterStyles::Insertion insertion;
            if (!CharacterStyles::prepareInsertion(before.text, start, 0, props, insertion)) { setStatus(QStringLiteral("Unsupported character format.")); return true; }
            after.text.characterStyleBindings.terminal() = insertion.association;
            if (!CharacterStyles::project(after.text)) { setStatus(QStringLiteral("Unsupported character format.")); return true; }
        }
        if (!after.text.autoLeadingAt(size) && after.text.storedLeadingAt(size) <= 0) {
            setStatus(QStringLiteral("Manual leading must be positive.")); return true;
        }
    }
    retainReferencePointLayout(before.text, after.text);
    if (!allowTextCandidate(after.text)) return true;
    if (after != before) m_doc->undoStack()->push(new SetPropsCommand(m_doc, head->id, before, after, label));
    emit selectionChanged(); emit appearanceChanged(); return true;
}

QVariantMap Backend::insertionFormat() const { return m_insertionProps.value_or(QVariantMap()); }

void Backend::formatRange(int start, int length, const QVariantMap &props) {
    const auto s = selectedNodes();
    if (s.size() != 1 || s.front()->type != NodeType::Text) return;
    if (!TextData::validCharacterScaleProperties(props, true)) { setStatus(QStringLiteral("Invalid character scale.")); return; }
    if (!allowCharacterScaleFormat(props)) return;
    Node *head = textHead(s.front());
    const NodeProps before = head->props(); NodeProps after = before;
    after.text.applyRun(start, length, props);
    if (!allowTextCandidate(after.text)) return;
    if (after != before) m_doc->undoStack()->push(new SetPropsCommand(m_doc, head->id, before, after, QStringLiteral("Format Characters")));
    emit selectionChanged(); emit appearanceChanged();
}

QVariantMap Backend::rangeFormat(int index) const {
    const auto s = selectedNodes();
    if (s.size() != 1 || s.front()->type != NodeType::Text) return {};
    if (m_insertionProps && m_paragraphEditContext && index == m_editRangeStart) return *m_insertionProps;
    const auto &text = textHead(s.front())->text;
    if (text.hasNamedCharacterStyles() && m_paragraphEditContext && !m_editRangeLength && index == m_editRangeStart) return characterQueryProperties(text);
    return index == text.text.size() ? text.terminalCharacterProps() : text.propsAt(index);
}

void Backend::clearRangeFormat(int start, int length) {
    const auto s = selectedNodes();
    if (s.size() != 1 || s.front()->type != NodeType::Text) return;
    Node *head = textHead(s.front());
    const NodeProps before = head->props(); NodeProps after = before;
    if (!length && start == after.text.text.size() && after.text.hasNamedCharacterStyles()) {
        after.text.terminalProps.reset();
        if (!after.text.clearCharacterProperties(start, 0)) return;
    } else if (!after.text.clearRuns(start, length)) return;
    if (!allowTextCandidate(after.text)) return;
    if (after != before) m_doc->undoStack()->push(new SetPropsCommand(m_doc, head->id, before, after, QStringLiteral("Plain Characters")));
    emit selectionChanged(); emit appearanceChanged();
}

void Backend::clearAllRuns() { forEachSelectedText([](TextData &t) {
    t.clearRuns(0, int(t.text.size()));
    if (t.hasNamedCharacterStyles()) { t.terminalProps.reset(); t.clearCharacterProperties(int(t.text.size()), 0); }
    else t.terminalProps.reset();
}, QStringLiteral("Plain Text")); }

void Backend::toggleRangeBold() {
    if (!rangeActive()) return;
    const QVariantMap at = rangeFormat(m_editRangeStart);
    const Node *head = textHead(selectedNodes().front());
    const int cur = at.contains(QStringLiteral("weight")) ? at.value(QStringLiteral("weight")).toInt() : head->text.weight;
    formatRange(m_editRangeStart, m_editRangeLength, QVariantMap{{QStringLiteral("weight"), cur >= 600 ? 400 : 700}});
}
void Backend::toggleRangeItalic() {
    if (!rangeActive()) return;
    const QVariantMap at = rangeFormat(m_editRangeStart);
    const Node *head = textHead(selectedNodes().front());
    const bool cur = at.contains(QStringLiteral("italic")) ? at.value(QStringLiteral("italic")).toBool() : head->text.italic;
    formatRange(m_editRangeStart, m_editRangeLength, QVariantMap{{QStringLiteral("italic"), !cur}});
}
void Backend::toggleRangeUnderline() {
    if (!rangeActive()) return;
    const QVariantMap at = rangeFormat(m_editRangeStart);
    const bool cur = at.value(QStringLiteral("decoration")).toString().contains(QLatin1String("underline"));
    formatRange(m_editRangeStart, m_editRangeLength, QVariantMap{{QStringLiteral("decoration"), cur ? QVariant() : QVariant(QStringLiteral("underline"))}});
}

// ── slices ──────────────────────────────────────────────────

QVariantList Backend::sliceList() const {
    QVariantList out; int i = 0;
    for (const Slice &sl : m_doc->slices) out << QVariantMap{{QStringLiteral("index"), i++}, {QStringLiteral("id"), sl.id}, {QStringLiteral("name"), sl.name}, {QStringLiteral("x"), sl.rect.x()}, {QStringLiteral("y"), sl.rect.y()}, {QStringLiteral("width"), sl.rect.width()}, {QStringLiteral("height"), sl.rect.height()}};
    return out;
}
void Backend::setShowSelfIntersections(bool b) { if (b == m_showSelfIntersections) return; m_showSelfIntersections = b; emit viewChanged(); }

QVariantList Backend::selfIntersections() const {
    QVariantList out;
    for (const Node *n : selectedNodes()) {
        std::vector<Node *> all{const_cast<Node *>(n)}; const_cast<Node *>(n)->collect(all);
        for (const Node *m : all) {
            if (m->type != NodeType::Path) continue;
            const QTransform t = m->worldTransform();
            for (const QPointF &x : Geometry::selfIntersections(m->path.toPainterPath())) out << t.map(x);
        }
    }
    return out;
}

int Backend::repairSelfIntersections() {
    CommandScope recording(this, QStringLiteral("repairSelfIntersections"), {});
    int repaired = 0, open = 0;
    forEachSelectedShape([&](Node *n) {
        if (n->type != NodeType::Path || Geometry::selfIntersections(n->path.toPainterPath()).isEmpty()) return;
        for (const SubPath &sp : n->path.subs) if (!sp.closed) { ++open; return; }   // a stroke that crosses itself is not a fault
        QPainterPath pp = n->path.toPainterPath();
        pp.setFillRule(n->style.fillRule);
        const PathData clean = PathData::fromPainterPath(Geometry::simplified(pp));
        if (clean.anchorCount() < 3) return;
        n->path = clean;
        n->style.fillRule = Qt::WindingFill;   // the outline no longer relies on the rule
        ++repaired;
    }, QStringLiteral("Repair Self-Intersections"));
    if (repaired == 0 && open == 0) setStatus(QStringLiteral("No self-intersections in the selection"));
    else setStatus(open ? QStringLiteral("Repaired %1 path(s); %2 open path(s) left as drawn").arg(repaired).arg(open) : QStringLiteral("Repaired %1 path(s)").arg(repaired));
    return repaired;
}

void Backend::setShowSlices(bool b) { if (b == m_showSlices) return; m_showSlices = b; emit viewChanged(); emit sceneChanged(); }

QString Backend::addSlice(qreal x, qreal y, qreal w, qreal h, const QString &name) {
    if (!allFinite({x, y, w, h}) || w <= 0 || h <= 0) return {};
    QList<Slice> next = m_doc->slices;
    Slice sl;
    sl.id = m_doc->nextId(QStringLiteral("slice"));
    sl.name = name.trimmed().isEmpty() ? QStringLiteral("Slice %1").arg(next.size() + 1) : name.trimmed();
    sl.rect = QRectF(x, y, w, h);
    next << sl;
    m_doc->undoStack()->push(new SetSlicesCommand(m_doc, next, QStringLiteral("New Slice")));
    if (!m_showSlices) setShowSlices(true);
    return sl.id;
}
QString Backend::makeSliceFromSelection(const QString &name) {
    const QRectF b = selectionBounds();
    if (b.isEmpty()) { setStatus(QStringLiteral("Select something to slice around")); return {}; }
    // Whole pixels, so an export lands on the pixel grid.
    const QRectF r(std::floor(b.x()), std::floor(b.y()), std::ceil(b.right()) - std::floor(b.x()), std::ceil(b.bottom()) - std::floor(b.y()));
    const QString fallback = selectedCount() == 1 ? selectionName() : QString();
    return addSlice(r.x(), r.y(), r.width(), r.height(), name.isEmpty() ? fallback : name);
}
void Backend::renameSlice(int i, const QString &name) { if (i < 0 || i >= m_doc->slices.size() || name.trimmed().isEmpty()) return; QList<Slice> next = m_doc->slices; next[i].name = name.trimmed(); m_doc->undoStack()->push(new SetSlicesCommand(m_doc, next, QStringLiteral("Rename Slice"))); }
void Backend::setSliceRect(int i, qreal x, qreal y, qreal w, qreal h) { if (i < 0 || i >= m_doc->slices.size() || !allFinite({x, y, w, h}) || w <= 0 || h <= 0) return; QList<Slice> next = m_doc->slices; next[i].rect = QRectF(x, y, w, h); m_doc->undoStack()->push(new SetSlicesCommand(m_doc, next, QStringLiteral("Slice Bounds"))); }
void Backend::deleteSlice(int i) { if (i < 0 || i >= m_doc->slices.size()) return; QList<Slice> next = m_doc->slices; next.removeAt(i); m_doc->undoStack()->push(new SetSlicesCommand(m_doc, next, QStringLiteral("Delete Slice"))); }
void Backend::clearSlices() { if (m_doc->slices.isEmpty()) return; m_doc->undoStack()->push(new SetSlicesCommand(m_doc, {}, QStringLiteral("Delete All Slices"))); }

// ── transform dialogs and blend ─────────────────────────────────────────

bool Backend::transformSelection(const QString &kind, qreal a, qreal b, bool copy) {
    if (!QStringList{QStringLiteral("rotate"), QStringLiteral("scale"), QStringLiteral("reflect"), QStringLiteral("shear")}.contains(kind)) {
        setStatus(tr("Unknown transform “%1”: use rotate, scale, reflect or shear.").arg(kind)); return false;
    }
    CommandScope recording(this, QStringLiteral("transformSelection"), {QVariant::fromValue(kind), QVariant::fromValue(a), QVariant::fromValue(b), QVariant::fromValue(copy)});
    if (m_selection.isEmpty()) return true;   // nothing selected: a no-op, as for other selection commands
    UndoStack *st = m_doc->undoStack();
    const QString label = kind == QLatin1String("rotate") ? QStringLiteral("Rotate") : kind == QLatin1String("scale") ? QStringLiteral("Scale") : kind == QLatin1String("reflect") ? QStringLiteral("Reflect") : QStringLiteral("Shear");
    st->beginMacro(copy ? label + QStringLiteral(" Copy") : label);
    const QPointF c = transformPivot();   // before the copy: a new selection clears the point
    if (copy) duplicateSelection();
    QTransform t;
    t.translate(c.x(), c.y());
    if (kind == QLatin1String("rotate")) t.rotate(a);
    else if (kind == QLatin1String("scale")) t.scale(std::max<qreal>(a, 0.01) / 100.0, std::max<qreal>(b > 0 ? b : a, 0.01) / 100.0);
    else if (kind == QLatin1String("reflect")) { t.rotate(a); t.scale(1, -1); t.rotate(-a); }
    else if (kind == QLatin1String("shear")) t.shear(std::tan(qDegreesToRadians(std::clamp<qreal>(a, -89, 89))), std::tan(qDegreesToRadians(std::clamp<qreal>(b, -89, 89))));
    t.translate(-c.x(), -c.y());
    beginEdit(copy); setEditTransform(t); endEdit(label);
    st->endMacro();
    return true;
}

namespace {
// `count` points at equal length steps along a path, starting where it is
// closest to `near` so two shapes blend without a twist.
QList<QPointF> resampled(const QPainterPath &p, int count, const QPointF &near) {
    QList<QPointF> out;
    const qreal len = p.length();
    if (len <= 0 || count < 2) return out;
    qreal bestT = 0, bestD = std::numeric_limits<qreal>::max();
    for (int i = 0; i < 64; ++i) { const qreal t = i / 64.0; const qreal d = QLineF(near, p.pointAtPercent(p.percentAtLength(t * len))).length(); if (d < bestD) { bestD = d; bestT = t; } }
    for (int i = 0; i < count; ++i) { const qreal t = std::fmod(bestT + qreal(i) / count, 1.0); out << p.pointAtPercent(p.percentAtLength(t * len)); }
    return out;
}
QColor lerp(const QColor &a, const QColor &b, qreal u) { return QColor::fromRgbF(a.redF() + (b.redF() - a.redF()) * u, a.greenF() + (b.greenF() - a.greenF()) * u, a.blueF() + (b.blueF() - a.blueF()) * u, a.alphaF() + (b.alphaF() - a.alphaF()) * u); }
}

QString Backend::blendSelection(int steps) {
    std::vector<Node *> shapes;
    for (const QString &id : m_selection) { Node *n = m_doc->find(id); if (n && n->hasOwnStyle() && n->type != NodeType::Image && n->type != NodeType::Text) shapes.push_back(n); }
    if (shapes.size() != 2) { setStatus(QStringLiteral("Blend needs exactly two shapes")); return {}; }
    return blendNodes(shapes[0]->id, shapes[1]->id, steps);
}

QString Backend::blendNodes(const QString &firstId, const QString &secondId, int steps) {
    Node *a = m_doc->find(firstId), *b = m_doc->find(secondId);
    if (!a || !b || a == b || !a->hasOwnStyle() || !b->hasOwnStyle()
        || a->type == NodeType::Image || a->type == NodeType::Text
        || b->type == NodeType::Image || b->type == NodeType::Text) {
        setStatus(QStringLiteral("Blend needs two distinct vector shapes"));
        return {};
    }
    steps = std::clamp(steps, 1, 200);
    const QPainterPath pa = a->worldPath(), pb = b->worldPath();
    if (pa.isEmpty() || pb.isEmpty()) return {};
    const int count = std::max(48, std::max(a->path.anchorCount(), b->path.anchorCount()) * 6);
    // Corresponding points sit in the same direction from each shape's centre,
    // and both outlines run the same way round, so steps never cross the interior.
    const QPointF startA = pa.pointAtPercent(0), startB = pb.boundingRect().center() + (startA - pa.boundingRect().center());
    const QList<QPointF> A = resampled(pa, count, startA);
    QList<QPointF> B = resampled(pb, count, startB);
    if (A.size() != B.size()) return {};
    auto signedArea = [](const QList<QPointF> &pts) { qreal s = 0; for (int i = 0; i < pts.size(); ++i) { const QPointF &p = pts[i], &q = pts[(i + 1) % pts.size()]; s += p.x() * q.y() - q.x() * p.y(); } return s; };
    if ((signedArea(A) < 0) != (signedArea(B) < 0)) { std::reverse(B.begin() + 1, B.end()); }
    const bool closed = true;
    auto g = std::make_unique<Node>(NodeType::Group);
    g->name = QStringLiteral("Blend");
    const QTransform parentInv = a->parent ? a->parent->worldTransform().inverted() : QTransform();
    for (int s = 1; s <= steps; ++s) {
        const qreal u = qreal(s) / (steps + 1);
        QList<QPointF> pts;
        for (int i = 0; i < A.size(); ++i) pts << parentInv.map(A[i] + (B[i] - A[i]) * u);
        auto n = std::make_unique<Node>(NodeType::Path);
        n->id = m_doc->nextId(QStringLiteral("path"));
        n->path = PathData::fromPolyline(pts, closed, 0.6, true);
        n->style = a->style;
        n->style.effects.clear(); n->style.extras.clear();
        if (a->style.fill.kind == Paint::Color && b->style.fill.kind == Paint::Color) n->style.fill.color = lerp(a->style.fill.color, b->style.fill.color, u);
        if (a->style.stroke.paint.kind == Paint::Color && b->style.stroke.paint.kind == Paint::Color) n->style.stroke.paint.color = lerp(a->style.stroke.paint.color, b->style.stroke.paint.color, u);
        n->style.stroke.width = a->style.stroke.width + (b->style.stroke.width - a->style.stroke.width) * u;
        n->style.opacity = a->style.opacity + (b->style.opacity - a->style.opacity) * u;
        n->name = QStringLiteral("Step %1").arg(s);
        g->appendChild(std::move(n));
    }
    auto *ins = new InsertNodeCommand(m_doc, a->parent->id, a->indexInParent() + 1, std::move(g), QStringLiteral("Blend"));
    const QString gid = ins->nodeId();
    m_doc->undoStack()->push(ins);
    setSelection({gid});
    setStatus(QStringLiteral("%1 blend step(s) between %2 and %3").arg(steps).arg(a->displayName(), b->displayName()));
    return gid;
}

// ── colour management ───────────────────────────────────────

QVariantMap Backend::colorSettings() const {
    return {{QStringLiteral("config"), m_doc->colorConfig}, {QStringLiteral("hash"), m_doc->colorConfigHash},
        {QStringLiteral("installedHash"), OmaColor::fingerprint()}, {QStringLiteral("version"), OmaColor::version()},
        {QStringLiteral("workingSpace"), m_doc->colorProfile}, {QStringLiteral("error"), colorError()}};
}
QString Backend::colorError() const { return OmaColor::validate(m_doc->colorConfig, m_doc->colorProfile, m_doc->colorConfigHash); }
QStringList Backend::colorAssetErrors() const {
    QStringList errors;
    if (!colorError().isEmpty()) return {colorError()};
    const QString base = m_doc->resourceBaseDir();
    std::function<void(const Node *)> check = [&](const Node *n) {
        if (!n) return;
        if (n->type == NodeType::Image) {
            const QString message = SceneRenderer::imageColorError(n->href, base, OmaColor::linearSpace(m_doc->colorProfile));
            if (!message.isEmpty()) errors << tr("Image %1: %2").arg(n->displayName(), message);
        }
        for (const auto &child : n->children) check(child.get());
    };
    check(m_doc->baseRoot());
    for (const auto &d : m_doc->symbols) check(d.content.get());
    for (const auto &d : m_doc->patterns) check(d.content.get());
    for (const auto &d : m_doc->clips) if (!d.isMask) check(d.content.get());
    errors.removeDuplicates(); return errors;
}
QColor Backend::displayColor(const QColor &color) const {
    try { return OmaColor::displayColor(color, m_doc->colorProfile); } catch (const std::exception &) { return color; }
}
bool Backend::applyColorSettings(const QString &workingSpace) {
    if (m_doc->isolating()) { emit error(tr("Finish editing the symbol, pattern or mask before changing document colour settings.")); return false; }
    if (!OmaColor::workingSpaces().contains(workingSpace)) { emit error(tr("Unsupported working colour space.")); return false; }
    struct ColorCommand : QUndoCommand {
        Document *doc; QString beforeSpace, beforeConfig, beforeHash, afterSpace, hash; std::shared_ptr<QString> failure;
        ColorCommand(Document *d, const QString &space, std::shared_ptr<QString> problem) : QUndoCommand(QObject::tr("Colour Settings")), doc(d), beforeSpace(d->colorProfile), beforeConfig(d->colorConfig), beforeHash(d->colorConfigHash), afterSpace(space), hash(OmaColor::fingerprint()), failure(std::move(problem)) {}
        void apply(const QString &space, const QString &config, const QString &fingerprint) { failure->clear(); if (!doc->setColorContext(space, config, fingerprint, failure.get())) setObsolete(true); }
        void undo() override { apply(beforeSpace, beforeConfig, beforeHash); }
        void redo() override { apply(afterSpace, QString::fromLatin1(OmaColor::ConfigId), hash); }
    };
    if (workingSpace == m_doc->colorProfile && m_doc->colorConfig == QLatin1String(OmaColor::ConfigId) && m_doc->colorConfigHash == OmaColor::fingerprint()) return true;
    auto failure = std::make_shared<QString>();
    m_doc->undoStack()->push(new ColorCommand(m_doc, workingSpace, failure));
    if (!failure->isEmpty()) { emit error(*failure); return false; }
    setStatus(tr("Oma Design v2 · %1 assigned. Colour numbers are preserved.").arg(workingSpace)); emit sceneChanged(); return true;
}

QStringList Backend::colorProfiles() { return ColorProof::profiles(); }
void Backend::setColorProfile(const QString &p) {
    if (m_doc->isolating()) { setStatus(tr("Finish editing the symbol, pattern or mask before changing document colour settings.")); return; }
    if (!ColorProof::profiles().contains(p) || p == m_doc->colorProfile) return;
    m_doc->undoStack()->push(new SetColorProfileCommand(m_doc, p, QStringLiteral("Colour Profile")));
    if (m_doc->colorProfile != p) { setStatus(tr("The colour profile could not resolve the document’s named text formatting.")); return; }
    setStatus(QStringLiteral("Document colours are now %1 — exports carry the profile").arg(p));
    emit sceneChanged();
}
void Backend::setOverprintPreview(bool enabled) { if (m_overprintPreview == enabled) return; m_overprintPreview = enabled; emit viewChanged(); emit sceneChanged(); }
void Backend::setProofMode(const QString &m) { const QString v = m == QLatin1String("srgb") || m == QLatin1String("gray") || m == QLatin1String("cmyk") ? m : QStringLiteral("off"); if (v == m_proofMode) return; m_proofMode = v; emit viewChanged(); emit sceneChanged(); }
void Backend::setGamutWarning(bool b) { if (b == m_gamutWarning) return; m_gamutWarning = b; emit viewChanged(); emit sceneChanged(); }
bool Backend::fillOutOfSrgb() const { const Paint p = currentPaint(true); return p.kind == Paint::Color && ColorProof::outOfSrgb(p.color, m_doc->colorProfile); }
QVariantMap Backend::colorToCmyk(const QColor &c) const {
    const PrintColor::Cmyk i = PrintColor::toCmyk(c, m_doc->colorProfile);
    return {{QStringLiteral("c"), i.c * 100}, {QStringLiteral("m"), i.m * 100}, {QStringLiteral("y"), i.y * 100}, {QStringLiteral("k"), i.k * 100}};
}
QColor Backend::colorFromCmyk(qreal c, qreal m, qreal y, qreal k) const { return PrintColor::fromCmyk({c / 100, m / 100, y / 100, k / 100}, m_doc->colorProfile); }
QVariantMap Backend::colorToLab(const QColor &c) const {
    const PrintColor::Lab l = PrintColor::toLab(c, m_doc->colorProfile);
    return {{QStringLiteral("l"), l.L}, {QStringLiteral("a"), l.a}, {QStringLiteral("b"), l.b}};
}
QColor Backend::colorFromLab(qreal l, qreal a, qreal b) const { return PrintColor::fromLab({l, a, b}, m_doc->colorProfile); }
bool Backend::colorOutOfCmyk(const QColor &c) const { return PrintColor::outOfCmyk(c, m_doc->colorProfile); }
QString Backend::printProfileName() const { return PrintColor::profileName(); }
QVariantList Backend::printProfiles() const { return PrintColor::availableProfiles(); }
int Backend::printIntent() const { return PrintColor::renderingIntent(); }
QStringList Backend::printIntents() const { return PrintColor::renderingIntentNames(); }
void Backend::setPrintIntent(int intent) {
    if (intent < 0 || intent > 3 || intent == PrintColor::renderingIntent()) return;
    PrintColor::setRenderingIntent(intent);
    savePreference(QStringLiteral("printIntent"), intent);
    emit prefsChanged(); emit viewChanged(); emit sceneChanged();
}
void Backend::setPrintProfile(const QString &path) {
    if (path == m_printProfile) return;
    m_printProfile = path; PrintColor::setProfilePath(path);
    savePreference(QStringLiteral("printProfile"), path);
    emit prefsChanged(); emit viewChanged(); emit sceneChanged();
}

void Backend::setTransformPivot(const QPointF &p) { m_pivot = p; m_hasPivot = true; m_pivotSelection = m_selection; emit pivotChanged(); emit sceneChanged(); }
void Backend::clearTransformPivot() { if (!m_hasPivot) return; m_hasPivot = false; emit pivotChanged(); emit sceneChanged(); }

std::optional<QPointF> Backend::committedTranslation() const {
    return m_committedTransformSerial && m_committedTransformSerial == m_sceneChangeSerial
        ? m_doc->transformTranslation() : std::nullopt;
}
QStringList Backend::committedTransformIds() const {
    return m_committedTransformSerial && m_committedTransformSerial==m_sceneChangeSerial
        ? m_doc->transformChangeIds() : QStringList();
}
