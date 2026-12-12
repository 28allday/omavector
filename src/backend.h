// The QML-facing facade: live documents, the selection, the current tool and
// appearance, and every command the menus, panels and canvas can issue.
// Nothing here draws; nothing in QML mutates the document.
#pragma once
#include <limits>
#include <functional>
class ExportTask;
class ImportTask;
class SnapshotJob;
struct SessionRestoreWork;
struct SessionDiscardWork;
struct NativeJob;
struct FileActionJob;
#include "core/commands.h"
#include "core/document.h"
#include "core/geometry.h"
#include <QColor>
#include <QPolygonF>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QJsonArray>
#include <QPolygonF>
#include <QRectF>
#include <QStringList>
#include <QUrl>
#include <QVariantList>

class ObjectModel;
class HistoryModel;

class ScriptLibrary;
class MacroRecorder;
class QFileSystemWatcher;
class QLockFile;
class WindowManager;
class QThread;
class QTextDocument;
struct DocumentPackageWork;
struct RecolorWork;

struct BackgroundSaveState;
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString version READ version CONSTANT)
    Q_PROPERTY(QVariantList documents READ documents NOTIFY documentsChanged)
    Q_PROPERTY(bool windowManagementEnabled READ windowManagementEnabled NOTIFY windowsChanged)
    Q_PROPERTY(QString windowId READ windowId NOTIFY windowsChanged)
    Q_PROPERTY(QVariantList otherWindows READ otherWindows NOTIFY windowsChanged)
    Q_PROPERTY(bool applicationQuitPending READ applicationQuitPending NOTIFY windowsChanged)
    Q_PROPERTY(QString activeDocumentId READ activeDocumentId NOTIFY activeDocumentChanged)
    Q_PROPERTY(QString title READ title NOTIFY documentChanged)
    Q_PROPERTY(QString filePath READ filePath NOTIFY documentChanged)
    Q_PROPERTY(bool saving READ saving NOTIFY savingChanged)
    Q_PROPERTY(bool canSaveInPlace READ canSaveInPlace NOTIFY documentChanged)
    Q_PROPERTY(QVariantMap importReport READ importReport NOTIFY documentChanged)
    Q_PROPERTY(bool dirty READ dirty NOTIFY documentChanged)
    Q_PROPERTY(bool restoringSession READ restoringSession NOTIFY openingChanged)
    Q_PROPERTY(bool sessionEnabled READ sessionEnabled NOTIFY sessionStateChanged)
    Q_PROPERTY(QString sessionNotice READ sessionNotice NOTIFY sessionStateChanged)
    Q_PROPERTY(QVariantMap externalDocument READ externalDocument NOTIFY externalFilesChanged)
    Q_PROPERTY(QVariantList linkedResources READ linkedResources NOTIFY externalFilesChanged)
    Q_PROPERTY(int externalIssueCount READ externalIssueCount NOTIFY externalFilesChanged)
    Q_PROPERTY(bool checkingExternalFiles READ checkingExternalFiles NOTIFY externalFilesChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusChanged)
    Q_PROPERTY(QString tool READ tool WRITE setTool NOTIFY toolChanged)
    Q_PROPERTY(QString toolLabel READ toolLabel NOTIFY toolChanged)
    // Appearance: the selection's when there is one, otherwise the defaults
    // new shapes will get. Setters follow the same rule.
    Q_PROPERTY(QColor fill READ fill WRITE setFill NOTIFY appearanceChanged)
    Q_PROPERTY(bool fillNone READ fillNone WRITE setFillNone NOTIFY appearanceChanged)
    Q_PROPERTY(QColor stroke READ stroke WRITE setStroke NOTIFY appearanceChanged)
    Q_PROPERTY(bool strokeNone READ strokeNone WRITE setStrokeNone NOTIFY appearanceChanged)
    Q_PROPERTY(qreal strokeWidth READ strokeWidth WRITE setStrokeWidth NOTIFY appearanceChanged)
    Q_PROPERTY(qreal opacity READ opacity WRITE setOpacity NOTIFY appearanceChanged)
    Q_PROPERTY(int strokeCap READ strokeCap WRITE setStrokeCap NOTIFY appearanceChanged)
    Q_PROPERTY(int strokeJoin READ strokeJoin WRITE setStrokeJoin NOTIFY appearanceChanged)
    Q_PROPERTY(QString blend READ blend WRITE setBlend NOTIFY appearanceChanged)
    Q_PROPERTY(bool dashed READ dashed WRITE setDashed NOTIFY appearanceChanged)
    Q_PROPERTY(qreal dashLength READ dashLength WRITE setDashLength NOTIFY appearanceChanged)
    Q_PROPERTY(qreal dashGap READ dashGap WRITE setDashGap NOTIFY appearanceChanged)
    Q_PROPERTY(QVariantList recentFiles READ recentFiles NOTIFY recentFilesChanged)
    Q_PROPERTY(qreal cornerRadius READ cornerRadius WRITE setCornerRadius NOTIFY appearanceChanged)
    // Arrowheads: the selection's start and end markers (preset
    // keys, empty = none) and their scale against the stroke width.
    Q_PROPERTY(QString markerStart READ markerStart WRITE setMarkerStart NOTIFY appearanceChanged)
    Q_PROPERTY(QString markerEnd READ markerEnd WRITE setMarkerEnd NOTIFY appearanceChanged)
    Q_PROPERTY(qreal markerScale READ markerScale WRITE setMarkerScale NOTIFY appearanceChanged)
    // Ellipse arcs: the selected ellipses' start/end angles
    // (degrees, 0 = 3 o'clock, anticlockwise on screen; equal = whole) and
    // kind (slice | chord | arc).
    Q_PROPERTY(qreal arcStart READ arcStart WRITE setArcStart NOTIFY appearanceChanged)
    Q_PROPERTY(qreal arcEnd READ arcEnd WRITE setArcEnd NOTIFY appearanceChanged)
    Q_PROPERTY(QString arcKind READ arcKind WRITE setArcKind NOTIFY appearanceChanged)
    Q_PROPERTY(bool selectionIsEllipse READ selectionIsEllipse NOTIFY selectionChanged)
    // Gradients: kind = none | color | linear | radial | reference.
    // `fill`/`stroke` above read and write the SELECTED STOP while the paint
    // is a gradient, so every colour control edits gradients too.
    Q_PROPERTY(QString fillKind READ fillKind NOTIFY appearanceChanged)
    Q_PROPERTY(QString selectedPart READ selectedPart NOTIFY selectionChanged)
    Q_PROPERTY(QString selectedPartName READ selectedPartName NOTIFY selectionChanged)
    Q_PROPERTY(bool partOverridden READ partOverridden NOTIFY appearanceChanged)
    Q_PROPERTY(QString fillPattern READ fillPattern NOTIFY appearanceChanged)
    Q_PROPERTY(QString strokePattern READ strokePattern NOTIFY appearanceChanged)
    Q_PROPERTY(QString strokeKind READ strokeKind NOTIFY appearanceChanged)
    Q_PROPERTY(QVariantList fillStops READ fillStops NOTIFY appearanceChanged)
    Q_PROPERTY(QVariantList strokeStops READ strokeStops NOTIFY appearanceChanged)
    Q_PROPERTY(QVariantList fillPreviewStops READ fillPreviewStops NOTIFY appearanceChanged)
    Q_PROPERTY(QVariantList strokePreviewStops READ strokePreviewStops NOTIFY appearanceChanged)
    Q_PROPERTY(qreal fillAngle READ fillAngle NOTIFY appearanceChanged)
    Q_PROPERTY(qreal strokeAngle READ strokeAngle NOTIFY appearanceChanged)
    Q_PROPERTY(int fillSpread READ fillSpread NOTIFY appearanceChanged)
    Q_PROPERTY(int strokeSpread READ strokeSpread NOTIFY appearanceChanged)
    Q_PROPERTY(int selectedStop READ selectedStop WRITE setSelectedStop NOTIFY appearanceChanged)
    // Gradient mesh: the mesh point the colour controls edit, and
    // the grid the Mesh tool's options bar / Object ▸ Create Gradient Mesh use.
    Q_PROPERTY(int selectedMeshCorner READ selectedMeshCorner WRITE setSelectedMeshCorner NOTIFY appearanceChanged)
    Q_PROPERTY(int selectedFreeformPoint READ selectedFreeformPoint WRITE setSelectedFreeformPoint NOTIFY appearanceChanged)
    Q_PROPERTY(QString freeformTarget READ freeformTarget NOTIFY appearanceChanged)
    Q_PROPERTY(bool freeformActive READ freeformActive NOTIFY appearanceChanged)
    Q_PROPERTY(bool freeformLineMode READ freeformLineMode WRITE setFreeformLineMode NOTIFY appearanceChanged)
    Q_PROPERTY(bool meshSmooth READ meshSmooth WRITE setMeshSmooth NOTIFY appearanceChanged)   // bicubic colour
    Q_PROPERTY(QString meshTarget READ meshTarget NOTIFY appearanceChanged)                    // "fill" or "stroke": the mesh the tool edits
    Q_PROPERTY(bool selectionHasEnvelope READ selectionHasEnvelope NOTIFY appearanceChanged)
    Q_PROPERTY(bool canPuppetWarp READ canPuppetWarp NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionHasPuppet READ selectionHasPuppet NOTIFY appearanceChanged)
    Q_PROPERTY(QVariantList puppetPins READ puppetPins NOTIFY appearanceChanged)
    Q_PROPERTY(int selectedPuppetPin READ selectedPuppetPin WRITE setSelectedPuppetPin NOTIFY appearanceChanged)
    // Brushes: the selection's
    // brush as {kind, symbol, size, spacing, rotation, along, flip} (kind ""
    // = none) and the brush the Paintbrush tool paints with (empty = the
    // calligraphic outline).
    Q_PROPERTY(bool selectionHasBrush READ selectionHasBrush NOTIFY appearanceChanged)
    Q_PROPERTY(QVariantMap selectionBrush READ selectionBrush NOTIFY appearanceChanged)
    Q_PROPERTY(QVariantMap currentBrush READ currentBrush WRITE setCurrentBrush NOTIFY prefsChanged)
    Q_PROPERTY(QColor brushColor READ brushColor WRITE setBrushColor NOTIFY appearanceChanged)
    Q_PROPERTY(QVariantList documentBrushPresets READ documentBrushPresets NOTIFY structureChanged)
    Q_PROPERTY(int meshRows READ meshRows WRITE setMeshRows NOTIFY toolChanged)
    Q_PROPERTY(int meshCols READ meshCols WRITE setMeshCols NOTIFY toolChanged)
    Q_PROPERTY(QVariantList documentGradients READ documentGradients NOTIFY structureChanged)
    Q_PROPERTY(QStringList savedSelections READ savedSelections NOTIFY structureChanged)
    // The appearance stack: the first selected object's extra
    // fills/strokes (bottom first) and live effects (in order), the base
    // paint order, and the graphic styles (document-saved plus presets).
    Q_PROPERTY(QVariantList appearanceExtras READ appearanceExtras NOTIFY appearanceChanged)
    Q_PROPERTY(QVariantList appearanceEffects READ appearanceEffects NOTIFY appearanceChanged)
    Q_PROPERTY(bool strokeBelow READ strokeBelow WRITE setStrokeBelow NOTIFY appearanceChanged)
    Q_PROPERTY(bool selectionHasStack READ selectionHasStack NOTIFY appearanceChanged)
    Q_PROPERTY(QVariantList documentGraphicStyles READ documentGraphicStyles NOTIFY structureChanged)
    // Global colours: named, and every paint that follows one moves with it.
    Q_PROPERTY(QVariantList globalColors READ globalColors NOTIFY structureChanged)
    Q_PROPERTY(QStringList effectTypes READ effectTypes CONSTANT)
    Q_PROPERTY(QStringList documentPatternIds READ documentPatterns NOTIFY structureChanged)
    // Symbols: the document's definitions, whether the selection
    // is an instance, and the symbol edit session (isolation mode).
    Q_PROPERTY(QVariantList documentSymbols READ documentSymbols NOTIFY structureChanged)
    Q_PROPERTY(int symbolCount READ symbolCount NOTIFY structureChanged)
    Q_PROPERTY(bool selectionIsSymbol READ selectionIsSymbol NOTIFY selectionChanged)
    // Instance tint: the first selected instance's tint colour and amount (0 = none).
    Q_PROPERTY(QColor selectionTint READ selectionTint NOTIFY appearanceChanged)
    Q_PROPERTY(qreal selectionTintAmount READ selectionTintAmount NOTIFY appearanceChanged)
    Q_PROPERTY(QString selectionSymbolId READ selectionSymbolId NOTIFY selectionChanged)
    Q_PROPERTY(QString editingSymbol READ editingSymbol NOTIFY symbolEditChanged)
    Q_PROPERTY(QString editingSymbolName READ editingSymbolName NOTIFY symbolEditChanged)
    // Group isolation: clicks pick objects inside this group instead of the group.
    Q_PROPERTY(QString isolatedGroup READ isolatedGroup NOTIFY isolationChanged)
    Q_PROPERTY(int editingSymbolInstances READ editingSymbolInstances NOTIFY symbolEditChanged)
    // Clip editing: a clipping path or opacity mask edited in
    // place through the same isolation session; the clipped object's id and
    // "clip" | "mask" while one is open.
    Q_PROPERTY(QString editingClip READ editingClip NOTIFY clipEditChanged)
    Q_PROPERTY(QString editingClipKind READ editingClipKind NOTIFY clipEditChanged)
    Q_PROPERTY(QString editingClipName READ editingClipName NOTIFY clipEditChanged)
    // Pattern tile editing: the document pattern whose tile is
    // open in the isolation session, laid out where the first object that
    // uses it paints it.
    Q_PROPERTY(QString editingPattern READ editingPattern NOTIFY patternEditChanged)
    // Selection
    Q_PROPERTY(QStringList selectedIds READ selectedIds NOTIFY selectionChanged)
    Q_PROPERTY(int selectedCount READ selectedCount NOTIFY selectionChanged)
    Q_PROPERTY(QRectF selectionBounds READ selectionBounds NOTIFY selectionGeometryChanged)
    Q_PROPERTY(QRectF selectionExportBounds READ selectionExportBounds NOTIFY selectionGeometryChanged)
    Q_PROPERTY(QString selectionName READ selectionName NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionType READ selectionType NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionText READ selectionText WRITE setSelectionText NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionFontSize READ selectionFontSize WRITE setSelectionFontSize NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionFontFamily READ selectionFontFamily WRITE setSelectionFontFamily NOTIFY selectionChanged)
    Q_PROPERTY(int selectionFontWeight READ selectionFontWeight WRITE setSelectionFontWeight NOTIFY selectionChanged)
    // Typography: every text property of the selection. Getters
    // read the first selected text; setters write every selected text.
    Q_PROPERTY(QString selectionTextKind READ selectionTextKind NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionItalic READ selectionItalic WRITE setSelectionItalic NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionLeading READ selectionLeading WRITE setSelectionLeading NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionAutoLeading READ selectionAutoLeading NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionLeadingAutomatic READ selectionLeadingAutomatic WRITE setSelectionLeadingAutomatic NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionLeadingMixed READ selectionLeadingMixed NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionAutoLeadingPercent READ selectionAutoLeadingPercent WRITE setSelectionAutoLeadingPercent NOTIFY selectionChanged)
    Q_PROPERTY(int selectionLeadingType READ selectionLeadingType WRITE setSelectionLeadingType NOTIFY selectionChanged)
    Q_PROPERTY(QVariantMap selectionParagraphFormat READ selectionParagraphFormat NOTIFY selectionChanged)
    Q_PROPERTY(bool paragraphEditContext READ paragraphEditContext WRITE setParagraphEditContext NOTIFY editRangeChanged)
    Q_PROPERTY(qreal selectionTracking READ selectionTracking WRITE setSelectionTracking NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionWordSpacing READ selectionWordSpacing WRITE setSelectionWordSpacing NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionBaselineShift READ selectionBaselineShift WRITE setSelectionBaselineShift NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionScaleX READ selectionScaleX WRITE setSelectionScaleX NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionScaleY READ selectionScaleY WRITE setSelectionScaleY NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionCharacterScaleX READ selectionCharacterScaleX WRITE setSelectionCharacterScaleX NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionCharacterScaleY READ selectionCharacterScaleY WRITE setSelectionCharacterScaleY NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionCharacterScaleXMixed READ selectionCharacterScaleXMixed NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionCharacterScaleYMixed READ selectionCharacterScaleYMixed NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionTextAlign READ selectionTextAlign WRITE setSelectionTextAlign NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionDecoration READ selectionDecoration WRITE setSelectionDecoration NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionCase READ selectionCase WRITE setSelectionCase NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionLanguage READ selectionLanguage WRITE setSelectionLanguage NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionStartOffset READ selectionStartOffset WRITE setSelectionStartOffset NOTIFY selectionChanged)
    Q_PROPERTY(QVariantMap selectionFeatures READ selectionFeatures NOTIFY selectionChanged)
    Q_PROPERTY(QVariantMap selectionAxes READ selectionAxes NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionTextOverflow READ selectionTextOverflow NOTIFY selectionChanged)
    // Paragraph: indents, space around paragraphs, hyphenation, vertical writing, threads.
    Q_PROPERTY(qreal selectionIndentLeft READ selectionIndentLeft WRITE setSelectionIndentLeft NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionIndentRight READ selectionIndentRight WRITE setSelectionIndentRight NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionIndentFirst READ selectionIndentFirst WRITE setSelectionIndentFirst NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionSpaceBefore READ selectionSpaceBefore WRITE setSelectionSpaceBefore NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionSpaceAfter READ selectionSpaceAfter WRITE setSelectionSpaceAfter NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionHyphenate READ selectionHyphenate WRITE setSelectionHyphenate NOTIFY selectionChanged)
    Q_PROPERTY(QVariantList hyphenationLanguages READ hyphenationLanguages CONSTANT)
    Q_PROPERTY(QVariantMap selectionHyphenationDictionary READ selectionHyphenationDictionary NOTIFY selectionChanged)
    Q_PROPERTY(QVariantList selectionTabs READ selectionTabs NOTIFY tabContextChanged)
    Q_PROPERTY(int tabParagraph READ tabParagraph WRITE setTabParagraph NOTIFY tabContextChanged) // -1 = story defaults
    Q_PROPERTY(QVariantList tabParagraphs READ tabParagraphs NOTIFY tabContextChanged)
    Q_PROPERTY(bool selectionTabOverride READ selectionTabOverride NOTIFY tabContextChanged)
    Q_PROPERTY(qreal tabRulerWidth READ tabRulerWidth NOTIFY tabContextChanged)
    Q_PROPERTY(bool selectionVertical READ selectionVertical WRITE setSelectionVertical NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionDirection READ selectionDirection WRITE setSelectionDirection NOTIFY selectionChanged)   // "" | ltr | rtl
    Q_PROPERTY(bool selectionLinked READ selectionLinked NOTIFY selectionChanged)
    Q_PROPERTY(bool canLinkTextFrames READ canLinkTextFrames NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionThreadInfo READ selectionThreadInfo NOTIFY selectionChanged)
    // Mixed formatting: while the inline editor has a selection
    // it reports the range here, and the character controls apply to that
    // range instead of the whole text.
    Q_PROPERTY(int editRangeStart READ editRangeStart NOTIFY editRangeChanged)
    Q_PROPERTY(int editRangeLength READ editRangeLength NOTIFY editRangeChanged)
    Q_PROPERTY(bool selectionHasRuns READ selectionHasRuns NOTIFY selectionChanged)
    Q_PROPERTY(QRectF selectionTextBox READ selectionTextBox NOTIFY selectionChanged)
    Q_PROPERTY(int selectionLineCount READ selectionLineCount NOTIFY selectionChanged)
    Q_PROPERTY(bool canTextOnPath READ canTextOnPath NOTIFY selectionChanged)
    Q_PROPERTY(QVariantList documentTextStyles READ documentTextStyles NOTIFY structureChanged)
    Q_PROPERTY(int anchorCount READ anchorCount NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionClipped READ selectionClipped NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionMasked READ selectionMasked NOTIFY selectionChanged)
    Q_PROPERTY(bool canMakeClip READ canMakeClip NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionIsGroup READ selectionIsGroup NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionIsCompound READ selectionIsCompound NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionIsLivePaint READ selectionIsLivePaint NOTIFY selectionChanged)
    Q_PROPERTY(bool livePaintEdges READ livePaintEdges WRITE setLivePaintEdges NOTIFY appearanceChanged)
    Q_PROPERTY(QString selectionCompoundOp READ selectionCompoundOp NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionIsPath READ selectionIsPath NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionIsText READ selectionIsText NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionAllText READ selectionAllText NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionIsRect READ selectionIsRect NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionIsImage READ selectionIsImage NOTIFY selectionChanged)
    // Image: "stretch" (preserveAspectRatio none), "fit" (meet) or "fill" (slice).
    Q_PROPERTY(QString imageFit READ imageFit WRITE setImageFit NOTIFY appearanceChanged)
    // History
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY historyChanged)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY historyChanged)
    Q_PROPERTY(QString undoText READ undoText NOTIFY historyChanged)
    Q_PROPERTY(QString redoText READ redoText NOTIFY historyChanged)
    // Structure
    Q_PROPERTY(QVariantList artboards READ artboardList NOTIFY structureChanged)
    Q_PROPERTY(QString documentUnit READ documentUnit NOTIFY unitsChanged)
    Q_PROPERTY(QString unitLabel READ unitLabel NOTIFY unitsChanged)
    Q_PROPERTY(qreal unitScale READ unitScale NOTIFY unitsChanged)
    Q_PROPERTY(int unitDecimals READ unitDecimals NOTIFY unitsChanged)
    Q_PROPERTY(QPointF unitOrigin READ unitOrigin NOTIFY unitsChanged)
    Q_PROPERTY(QVariantMap documentUnits READ documentUnits NOTIFY unitsChanged)
    // Slices: named export regions, drawn on the canvas when shown.
    Q_PROPERTY(QVariantList slices READ sliceList NOTIFY structureChanged)
    Q_PROPERTY(bool showSlices READ showSlices WRITE setShowSlices NOTIFY viewChanged)
    Q_PROPERTY(bool showSelfIntersections READ showSelfIntersections WRITE setShowSelfIntersections NOTIFY viewChanged)
    Q_PROPERTY(bool showBleed READ showBleed WRITE setShowBleed NOTIFY viewChanged)
    Q_PROPERTY(int tracePreviewCount READ tracePreviewCount NOTIFY tracePreviewChanged)
    Q_PROPERTY(bool tracePreviewBusy READ tracePreviewBusy NOTIFY tracePreviewChanged)
    Q_PROPERTY(bool tracePreviewVisible READ tracePreviewVisible WRITE setTracePreviewVisible NOTIFY tracePreviewChanged)
    // Colour: the document's working space; soft proof and gamut warning are view state.
    Q_PROPERTY(QVariantMap colorSettings READ colorSettings NOTIFY structureChanged)
    Q_PROPERTY(QString colorError READ colorError NOTIFY structureChanged)
    Q_PROPERTY(QString colorProfile READ colorProfile WRITE setColorProfile NOTIFY structureChanged)
    Q_PROPERTY(QStringList colorProfiles READ colorProfiles CONSTANT)
    Q_PROPERTY(bool overprintPreview READ overprintPreview WRITE setOverprintPreview NOTIFY viewChanged)
    Q_PROPERTY(QString proofMode READ proofMode WRITE setProofMode NOTIFY viewChanged)      // off | srgb | gray | cmyk
    Q_PROPERTY(bool gamutWarning READ gamutWarning WRITE setGamutWarning NOTIFY viewChanged)
    Q_PROPERTY(int objectCount READ objectCount NOTIFY structureChanged)
    Q_PROPERTY(QString activeLayerId READ activeLayerId WRITE setActiveLayer NOTIFY structureChanged)
    Q_PROPERTY(QVariantList documentColors READ documentColors NOTIFY structureChanged)
    Q_PROPERTY(int referencePaints READ referencePaints NOTIFY structureChanged)
    // View options shared by menus and the canvas
    Q_PROPERTY(bool outlineMode READ outlineMode WRITE setOutlineMode NOTIFY viewChanged)
    // Pixel Preview: the canvas shows the artwork rasterised at 100%, one
    // document pixel per pixel, enlarged without smoothing. A window view
    // state: kept across document tabs, never saved in a document.
    Q_PROPERTY(bool pixelPreview READ pixelPreview WRITE setPixelPreview NOTIFY viewChanged)
    Q_PROPERTY(bool showGrid READ showGrid WRITE setShowGrid NOTIFY viewChanged)
    Q_PROPERTY(bool snapToGrid READ snapToGrid WRITE setSnapToGrid NOTIFY viewChanged)
    Q_PROPERTY(qreal gridSize READ gridSize WRITE setGridSize NOTIFY viewChanged)
    // Named grids: the document's grids and which is active.
    // The grid* properties read and write the active one when there is
    // any, else the application preference.
    Q_PROPERTY(QVariantList grids READ gridList NOTIFY structureChanged)
    Q_PROPERTY(QString activeGridId READ activeGridId WRITE setActiveGrid NOTIFY structureChanged)
    Q_PROPERTY(QColor gridColor READ gridColor NOTIFY viewChanged)
    // Grid kind: "rect" | "iso" | "polar". Isometric lines lean
    // ±gridAngle from horizontal; the polar grid has gridDivisions spokes
    // and rings gridSize apart around the first artboard's centre.
    Q_PROPERTY(QString gridKind READ gridKind WRITE setGridKind NOTIFY viewChanged)
    Q_PROPERTY(bool canMakeSolid3D READ canMakeSolid3D NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionHasSolid3D READ selectionHasSolid3D NOTIFY selectionChanged)
    Q_PROPERTY(QVariantMap solid3DSettings READ solid3DSettings NOTIFY appearanceChanged)
    Q_PROPERTY(bool perspectiveActive READ perspectiveActive NOTIFY viewChanged)
    Q_PROPERTY(QVariantMap perspectiveSettings READ perspectiveSettings NOTIFY viewChanged)
    Q_PROPERTY(qreal gridAngle READ gridAngle WRITE setGridAngle NOTIFY viewChanged)
    Q_PROPERTY(int gridDivisions READ gridDivisions WRITE setGridDivisions NOTIFY viewChanged)
    Q_PROPERTY(bool showArtboardLabels READ showArtboardLabels WRITE setShowArtboardLabels NOTIFY overlaysChanged)
    Q_PROPERTY(bool smartGuides READ smartGuides WRITE setSmartGuides NOTIFY viewChanged)
    // Tool options (Polygon / Star / Pencil); Up/Down while drawing also change the counts.
    Q_PROPERTY(qreal roundedRectRadius READ roundedRectRadius WRITE setRoundedRectRadius NOTIFY viewChanged)
    Q_PROPERTY(qreal arcBend READ arcBend WRITE setArcBend NOTIFY viewChanged)
    Q_PROPERTY(int rectGridRows READ rectGridRows WRITE setRectGridRows NOTIFY viewChanged)
    Q_PROPERTY(int rectGridColumns READ rectGridColumns WRITE setRectGridColumns NOTIFY viewChanged)
    Q_PROPERTY(int polarGridRings READ polarGridRings WRITE setPolarGridRings NOTIFY viewChanged)
    Q_PROPERTY(int polarGridSpokes READ polarGridSpokes WRITE setPolarGridSpokes NOTIFY viewChanged)
    Q_PROPERTY(int polygonSides READ polygonSides WRITE setPolygonSides NOTIFY viewChanged)
    Q_PROPERTY(int spiralSegments READ spiralSegments WRITE setSpiralSegments NOTIFY viewChanged)   // quarter turns
    Q_PROPERTY(int spiralDecay READ spiralDecay WRITE setSpiralDecay NOTIFY viewChanged)            // % per turn
    Q_PROPERTY(qreal arrowHead READ arrowHead WRITE setArrowHead NOTIFY viewChanged)                 // head length, px
    Q_PROPERTY(qreal arrowHeadWidth READ arrowHeadWidth WRITE setArrowHeadWidth NOTIFY viewChanged)
    Q_PROPERTY(qreal arrowShaft READ arrowShaft WRITE setArrowShaft NOTIFY viewChanged)
    Q_PROPERTY(qreal calloutRadius READ calloutRadius WRITE setCalloutRadius NOTIFY viewChanged)
    Q_PROPERTY(qreal shapeGap READ shapeGap WRITE setShapeGap NOTIFY viewChanged)
    Q_PROPERTY(int shapeRegionCount READ shapeRegionCount NOTIFY sceneChanged)
    Q_PROPERTY(int starPoints READ starPoints WRITE setStarPoints NOTIFY viewChanged)
    Q_PROPERTY(qreal starRatio READ starRatio WRITE setStarRatio NOTIFY viewChanged)
    Q_PROPERTY(qreal pencilSmoothing READ pencilSmoothing WRITE setPencilSmoothing NOTIFY viewChanged)
    Q_PROPERTY(bool snapToGuides READ snapToGuides WRITE setSnapToGuides NOTIFY viewChanged)
    Q_PROPERTY(qreal brushWidth READ brushWidth WRITE setBrushWidth NOTIFY viewChanged)
    Q_PROPERTY(qreal eraserWidth READ eraserWidth WRITE setEraserWidth NOTIFY viewChanged)
    Q_PROPERTY(qreal blobWidth READ blobWidth WRITE setBlobWidth NOTIFY viewChanged)
    Q_PROPERTY(qreal reshapeRadius READ reshapeRadius WRITE setReshapeRadius NOTIFY viewChanged)
    Q_PROPERTY(bool pressureEnabled READ pressureEnabled WRITE setPressureEnabled NOTIFY viewChanged)
    Q_PROPERTY(qreal calligraphyWidth READ calligraphyWidth WRITE setCalligraphyWidth NOTIFY viewChanged)
    Q_PROPERTY(qreal calligraphyAngle READ calligraphyAngle WRITE setCalligraphyAngle NOTIFY viewChanged)
    Q_PROPERTY(qreal calligraphyThinness READ calligraphyThinness WRITE setCalligraphyThinness NOTIFY viewChanged)
    Q_PROPERTY(qreal calligraphyFixation READ calligraphyFixation WRITE setCalligraphyFixation NOTIFY viewChanged)
    Q_PROPERTY(bool calligraphyTilt READ calligraphyTilt WRITE setCalligraphyTilt NOTIFY viewChanged)
    Q_PROPERTY(qreal strokeStabilisation READ strokeStabilisation WRITE setStrokeStabilisation NOTIFY viewChanged)
    Q_PROPERTY(QColor blobColor READ blobColor NOTIFY appearanceChanged)
    // Preferences (Edit ▸ Preferences…), kept in the settings.
    Q_PROPERTY(int autosaveMinutes READ autosaveMinutes WRITE setAutosaveMinutes NOTIFY prefsChanged)
    Q_PROPERTY(bool embedImages READ embedImages WRITE setEmbedImages NOTIFY prefsChanged)
    Q_PROPERTY(qreal nudgeStep READ nudgeStep WRITE setNudgeStep NOTIFY prefsChanged)
    Q_PROPERTY(int magicTolerance READ magicTolerance WRITE setMagicTolerance NOTIFY prefsChanged)   // Select ▸ Same ▸ Similar…: RGB distance, 0..255
    Q_PROPERTY(QString eyedropperMode READ eyedropperMode WRITE setEyedropperMode NOTIFY viewChanged)   // appearance | fill | stroke | text
    Q_PROPERTY(QString freeTransformMode READ freeTransformMode WRITE setFreeTransformMode NOTIFY viewChanged)   // free | perspective | distort
    // Additional Illustrator-style tools: Liquify, Blend, Symbol Sprayer, Slice, Live Paint Selection, Graph.
    Q_PROPERTY(QString liquifyMode READ liquifyMode WRITE setLiquifyMode NOTIFY viewChanged)                     // warp | twirl | pucker | bloat | scallop | crystallize | wrinkle
    Q_PROPERTY(qreal liquifyRadius READ liquifyRadius WRITE setLiquifyRadius NOTIFY viewChanged)
    Q_PROPERTY(qreal liquifyIntensity READ liquifyIntensity WRITE setLiquifyIntensity NOTIFY viewChanged)
    Q_PROPERTY(int blendSteps READ blendSteps WRITE setBlendSteps NOTIFY viewChanged)
    Q_PROPERTY(QString symbolSprayMode READ symbolSprayMode WRITE setSymbolSprayMode NOTIFY viewChanged)         // spray | shift | scrunch | size | spin | stain | screen
    Q_PROPERTY(qreal symbolSprayRadius READ symbolSprayRadius WRITE setSymbolSprayRadius NOTIFY viewChanged)
    Q_PROPERTY(qreal symbolSprayDensity READ symbolSprayDensity WRITE setSymbolSprayDensity NOTIFY viewChanged)
    Q_PROPERTY(QString activeSymbolId READ activeSymbolId WRITE setActiveSymbolId NOTIFY structureChanged)
    Q_PROPERTY(int selectedSliceIndex READ selectedSliceIndex WRITE setSelectedSliceIndex NOTIFY structureChanged)
    Q_PROPERTY(int livePaintSelectionCount READ livePaintSelectionCount NOTIFY selectionChanged)
    Q_PROPERTY(QString graphType READ graphType WRITE setGraphType NOTIFY viewChanged)                           // column | bar | line | pie | area
    Q_PROPERTY(QString graphData READ graphData WRITE setGraphData NOTIFY viewChanged)
    Q_PROPERTY(bool selectionIsGraph READ selectionIsGraph NOTIFY selectionChanged)
    // Live Corners, Live Repeat, Drawing Modes, Navigator, Live Blend, Text Wrap, Glyphs panel.
    Q_PROPERTY(bool selectionHasLiveCorners READ selectionHasLiveCorners NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionLiveCornerRadius READ selectionLiveCornerRadius NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionLiveCornerStyle READ selectionLiveCornerStyle NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionIsRepeat READ selectionIsRepeat NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionRepeatKind READ selectionRepeatKind NOTIFY selectionChanged)
    Q_PROPERTY(QVariantMap selectionRepeatInfo READ selectionRepeatInfo NOTIFY selectionChanged)
    Q_PROPERTY(QString drawMode READ drawMode WRITE setDrawMode NOTIFY viewChanged)                               // normal | behind | inside
    Q_PROPERTY(QString drawInsideTargetId READ drawInsideTargetId NOTIFY viewChanged)
    Q_PROPERTY(bool canDrawInside READ canDrawInside NOTIFY selectionChanged)
    Q_PROPERTY(bool showNavigator READ showNavigator WRITE setShowNavigator NOTIFY viewChanged)
    Q_PROPERTY(QString navigatorDataUri READ navigatorDataUri NOTIFY navigatorChanged)
    Q_PROPERTY(QRectF navigatorBounds READ navigatorBounds NOTIFY navigatorChanged)
    Q_PROPERTY(bool selectionIsLiveBlend READ selectionIsLiveBlend NOTIFY selectionChanged)
    Q_PROPERTY(QVariantMap selectionBlendInfo READ selectionBlendInfo NOTIFY selectionChanged)
    Q_PROPERTY(bool canReplaceBlendSpine READ canReplaceBlendSpine NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionHasTextWrap READ selectionHasTextWrap NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionTextWrapOffset READ selectionTextWrapOffset NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionIgnoreTextWrap READ selectionIgnoreTextWrap NOTIFY selectionChanged)
    Q_PROPERTY(bool showGlyphsPanel READ showGlyphsPanel WRITE setShowGlyphsPanel NOTIFY viewChanged)
    // Colour Guide, Multi-column Area Type, Custom Shortcuts, Path Guides, Pattern Tiling, Variables & Links
    Q_PROPERTY(bool showColorGuide READ showColorGuide WRITE setShowColorGuide NOTIFY viewChanged)
    Q_PROPERTY(int selectionTextColumns READ selectionTextColumns WRITE setSelectionTextColumns NOTIFY selectionChanged)
    Q_PROPERTY(qreal selectionTextColumnGutter READ selectionTextColumnGutter WRITE setSelectionTextColumnGutter NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionTextAutoSize READ selectionTextAutoSize WRITE setSelectionTextAutoSize NOTIFY selectionChanged)
    Q_PROPERTY(QVariantMap customShortcuts READ customShortcuts NOTIFY prefsChanged)
    Q_PROPERTY(bool selectionIsGuide READ selectionIsGuide NOTIFY selectionChanged)
    Q_PROPERTY(bool canMakePathGuides READ canMakePathGuides NOTIFY selectionChanged)
    Q_PROPERTY(QString editingPatternTileType READ editingPatternTileType NOTIFY symbolEditChanged)
    Q_PROPERTY(qreal editingPatternBrickOffset READ editingPatternBrickOffset NOTIFY symbolEditChanged)
    Q_PROPERTY(QString variablesCsv READ variablesCsv WRITE setVariablesCsv NOTIFY structureChanged)
    Q_PROPERTY(QStringList variableColumns READ variableColumns NOTIFY structureChanged)
    Q_PROPERTY(int variableRowCount READ variableRowCount NOTIFY structureChanged)
    Q_PROPERTY(int activeVariableRow READ activeVariableRow NOTIFY structureChanged)
    Q_PROPERTY(QString selectionVariableBinding READ selectionVariableBinding NOTIFY selectionChanged)
    Q_PROPERTY(QVariantList embeddedImages READ embeddedImages NOTIFY structureChanged)
    // Key Object, Transform Each, Select Extras, Intertwine, Global Edit, Asset Export, Separations, Dimensions, Trace, Width Profiles/Bristle, 3D Map Art, Artboard Extras, Mockup
    Q_PROPERTY(QString keyObjectId READ keyObjectId WRITE setKeyObjectId NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionIsIntertwine READ selectionIsIntertwine NOTIFY selectionChanged)
    Q_PROPERTY(QVariantList selectionIntertwineZones READ selectionIntertwineZones NOTIFY selectionChanged)
    Q_PROPERTY(bool globalEditActive READ globalEditActive NOTIFY selectionChanged)
    Q_PROPERTY(int globalEditMatchCount READ globalEditMatchCount NOTIFY selectionChanged)
    Q_PROPERTY(QStringList globalEditMatchIds READ globalEditMatchIds NOTIFY selectionChanged)
    Q_PROPERTY(QVariantList exportAssets READ exportAssets NOTIFY structureChanged)
    Q_PROPERTY(bool showSeparationsPreview READ showSeparationsPreview WRITE setShowSeparationsPreview NOTIFY viewChanged)
    Q_PROPERTY(bool plateCyan READ plateCyan WRITE setPlateCyan NOTIFY viewChanged)
    Q_PROPERTY(bool plateMagenta READ plateMagenta WRITE setPlateMagenta NOTIFY viewChanged)
    Q_PROPERTY(bool plateYellow READ plateYellow WRITE setPlateYellow NOTIFY viewChanged)
    Q_PROPERTY(bool plateBlack READ plateBlack WRITE setPlateBlack NOTIFY viewChanged)
    Q_PROPERTY(bool inkLimitEnabled READ inkLimitEnabled WRITE setInkLimitEnabled NOTIFY viewChanged)
    Q_PROPERTY(int inkLimitPercent READ inkLimitPercent WRITE setInkLimitPercent NOTIFY viewChanged)
    Q_PROPERTY(QString separationsPreviewUri READ separationsPreviewUri NOTIFY viewChanged)
    Q_PROPERTY(int separationsPeakTac READ separationsPeakTac NOTIFY viewChanged)
    Q_PROPERTY(QStringList widthProfilePresets READ widthProfilePresets NOTIFY prefsChanged)
    Q_PROPERTY(QString selectionWidthProfile READ selectionWidthProfile NOTIFY selectionChanged)
    Q_PROPERTY(bool selectionHasBristle READ selectionHasBristle NOTIFY selectionChanged)
    Q_PROPERTY(QString selectionSolid3DMapSymbol READ selectionSolid3DMapSymbol NOTIFY selectionChanged)
    // Guides are document state (saved in the file, undoable).
    Q_PROPERTY(bool guidesVisible READ guidesVisible WRITE setGuidesVisible NOTIFY guidesChanged)
    Q_PROPERTY(bool guidesLocked READ guidesLocked WRITE setGuidesLocked NOTIFY guidesChanged)
    Q_PROPERTY(int guideCount READ guideCount NOTIFY guidesChanged)
    Q_PROPERTY(QVariantList guides READ guideList NOTIFY guidesChanged)
    Q_PROPERTY(bool smoothPreview READ smoothPreview WRITE setSmoothPreview NOTIFY viewChanged)
    // The viewport's paint engine: "skia" when the build has
    // it, else "qt". Thumbnails and exports always use the Qt reference.
    Q_PROPERTY(QString renderEngine READ renderEngine WRITE setRenderEngine NOTIFY prefsChanged)
    Q_PROPERTY(QString printProfile READ printProfile WRITE setPrintProfile NOTIFY prefsChanged)   // CMYK ICC path; "" = the first one found
    Q_PROPERTY(QString printProfileName READ printProfileName NOTIFY prefsChanged)
    Q_PROPERTY(QVariantList printProfiles READ printProfiles CONSTANT)                            // [{path, name}] found on disk
    Q_PROPERTY(int printIntent READ printIntent WRITE setPrintIntent NOTIFY prefsChanged)          // ICC rendering intent into the press space
    Q_PROPERTY(QStringList printIntents READ printIntents CONSTANT)
    Q_PROPERTY(bool hasSkia READ hasSkia CONSTANT)
    // Export: the queue and whether it is running.
    Q_PROPERTY(QVariantList exportQueue READ exportQueue NOTIFY exportQueueChanged)
    Q_PROPERTY(QVariantList exportPresets READ exportPresets NOTIFY exportPresetsChanged)
    Q_PROPERTY(bool opening READ opening NOTIFY openingChanged)
    Q_PROPERTY(QVariantMap lastImportResult READ lastImportResult NOTIFY openingChanged)
    Q_PROPERTY(bool nativeRunning READ nativeRunning NOTIFY nativeChanged)
    Q_PROPERTY(QVariantMap nativeProgress READ nativeProgress NOTIFY nativeChanged)
    Q_PROPERTY(bool exportRunning READ exportRunning NOTIFY exportQueueChanged)
    Q_PROPERTY(QVariantMap exportProgress READ exportProgress NOTIFY exportQueueChanged)
    Q_PROPERTY(QString exportFolder READ exportFolder NOTIFY documentChanged)
    Q_PROPERTY(bool packageRunning READ packageRunning NOTIFY packageChanged)
    Q_PROPERTY(int packageProgress READ packageProgress NOTIFY packageChanged)
    Q_PROPERTY(QString packageMessage READ packageMessage NOTIFY packageChanged)
    // Autosave and recovery: unsaved work from earlier sessions.
    Q_PROPERTY(QVariantList recoveryFiles READ recoveryFiles NOTIFY recoveryChanged)
    Q_PROPERTY(bool backgroundSaving READ backgroundSaving NOTIFY backgroundSaveChanged)
    Q_PROPERTY(QString autosaveStatus READ autosaveStatus NOTIFY backgroundSaveChanged)
    Q_PROPERTY(QVariantList recentVersions READ recentVersions NOTIFY backgroundSaveChanged)
    // Libraries: OmaVector SVGs in the library folder whose
    // symbols, colours, gradients, patterns and graphic styles any document
    // can browse and take.
    Q_PROPERTY(QVariantList libraries READ libraries NOTIFY librariesChanged)
    // Templates: whole documents kept in the application's
    // template folder to start new ones from; each with a rendered preview.
    Q_PROPERTY(QVariantList templates READ templates NOTIFY templatesChanged)

