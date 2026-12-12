// The drawing surface: paints through a Vulkan surface or the CPU fallback,
// draws every overlay (artboards, grid, selection, nodes, pen preview) and
// runs the pointer tools. Edits go to the Backend as commands; the canvas
// itself owns only transient interaction state.
#pragma once
#include "backend.h"
#include "snapping.h"
#include "canvassurface.h"
#include "core/pdfblend.h"
#include "core/renderer.h"
#include <QColor>
#include <QPointF>
#include <QPointer>
#include <QElapsedTimer>
#include <QQuickPaintedItem>
#include <QRectF>
#include <QHash>
#include <QSet>
#include <QTimer>
#include <functional>
#include <utility>

class Painter;
class OverlayPainter;

class VectorCanvas : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QVariantMap performanceReport READ performanceReport NOTIFY performanceReportChanged)
    Q_PROPERTY(QString renderingStatus READ renderingStatus NOTIFY renderingStatusChanged)
    Q_PROPERTY(QString previewError READ previewError NOTIFY renderingStatusChanged)
    Q_PROPERTY(Backend *controller READ backend WRITE setBackend NOTIFY backendChanged)
    Q_PROPERTY(QString sessionViewKey READ sessionViewKey WRITE setSessionViewKey NOTIFY backendChanged)
    Q_PROPERTY(qreal zoom READ zoom NOTIFY viewChanged)
    Q_PROPERTY(qreal viewRotation READ rotation NOTIFY viewChanged)   // the view's turn, degrees clockwise on screen (not the item's own rotation)
    Q_PROPERTY(qreal panX READ panX NOTIFY viewChanged)
    Q_PROPERTY(qreal panY READ panY NOTIFY viewChanged)
    Q_PROPERTY(QPointF pointer READ pointer NOTIFY pointerChanged)
    Q_PROPERTY(bool spaceHeld READ spaceHeld WRITE setSpaceHeld NOTIFY spaceHeldChanged)
    Q_PROPERTY(bool penActive READ penActive NOTIFY penChanged)
    Q_PROPERTY(int penAnchors READ penAnchors NOTIFY penChanged)
    Q_PROPERTY(int selectedAnchors READ selectedAnchors NOTIFY anchorsChanged)
    Q_PROPERTY(QString anchorNodeId READ anchorNodeId NOTIFY anchorsChanged)
    Q_PROPERTY(bool interacting READ interacting NOTIFY interactingChanged)
    Q_PROPERTY(QColor pasteboardColor MEMBER m_pasteboard NOTIFY styleChanged)
    Q_PROPERTY(QColor accentColor MEMBER m_accent NOTIFY styleChanged)
    Q_PROPERTY(QColor labelColor MEMBER m_labelColor NOTIFY styleChanged)
    Q_PROPERTY(QColor gridColor MEMBER m_gridColor NOTIFY styleChanged)
    Q_PROPERTY(QColor guideColor MEMBER m_guideColor NOTIFY styleChanged)
    Q_PROPERTY(int guideDragIndex READ guideDragIndex NOTIFY guidesChanged)
    // The text node being edited inline: the renderer skips it and the
    // overlay editor draws it instead.
    Q_PROPERTY(QString editingTextId READ editingTextId WRITE setEditingTextId NOTIFY editingTextChanged)
    Q_PROPERTY(QString fontFamily MEMBER m_fontFamily NOTIFY styleChanged)

