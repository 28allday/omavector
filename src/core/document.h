// A document: the node tree, artboards, everything preserved from the file
// that the editor does not model, and the undo stack. Signals are coarse on
// purpose — the UI models rebuild from the tree; the canvas repaints.
#pragma once
#include "node.h"
#include "paragraphstyle.h"
#include "importreport.h"
#include "perspective.h"
#include <QColor>
#include <QJsonObject>
#include <QHash>
#include <QMap>
#include <QMutex>
#include <QSet>
#include <QObject>
#include <QRectF>
#include <QString>
#include "undostack.h"
#include <atomic>
#include <memory>
#include <optional>

struct UnitSettings {
    QString unit = QStringLiteral("px"), customName = QStringLiteral("u"), originArtboard;
    qreal customScale = 1;
    int decimals = 2;
    QPointF origin;
    bool operator==(const UnitSettings &o) const { return unit == o.unit && customName == o.customName && originArtboard == o.originArtboard && customScale == o.customScale && decimals == o.decimals && origin == o.origin; }
    bool operator!=(const UnitSettings &o) const { return !(*this == o); }
};

struct Artboard {
    QString id;
    QString name;
    QRectF rect;
    QColor background = Qt::white;
    bool transparent = false;
    // Print margins: bleed grows the board outward on every side
    // for PDF pages and the canvas shows it; the margin is the safe area
    // inside, shown only.
    qreal bleed = 0;
    qreal margin = 0;
    // The board's ruler zero, relative to its top-left (x right, y down).
    // It follows the board when moved and is separate from document units.
    QPointF rulerOrigin;
    qreal rulerPAR = 1;
    // Illustrator display options: center=1, crosshairs=2, safe areas=4.
    // Retain the full field so newer, unknown options survive a round trip.
    quint32 displayMark = 0;
    bool operator==(const Artboard &o) const { return id == o.id && name == o.name && rect == o.rect && background == o.background && transparent == o.transparent && bleed == o.bleed && margin == o.margin && rulerOrigin == o.rulerOrigin && rulerPAR == o.rulerPAR && displayMark == o.displayMark; }
    bool operator!=(const Artboard &o) const { return !(*this == o); }
};

// A ruler guide: a horizontal one is a y position, a vertical one an x.
struct Guide {
    QString id;
    bool horizontal = false;
    qreal pos = 0;
    QColor color;             // its own colour; invalid = the theme's guide colour
    bool locked = false;      // this guide alone, beside the document-wide lock
    bool operator==(const Guide &o) const { return id == o.id && horizontal == o.horizontal && pos == o.pos && color == o.color && locked == o.locked; }
    bool operator!=(const Guide &o) const { return !(*this == o); }
};

// A named character+paragraph style: the text properties a
// story can take on in one click. Saved in the document's metadata.
struct TextStyle {
    QString name;
    TextData props;           // `text`, `pos`, `box`, `pathRef` are ignored
    bool operator==(const TextStyle &o) const { return name == o.name && props == o.props; }
    bool operator!=(const TextStyle &o) const { return !(*this == o); }
};

// A named grid: rectangular, isometric or polar, with its own
// spacing; the active one is what the canvas draws and snaps to. With no
// grids in the document the application's grid preferences apply.
struct Grid {
    QString id, name;
    QString kind = QStringLiteral("rect");   // rect | iso | polar | perspective1 | perspective2
    PerspectiveGrid perspective;
    bool isPerspective() const { return kind == QLatin1String("perspective1") || kind == QLatin1String("perspective2"); }
    qreal size = 10;
    qreal angle = 30;        // iso: the slope of the diagonal families, degrees
    int divisions = 12;      // polar: spokes
    bool hasOrigin = false;  // polar centre / lattice origin; else the first artboard's centre
    QPointF origin;
    QColor color;            // its own colour; invalid = the theme's grid colour
    bool operator==(const Grid &o) const { return id == o.id && name == o.name && kind == o.kind && perspective == o.perspective && size == o.size && angle == o.angle && divisions == o.divisions && hasOrigin == o.hasOrigin && origin == o.origin && color == o.color; }
    bool operator!=(const Grid &o) const { return !(*this == o); }
};

