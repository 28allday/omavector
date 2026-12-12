#include "backend.h"
#include "documentfonts.h"
#include "core/readbudget.h"
#include "core/textlayout.h"
#include "core/characterbridge.h"
#include "core/printpdf.h"
#include "core/renderer.h"
#include <QBuffer>
#include <QFontDatabase>
#include <QFontInfo>
#include <QPainter>
#include <QSet>
#include <QRawFont>
#include <QTextLayout>
#include <QTextBoundaryFinder>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtEndian>

namespace {
QString fontKey(const QString &family) { return family.trimmed().toCaseFolded(); }

bool genericFamily(const QString &family) {
    static const QSet<QString> generic = {QStringLiteral("serif"), QStringLiteral("sans-serif"), QStringLiteral("monospace"),
        QStringLiteral("cursive"), QStringLiteral("fantasy"), QStringLiteral("system-ui")};
    return generic.contains(fontKey(family));
}

QString installedFamily(const QString &family, const QStringList &installed) {
    const QString key = fontKey(family);
    if (key.isEmpty()) return {};
    if (genericFamily(key)) return key;
    for (const QString &f : installed) if (fontKey(f) == key) return f;
    // Qt can list a family qualified by its foundry. An unqualified SVG
    // family still requests that installed face successfully.
    if (!key.contains(QLatin1Char('['))) for (const QString &f : installed)
        if (fontKey(f.section(QStringLiteral(" ["), 0, 0)) == key) return family.trimmed();
    return {};
}

struct PhysicalFontCatalog {
    struct Face { QString family; int weight = 400; bool italic = false, variable = false; };
    QMap<QString, Face> faces;
    bool loaded = false;
    void load() {
        if (loaded) return; loaded = true;
        for (const auto &family : QFontDatabase::families()) for (const auto &style : QFontDatabase::styles(family)) {
            if(family.startsWith(QLatin1String(".OmaVectorEmbedded-")))continue;
            const auto raw = QRawFont::fromFont(QFontDatabase::font(family, style, 12));
            const auto physical = CharacterStyles::physicalFontStyle(raw); if (!physical) continue;
            const auto name = QString::fromLatin1(PrintPdf::fontPostScriptName(raw)); if (name.isEmpty()) continue;
            Face face{raw.familyName(), physical->weight, physical->italic, !raw.fontTable("fvar").isEmpty()};
            if (!faces.contains(name) || (faces.value(name).variable && !face.variable)) faces[name] = face;
        }
    }
    QString family(const QString &name) { load(); return faces.contains(name) ? faces.value(name).family : name; }
};
struct FontReplacement {
    QString key, target, error;
    PhysicalFontCatalog catalog;
    QMap<QString, std::optional<CharacterStyles::FontFaceIdentity>> replacements;
    bool replace(CharacterStyles::Properties &properties) {
        if (!properties.font || !error.isEmpty()) return false;
        auto &identity = *properties.font; const auto name = identity.postScriptName;
        if (!replacements.contains(name)) {
            catalog.load(); const auto source = catalog.faces.constFind(name);
            const bool known = source != catalog.faces.cend();
            if (fontKey(name) != key && (!known || fontKey(source->family) != key)) replacements[name] = std::nullopt;
            else {
                // A missing inactive identity has no guessed style. An explicit
                // replacement chooses the installed family's real regular face.
                const int weight = known ? source->weight : 400; const bool italic = known && source->italic;
                QFont font(target); font.setWeight(QFont::Weight(weight)); font.setItalic(italic);
                const auto raw = QRawFont::fromFont(font); const auto next = QString::fromLatin1(PrintPdf::fontPostScriptName(raw));
                const auto physical = CharacterStyles::physicalFontStyle(raw);
                if (!physical || next.isEmpty() || !raw.fontTable("fvar").isEmpty() || fontKey(raw.familyName()) != fontKey(target)
                    || physical->weight != weight || physical->italic != italic) {
                    error = QObject::tr("The replacement family does not supply the exact static font style needed by a named character style."); return false;
                }
                replacements[name] = CharacterStyles::FontFaceIdentity{next};
            }
        }
        const auto replacement = replacements.value(name);
        if (!replacement || replacement->postScriptName == name) return false;
        identity = *replacement; return true; // A new face has new source provenance.
    }
};
template <typename Visit>
void namedFontDefinitions(const Document &doc, Visit visit) {
    int profileIndex = 0, resourceIndex = 0;
    for (const auto &profile : doc.characterStyleResources.profiles) {
        ++profileIndex;
        if (profile.documentDefaults.font) visit(*profile.documentDefaults.font, QObject::tr("Character document defaults %1").arg(profileIndex));
    }
    for (const auto &resource : doc.characterStyleResources.resources) {
        ++resourceIndex;
        if (resource.properties.font) visit(*resource.properties.font, QObject::tr("Named character style %1 / %2").arg(resourceIndex).arg(resource.name));
    }
}
QStringList textFamilies(const TextData &t) {
    QStringList out;
    auto add = [&](const QString &family) {
        if (family.trimmed().isEmpty()) return;
        for (const QString &f : out) if (fontKey(f) == fontKey(family)) return;
        out << family.trimmed();
    };
    add(t.family);
    for (const TextRun &run : t.runs) if (run.props.contains(QStringLiteral("family"))) add(run.props.value(QStringLiteral("family")).toString());
    if (t.terminalProps && t.terminalProps->contains(QStringLiteral("family"))) add(t.terminalProps->value(QStringLiteral("family")).toString());
    return out;
}

bool replaceFamily(TextData &t, const QString &key, const QString &replacement, FontReplacement *named = nullptr) {
    bool changed = false;
    if (fontKey(t.family) == key && t.family != replacement) { t.family = replacement; changed = true; }
    const auto legacy = [&](QVariantMap &properties) {
        auto it = properties.find(QStringLiteral("family"));
        if (it != properties.end() && fontKey(it->toString()) == key && it->toString() != replacement) { *it = replacement; changed = true; }
    };
    for (auto &run : t.runs) legacy(run.props);
    if (t.terminalProps) legacy(*t.terminalProps);
    if (named && t.hasNamedCharacterStyles()) {
        for (auto &range : t.characterStyleBindings.entries()) if (range.binding.local) changed |= named->replace(*range.binding.local);
        if (t.characterStyleBindings.terminal() && t.characterStyleBindings.terminal()->local) changed |= named->replace(*t.characterStyleBindings.terminal()->local);
    }
    return changed;
}

void textNodes(const Node *root, QList<const Node *> &out) {
    ReadBudget::checkpoint();
    if (!root) return;
    if (root->type == NodeType::Text) out << root;
    for (const auto &c : root->children) textNodes(c.get(), out);
}
QList<const Node *> documentText(const Document &doc, const QString &symbol = {}, const QString &pattern = {}, const QString &clip = {}) {
    QList<const Node *> out; textNodes(doc.baseRoot(), out);
    for (auto it = doc.symbols.cbegin(); it != doc.symbols.cend(); ++it) if (it.key() != symbol) textNodes(it->content.get(), out);
    for (auto it = doc.patterns.cbegin(); it != doc.patterns.cend(); ++it) if (it.key() != pattern) textNodes(it->content.get(), out);
    for (auto it = doc.clips.cbegin(); it != doc.clips.cend(); ++it) if (it.key() != clip) textNodes(it->content.get(), out);
    if (doc.isolating() && (!symbol.isEmpty() || !pattern.isEmpty() || !clip.isEmpty())) textNodes(doc.root(), out);
    return out;
}

QString textLocation(const Node *n, const Document &doc) {
    const Node *root = n; while (root->parent) root = root->parent;
    QString where = QObject::tr("Artwork");
    if (doc.isolating() && root == doc.root()) where = QObject::tr("Current definition edit");
    for (auto it = doc.symbols.cbegin(); it != doc.symbols.cend(); ++it) if (it->content.get() == root) where = QObject::tr("Symbol %1").arg(it.key());
    for (auto it = doc.patterns.cbegin(); it != doc.patterns.cend(); ++it) if (it->content.get() == root) where = QObject::tr("Pattern %1").arg(it.key());
    for (auto it = doc.clips.cbegin(); it != doc.clips.cend(); ++it) if (it->content.get() == root) where = (it->isMask ? QObject::tr("Mask %1") : QObject::tr("Clip %1")).arg(it.key());
    return where + QStringLiteral(" / ") + n->displayName() + QStringLiteral(" [") + n->id + QLatin1Char(']');
}

quint16 fontU16(const QByteArray &bytes, int at) {
    return at >= 0 && at + 2 <= bytes.size() ? qFromBigEndian<quint16>(bytes.constData() + at) : 0;
}
qreal fontFixed(const QByteArray &bytes, int at) {
    return qFromBigEndian<qint32>(bytes.constData() + at) / 65536.;
}
struct FontAxis { qreal min, def, max; };
QMap<QString, FontAxis> physicalAxes(const QRawFont &raw) {
    QMap<QString, FontAxis> axes;
    const QByteArray bytes = raw.fontTable("fvar");
    if (bytes.size() < 16) return axes;
    const int offset = fontU16(bytes, 4), count = fontU16(bytes, 8), size = fontU16(bytes, 10);
    if (size < 20 || offset < 16) return axes;
    for (int i = 0; i < count && i < 64; ++i) {
        const int at = offset + i * size; if (at + 20 > bytes.size()) break;
        const FontAxis axis{fontFixed(bytes, at + 4), fontFixed(bytes, at + 8), fontFixed(bytes, at + 12)};
        if (axis.min <= axis.def && axis.def <= axis.max) axes.insert(QString::fromLatin1(bytes.mid(at, 4)), axis);
    }
    return axes;
}
QString settingsKey(const QMap<QString, qreal> &settings) {
    QJsonObject json; for (auto it = settings.cbegin(); it != settings.cend(); ++it) json.insert(it.key(), it.value());
    return QString::fromUtf8(QJsonDocument(json).toJson(QJsonDocument::Compact));
}
QString faceKey(const QFont &font, const TextData &text) {
    return fontKey(font.family()) + QLatin1Char('|') + QString::number(font.weight()) + QLatin1Char('|') + QString::number(font.italic()) + QLatin1Char('|') + settingsKey(text.axes);
}
QString faceName(const QRawFont &raw) { return raw.familyName() + QLatin1Char(' ') + raw.styleName(); }

struct FaceCheck {
    QRawFont raw;
    QVariantMap info;
    QSet<QString> objects, styles;
    int missing = 0, fallback = 0;
};
FaceCheck checkFace(const QFont &font, const TextData &text, const QStringList &installed, const QString &authored) {
    FaceCheck check; check.raw = QRawFont::fromFont(font);
    const auto resource=text.embeddedFonts.value(EmbeddedFont::key(authored,font.weight(),font.italic()));
    const bool embedded=resource && resource->family()==font.family();
    const bool generic = genericFamily(authored), missing = !embedded && installedFamily(authored, installed).isEmpty();
    const auto axes = physicalAxes(check.raw);
    const QByteArray os2 = check.raw.fontTable("OS/2"), head = check.raw.fontTable("head");
    // QFontInfo/QRawFont can echo a requested weight or synthesized italic.
    // Read the physical face's OpenType metrics to expose that substitution.
    const int weight = os2.size() >= 6 ? fontU16(os2, 4) : QFontDatabase::weight(check.raw.familyName(), check.raw.styleName());
    const bool italic = os2.size() >= 64 ? (fontU16(os2, 62) & 0x201) != 0
        : head.size() >= 46 ? (fontU16(head, 44) & 2) != 0 : QFontDatabase::italic(check.raw.familyName(), check.raw.styleName());
    QStringList messages, variations;
    const QString requested = QObject::tr("Weight %1 · %2").arg(font.weight()).arg(font.italic() ? QObject::tr("Italic") : QObject::tr("Upright"));
    if (missing) messages << QObject::tr("Family is not installed; using %1.").arg(faceName(check.raw));
    else if (!generic && fontKey(QFontInfo(font).family()) != fontKey(font.family()) && !QFontInfo(font).exactMatch())
        messages << QObject::tr("The system substitutes %1.").arg(check.raw.familyName());
    qreal resolvedWeight = weight;
    if (axes.contains(QStringLiteral("wght"))) {
        const auto axis = axes.value(QStringLiteral("wght"));
        const qreal wanted = text.axes.value(QStringLiteral("wght"), font.weight() == 400 ? axis.def : font.weight());
        resolvedWeight = std::clamp(wanted, axis.min, axis.max);
        if (wanted != resolvedWeight && !text.axes.contains(QStringLiteral("wght"))) messages << QObject::tr("Weight %1 is outside the face's %2–%3 range.").arg(wanted).arg(axis.min).arg(axis.max);
    } else if (weight > 0 && weight != font.weight()) messages << QObject::tr("Requested weight %1 uses physical weight %2.").arg(font.weight()).arg(weight);
    bool resolvedItalic = italic;
    if (axes.contains(QStringLiteral("ital")) && text.axes.contains(QStringLiteral("ital"))) resolvedItalic = text.axes.value(QStringLiteral("ital")) >= .5;
    const bool explicitSlope = (axes.contains(QStringLiteral("ital")) && text.axes.contains(QStringLiteral("ital")))
        || (axes.contains(QStringLiteral("slnt")) && text.axes.contains(QStringLiteral("slnt")));
    if (!explicitSlope && font.italic() != italic) messages << (font.italic() ? QObject::tr("Italic is synthesized from an upright face.") : QObject::tr("An italic face is used for upright text."));
    for (auto it = text.axes.cbegin(); it != text.axes.cend(); ++it) {
        variations << it.key() + QLatin1Char(' ') + QString::number(it.value());
        if (!axes.contains(it.key())) messages << QObject::tr("Axis %1 is unsupported and ignored.").arg(it.key());
        else { const auto axis = axes.value(it.key()); if (!std::isfinite(it.value()) || it.value() < axis.min || it.value() > axis.max)
            messages << QObject::tr("Axis %1: %2 is outside %3–%4 and is clamped.").arg(it.key()).arg(it.value()).arg(axis.min).arg(axis.max); }
    }
    if (!check.raw.isValid()) messages << QObject::tr("No usable font face could be resolved.");
    check.info = {{QStringLiteral("family"), authored}, {QStringLiteral("requested"), requested},
        {QStringLiteral("requestedWeight"), font.weight()}, {QStringLiteral("requestedItalic"), font.italic()},
        {QStringLiteral("axes"), variations.join(QStringLiteral(", "))}, {QStringLiteral("resolvedFamily"), embedded?authored:check.raw.familyName()},
        {QStringLiteral("resolvedStyle"), check.raw.styleName()}, {QStringLiteral("resolvedWeight"), resolvedWeight}, {QStringLiteral("resolvedItalic"), resolvedItalic},
        {QStringLiteral("missingFamily"), missing}, {QStringLiteral("problem"), !messages.isEmpty()}, {QStringLiteral("messages"), messages},
        {QStringLiteral("status"), missing ? QStringLiteral("missing-family") : !messages.isEmpty() ? QStringLiteral("substituted-face") : embedded ? QStringLiteral("embedded") : generic ? QStringLiteral("generic") : QStringLiteral("available")}};
    return check;
}

bool needsGlyph(char32_t c) {
    const auto category = QChar::category(c);
    return !QChar::isSpace(c) && category != QChar::Other_Control && category != QChar::Other_Format
        && !(c >= 0xfe00 && c <= 0xfe0f) && !(c >= 0xe0100 && c <= 0xe01ef);
}
struct Coverage { bool missing = false; QStringList fallback; };
Coverage checkCoverage(const QString &cluster, const QFont &font, const QRawFont &primary,
                       const QList<QTextLayout::FormatRange> &formats, int from, int length) {
    Coverage result;
    const auto points = cluster.mid(from, length).toUcs4();
    if (std::none_of(points.cbegin(), points.cend(), needsGlyph)) return result;
    // Shape a grapheme, not individual UTF-16 units: combining marks and
    // emoji sequences can share glyphs or use composition.
    QTextLayout layout(cluster, font); layout.setFormats(formats); layout.beginLayout();
    auto line = layout.createLine(); if (line.isValid()) line.setLineWidth(1e9); layout.endLayout();
    const auto runs = layout.glyphRuns(from, length, QTextLayout::RetrieveGlyphIndexes);
    if (runs.isEmpty()) result.missing = true;
    for (const QGlyphRun &run : runs) {
        const QRawFont raw = run.rawFont();
        for (quint32 glyph : run.glyphIndexes()) {
            if (!glyph) result.missing = true;
            // Ignore invisible joiner/selector/space glyphs supplied by a
            // fallback; they do not mean the visible letters changed font.
            else if (fontKey(raw.familyName()) != fontKey(primary.familyName()) && !raw.boundingRect(glyph).isEmpty()) {
                const QString name = faceName(raw); if (!result.fallback.contains(name)) result.fallback << name;
            }
        }
    }
    result.fallback.sort();
    return result;
}

struct FontChange { QString id; NodeProps before, after; };
struct FontPlan {
    QList<FontChange> changes;
    Document::TextStyleState after;
    int objects = 0, definitions = 0;
    QString error;
    int count() const { return objects + definitions; }
};
FontPlan replacementPlan(const Document &doc, const QString &key, const QString &target) {
    FontPlan result; result.after.characters = doc.characterStyleResources; result.after.presets = doc.textStyles;
    FontReplacement replacement{key, target};
    for (auto &profile : result.after.characters.profiles) result.definitions += replacement.replace(profile.documentDefaults);
    for (auto &resource : result.after.characters.resources) result.definitions += replacement.replace(resource.properties);
    if (!replacement.error.isEmpty()) { result.error = replacement.error; return result; }
    const auto resolver = CharacterStyles::Resolver::fromTable(result.after.characters, &result.error); if (!resolver) return result;
    std::unique_ptr<CharacterStyles::DrawingContext> drawing;
    const auto text = [&](TextData &value) {
        const auto before = value; replaceFamily(value, key, target, &replacement);
        if (!replacement.error.isEmpty()) { result.error = replacement.error; return false; }
        if (value.hasNamedCharacterStyles()) {
            value.characterStyleResolver = *resolver; value.characterStyleDefinitions = doc.defsXml; value.characterStyleColorProfile = doc.colorProfile;
            try { if (!drawing) drawing = std::make_unique<CharacterStyles::DrawingContext>(doc.defsXml, doc.colorProfile); }
            catch (const std::exception &e) { result.error = QString::fromUtf8(e.what()); return false; }
            if (!CharacterStyles::project(value, *drawing, &result.error)) return false;
        }
        return value != before;
    };
    QList<const Node *> nodes; textNodes(doc.baseRoot(), nodes);
    for (const auto *node : nodes) {
        auto after = node->props();
        if (text(after.text)) { result.changes.append({node->id, node->props(), after}); result.after.texts[node->id] = after.text; ++result.objects; }
        if (!result.error.isEmpty()) return result;
    }
    const auto definitions = [&](const auto &original, auto &next) {
        for (auto it = original.cbegin(); it != original.cend(); ++it) {
            auto copy = it->deepCopy(); QList<Node *> pending{copy.content.get()}; QSet<Node *> visited;
            while (!pending.isEmpty()) {
                auto *node = pending.takeLast(); if (!node || visited.contains(node)) continue;
                if (visited.size() >= 200000) { result.error = QObject::tr("The font replacement exceeds the document node limit."); return; }
                visited.insert(node); for (const auto &child : node->children) pending.append(child.get());
                if (node->type == NodeType::Text && text(node->text)) ++result.objects;
                if (!result.error.isEmpty()) return;
            }
            next[it.key()] = std::move(copy);
        }
    };
    definitions(doc.symbols, result.after.symbols); if (!result.error.isEmpty()) return result;
    definitions(doc.patterns, result.after.patterns); if (!result.error.isEmpty()) return result;
    definitions(doc.clips, result.after.clips); if (!result.error.isEmpty()) return result;
    for (auto &preset : result.after.presets) { if (text(preset.props)) ++result.objects; if (!result.error.isEmpty()) return result; }
    return result;
}
// The prospective registry, root stories, definition maps and presets publish
// together. Stored payloads are never reprojected or modified in place.
class ReplaceFontsCommand : public QUndoCommand {
    Document *doc;
    Document::TextStyleState before, after;
    std::shared_ptr<QString> failure;
    void apply(const Document::TextStyleState &state) {
        failure->clear(); if (!doc->setTextStyleState(state, failure.get())) setObsolete(true);
    }
public:
    ReplaceFontsCommand(Document *d, const FontPlan &plan, std::shared_ptr<QString> problem, const QString &label)
        : QUndoCommand(label), doc(d), after(plan.after), failure(std::move(problem)) {
        before.characters = d->characterStyleResources; before.symbols = d->symbols; before.patterns = d->patterns; before.clips = d->clips; before.presets = d->textStyles;
        for (const auto &change : plan.changes) before.texts[change.id] = change.before.text;
    }
    void undo() override { apply(before); }
    void redo() override { apply(after); }
};

QString sampleImage(const TextLayoutResult &layout, const TextData &text, const QRectF &box, const QColor &color) {
    QImage img(640, 280, QImage::Format_ARGB32_Premultiplied); img.fill(QColor(QStringLiteral("#f5f3ec")));
    QPainter p(&img); p.setRenderHint(QPainter::Antialiasing);
    const qreal scale = std::min(608 / std::max<qreal>(1, box.width()), 248 / std::max<qreal>(1, box.height()));
    p.translate(16, 16); p.scale(scale, scale); p.translate(-box.left(), -box.top());
    if (text.kind == TextData::Area) { QPen pen(QColor(QStringLiteral("#92aaa6"))); pen.setCosmetic(true); pen.setStyle(Qt::DashLine); p.setPen(pen); p.drawRect(text.box); }
    if (layout.pieces.isEmpty()) p.fillPath(layout.outline, color);
    else for (const TextPiece &piece : layout.pieces) p.fillPath(piece.path, piece.color.isValid() ? piece.color : color);
    p.end();
    QByteArray bytes; QBuffer buffer(&bytes); buffer.open(QIODevice::WriteOnly); img.save(&buffer, "PNG");
    return QStringLiteral("data:image/png;base64,") + QString::fromLatin1(bytes.toBase64());
}
}