public:
    QString renderingStatus() const { return m_renderingStatus; }
    QString previewError() const { return m_previewError; }
    explicit VectorCanvas(QQuickItem *parent = nullptr);
    Backend *backend() const { return m_backend; }
    void setBackend(Backend *b);
    QString sessionViewKey() const { return m_sessionViewKey; }
    void setSessionViewKey(const QString &key);
    qreal zoom() const { return m_zoom; }
    qreal rotation() const { return m_rotation; }
    // Turn the view about its centre: the artwork rotates on
    // screen, every tool still works in document space.
    Q_INVOKABLE void setRotation(qreal degrees);
    Q_INVOKABLE void rotateView(qreal degrees) { setRotation(m_rotation + degrees); }
    Q_INVOKABLE void resetRotation() { setRotation(0); }
    qreal panX() const { return m_pan.x(); }
    qreal panY() const { return m_pan.y(); }
    QPointF pointer() const { return m_pointer; }
    bool spaceHeld() const { return m_space; }
    void setSpaceHeld(bool s);
    bool penActive() const { return m_penActive || m_curveActive; }
    int penAnchors() const { return m_curveActive ? m_curve.size() : m_pen.anchorCount(); }
    int selectedAnchors() const { return m_anchors.size(); }
    QString anchorNodeId() const { return m_anchorNode; }
    bool interacting() const { return m_mode != Mode::None; }
    int guideDragIndex() const { return m_guideIndex; }
    QString editingTextId() const { return m_editingText; }
    void setEditingTextId(const QString &id);
    // Where a text node sits on screen, for the inline editor: x/y = the
    // anchor point in view coords, angle in degrees, scale (view px per
    // document unit along the baseline), font fields, anchor, text, colour.
    Q_INVOKABLE QVariantMap textFrame(const QString &id) const;

    Q_INVOKABLE QPointF docToView(const QPointF &p) const { return viewTransform().map(p); }
    Q_INVOKABLE QPointF viewToDoc(const QPointF &p) const { return viewTransform().inverted().map(p); }
    Q_INVOKABLE void zoomAt(qreal z, const QPointF &viewPoint);
    Q_INVOKABLE void zoomTo(qreal z);
    Q_INVOKABLE void zoomIn();
    Q_INVOKABLE void zoomOut();
    Q_INVOKABLE void zoom100();
    Q_INVOKABLE void fitArtboard(int index = -1);
    Q_INVOKABLE void fitAll();
    Q_INVOKABLE void fitRectPublic(const QRectF &doc) { fitRect(doc, 60); }
    // The tool overlays alone, on any painter.
    void paintOverlaysPublic(Painter &target);
    Q_INVOKABLE void fitSelection();
    Q_INVOKABLE void panBy(qreal dx, qreal dy);
    Q_INVOKABLE void centerOnDoc(qreal x, qreal y);
    Q_INVOKABLE QRectF visibleDocRect() const;
    Q_INVOKABLE void finishPen();
    Q_INVOKABLE void cancelPen();
    Q_INVOKABLE void penDeleteLast();
    // Pressure (0..1) for the strokes that follow, as a stylus would report it.
    Q_INVOKABLE void setPointerPressure(qreal p) { m_pressure = std::clamp<qreal>(p, 0, 1); }
    // Tilt of the stylus for the strokes that follow, degrees from vertical
    // along x and y as a tablet reports it; (0, 0) = upright = no tilt.
    Q_INVOKABLE void setPointerTilt(qreal xTilt, qreal yTilt) { m_tiltX = xTilt; m_tiltY = yTilt; }
    Q_INVOKABLE void deleteAnchors();
    Q_INVOKABLE void selectAllAnchors();
    Q_INVOKABLE void clearAnchors();
    Q_INVOKABLE void cancelInteraction();
    Q_INVOKABLE void setAnchorType(const QString &type);   // corner | smooth | symmetric
    Q_INVOKABLE void averageAnchors(const QString &axis = QStringLiteral("both"));   // both | h | v
    Q_INVOKABLE QRectF selectionViewRect() const;
    // Guides pulled out of the rulers: the ruler drives these with points in
    // canvas view coordinates; the guide lands only if released on the canvas.
    Q_INVOKABLE void guideDragBegin(bool horizontal);
    Q_INVOKABLE void guideDragMove(const QPointF &viewPoint);
    Q_INVOKABLE void guideDragEnd(const QPointF &viewPoint);
    Q_INVOKABLE void addGuideAtView(bool horizontal, const QPointF &viewPoint);
    Q_INVOKABLE int guideAt(const QPointF &viewPoint, bool includeLocked = false) const;   // index or -1; locked/hidden guides never hit unless includeLocked (their menu)
    // Smart-guide lines currently shown: [horizontal, pos, ...]
    Q_INVOKABLE QVariantList snapLines() const;
    // Gradient tool: which annotator part is under a view point.
    // 0 start handle, 1 end handle, 2+i stop i, -1 nothing.
    Q_INVOKABLE int gradientPartAt(const QPointF &viewPoint) const;
    // The pattern annotator's parts in view coordinates: 0 inside the tile
    // (move), 1 the scale handle, 2 the rotate handle; -1 none.
    Q_INVOKABLE int patternPartAt(const QPointF &viewPoint) const;
    Q_INVOKABLE QPointF patternHandle(int part) const;
    // Polygon/Star: change the side/point count, live while drawing.
    Q_INVOKABLE void drawSidesDelta(int delta);
    Q_INVOKABLE void drawColumnsDelta(int delta);

    // Drive the tools without a pointer device (scripts, command line).
    Q_INVOKABLE void press(qreal x, qreal y, int modifiers = 0, int button = 1);
    Q_INVOKABLE void move(qreal x, qreal y, int modifiers = 0);
    Q_INVOKABLE void release(qreal x, qreal y, int modifiers = 0, int button = 1);
    Q_INVOKABLE void doubleClick(qreal x, qreal y, int modifiers = 0);

    // CPU reference/capture entry point. The live item uses separate artwork
    // and overlay scene-graph nodes so pointer feedback never repaints artwork.
    void paint(QPainter *p);
    void paintReference(QPainter *p);
    Q_INVOKABLE QVariantMap renderingStats() const;
    QVariantMap performanceReport() const { return m_performanceReport; }
    Q_INVOKABLE void capturePerformanceReport();
    Q_INVOKABLE void copyPerformanceReport(const QString &graphicsStatus);

signals:
    void renderingStatusChanged();
    void performanceReportChanged();
    void backendChanged();
    void viewChanged();
    void pointerChanged();
    void rulerChanged(); // Units/origin repaint without saving a different view.
    void spaceHeldChanged();
    void penChanged();
    void guideMenuRequested(const QString &guideId, qreal x, qreal y);   // right-click on a guide, view coordinates
    void contextMenuRequested(qreal x, qreal y);                         // right-click anywhere else, view coordinates
    void anchorsChanged();
    void interactingChanged();
    void styleChanged();
    void textPlaced(const QString &id, bool fresh);
    void editingTextChanged();
    void artboardClicked(int index);
    void guidesChanged();

protected:
    bool event(QEvent *e) override;   // tablet events: pressure comes with the position
    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
    void mouseDoubleClickEvent(QMouseEvent *e) override;
    void mouseUngrabEvent() override;
    void hoverMoveEvent(QHoverEvent *e) override;
    void wheelEvent(QWheelEvent *e) override;
    void geometryChange(const QRectF &n, const QRectF &o) override;
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *) override;

