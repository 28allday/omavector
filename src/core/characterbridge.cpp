#include "characterbridge.h"
#include "printpdf.h"
#include "node.h"
#include "color/colorpipeline.h"
#include <QFontDatabase>
#include <QRawFont>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QtEndian>

namespace CharacterStyles {
namespace {
bool fail(QString *error, const QString &message) { if (error) *error = message; return false; }
QString physicalName(const QRawFont &raw) { return QString::fromLatin1(PrintPdf::fontPostScriptName(raw)); }
}
std::optional<PhysicalFontStyle> physicalFontStyle(const QRawFont &raw) {
    if (!raw.isValid()) return {};
    const auto os2 = raw.fontTable("OS/2"), head = raw.fontTable("head");
    if (os2.size() < 6 || (os2.size() < 64 && head.size() < 46)) return {};
    const int weight = qFromBigEndian<quint16>(os2.constData() + 4);
    if (weight < 1 || weight > 1000) return {};
    const bool italic = os2.size() >= 64 ? (qFromBigEndian<quint16>(os2.constData() + 62) & 0x201) != 0
        : (qFromBigEndian<quint16>(head.constData() + 44) & 2) != 0;
    return PhysicalFontStyle{weight, italic};
}
std::optional<QVariantMap> DrawingContext::face(const QString &name, const TextData &base, bool required, QString *error) {
    QString cacheKey=name+'\0'+base.family;
    for(auto it=base.embeddedFonts.cbegin();it!=base.embeddedFonts.cend();++it)if(*it)cacheKey+='\0'+it.key()+':'+QString::fromLatin1((*it)->fingerprint().toHex());
    if (faces.contains(cacheKey)) return faces[cacheKey];
    const auto candidate = [&](const QFont &font) -> std::optional<QVariantMap> {
        const auto raw = QRawFont::fromFont(font);
        const auto style = physicalFontStyle(raw);
        QString authored=raw.familyName();bool embedded=false;
        for(auto it=base.embeddedFonts.cbegin();it!=base.embeddedFonts.cend();++it)if(*it && (*it)->family()==raw.familyName()) {
            const auto identity=QJsonDocument::fromJson(it.key().toUtf8()).array();
            if(identity.size()!=3 || !style || identity[1].toInt()!=style->weight || identity[2].toBool()!=style->italic)continue;
            authored=identity[0].toString();
            if(base.family.trimmed().toCaseFolded()==authored)authored=base.family;
            else for(const auto &run:base.runs) {
                const auto family=run.props.value("family").toString();if(family.trimmed().toCaseFolded()==authored){authored=family;break;}
            }
            embedded=true;break;
        }
        if(!embedded && raw.familyName().startsWith(QLatin1String(".OmaVectorEmbedded-")))return {};
        const auto identity=[&](const QRawFont &face) {auto value=physicalName(face);if(embedded)value.remove(QRegularExpression(QStringLiteral("^(?:[A-Z]{6}\\+)+")));return value;};
        if (!style || identity(raw) != name || !raw.fontTable("fvar").isEmpty()) return {};
        QVariantMap props{{"family", authored}, {"weight", style->weight}, {"italic", style->italic}};
        // The drawing model addresses family/weight/italic. Verify
        // that these values select the same physical face without synthesis.
        const auto actual = QRawFont::fromFont(base.fontFor(props));
        if (identity(actual) != name || physicalFontStyle(actual) != style || !actual.fontTable("fvar").isEmpty()) return {};
        return props;
    };
    if (auto props = candidate(base.font())) { faces.insert(cacheKey, *props); return props; }
    for(auto it=base.embeddedFonts.cbegin();it!=base.embeddedFonts.cend();++it)if(*it) {
        const auto identity=QJsonDocument::fromJson(it.key().toUtf8()).array();if(identity.size()!=3)continue;
        QFont font((*it)->family());font.setWeight(QFont::Weight(identity[1].toInt()));font.setItalic(identity[2].toBool());
        if(auto props=candidate(font)){faces.insert(cacheKey,*props);return props;}
    }
    auto families = QFontDatabase::families(); families.removeAll(base.family); families.prepend(base.family);
    for (const auto &family : families) for (const auto &style : QFontDatabase::styles(family)) {
        if(family.startsWith(QLatin1String(".OmaVectorEmbedded-")))continue;
        if (auto props = candidate(QFontDatabase::font(family, style, 12))) { faces.insert(cacheKey, *props); return props; }
    }
    if (required) { fail(error, QStringLiteral("Unavailable exact physical character font: ") + name); return {}; }
    // A virtual marker that contributes neither glyphs nor metrics still
    // retains its own nominal identity. Never replace it with the visible font.
    // Do not cache this unresolved value as a validated physical face.
    return QVariantMap{{"family", name}, {"weight", 400}, {"italic", false}};
}
std::optional<QVariantMap> DrawingContext::properties(const Resolved &resolved, const TextData &base,
                                                     const QString &characters, bool metrics, QString *error) {
    const auto invalid = problem(resolved); if (!invalid.isEmpty()) { fail(error, invalid); return {}; }
    auto font = face(resolved.font.postScriptName, base, metrics || !characters.isEmpty(), error); if (!font) return {};
    const auto raw = QRawFont::fromFont(base.fontFor(*font));
    QString glyphs = characters; glyphs.remove('\r'); glyphs.remove('\n'); glyphs.remove(QChar(0x2028));
    for (auto glyph : raw.glyphIndexesForString(glyphs)) if (!glyph) { fail(error, QStringLiteral("Named characters require substitute glyph fonts")); return {}; }
    const auto &fill = resolved.fill;
    const QString space = fill.colorSpace == "DeviceRGB" ? "rgb" : fill.colorSpace == "DeviceCMYK" ? "cmyk" : fill.colorSpace == "DeviceGray" ? "gray" : fill.colorSpace;
    if (!colors.hasSpace(space) || colors.channels(space) != int(fill.model)) { fail(error, QStringLiteral("Missing or mismatched named-character colour profile")); return {}; }
    PdfBlend::Components components{};
    for (int i = 0; i < fill.components.size(); ++i) components[i] = fill.components[i];
    const auto rgb = colors.convert(components, space, "rgb", fill.renderingIntent, fill.blackPointCompensation);
    auto preview = QColor::fromRgbF(std::clamp(rgb[0], 0., 1.), std::clamp(rgb[1], 0., 1.), std::clamp(rgb[2], 0., 1.));
    if (workingProfile != QLatin1String("sRGB")) {
        QImage pixel(1, 1, QImage::Format_RGBA32FPx4); pixel.setPixelColor(0, 0, preview);
        preview = OmaColor::convert(pixel, QStringLiteral("sRGB"), workingProfile).pixelColor(0, 0);
    }
    QVariantMap features; for (auto it = resolved.features.cbegin(); it != resolved.features.cend(); ++it) features[it.key()] = int(it.value());
    QStringList decorations; if (resolved.underline) decorations << "underline"; if (resolved.strikeThrough) decorations << "line-through";
    QVariantMap props = *font;
    props.insert("size", resolved.size); props.insert("leading", resolved.leading); props.insert("autoLeading", resolved.autoLeading);
    props.insert("tracking", resolved.trackingPoints()); props.insert("baselineShift", resolved.baselineShift - base.baselineShift);
    props.insert("characterScaleX", resolved.characterScaleX); props.insert("characterScaleY", resolved.characterScaleY);
    props.insert("decoration", decorations.join(' ')); props.insert("features", features);
    props.insert("fill", preview.name(QColor::HexArgb));
    props.insert("fillSource", PdfBlend::source(space, {components}, {preview}, fill.renderingIntent, fill.blackPointCompensation));
    return props;
}
static bool projectImpl(TextData &text, DrawingContext &context, QString *error) {
    auto next = text;
    if (!next.characterStyleResolver.bind(next.text, next.characterStyleBindings, error)) return false;
    if (next.characterStyleBindings.entries().isEmpty() && !next.characterStyleBindings.terminal()) return true;
    if (next.kind != TextData::Point || !next.axes.isEmpty() || !std::isfinite(next.baselineShift))
        return fail(error, QStringLiteral("Named character projection requires point text without variable axes"));
    const Resolved defaults;
    for (auto it = next.features.cbegin(); it != next.features.cend(); ++it)
        if (!defaults.features.contains(it.key()) && it.value()) return fail(error, QStringLiteral("Unsupported base character feature"));
    // Reuse the editor's full range/leading/UTF16 validation without an edit.
    auto plain = next; plain.characterStyleBindings = {};
    if (next.text.size() > 1000000 || next.runs.size() > 100000
        || !plain.editText(0, 0, {}))
        return fail(error, QStringLiteral("Invalid or excessive character drawing runs"));
    QList<QVariantMap> projected; projected.reserve(next.characterStyleBindings.entries().size());
    QList<int> boundaries{0, int(next.text.size())};
    for (const auto &range : next.characterStyleBindings.entries()) {
        const auto props = context.properties(range.binding.effective(), next, next.text.mid(range.start, range.length), true, error);
        if (!props) return false;
        projected.append(*props); boundaries << range.start << range.start + range.length;
    }
    for (const auto &run : next.runs) boundaries << run.start << run.start + run.length;
    std::sort(boundaries.begin(), boundaries.end());
    boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());
    QList<TextRun> runs; int legacy = 0, named = 0;
    for (int i = 0; i + 1 < boundaries.size(); ++i) {
        const int from = boundaries[i], to = boundaries[i + 1];
        while (legacy < next.runs.size() && next.runs[legacy].start + next.runs[legacy].length <= from) ++legacy;
        while (named < next.characterStyleBindings.entries().size()
            && next.characterStyleBindings.entries()[named].start + next.characterStyleBindings.entries()[named].length <= from) ++named;
        QVariantMap props;
        if (legacy < next.runs.size() && next.runs[legacy].start <= from) props = next.runs[legacy].props;
        if (named < next.characterStyleBindings.entries().size() && next.characterStyleBindings.entries()[named].start <= from)
            for (auto it = projected[named].cbegin(); it != projected[named].cend(); ++it) props[it.key()] = it.value();
        if (props.isEmpty() || to <= from) continue;
        if (!runs.isEmpty() && runs.last().start + runs.last().length == from && runs.last().props == props) runs.last().length += to - from;
        else runs.append({from, to - from, props});
    }
    next.runs = std::move(runs);
    // A later detach keeps the same reference-em rendering choice.
    next.pointLayoutVersion = 1;
    if (next.characterStyleBindings.terminal()) {
        const bool metrics = next.text.isEmpty() || next.text.endsWith('\n') || next.text.endsWith(QChar(0x2028));
        const auto props = context.properties(next.characterStyleBindings.terminal()->effective(), next, {}, metrics, error);
        if (!props) return false;
        auto terminal = next.terminalProps.value_or(QVariantMap{});
        for (auto it = props->cbegin(); it != props->cend(); ++it) terminal[it.key()] = it.value();
        next.terminalProps = terminal;
    }
    text = std::move(next); return true;
}
bool project(TextData &text, DrawingContext &context, QString *error) {
    try { return projectImpl(text, context, error); }
    catch (const std::exception &exception) { return fail(error, QString::fromUtf8(exception.what())); }
}
bool project(TextData &text, QString *error) {
    if (!text.hasNamedCharacterStyles()) return true;
    try {
        DrawingContext context(text.characterStyleDefinitions, text.characterStyleColorProfile);
        return project(text, context, error);
    } catch (const std::exception &exception) { return fail(error, QString::fromUtf8(exception.what())); }
}
namespace {
bool legacyBinding(Binding &binding, const TextData &base, DrawingContext &context, const QVariantMap &changes, QString *error) {
    auto values = binding.local ? binding.local->toMap() : QVariantMap{};
    const QMap<QString, QStringList> fields{{"family", {"font"}}, {"weight", {"font"}}, {"italic", {"font"}},
        {"size", {"size"}}, {"leading", {"leading"}}, {"autoLeading", {"autoLeading"}},
        {"characterScaleX", {"characterScaleX"}}, {"characterScaleY", {"characterScaleY"}},
        {"tracking", {"trackingThousandthsEm", "trackingPoints"}}, {"baselineShift", {"baselineShift"}},
        {"decoration", {"underline", "strikeThrough"}}, {"fill", {"fill"}}, {"features", {"features"}}};
    bool erased = false; QVariantMap patch;
    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
        if (!it->isValid() || it->isNull()) {
            for (const auto &name : fields.value(it.key())) erased |= values.remove(name) > 0;
        } else patch[it.key()] = it.value();
    }
    if (erased) {
        const auto remaining = Properties::fromMap(values); if (!remaining) return fail(error, QStringLiteral("Invalid character local removal"));
        binding.local = *remaining;
    }
    auto typed = QVariantMap{};
    for (const QString key : {"size", "leading", "autoLeading", "characterScaleX", "characterScaleY"})
        if (patch.contains(key)) typed[key] = patch[key];
    if (patch.contains("tracking")) typed["trackingPoints"] = patch["tracking"];
    if (patch.contains("baselineShift")) {
        bool ok = false; const auto delta = patch["baselineShift"].toDouble(&ok);
        if (!ok || !std::isfinite(delta)) return fail(error, QStringLiteral("Invalid character baseline shift"));
        typed["baselineShift"] = base.baselineShift + delta;
    }
    if (patch.contains("decoration")) {
        if (patch["decoration"].metaType().id() != QMetaType::QString) return fail(error, QStringLiteral("Invalid character decoration"));
        const auto words = patch["decoration"].toString().split(' ', Qt::SkipEmptyParts);
        for (const auto &word : words) if (word != "none" && word != "underline" && word != "line-through") return fail(error, QStringLiteral("Unsupported named character decoration"));
        typed["underline"] = words.contains("underline"); typed["strikeThrough"] = words.contains("line-through");
    }
    if (patch.contains("features")) {
        if (patch["features"].metaType().id() != QMetaType::QVariantMap) return fail(error, QStringLiteral("Invalid character features"));
        QVariantMap flags;
        const auto incoming = patch["features"].toMap();
        for (auto it = incoming.cbegin(); it != incoming.cend(); ++it) {
            const int type = it->metaType().id(); const double enabled = it->toDouble();
            if ((type != QMetaType::Bool && type != QMetaType::Int && type != QMetaType::LongLong && type != QMetaType::Double) || (enabled != 0 && enabled != 1)) return fail(error, QStringLiteral("Invalid Boolean character feature"));
            flags[it.key()] = bool(enabled);
        }
        typed["features"] = flags;
    }
    if (patch.contains("family") || patch.contains("weight") || patch.contains("italic")) {
        const auto current = context.properties(binding.effective(), base, {}, false, error); if (!current) return false;
        auto fontProps = *current;
        for (const QString key : {"family", "weight", "italic"}) if (patch.contains(key)) fontProps[key] = patch[key];
        const auto raw = QRawFont::fromFont(base.fontFor(fontProps)); const auto name = physicalName(raw);
        const auto style = physicalFontStyle(raw);
        if (!style || !raw.fontTable("fvar").isEmpty() || raw.familyName().compare(fontProps["family"].toString(), Qt::CaseInsensitive) != 0
            || style->weight != fontProps["weight"].toInt() || style->italic != fontProps["italic"].toBool())
            return fail(error, QStringLiteral("Unavailable exact character font style"));
        FontFaceIdentity identity{name}; if (name == binding.effective().font.postScriptName) identity = binding.effective().font;
        Properties font; font.font = identity; typed["font"] = font.toMap()["font"];
    }
    if (patch.contains("fill") || patch.contains("fillSource") || changes.contains("fillSource")) {
        const auto current = context.properties(binding.effective(), base, {}, false, error); if (!current) return false;
        const QColor preview(patch.value("fill", current->value("fill")).toString());
        if (!preview.isValid() || preview.alpha() != 255) return fail(error, QStringLiteral("Named character paint must be an opaque process colour"));
        ProcessSolid color;
        const auto source = patch.value("fillSource").toString();
        if (!source.isEmpty()) {
            const auto decoded = QByteArray::fromBase64Encoding(source.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
            const auto object = decoded ? QJsonDocument::fromJson(decoded.decoded).object() : QJsonObject{};
            const auto samples = object["samples"].toArray();
            if (object["v"].toInt() != 1 || object.contains("spot") || samples.size() != 1 || !object["bpc"].isBool()) return fail(error, QStringLiteral("Invalid process character paint snapshot"));
            const auto row = samples[0].toArray(); const QString space = object["space"].toString();
            PdfBlend::Colors colors(base.characterStyleDefinitions); const int channels = colors.channels(space);
            if (!colors.hasSpace(space) || (channels != 1 && channels != 3 && channels != 4) || row.size() != 5 || QColor(row[0].toString()).rgba() != preview.rgba()) return fail(error, QStringLiteral("Mismatched process character paint snapshot"));
            color.model = ProcessSolid::Model(channels); color.colorSpace = space == "rgb" ? "DeviceRGB" : space == "cmyk" ? "DeviceCMYK" : space == "gray" ? "DeviceGray" : space;
            color.renderingIntent = object["intent"].toInt(-1); color.blackPointCompensation = object["bpc"].toBool();
            for (int at = 0; at < channels; ++at) { if (!row[at + 1].isDouble()) return fail(error, QStringLiteral("Invalid process character component")); color.components.append(row[at + 1].toDouble()); }
        } else {
            if (base.characterStyleColorProfile != "sRGB") return fail(error, QStringLiteral("Named character paint editing needs the working ICC profile"));
            color.model = ProcessSolid::Model::Rgb; color.colorSpace = "DeviceRGB"; color.components = {preview.redF(), preview.greenF(), preview.blueF()};
        }
        Properties paint; paint.fill = color; typed["fill"] = paint.toMap()["fill"];
    }
    if (!typed.isEmpty()) {
        const auto props = Properties::fromMap(typed); if (!props) return fail(error, QStringLiteral("Unsupported authored named character properties"));
        if (!applyLocal(binding, *props, error)) return false;
    }
    return true;
}
}
bool prepareInsertion(const TextData &text, int start, int removed, const QVariantMap &authored, Insertion &out, QString *error,
                      const std::optional<Insertion> &origin) {
    out.association = origin ? origin->association : insertionBinding(text.text, text.characterStyleBindings, start, removed);
    if (!out.association) return true;
    try {
        DrawingContext context(text.characterStyleDefinitions, text.characterStyleColorProfile);
        return legacyBinding(*out.association, text, context, authored, error);
    } catch (const std::exception &exception) { return fail(error, QString::fromUtf8(exception.what())); }
}
std::optional<QVariantMap> insertionProperties(const TextData &text, int start, QString *error) {
    const auto binding = insertionBinding(text.text, text.characterStyleBindings, start, 0);
    if (!binding) return start == text.text.size() ? text.terminalCharacterProps() : text.propsAt(start);
    try {
        DrawingContext context(text.characterStyleDefinitions, text.characterStyleColorProfile);
        return context.properties(binding->effective(), text, {}, false, error);
    } catch (const std::exception &exception) { fail(error, QString::fromUtf8(exception.what())); return {}; }
}
bool formatLegacy(TextData &text, int start, int length, const QVariantMap &props, QString *error) {
    auto next = text; auto bindings = text.characterStyleBindings;
    try {
        DrawingContext context(text.characterStyleDefinitions, text.characterStyleColorProfile);
        if (!transformLocal(text.text, bindings, start, length, [&](Binding &b) { return legacyBinding(b, text, context, props, error); }, error)) return false;
        next.characterStyleBindings = {};
        if (!next.applyRun(start, length, props)) return fail(error, QStringLiteral("Invalid character drawing properties"));
        next.characterStyleBindings = std::move(bindings);
        if (!project(next, context, error)) return false;
        text = std::move(next); return true;
    } catch (const std::exception &exception) { return fail(error, QString::fromUtf8(exception.what())); }
}
bool clearLegacy(TextData &text, int start, int length, QString *error) {
    auto next = text; auto bindings = text.characterStyleBindings;
    if (!clearLocal(text.text, bindings, start, length, error)) return false;
    next.characterStyleBindings = {}; if (!next.clearRuns(start, length)) return false;
    next.characterStyleBindings = std::move(bindings);
    if (!project(next, error)) return false;
    text = std::move(next); return true;
}
bool editText(TextData &text, int start, int removed, const QString &inserted,
              const std::optional<QVariantMap> &props, const std::optional<Properties> &characterProps,
              const std::optional<Insertion> &association, QString *error) {
    auto insertion = association;
    if (props && !characterProps) {
        Insertion authored; if (!prepareInsertion(text, start, removed, *props, authored, error)) return false; insertion = authored;
    }
    auto next = text; auto bindings = text.characterStyleBindings;
    auto origin = insertion ? insertion->association : insertionBinding(text.text, bindings, start, removed);
    if (!origin && characterProps && !characterProps->toMap().isEmpty()) return fail(error, QStringLiteral("Character insertion properties need an association"));
    if (!CharacterStyles::edit(text.text, bindings, start, removed, inserted, insertion, error)) return false;
    next.characterStyleBindings = {};
    if (!next.editText(start, removed, inserted, props)) return fail(error, QStringLiteral("Invalid character text edit"));
    next.characterStyleBindings = std::move(bindings);
    if (characterProps && !characterProps->toMap().isEmpty()) {
        if (!applyLocal(next.text, next.characterStyleBindings, start, int(inserted.size()), *characterProps, error)) return false;
        if (start + removed == text.text.size() && origin) {
            if (!applyLocal(*origin, *characterProps, error)) return false;
            next.characterStyleBindings.terminal() = *origin;
        }
    }
    if (!project(next, error)) return false;
    text = std::move(next); return true;
}
} // namespace CharacterStyles

