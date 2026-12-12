#pragma once
#include <span>
#include <QColor>
#include "pdfdevicen.h"
#include <QImage>
#include <QJsonObject>
#include <QMap>
#include <QString>
#include <array>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <QPointF>

class Painter;
class PaintSurface;
class QTransform;
class Node;
class Document;
struct ClipDef;
struct Paint;
struct RenderOptions;

// PDF's blending components are retained separately from the editable RGB
// preview. They are used only while a paint still matches its saved preview.
namespace PdfBlend {
// Inherited SVG composition stops at retained PDF/native symbol content.
// Used by both component composition and vector export group boundaries.
bool sourceSvgContext(const Node *, const RenderOptions &, bool inherited);
bool sameRgbSpace(const QString &a, const QString &b, const QString &definitions);
using Components = std::array<double, 4>;
// Original process samples and independent coverage. The fourth component is
// black in CMYK, never alpha. Valid only while the embedded preview is current.
struct ProcessImage {
    QImage components, coverage;
    // Illustrator's colourized grayscale retains its original sample plane
    // separately from the derived process components used for rendering.
    QImage graySamples;
    Components grayTint{};
    int grayTintChannels = 0; // 0: XN; 1/3/4: XC colour model
    bool grayAlpha = false;  // declared alpha, including an all-opaque plane
    QString space;
    QByteArray profile;
    int channels = 0;
    bool valid() const { return channels && !components.isNull() && coverage.size()==components.size(); }
    qint64 bytes() const { return components.sizeInBytes()+coverage.sizeInBytes()+graySamples.sizeInBytes()+profile.size(); }
};
QRgba64 tintedGraySample(quint16 gray, const Components &tint, int channels);
QRgba64 illustratorGraySample(quint16 gray, const Components &tint, int tintChannels, bool alpha, int channels);
QString source(const QString &space, const QList<Components> &values, const QList<QColor> &previews, int intent = 1,
               bool bpc = true, const QString &spot = {}, const QList<double> &tints = {});
QString processSource(const QString &space, const Components &base, int channels, const QColor &basePreview,
                      double tint, const QColor &preview);
bool processBase(const Paint &, Components *base, QString *space, int *channels);
bool retintProcess(Paint &, double tint, const QString &definitions);
bool recolorProcess(Paint &, const QColor &, const QString &definitions);
bool detachProcess(Paint &);
// Intentional colour/topology reauthoring materializes original channel fields
// on the current lattice. No process or named-ink sample passes through RGB.
bool rebuildMeshSource(Paint &, const QString &definitions, QString *error = nullptr);
bool setMeshColor(Paint &, int sample, const QColor &, const QString &definitions, QString *error = nullptr);
bool removeMeshLine(Paint &, bool row, int line, const QString &definitions, QString *error = nullptr);
QString group(const QString &space, bool isolated, bool knockout, int intent = 1, bool bpc = true);
// Authored process-linked stops, validated against the complete sampled ramp.
class Colors;
struct ProcessStop {
    int sample = -1;
    QString name;
    Components base{};
    int channels = 0;
    double tint = 1;
};
QList<ProcessStop> processGradientStops(const Paint &, const Colors &);
// Source-space process components and independent named-ink coverage. An
// unbound authored stop may itself be a mixture (for example an inserted stop).
// Colour is the retained editing preview; coverage never comes from that RGB.
struct GradientInkDefinition {
    QString name;
    Components base{};
    bool operator==(const GradientInkDefinition &) const = default;
};
struct SourceInkStop {
    double offset = 0;
    QColor color;
    Components process{};
    QList<double> inks;
    QString name; // optional authored swatch link
    Components base{};
    double tint = 1;
    bool spot = false;
    bool operator==(const SourceInkStop &) const = default;
};
struct InkGradient {
    QString space;
    QList<GradientInkDefinition> inks;
    QList<SourceInkStop> stops; // stable authoring order, independent of position
    int intent = 1;
    bool bpc = true;
    // Derived fields populated by readInkGradient, in render-sample order.
    QList<int> authoredSamples;
    QList<Components> processSamples;
    QList<QList<double>> inkSamples;
};
// Reject invalid/inconsistent mixtures atomically. These helpers do not change
// interpolation or infer an ink from an RGB preview. Their encoded ramps keep
// the original source condition and a separate tint plane for every spot.
bool setInkGradient(Paint &, const InkGradient &, const Colors &);
InkGradient readInkGradient(const Paint &, const Colors &);
// Validated, explicit process/spot planes for composition and export. No
// metadata is attached to the paint and no document resources are duplicated.
PdfDeviceN::PaintData gradientInkData(const Paint &, const Colors &);

// UI indices address authored stops; Paint::stops retains the dense render ramp.
// Invalid or unrelated source metadata leaves ordinary SVG stops unchanged.
QList<int> gradientStopSamples(const Paint &, const QString &definitions);
ProcessStop gradientStopLink(const Paint &, int index, const QString &definitions);
// A native ramp retains interpolation; a process-source ramp retains its ICC
// tuples and other links. Unsupported source mixtures leave the paint intact.
bool bindGradientStop(Paint &, int index, const QString &name, const QColor &base,
                      bool spot, const QString &definitions);
void setGradientStopColor(Paint &, int index, const QColor &, bool keepAlpha, const QString &definitions);
void setGradientStopOffset(Paint &, int index, double offset, const QString &definitions);
int addGradientStop(Paint &, double offset, const QString &definitions);
bool removeGradientStop(Paint &, int index, const QString &definitions);
void reverseGradient(Paint &, const QString &definitions);
bool retintGradientStop(Paint &, int index, double tint, const QString &definitions);
bool detachGradientStop(Paint &, int index, const QString &definitions);
// Mixed source recipes keep their source condition through swatch lifecycle
// changes. Unrelated ink planes/links and authored previews remain independent.
bool renameGradientInk(Paint &, const QString &before, const QString &after, const QString &definitions);
bool setGradientInkSpot(Paint &, const QString &name, bool spot, const QString &definitions);
QStringList processGradientNames(const Paint &, const QString &definitions);
bool updateProcessGradient(Paint &, const QString &name, const QColor &replacement,
                           bool detach, const QString &definitions);
QString inkDefinition(const QString &name, const QColor &base, const QList<QColor> &samples, const QString &alternate = {});
QString profileDefinition(const QByteArray &profile);
QString profileId(const QByteArray &profile);
QMap<QString, QString> profileDefinitions(const QString &definitions);
QMap<QString, QString> retainedDefinitions(const QString &definitions);
// The DeviceCMYK or ICC CMYK numbers a solid imported paint came with, while it still
// shows the colour it was imported with; press output writes these as-is.
bool sourceCmyk(const Paint &, QColor *out, const QString &definitions = {});
bool sourceCmykColors(const Paint &, QList<QColor> *out, const QString &definitions = {});
// Exact solid RGB samples whose preview is still current. ICC samples qualify
// only when their verified profile describes standard sRGB; no conversion or
// inference from the preview is performed. Output is unchanged on failure.
bool sourceRgb(const Paint &, Components *out = nullptr, const QString &definitions = {});
bool spotCmyk(const QString &name, const QColor &base, const QString &definitions, QColor *out, bool *rgbAlternate = nullptr);
QString renameInkData(const QString &data, const QString &before, const QString &after);
QString renamedInkDefinitions(const QString &definitions, const QString &before, const QString &after);
QString profilesFor(const QString &definitions, const QList<const Node *> &nodes, const QStringList &contexts = {}, QStringList *inkNames = nullptr);
QString copyContext(const Node *node);
bool render(Painter &, const Node *, const RenderOptions &);
bool renderSvg(Painter &, const Node *, const RenderOptions &);
bool inkAware(const Node *, const Document *);
// Bounded press-effect output: one 16-bit tint plane per process/named ink,
// and a separate coverage image. No ink is inferred from the RGB preview.
PdfDeviceN::ImageData renderInkImage(const Node *, const RenderOptions &, const QTransform &, const QSize &, QImage *coverage);
// After GPU-plan validation, normal children may use ordinary isolated layers.
bool gpuNormalChildren(const Node *, const RenderOptions &);
void prepareImageSources(const Document &); // bounded immutable GPU upload pixels, decoded on the import thread
QImage maskCoverage(const ClipDef &, const RenderOptions &, const QTransform &, const QSize &);
bool paintGpuMask(PaintSurface &, const ClipDef &, const RenderOptions &, const QTransform &);

// Owned by one canvas, and cleared whenever its document or render settings
// change. Navigation can transform the retained pixels; live edits get a
// bounded draft which is replaced with full detail when the gesture ends.
struct GpuPlan {
    bool supported = false, rgbBackdrop = false, knockout = false;
    quint64 visits = 0, alphaVisits = 0, groups = 0;
};
enum class SvgComposition { Native, Retained, MixedLinear };
class PreviewCache {
  public:
    PreviewCache();
    ~PreviewCache();
    // Same content/settings lifetime as GPU eligibility; transforms do not change composition.
    SvgComposition svgComposition(const Node *, const RenderOptions &);
    void clear();
    void refresh();
    void setAsynchronous(bool enabled);
    bool pending() const;
    QString error() const;
    quint64 cancellations() const;
    // Optional translation is a verified common document-space delta for
    // independent native geometry (DrawingCache::supportsLocalChanges).
    void retainGpuTransforms(const QStringList &roots, std::optional<QPointF> translation = {});
    // Resolved roots belong to this cache's document; no pointers are retained.
    void retainGpuTransformNodes(std::span<const Node *const> roots, std::optional<QPointF> translation = {});
    // Only for an identical, completed canvas snapshot in the same GPU context.
    // Rebind value-only cache records by document id; never retain source nodes.
    int inheritGpu(const PreviewCache &source, const Document &original, const Document &copy);
    bool render(Painter &, const Node *, const RenderOptions &);
    quint64 hits() const;
    quint64 renders() const;
    quint64 gpuGroups() const;
    quint64 gpuMasks() const;
    quint64 cpuMasks() const;
    void recordMask(bool gpu);
    void recordGpuGroup();
    void recordGpuHit();
    quint64 gpuHits() const;
    bool supportsGpu(const Node *, const RenderOptions &, const QString &space);
    GpuPlan gpuPlan(const Node *, const RenderOptions &, const QString &space);
    quint64 gpuChecks() const;
    QByteArray imageKey(const Node *, const QString &space);
    bool drawGpu(Painter &, const Node *, const RenderOptions &, const QString &context = {});
    bool drawGpuItem(Painter &, const Node *, const RenderOptions &, const QString &context, const QTransform &view);
    void keepGpu(Painter &, const Node *, const PaintSurface &, const QRectF &, const QString &context = {},
                 const RenderOptions *transformOptions = nullptr, qreal surfaceDpr = 1,
                 const QHash<QString,QRectF> *preparedTransforms = nullptr, const QRectF *localBoundsOverride = nullptr);
    void keepGpuItem(Painter &, const Node *, const PaintSurface &, const QRectF &, const QString &context,
                     const QTransform &view, const QRectF &localBounds);
    quint64 gpuPatches() const;
    // CPU SVG source-component pages and native effect layers share the existing
    // image budget. Navigation may resample them; settled views render exactly.
    bool drawCpuLayer(Painter &, const Node *, const RenderOptions &, const QString &context);
    void keepCpuLayer(Painter &, const Node *, const QImage &, const QRectF &, const QString &context);
    // The same for one fill or stroke row of a node: `view` maps the row's
    // `localBounds` (its effects included) to the device.
    bool drawCpuItem(Painter &, const Node *, const RenderOptions &, const QString &context, const QTransform &view);
    void keepCpuItem(Painter &, const Node *, const QImage &, const QRectF &, const QString &context, const QTransform &view, const QRectF &localBounds);
    // Navigation draws a kept layer stretched to the current scale. Once that
    // drifts an eighth of an octave, this redraws it at the current scale a few tiles
    // per frame and replaces it when complete, so no frame pays for the whole
    // page. `paint` draws the artwork in the painter's space at refinement
    // start; `finish` completes the assembled layer (its colour conversion).
    void refineGpu(Painter &, const Node *, const RenderOptions &, const QString &context,
                   const std::function<void(Painter &)> &paint, const std::function<bool(PaintSurface &)> &finish);
    quint64 gpuRefinements() const;
  private:
    struct Data;
    std::unique_ptr<Data> d;
};

class Colors {
  public:
    explicit Colors(const QString &definitions = {}, const QString &pressWorkingSpace = {});
    ~Colors();
    int channels(const QString &space) const;
    bool hasSpace(const QString &space) const;
    QByteArray profileBytes(const QString &space) const;
    // Whether a retained DeviceN definition's process names are plain press
    // components. ICC CMYK process values need conversion, not a channel copy.
    bool rawProcess(const QString &definition) const;
    double luminosity(const Components &, const QString &space) const;
    Components convert(const Components &, const QString &from, const QString &to, int intent = 1,
                       bool bpc = true) const;
    QColor preview(const Components &, const QString &space) const;
    Components fromPreview(const QColor &, const QString &space) const;
    // Process export operands in one explicit RGB/CMYK condition. Retain
    // matching current samples, convert other profiles, and use the edited
    // preview when saved metadata no longer matches. Untagged CMYK numbers
    // already refer to the selected output condition.
    Components exportComponents(const Paint &, const QString &space) const;
    QList<QPair<qreal,Components>> exportGradientComponents(const Paint &, const QString &space) const;
    QList<Components> exportMeshComponents(const Paint &, const QString &space) const;
    Components exportSpotComponents(const QString &name, const QColor &base, const QString &space) const;
    QImage exportCmykImage(const QImage &srgb, const QString &space) const;
    PdfDeviceN::ImageData retainedImage(const Node *, const QSize &size = {}) const;
    ProcessImage processImage(const Node *, const QSize &size = {}) const;
    QImage image(const Node *, const QImage &, const QString &space, int plane, bool shape = false,
                 const QStringList &inks = {}, bool retainInks = true) const;
    Paint paint(const Paint &, const QString &space, int plane, bool shape = false) const;