private:
    enum class Mode { None, Pan, Move, Scale, Rotate, Marquee, Draw, DragAnchor, DragHandle, ConvertAnchor, PenDrag, ArtboardDraw, Zoom, DragGuide, NewGuide, GradientDraw, GradientHandle, GradientStopDrag, Pencil, ShapeBuild, Brush, Calligraphy, Knife, Erase, Blob, Smooth, Reshape, ArtboardMove, ArtboardResize, TextFrame, WidthDrag, Lasso, Measure, PivotRotate, PivotScale, PivotShear, PivotReflect, FreeShear, Distort, PatternMove, PatternScale, PatternRotate, MeshCorner, MeshHandle, TouchMove, TouchScale, TouchRotate, EnvelopeCorner, EnvelopeHandle, FreeformPoint, PuppetPin, PerspectiveHandle, Liquify, Join, Shaper, SymbolSpray, SliceDraw, SliceMove, SliceResize, PerspectiveMove, GraphDraw, LiveCornerDrag, MirrorAxisDrag, IntertwineZoneDrag, DimensionHandleDrag, FreeDistortDrag };
    bool liveWidgetPress(const QString &tool, const QPointF &v, const QPointF &doc, Qt::KeyboardModifiers mods);
    bool extraToolPress(const QString &tool, const QPointF &v, const QPointF &doc, Qt::KeyboardModifiers mods);
    bool extraToolMove(const QPointF &v, const QPointF &cur, Qt::KeyboardModifiers mods);
    bool extraToolRelease(Mode m, const QPointF &v, const QPointF &cur, Qt::KeyboardModifiers mods);
    void extraToolHover(const QPointF &v, const QPointF &doc);
    void extraToolCancel();
    void drawExtraToolOverlays(OverlayPainter &p);
    int sliceHandleAt(const QPointF &v, int *sliceIndex = nullptr) const;
    void pointToolPress(const QPointF &view, Qt::KeyboardModifiers mods);
    void magicWandPress(const QPointF &doc, Qt::KeyboardModifiers mods);
    void pressAt(const QPointF &v, Qt::KeyboardModifiers mods, Qt::MouseButton button);
    void trackIdlePointer(const QPointF &v);   // hover between gestures: nib and reach overlays follow
    void moveTo(const QPointF &v, Qt::KeyboardModifiers mods);
    void releaseAt(const QPointF &v, Qt::KeyboardModifiers mods, Qt::MouseButton button);
    void doubleClickAt(const QPointF &v, Qt::KeyboardModifiers mods);
    void setMode(Mode m);
    QPointF snap(const QPointF &doc, bool force = false);   // through the snapper; records smart-guide lines
    QPointF snapFrom(const QPointF &from, const QPointF &doc);   // the moving end of a segment: tangents and perpendiculars too
    void buildSnapper(const QSet<QString> &exclude);
    void buildGuideSnapper();
    qreal snapGuidePos(qreal pos, bool horizontal);
    int handleAt(const QPointF &v) const;          // 0..7 scale handles, 8..11 rotate zones, -1 none
    QRectF handleRect(int i, const QRectF &docBounds) const;   // handle i of document-space bounds, in view space
    // Node editing spans every selected path: an anchor is
    // addressed by its node, sub-path and index.
    struct AnchorRef {
        QString node; int sub = -1; int idx = -1;
        bool operator==(const AnchorRef &o) const { return node == o.node && sub == o.sub && idx == o.idx; }
        friend size_t qHash(const AnchorRef &ref, size_t seed = 0) { return qHashMulti(seed, ref.node, ref.sub, ref.idx); }
    };
    bool anchorAt(const QPointF &v, QString *node, int *sub, int *idx) const;
    bool handleOfAnchorAt(const QPointF &v, QString *node, int *sub, int *idx, bool *isIn) const;
    Node *anchorNode() const;                 // the path last clicked: handles, insertions and snapping refer to it
    qreal pathViewDistance(const Node *n, const QPointF &v, int *sub, int *idx, qreal *t) const;   // screen pixels from v to the path's nearest point
    std::vector<Node *> nodePaths(bool withAnchorNode = true) const;    // the paths the node tool edits: every selected path, reaching into groups, and the path last clicked
    void snapshotAnchorNodes(bool singleNode = false); // remembers nodes before an anchor or handle edit
    void restoreAnchorNodes();
    void commitAnchorNodes(const QString &text);   // one undo step however many nodes changed
    void editAnchorNodes(const QString &text, const std::function<void(Node *, const QList<std::pair<int, int>> &)> &fn);
    void updateCursor();
    void fitRect(const QRectF &doc, qreal margin);
    void updateLiveGesture();
    void drawOverlays(OverlayPainter &p);
    void prepareFrame();
    void prepareArtwork();
    void beginPdfNavigation();
    void paintScene(Painter &p, bool exact = false);
    RenderOptions sceneOptions(bool exact);
    bool paintPixelPreview(QImage &target, SceneRenderer::Engine engine);
    void paintOverlays(OverlayPainter &p);
    void drawArtboardChrome(OverlayPainter &p);
    void drawGrid(OverlayPainter &p);
    void drawGuides(OverlayPainter &p);
    void drawGradientAnnotator(OverlayPainter &p);
    void drawShapeBuilder(OverlayPainter &p);
    bool gradientLine(QPointF *a, QPointF *b) const;   // view coords of the first selected shape's fill gradient
    void drawSnapLines(OverlayPainter &p);
    enum class OverlayPart { All, Outline, Points };
    // The marks of every edited path, gathered so each kind paints as one run.
    struct PointBatch {
        std::vector<QLineF> lines;                       // anchor to handle
        std::vector<QPointF> handles;
        std::vector<std::pair<QPointF, bool>> squares, rounds;   // centre, selected
    };
    using AnchorIndex = QHash<QString, QSet<quint64>>;
    const AnchorIndex &anchorIndex() const;
    void drawNodeOverlay(OverlayPainter &p, const Node *n, bool full, const AnchorIndex *anchors = nullptr, OverlayPart part = OverlayPart::All, PointBatch *batch = nullptr);
    void drawNodePoints(OverlayPainter &p, const Node *n, const QTransform &t, const AnchorIndex *anchors, PointBatch *batch);
    void drawPointBatch(OverlayPainter &p, const PointBatch &batch);
    bool drawSelectionOutline(OverlayPainter &p, const std::vector<Node *> &nodes, bool includePoints = false, const AnchorIndex *anchors = nullptr);
    void clearOutlineDrawing();
    void drawPen(OverlayPainter &p);
    void penFinish(bool close);
    // Curvature tool: points (Alt = corner) joined by a smooth spline.
    PathData curvaturePath(bool withHover, bool close) const;
    void curvatureFinish(bool close);
    // Paintbrush: a calligraphic outline around the freehand polyline.
    PathData brushOutline(const QList<QPointF> &pts) const;