QVariantList Backend::documentFonts(bool diagnostics) const {
    return DocumentFonts::families(*m_doc, diagnostics, m_editSymbol, m_editPattern, m_editClipRef);
}
QVariantMap Backend::documentFontDiagnostics(const QString &family) const {
    return DocumentFonts::diagnostics(*m_doc, family, m_editSymbol, m_editPattern, m_editClipRef);
}

QVariantList DocumentFonts::families(const Document &doc, bool detailed, const QString &symbol, const QString &pattern, const QString &clip) {
    struct Usage { QString family; int objects = 0, styles = 0, namedStyles = 0; bool embedded=false; };
    QMap<QString, Usage> usage;
    auto add = [&](const TextData &t, bool style) {
        for (const QString &f : textFamilies(t)) {
            auto &u = usage[fontKey(f)]; if (u.family.isEmpty()) u.family = f;
            for(auto it=t.embeddedFonts.cbegin();it!=t.embeddedFonts.cend();++it) {
                const auto identity=QJsonDocument::fromJson(it.key().toUtf8()).array();
                if(*it && !identity.isEmpty() && identity[0].toString()==fontKey(f))u.embedded=true;
            }
            if (style) ++u.styles; else ++u.objects;
        }
    };
    for (const Node *n : documentText(doc, symbol, pattern, clip)) add(n->text, false);
    for (const TextStyle &s : doc.textStyles) add(s.props, true);
    PhysicalFontCatalog inventory;
    namedFontDefinitions(doc, [&](const CharacterStyles::FontFaceIdentity &identity, const QString &) {
        const auto family = inventory.family(identity.postScriptName); auto &u = usage[fontKey(family)];
        if (u.family.isEmpty()) u.family = family; ++u.styles; ++u.namedStyles;
    });
    const QStringList installed = Backend::fontFamilies();
    const QVariantList faces = detailed ? DocumentFonts::diagnostics(doc, {}, symbol, pattern, clip).value(QStringLiteral("faces")).toList() : QVariantList();
    QVariantList out;
    for (const Usage &u : usage) {
        QVariantMap row{{QStringLiteral("family"), u.family},
        {QStringLiteral("missing"), !u.embedded && installedFamily(u.family, installed).isEmpty()}, {QStringLiteral("generic"), genericFamily(u.family)},
        {QStringLiteral("resolved"), u.embedded?u.family:QFontInfo(QFont(u.family)).family()}, {QStringLiteral("objects"), u.objects}, {QStringLiteral("styles"), u.styles}, {QStringLiteral("namedStyles"), u.namedStyles}};
        if (detailed) {
            int problems = 0, missing = 0, fallback = 0;
            for (const QVariant &value : faces) { const auto face = value.toMap(); if (fontKey(face.value(QStringLiteral("family")).toString()) != fontKey(u.family)) continue;
                problems += face.value(QStringLiteral("problem")).toBool(); missing += face.value(QStringLiteral("missingOccurrences")).toInt(); fallback += face.value(QStringLiteral("fallbackOccurrences")).toInt(); }
            row.insert(QStringLiteral("faceProblems"), problems); row.insert(QStringLiteral("missingOccurrences"), missing); row.insert(QStringLiteral("fallbackOccurrences"), fallback);
        }
        out << row;
    }
    std::stable_sort(out.begin(), out.end(), [](const QVariant &a, const QVariant &b) {
        auto rank = [](const QVariantMap &row) { return row.value(QStringLiteral("missing")).toBool() ? 3 : row.value(QStringLiteral("missingOccurrences")).toInt() ? 2 : row.value(QStringLiteral("faceProblems")).toInt() || row.value(QStringLiteral("fallbackOccurrences")).toInt() ? 1 : 0; };
        return rank(a.toMap()) > rank(b.toMap());
    });
    return out;
}