public:
    explicit Backend(QObject *parent = nullptr);
    ~Backend() override;

    Document *document() { return m_doc; }
    ObjectModel *objectModel() { return m_objects; }
    HistoryModel *historyModel() { return m_history; }

    QString version() const;
    QString title() const;
    QVariantList documents() const;
    QString activeDocumentId() const;
    Q_INVOKABLE bool activateDocument(const QString &id);
    Q_INVOKABLE bool closeDocument(const QString &id, bool discard = false);
    Q_INVOKABLE bool moveDocument(const QString &id, int index);
    Q_INVOKABLE void discardAllDocumentRecovery();
    QString filePath() const { return m_doc->filePath; }
    QVariantMap importReport() const { return m_doc->importReport.toVariant(); }
    Q_INVOKABLE void copyImportReport();
    Q_INVOKABLE QVariantMap importIssueTarget(int index);
    Q_INVOKABLE bool selectDiagnosticObject(const QString &documentId, const QString &id);
    bool canSaveInPlace() const;
    bool dirty() const { return m_doc->isDirty(); }
    QString statusMessage() const { return m_status; }
    Q_INVOKABLE void setStatusHold(bool hold);
    void setStatusTimeoutMs(int ms);
    QString tool() const { return m_tool; }
    QString toolLabel() const;
    void setTool(const QString &t);

    QColor fill() const; bool fillNone() const; QColor stroke() const; bool strokeNone() const;
    qreal strokeWidth() const; qreal opacity() const; int strokeCap() const; int strokeJoin() const; QString blend() const; bool dashed() const; qreal cornerRadius() const;
    void setFill(const QColor &c); void setFillNone(bool none); void setStroke(const QColor &c); void setStrokeNone(bool none);
    void setStrokeWidth(qreal w); void setOpacity(qreal o); void setStrokeCap(int c); void setStrokeJoin(int j); void setBlend(const QString &b); void setDashed(bool d); void setCornerRadius(qreal r);
    Style defaultStyle() const { return m_default; }
    QString fillPattern() const { const Paint p = currentPaint(true); return p.kind == Paint::Pattern ? p.ref : QString(); }
    QString strokePattern() const { const Paint p = currentPaint(false); return p.kind == Paint::Pattern ? p.ref : QString(); }
    QString fillKind() const { return paintKind(currentPaint(true)); }
    QString strokeKind() const { return paintKind(currentPaint(false)); }
    QVariantList fillStops() const { return authoredStopList(currentPaint(true)); }
    QVariantList strokeStops() const { return authoredStopList(currentPaint(false)); }
    QVariantList fillPreviewStops() const { return stopList(currentPaint(true)); }
    QVariantList strokePreviewStops() const { return stopList(currentPaint(false)); }
    qreal fillAngle() const { return gradientAngle(currentPaint(true)); }
    qreal strokeAngle() const { return gradientAngle(currentPaint(false)); }
    int fillSpread() const { return int(currentPaint(true).spread); }
    int strokeSpread() const { return int(currentPaint(false).spread); }
    int selectedStop() const;
    void setSelectedStop(int i);
    QVariantList documentGradients() const;
    // Named selections: save the current one under a name (replacing a
    // namesake), select a saved one (ids that still exist), or drop it.
    QStringList savedSelections() const;
    Q_INVOKABLE void saveSelection(const QString &name);
    Q_INVOKABLE void selectSaved(const QString &name);
    Q_INVOKABLE void deleteSavedSelection(const QString &name);
    Q_INVOKABLE void setPaintKind(const QString &target, const QString &kind);   // color | linear | radial
    Q_INVOKABLE void setStopColor(const QString &target, int index, const QColor &c, bool keepAlpha = true);
    Q_INVOKABLE void setStopOffset(const QString &target, int index, qreal offset);
    Q_INVOKABLE int addStop(const QString &target, qreal offset);
    Q_INVOKABLE void removeStop(const QString &target, int index);
    Q_INVOKABLE void setGradientAngle(const QString &target, qreal degrees);
    Q_INVOKABLE void setGradientSpread(const QString &target, int spread);
    Q_INVOKABLE void reverseGradient(const QString &target);
    // kind is linear or radial; false (with the reason in the status) for
    // any other kind or fewer than two finite stops.
    Q_INVOKABLE bool applyGradient(const QString &target, const QVariantList &stops, const QString &kind = QStringLiteral("linear"));
    // Patterns: the document's own, the built-in presets, and
    // applying either to the selection's fill or stroke.
    Q_INVOKABLE QStringList documentPatterns() const { return m_doc->patterns.keys(); }
    Q_INVOKABLE static QStringList patternPresets();
    Q_INVOKABLE void applyPattern(const QString &target, const QString &id);
    Q_INVOKABLE void applyPatternPreset(const QString &target, const QString &preset);
    // The per-object pattern transform the Gradient tool edits on canvas.
    Q_INVOKABLE void resetPatternTransform(const QString &target);
    Q_INVOKABLE bool patternTransformed(const QString &target) const { const Paint p = currentPaintFor(target); return p.isPattern() && !p.patternTransform.isIdentity(); }
    // A preset's definition, built on demand so the swatch can draw it
    // without adding it to the document.
    static PatternDef presetPattern(const QString &preset);
    // ── symbols ─────────────────────────────────────────────────────────
    QVariantList documentSymbols() const;
    int symbolCount() const { return m_doc->symbols.size(); }
    bool selectionIsSymbol() const;
    QColor selectionTint() const;
    qreal selectionTintAmount() const;
    Q_INVOKABLE void setSelectionTint(const QColor &color, qreal amount);   // amount 0 clears
    // Per-part overrides: with an instance selected, the Direct
    // Selection tool picks one part of its content; the fill and stroke
    // controls then edit that part for this instance only.
    Q_INVOKABLE void selectPart(const QString &instanceId, const QString &partId);
    Q_INVOKABLE void clearPartSelection();
    QString selectedPart() const { return m_partId; }
    QString selectedPartInstance() const { return m_partInstance; }
    QString selectedPartName() const;
    bool partOverridden() const;
    Q_INVOKABLE void resetPartOverride();
    // The part of `instanceId`'s content under a document point (topmost first), or empty.
    Q_INVOKABLE QString partAt(const QString &instanceId, const QPointF &docPoint, qreal tolerance) const;
    // The part's outline in document space, for the canvas highlight.
    QPainterPath partOutline() const;
    QString selectionSymbolId() const;
    QString editingSymbol() const { return m_editSymbol; }
    QString editingSymbolName() const;
    int editingSymbolInstances() const { return m_editSymbol.isEmpty() ? 0 : m_editInstances; }
    Q_INVOKABLE QString symbolName(const QString &id) const;
    Q_INVOKABLE int symbolInstances(const QString &id) const { return m_doc->symbolInstanceCount(id); }
    Q_INVOKABLE QRectF symbolBounds(const QString &id) const;
    // The selection becomes a symbol; one instance takes its place. Returns
    // the new symbol's id (empty when nothing was selected).
    Q_INVOKABLE QString makeSymbol(const QString &name = QString());
    // A new instance centred on the point, or on the active artboard.
    Q_INVOKABLE QString placeSymbol(const QString &id);
    Q_INVOKABLE QString placeSymbolAt(const QString &id, const QPointF &docPoint);
    // Selected instances become ordinary artwork again (Break Link).
    Q_INVOKABLE void breakSymbolLink();
    // The selection replaces the symbol's content; every instance follows.
    Q_INVOKABLE void redefineSymbol(const QString &id);
    Q_INVOKABLE void renameSymbol(const QString &id, const QString &name);
    Q_INVOKABLE QString duplicateSymbol(const QString &id);
    // Removes the definition; instances are expanded so nothing is lost.
    Q_INVOKABLE void deleteSymbol(const QString &id);
    Q_INVOKABLE void selectSymbolInstances(const QString &id);
    // Isolation mode: the symbol's content becomes the editable document
    // (placed where the selected instance sits, so it is edited in context);
    // leaving applies the edits as ONE undo step and every instance updates.
    Q_INVOKABLE void editSymbol(const QString &id = QString());
    Q_INVOKABLE void exitSymbolEdit(bool apply = true);   // also closes a clip edit session
    QString isolatedGroup() const;
    Q_INVOKABLE bool isolateGroup(const QString &id);   // work inside a group (double-click it)
    Q_INVOKABLE void exitIsolation();
    // Edit the clipping path (or opacity mask) of the given object — or of
    // the first selected object that has one — in isolation; exiting lands
    // the whole session as one step on the main stack.
    Q_INVOKABLE void editClipPath(const QString &nodeId = QString(), bool mask = false);
    Q_INVOKABLE void exitClipEdit(bool apply = true);
    QString editingClip() const { return m_editClip; }
    QString editingClipKind() const { return m_editClip.isEmpty() ? QString() : m_editClipMask ? QStringLiteral("mask") : QStringLiteral("clip"); }
    QString editingClipName() const;
    Q_INVOKABLE void editPattern(const QString &patternId);
    Q_INVOKABLE void exitPatternEdit(bool apply = true);
    QString editingPattern() const { return m_editPattern; }
    QPolygonF editingPatternTile() const { return m_editTile; }   // the tile's outline, document space
    // The gradient line of the first selected shape in document space:
    // [ax, ay, bx, by] (radial: centre and a point on the radius), or empty.
    Q_INVOKABLE QVariantList gradientLine(const QString &target) const;
    Q_INVOKABLE void setGradientLine(const QString &target, const QPointF &a, const QPointF &b);
    // ── appearance stack ────────────────────────────────────────────────
    // Paint targets everywhere are "fill" | "stroke" | "extra:N" (an item of
    // the first selected object's stack, N bottom-first). paintInfo() is
    // what a colour editor needs to show any of them.
    Q_INVOKABLE QVariantMap paintInfo(const QString &target) const;
    Q_INVOKABLE void setPaintColor(const QString &target, const QColor &c);
    Q_INVOKABLE void setPaintNone(const QString &target, bool none);
    Q_INVOKABLE void setPaintOpacity(const QString &target, qreal opacity);   // fill-opacity / stroke-opacity of that paint
    QVariantList appearanceExtras() const;
    QVariantList appearanceEffects() const;
    bool strokeBelow() const; void setStrokeBelow(bool below);
    bool selectionHasStack() const;
    QVariantList globalColors() const;
    // A new global from a colour (the current fill when invalid); the name is made unique.
    Q_INVOKABLE QString addGlobalColor(const QString &name, const QColor &color = QColor());
    Q_INVOKABLE void setGlobalColor(const QString &name, const QColor &color);   // every linked paint follows
    Q_INVOKABLE void renameGlobalColor(const QString &name, const QString &newName);
    Q_INVOKABLE void deleteGlobalColor(const QString &name);                     // uses keep their colour, unlinked
    Q_INVOKABLE void setPaintOverprint(const QString &target, bool overprint);
    Q_INVOKABLE void setPaintInkTint(const QString &target, qreal tint);
    Q_INVOKABLE void setPaintInkChannel(const QString &target, const QString &ink, qreal tint, int sample = -1);
    Q_INVOKABLE void setGlobalColorSpot(const QString &name, bool spot);         // a spot colour is its own ink on press
    Q_INVOKABLE void applyGlobalColor(const QString &name, const QString &target = QStringLiteral("fill"));
    Q_INVOKABLE void unlinkGlobal(const QString &target = QStringLiteral("fill"));
    Q_INVOKABLE QString paintGlobal(const QString &target) const;   // the global a paint follows, or ""
    Q_INVOKABLE int globalColorUses(const QString &name) const;
    // A private preview snapshot; the document changes only on Apply.
    Q_INVOKABLE QVariantMap beginRecolorArtwork();
    Q_INVOKABLE QVariantMap previewRecolorArtwork(const QString &token, const QVariantMap &colors);
    Q_INVOKABLE bool applyRecolorArtwork(const QString &token, const QVariantMap &colors);
    Q_INVOKABLE void cancelRecolorArtwork(const QString &token);
    Q_INVOKABLE void addFill();
    Q_INVOKABLE void addStroke();
    Q_INVOKABLE void removeExtra(int index);
    Q_INVOKABLE void duplicateExtra(int index);
    Q_INVOKABLE void moveExtra(int index, int delta);          // +1 = up (towards the top of the stack)
    Q_INVOKABLE void setExtraEnabled(int index, bool on);
    Q_INVOKABLE void setExtraStrokeWidth(int index, qreal w);
    Q_INVOKABLE void setExtraStrokeCap(int index, int cap);
    Q_INVOKABLE void setExtraStrokeJoin(int index, int join);
    Q_INVOKABLE void setExtraDashed(int index, bool dashed);
    // The first dash and the first gap of the stroke's pattern, in document units.
    qreal dashLength() const; qreal dashGap() const; void setDashLength(qreal v); void setDashGap(qreal v);
    // Documents opened or saved from a window, newest first; files that have gone are left out.
    QVariantList recentFiles() const;
    Q_INVOKABLE void clearRecentFiles();
    void noteRecentFile(const QString &path);
    // The top-most object under a point when it is text, however deep in groups; empty otherwise.
    Q_INVOKABLE QString hitTestText(const QPointF &docPoint, qreal tolerance) const;
    Q_INVOKABLE void setExtraBlend(int index, const QString &blend);
    Q_INVOKABLE void setExtraOpacity(int index, qreal opacity);
    static QStringList effectTypes();
    Q_INVOKABLE static QString effectLabel(const QString &type);
    Q_INVOKABLE static QVariantList effectParamSpecs(const QString &type);
    Q_INVOKABLE static bool effectHasColor(const QString &type);
    // Effects belong to the object (empty `target`) or to one row of the
    // stack ("fill" | "stroke" | "extra:N"); a row cannot take Transform
    // Copies. itemEffects() lists a row's, shaped like appearanceEffects.
    Q_INVOKABLE QVariantList itemEffects(const QString &target) const;
    Q_INVOKABLE void addEffect(const QString &type, const QString &target = QString());
    Q_INVOKABLE void removeEffect(int index, const QString &target = QString());
    Q_INVOKABLE void duplicateEffect(int index, const QString &target = QString());
    Q_INVOKABLE void moveEffect(int index, int delta, const QString &target = QString());
    Q_INVOKABLE void setEffectEnabled(int index, bool on, const QString &target = QString());
    Q_INVOKABLE void setEffectParam(int index, const QString &key, qreal value, const QString &target = QString());
    Q_INVOKABLE void setEffectColor(int index, const QColor &c, const QString &target = QString());
    Q_INVOKABLE void setEffectOpacity(int index, qreal opacity, const QString &target = QString());
    // Clear = extras and effects go; Reduce = also opacity, blend and
    // paint order; Expand = the stack becomes ordinary paths in a group
    // (or one image when a raster effect is involved).
    Q_INVOKABLE void clearAppearance();
    Q_INVOKABLE void reduceToBasicAppearance();
    Q_INVOKABLE void expandAppearance();
    Q_INVOKABLE void expandEffect(int index, const QString &target = QString());
    QVariantList documentGraphicStyles() const;
    Q_INVOKABLE void applyGraphicStyle(const QString &name);
    Q_INVOKABLE void saveGraphicStyle(const QString &name);     // from the first selected object
    Q_INVOKABLE void deleteGraphicStyle(const QString &name);
    static QList<GraphicStyle> graphicStylePresets();

    // Canvas live edit: mutate only, no command; commit with commitProps.
    static void applyGradientLine(Node *n, bool fill, const QPointF &aDoc, const QPointF &bDoc);
    static QString paintKind(const Paint &p);
    static QVariantList stopList(const Paint &p);
    QVariantList authoredStopList(const Paint &p) const;
    int selectedGradientSample(const Paint &p) const;
    static qreal gradientAngle(const Paint &p);
    static QRectF fillBox(const Node *n);

    QStringList selectedIds() const { return m_selection; }
    int selectedCount() const { return m_selection.size(); }
    QRectF selectionBounds() const;
    QRectF selectionExportBounds() const; // painted extent, including brushes and effects
    QString selectionName() const;
    QString selectionType() const;
    QString selectionText() const; void setSelectionText(const QString &t);
    Q_INVOKABLE bool editSelectionText(const QString &storyId, const QString &base, const QVariantList &edits, const QString &expected);
    Q_INVOKABLE bool observeTextDraft(QObject *document, const QString &storyId, const QString &base);
    Q_INVOKABLE void stopTextDraft();
    Q_INVOKABLE bool undoTextDraft();
    Q_INVOKABLE bool redoTextDraft();
    Q_INVOKABLE bool insertTextDraft(int start, int length, const QString &text);
    Q_INVOKABLE bool pasteTextDraft(int start, int length);
    Q_INVOKABLE bool confirmTextDraftEdit();
    qreal selectionFontSize() const; void setSelectionFontSize(qreal s);
    QString selectionFontFamily() const; void setSelectionFontFamily(const QString &f);
    int selectionFontWeight() const; void setSelectionFontWeight(int w);
    int anchorCount() const;
    // ── typography ──────────────────────────────────────────────────────
    QString selectionTextKind() const;
    bool selectionItalic() const; void setSelectionItalic(bool i);
    qreal selectionLeading() const; void setSelectionLeading(qreal l);
    qreal selectionAutoLeading() const;
    bool selectionLeadingAutomatic() const; void setSelectionLeadingAutomatic(bool automatic);
    bool selectionLeadingMixed() const;
    qreal selectionAutoLeadingPercent() const; void setSelectionAutoLeadingPercent(qreal percent);
    int selectionLeadingType() const; void setSelectionLeadingType(int type);
    QVariantMap selectionParagraphFormat() const;
    bool paragraphEditContext() const { return m_paragraphEditContext; }
    void setParagraphEditContext(bool active);
    qreal selectionTracking() const; void setSelectionTracking(qreal t);
    qreal selectionWordSpacing() const; void setSelectionWordSpacing(qreal w);
    qreal selectionBaselineShift() const; void setSelectionBaselineShift(qreal b);
    qreal selectionScaleX() const; void setSelectionScaleX(qreal s);
    qreal selectionScaleY() const; void setSelectionScaleY(qreal s);
    qreal selectionCharacterScaleX() const; void setSelectionCharacterScaleX(qreal s);
    qreal selectionCharacterScaleY() const; void setSelectionCharacterScaleY(qreal s);
    bool selectionCharacterScaleXMixed() const;
    bool selectionCharacterScaleYMixed() const;
    QString selectionTextAlign() const; void setSelectionTextAlign(const QString &a);   // left | center | right | justify
    QString selectionDecoration() const; void setSelectionDecoration(const QString &d);
    QString selectionCase() const; void setSelectionCase(const QString &c);
    QString selectionLanguage() const; void setSelectionLanguage(const QString &l);
    qreal selectionStartOffset() const; void setSelectionStartOffset(qreal o);
    QVariantMap selectionFeatures() const;
    QVariantMap selectionAxes() const;
    bool selectionTextOverflow() const;
    QRectF selectionTextBox() const;
    int selectionLineCount() const;
    bool canTextOnPath() const;
    qreal selectionIndentLeft() const; void setSelectionIndentLeft(qreal v);
    qreal selectionIndentRight() const; void setSelectionIndentRight(qreal v);
    qreal selectionIndentFirst() const; void setSelectionIndentFirst(qreal v);
    qreal selectionSpaceBefore() const; void setSelectionSpaceBefore(qreal v);
    qreal selectionSpaceAfter() const; void setSelectionSpaceAfter(qreal v);
    bool selectionHyphenate() const; void setSelectionHyphenate(bool on);
    QVariantList hyphenationLanguages() const;
    QVariantMap selectionHyphenationDictionary() const;
    QVariantList selectionTabs() const;
    int tabParagraph() const; void setTabParagraph(int paragraph);
    QVariantList tabParagraphs() const;
    bool selectionTabOverride() const;
    qreal tabRulerWidth() const;
    Q_INVOKABLE void resetParagraphTabs();
    Q_INVOKABLE void addTabStop(qreal pos, const QString &align = QStringLiteral("left"), const QString &leader = QString());
    Q_INVOKABLE void setTabStop(int index, const QString &key, const QVariant &value);   // pos | align | leader
    Q_INVOKABLE void removeTabStop(int index);
    Q_INVOKABLE void clearTabStops();
    bool selectionVertical() const; void setSelectionVertical(bool on);
    QString selectionDirection() const; void setSelectionDirection(const QString &d);
    bool selectionLinked() const;
    bool canLinkTextFrames() const;
    QString selectionThreadInfo() const;
    // Threads: the first selected area text becomes the head (its story
    // absorbs the others'), every other selected frame continues it in
    // selection order. Unlink cuts the selected frames out of their chain.
    int editRangeStart() const { return m_editRangeStart; }
    int editRangeLength() const { return m_editRangeLength; }
    bool selectionHasRuns() const;
    Q_INVOKABLE void setEditRange(int start, int length);
    Q_INVOKABLE void clearEditRange() { setParagraphEditContext(false); setEditRange(0, 0); }
    Q_INVOKABLE bool formatParagraphs(int start, int length, const QVariantMap &props);
    Q_INVOKABLE bool clearParagraphFormatting(int start, int length);
    Q_INVOKABLE QVariantMap paragraphFormat(int index) const;
    Q_INVOKABLE QVariantMap insertionFormat() const;
    Q_INVOKABLE bool hasInsertionFormat() const { return m_insertionProps.has_value(); }
    // Runs on the selected text: merge props over a range, read the props
    // at a point, drop them (props keys: family size weight italic fill
    // tracking baselineShift decoration; a null value removes the key).
    Q_INVOKABLE void formatRange(int start, int length, const QVariantMap &props);
    Q_INVOKABLE QVariantMap rangeFormat(int index) const;
    Q_INVOKABLE void clearRangeFormat(int start, int length);
    Q_INVOKABLE void clearAllRuns();
    Q_INVOKABLE void toggleRangeBold();
    Q_INVOKABLE void toggleRangeItalic();
    Q_INVOKABLE void toggleRangeUnderline();
    Q_INVOKABLE void linkTextFrames();
    Q_INVOKABLE void unlinkTextFrames();
    // The frame that owns a text's story: itself, or the head of its chain.
    Node *textHead(Node *n) const;
    Q_INVOKABLE void setSelectionFeature(const QString &tag, bool on);
    Q_INVOKABLE void setSelectionAxis(const QString &tag, qreal value);
    Q_INVOKABLE void clearSelectionAxes();
    Q_INVOKABLE void insertGlyph(const QString &text);            // appended to every selected text
    Q_INVOKABLE void setSelectionTextBox(qreal x, qreal y, qreal w, qreal h);   // area frame, local coords
    // Point ↔ area: an area frame is fitted around the lines, or dropped.
    Q_INVOKABLE void setSelectionTextKind(const QString &kind);   // point | area
    // One text + one path selected → the text follows the path (the path
    // stops painting). Release puts the text back as point text at the path start.
    Q_INVOKABLE void textOnPath();
    Q_INVOKABLE void releaseTextPath();
    Q_INVOKABLE QString addAreaTextAt(const QRectF &docRect);
    // Fonts: what the system has, and what a family can do.
    Q_INVOKABLE static QStringList fontFamilies();
    Q_INVOKABLE QVariantList documentFonts(bool diagnostics = false) const; // base families, mixed runs and saved styles, including definitions
    Q_INVOKABLE QVariantMap documentFontDiagnostics(const QString &family = QString()) const;
    Q_INVOKABLE QVariantMap fontReplacementPreview(const QString &family, const QString &replacement) const;
    Q_INVOKABLE int replaceDocumentFont(const QString &family, const QString &replacement);
    Q_INVOKABLE static QStringList fontStyles(const QString &family);
    Q_INVOKABLE static QVariantList fontAxes(const QString &family);      // [{tag, name, min, def, max}]
    Q_INVOKABLE static QStringList fontFeatures(const QString &family);   // OpenType tags the font declares
    Q_INVOKABLE static QStringList glyphSections();
    Q_INVOKABLE static QStringList glyphs(const QString &family, const QString &section, const QString &filter = QString());
    Q_INVOKABLE static QString featureName(const QString &tag);
    // Text styles: document-saved, plus five built-in presets.
    QVariantList documentTextStyles() const;
    Q_INVOKABLE void applyTextStyle(const QString &name);
    Q_INVOKABLE void saveTextStyle(const QString &name);          // from the first selected text
    Q_INVOKABLE void deleteTextStyle(const QString &name);
    bool selectionIsGroup() const; bool selectionIsPath() const; bool selectionIsText() const; bool selectionAllText() const; bool selectionIsRect() const; bool selectionIsEllipse() const;
    qreal arcStart() const; qreal arcEnd() const; QString arcKind() const;
    QString markerStart() const; QString markerEnd() const; qreal markerScale() const;
    void setMarkerStart(const QString &key); void setMarkerEnd(const QString &key); void setMarkerScale(qreal s);
    Q_INVOKABLE void setMarkers(const QString &start, const QString &end);   // one step for both
    Q_INVOKABLE QVariantList markerPresets() const;   // [{id, name, thumb}]
    void setArcStart(qreal a); void setArcEnd(qreal a); void setArcKind(const QString &k);
    Q_INVOKABLE void setArc(qreal start, qreal end, const QString &kind = QString());   // one step for all three
    bool selectionIsImage() const;
    QString imageFit() const; void setImageFit(const QString &fit);
    // Vectorize Image: the selected image becomes a group of
    // colour shapes above it. Options: mono, colors, threshold, detail
    // (256|512|1024), smoothing, speckle, stacked, removeSource. Returns
    // how many shapes were made.
    Q_INVOKABLE int vectorizeImage(const QVariantMap &options);
    // A trace preview: the same tracing, run in the background
    // with nothing committed; the canvas paints the shapes over the image
    // until the preview is cleared or the trace applied.
    Q_INVOKABLE bool previewTrace(const QVariantMap &options) { return startNativeJob(QStringLiteral("trace"), options, true); }
    Q_INVOKABLE void clearTracePreview();
    struct TracePreviewShape { QPainterPath path; QColor color; };
    const QList<TracePreviewShape> &tracePreview() const { return m_tracePreview; }
    int tracePreviewCount() const { return m_tracePreview.size(); }
    bool tracePreviewBusy() const;
    bool tracePreviewVisible() const { return m_tracePreviewVisible; } void setTracePreviewVisible(bool on);
    Q_INVOKABLE bool startNativeJob(const QString &operation, const QVariantMap &options = {}, bool preview = false);
    Q_INVOKABLE void cancelNativeJob();
    bool nativeRunning() const;
    QVariantMap nativeProgress() const { return m_nativeProgress; }
    // Generate Pattern: the selection becomes a repeating tile (its bounds
    // plus `spacing`) in the document's patterns, ready for any fill or
    // stroke. Returns the pattern's id.
    Q_INVOKABLE QString makePatternFromSelection(qreal spacing = 0, const QString &name = QString(), bool removeSource = false);
    std::vector<Node *> selectedNodes() const;
    void makeClip(bool mask);
    void releaseClip(bool mask);

    bool canUndo() const { return m_doc->undoStack()->canUndo(); }
    bool canRedo() const { return m_doc->undoStack()->canRedo(); }
    QString undoText() const { return m_doc->undoStack()->undoText(); }
    QString redoText() const { return m_doc->undoStack()->redoText(); }

    QVariantList artboardList() const;
    QString documentUnit() const { return m_doc->units.unit; }
    QString unitLabel() const { return documentUnit() == QLatin1String("custom") ? m_doc->units.customName : documentUnit(); }
    qreal unitScale() const { return unitFactor(documentUnit()); }
    int unitDecimals() const { return m_doc->units.decimals; }
    QPointF unitOrigin() const;
    QVariantMap documentUnits() const;
    Q_INVOKABLE qreal unitFactor(const QString &unit) const;
    Q_INVOKABLE qreal parseUnitLength(const QString &text, const QString &unit = QString()) const;
    Q_INVOKABLE bool setDocumentUnits(const QVariantMap &settings);
    int objectCount() const;
    QString activeLayerId() const { return m_doc->activeLayerId; }
    void setActiveLayer(const QString &id);
    QVariantList documentColors() const;
    int referencePaints() const;

    bool outlineMode() const { return m_outline; } void setOutlineMode(bool b);
    bool pixelPreview() const { return m_pixelPreview; } void setPixelPreview(bool b);
    bool showGrid() const { return m_showGrid; } void setShowGrid(bool b);
    bool snapToGrid() const { return m_snapGrid; } void setSnapToGrid(bool b);
    qreal gridSize() const; void setGridSize(qreal g);
    QString gridKind() const; void setGridKind(const QString &k);
    bool canMakeSolid3D() const;
    bool selectionHasSolid3D() const;
    QVariantMap solid3DSettings() const;
    Q_INVOKABLE void makeSolid3D(int mode = 0);
    Q_INVOKABLE void setSolid3DSetting(const QString &key, qreal value);
    Q_INVOKABLE void setSolid3DMaterial(int preset);
    Q_INVOKABLE void releaseSolid3D();
    Q_INVOKABLE void expandSolid3D();
    bool perspectiveActive() const;
    PerspectiveGrid perspectiveGrid() const;
    QVariantMap perspectiveSettings() const;
    Q_INVOKABLE void makePerspectiveGrid(int points = 2);
    Q_INVOKABLE void setPerspectiveSetting(const QString &key, const QVariant &value);
    void commitPerspective(const PerspectiveGrid &before, const PerspectiveGrid &after);
    qreal gridAngle() const; void setGridAngle(qreal a);
    int gridDivisions() const; void setGridDivisions(int d);
    QColor gridColor() const;
    QVariantList gridList() const;
    QString activeGridId() const { return m_doc->activeGrid; }
    Q_INVOKABLE QString addGrid(const QString &kind = QStringLiteral("rect"), const QString &name = QString());   // becomes the active grid; returns its id
    Q_INVOKABLE void renameGrid(int index, const QString &name);
    Q_INVOKABLE void deleteGrid(int index);
    Q_INVOKABLE void setActiveGrid(const QString &id);   // empty = the preference grid
    Q_INVOKABLE void setGridOrigin(int index, qreal x, qreal y, bool use = true);
    Q_INVOKABLE void setGridColor(int index, const QColor &color);