public:
    QTransform viewTransform() const { QTransform t; t.translate(m_pan.x(), m_pan.y()); if (m_rotation != 0) t.rotate(m_rotation); t.scale(m_zoom, m_zoom); return t; }   // document → screen, including the turn
private:
    QPolygonF viewQuad(const QRectF &doc) const { return viewTransform().map(QPolygonF(doc)); }   // a document rect on screen, turned with the view

    QPointer<Backend> m_backend;
    qreal m_zoom = 1.0;
    qreal m_rotation = 0;   // degrees, clockwise on screen
    QPointF m_pan;
    QPointF m_pointer;
    bool m_space = false;
    bool m_fitted = false;
    bool m_initialFitQueued = false;
    void requestInitialFit();
    QString m_sessionViewKey = QStringLiteral("canvas");
    void restoreSessionView();
public:
    Q_INVOKABLE void saveSessionView();   // the zoom, pan and turn, kept per document
private:
    Mode m_mode = Mode::None;
    QPointF m_pressView, m_pressDoc, m_lastView;
    Qt::MouseButton m_button = Qt::NoButton;
    bool m_dragStarted = false;
    bool m_pressHit = false;
    bool m_pressToggled = false;
    QString m_pressId;
    int m_handle = -1;
    QRectF m_pressBounds;
    QRectF m_marquee;
    QRectF m_drawRect;
    QPointF m_drawP1, m_drawP2;
    bool m_perspectiveDraw = false;
    PerspectiveGrid m_drawPlane, m_perspectiveBefore;
    int m_perspectiveHandle = -1;
    QString m_perspectiveGridId;
    void perspectivePress(const QPointF &view);
    void perspectiveMove(const QPointF &doc);
    void perspectiveFinish(bool cancel = false);
    void drawPerspectiveGrid(OverlayPainter &p);
    bool projectDrawnNode(Node *node);
    // Node editing
    QString m_anchorNode;
    QList<AnchorRef> m_anchors;
    mutable AnchorIndex m_anchorIndex;
    mutable bool m_anchorIndexDirty = true;
    quint64 m_anchorGen = 0;
    struct AnchorDragNode {
        QString id;
        QTransform startTransform;
        QTransform parentWorld;
        QTransform parentWorldInv;
        QTransform worldInv;
        QList<std::pair<int, int>> anchors;
        bool wholePath = false;
    };
    std::vector<AnchorDragNode> m_anchorDragNodes;
    QStringList m_anchorDragIds;
    bool m_anchorTransformOnly = false;
    QPointF m_anchorDragDelta;
    QHash<QString, NodeProps> m_anchorBefore;
    int m_dragSub = -1, m_dragIdx = -1;
    bool m_dragIn = false;
    QHash<QString, PathData> m_dragStartPath;
    // Pen
    bool m_penActive = false;
    PathData m_pen;
    QPointF m_penHover;
    bool m_penHasHover = false;
    QString m_editingText;
    QList<QPointF> m_pencil;
    QList<qreal> m_pencilPressure;   // one per point of m_pencil
    QList<qreal> m_pencilAngle;      // one per point: the nib angle a tilted stylus gives, or the held angle
    qreal m_pressure = 1.0;          // the current pointer's pressure; a mouse presses fully
    qreal m_tiltX = 0, m_tiltY = 0;  // the stylus lean, degrees; both 0 = upright or a mouse
    QPointF m_steady;                // the stabilised pointer during a freehand stroke
    bool m_steadyLive = false;
    qreal nibAngleNow() const;       // the nib angle for the next point: tilt when there is any, else the held angle
    QList<qreal> strokeAngles() const { return m_backend && m_backend->calligraphyTilt() && m_pencilAngle.size() == m_pencil.size() ? m_pencilAngle : QList<qreal>(); }
    void beginStroke();
    QList<qreal> strokePressures() const { return m_backend && m_backend->pressureEnabled() && m_pencilPressure.size() == m_pencil.size() ? m_pencilPressure : QList<qreal>(); }
    // Width tool: the node, the profile point being dragged (index into
    // stroke.profile) and the point on the path it sits on.
    QString m_widthNode;
    NodeProps m_widthBefore;
    int m_widthIndex = -1;
    QPointF m_widthAnchor;
    void drawWidthHandles(OverlayPainter &p);
    void drawSlices(OverlayPainter &p);
    void drawSelfIntersections(OverlayPainter &p);
    QPointF m_measureA, m_measureB;
    // Artboard tool on the canvas: the board being moved or resized, which
    // handle (0..7 clockwise from the top-left corner, -1 for the body),
    // its rect before the drag, and the board under the pointer.
    int m_abIndex = -1, m_abHandle = -1, m_abHover = -1;
    // Reshape tool: the path being pulled, its props before, the path at
    // the press (with the grabbed anchor already in it) and the grab point.
    QString m_reshapeNode;
    NodeProps m_reshapeBefore;
    PathData m_reshapeStart;
    QPointF m_reshapeGrab;
    QRectF m_abBefore;
    int artboardHandleAt(const QPointF &v, int *index) const;
    static QRectF resizedRect(const QRectF &r, int handle, const QPointF &to, bool keepAspect);
    void drawArtboardHandles(OverlayPainter &p);
    QPointF m_pivotAtPress; bool m_pivotCopy = false; QString m_pivotLabel; qreal m_reflectAngle = 90;   // Rotate/Scale/Shear/Reflect tools
    static bool isPivotTool(const QString &tool) { return tool == QLatin1String("rotate") || tool == QLatin1String("scale") || tool == QLatin1String("shear") || tool == QLatin1String("reflect"); }
    // Undo label for the reference-point tools; lower-cased it is the dialog kind.
    static QString pivotModeLabel(Mode m) { return m == Mode::PivotRotate ? QStringLiteral("Rotate") : m == Mode::PivotScale ? QStringLiteral("Scale") : m == Mode::PivotShear ? QStringLiteral("Shear") : QStringLiteral("Reflect"); }
    // Pattern annotator (Gradient tool over a pattern fill): the tile shown,
    // the node being edited and its paint transform at the press.
    bool patternTile(QPolygonF *tileDoc, QPointF *centreLocal, const Node **node) const;
    void drawPatternAnnotator(OverlayPainter &p);
    QString m_patNode;
    NodeProps m_patBefore;
    QTransform m_patStart;
    QPointF m_patCentreLocal;
    QPolygonF m_patTile;
    // Free Transform's distort: the box's corners at the press and where the drag has taken them.
    QPolygonF m_distortFrom, m_distortTo;
    bool m_distortPerspective = false;
    bool inPivotMode() const { return m_mode == Mode::PivotRotate || m_mode == Mode::PivotScale || m_mode == Mode::PivotShear || m_mode == Mode::PivotReflect; }
    bool m_measureShown = false;
    // Area text: the handles resize the frame, not the glyphs.
    QString m_frameNode;
    NodeProps m_frameBefore;
    bool m_curveActive = false;
    QList<QPointF> m_curve;
    QList<bool> m_curveCorner;
    // Shape Builder: the region under the pointer, and the ones the drag
    // has crossed so far.
    int m_shapeHover = -1;
    bool m_shapeRegionsQueued = false;   // a rebuild of the Shape Builder regions is on its way
    QList<int> m_shapePicked;
    PathData shapePreview(Qt::KeyboardModifiers mods) const;   // polygon/star from m_drawP1 (centre) and m_drawP2
    // Touch Type: one character of the selected text, its box in document space, and the drag.
    int glyphAt(const Node *text, const QPointF &doc) const;              // story index, -1 none
    bool touchBox(const Node *text, int index, QPolygonF *docBox, QPointF *docOrigin) const;
    int touchPartAt(const QPointF &v) const;                             // 0 inside, 1..4 corners, 5 rotate, -1 none
    void drawTouchType(OverlayPainter &p);
    QString m_touchNode;
    int m_touchGlyph = -1;
    NodeProps m_touchBefore;
    QVariantMap m_touchStart;
    QPointF m_touchOrigin;   // document space
    QPointF m_touchAnchor, m_touchCorner;   // Touch Type scale: fixed and dragged box corners (document space)
    bool m_penBreak = false; // Pen: Alt on the last anchor moves its out-handle alone
    // Envelope tool: the selected object's envelope effect, edited like a mesh.
    void puppetPress(const QPointF &view, int modifiers);
    void puppetMove(const QPointF &doc, int modifiers);
    void puppetFinish();
    void puppetCancel();
    void drawPuppetAnnotator(OverlayPainter &painter);
    QString m_puppetNode;
    NodeProps m_puppetBefore;
    QTransform m_puppetToDoc;
    int m_puppetEffect = -1, m_puppetPin = -1;
    bool envelopeOf(const Node **node, int *effectIndex, MeshGradient *mesh, QTransform *toDoc) const;
    int envelopeCornerAt(const QPointF &v) const;
    int envelopeHandleAt(const QPointF &v) const;
    QString m_envNode;
    int m_envEffect = -1, m_envCorner = 0, m_envHandle = -1;
    NodeProps m_envBefore;
    QTransform m_envToDoc;
    // A mesh's lines, points and the selected point's handles, in view space.
    void drawMeshGeometry(OverlayPainter &p, const MeshGradient &m, const QTransform &toDoc, int selected, bool colours);
    // Mesh tool: the selected shape's fill mesh, its space → document, and the drag.
    bool meshOf(const Node **node, QTransform *toDoc) const;
    int meshCornerAt(const QPointF &v) const;      // corner index, -1 none
    int meshHandleAt(const QPointF &v) const;      // index into handlesOf(selected corner), -1 none
    void drawMeshAnnotator(OverlayPainter &p);
    bool freeformOf(const Node **node, QTransform *toDoc) const;
    bool freeformPress(const QPointF &viewPoint, int modifiers);
    void drawFreeformAnnotator(OverlayPainter &p);
    QString m_freeformNode, m_freeformPaint;
    NodeProps m_freeformBefore;
    QTransform m_freeformToDoc;
    int m_freeformIndex = 0;
    int m_meshHandle = -1;
    QString m_meshNode;
    NodeProps m_meshBefore;
    QTransform m_meshToDoc;
    // Gradient tool
    int m_gradPart = -1;
    QString m_gradNode;
    NodeProps m_gradBefore;
    QPointF m_gradA, m_gradB;     // doc coords while editing
    // Snapping
    Snapper m_snapper, m_guideSnapper;
    bool m_snapDirty = true;
    QList<SnapLine> m_snapLines;
    QList<SnapGap> m_snapGaps;     // equal-gap dimensions shown while moving
    // Guides
    int m_guideIndex = -1;
    QList<Guide> m_guidesBefore;
    bool m_newGuideH = false, m_newGuideInside = false;
    qreal m_newGuidePos = 0;
    // Extra Illustrator tools state (src/canvastools.cpp)
    QMap<QString, NodeProps> m_liquifyBefore;
    QPointF m_liquifyPrevDoc;
    QString m_blendFirstId, m_blendHoverId;
    bool m_ownUndo = false;   // the canvas is undoing its own step; not a request to cancel the gesture
    QPointF m_sprayLastDoc;
    int m_spraySerial = 0;
    QMap<QString, NodeProps> m_sprayBefore;
    QStringList m_sprayAddedIds;
    bool m_sprayMacroOpen = false;
    int m_sliceIndex = -1, m_sliceHandle = -1;
    QRectF m_sliceBefore;
    QString m_lpHoverGroup, m_lpHoverFace, m_lpHoverEdge;
    QMap<QString, NodeProps> m_perspBefore;
    QPointF m_perspPressPlane;
    PerspectiveGrid m_perspGrid;
    bool m_perspCopied = false;
    bool m_copyMacroOpen = false; int m_copyMacroIndex = 0; void *m_copyMacroStack = nullptr;   // Alt-drag copy group of the Selection and pivot tools
    void openCopyMacro(const QString &label);
    void closeCopyMacro(bool cancel);
    bool m_perspMacroOpen = false;   // Alt-copy group on the undo stack, closed on release or cancel
    // Style
    QColor m_pasteboard = QColor(0x23, 0x26, 0x2D);
    QSize m_artworkSize;
    qreal m_artworkDpr = 1;
    quint64 m_artworkRevision = 0;
    QImage m_frame;   // the viewport frame when the scene is painted offscreen (Skia engine, soft proof)
    QImage m_recycledFrame; // one exclusively owned buffer, consumed by the next CPU paint
    quint64 m_cpuFrameReuses = 0;
    QImage m_displayFrame;
    QTransform m_frameView;
    QString m_frameSkip, m_frameError;
    QRect m_pixelArea;   // document pixels being painted 1:1 for Pixel Preview; empty otherwise
    bool m_sceneDirty = true;
    std::shared_ptr<PaintDrawing> m_outlineDrawing;
    QStringList m_outlineIds;
    bool m_outlineWithPoints = false;
    quint64 m_outlineAnchorGen = 0;
    QColor m_outlineAccent;
    bool m_outlineSmooth = true;
    QHash<quint64,QPair<quint64,quint64>> m_outlinePhases;
    QTransform m_outlineView;
    QPointF m_outlineOffset;
    QRectF m_outlineCoverage;
    std::optional<QRectF> m_outlineRecordingClip;
    quint64 m_outlineCacheHits = 0;
    QStringList m_localNodeChanges, m_committedTransforms;
    std::optional<QPointF> m_committedTranslation;
    bool m_pdfTransformOnly = false;
    PdfBlend::PreviewCache m_pdfPreview;
    SceneRenderer::BoundsCache m_boundsCache;
    SceneRenderer::DrawingCache m_drawingCache;
    QTimer m_pdfNavigationTimer, m_pdfBackgroundTimer;
    bool m_pdfNavigating = false, m_pdfRefine = false;
    qint64 m_displayKey = 0;
    CanvasSurface::View m_displayView;
    CanvasSurface::Stats m_surfaceStats;
    std::shared_ptr<CanvasSurface::Completion> m_frameCompletion = std::make_shared<CanvasSurface::Completion>();
    QString m_renderingStatus;
    QString m_previewError;
    QVariantMap m_performanceReport;
    quint64 m_reportSequence = 0;
    bool m_auditRequested = false;
    RenderAudit *m_activeAudit = nullptr;
    quint64 m_sceneRenders = 0, m_overlayRenders = 0;
    double m_prepareMs = 0, m_overlayMs = 0, m_brushMs = 0, m_pointerMs = 0, m_syncDelayMs = 0;
    qint64 m_pointerDone = 0;
    // Live-gesture layer reuse. Non-zero only
    // while the document's sole change is what the pointer drags; the set
    // holds those nodes and their ancestors, whose layers must be re-recorded.
    quint64 m_liveGeneration = 0;
    QSet<QString> m_liveMoving, m_liveRoots;
    QStringList m_liveMovingIds;
    bool m_liveSafe = false, m_liveDropCache = false, m_transformCachesDirty = false;
    quint64 m_brushExpansions = 0;
    QColor m_guideColor = QColor(0x30, 0xB9, 0xE8, 178);
    QColor m_accent = QColor(0x27, 0xC2, 0xFF);
    QColor m_labelColor = QColor(0xA7, 0xB1, 0xC1);
    QColor m_gridColor = QColor(0x27, 0xC2, 0xFF, 40);
    QString m_fontFamily = QStringLiteral("Inter");
    // Live Corners & Live Repeat mirror axis drag state
    QString m_liveCornerNode;
    NodeProps m_liveCornerBefore;
    int m_liveCornerSub = -1;
    int m_liveCornerIdx = -1;
    bool m_liveCornerSingle = false;
    QPointF m_liveCornerVertex;
    QPointF m_liveCornerBisector;
    qreal m_liveCornerHalfAngle = 0;
    qreal m_liveCornerMaxR = 0;
    qreal m_liveCornerStartR = 0;
    QString m_liveCornerLabel;
    QString m_mirrorAxisNode;
    NodeProps m_mirrorAxisBefore;
    bool m_mirrorAxisRotate = false;
    // Interactive Intertwine zone drag state
    QString m_intertwineNode;
    NodeProps m_intertwineBefore;
    int m_intertwineZone = -1;
    int m_intertwineHandle = -1;   // 0..3 corners, 4 interior move/click, 5 Shift+drag new zone
    QPointF m_intertwineAnchor;
    QRectF m_intertwineOrigRect;
    QRectF m_intertwineNewRect;
    bool m_intertwineMoved = false;
    // Interactive Dimension handle drag state
    QString m_dimNode;
    QString m_dimKind;
    QList<qreal> m_dimParams;
    int m_dimHandle = -1;
    std::unique_ptr<Node> m_dimBefore;
    QString m_dimLabel;
    // Interactive Free Distort corner cage drag state
    QString m_freeDistortNode;
    NodeProps m_freeDistortBefore;
    int m_freeDistortEffectIndex = -1;
    int m_freeDistortCorner = -1;  // 0=tl, 1=tr, 2=br, 3=bl
    QRectF m_freeDistortBaseBox;
    QString m_freeDistortLabel;
};