QVariantMap DocumentFonts::diagnostics(const Document &doc, const QString &family, const QString &symbol, const QString &pattern, const QString &clip) {
    const QString filter = fontKey(family);
    const QStringList installed = Backend::fontFamilies();
    QMap<QString, FaceCheck> faces;
    QHash<QString, Coverage> coverageCache;
    struct Issue { QVariantMap info; QSet<QString> locations; int occurrences = 0; };
    QMap<QString, Issue> issues;
    int missingOccurrences = 0, fallbackOccurrences = 0;
    auto face = [&](const TextData &t, const QVariantMap &props, const QString &location, bool style) {
        const QFont font = t.fontFor(props); const QString key = faceKey(font, t);
        const QString authored=props.value(QStringLiteral("family"),t.family).toString();
        if (!filter.isEmpty() && fontKey(authored) != filter) return QString();
        if (!faces.contains(key)) faces.insert(key, checkFace(font, t, installed,authored));
        if (style) faces[key].styles.insert(location); else faces[key].objects.insert(location);
        return key;
    };
    for (const Node *node : documentText(doc, symbol, pattern, clip)) {
        const TextData &t = node->text; const QString location = textLocation(node, doc);
        face(t, {}, location, false);
        for (const auto &run : t.runs) face(t, run.props, location, false);
        if (t.terminalProps) face(t, *t.terminalProps, location + QObject::tr(" / Insertion at end"), false);
        // A linked story belongs to its head, including the unplaced tail.
        if (!t.linkPrev.isEmpty()) continue;
        const QString displayed = TextLayout::displayText(t);
        // Case conversion may expand a character (ß → SS). Preserve the
        // source run's font when walking those displayed characters.
        QList<int> sourceIndices;
        if (displayed.size() != t.text.size()) for (int i = 0; i < t.text.size();) {
            const int length = t.text[i].isHighSurrogate() && i + 1 < t.text.size() && t.text[i + 1].isLowSurrogate() ? 2 : 1;
            TextData part = t; part.text = t.text.mid(i, length);
            const int count = TextLayout::displayText(part).size();
            for (int j = 0; j < count; ++j) sourceIndices << i;
            i += length;
        }
        auto propsAt = [&](int position) { return t.propsAt(sourceIndices.isEmpty() ? position : sourceIndices.value(position, position)); };
        QTextBoundaryFinder boundary(QTextBoundaryFinder::Grapheme, displayed);
        int start = 0, end;
        while ((end = boundary.toNextBoundary()) >= 0) {
            ReadBudget::checkpoint();
            const QString cluster = displayed.mid(start, end - start);
            QList<QTextLayout::FormatRange> formats;
            for (int pos = start; pos < end;) {
                const QFont font = t.fontFor(propsAt(pos));
                int next = pos + (displayed[pos].isHighSurrogate() && pos + 1 < end && displayed[pos + 1].isLowSurrogate() ? 2 : 1);
                while (next < end && t.fontFor(propsAt(next)) == font) next += displayed[next].isHighSurrogate() && next + 1 < end && displayed[next + 1].isLowSurrogate() ? 2 : 1;
                QTextLayout::FormatRange range; range.start = pos - start; range.length = next - pos; range.format.setFont(font); formats << range; pos = next;
            }
            QString contextKey;
            for (const auto &range : formats) contextKey += QStringLiteral("|%1:%2:").arg(range.start).arg(range.length)
                + range.format.font().key() + faceKey(range.format.font(), t);
            for (auto it = t.features.cbegin(); it != t.features.cend(); ++it) contextKey += QLatin1Char('|') + it.key() + QString::number(it.value());
            contextKey += QLatin1Char('|') + cluster;
            for (const auto &range : formats) {
                const QFont font = range.format.font(); const QString key = face(t, propsAt(start + range.start), location, false);
                if (key.isEmpty()) continue;
                const QString fragment = cluster.mid(range.start, range.length);
                const QString cacheKey = contextKey + QStringLiteral("|%1:%2").arg(range.start).arg(range.length);
                if (!coverageCache.contains(cacheKey)) {
                    if (coverageCache.size() >= 4096) coverageCache.clear();
                    coverageCache.insert(cacheKey, checkCoverage(cluster, font, faces[key].raw, formats, range.start, range.length));
                }
                const Coverage coverage = coverageCache.value(cacheKey);
                if (coverage.missing || !coverage.fallback.isEmpty()) {
                    const QString kind = coverage.missing ? QStringLiteral("missing") : QStringLiteral("fallback");
                    const QString issueKey = kind + QLatin1Char('|') + key + QLatin1Char('|') + fragment;
                    auto &issue = issues[issueKey]; ++issue.occurrences;
                    issue.locations.insert(location);
                    QStringList codes; for (char32_t cp : fragment.toUcs4()) codes << QStringLiteral("U+%1").arg(uint(cp), 4, 16, QLatin1Char('0')).toUpper();
                    issue.info = {{QStringLiteral("kind"), kind}, {QStringLiteral("family"), faces[key].info.value(QStringLiteral("family"))},
                        {QStringLiteral("requested"), faces[key].info.value(QStringLiteral("requested"))}, {QStringLiteral("text"), fragment},
                        {QStringLiteral("codepoints"), codes.join(QLatin1Char(' '))}, {QStringLiteral("fallbackFonts"), coverage.fallback}};
                    if (coverage.missing) { ++missingOccurrences; ++faces[key].missing; }
                    else { ++fallbackOccurrences; ++faces[key].fallback; }
                }
            }
            start = end;
        }
    }
    for (const TextStyle &style : doc.textStyles) {
        const QString location = QObject::tr("Saved style / %1").arg(style.name);
        face(style.props, {}, location, true);
        for (const auto &run : style.props.runs) face(style.props, run.props, location, true);
    }
    PhysicalFontCatalog inventory;
    namedFontDefinitions(doc, [&](const CharacterStyles::FontFaceIdentity &identity, const QString &location) {
        TextData sample; sample.family = inventory.family(identity.postScriptName);
        const auto found = inventory.faces.constFind(identity.postScriptName);
        if (found != inventory.faces.cend()) { sample.weight = found->weight; sample.italic = found->italic; }
        face(sample, {}, location, true); // Inventory availability, without invented glyph use.
    });
    QVariantList faceRows, glyphRows; int faceProblems = 0;
    for (const auto &f : faces) {
        QVariantMap info = f.info;
        QStringList locations = f.objects.values() + f.styles.values(); locations.sort();
        info.insert(QStringLiteral("locations"), locations.mid(0, 12)); info.insert(QStringLiteral("locationCount"), locations.size());
        info.insert(QStringLiteral("objects"), f.objects.size()); info.insert(QStringLiteral("styles"), f.styles.size());
        info.insert(QStringLiteral("missingOccurrences"), f.missing); info.insert(QStringLiteral("fallbackOccurrences"), f.fallback);
        faceRows << info; if (info.value(QStringLiteral("problem")).toBool()) ++faceProblems;
    }
    std::stable_sort(faceRows.begin(), faceRows.end(), [](const QVariant &a, const QVariant &b) { return a.toMap().value(QStringLiteral("problem")).toBool() > b.toMap().value(QStringLiteral("problem")).toBool(); });
    // Missing glyphs first; limit detail rows, never the actual scan/counts.
    for (const QString &kind : {QStringLiteral("missing"), QStringLiteral("fallback")}) for (const auto &issue : issues) {
        if (issue.info.value(QStringLiteral("kind")) != kind || glyphRows.size() >= 200) continue;
        QVariantMap info = issue.info; QStringList locations = issue.locations.values(); locations.sort();
        info.insert(QStringLiteral("locations"), locations.mid(0, 12)); info.insert(QStringLiteral("locationCount"), locations.size());
        info.insert(QStringLiteral("occurrences"), issue.occurrences); glyphRows << info;
    }
    return {{QStringLiteral("family"), family}, {QStringLiteral("faces"), faceRows}, {QStringLiteral("glyphs"), glyphRows},
        {QStringLiteral("faceProblems"), faceProblems}, {QStringLiteral("missingOccurrences"), missingOccurrences},
        {QStringLiteral("fallbackOccurrences"), fallbackOccurrences}, {QStringLiteral("glyphIssueCount"), issues.size()},
        {QStringLiteral("truncated"), issues.size() > glyphRows.size()}};
}