private:
    std::shared_ptr<RecolorWork> m_recolorWork;
    int activeGridIndex() const { return m_doc ? m_doc->gridIndex(m_doc->activeGrid) : -1; }
    void commitGrids(const QList<Grid> &next, const QString &active, const QString &text);
public:
    QPointF gridCenter() const;   // the polar grid's centre
    bool showArtboardLabels() const { return m_artboardLabels; } void setShowArtboardLabels(bool b);
    bool smartGuides() const { return m_smartGuides; } void setSmartGuides(bool b);
    qreal roundedRectRadius() const { return m_roundedRectRadius; } void setRoundedRectRadius(qreal value);
    qreal arcBend() const { return m_arcBend; } void setArcBend(qreal value);
    int rectGridRows() const { return m_rectGridRows; } void setRectGridRows(int value);
    int rectGridColumns() const { return m_rectGridColumns; } void setRectGridColumns(int value);
    int polarGridRings() const { return m_polarGridRings; } void setPolarGridRings(int value);
    int polarGridSpokes() const { return m_polarGridSpokes; } void setPolarGridSpokes(int value);
    int polygonSides() const { return m_polygonSides; } void setPolygonSides(int n);
    int spiralSegments() const { return m_spiralSegments; } void setSpiralSegments(int n);
    int spiralDecay() const { return m_spiralDecay; } void setSpiralDecay(int d);
    qreal arrowHead() const { return m_arrowHead; } void setArrowHead(qreal v);
    qreal arrowHeadWidth() const { return m_arrowHeadWidth; } void setArrowHeadWidth(qreal v);
    qreal arrowShaft() const { return m_arrowShaft; } void setArrowShaft(qreal v);
    qreal calloutRadius() const { return m_calloutRadius; } void setCalloutRadius(qreal v);
    int starPoints() const { return m_starPoints; } void setStarPoints(int n);
    qreal starRatio() const { return m_starRatio; } void setStarRatio(qreal r);
    qreal pencilSmoothing() const { return m_pencilSmoothing; } void setPencilSmoothing(qreal s);
    bool snapToGuides() const { return m_snapGuides; } void setSnapToGuides(bool b);
    bool guidesVisible() const { return m_doc->guidesVisible; } void setGuidesVisible(bool b);
    bool guidesLocked() const { return m_doc->guidesLocked; } void setGuidesLocked(bool b);
    int guideCount() const { return m_doc->guides.size(); }
    QVariantList guideList() const;
    bool smoothPreview() const { return m_smooth; } void setSmoothPreview(bool b);
    QString renderEngine() const { return m_renderEngine; } void setRenderEngine(const QString &e);
    bool hasSkia() const;

    // ── document lifecycle ──────────────────────────────────────────────
    Q_INVOKABLE void newDocument(qreal width = 1920, qreal height = 1080, const QString &preset = QString(), const QString &unit = QStringLiteral("px"));
    // The page and screen sizes New Document offers: [{id, name, label,
    // width, height (px), unit}]. documentPreset matches an id or label
    // ignoring case, spaces and underscores; empty when unknown.
    Q_PROPERTY(QVariantList documentPresets READ documentPresets CONSTANT)
    static QVariantList documentPresets();
    static QVariantMap documentPreset(const QString &name);
    Q_INVOKABLE bool open(const QUrl &url);
    Q_INVOKABLE bool openAsync(const QUrl &url);
    Q_INVOKABLE bool openPathsAsync(const QStringList &paths);
    Q_INVOKABLE void cancelImport();
    bool opening() const { return restoringSession() || (!m_importAdopting && (m_importTask || !m_importQueue.isEmpty())); }
    bool restoringSession() const { return m_sessionRestoreThread != nullptr; }
    QVariantMap lastImportResult() const { return m_lastImportResult; }
    Q_INVOKABLE bool openPath(const QString &path);
    bool saving() const { return m_saveSnapshot || m_saveThread; }
    Q_INVOKABLE bool saveAsync(const QUrl &url = QUrl());
    Q_INVOKABLE bool save();
    Q_INVOKABLE bool saveAs(const QUrl &url);
    Q_INVOKABLE bool saveCopy(const QUrl &url);
    // AI, PDF and EPS hold a picture of the artwork, not the document. Save As
    // and Save a Copy write one through the export path; the document, its
    // name and its unsaved changes stay exactly as they were.
    Q_INVOKABLE static bool isInterchangeFile(const QUrl &url);
    // Desktop startup opts in explicitly; headless scripts and export workers do not.
    bool startSession(const QString &directory = {});
    bool sessionEnabled() const;
    bool windowManagementEnabled() const { return m_windowManager != nullptr; }
    QString windowId() const { return m_windowId; }
    QVariantList otherWindows() const;
    bool applicationQuitPending() const;
    Q_INVOKABLE bool newWindow();
    Q_INVOKABLE bool moveDocumentToWindow(const QString &id, const QString &window = {});
    Q_INVOKABLE bool moveDocumentAt(const QString &id, const QPointF &globalPosition);
    Q_INVOKABLE void quitApplication();
    Q_INVOKABLE void cancelApplicationQuit();
    QString sessionNotice() const { return m_sessionNotice; }
    Q_INVOKABLE void dismissSessionNotice();
    Q_INVOKABLE bool saveSessionNow();
    Q_INVOKABLE bool prepareSessionCheckpoint(const QStringList &discarded = {});
    Q_INVOKABLE bool finishSession(const QStringList &discarded, const QString &activeId);
    Q_INVOKABLE QVariant documentUiState(const QString &key) const;
    Q_INVOKABLE void setDocumentUiState(const QString &key, const QVariant &value);
    QVariantMap externalDocument() const;
    QVariantList linkedResources() const;
    int externalIssueCount() const;
    Q_INVOKABLE void checkExternalFiles();
    Q_INVOKABLE void checkExternalFilesAsync();
    bool checkingExternalFiles() const { return m_externalThread || m_externalRequested; }
    Q_INVOKABLE bool startFileAction(const QString &operation, const QString &target, const QString &version = {}, const QUrl &replacement = {});
    Q_INVOKABLE bool keepLocalDocument(const QString &id, const QString &version);
    Q_INVOKABLE bool reloadDocument(const QString &id, const QString &version, bool discard = false);
    Q_INVOKABLE QString compareDocument(const QString &id, const QString &version);
    Q_INVOKABLE bool refreshLinkedResource(const QString &path);
    Q_INVOKABLE bool relinkResource(const QString &path, const QUrl &replacement);
    Q_INVOKABLE bool embedLinkedResource(const QString &path);
    Q_INVOKABLE QVariantMap packageReport();
    Q_INVOKABLE bool requestPackageReport();
    Q_INVOKABLE QString packageDocument(const QUrl &parentFolder, const QString &name);
    Q_INVOKABLE bool startPackageDocument(const QUrl &parentFolder, const QString &name);
    Q_INVOKABLE void cancelPackage();
    QString packageDocumentForWorker(const QUrl &parentFolder, const QString &name, const std::function<void(int, const QString &)> &progress);
    bool packageRunning() const { return bool(m_packageWork); }
    int packageProgress() const { return m_packageProgress; }
    QString packageMessage() const { return m_packageMessage; }
    Q_INVOKABLE bool exportSvg(const QUrl &url);
    // target: "document" | "artboard" | "selection"; artboard index for "artboard".
    Q_INVOKABLE bool exportImage(const QUrl &url, const QString &target, int artboardIndex, qreal scale, bool transparent, int quality = 92);
    Q_INVOKABLE QString svgText() const { return m_doc->toSvg(); }
    // File ▸ Place Image: an <image> at natural size, centred on the active
    // artboard (fitted inside it), embedded as a data URI or linked by path.
    Q_INVOKABLE QString placeImage(const QUrl &url, bool embed);
    // Pixels from memory (the clipboard, an importer) embedded as PNG, fitted like a placed file.
    QString placeImageData(const QImage &image, const QString &name, const QString &label = QStringLiteral("Place Image"));
    // Place Artwork: an SVG file's objects come in editable as one group;
    // a PDF or AI file (and EPS, through Ghostscript) is converted page by
    // page with poppler's pdftocairo first. Returns the group's id.
    Q_INVOKABLE QString placeArtwork(const QUrl &url, int page = 1);
    Q_INVOKABLE bool placeArtworkAsync(const QUrl &url, int page = 0);
    // The artwork as the SVG text Place Artwork would import (scripts, other tools).
    Q_INVOKABLE QString artworkAsSvg(const QUrl &url, int page = 1);
    // Gradient mesh: turn the selection's paint into a rows × cols mesh in
    // its colour (a gradient's colours run across the columns); the Mesh
    // tool's click on a plain shape (a 2 × 2 mesh with its lines through
    // the point); add a row and/or column through a point; remove the lines
    // through a mesh point; colour one point.
    Q_INVOKABLE void makeMesh(const QString &target, int rows, int cols);
    Q_INVOKABLE void makeFreeform(const QString &target);
    static Paint *freeformPaint(Node *n, const QString &target) { Paint *p=paintSlot(n,target); return p && p->isFreeform()?p:nullptr; }
    Q_INVOKABLE void editFreeform(const QString &target);
    Q_INVOKABLE void addFreeformPoint(const QString &target, qreal x, qreal y);
    Q_INVOKABLE void removeFreeformPoint(const QString &target, int index);
    Q_INVOKABLE void connectFreeformPoints(const QString &target, int a, int b);
    Q_INVOKABLE void disconnectFreeformPoint(const QString &target, int index);
    bool freeformLineMode() const { return m_freeformLineMode; }
    void setFreeformLineMode(bool value) { if(m_freeformLineMode!=value){m_freeformLineMode=value;emit appearanceChanged();} }
    Q_INVOKABLE void setFreeformPointPosition(const QString &target, int index, qreal x, qreal y);
    Q_INVOKABLE void setFreeformPointColor(const QString &target, int index, const QColor &color, bool keepAlpha = true);
    Q_INVOKABLE void setFreeformPointSpread(const QString &target, int index, qreal spread);
    int selectedFreeformPoint() const;
    void setSelectedFreeformPoint(int index);
    QString freeformTarget() const;
    bool freeformActive() const;
    Q_INVOKABLE void meshAt(const QString &id, const QPointF &docPoint);
    Q_INVOKABLE void meshAddLines(const QString &id, const QPointF &docPoint, bool row, bool col);
    Q_INVOKABLE void meshRemoveLines(const QString &id, int cornerIndex);
    Q_INVOKABLE void setMeshCornerColor(const QString &target, int index, const QColor &c);
    // Envelope distort: an "envelope" effect whose mesh starts as a grid
    // over the outline; the Envelope tool pulls its points and handles.
    Q_INVOKABLE void addEnvelope(int rows, int cols);
    Q_INVOKABLE void makePuppetWarp();
    Q_INVOKABLE void addPuppetPin(qreal x, qreal y);
    Q_INVOKABLE void movePuppetPin(int index, qreal x, qreal y);
    Q_INVOKABLE void setPuppetPinSetting(int index, const QString &key, qreal value);
    Q_INVOKABLE void removePuppetPin(int index);
    Q_INVOKABLE void resetPuppetPose();
    Q_INVOKABLE void releasePuppetWarp();
    Q_INVOKABLE void expandPuppetWarp();
    bool canPuppetWarp() const;
    bool selectionHasPuppet() const;
    QVariantList puppetPins() const;
    int selectedPuppetPin() const;
    void setSelectedPuppetPin(int index);
    static int puppetIndex(const Node *n);
    Q_INVOKABLE void applyBrush(const QString &kind, const QString &symbol, qreal size = 1, qreal spacing = 1, qreal rotation = 0, bool along = true, bool flip = false);
    Q_INVOKABLE void applyBrushSettings(const QVariantMap &settings);
    Q_INVOKABLE void setBrushParam(const QString &key, const QVariant &value);   // BrushSpec fields, including scatter variation and seed
    Q_INVOKABLE void removeBrush();
    Q_INVOKABLE void expandBrush();
    QVariantList documentBrushPresets() const;
    Q_INVOKABLE QString saveBrushPreset(const QString &name, bool fromTool = false);
    Q_INVOKABLE void renameBrushPreset(const QString &name, const QString &newName);
    Q_INVOKABLE void deleteBrushPreset(const QString &name);
    Q_INVOKABLE bool applyBrushPreset(const QString &name, bool forTool = false);
    bool selectionHasBrush() const;
    QVariantMap selectionBrush() const;
    QVariantMap currentBrush() const { return m_currentBrush; }
    void setCurrentBrush(const QVariantMap &b);
    Q_INVOKABLE void setCurrentBrushParam(const QString &key, const QVariant &value);
    Q_INVOKABLE QString currentBrushPreset() const;
    Q_INVOKABLE QString currentBrushPreview() const;
    Q_INVOKABLE QVariantMap brushToolChoices() const;
    Q_INVOKABLE bool useSelectedBrush();
    QColor brushColor() const;
    void setBrushColor(const QColor &color);
    // The Paintbrush tool's result for a freehand polyline (document units):
    // the calligraphic outline, or with a current brush the centreline
    // carrying that brush. Returns the new node's id.
    // A stylus stroke carries one pressure (0..1) per point; an empty list
    // is full pressure throughout. Pressure sets the width as it goes.
    Q_INVOKABLE QString addBrushStroke(const QList<QPointF> &points, qreal zoom, const QList<qreal> &pressures = {});
    PathData brushOutline(const QList<QPointF> &points, qreal zoom, const QList<qreal> &pressures = {}) const;
    // The filled shape a round nib of `width` sweeps along `points`, the
    // width following the pressures when there are any.
    static QPainterPath nibShape(const QList<QPointF> &points, qreal width, const QList<qreal> &pressures = {});
    static qreal pressureFactor(qreal p);   // how much of the width a pressure gives: never quite nothing
    // Calligraphy: a flat nib held at an angle, so the stroke is
    // wide across the nib and thin along it. Width and angle (degrees),
    // thinness = the least of the width the nib ever leaves (0..1), fixation
    // 1 = the angle is held, 0 = the nib turns to stay square to the stroke.
    // `angles`, when given (one per point, degrees), is the nib angle along
    // the stroke as a tilted stylus reports it, in place of the held angle.
    Q_INVOKABLE QString addCalligraphyStroke(const QList<QPointF> &points, qreal zoom, const QList<qreal> &pressures = {}, const QList<qreal> &angles = {});
    PathData calligraphyOutline(const QList<QPointF> &points, qreal zoom, const QList<qreal> &pressures = {}, const QList<qreal> &angles = {}) const;
    bool calligraphyTilt() const { return m_calligraphyTilt; } void setCalligraphyTilt(bool on);   // a tilted stylus turns the nib
    // Stabilisation: 0 = the pointer as it comes, up to 0.95 = a
    // heavy lag that irons out the shakes of freehand strokes.
    qreal strokeStabilisation() const { return m_strokeStabilisation; } void setStrokeStabilisation(qreal s);
    qreal calligraphyWidth() const { return m_calligraphyWidth; } void setCalligraphyWidth(qreal w);
    qreal calligraphyAngle() const { return m_calligraphyAngle; } void setCalligraphyAngle(qreal a);
    qreal calligraphyThinness() const { return m_calligraphyThinness; } void setCalligraphyThinness(qreal t);
    qreal calligraphyFixation() const { return m_calligraphyFixation; } void setCalligraphyFixation(qreal f);
    bool pressureEnabled() const { return m_pressureEnabled; } void setPressureEnabled(bool on);
    Q_INVOKABLE void releaseEnvelope();
    Q_INVOKABLE void expandEnvelope();
    bool selectionHasEnvelope() const;
    static int envelopeIndex(const Node *n);   // the last enabled envelope effect, -1 none
    int selectedMeshCorner() const;
    bool meshSmooth() const; void setMeshSmooth(bool on);
    QString meshTarget() const;
    static QString meshTargetFor(const Node *n);
    static Paint *meshPaint(Node *n) { return paintSlot(n, meshTargetFor(n)); }   // the mesh paint the tool edits
    void setSelectedMeshCorner(int i);
    int meshRows() const { return m_meshRows; }
    void setMeshRows(int r);
    int meshCols() const { return m_meshCols; }
    void setMeshCols(int c);
    Q_INVOKABLE static bool canPlacePdf();   // pdftocairo is installed
    Q_INVOKABLE static QStringList toolNames();   // every tool key the dock knows
    // Pages in a PDF or AI file, counted by the isolated import worker; 1 for
    // anything else or when it cannot be counted, so the page chooser only
    // appears when it matters.
    Q_INVOKABLE int artworkPageCount(const QUrl &url) const;
    // QML builds and shows file locations through these, never by joining strings.
    Q_INVOKABLE QUrl localFileUrl(const QString &path) const { return path.isEmpty() ? QUrl() : QUrl::fromLocalFile(path); }
    Q_INVOKABLE QString localFilePath(const QUrl &url) const { return url.toLocalFile(); }
    Q_INVOKABLE static bool canPlaceEps();   // ...and Ghostscript
    // Object ▸ Rasterize: the selection becomes one embedded image each,
    // rendered at `scale` pixels per unit.
    Q_INVOKABLE void rasterizeSelection(qreal scale = 1.0, bool transparent = true);
    int autosaveMinutes() const { return m_autosaveMinutes; } void setAutosaveMinutes(int m);
    bool embedImages() const { return m_embedImages; } void setEmbedImages(bool e);
    QString printProfile() const { return m_printProfile; } void setPrintProfile(const QString &path);
    QString printProfileName() const;
    QVariantList printProfiles() const;
    int printIntent() const; void setPrintIntent(int intent);
    QStringList printIntents() const;
    qreal nudgeStep() const { return m_nudgeStep; } void setNudgeStep(qreal s);
    int magicTolerance() const { return m_magicTolerance; } void setMagicTolerance(int t);
    Q_INVOKABLE void resetPreferences();
    // ── autosave and recovery ───────────────────────────────────────────
    // Every dirty live document gets its own recovery copy every minute (or
    // OMAVECTOR_AUTOSAVE_MS). Saving/closing removes only that document’s
    // copy. What earlier sessions left behind is listed for the banner.
    static QString libraryDir();
    static QString templateDir();
    QVariantList templates() const { return m_templates; }
    Q_INVOKABLE bool saveAsTemplate(const QString &name);          // this document, as it is, becomes a template
    Q_INVOKABLE void deleteTemplate(const QString &name);
    Q_INVOKABLE bool newDocumentFromTemplate(const QString &name);   // an untitled document with the template's content
    Q_INVOKABLE void openTemplateFolder();
    void scanTemplates();
    QVariantList libraries() const { return m_libraries; }
    Q_INVOKABLE void scanLibraries();
    // Merges what is asked for (keys symbols, colours, gradients, patterns,
    // styles, brushes; missing = true) from this document into the named library.
    Q_INVOKABLE bool saveToLibrary(const QString &name, const QVariantMap &what = QVariantMap());
    Q_INVOKABLE void deleteLibrary(const QString &name);
    Q_INVOKABLE void openLibraryFolder();
    Q_INVOKABLE QString placeLibrarySymbol(const QString &library, const QString &symbolId);   // the placed instance's id
    Q_INVOKABLE void applyLibraryPattern(const QString &library, const QString &patternId, const QString &target);
    Q_INVOKABLE void applyLibraryStyle(const QString &library, const QString &name);
    // Brings a library's global colour (with its spot flag) into this
    // document and applies it to target (fill or stroke); an empty target
    // only adds it to the document's swatches. Returns the name used here.
    Q_INVOKABLE QString applyLibraryGlobalColor(const QString &library, const QString &name, const QString &target = QStringLiteral("fill"));
    Q_INVOKABLE QString importLibraryBrush(const QString &library, const QString &name);
    Q_INVOKABLE bool applyLibraryBrush(const QString &library, const QString &name, bool forTool = false);
    Q_INVOKABLE bool autosaveNow(); // explicit synchronous checkpoint for shutdown/scripts
    Q_INVOKABLE void requestBackgroundSave(bool recovery = true);
    bool backgroundSaving() const;
    QString autosaveStatus() const { return m_autosaveStatus; }
    QVariantList recentVersions() const;
    Q_INVOKABLE bool restoreVersion(const QString &documentId, const QString &snapshot);
    static QString recoverySvgPath(const QString &id);
    bool sessionSnapshotsReady() const;
    QVariantList recoveryFiles() const { return m_recovery; }
    Q_INVOKABLE void scanRecovery();
    Q_INVOKABLE bool recover(const QString &id);
    Q_INVOKABLE void discardRecovery(const QString &id);
    Q_INVOKABLE void discardCurrentRecovery(); // explicit Discard on application quit
    static QString recoveryDir();
    // ── export jobs ─────────────────────────────────────────
    // A job is a map: target (document | artboard | artboards | selection),
    // artboardIndex, format (png | jpg | webp | svg | svgz | pdf), scale,
    // transparent, quality, folder, pattern (filename with tokens),
    // outlineText, minify, pdfDpi, bleed, cropMarks. Tokens: {document}
    // {artboard} {scale} {suffix} {width} {height} {format}.
    Q_INVOKABLE static QStringList exportTokens();
    Q_INVOKABLE QVariantMap defaultExportJob() const;
    Q_INVOKABLE QString expandExportName(const QVariantMap &job, int artboardIndex = -1) const;
    bool isDocumentFile(const QString &path) const;   // the open document's own file, by any spelling of its path
    Q_INVOKABLE QStringList validateExport(const QVariantMap &job) const;   // warnings, empty = clean
    // The subset of validateExport that makes the export itself fail.
    QStringList exportBlockers(const QVariantMap &job) const;
    // Writes the job's file(s) now. Returns the paths written; empty on failure (error() tells why).
    Q_INVOKABLE QStringList runExportJob(const QVariantMap &job);
    Q_INVOKABLE bool startExportJob(const QVariantMap &job);
    QVariantMap exportProgress() const;
    QVariantList exportQueue() const { return m_queue; }
    bool exportRunning() const;
    QString exportFolder() const;
    Q_INVOKABLE void addExportJob(const QVariantMap &job);
    // A paused queue job's kept stage, only when it is one this app made: a
    // real directory (not a link) named like ExportTask's stages, owned by
    // this user, directly inside the job's export folder when it names one.
    static bool isOwnExportStage(const QString &stage, const QString &folder = QString());
    // The export writer itself, as the renderer process runs it: files go to
    // `stage` when given (a resumed stage keeps what it already holds).
    QStringList writeExportJob(const QVariantMap &job, const QString &stage, const std::function<void(int, int, const QString &)> &progress = {});
    // Export presets: named sets of job settings, one or several
    // (a PNG at 1× and 2× plus an SVG, say), kept in the application settings
    // and added to the queue for whichever document is open.
    QVariantList exportPresets() const;
    Q_INVOKABLE bool saveExportPreset(const QString &name, const QVariantList &jobs);
    Q_INVOKABLE int applyExportPreset(const QString &name);   // jobs added to the queue
    Q_INVOKABLE void deleteExportPreset(const QString &name);
    Q_INVOKABLE void removeExportJob(int index);
    Q_INVOKABLE void moveExportJob(int index, int delta);
    Q_INVOKABLE void duplicateExportJob(int index);
    Q_INVOKABLE void retryExportJob(int index);
    Q_INVOKABLE void clearExportQueue(bool finishedOnly = false);
    Q_INVOKABLE void runExportQueue();      // Export All: every queued job, one after another
    Q_INVOKABLE void cancelExportQueue();
    Q_INVOKABLE void pauseExportQueue();
    Q_INVOKABLE void revealExport(const QString &path);
    Q_INVOKABLE void setStatus(const QString &s);
    // Script API: run JavaScript against this backend; the
    // result map has ok, error, line, output (print lines) and value.
    Q_PROPERTY(QObject *scriptLibrary READ scriptLibrary CONSTANT)
    Q_PROPERTY(QObject *macros READ macros CONSTANT)
    Q_PROPERTY(bool scriptRunning READ scriptRunning NOTIFY scriptRunningChanged)
    Q_PROPERTY(QVariantList commandRegistry READ commandRegistry CONSTANT)
    QObject *scriptLibrary() const;
    QObject *macros() const;
    MacroRecorder *macroRecorder() const { return m_macroRecorder; }
    bool scriptRunning() const;
    Q_INVOKABLE void cancelScript();
    QVariantList commandRegistry() const;
    Q_INVOKABLE QVariantMap executeCommand(const QString &name, const QVariantList &args = {});
    Q_INVOKABLE bool insertRecordedArtwork(const QString &svg);
    Q_INVOKABLE bool applyRecordedTransform(const QVariantList &matrix);
    Q_INVOKABLE QVariantMap runSavedScript(const QString &id, const QStringList &args = {});
    Q_INVOKABLE QVariantMap runScript(const QString &source, const QString &name = QString(), const QStringList &args = {});
    Q_INVOKABLE QVariantMap runScriptFile(const QUrl &url, const QStringList &args = {});
    Q_INVOKABLE QStringList commands() const;   // every command and property a script can use

    // ── selection ───────────────────────────────────────────────────────
    Q_INVOKABLE void select(const QString &id, bool toggle = false);
    Q_INVOKABLE void selectIds(const QStringList &ids);
    Q_INVOKABLE void selectAll();
    Q_INVOKABLE void clearSelection();
    Q_INVOKABLE void selectInRect(const QRectF &docRect, bool additive);
    // throughCompounds: pick a compound shape's part by its own outline
    // (Direct Selection), not by what the Boolean paints.
    Q_INVOKABLE QString hitTest(const QPointF &docPoint, qreal tolerance, bool throughCompounds = false) const;
    Q_INVOKABLE void selectSame(const QString &what);   // "fill" | "stroke" | "type"

    // ── edits ───────────────────────────────────────────────────────────
    Q_INVOKABLE void deleteSelection();
    Q_PROPERTY(bool canRepeatTransform READ canRepeatTransform NOTIFY selectionGeometryChanged)
    bool canRepeatTransform() const;
    Q_INVOKABLE void repeatTransform();
    Q_INVOKABLE void duplicateSelection();
    Q_INVOKABLE void groupSelection();
    Q_INVOKABLE void ungroupSelection();
    Q_INVOKABLE void arrange(const QString &op);     // front | forward | backward | back
    Q_INVOKABLE void align(const QString &edge, bool toArtboard);
    Q_INVOKABLE void distribute(const QString &axis);
    // Shape modes: unite | minusFront | intersect | exclude (one result);
    // pathfinders: divide | trim | merge | crop | outline | minusBack (a
    // group of pieces). Preview shows the pieces on the canvas without
    // committing — the panel calls it while a button is hovered.
    Q_INVOKABLE void pathfinder(const QString &op);
    Q_INVOKABLE void previewPathfinder(const QString &op);
    Q_INVOKABLE void previewPathfinderAsync(const QString &op) { startNativeJob(QStringLiteral("pathfinder"), {{"op", op}}, true); }
    Q_INVOKABLE void clearPathfinderPreview();
    struct PathfinderPiece { QPainterPath path; Style style; };
    QList<PathfinderPiece> pathfinderPieces(const QString &op, const std::vector<Node *> &shapes) const;
    const QList<QPainterPath> &pathfinderPreview() const { return m_pfPreview; }
    Q_INVOKABLE void convertToPath();
    // Create Outlines with a choice: the text becomes paths; with
    // keepText a hidden, editable copy of the text stays behind it.
    Q_INVOKABLE void createOutlines(bool keepText);
    // Compound shapes (live Booleans): the selection becomes a group whose
    // children stay editable while it paints as their unite / minusFront /
    // intersect / exclude, in the front-most object's style. Release gives
    // the children back; Expand bakes the result into one path.
    Q_INVOKABLE void makeCompound(const QString &op);
    Q_INVOKABLE void releaseCompound();
    Q_INVOKABLE void expandCompound();
    Q_INVOKABLE void setCompoundOp(const QString &op);
    bool selectionIsCompound() const;
    QString selectionCompoundOp() const;
    // Free Transform's distort: the selection's box (`from`, four corners
    // clockwise from top-left) goes to the quad `to`. A projective map has
    // no SVG transform, so paths are reshaped point by point (rectangles,
    // ellipses and lines become paths); text, images and instances take
    // the affine map through three of the corners.
    void distortSelection(const QPolygonF &from, const QPolygonF &to, const QString &text);
    // Clipping and opacity masks. The top-most selected object
    // becomes the clip or mask; the rest become the clipped content.
    Q_INVOKABLE void makeClippingMask();
    Q_INVOKABLE void releaseClippingMask();
    Q_INVOKABLE void makeOpacityMask();
    Q_INVOKABLE void releaseOpacityMask();
    bool selectionClipped() const;
    bool selectionMasked() const;
    bool canMakeClip() const;

    // Shape Builder. The canvas opens a session over the
    // selection, asks which region the pointer is in, then applies the
    // regions the drag crossed — merged into one shape, or erased.
    Q_INVOKABLE bool beginShapeBuilder();
    Q_INVOKABLE void endShapeBuilder();
    Q_INVOKABLE int shapeRegionCount() const { refreshLivePaintRegions(); return int(m_regions.size()); }
    Q_INVOKABLE int shapeRegionAt(const QPointF &docPoint) const;
    Q_INVOKABLE void applyShapeBuilder(const QList<int> &regions, bool erase);
    Q_INVOKABLE bool shapeBuilderActive() const { return shapeRegionCount() > 0; }
    // Live Paint groups keep editable boundaries and linked face colours.
    Q_INVOKABLE void makeLivePaint();
    Q_INVOKABLE void mergeLivePaint();
    bool livePaintEdges() const { return m_livePaintEdges; }
    void setLivePaintEdges(bool v) { if(v!=m_livePaintEdges){m_livePaintEdges=v;emit appearanceChanged();emit sceneChanged();} }
    int livePaintEdgeAt(const QPointF &point,qreal tolerance) const;
    QPainterPath livePaintEdgePath(int edge) const;
    Q_INVOKABLE void paintLivePaintEdge(int edge, bool sample = false);
    Q_INVOKABLE void expandLivePaint();
    Q_INVOKABLE void releaseLivePaint();
    bool selectionIsLivePaint() const;
    Q_INVOKABLE void paintRegion(int region);
    Q_INVOKABLE void sampleRegion(int region);
    const QPainterPath &shapeRegionPath(int i) const;
    qreal shapeGap() const;
    void setShapeGap(qreal g);
    Q_INVOKABLE void reversePath();
    // Path menu: join two open paths (or close one), outline a
    // stroke into a filled path, offset a copy, simplify, split (scissors),
    // cut through (knife).
    Q_INVOKABLE void joinPaths();
    Q_INVOKABLE void outlineStroke();
    // Width tool: a point on the base stroke's profile (t along the path,
    // width as a factor of the stroke width); the canvas mutates live and
    // commits. Reset drops the profile.
    Q_INVOKABLE void clearStrokeProfile();
    Q_PROPERTY(bool selectionStrokeVariable READ selectionStrokeVariable NOTIFY appearanceChanged)
    bool selectionStrokeVariable() const;
    Q_INVOKABLE void offsetPath(qreal distance, bool roundJoins = true);
    Q_INVOKABLE void simplifyPath(qreal tolerance = 2.0);
    Q_INVOKABLE QString splitPathAt(const QString &id, const QPointF &docPoint);   // returns the new node's id (empty when the path merely opened)
    Q_INVOKABLE QStringList knifeCut(const QList<QPointF> &docPolyline);         // ids of the pieces
    // Subtracts the nib swept along `docPolyline` from what it crosses (the
    // selection when there is one). Returns what is left, by id.
    Q_INVOKABLE QStringList erase(const QList<QPointF> &docPolyline, qreal width, const QList<qreal> &pressures = {});
    // Blob brush: the swept nib becomes a filled shape in the ink
    // colour, united with every shape it touches that already wears that
    // fill and no stroke. Returns the id of the shape it ended up in.
    Q_INVOKABLE QString blobStroke(const QList<QPointF> &docPolyline, qreal zoom, const QList<qreal> &pressures = {});
    QColor blobColor() const;   // what the blob brush paints with
    // Smooth tool: the anchors of the selected paths within
    // `radius` of the drag are refitted as a smooth curve through fewer of
    // them, `tolerance` deciding how few. Returns how many paths changed.
    Q_INVOKABLE int smoothSelection(const QList<QPointF> &docPolyline, qreal radius, qreal tolerance);
    // Eyedropper: copy what is under `docPoint` onto the
    // selection (or into the defaults when nothing is selected); the
    // reverse drops the selection's appearance onto what is under the point.
    Q_INVOKABLE bool sampleAppearance(const QPointF &docPoint, const QString &mode = QString());
    Q_INVOKABLE bool applyAppearanceTo(const QPointF &docPoint, const QString &mode = QString());
    qreal brushWidth() const { return m_brushWidth; } void setBrushWidth(qreal w);
    qreal eraserWidth() const { return m_eraserWidth; } void setEraserWidth(qreal w);
    qreal blobWidth() const { return m_blobWidth; } void setBlobWidth(qreal w);
    qreal reshapeRadius() const { return m_reshapeRadius; } void setReshapeRadius(qreal r);   // the reshape tool's reach, in document units
    QString eyedropperMode() const { return m_eyedropperMode; } void setEyedropperMode(const QString &m);
    QString freeTransformMode() const { return m_freeTransformMode; } void setFreeTransformMode(const QString &m);
    Q_INVOKABLE void flip(const QString &axis);       // h | v
    Q_INVOKABLE void rotateSelection(qreal degrees);
    // Object ▸ Transform: rotate (a = degrees), scale (a, b = percent),
    // reflect (a = axis angle in degrees: 0 flips over a horizontal axis,
    // 90 over a vertical one), shear (a, b = degrees), about the selection's
    // centre; `copy` leaves the original and transforms a duplicate.
    // False for an unknown kind.
    Q_INVOKABLE bool transformSelection(const QString &kind, qreal a, qreal b = 0, bool copy = false);
    // Object ▸ Blend: `steps` shapes between the two selected ones, in a group.
    Q_INVOKABLE QString blendSelection(int steps);
    Q_INVOKABLE QString blendNodes(const QString &firstId, const QString &secondId, int steps);
    QString liquifyMode() const { return m_liquifyMode; } void setLiquifyMode(const QString &m);
    qreal liquifyRadius() const { return m_liquifyRadius; } void setLiquifyRadius(qreal r);
    qreal liquifyIntensity() const { return m_liquifyIntensity; } void setLiquifyIntensity(qreal v);
    int blendSteps() const { return m_blendSteps; } void setBlendSteps(int s);
    QString symbolSprayMode() const { return m_symbolSprayMode; } void setSymbolSprayMode(const QString &m);
    qreal symbolSprayRadius() const { return m_symbolSprayRadius; } void setSymbolSprayRadius(qreal r);
    qreal symbolSprayDensity() const { return m_symbolSprayDensity; } void setSymbolSprayDensity(qreal d);
    QString activeSymbolId() const; void setActiveSymbolId(const QString &id);
    int selectedSliceIndex() const; void setSelectedSliceIndex(int i);
    Q_INVOKABLE void deleteSelectedSlice();
    QString livePaintSelectionGroup() const { return m_lpSelectGroup; }
    const QStringList &selectedLivePaintFaces() const { return m_lpSelectedFaces; }
    const QStringList &selectedLivePaintEdges() const { return m_lpSelectedEdges; }
    int livePaintSelectionCount() const { return m_lpSelectedFaces.size() + m_lpSelectedEdges.size(); }
    Q_INVOKABLE void clearLivePaintSelection();
    Q_INVOKABLE void toggleLivePaintFaceSelection(const QString &groupId, const QString &faceKey, bool additive);
    Q_INVOKABLE void toggleLivePaintEdgeSelection(const QString &groupId, const QString &edgeKey, bool additive);
    Q_INVOKABLE void applyFillToLivePaintSelection();
    Q_INVOKABLE void applyStrokeToLivePaintSelection();
    Q_INVOKABLE void clearLivePaintSelectionPaint();
    QString graphType() const; void setGraphType(const QString &t);
    QString graphData() const; void setGraphData(const QString &d);
    bool selectionIsGraph() const;
    Q_INVOKABLE QString createGraph(qreal x, qreal y, qreal w, qreal h, const QString &type = QString(), const QString &data = QString());
    Q_INVOKABLE bool updateSelectedGraph(const QString &type, const QString &data);

    // Per-corner Live Corners
    bool selectionHasLiveCorners() const;
    qreal selectionLiveCornerRadius() const;
    QString selectionLiveCornerStyle() const;
    Q_INVOKABLE void setSelectionLiveCorner(qreal radius, const QString &style = QString(), int sub = -1, int idx = -1);
    Q_INVOKABLE void setSelectionCornerStyle(const QString &style);
    Q_INVOKABLE void cycleSelectionCornerStyle();

    // Live Repeat (Mirror / Radial / Grid)
    bool selectionIsRepeat() const;
    QString selectionRepeatKind() const;
    QVariantMap selectionRepeatInfo() const;
    Q_INVOKABLE QString makeRepeat(const QString &kind);
    Q_INVOKABLE void updateRepeat(const QVariantMap &params);
    Q_INVOKABLE void expandRepeat();
    Q_INVOKABLE void releaseRepeat();

    // Drawing Modes (Shift+D), Navigator minimap, Paste on All Artboards
    QString drawMode() const { return m_drawMode; }
    void setDrawMode(const QString &mode);
    Q_INVOKABLE void cycleDrawMode();
    QString drawInsideTargetId() const { return m_drawInsideTargetId; }
    bool canDrawInside() const;
    bool showNavigator() const { return m_showNavigator; }
    void setShowNavigator(bool show);
    QString navigatorDataUri() const { return m_navigatorDataUri; }
    QRectF navigatorBounds() const { return m_navigatorBounds; }
    Q_INVOKABLE void refreshNavigator();
    Q_INVOKABLE void pasteOnAllArtboards();

    // Live Editable Path Blends
    bool selectionIsLiveBlend() const;
    QVariantMap selectionBlendInfo() const;
    bool canReplaceBlendSpine() const;
    Q_INVOKABLE QString makeLiveBlend(int steps = -1);
    Q_INVOKABLE QString makeLiveBlendNodes(const QString &firstId, const QString &secondId, int steps = -1);
    Q_INVOKABLE void updateBlend(const QVariantMap &params);
    Q_INVOKABLE void expandBlend();
    Q_INVOKABLE void releaseBlend();
    Q_INVOKABLE void replaceBlendSpine();
    Q_INVOKABLE void reverseBlendSpine();
    Q_INVOKABLE void reverseBlendStack();

    // Text Wrap & Glyphs
    bool selectionHasTextWrap() const;
    qreal selectionTextWrapOffset() const;
    bool selectionIgnoreTextWrap() const;
    Q_INVOKABLE void makeTextWrap();
    Q_INVOKABLE void releaseTextWrap();
    Q_INVOKABLE void setTextWrapOffset(qreal offset);
    Q_INVOKABLE void setSelectionIgnoreTextWrap(bool ignore);
    bool showGlyphsPanel() const { return m_showGlyphsPanel; }
    void setShowGlyphsPanel(bool show);
    Q_INVOKABLE QString glyphName(const QString &ch) const;
    Q_INVOKABLE QStringList glyphAlternates(const QString &family, const QString &ch) const;
    Q_INVOKABLE void insertGlyphAt(const QString &text, int at = -1, int removeLen = 0);

    // Live features (src/workflowfeatures.cpp)
    bool showColorGuide() const { return m_showColorGuide; }
    void setShowColorGuide(bool show);
    Q_INVOKABLE QVariantMap colorHarmony(const QColor &base, const QString &rule, int tintSteps = 4) const;
    Q_INVOKABLE int saveColorsToSwatches(const QStringList &hexColors, const QString &prefix = QString());

    int selectionTextColumns() const;
    void setSelectionTextColumns(int cols);
    qreal selectionTextColumnGutter() const;
    void setSelectionTextColumnGutter(qreal gutter);
    bool selectionTextAutoSize() const;
    void setSelectionTextAutoSize(bool autoSize);
    Q_INVOKABLE void resetSelectionFeatures();

    QVariantMap customShortcuts() const;
    Q_INVOKABLE QString shortcutFor(const QString &actionId, const QString &fallback) const;
    Q_INVOKABLE void setCustomShortcut(const QString &actionId, const QString &sequence);
    Q_INVOKABLE void resetCustomShortcuts();
    Q_INVOKABLE QString shortcutConflict(const QString &actionId, const QString &sequence, const QVariantList &defaults = QVariantList()) const;

    bool selectionIsGuide() const;
    bool canMakePathGuides() const;
    Q_INVOKABLE void makePathGuides();
    Q_INVOKABLE void releasePathGuides();

    QString editingPatternTileType() const;
    qreal editingPatternBrickOffset() const;
    Q_INVOKABLE void setEditingPatternTiling(const QString &tileType, qreal brickOffset = 0.5);

    QString variablesCsv() const;
    void setVariablesCsv(const QString &csv);
    QStringList variableColumns() const;
    int variableRowCount() const;
    int activeVariableRow() const { return m_activeVariableRow; }
    QString selectionVariableBinding() const;
    Q_INVOKABLE void bindSelectionVariable(const QString &column);
    Q_INVOKABLE void unbindSelectionVariable();
    Q_INVOKABLE bool applyVariableRow(int rowIndex);
    Q_INVOKABLE QVariantMap batchExportVariables(const QUrl &folderUrl, const QString &format = QStringLiteral("png"));
    Q_INVOKABLE QVariantList variableBindingsSummary() const;

    QVariantList embeddedImages() const;
    Q_INVOKABLE bool unembedImage(const QString &nodeId, const QUrl &destUrl);
    Q_INVOKABLE bool editOriginalResource(const QString &path);
    Q_INVOKABLE bool revealResourceFolder(const QString &path);

    // src/arrangefeatures.cpp
    QString keyObjectId() const;
    void setKeyObjectId(const QString &id);
    Q_INVOKABLE void setSelectionAsKeyObject();
    Q_INVOKABLE void clearKeyObject();
    Q_INVOKABLE void alignToKey(const QString &edge);
    Q_INVOKABLE void distributeSpacing(const QString &axis, qreal gapPx = -1.0);
    Q_INVOKABLE void transformEach(qreal scaleX, qreal scaleY, qreal moveX, qreal moveY, qreal angleDeg, bool reflectX = false, bool reflectY = false, bool random = false, int seed = 1);
    Q_INVOKABLE void selectSameExtra(const QString &what);
    Q_INVOKABLE void selectObjects(const QString &kind);

    bool selectionIsIntertwine() const;
    QVariantList selectionIntertwineZones() const;
    Q_INVOKABLE QString makeIntertwine();
    Q_INVOKABLE void releaseIntertwine();
    Q_INVOKABLE bool addIntertwineZone(qreal x, qreal y, qreal w, qreal h, const QString &frontChildId = QString());
    Q_INVOKABLE void swapIntertwineZone(int index = 0);
    Q_INVOKABLE void clearIntertwineZones();

    bool globalEditActive() const { return !m_globalEditSourceId.isEmpty(); }
    int globalEditMatchCount() const { return m_globalEditMatches.size(); }
    QStringList globalEditMatchIds() const { return m_globalEditMatches; }
    Q_INVOKABLE int startGlobalEdit();
    Q_INVOKABLE void stopGlobalEdit();
    Q_INVOKABLE int propagateGlobalEdit();
    Q_INVOKABLE void selectGlobalEditMatches();

    QVariantList exportAssets() const;
    Q_INVOKABLE int addSelectionToAssets();
    Q_INVOKABLE void removeExportAsset(const QString &assetId);
    Q_INVOKABLE void renameExportAsset(const QString &assetId, const QString &name);
    Q_INVOKABLE void clearExportAssets();
    Q_INVOKABLE QVariantMap exportCollectedAssets(const QUrl &folderUrl, const QVariantList &scales, const QStringList &formats);

    bool showSeparationsPreview() const { return m_showSeparationsPreview; }
    void setShowSeparationsPreview(bool show);
    bool plateCyan() const { return m_plateCyan; }
    void setPlateCyan(bool on);
    bool plateMagenta() const { return m_plateMagenta; }
    void setPlateMagenta(bool on);
    bool plateYellow() const { return m_plateYellow; }
    void setPlateYellow(bool on);
    bool plateBlack() const { return m_plateBlack; }
    void setPlateBlack(bool on);
    bool inkLimitEnabled() const { return m_inkLimitEnabled; }
    void setInkLimitEnabled(bool on);
    int inkLimitPercent() const { return m_inkLimitPercent; }
    void setInkLimitPercent(int pct);
    QString separationsPreviewUri() const { return m_separationsUri; }
    int separationsPeakTac() const { return m_separationsPeakTac; }
    Q_INVOKABLE void refreshSeparationsPreview();
    Q_INVOKABLE QVariantMap sampleInkAt(qreal docX, qreal docY) const;
    QColor mapSeparationColor(const QColor &c) const;

    // src/drawingfeatures.cpp
    Q_INVOKABLE QString addLinearDimension(qreal x1, qreal y1, qreal x2, qreal y2, qreal offset = 24.0);
    Q_INVOKABLE QString addRadialDimension(qreal cx, qreal cy, qreal radius, qreal angleDeg = -35.0);
    Q_INVOKABLE QString addAngularDimension(qreal vx, qreal vy, qreal x1, qreal y1, qreal x2, qreal y2, qreal arcRadius = 40.0);
    Q_INVOKABLE QString addDimensionForSelection(const QString &kind = QStringLiteral("linear"));
    Q_INVOKABLE bool updateDimensionParams(const QString &id, const QVariantList &params);
    static bool parseDimensionParams(const Node *g, QString *kindOut, QList<qreal> *paramsOut);
    bool rebuildDimensionGroup(Node *g, const QString &kind, const QList<qreal> &params) const;

    QStringList widthProfilePresets() const;
    QString selectionWidthProfile() const;
    Q_INVOKABLE void applyWidthProfilePreset(const QString &preset);
    Q_INVOKABLE void saveCustomWidthProfile(const QString &name);
    bool selectionHasBristle() const;
    Q_INVOKABLE void applyBristleBrush(int bristles = 7, qreal width = 12.0, qreal thickness = 0.45);
    Q_INVOKABLE void removeBristleBrush();

    QString selectionSolid3DMapSymbol() const;
    Q_INVOKABLE void setSolid3DMapSymbol(const QString &symbolId);
    Q_INVOKABLE void setSolid3DLightingPreset(int preset);
    Q_INVOKABLE void setSolid3DExtraMaterial(int preset);

    Q_INVOKABLE bool fitArtboardToArtwork(int index = -1, qreal margin = 0.0);
    Q_INVOKABLE bool fitArtboardToSelection(int index = -1, qreal margin = 0.0);
    Q_INVOKABLE int convertSelectionToArtboards();
    Q_INVOKABLE bool makeMockup(const QString &surfacePreset = QStringLiteral("perspective-card"));
    Q_INVOKABLE void releaseMockup();
    // Measure tool readout, set by the canvas.
    // Reference point for Rotate/Scale tools and the transform dialogs;
    // cleared when the selection changes.
    Q_PROPERTY(QPointF transformPivot READ transformPivot NOTIFY pivotChanged)
    Q_PROPERTY(bool hasTransformPivot READ hasTransformPivot NOTIFY pivotChanged)
    Q_PROPERTY(QString measureInfo READ measureInfo NOTIFY measureChanged)
    QString measureInfo() const { return m_measure; }
    QPointF transformPivot() const { return m_hasPivot ? m_pivot : selectionBounds().center(); }
    bool hasTransformPivot() const { return m_hasPivot; }
    Q_INVOKABLE void setTransformPivot(const QPointF &p);
    Q_INVOKABLE void clearTransformPivot();
    void setMeasureInfo(const QString &m) { if (m == m_measure) return; m_measure = m; emit measureChanged(); }
    Q_INVOKABLE void nudge(qreal dx, qreal dy);
    Q_INVOKABLE void setSelectionBounds(qreal x, qreal y, qreal w, qreal h, bool keepRatio = false);
    Q_INVOKABLE void setSelectionName(const QString &name);
    Q_INVOKABLE void setNodeVisible(const QString &id, bool v);
    Q_INVOKABLE void setNodeLocked(const QString &id, bool l);
    Q_INVOKABLE void setNodeName(const QString &id, const QString &name);
    // before | after | into; false (reason in the status) when refused:
    // layers sit at the top level or inside layers (sublayers), never in a
    // group, and objects stay inside layers.
    Q_INVOKABLE bool moveNode(const QString &id, const QString &targetId, const QString &where);
    Q_INVOKABLE void lockSelection();
    Q_INVOKABLE void hideSelection();
    Q_INVOKABLE void unlockAll();
    Q_INVOKABLE void showAll();
    Q_INVOKABLE QString addLayer();
    Q_INVOKABLE QString addSublayer(const QString &parentId = QString());
    Q_INVOKABLE bool deleteLayer(const QString &id);
    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();
    // While interactionCancelRequested is being delivered: -1 undo, 1 redo.
    // A canvas that spent the request on its own gesture (dropped a drag,
    // took the last anchor off a path being drawn) consumes it.
    int historyRequest() const { return m_historyRequest; }
    void consumeHistoryRequest() { m_historyRequestConsumed = true; }
    Q_INVOKABLE void copy();
    Q_INVOKABLE void cut();
    Q_INVOKABLE void paste(const QString &placement = QString());
    Q_INVOKABLE void swapFillStroke();
    Q_INVOKABLE void resetColors();
    QString colorProfile() const { return m_doc->colorProfile; } void setColorProfile(const QString &p);
    static QStringList colorProfiles();
    QVariantMap colorSettings() const;
    QString colorError() const;
    QStringList colorAssetErrors() const;
    Q_INVOKABLE bool applyColorSettings(const QString &workingSpace);
    Q_INVOKABLE QColor displayColor(const QColor &color) const;
    bool overprintPreview() const { return m_overprintPreview; } void setOverprintPreview(bool enabled);
    QString proofMode() const { return m_proofMode; } void setProofMode(const QString &m);
    bool gamutWarning() const { return m_gamutWarning; } void setGamutWarning(bool b);
    Q_INVOKABLE bool fillOutOfSrgb() const;   // the current fill would clip in sRGB
    // Print numbers for the colour editor, in the document's working space:
    // CMYK through the press profile (percent), Lab (D50).
    Q_INVOKABLE QVariantMap colorToCmyk(const QColor &c) const;
    Q_INVOKABLE QColor colorFromCmyk(qreal c, qreal m, qreal y, qreal k) const;
    Q_INVOKABLE QVariantMap colorToLab(const QColor &c) const;
    Q_INVOKABLE QColor colorFromLab(qreal l, qreal a, qreal b) const;
    Q_INVOKABLE bool colorOutOfCmyk(const QColor &c) const;   // the press cannot hold it
    QVariantList sliceList() const;
    bool showSlices() const { return m_showSlices; } void setShowSlices(bool b);
    bool showSelfIntersections() const { return m_showSelfIntersections; } void setShowSelfIntersections(bool b);
    bool showBleed() const { return m_showBleed; } void setShowBleed(bool b);
    // Self-intersections: where the selected paths cross
    // themselves, in document units; and a repair that rebuilds each
    // crossing closed path as the clean outline its fill rule paints.
    Q_INVOKABLE QVariantList selfIntersections() const;
    Q_INVOKABLE int repairSelfIntersections();   // paths rebuilt
    Q_INVOKABLE QString makeSliceFromSelection(const QString &name = QString());
    Q_INVOKABLE QString addSlice(qreal x, qreal y, qreal w, qreal h, const QString &name = QString());
    Q_INVOKABLE void renameSlice(int index, const QString &name);
    Q_INVOKABLE void setSliceRect(int index, qreal x, qreal y, qreal w, qreal h);
    Q_INVOKABLE void deleteSlice(int index);
    Q_INVOKABLE void clearSlices();
    Q_INVOKABLE void addArtboard(qreal w, qreal h, const QString &name = QString());
    Q_INVOKABLE int duplicateArtboard(int index, bool withArtwork = true);
    Q_INVOKABLE bool reorderArtboard(int index, int destination);
    Q_INVOKABLE bool setArtboardGeometry(int index, qreal x, qreal y, qreal width, qreal height, bool withArtwork = true);
    Q_INVOKABLE bool moveArtboard(int index, qreal x, qreal y, bool withArtwork = true);
    Q_INVOKABLE bool arrangeArtboards(int columns, qreal spacing, bool withArtwork = true);
    Q_INVOKABLE int exportArtboardIndex(const QVariantMap &job) const;
    // The artboards an "artboards" job exports: every one, or the set named
    // by `artboardIds` (in document order, ids no longer present skipped).
    Q_INVOKABLE QList<int> exportArtboardIndices(const QVariantMap &job) const;
    Q_INVOKABLE void deleteArtboard(int index);
    Q_INVOKABLE void renameArtboard(int index, const QString &name);
    Q_INVOKABLE void setArtboardRect(int index, qreal x, qreal y, qreal w, qreal h);
    Q_INVOKABLE void setArtboardBackground(int index, const QColor &c, bool transparent);
    Q_INVOKABLE void setArtboardBleed(int index, qreal bleed, qreal margin);   // print bleed outside, safe margin inside, document units
    Q_INVOKABLE void addTextAt(const QPointF &docPoint, const QString &text);
    // Shape commands for scripts (the tools draw through addShape): each
    // makes one object in the default style, selects it and returns its id.
    Q_INVOKABLE QString addRect(qreal x, qreal y, qreal w, qreal h, qreal radius = 0);
    Q_INVOKABLE QString addEllipse(qreal x, qreal y, qreal w, qreal h);
    Q_INVOKABLE QString addLine(qreal x1, qreal y1, qreal x2, qreal y2);
    Q_INVOKABLE QString addPath(const QString &svgPathData);
    Q_INVOKABLE QString addText(qreal x, qreal y, const QString &text);
    // ── guides ──────────────────────────────────────────────────────────
    Q_INVOKABLE QString addGuide(bool horizontal, qreal pos);
    Q_INVOKABLE void setGuidePos(const QString &id, qreal pos);
    Q_INVOKABLE void setGuideColor(const QString &id, const QColor &color);   // invalid = back to the default
    Q_INVOKABLE void setGuideLocked(const QString &id, bool locked);
    Q_INVOKABLE void removeGuide(const QString &id);
    Q_INVOKABLE void clearGuides();
    Q_INVOKABLE void guidesFromSelection();   // four guides on the selection's bounds
    // Canvas drags mutate document()->guides live, then commit before → after.
    void commitGuides(const QList<Guide> &before, const QList<Guide> &after, const QString &text);

    // Interactive edits from the canvas: snapshot, mutate live, commit once.
    void beginEdit(bool copy = false);
    void setEditTransform(const QTransform &worldDelta);
    void endEdit(const QString &text);
    void cancelEdit();
    bool editing() const { return m_editing; }
    // A nested scene notification invalidates this tag, even while the outer
    // setEditTransform notification is still being delivered.
    QStringList committedTransformIds() const;
    std::optional<QPointF> committedTranslation() const;
    bool transformSceneChange() const { return m_transformSceneSerial && m_transformSceneSerial == m_sceneChangeSerial; }
    // The ids a live canvas gesture is moving. While one is in progress these
    // are the only nodes in the document that change.
    QStringList editingIds() const { return m_editSnapshot.keys(); }
    // Direct property write for a node edit that happened on the canvas.
    void commitProps(const QString &id, const NodeProps &before, const NodeProps &after, const QString &text);
    QString addShape(std::unique_ptr<Node> node, const QString &text);   // into the active layer, selects it
    // The Type tool placed this empty text and its editor is about to open:
    // what is typed first joins the step that placed it, and leaving it
    // empty takes that step out of the history.
    void noteFreshText(const QString &id);