// A gradient swatch: a horizontal strip of the stops over a checker, for
// The painted panel items — rulers, swatches, the outline pane — share this
// so the performance report can time them like the canvas overlays. Qt Quick
// paints each into its own texture.
class PanelPaintedItem : public QQuickPaintedItem {
    Q_OBJECT
    Q_PROPERTY(qreal lastPaintMs READ lastPaintMs)
    Q_PROPERTY(int paintCount READ paintCount)
public:
    using QQuickPaintedItem::QQuickPaintedItem;
    qreal lastPaintMs() const { return m_paintMs; }
    int paintCount() const { return m_paints; }
protected:
    // Times one paint; declare it first in the paint body.
    class Measure {
    public:
        explicit Measure(PanelPaintedItem *item) : m_item(item) { m_timer.start(); }
        ~Measure() { m_item->m_paintMs = m_timer.nsecsElapsed() / 1e6; ++m_item->m_paints; }
    private:
        PanelPaintedItem *m_item;
        QElapsedTimer m_timer;
    };
    qreal m_paintMs = 0;
    int m_paints = 0;
};

// colour wells and the gradient bar. `stops` is the Backend's stop list.
class GradientPreview : public PanelPaintedItem {
    Q_OBJECT
    Q_PROPERTY(QString workingSpace MEMBER m_workingSpace NOTIFY stopsChanged)
    Q_PROPERTY(QVariantList stops READ stops WRITE setStops NOTIFY stopsChanged)
    Q_PROPERTY(qreal radius MEMBER m_radius NOTIFY stopsChanged)
    Q_PROPERTY(bool checker MEMBER m_checker NOTIFY stopsChanged)
public:
    explicit GradientPreview(QQuickItem *parent = nullptr);
    QVariantList stops() const { return m_stops; }
    void setStops(const QVariantList &s);
    void paint(QPainter *p) override;
signals:
    void stopsChanged();
private:
    QVariantList m_stops;
    QString m_workingSpace = QStringLiteral("sRGB");
    qreal m_radius = 0;
    bool m_checker = true;
};