QVariantMap Backend::fontReplacementPreview(const QString &family, const QString &replacement) const {
    const QString key = fontKey(family), target = installedFamily(replacement, fontFamilies());
    QVariantMap out;
    for (const QVariant &row : documentFonts()) if (fontKey(row.toMap().value(QStringLiteral("family")).toString()) == key) { out = row.toMap(); break; }
    if (out.isEmpty()) return out;
    const bool valid = !target.isEmpty() && fontKey(target) != key && !m_doc->isolating();
    out.insert(QStringLiteral("canReplace"), valid);
    out.insert(QStringLiteral("replacement"), target);
    if (!valid) return out;
    const auto plan = replacementPlan(*m_doc, key, target);
    if (!plan.error.isEmpty() || !plan.count()) { out["canReplace"] = false; out["error"] = plan.error; return out; }
    TextData before, after; QString label; QColor color(QStringLiteral("#24494b")); QPainterPath path;
    for (const auto &change : plan.changes) {
        if (change.before.text.text.isEmpty() || !change.before.text.linkPrev.isEmpty()) continue;
        const auto *node = m_doc->find(change.id); if (!node) continue;
        before = change.before.text; after = change.after.text; label = node->displayName();
        if (node->style.fill.kind == Paint::Color) color = node->style.fill.color;
        if (before.kind == TextData::OnPath) path = node->textPathGeometry();
        break;
    }
    const auto definitions = [&](const auto &original, const auto &next) {
        if (!label.isEmpty()) return;
        for (auto it = original.cbegin(); it != original.cend(); ++it) {
            const auto incoming = next.constFind(it.key()); if (incoming == next.cend()) continue;
            QList<QPair<const Node *, const Node *>> pending{{it->content.get(), incoming->content.get()}};
            while (!pending.isEmpty()) {
                const auto pair = pending.takeLast(); const auto *a = pair.first; const auto *b = pair.second;
                if (!a || !b || a->children.size() != b->children.size()) continue;
                if (a->type == NodeType::Text && !a->text.text.isEmpty() && a->text.linkPrev.isEmpty() && a->text != b->text) {
                    before = a->text; after = b->text; label = a->displayName();
                    if (a->style.fill.kind == Paint::Color) color = a->style.fill.color;
                    if (before.kind == TextData::OnPath) path = a->textPathGeometry();
                    return;
                }
                for (size_t i = 0; i < a->children.size(); ++i) pending.append(QPair<const Node *, const Node *>{a->children[i].get(), b->children[i].get()});
            }
        }
    };
    definitions(m_doc->symbols, plan.after.symbols); definitions(m_doc->patterns, plan.after.patterns); definitions(m_doc->clips, plan.after.clips);
    if (label.isEmpty()) {
        for (const TextStyle &s : m_doc->textStyles) { TextData probe = s.props; if (replaceFamily(probe, key, target)) { before = s.props; label = tr("Style: %1").arg(s.name); break; } }
        before.text = tr("The quick brown fox jumps over the lazy dog. 0123456789");
        before.kind = TextData::Point; before.pos = {}; before.runs.clear(); before.family = family;
        if (label.isEmpty()) label = tr("Family sample");
        before.terminalProps.reset(); before.paragraphStyleBindings.clear(); before.characterStyleBindings = {};
        PhysicalFontCatalog inventory; before.family = inventory.family(family);
        const auto sourceFace = inventory.faces.constFind(family);
        if (sourceFace != inventory.faces.cend()) { before.weight = sourceFace->weight; before.italic = sourceFace->italic; }
        after = before; replaceFamily(after, fontKey(before.family), target);
    }
    // Named definition-only replacements use a family sample; root stories use the complete projected plan above.
    const auto a = TextLayout::layout(before, path.isEmpty() ? nullptr : &path), b = TextLayout::layout(after, path.isEmpty() ? nullptr : &path);
    const QRectF bounds = a.bounds.united(b.bounds);
    out.insert(QStringLiteral("before"), sampleImage(a, before, bounds, color));
    out.insert(QStringLiteral("after"), sampleImage(b, after, bounds, color));
    out.insert(QStringLiteral("sample"), label);
    out.insert(QStringLiteral("beforeOverflow"), a.overflow); out.insert(QStringLiteral("afterOverflow"), b.overflow);
    out.insert(QStringLiteral("threaded"), !before.linkNext.isEmpty());
    return out;
}