// A slice: a named export region, independent of artboards.
struct Slice {
    QString id, name;
    QRectF rect;
    bool operator==(const Slice &o) const { return id == o.id && name == o.name && rect == o.rect; }
    bool operator!=(const Slice &o) const { return !(*this == o); }
};

// A named appearance: the whole Style — base
// fill and stroke, the stack, the effects, opacity and blend — applied in
// one click. Saved in the document's metadata like text styles.
// A global colour: a named colour; every paint that follows
// it changes when it does.
struct ExportAsset {
    QString id;
    QString nodeId;
    QString name;
    bool operator==(const ExportAsset &o) const { return id == o.id && nodeId == o.nodeId && name == o.name; }
    bool operator!=(const ExportAsset &o) const { return !(*this == o); }
};

struct GlobalColor {
    QString name;
    QColor color;
    bool spot = false;   // its own ink on press (named in export checks); one colour on screen
    bool operator==(const GlobalColor &o) const { return name == o.name && color == o.color && spot == o.spot; }
    bool operator!=(const GlobalColor &o) const { return !(*this == o); }
};

struct GraphicStyle {
    QString name;
    Style style;
    bool operator==(const GraphicStyle &o) const { return name == o.name && style == o.style; }
    bool operator!=(const GraphicStyle &o) const { return !(*this == o); }
};

struct BrushPreset {
    QString name;
    BrushSpec brush;
    bool operator==(const BrushPreset &o) const { return name == o.name && brush == o.brush; }
    bool operator!=(const BrushPreset &o) const { return !(*this == o); }
};

class Document : public QObject {
    Q_OBJECT
public:
    explicit Document(QObject *parent = nullptr);
    ~Document() override;
    ImportReport importReport; // last successful import, for this open document

    // A new document: one artboard, one layer.
    void initBlank(const QSizeF &size, const QString &artboardName = QStringLiteral("Artboard 1"));

    // The tree being edited: the document's own, or the isolated symbol
    // content while a symbol edit session is open (see enterIsolation).
    Node *root() { return m_isolation ? m_isolation.get() : m_root.get(); }
    const Node *root() const { return m_isolation ? m_isolation.get() : m_root.get(); }
    Node *baseRoot() { return m_root.get(); }
    const Node *baseRoot() const { return m_root.get(); }
    std::vector<Node *> findMany(const QStringList &ids);
    std::vector<const Node *> findMany(const QStringList &ids) const;
    Node *find(const QString &id);
    const Node *find(const QString &id) const;
    const Node *findReferencedNode(const QString &id) const; // includes symbol/pattern/clip content
    QPainterPath definitionPath(const QString &id) const;
    QString nextId(const QString &prefix);
    // Ids share one namespace with everything else in the file (defs,
    // gradients, foreign content), so generated ids avoid all of them.
    bool idInUse(const QString &id) const { return anyTreeHas(id) || foreignIds.contains(id) || gradients.contains(id) || clips.contains(id) || patterns.contains(id) || symbols.contains(id); }
    bool idUsedOutsideGradients(const QString &id) const { return anyTreeHas(id) || foreignIds.contains(id) || clips.contains(id) || patterns.contains(id) || symbols.contains(id); }
    bool anyTreeHas(const QString &id) const;   // the document tree, the isolation tree and every def's content
    void reserveIds(const Node *subtree);
    void assignMissingIds(const std::vector<Node *> &nodes);
    QSet<QString> foreignIds;                // every id attribute in the file that is not a node or gradient

    QList<Artboard> artboards;
    QRectF artboardsBounds() const;
    int artboardAt(const QPointF &p) const;