// A pattern swatch: the tile drawn repeating, for the Patterns tab. Takes
// either a document pattern id or a preset name, so the strip can show
// presets that are not in the document yet.
class PatternPreview : public PanelPaintedItem {
    Q_OBJECT
    Q_PROPERTY(Backend *controller READ backend WRITE setBackend NOTIFY changed)
    Q_PROPERTY(QString patternId READ patternId WRITE setPatternId NOTIFY changed)
    Q_PROPERTY(QString preset READ preset WRITE setPreset NOTIFY changed)
    Q_PROPERTY(qreal radius MEMBER m_radius NOTIFY changed)
public:
    explicit PatternPreview(QQuickItem *parent = nullptr);
    Backend *backend() const { return m_backend; }
    void setBackend(Backend *b);
    QString patternId() const { return m_id; }
    void setPatternId(const QString &id);
    QString preset() const { return m_preset; }
    void setPreset(const QString &p);
    void paint(QPainter *p) override;
signals:
    void changed();
private:
    QPointer<Backend> m_backend;
    QString m_id, m_preset;
    qreal m_radius = 0;
};

// A symbol swatch: the definition's content drawn to fit, for the Symbols
// tab and the Assets browser. Draws through the real renderer.
class SymbolPreview : public PanelPaintedItem {
    Q_OBJECT
    Q_PROPERTY(Backend *controller READ backend WRITE setBackend NOTIFY changed)
    Q_PROPERTY(QString symbolId READ symbolId WRITE setSymbolId NOTIFY changed)
    Q_PROPERTY(qreal radius MEMBER m_radius NOTIFY changed)
    Q_PROPERTY(qreal padding MEMBER m_padding NOTIFY changed)
    Q_PROPERTY(QColor background MEMBER m_background NOTIFY changed)
public:
    explicit SymbolPreview(QQuickItem *parent = nullptr);
    Backend *backend() const { return m_backend; }
    void setBackend(Backend *b);
    QString symbolId() const { return m_id; }
    void setSymbolId(const QString &id);
    void paint(QPainter *p) override;
signals:
    void changed();
private:
    QPointer<Backend> m_backend;
    QString m_id;
    qreal m_radius = 0, m_padding = 4;
    QColor m_background = Qt::white;
};