signals:
    void savingChanged();
    void saveFinished(bool complete, const QString &failure);
    void artboardOrderAboutToChange();
    void unitsChanged();
    void packageChanged();
    void packageFinished(const QString &path, bool cancelled);
    void packageReportReady(const QVariantMap &report);
    void windowsChanged();
    void sessionStateChanged();
    void sessionCheckpointReady(bool success, const QString &failure);
    void externalFilesChanged();
    void fileActionFinished(const QString &operation, bool success, bool cancelled);
    void externalSaveConflict();
    void scriptRunningChanged();
    void nativeChanged();
    void openingChanged();
    void importFinished(const QString &path, bool success, bool cancelled);
    void artworkPageChoiceRequired(const QUrl &url, int pages);
    void nativeFinished(bool applied, const QString &failure, bool cancelled);
    void tracePreviewChanged();
    void measureChanged();
    void pivotChanged();
    void transformDialogRequested(const QString &kind);   // Alt+click with the Rotate/Scale tool
    void editRangeChanged();
    void navigatorChanged();
    void textDraftChanged(const QString &storyId, const QVariantList &edits, const QString &text, const QVariantMap &delta, int caret);
    void textDraftInvalidated(const QString &reason);
    void librariesChanged();
    void templatesChanged();
    void prefsChanged();
    void recoveryChanged();
    void autosaved(const QString &file);
    void backgroundSaveChanged();
    void exportQueueChanged();
    void exportPresetsChanged();
    void exportFinished(const QStringList &files, const QString &failure, bool cancelled);
    void symbolEditChanged();
    void isolationChanged();
    void clipEditChanged();
    void patternEditChanged();
    void documentAboutToChange(); // finish transient edits while the old document is active
    void interactionCancelRequested(); // undo/redo: the canvas drops a gesture in progress first
    void activeDocumentChanged();
    void documentsChanged();
    void documentClosed(const QString &id);
    void documentChanged();
    void importReportReady();
    void statusChanged();
    void toolChanged();
    void appearanceChanged();
    void recentFilesChanged();
    void selectionChanged();
    void selectionGeometryChanged();
    void tabContextChanged();
    void historyChanged();
    void structureChanged();
    void viewChanged();
    void overlaysChanged();
    void guidesChanged();
    void sceneChanged();      // anything the canvas must repaint for
    void error(const QString &message);
    // A completed operation the user should know about (a saved SVG too
    // large to reopen). Not a failure: scripts and the CLI keep going.
    void warning(const QString &message);