  private:
    struct Data;
    std::unique_ptr<Data> d;
};
// An Illustrator gradient stop's Midpoint (0-100): where the interval to
// the next stop reaches the even mix of their colours. Illustrator's PDF
// copy draws that interval as an exponential ramp whose exponent puts 0.5
// at the midpoint. The anchor depends on the midpoint, not the geometry:
// above 50 it runs forward, even for a radial gradient; below 50 it runs
// backward (over Encode 1 0), for linear gradients too. This keeps the exponent at least one in either direction.
// 50 is a straight ramp; an invalid value is not a ramp.
inline bool gradientMidpointReversed(double midpoint) { return midpoint < 50; }
inline double gradientMidpointExponent(double midpoint) {
    if (!std::isfinite(midpoint) || std::abs(midpoint - 50) <= 1e-6) return 1;
    if (midpoint <= 0 || midpoint >= 100) return 0;
    return std::log(0.5) / std::log((gradientMidpointReversed(midpoint) ? 100 - midpoint : midpoint) / 100);
}
// The next stop's share of the colour at t (0-1 along the interval).
inline double gradientMidpointMix(double t, double exponent, bool reversed) {
    if (exponent == 1) return t;
    return reversed ? 1 - std::pow(1 - t, exponent) : std::pow(t, exponent);
}
} // namespace PdfBlend
