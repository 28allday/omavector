#include "artworkcolors.h"
#include "colorpipeline.h"
#include "core/document.h"
#include "core/effects.h"
#include <QHash>
#include <QSet>
#include <functional>
#include <algorithm>
#include <cmath>
#include <stdexcept>

QString convertImportedColors(Document &source, const Document &destination) {
    if (source.colorProfile == destination.colorProfile && source.colorConfig == destination.colorConfig) return {};
    const auto unsupported = [] { return QObject::tr("This artwork cannot be converted between working colour spaces without changing its appearance. Open it in its own document, or use matching working spaces. No artwork was pasted."); };
    if (!OmaColor::validate(source.colorConfig, source.colorProfile, source.colorConfigHash).isEmpty()
        || !OmaColor::validate(destination.colorConfig, destination.colorProfile, destination.colorConfigHash).isEmpty()) return unsupported();
    // Retained PDF colour models, foreign definitions and luminance masks
    // have independent colour/data semantics. Never reinterpret them as RGB.
    if (!source.defsXml.trimmed().isEmpty()) return unsupported();
    for (const auto &clip : source.clips) if (clip.isMask) return unsupported();
    for (const auto &global : source.globalColors) if (global.spot) return unsupported();
    QString error; QHash<quint64, QColor> cache;
    auto color = [&](QColor &value) {
        if (!error.isEmpty() || !value.isValid()) return;
        const quint64 key = value.rgba64();
        if (cache.contains(key)) { value = cache.value(key); return; }
        if (cache.size() >= 65536) { error = QObject::tr("This artwork has too many distinct colours to convert during paste. Open it in its own document."); return; }
        QImage pixel(1, 1, QImage::Format_RGBA32FPx4); pixel.setPixelColor(0, 0, value);
        const auto converted = OmaColor::convert(pixel, source.colorProfile, destination.colorProfile);
        const float *rgba = reinterpret_cast<const float *>(converted.constBits());
        for (int i = 0; i < 3; ++i) if (!std::isfinite(rgba[i]) || rgba[i] < -.0001f || rgba[i] > 1.0001f) {
            error = QObject::tr("Copied colour %1 in %2 is outside %3. Use matching working spaces to keep the editable colours. No artwork was pasted.").arg(value.name(), source.colorProfile, destination.colorProfile); return;
        }
        QColor next = QColor::fromRgbF(std::clamp(rgba[0], 0.f, 1.f), std::clamp(rgba[1], 0.f, 1.f), std::clamp(rgba[2], 0.f, 1.f), value.alphaF());
        cache.insert(key, next); value = next;
    };
    auto paint = [&](Paint &p) {
        if (!p.pdfSource.isEmpty() || p.hasInkPreview() || p.kind == Paint::Reference) { error = unsupported(); return; }
        if (p.kind == Paint::Color) color(p.color);
        if (p.isGradient()) for (auto &stop : p.stops) color(stop.color);
        if(p.isMesh())p.mesh.mapColors([&](QColor c,int){color(c);return c;});
        if (p.isFreeform()) for (auto &point : p.freeform.points) color(point.color);
    };
    auto effects = [&](QList<Effect> &list) { for (auto &effect : list) if (Effects::hasColor(effect.type)) color(effect.color); };
    QSet<Node *> visited;
    std::function<void(Node *)> tree = [&](Node *node) {
        if (!node || visited.contains(node) || !error.isEmpty()) return;
        visited.insert(node);
        if (node->type == NodeType::Unknown) { error = unsupported(); return; }
        for (auto it = node->extraAttrs.cbegin(); it != node->extraAttrs.cend(); ++it)
            if (it.key().startsWith("omavector:pdf-")) { error = unsupported(); return; }
        auto &s = node->style; paint(s.fill); paint(s.stroke.paint);
        effects(s.effects); effects(s.fillEffects); effects(s.strokeEffects);
        for (auto &extra : s.extras) { paint(extra.activePaint()); effects(extra.effects); }
        if (node->tintAmount > 0) color(node->tint);
        for (auto &override : node->overrides) { if (override.fill) paint(*override.fill); if (override.stroke) paint(*override.stroke); }
        for (auto &run : node->text.runs) if (run.props.contains("fill")) {
            QColor value(run.props.value("fill").toString()); color(value); run.props["fill"] = value.name(QColor::HexArgb);
        }
        for (const auto &child : node->children) tree(child.get());
    };
    try {
        tree(source.baseRoot());
        for (auto &symbol : source.symbols) tree(symbol.content.get());
        for (auto &pattern : source.patterns) tree(pattern.content.get());
        for (auto &gradient : source.gradients) paint(gradient);
        for (auto &global : source.globalColors) color(global.color);
        // Clip geometry carries no paint; image pixels already carry their
        // own ICC profile and the renderer converts them on import.
    } catch (const std::exception &e) { return QObject::tr("Cannot convert copied colours: %1").arg(QString::fromUtf8(e.what())); }
    if (error.isEmpty()) { source.colorProfile = destination.colorProfile; source.colorConfig = destination.colorConfig; source.colorConfigHash = destination.colorConfigHash; }
    return error;
}