    // Guides are document state (saved with the file), like artboards.
    UnitSettings units;
    QList<Guide> guides;
    bool guidesLocked = false;
    bool guidesVisible = true;
    int guideIndex(const QString &id) const;
    QString nextGuideId() const;
    QList<Grid> grids;
    QString activeGrid;      // id, or empty for the preference grid
    int gridIndex(const QString &id) const { for (int i = 0; i < grids.size(); ++i) if (grids[i].id == id) return i; return -1; }
    QString nextGridId() const { int n = grids.size() + 1; while (gridIndex(QStringLiteral("grid%1").arg(n)) >= 0) ++n; return QStringLiteral("grid%1").arg(n); }
    // Saved (named) selections: object ids
    // by name, saved with the file as <omavector:selection name ids>.
    struct SavedSelection { QString name; QStringList ids; bool operator==(const SavedSelection &o) const { return name == o.name && ids == o.ids; } };
    QList<SavedSelection> savedSelections;
    int savedSelectionIndex(const QString &name) const { for (int i = 0; i < savedSelections.size(); ++i) if (savedSelections[i].name == name) return i; return -1; }

    // Text styles are document state too.
    QList<TextStyle> textStyles;
    // Native named associations are separate from property-copy presets.
    ParagraphStyles::Table paragraphStyleResources;
    bool setParagraphStyleResources(const ParagraphStyles::Table &, QString *error = nullptr);
    CharacterStyles::Table characterStyleResources;
    bool setCharacterStyleResources(const CharacterStyles::Table &, QString *error = nullptr);
    // Font and preset transactions keep registry identity and all of its users
    // in one staged value. Root overrides are keyed by existing text node IDs.
    struct TextStyleState {
        CharacterStyles::Table characters;
        QMap<QString, TextData> texts;
        QMap<QString, SymbolDef> symbols;
        QMap<QString, PatternDef> patterns;
        QMap<QString, ClipDef> clips;
        QList<TextStyle> presets;
    };
    bool setTextStyleState(const TextStyleState &, QString *error = nullptr);
    bool setNamedTextStyleResources(const ParagraphStyles::Table &, const CharacterStyles::Table &, QString *error = nullptr);
    bool setNamedTextStyleContext(const ParagraphStyles::Table &, const CharacterStyles::Table &, const QString &definitions, QString *error = nullptr);
    bool bindTextStyles(QString *error = nullptr);
    bool resolveTextStyles(TextData &, QString *error = nullptr) const;
    bool resolveTextStyles(QList<TextData> &, QString *error = nullptr) const;
    bool resolveTextStylesInTrees(const QList<Node *> &, QString *error = nullptr) const;
    bool resolveTextStylesInDefinitions(QMap<QString, ClipDef> &, QString *error = nullptr) const;
    bool resolveTextStylesInDefinitions(QMap<QString, PatternDef> &, QString *error = nullptr) const;
    bool resolveTextStylesInDefinitions(QMap<QString, SymbolDef> &, QString *error = nullptr) const;
    bool setWorkingColorProfile(const QString &, QString *error = nullptr);
    bool setColorContext(const QString &workingProfile, const QString &config, const QString &fingerprint, QString *error = nullptr);
    int textStyleIndex(const QString &name) const;
    QList<GraphicStyle> graphicStyles;
    int graphicStyleIndex(const QString &name) const;
    QList<BrushPreset> brushPresets;
    int brushPresetIndex(const QString &name) const { for (int i = 0; i < brushPresets.size(); ++i) if (brushPresets[i].name == name) return i; return -1; }
    // Named-by-value colours kept with the file (libraries use them).
    QList<QColor> swatches;
    QList<Slice> slices;
    QString colorProfile = QStringLiteral("sRGB");   // the RGB working space the numbers are in
    QString colorConfig = QStringLiteral("oma-design-v2");
    QString colorConfigHash;             // empty when the file has none; pinned on save
    int sliceIndex(const QString &id) const;
    QList<GlobalColor> globalColors;
    int globalColorIndex(const QString &name) const;
    QString variablesCsv;                    // Data-Driven Variables CSV table (persisted in <omavector:variables>)
    QList<ExportAsset> exportAssets;         // Asset Export tray items (persisted in <omavector:export-asset>)