// The Typography workspace's outline pane: the selected text's glyph
// outlines fitted large, with the anchors marked, the baseline drawn and
// the size labelled.
class TextOutlinePreview : public PanelPaintedItem {
    Q_OBJECT
    Q_PROPERTY(Backend *controller READ backend WRITE setBackend NOTIFY changed)
    Q_PROPERTY(QColor background MEMBER m_background NOTIFY changed)
    Q_PROPERTY(QColor gridColor MEMBER m_grid NOTIFY changed)
    Q_PROPERTY(QColor accentColor MEMBER m_accent NOTIFY changed)
    Q_PROPERTY(QColor inkColor MEMBER m_ink NOTIFY changed)
    Q_PROPERTY(QColor labelColor MEMBER m_label NOTIFY changed)
    Q_PROPERTY(QString fontFamily MEMBER m_font NOTIFY changed)
    Q_PROPERTY(bool showNodes MEMBER m_nodes NOTIFY changed)
    Q_PROPERTY(qreal zoom READ zoom NOTIFY zoomChanged)
    Q_PROPERTY(int anchorCount READ anchorCount NOTIFY zoomChanged)
public:
    explicit TextOutlinePreview(QQuickItem *parent = nullptr);
    Backend *backend() const { return m_backend; }
    void setBackend(Backend *b);
    qreal zoom() const { return m_zoom; }
    int anchorCount() const { return m_anchorCount; }
    void paint(QPainter *p) override;
signals:
    void changed();
    void zoomChanged();
private:
    QPointer<Backend> m_backend;
    QColor m_background = QColor(0x11, 0x17, 0x22), m_grid = QColor(0x27, 0xC2, 0xFF, 28), m_accent = QColor(0x27, 0xC2, 0xFF), m_ink = QColor(0xE7, 0xED, 0xF7), m_label = QColor(0xA7, 0xB1, 0xC1);
    QString m_font = QStringLiteral("Inter");
    bool m_nodes = true;
    qreal m_zoom = 1;
    int m_anchorCount = 0;
};