namespace {
bool characterRange(const TextData &text, int start, int length) {
    const auto boundary = [&](int at) { return at >= 0 && at <= text.text.size()
        && !(at > 0 && at < text.text.size() && text.text[at - 1].isHighSurrogate() && text.text[at].isLowSurrogate()); };
    return length >= 0 && start >= 0 && start <= text.text.size() && length <= text.text.size() - start
        && boundary(start) && boundary(start + length);
}
}
bool TextData::applyCharacterProperties(int start, int length, const CharacterStyles::Properties &properties, QString *error) {
    if (!characterRange(*this, start, length)) return false;
    auto next = *this;
    if (!length && start == text.size()) {
        if (!next.characterStyleBindings.terminal())
            next.characterStyleBindings.terminal() = CharacterStyles::insertionBinding(text, characterStyleBindings, start, 0);
        if (next.characterStyleBindings.terminal() && !CharacterStyles::applyLocal(*next.characterStyleBindings.terminal(), properties, error)) return false;
    } else if (!CharacterStyles::applyLocal(text, next.characterStyleBindings, start, length, properties, error)) return false;
    if (!CharacterStyles::project(next, error)) return false;
    *this = std::move(next); return true;
}
bool TextData::clearCharacterProperties(int start, int length, QString *error) {
    if (!characterRange(*this, start, length)) return false;
    auto next = *this;
    if (!length && start == text.size()) {
        if (next.characterStyleBindings.terminal()) next.characterStyleBindings.terminal()->local.reset();
    } else if (!CharacterStyles::clearLocal(text, next.characterStyleBindings, start, length, error)) return false;
    if (!CharacterStyles::project(next, error)) return false;
    *this = std::move(next); return true;
}
bool TextData::detachCharacterStyles(int start, int length, QString *error) {
    if (!characterRange(*this, start, length)) return false;
    auto next = *this;
    if (!length && start == text.size()) next.characterStyleBindings.terminal().reset();
    else if (!CharacterStyles::setRange(text, next.characterStyleBindings, start, length, {}, error)) return false;
    if (!CharacterStyles::project(next, error)) return false;
    *this = std::move(next); return true;
}