    // Preserved verbatim from the file (see svgio.cpp).
    QMap<QString, QString> rootAttrs;        // width/height/viewBox excluded
    QMap<QString, QString> namespaces;       // prefix → uri
    QString defsXml;                         // inner of <defs>, minus the gradients below
    QMap<QString, Paint> gradients;          // every gradient found in <defs>, by id (typed; written back on save)
    QMap<QString, ClipDef> clips;            // every <clipPath> and <mask>, by id (typed; written back on save)
    QMap<QString, PatternDef> patterns;      // every <pattern>, by id (typed; written back on save)
    QMap<QString, SymbolDef> symbols;        // every <symbol>, by id (typed; written back on save)
    QJsonObject illustratorData;            // opaque metadata kept from a document's SVG; never executed
    QString metadataXml;                     // inner of <metadata>, minus our own
    QStringList preservedTopLevel;           // unknown root children, raw

    QString filePath;
    // The base of in-memory relative image hrefs stays fixed across Save As,
    // including hrefs held by undo commands. The writer rebases on output.
    QString assetBaseDir;
    QByteArray diskFingerprint;
    QString resourceBaseDir() const;
    QString imagePath(const QString &href) const;
    QString title() const;
    // The active stack: the document's, or the session's while isolating.
    UndoStack *undoStack() { return m_isolation ? &m_sessionUndo : &m_undo; }
    UndoStack *mainUndoStack() { return &m_undo; }
    bool isDirty() const { return !m_undo.isClean() || (m_isolation && !m_sessionUndo.isClean()); }
    // Recovered content counts as unsaved until it is written somewhere.
    void markDirty() { m_undo.resetClean(); emit undoCleanChanged(); }

    // Symbols. A <use> resolves to a symbol's content group,
    // or to a cloned element in the tree; useTransform() is the x/y offset
    // plus the viewBox fit when the instance has a width and height.
    const SymbolDef *symbolFor(const QString &id) const;
    const Node *useTarget(const Node *use) const;
    QTransform useTransform(const Node *use) const;
    QSet<QString> referencedSymbolIds() const;        // from the tree and from other defs
    int symbolInstanceCount(const QString &id) const; // instances in the document tree
    // True when `id`'s content (transitively) contains an instance of `wanted`.
    bool symbolContains(const QString &id, const QString &wanted) const;
    // Every def content group carries an owner pointer so nested <use>s
    // resolve; call after changing any def map.
    void claimDefs();

    // Isolation: edit a symbol's content as if it were the document. The
    // given tree becomes root() and a fresh undo stack takes the edits; the
    // caller turns the result into one command on the main stack afterwards.
    void enterIsolation(std::unique_ptr<Node> tree);
    std::unique_ptr<Node> leaveIsolation();
    bool isolating() const { return m_isolation != nullptr; }

    // Clipping and masking. A node's clip is its own clip-path
    // intersected with every ancestor's; the result is in document space.
    // An empty path means "not clipped" — callers must check isEmpty().
    const ClipDef *clipFor(const Node *n, bool mask) const;
    QPainterPath clipRegion(const Node *n) const;
    bool clipAllows(const Node *n, const QPointF &docPoint) const;
    QSet<QString> referencedClipIds() const;

    QString activeLayerId;
    Node *activeLayer();
    Node *firstLayer();

    // Serialisation (svgio.cpp).
    QString toSvg() const;
    bool fromSvg(const QByteArray &data, QString *error = nullptr);
    struct Input { QByteArray svg, fingerprint; ImportReport report; bool artwork = false; };
    // Runs the artwork readers in the calling process: only the isolated
    // import worker passes no `isolate`. With `isolate`, content that needs a
    // reader (AI/PDF/EPS/PostScript/DXF, by suffix or content) is not read;
    // *isolate is set and the caller must use the worker instead.
    static bool readInput(const QString &path, Input &input, QString *error, bool *isolate = nullptr);
    // SVG/SVGZ parse here; anything needing a reader goes through the worker.
    bool load(const QString &path, QString *error = nullptr);
    void replaceWith(Document &parsed); // adopt successfully parsed content, keeping this QObject and its signals
    // Opening limits on the file read from disk (SVGZ: decompressed), sized
    // for a computer with 16 GB of memory.
    static constexpr qint64 SvgOpenLimit = 448LL * 1024 * 1024;
    static constexpr qint64 SourceOpenLimit = 2048LL * 1024 * 1024;
    // The warning for a saved SVG (its uncompressed bytes) too large to open
    // again, or empty when it can be reopened.
    static QString reopenWarning(qint64 svgBytes);
    // Atomic. A save too large to reopen still succeeds and sets `warning`.
    bool save(const QString &path, QString *error = nullptr, QString *warning = nullptr);