class CanvasRuler : public PanelPaintedItem {
    Q_OBJECT
    Q_PROPERTY(VectorCanvas *canvas READ canvas WRITE setCanvas NOTIFY canvasChanged)
    Q_PROPERTY(bool vertical MEMBER m_vertical NOTIFY canvasChanged)
    Q_PROPERTY(QColor background MEMBER m_bg NOTIFY canvasChanged)
    Q_PROPERTY(QColor tickColor MEMBER m_tick NOTIFY canvasChanged)
    Q_PROPERTY(QColor textColor MEMBER m_text NOTIFY canvasChanged)
    Q_PROPERTY(QColor accentColor MEMBER m_accent NOTIFY canvasChanged)
    Q_PROPERTY(QString fontFamily MEMBER m_font NOTIFY canvasChanged)
public:
    explicit CanvasRuler(QQuickItem *parent = nullptr);
    VectorCanvas *canvas() const { return m_canvas; }
    void setCanvas(VectorCanvas *c);
    void paint(QPainter *p) override;
signals:
    void canvasChanged();
protected:
    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
    void mouseDoubleClickEvent(QMouseEvent *e) override;
private:
    VectorCanvas *m_canvas = nullptr;
    bool m_dragging = false;
    bool m_vertical = false;
    QColor m_bg = QColor(0x11, 0x17, 0x22), m_tick = QColor(0x72, 0x7E, 0x90), m_text = QColor(0xA7, 0xB1, 0xC1), m_accent = QColor(0x27, 0xC2, 0xFF);
    QString m_font = QStringLiteral("Inter");
};