int Backend::replaceDocumentFont(const QString &family, const QString &replacement) {
    if (m_doc->isolating()) { setStatus(tr("Finish editing the symbol, pattern or mask before replacing document fonts.")); return 0; }
    const QString key = fontKey(family), target = installedFamily(replacement, fontFamilies());
    if (key.isEmpty() || target.isEmpty() || fontKey(target) == key) return 0;
    const auto plan = replacementPlan(*m_doc, key, target);
    if (!plan.error.isEmpty()) { setStatus(plan.error); return 0; }
    if (!plan.count()) return 0;
    const QString label = tr("Replace Font: %1 → %2").arg(family.trimmed(), target); auto failure = std::make_shared<QString>();
    m_doc->undoStack()->push(new ReplaceFontsCommand(m_doc, plan, failure, label));
    if (!failure->isEmpty()) { setStatus(*failure); return 0; }
    if (plan.definitions) setStatus(tr("Replaced %1 with %2 in %3 text object(s) and saved style(s), plus %4 named style font reference(s).").arg(family.trimmed(), target).arg(plan.objects).arg(plan.definitions));
    else setStatus(tr("Replaced %1 with %2 in %3 text object(s) and saved style(s).").arg(family.trimmed(), target).arg(plan.objects));
    return plan.count();
}