private:
    std::shared_ptr<DocumentPackageWork> m_packageWork;
    int m_packageProgress = 0;
    QString m_packageMessage;
    std::shared_ptr<DocumentPackageWork> preparePackage(const QUrl &parentFolder, const QString &name, bool synchronous = true);
    void capturePackage(const std::shared_ptr<DocumentPackageWork> &work);
    void finishPackage(const std::shared_ptr<DocumentPackageWork> &work);
    void stopPackage();
    void pinArtboardReferences();
    bool relocateArtboards(const QList<Artboard> &boards, bool withArtwork, const QString &label);
    std::vector<Node *> duplicationSources(const QStringList &selection, int *additionalFrames = nullptr) const;
    Node *firstSelectedShape() const;
    Node *firstSelectedText() const;
    int characterQueryIndex(const TextData &) const;
    QVariantMap characterQueryProperties(const TextData &) const;
    void forEachSelectedText(const std::function<void(TextData &)> &fn, const QString &text, bool guardCharacterScale = false);
    bool transformSelectedText(const std::function<bool(TextData &, QString *)> &, const QString &label);
    bool formatNamedCharacterSelection(const QVariantMap &, const QString &label);
    void formatSelectedParagraph(const TextParagraphOverride &style, const QString &label);
    void editTabStops(const std::function<void(QList<TabStop> &)> &fn, const QString &label);
    static TextStyle presetTextStyle(const QString &name);
    bool forEachSelectedShape(const std::function<void(Node *)> &fn, const QString &text, bool guardCharacterScale = false, bool authorCharacterFill = false);
    Paint currentPaint(bool fill) const;
    Paint currentPaintFor(const QString &target) const;
    static Paint *paintSlot(Node *n, const QString &target);   // null when the node has no such paint
    void mutatePaint(const QString &target, const std::function<void(Paint &)> &fn, const QString &text);
    // Every selected node whose appearance can carry effects: shapes, and
    // groups/instances as a whole.
    void forEachSelectedAppearance(const std::function<void(Node *)> &fn, const QString &text);
    // The effect list a target names on every selected object that has one.
    void forEachSelectedEffects(const QString &target, const std::function<void(QList<Effect> &)> &fn, const QString &text);
    static QVariantMap effectEntry(const Effect &e, int index);
    std::unique_ptr<Node> expandedNode(const Node *n, QString *failure = nullptr);
    std::unique_ptr<Node> rasterizedNode(const Node *n, qreal scale, const QColor &background, QString *failure = nullptr) const;
    void loadPreferences();
    void savePreference(const QString &key, const QVariant &value);
    bool m_showSlices = true;
    bool m_showSelfIntersections = false;
    bool m_showBleed = true;
    bool m_overprintPreview = false;
    QString m_proofMode = QStringLiteral("off");
    bool m_gamutWarning = false;
    QPointF m_pivot; bool m_hasPivot = false; QStringList m_pivotSelection;
    int m_autosaveMinutes = 1;
    bool m_embedImages = true;
    QString m_printProfile;
    qreal m_nudgeStep = 1;
    int m_magicTolerance = 40;
    QString m_renderEngine;   // set by loadPreferences
    QVariantMap m_currentBrush;
    void pruneSelection();
    void setSelection(const QStringList &ids);
    Node *selectableAncestor(Node *n) const;
    void dropFromSelection(const Node *n);
    QList<Artboard> artboardsCopy() const { return m_doc->artboards; }
    void applyDefault(Node *n) const;
    bool pasteSvg(const QString &svg, const QString &placement = QString()) { return importSvg(svg, QStringLiteral("Paste"), QString(), placement); }
    // Bring an SVG document's artwork in with its clips, patterns and
    // symbols under fresh ids. With a group name the objects come in as one
    // group, fitted into the active artboard; without, as pasted objects.
    bool importSvg(const QString &svg, const QString &label, const QString &groupName, const QString &placement = QString());
    bool importDocument(Document &incoming, const QString &label, const QString &groupName, const QString &placement = QString());
    QString readArtworkSvg(const QUrl &url, int page, ImportReport *report);
    void publishImportReport(ImportReport report);
    // Symbol helpers: clone `n` with its world transform baked, all ids
    // fresh; expand one instance into artwork at its place in the tree.
    std::unique_ptr<Node> freshClone(const Node *n) const;
    QStringList expandUse(Node *use, UndoStack *st, const QString &label);
    bool selectionWouldCycle(const QString &symbolId, const std::vector<Node *> &sel) const;
    bool buildSymbolContent(const std::vector<Node *> &sel, SymbolDef &def, QPointF *origin) const;

    std::shared_ptr<Document> libraryDoc(const QString &name) const;
    QString importLibrarySymbol(Document &lib, const QString &symbolId, QMap<QString, SymbolDef> &symbols, QMap<QString, PatternDef> &patterns, QMap<QString, QString> &remap) const;
    QVariantList m_libraries;
    QVariantList m_templates;
    int m_editRangeStart = 0, m_editRangeLength = 0;
    bool m_paragraphEditContext = false;
    std::optional<QVariantMap> m_insertionProps;
    std::optional<QVariantMap> m_insertionAuthoredProps;
    std::optional<QVariantMap> textEditRecord(const TextData &, int start, int removed, const QString &inserted,
        const std::optional<QVariantMap> &, const std::optional<CharacterStyles::Insertion> &origin = std::nullopt) const;
    QPointer<QTextDocument> m_textDraftDocument;
    QPointer<QObject> m_textDraftEditor;
    QMetaObject::Connection m_textDraftChangeConnection, m_textDraftDestroyConnection, m_textDraftReplaceConnection;
    QString m_textDraftStoryId;
    TextData m_textDraftBase, m_textDraftCurrent;
    QVariantList m_textDraftHistory;
    QList<int> m_textDraftHistoryStops;
    std::optional<QVariantMap> m_textDraftPendingEdit;
    quint64 m_textDraftPendingGeneration = 0;
    int m_textDraftHistoryIndex = 0;
    bool m_textDraftUpdating = false, m_textDraftUndoEnabled = false;
    bool m_textDraftDispatching = false;
    bool eventFilter(QObject *object, QEvent *event) override;
    bool textDraftSourceCurrent() const;
    bool moveTextDraftHistory(int index);
    bool recordTextDraftEdit(const QVariantMap &edit, const QString &next);
    bool recordTextDraftEdits(const QVariantList &edits, const QString &next);
    void invalidateTextDraft(const QString &reason);
    int m_tabParagraph = -1;
    ScriptLibrary *m_scriptLibrary = nullptr;
    MacroRecorder *m_macroRecorder = nullptr;
    QString m_measure;
    // True when a character setter should go to the edit range instead.
    bool rangeActive() const;
    bool formatRangeIf(const QString &key, const QVariant &value, const QString &text);
    bool formatCharacterSelection(const QVariantMap &props, const QString &label);
    struct CharacterScaleSelection {
        QPointF value{100, 100};
        bool mixedX = false, mixedY = false;
    };
    CharacterScaleSelection characterScaleSelection() const;
    bool allowCharacterScaleFormat(const QVariantMap &props);
    bool allowTextCandidate(const TextData &text);
    void dropOwnRecovery();
    std::shared_ptr<BackgroundSaveState> m_backgroundSave;
    QTimer *m_backgroundSaveTimer = nullptr;
    QString m_autosaveStatus;
    bool m_backgroundRecoveryRequested = false;
    quint64 m_backgroundEpoch = 0;
    void advanceBackgroundSave();
    void invalidateBackgroundSave();
    void stopBackgroundSave();
    SnapshotJob *m_saveSnapshot = nullptr;
    QThread *m_saveThread = nullptr;
    void stopForegroundSave();
    QTimer *m_autosaveTimer = nullptr;
    QString m_recoveryId;
    QVariantList m_recovery;
    void runNextExportJob();
    friend int runExportWorker();

    bool launchExport(const QVariantMap &job, Document *source, const QStringList &selection, int queueIndex);
    void stopExport();
    void stopNativeJob();
    void stopNativePreview();
    ImportTask *m_importTask = nullptr;
    QVariantMap m_recentVersionImport;
    QStringList m_importQueue;
    QVariantMap m_lastImportResult;
    bool m_importAdopting = false;
    void startNextImport();
    void stopImport();
    NativeJob *m_nativeJob = nullptr;
    QVariantMap m_nativeProgress;
    ExportTask *m_exportTask = nullptr;
    QVariantMap m_exportProgress;
    int m_runningQueueIndex = -1;
    void saveExportQueue() const;
    void loadExportQueue();
    QVariantList m_queue;
    bool m_queueRunning = false, m_queueCancel = false;
    quint64 m_queueGeneration = 0;
    struct ExternalResource {
        QString local;
        QStringList locations;
    };
    struct DocumentSession {
        Document *doc = nullptr;
        QString id, name, recoveryId, status, initialSvg;
        QString importedFrom;   // the AI, PDF, EPS or DXF file this session was opened from
        QStringList selection;
        Style drawingStyle;
        QVariantMap brush;
        QString tool = QStringLiteral("select"), proof = QStringLiteral("off");
        bool outline = false, gamut = false;
        QTransform lastTransform;
        bool hasLastTransform = false, lastTransformCopy = false;
        int stop = 0, corner = 0, paragraph = -1;
        QString partInstance, partId;
        QString diskPath;
        QByteArray diskAccepted;
        QMap<QString, QByteArray> assetAccepted;
        QVariantMap diskState;
        QVariantList resources;
        QMap<QString, ExternalResource> externalResources;
        QString externalResourceBase;
        bool externalResourcesValid = false;
        QVariantMap uiState;
        QString snapshotFile;
        bool snapshotDirty = true;
        quint64 snapshotRevision = 0;
        quint64 recoveryRevision = std::numeric_limits<quint64>::max();
    };
    struct DiskStamp {
        int imageValid = -1;
        qint64 size = -1, modified = -1;
        QString canonical;
        QByteArray hash;
    };
    QMap<QString, DiskStamp> m_diskStamps;
    QFileSystemWatcher *m_fileWatcher = nullptr;
    bool m_checkingFiles = false;
    QThread *m_externalThread = nullptr;
    quint64 m_externalEpoch = 0;
    bool m_externalRequested = false, m_externalForce = false;
    static DiskStamp readDiskStamp(const QString &path, const DiskStamp *previous, bool force, bool image = false);
    void invalidateExternalResources(Document *doc = nullptr);
    const QMap<QString, ExternalResource> &externalResources(DocumentSession &session) const;
    QMap<QString, bool> externalPaths() const;
    void scheduleExternalScan(bool force);
    void stopExternalMonitoring();
    DiskStamp diskStamp(const QString &path, bool force);
    void startExternalMonitoring();
    void scanExternalFiles(bool force, const QMap<QString, DiskStamp> *prepared = nullptr);
    bool canSaveDocument(const QString &path);
    void acceptSavedDocument();
    bool replaceResource(const QString &path, const QString &href, const QString &label, bool background = false);
    FileActionJob *m_fileAction = nullptr;
    void stopFileAction();
    void cancelFileAction();
    QList<std::shared_ptr<DocumentSession>> m_documents;
    int m_untitledNumber = 0;
    DocumentSession &activeSession() const;
    std::shared_ptr<DocumentSession> makeSession(Document *doc);
    void hookDocument(Document *doc);
    void storeDocumentState();
    void restoreDocumentState();
    void resetDocumentToolState();
    void adoptDocument(Document *doc, bool background = false);
    bool documentOperationAllowed(const QString &operation);
    bool saveInterchangeCopy(const QString &path);
    friend class WindowManager;
    WindowManager *m_windowManager = nullptr;
    QString m_windowId;
    QList<Backend *> documentPeers() const;
    QJsonArray sessionRows(bool &ok, const QStringList &excluded = {}, const QStringList &discarded = {});
    QString m_sessionDir, m_sessionNotice;
    std::unique_ptr<QLockFile> m_sessionLock;
    QTimer *m_sessionTimer = nullptr;
    QTimer *m_checkpointTimer = nullptr;
    QThread *m_discardThread = nullptr;
    std::shared_ptr<SessionDiscardWork> m_discardWork;
    QMap<QString, QVariantMap> m_discardRows;
    QString m_discardFailure;
    QThread *m_sessionRestoreThread = nullptr;
    std::shared_ptr<SessionRestoreWork> m_sessionRestoreWork;
    bool prepareSessionStorage(const QString &directory);
    bool prepareSessionRestore(const QString &directory, const std::function<void(bool)> &ready);
    void stopSessionRestore();
    bool m_sessionLoading = false, m_sessionSaving = false, m_sessionFinished = false;
    bool m_preserveSessionCopies = false;
    static bool validSessionTool(const QString &tool);
    void requestSessionSave();
    void setSessionNotice(const QString &message);
    bool writeSession(const QStringList &excluded = {}, const QStringList &discarded = {}, const QString &activeId = {});
    QString snapshotSvg(Document *doc);
    SnapshotJob *snapshotJob(Document *doc, QObject *parent);
    Document *m_doc;
    ObjectModel *m_objects = nullptr;
    HistoryModel *m_history = nullptr;
    QString m_status;
    QTimer *m_statusTimer = nullptr;
    int m_statusTimeoutMs = 6000;
    bool m_statusHeld = false;
    QString m_tool = QStringLiteral("select");
    Style m_default;
    int m_selectedStop = 0;
    int m_selectedCorner = 0;
    int m_meshRows = 3, m_meshCols = 3;
    int m_selectedFreeform = 0;
    bool m_freeformLineMode = false;
    int m_selectedPuppet = -1;
    QString m_freeformTarget = QStringLiteral("fill");
    QStringList m_selection;
    // GUI-thread lookup cache. Drop it before publishing document mutations;
    // changing tabs/selection also changes its key. No render thread uses it.
    struct SelectionLookup {
        const Document *document = nullptr;
        const Node *root = nullptr;
        QStringList ids;
        std::vector<Node *> nodes;
        Node *shape = nullptr, *text = nullptr;
        bool shapeKnown = false, textKnown = false;
    };
    mutable std::optional<SelectionLookup> m_selectionLookup;
    struct DocumentColorsCache {
        const Document *document = nullptr;
        const Node *root = nullptr; // identity only; content signals invalidate the values
        QVariantList values;
    };
    mutable std::optional<DocumentColorsCache> m_documentColorsCache;
    void prepareSelectionLookup() const;
    mutable std::optional<QRectF> m_selectionBoundsCache, m_selectionExportBoundsCache;
    std::optional<QRectF> m_editTranslationBounds;
    struct EditBounds { QTransform world; QRectF geometry, visual; bool hasGeometry = false, hasVisual = false; };
    mutable QHash<QString, EditBounds> m_editBounds;
    QSet<QString> m_editBoundsExcluded;
    QRectF editBounds(const Node *node, bool visual) const;
    QString m_partInstance, m_partId;      // part selection inside a symbol instance
    const Node *partNode() const;          // the part in the symbol's content, or null
    Paint partPaint(bool fill) const;      // the override when set, else the part's own paint
    void setPartPaint(bool fill, const Paint &paint, const QString &text);
    bool m_editing = false;
    bool m_geometryCommitPending = false;
    bool m_editCopy = false, m_editHasTransform = false;
    quint64 m_sceneChangeSerial = 0, m_transformSceneSerial = 0, m_committedTransformSerial = 0;
    QTransform m_editTransform;
    QMap<QString, NodeProps> m_editSnapshot;
    bool m_outline = false, m_pixelPreview = false, m_showGrid = false, m_snapGrid = false, m_artboardLabels = true, m_smooth = true;
    bool m_smartGuides = true, m_snapGuides = true;
    qreal m_roundedRectRadius = 12;
    qreal m_arcBend = 1;
    int m_rectGridRows = 4;
    int m_rectGridColumns = 4;
    int m_polarGridRings = 4;
    int m_polarGridSpokes = 8;
    int m_polygonSides = 6, m_starPoints = 5;
    int m_spiralSegments = 12, m_spiralDecay = 80;
    qreal m_arrowHead = 24, m_arrowHeadWidth = 24, m_arrowShaft = 8, m_calloutRadius = 8;
    // Shape Builder session: regions over the selection, and the node ids
    // Region::sources indexes into (back to front).
    mutable QList<Geometry::Region> m_regions;
    QStringList m_regionSources;
    mutable QStringList m_regionKeys;
    mutable std::shared_ptr<Node> m_livePaintPreview;
    bool m_livePaintEdges=false;
    Node *selectedLivePaintGroup() const;
    void refreshLivePaintRegions() const;
    bool beginLivePaint();
    qreal m_shapeGap = 0;
    qreal m_regionEpsilon = 0.05;   // "really there" area, scaled to the artwork
    qreal m_starRatio = 0.5, m_pencilSmoothing = 2.0, m_brushWidth = 12.0, m_eraserWidth = 24.0, m_blobWidth = 20.0, m_reshapeRadius = 80.0;
    bool m_pressureEnabled = true;
    qreal m_calligraphyWidth = 16.0, m_calligraphyAngle = 30.0, m_calligraphyThinness = 0.15, m_calligraphyFixation = 1.0;
    bool m_calligraphyTilt = true;
    qreal m_strokeStabilisation = 0.0;
    QString m_eyedropperMode = QStringLiteral("appearance");
    QString m_freeTransformMode = QStringLiteral("free");
    QString m_liquifyMode = QStringLiteral("warp");
    qreal m_liquifyRadius = 48.0;
    qreal m_liquifyIntensity = 0.5;
    int m_blendSteps = 8;
    QString m_symbolSprayMode = QStringLiteral("spray");
    qreal m_symbolSprayRadius = 64.0;
    qreal m_symbolSprayDensity = 0.5;
    QString m_activeSymbolId;
    int m_selectedSliceIndex = -1;
    QString m_lpSelectGroup;
    QStringList m_lpSelectedFaces, m_lpSelectedEdges;
    QString m_graphType = QStringLiteral("column");
    QString m_graphData = QStringLiteral("Q1,35,22\nQ2,52,38\nQ3,44,58\nQ4,70,49");
    QString m_drawMode = QStringLiteral("normal");
    QString m_drawInsideTargetId;
    bool m_showNavigator = false;
    QString m_navigatorDataUri;
    QRectF m_navigatorBounds;
    bool m_showGlyphsPanel = false;
    bool m_showColorGuide = false;
    int m_activeVariableRow = -1;
    mutable bool m_shortcutsLoaded = false;
    mutable QVariantMap m_customShortcuts;
    // State for the features above
    QString m_keyObjectId;
    QString m_globalEditSourceId;
    QStringList m_globalEditMatches;
    bool m_showSeparationsPreview = false;
    bool m_plateCyan = true, m_plateMagenta = true, m_plateYellow = true, m_plateBlack = true;
    bool m_inkLimitEnabled = false;
    int m_inkLimitPercent = 300;
    QString m_separationsUri;
    int m_separationsPeakTac = 0;
    qreal m_gridSize = 10;
    QString m_gridKind = QStringLiteral("rect"); qreal m_gridAngle = 30; int m_gridDivisions = 12;
    // Symbol edit session: which symbol, how many instances it had when the
    // session opened, and the def maps as they were, so leaving can turn
    // the whole session into one command on the main stack.
    QString m_editSymbol, m_editInstance;
    QString m_isolatedGroup; const Document *m_isolatedDoc = nullptr;
    int m_historyRequest = 0; bool m_historyRequestConsumed = false;
    // The empty text the Type tool placed last, and where its step sits in the history.
    QString m_freshTextId; const Document *m_freshTextDoc = nullptr; int m_freshTextIndex = 0;
    bool freshTextOnTop() const;
    int m_editInstances = 0;
    QString m_editClip, m_editClipRef; bool m_editClipMask = false;   // clip edit session
    QString m_editPattern; QPolygonF m_editTile;                      // pattern edit session
    QList<QPainterPath> m_pfPreview;                                  // pathfinder hover preview, document space
    QList<TracePreviewShape> m_tracePreview;                          // trace preview, document space
    bool m_tracePreviewVisible = true;
    QMap<QString, SymbolDef> m_editSymbolsBefore;
    QMap<QString, ClipDef> m_editClipsBefore;
    QMap<QString, PatternDef> m_editPatternsBefore;
    // Everything else document-level (artboards, guides, grids, units,
    // styles, colours, slices, saved selections, the active layer) as it
    // was when a definition edit session opened: Cancel puts it back, Apply
    // folds its changes into the session's single command.
    struct IsolationDocState;
    std::shared_ptr<IsolationDocState> m_editDocBefore;
    void beginIsolationDocState();
    std::shared_ptr<IsolationDocState> endIsolationDocState();
    void pushIsolationDocChanges(const std::shared_ptr<IsolationDocState> &after, UndoStack *st, const QString &label);
    bool isolationDocChanged(const std::shared_ptr<IsolationDocState> &after) const;
};