    // Called by commands. An empty node ID means a completed batch of properties.
    void notifyNodeChanged(const QString &id);
    void notifyTransformsChanged(const QStringList &ids, bool geometryOnly, std::optional<QPointF> translation = {});
    std::optional<QPointF> transformTranslation() const { return m_transformTranslation; }
    QStringList transformChangeIds() const { return m_transformChangeIds ? *m_transformChangeIds : QStringList(); }
    bool geometryOnlyChange() const { return m_geometryOnlyChange; }
    void notifyStructureChanged() { m_textWrapState = -1; invalidateIdIndex(); emit structureChanged(); emit changed(); }
    void notifyArtboardsChanged() { emit artboardsChanged(); emit changed(); }
    void notifyUnitsChanged() { emit unitsChanged(); emit changed(); }
    void notifyGuidesChanged() { emit guidesChanged(); emit changed(); }
    void notifyGridsChanged() { emit gridsChanged(); emit changed(); }
    void notifyTextStylesChanged() { m_textWrapState = -1; invalidateIdIndex(); emit structureChanged(); emit changed(); }
    void notifyClipsChanged() { m_textWrapState = -1; invalidateIdIndex(); claimDefs(); emit structureChanged(); emit changed(); }
    // Text Wrap: whether any node of the edited tree has wrap turned on,
    // hidden ones included. Remembered until a node is attached, a node's
    // wrap is turned on, the tree is replaced or a change is notified, so
    // area text in a document with no wrap objects does not walk the tree.
    bool hasTextWrapNodes() const;
    void textWrapMayHaveChanged() const { m_textWrapState = -1; }   // called by Node
    void invalidateIdIndex() const { m_idIndexDirty.store(true, std::memory_order_release); }

signals:
    void undoIndexChanged();
    void undoCleanChanged();
    void isolationChanged();
    void nodeChanged(const QString &id);
    void structureChanged();
    void artboardsChanged();
    void unitsChanged();
    void guidesChanged();
    void gridsChanged();
    void changed();
    void filePathChanged();

private:
    mutable std::atomic<int> m_textWrapState{-1};   // -1 not known, 0 none, 1 some
    const QStringList *m_transformChangeIds = nullptr;
    bool m_geometryOnlyChange = false;
    std::optional<QPointF> m_transformTranslation;
    bool prepareTextStyleResolvers(QString *error) const;
    bool applyNamedTextStyleContext(const ParagraphStyles::Table &, const CharacterStyles::Table &,
                                   const QString &definitions, const QString &workingProfile, QString *error, bool notify = true,
                                   const TextStyleState *state = nullptr);
    mutable ParagraphStyles::Table m_resolvedParagraphTable;
    mutable CharacterStyles::Table m_resolvedCharacterTable;
    mutable std::optional<ParagraphStyles::Resolver> m_paragraphResolver;
    mutable std::optional<CharacterStyles::Resolver> m_characterResolver;
    mutable QString m_pathDefsXml;
    mutable QHash<QString, QPainterPath> m_definitionPaths;
    mutable QMutex m_definitionPathsMutex;   // renders on worker threads read this lazily built table
    void ensureIdIndexLocked() const;
    mutable std::atomic<bool> m_idIndexDirty{true};
    mutable QMutex m_idIndexMutex;
    mutable QHash<QString, Node *> m_idIndex;
    void hookUndo(QUndoStack *st);
    std::unique_ptr<Node> m_root;
    std::unique_ptr<Node> m_isolation;
    UndoStack m_undo, m_sessionUndo;
    int m_idCounter = 0;
};
