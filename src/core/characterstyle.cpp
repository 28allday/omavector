#include "characterstyle.h"
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>

namespace CharacterStyles {
namespace {
bool fail(QString *error, const QString &message) { if (error) *error = message; return false; }
bool validId(const QString &id) {
    static const QRegularExpression pattern(QStringLiteral("^[A-Za-z_][A-Za-z0-9_.:-]{0,255}\\z"));
    return pattern.match(id).hasMatch();
}
bool validName(const QString &name, bool empty = false) {
    if ((!empty && name.isEmpty()) || name.size() > 1024 || !name.isValidUtf16()) return false;
    return std::none_of(name.cbegin(), name.cend(), [](QChar c) { return c.unicode() < 32; });
}
bool keys(const QJsonObject &object, const QStringList &allowed) {
    for (auto it = object.begin(); it != object.end(); ++it) if (!allowed.contains(it.key())) return false;
    return true;
}
QString baselineName(NativeBaseline baseline) {
    switch (baseline) {
    case NativeBaseline::PointRgb: return QStringLiteral("point-rgb");
    case NativeBaseline::PointCmyk: return QStringLiteral("point-cmyk");
    case NativeBaseline::PointGrayStroke: return QStringLiteral("point-gray-stroke");
    case NativeBaseline::PointTenthRgb: return QStringLiteral("point-tenth-rgb");
    case NativeBaseline::PointTenthCmyk: return QStringLiteral("point-tenth-cmyk");
    }
    return {};
}
std::optional<NativeBaseline> readBaseline(const QJsonValue &value) {
    if (!value.isString()) return {};
    for (const auto candidate : {NativeBaseline::PointRgb, NativeBaseline::PointCmyk, NativeBaseline::PointGrayStroke,
                                 NativeBaseline::PointTenthRgb, NativeBaseline::PointTenthCmyk})
        if (value.toString() == baselineName(candidate)) return candidate;
    return {};
}
bool validProfileBaseline(const Profile &profile) {
    if (baselineName(profile.nativeBaseline).isEmpty()) return false;
    if (!profile.normalNativeBaseline) return profile.nativeBaseline != NativeBaseline::PointGrayStroke;
    return (profile.nativeBaseline == NativeBaseline::PointRgb && *profile.normalNativeBaseline == NativeBaseline::PointTenthRgb)
        || (profile.nativeBaseline == NativeBaseline::PointCmyk && *profile.normalNativeBaseline == NativeBaseline::PointTenthCmyk)
        || (profile.nativeBaseline == NativeBaseline::PointGrayStroke && *profile.normalNativeBaseline == NativeBaseline::PointRgb);
}
using Resolutions = QMap<QString, Resolved>;
bool resolutions(const Table &table, Resolutions *out, QString *error) {
    if (table.isEmpty()) {
        if (!table.primaryProfileId.isEmpty()) return fail(error, QStringLiteral("Empty character resource table has a primary profile"));
        out->clear(); return true;
    }
    if (table.profiles.isEmpty() || table.resources.isEmpty() || table.profiles.size() > 256 || table.resources.size() > 4096)
        return fail(error, QStringLiteral("Invalid character resource table size"));
    QMap<QString, const Profile *> profiles;
    QMap<QString, const Resource *> resources;
    QSet<QString> names;
    for (const auto &p : table.profiles) {
        if (!validId(p.id) || !validId(p.normalResourceId) || profiles.contains(p.id) || !validProfileBaseline(p) || !Properties::fromMap(p.documentDefaults.toMap()))
            return fail(error, QStringLiteral("Invalid character source profile"));
        profiles.insert(p.id, &p);
    }
    if (!profiles.contains(table.primaryProfileId)) return fail(error, QStringLiteral("Missing primary character source profile"));
    for (const auto &r : table.resources) {
        if (!validId(r.id) || !profiles.contains(r.profileId) || resources.contains(r.id) || !validName(r.name)
            || !validName(r.sourceName, true) || names.contains(r.name) || !Properties::fromMap(r.properties.toMap()))
            return fail(error, QStringLiteral("Invalid or duplicate character resource"));
        if (r.nativeUuid) {
            static const QRegularExpression uuid(QStringLiteral("^[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}\\z"));
            if (!uuid.match(*r.nativeUuid).hasMatch()) return fail(error, QStringLiteral("Invalid character resource provenance"));
        }
        resources.insert(r.id, &r); names.insert(r.name);
    }
    for (const auto &p : table.profiles)
        if (!resources.contains(p.normalResourceId) || resources[p.normalResourceId]->profileId != p.id)
            return fail(error, QStringLiteral("Missing character profile Normal resource"));
    for (const auto &r : table.resources)
        if (r.parentId && (!validId(*r.parentId) || !resources.contains(*r.parentId) || resources[*r.parentId]->profileId != r.profileId))
            return fail(error, QStringLiteral("Invalid character parent resource"));
    Resolutions result;
    QMap<QString, int> heights;
    QSet<QString> visiting;
    std::function<bool(const QString &, int)> visit = [&](const QString &id, int depth) {
        if (depth > 64 || visiting.contains(id)) return fail(error, QStringLiteral("Cyclic or excessive character style inheritance"));
        if (result.contains(id)) return true;
        const auto &r = *resources[id]; const auto &p = *profiles[r.profileId];
        Resolved base = apply({}, p.documentDefaults);
        int height = 0;
        visiting.insert(id);
        if (r.parentId && !(*r.parentId == id && p.normalResourceId == id)) {
            if (!visit(*r.parentId, depth + 1)) return false;
            base = result[*r.parentId];
            height = heights[*r.parentId] + 1;
        }
        if (height > 64) return fail(error, QStringLiteral("Excessive character style inheritance"));
        visiting.remove(id); heights.insert(id, height); result.insert(id, apply(base, r.properties)); return true;
    };
    for (const auto &r : table.resources) if (!visit(r.id, 0)) return false;
    *out = std::move(result); return true;
}
QJsonObject resourceJson(const Resource &r) {
    QJsonObject object{{"id", r.id}, {"profileId", r.profileId}, {"name", r.name}, {"sourceName", r.sourceName},
        {"properties", QJsonObject::fromVariantMap(r.properties.toMap())}};
    if (r.parentId) object.insert("parentId", *r.parentId);
    if (r.nativeUuid) object.insert("nativeUuid", *r.nativeUuid);
    return object;
}
QString originalName(const Resource &r) { return r.sourceName.isEmpty() ? r.name : r.sourceName; }
QByteArray identity(const Table &table, const QString &id) {
    auto selected = subset(table, {id});
    // A resource's ancestry/defaults are its definition. The independent
    // primary profile of a destination document is not part of that graph.
    const auto *resource = find(table, id);
    if (!resource) return {};
    selected.profiles.removeIf([&](const auto &p) { return p.id != resource->profileId; });
    selected.resources.removeIf([&](const auto &r) { return r.profileId != resource->profileId; });
    std::sort(selected.profiles.begin(), selected.profiles.end(), [](const auto &a, const auto &b) { return a.id < b.id; });
    std::sort(selected.resources.begin(), selected.resources.end(), [](const auto &a, const auto &b) { return a.id < b.id; });
    // Primary selection and unrelated inventory order are not a definition.
    selected.primaryProfileId = selected.profiles.isEmpty() ? QString() : selected.profiles.first().id;
    auto object = toJson(selected); QJsonArray definitions;
    for (const auto &r : selected.resources) {
        auto definition = resourceJson(r);
        // A previous paste may have assigned a display alias; that does not
        // make an otherwise identical retained identity a new definition.
        definition.insert("name", originalName(r)); definition.remove("sourceName"); definition.remove("nativeUuid");
        definitions.append(definition);
    }
    object.insert("resources", definitions);
    return QCryptographicHash::hash(QJsonDocument(object).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256);
}
QString forkId(const QString &base, const QByteArray &definition, int variant = 0) {
    const auto hash = QCryptographicHash::hash(definition, QCryptographicHash::Sha256).toHex().left(32);
    return base.left(190) + QStringLiteral("-import-") + QString::fromLatin1(hash)
        + (variant ? QStringLiteral("-%1").arg(variant) : QString());
}
}

namespace {
bool number(const QVariant &value, qreal *out) {
    const int type = value.metaType().id();
    if (type != QMetaType::Int && type != QMetaType::UInt && type != QMetaType::LongLong
        && type != QMetaType::ULongLong && type != QMetaType::Double && type != QMetaType::Float) return false;
    const double n = value.toDouble(); if (!std::isfinite(n)) return false; *out = n; return true;
}
bool mapKeys(const QVariantMap &map, const QStringList &allowed) {
    for (auto it = map.cbegin(); it != map.cend(); ++it) if (!allowed.contains(it.key())) return false;
    return true;
}
bool fontValid(const FontFaceIdentity &font) {
    static const QRegularExpression pattern(QStringLiteral("^[A-Za-z0-9_.-]{1,127}\\z"));
    if (!pattern.match(font.postScriptName).hasMatch()) return false;
    if (font.nativeDescriptor) {
        const auto &descriptor = *font.nativeDescriptor;
        if ((descriptor.format != NativeFontDescriptor::Format::Cff && descriptor.format != NativeFontDescriptor::Format::TrueType)
            || descriptor.version.size() > 4096 || !descriptor.version.isValidUtf16() || descriptor.version.contains(QChar(0))) return false;
    }
    return true;
}
bool colorValid(const ProcessSolid &color) {
    const int channels = int(color.model);
    if (channels != 1 && channels != 3 && channels != 4) return false;
    const QString device = channels == 1 ? QStringLiteral("DeviceGray") : channels == 3 ? QStringLiteral("DeviceRGB") : QStringLiteral("DeviceCMYK");
    static const QRegularExpression profile(QStringLiteral("^pdfcs-[0-9a-f]{64}\\z"));
    if (color.colorSpace != device && !profile.match(color.colorSpace).hasMatch()) return false;
    if (color.components.size() != channels || color.renderingIntent < 0 || color.renderingIntent > 3) return false;
    for (qreal value : color.components) if (!std::isfinite(value) || value < 0 || value > 1) return false;
    return true;
}
bool featuresValid(const QMap<QString, bool> &features) {
    static const QStringList tags{"liga", "dlig", "hlig", "clig", "frac", "ordn", "swsh", "cswh", "titl", "calt", "salt", "ornm"};
    for (auto it = features.cbegin(); it != features.cend(); ++it) if (!tags.contains(it.key())) return false;
    for (const auto &pair : {QPair<QString, QString>{"dlig", "hlig"}, {"swsh", "cswh"}})
        if (features.contains(pair.first) != features.contains(pair.second)
            || (features.contains(pair.first) && features.value(pair.first) != features.value(pair.second))) return false;
    return true;
}
QVariantMap colorMap(const ProcessSolid &color) {
    const QString model = color.model == ProcessSolid::Model::Gray ? QStringLiteral("gray")
        : color.model == ProcessSolid::Model::Rgb ? QStringLiteral("rgb")
        : color.model == ProcessSolid::Model::Cmyk ? QStringLiteral("cmyk") : QStringLiteral("invalid");
    QVariantList values; for (qreal n : color.components) values.append(n);
    return {{"model", model}, {"colorSpace", color.colorSpace}, {"components", values},
        {"renderingIntent", color.renderingIntent}, {"blackPointCompensation", color.blackPointCompensation}};
}
std::optional<ProcessSolid> readColor(const QVariant &value) {
    if (value.metaType().id() != QMetaType::QVariantMap) return {};
    const auto map = value.toMap();
    if (map.size() != 5 || !mapKeys(map, {"model", "colorSpace", "components", "renderingIntent", "blackPointCompensation"})
        || map.value("model").metaType().id() != QMetaType::QString
        || map.value("colorSpace").metaType().id() != QMetaType::QString
        || map.value("components").metaType().id() != QMetaType::QVariantList
        || map.value("blackPointCompensation").metaType().id() != QMetaType::Bool) return {};
    ProcessSolid color;
    const QString kind = map.value("model").toString();
    if (kind == "gray") color.model = ProcessSolid::Model::Gray;
    else if (kind == "rgb") color.model = ProcessSolid::Model::Rgb;
    else if (kind == "cmyk") color.model = ProcessSolid::Model::Cmyk;
    else return {};
    color.colorSpace = map.value("colorSpace").toString();
    qreal intent; if (!number(map.value("renderingIntent"), &intent) || intent != std::floor(intent) || intent < 0 || intent > 3) return {};
    color.renderingIntent = int(intent); color.blackPointCompensation = map.value("blackPointCompensation").toBool();
    for (const auto &sample : map.value("components").toList()) { qreal n; if (!number(sample, &n)) return {}; color.components.append(n); }
    if (!colorValid(color)) return {}; return color;
}
}
QVariantMap Properties::toMap() const {
    QVariantMap map;
    if (font) {
        QVariantMap identity{{"postScriptName", font->postScriptName}};
        if (font->nativeDescriptor) {
            const auto &descriptor = *font->nativeDescriptor;
            const QString format = descriptor.format == NativeFontDescriptor::Format::Cff ? QStringLiteral("cff")
                : descriptor.format == NativeFontDescriptor::Format::TrueType ? QStringLiteral("truetype") : QStringLiteral("invalid");
            identity.insert("nativeDescriptor", QVariantMap{{"format", format}, {"version", descriptor.version}});
        }
        map.insert("font", identity);
    }
#define FIELD(name) if (name) map.insert(QStringLiteral(#name), *name)
    FIELD(size); FIELD(leading); FIELD(characterScaleX); FIELD(characterScaleY);
    FIELD(trackingThousandthsEm); FIELD(trackingPoints); FIELD(baselineShift); FIELD(autoLeading); FIELD(underline); FIELD(strikeThrough);
#undef FIELD
    if (!features.isEmpty()) { QVariantMap values; for (auto it = features.cbegin(); it != features.cend(); ++it) values.insert(it.key(), it.value()); map.insert("features", values); }
    if (fill) map.insert("fill", colorMap(*fill));
    return map;
}
std::optional<Properties> Properties::fromMap(const QVariantMap &map) {
    if (!mapKeys(map, {"font", "size", "leading", "characterScaleX", "characterScaleY", "trackingThousandthsEm", "trackingPoints", "baselineShift", "autoLeading", "underline", "strikeThrough", "features", "fill"})) return {};
    Properties p;
    if (map.contains("font")) {
        const auto value = map.value("font"); if (value.metaType().id() != QMetaType::QVariantMap) return {};
        const auto f = value.toMap();
        if (!mapKeys(f, {"postScriptName", "nativeDescriptor"}) || !f.contains("postScriptName") || f.value("postScriptName").metaType().id() != QMetaType::QString) return {};
        p.font = FontFaceIdentity{f.value("postScriptName").toString()};
        if (f.contains("nativeDescriptor")) {
            const auto descriptor = f.value("nativeDescriptor"); if (descriptor.metaType().id() != QMetaType::QVariantMap) return {};
            const auto fields = descriptor.toMap();
            if (fields.size() != 2 || !mapKeys(fields, {"format", "version"})
                || fields.value("format").metaType().id() != QMetaType::QString || fields.value("version").metaType().id() != QMetaType::QString) return {};
            NativeFontDescriptor parsed; const auto format = fields.value("format").toString();
            if (format == QLatin1String("cff")) parsed.format = NativeFontDescriptor::Format::Cff;
            else if (format == QLatin1String("truetype")) parsed.format = NativeFontDescriptor::Format::TrueType;
            else return {};
            parsed.version = fields.value("version").toString(); p.font->nativeDescriptor = parsed;
        }
        if (!fontValid(*p.font)) return {};
    }
#define FIELD(name) if (map.contains(#name)) { qreal n; if (!number(map.value(#name), &n)) return {}; p.name = n; }
    FIELD(size); FIELD(leading); FIELD(characterScaleX); FIELD(characterScaleY); FIELD(trackingThousandthsEm); FIELD(trackingPoints); FIELD(baselineShift);
#undef FIELD
    if (p.size && (*p.size <= 0 || *p.size > 100000)) return {};
    if (p.leading && (*p.leading < 0 || *p.leading > 100000)) return {};
    if (p.trackingPoints && (p.trackingThousandthsEm || std::abs(*p.trackingPoints) > 100000)) return {};
    for (const auto &scale : {p.characterScaleX, p.characterScaleY}) if (scale && (*scale <= 0 || *scale > 10000)) return {};
#define FIELD(name) if (map.contains(#name)) { const auto value = map.value(#name); if (value.metaType().id() != QMetaType::Bool) return {}; p.name = value.toBool(); }
    FIELD(autoLeading); FIELD(underline); FIELD(strikeThrough);
#undef FIELD
    if (map.contains("features")) {
        const auto value = map.value("features"); if (value.metaType().id() != QMetaType::QVariantMap) return {};
        const auto entries = value.toMap();
        for (auto it = entries.cbegin(); it != entries.cend(); ++it) { if (it.value().metaType().id() != QMetaType::Bool) return {}; p.features.insert(it.key(), it.value().toBool()); }
        if (!featuresValid(p.features)) return {};
    }
    if (map.contains("fill")) { p.fill = readColor(map.value("fill")); if (!p.fill) return {}; }
    return p;
}
Resolved apply(Resolved value, const Properties &p) {
#define FIELD(name) if (p.name) value.name = *p.name
    FIELD(font); FIELD(fill); FIELD(size); FIELD(leading); FIELD(characterScaleX); FIELD(characterScaleY);
    FIELD(baselineShift); FIELD(autoLeading); FIELD(underline); FIELD(strikeThrough);
#undef FIELD
    if (p.trackingThousandthsEm) { value.trackingThousandthsEm = *p.trackingThousandthsEm; value.fixedTrackingPoints.reset(); }
    if (p.trackingPoints) { value.fixedTrackingPoints = p.trackingPoints; value.trackingThousandthsEm = 0; }
    for (auto it = p.features.cbegin(); it != p.features.cend(); ++it) value.features.insert(it.key(), it.value());
    return value;
}
Properties complete(const Resolved &r) {
    Properties p;
#define FIELD(name) p.name = r.name
    FIELD(font); FIELD(fill); FIELD(size); FIELD(leading); FIELD(characterScaleX); FIELD(characterScaleY);
    FIELD(baselineShift); FIELD(autoLeading); FIELD(underline); FIELD(strikeThrough);
#undef FIELD
    if (r.fixedTrackingPoints) p.trackingPoints = r.fixedTrackingPoints;
    else p.trackingThousandthsEm = r.trackingThousandthsEm;
    p.features = r.features; return p;
}
QString problem(const Properties &p) {
    return Properties::fromMap(p.toMap()) ? QString() : QStringLiteral("Invalid typed character properties");
}
QString problem(const Resolved &r) {
    if (!fontValid(r.font) || !colorValid(r.fill) || r.size <= 0 || !std::isfinite(r.trackingPoints()) || (!r.autoLeading && r.leading <= 0))
        return QStringLiteral("Incomplete or invalid resolved character identity, size or paint");
    if (r.features.size() != 12) return QStringLiteral("Incomplete resolved Boolean character features");
    return problem(complete(r));
}
const Resource *find(const Table &table, const QString &id) {
    for (const auto &r : table.resources) if (r.id == id) return &r;
    return nullptr;
}
const Profile *profile(const Table &table, const QString &id) {
    for (const auto &p : table.profiles) if (p.id == id) return &p;
    return nullptr;
}
QString problem(const Table &table) {
    Resolutions resolved; QString error; resolutions(table, &resolved, &error); return error;
}
std::optional<Resolved> resolve(const Table &table, const QString &id, QString *error) {
    Resolutions resolved;
    if (!resolutions(table, &resolved, error)) return std::nullopt;
    if (!resolved.contains(id)) { fail(error, QStringLiteral("Unknown character resource")); return std::nullopt; }
    const QString why = problem(resolved[id]);
    if (!why.isEmpty()) { fail(error, why); return std::nullopt; }
    return resolved[id];
}
QJsonObject toJson(const Table &table) {
    QJsonArray profiles, resources;
    for (const auto &p : table.profiles) {
        QJsonObject object{{"id", p.id}, {"normalResourceId", p.normalResourceId}, {"documentDefaults", QJsonObject::fromVariantMap(p.documentDefaults.toMap())}};
        if (p.nativeBaseline != NativeBaseline::PointRgb) object.insert("nativeBaseline", baselineName(p.nativeBaseline));
        if (p.normalNativeBaseline) object.insert("normalNativeBaseline", baselineName(*p.normalNativeBaseline));
        profiles.append(object);
    }
    for (const auto &r : table.resources) resources.append(resourceJson(r));
    return {{"version", 1}, {"primaryProfileId", table.primaryProfileId}, {"profiles", profiles}, {"resources", resources}};
}
std::optional<Table> fromJson(const QJsonObject &json, QString *error) {
    auto invalid = [&]() -> std::optional<Table> { fail(error, QStringLiteral("Invalid character resource metadata")); return std::nullopt; };
    if (!keys(json, {"version", "primaryProfileId", "profiles", "resources"}) || json.value("version") != 1
        || !json.value("primaryProfileId").isString() || !json.value("profiles").isArray() || !json.value("resources").isArray()) return invalid();
    Table table; table.primaryProfileId = json.value("primaryProfileId").toString();
    if (json.value("profiles").toArray().size() > 256 || json.value("resources").toArray().size() > 4096) return invalid();
    for (const auto &value : json.value("profiles").toArray()) {
        if (!value.isObject()) return invalid();
        const auto p = value.toObject();
        if (!keys(p, {"id", "normalResourceId", "documentDefaults", "nativeBaseline", "normalNativeBaseline"}) || !p.value("id").isString()
            || !p.value("normalResourceId").isString() || !p.value("documentDefaults").isObject()) return invalid();
        const auto props = Properties::fromMap(p.value("documentDefaults").toObject().toVariantMap()); if (!props) return invalid();
        Profile parsed{p.value("id").toString(), *props, p.value("normalResourceId").toString()};
        if (p.contains("nativeBaseline")) { const auto baseline = readBaseline(p.value("nativeBaseline")); if (!baseline) return invalid(); parsed.nativeBaseline = *baseline; }
        if (p.contains("normalNativeBaseline")) { const auto baseline = readBaseline(p.value("normalNativeBaseline")); if (!baseline) return invalid(); parsed.normalNativeBaseline = *baseline; }
        table.profiles.append(parsed);
    }
    for (const auto &value : json.value("resources").toArray()) {
        if (!value.isObject()) return invalid();
        const auto r = value.toObject();
        if (!keys(r, {"id", "profileId", "name", "sourceName", "properties", "parentId", "nativeUuid"})
            || !r.value("id").isString() || !r.value("profileId").isString() || !r.value("name").isString()
            || !r.value("sourceName").isString() || !r.value("properties").isObject()) return invalid();
        const auto props = Properties::fromMap(r.value("properties").toObject().toVariantMap()); if (!props) return invalid();
        Resource resource{r.value("id").toString(), r.value("profileId").toString(), r.value("name").toString(), r.value("sourceName").toString(), {}, *props, {}};
        for (const auto &key : {QStringLiteral("parentId"), QStringLiteral("nativeUuid")}) if (r.contains(key)) {
            if (!r.value(key).isString()) return invalid();
            (key == QLatin1String("parentId") ? resource.parentId : resource.nativeUuid) = r.value(key).toString();
        }
        table.resources.append(resource);
    }
    Resolutions resolved; if (!resolutions(table, &resolved, error)) return std::nullopt;
    return table;
}
Table subset(const Table &table, const QSet<QString> &resourceIds) {
    QSet<QString> ids, profiles; QList<QString> pending = resourceIds.values();
    // The primary default profile is needed when the fragment becomes its
    // own document. Other unused named resources do not travel on clipboard.
    if (const auto *p = profile(table, table.primaryProfileId)) pending.append(p->normalResourceId);
    for (qsizetype i = 0; i < pending.size(); ++i) {
        const auto id = pending[i]; if (ids.contains(id)) continue;
        const auto *r = find(table, id); if (!r) continue;
        ids.insert(id); profiles.insert(r->profileId);
        if (r->parentId) pending.append(*r->parentId);
        if (const auto *p = profile(table, r->profileId)) pending.append(p->normalResourceId);
    }
    Table result; result.primaryProfileId = profiles.contains(table.primaryProfileId) ? table.primaryProfileId : QString();
    for (const auto &p : table.profiles) if (profiles.contains(p.id)) result.profiles.append(p);
    for (const auto &r : table.resources) if (ids.contains(r.id)) result.resources.append(r);
    if (result.primaryProfileId.isEmpty() && !result.profiles.isEmpty()) result.primaryProfileId = result.profiles.first().id;
    return result;
}
std::optional<Merge> merge(const Table &destination, const Table &incoming, QString *error) {
    Resolutions ignored;
    if (!resolutions(destination, &ignored, error) || !resolutions(incoming, &ignored, error)) return std::nullopt;
    Merge result{destination, {}};
    QSet<QString> profileIds, resourceIds, names;
    for (const auto &p : destination.profiles) profileIds.insert(p.id);
    for (const auto &r : destination.resources) { resourceIds.insert(r.id); names.insert(r.name); }
    QMap<QString, QByteArray> incomingIdentities, destinationIdentities;
    const auto sourceIdentity = [&](const QString &id) {
        if (!incomingIdentities.contains(id)) incomingIdentities.insert(id, identity(incoming, id));
        return incomingIdentities[id];
    };
    const auto existingIdentity = [&](const QString &id) {
        if (!destinationIdentities.contains(id)) destinationIdentities.insert(id, identity(result.table, id));
        return destinationIdentities[id];
    };
    QMap<QString, QString> profileMap;
    for (const auto &p : incoming.profiles) {
        const auto *existing = profile(result.table, p.id);
        bool forkProfile = existing && !(existing->documentDefaults == p.documentDefaults
            && existing->normalResourceId == p.normalResourceId && existingIdentity(p.normalResourceId) == sourceIdentity(p.normalResourceId));
        const QByteArray profileDefinition = QJsonDocument(QJsonObject{{"defaults", QJsonObject::fromVariantMap(p.documentDefaults.toMap())},
            {"normal", QString::fromLatin1(sourceIdentity(p.normalResourceId).toHex())}}).toJson(QJsonDocument::Compact);
        QString mappedProfile; QMap<QString, QString> mappings; QSet<QString> reserved;
        bool selected = false;
        const int profileCandidates = int(destination.profiles.size() + incoming.profiles.size()) + 2;
        for (int variant = 0; variant < profileCandidates; ++variant) {
            mappedProfile = forkProfile ? forkId(p.id, profileDefinition, variant) : p.id;
            const auto *candidateProfile = profile(result.table, mappedProfile);
            if ((candidateProfile && (candidateProfile->documentDefaults != p.documentDefaults
                    || candidateProfile->nativeBaseline != p.nativeBaseline || candidateProfile->normalNativeBaseline != p.normalNativeBaseline))
                || (!candidateProfile && profileIds.contains(mappedProfile))) {
                if (!forkProfile) { forkProfile = true; variant = -1; }
                continue;
            }
            mappings.clear(); reserved = resourceIds;
            bool allocationFailed = false;
            std::function<QString(const QString &)> mapResource = [&](const QString &id) -> QString {
                if (mappings.contains(id)) return mappings[id];
                const auto &r = *find(incoming, id);
                const bool self = r.parentId && *r.parentId == id;
                const std::optional<QString> parent = r.parentId && !self ? std::optional<QString>(mapResource(*r.parentId)) : std::nullopt;
                if (parent && parent->isEmpty()) { allocationFailed = true; return {}; }
                const bool reuseOriginal = !forkProfile && find(result.table, id) && existingIdentity(id) == sourceIdentity(id);
                const bool originalFree = !forkProfile && !reserved.contains(id);
                const bool useOriginal = reuseOriginal || originalFree;
                const QByteArray definition = sourceIdentity(id) + mappedProfile.toUtf8();
                const int candidates = int(destination.resources.size() + incoming.resources.size()) + 2;
                for (int counter = 0; counter < candidates; ++counter) {
                    const QString candidate = useOriginal && counter == 0 ? id : forkId(id, definition, useOriginal ? counter - 1 : counter);
                    const auto *current = find(result.table, candidate);
                    const std::optional<QString> expectedParent = self ? std::optional<QString>(candidate) : parent;
                    if (current) {
                        if (current->profileId != mappedProfile || current->properties != r.properties || current->parentId != expectedParent || originalName(*current) != originalName(r)) continue;
                    } else if (reserved.contains(candidate)) continue;
                    reserved.insert(candidate); mappings.insert(id, candidate); return candidate;
                }
                allocationFailed = true; return {};
            };
            for (const auto &r : incoming.resources) if (r.profileId == p.id) mapResource(r.id);
            if (allocationFailed) { fail(error, QStringLiteral("Cannot allocate imported character resource identities")); return std::nullopt; }
            if (candidateProfile && candidateProfile->normalResourceId != mappings[p.normalResourceId]) {
                if (!forkProfile) { forkProfile = true; variant = -1; }
                continue;
            }
            selected = true; break;
        }
        if (!selected) { fail(error, QStringLiteral("Cannot allocate imported character source profile")); return std::nullopt; }
        profileMap.insert(p.id, mappedProfile); profileIds.insert(mappedProfile); resourceIds = reserved;
        if (!profile(result.table, mappedProfile)) { auto imported = p; imported.id = mappedProfile; imported.normalResourceId = mappings[p.normalResourceId]; result.table.profiles.append(imported); }
        for (auto r : incoming.resources) if (r.profileId == p.id) {
            const QString mapped = mappings[r.id]; result.resourceIds.insert(r.id, mapped);
            if (find(result.table, mapped)) continue;
            r.id = mapped; r.profileId = mappedProfile;
            if (r.parentId) r.parentId = mappings[*r.parentId];
            const QString originalName = r.name; int suffix = 1;
            while (names.contains(r.name)) {
                const QString ending = suffix == 1 ? QStringLiteral(" (imported)") : QStringLiteral(" (imported %1)").arg(suffix);
                QString stem = originalName.left(1024 - ending.size());
                if (!stem.isEmpty() && stem.back().isHighSurrogate()) stem.chop(1);
                r.name = stem + ending; ++suffix;
            }
            if (r.name != originalName && r.sourceName.isEmpty()) r.sourceName = originalName;
            names.insert(r.name); result.table.resources.append(r);
        }
    }
    if (result.table.primaryProfileId.isEmpty() && !incoming.primaryProfileId.isEmpty()) result.table.primaryProfileId = profileMap[incoming.primaryProfileId];
    if (!resolutions(result.table, &ignored, error)) return std::nullopt;
    return result;
}
namespace {
bool boundary(const QString &text, int at) {
    return at >= 0 && at <= text.size() && !(at > 0 && at < text.size()
        && text[at - 1].isHighSurrogate() && text[at].isLowSurrogate());
}
bool bindingsValid(const QString &text, const Bindings &bindings, QString *error) {
    if (!text.isValidUtf16() || text.size() > std::numeric_limits<int>::max() || bindings.entries().size() > 100000)
        return fail(error, QStringLiteral("Invalid character binding string or size"));
    const auto valid = [&](const Binding &b) { return validId(b.resourceId) && (!b.local || problem(*b.local).isEmpty()); };
    int end = 0;
    for (const auto &range : bindings.entries()) {
        if (range.start < end || !boundary(text, range.start) || range.length <= 0 || range.length > text.size() - range.start
            || !boundary(text, range.start + range.length) || !valid(range.binding))
            return fail(error, QStringLiteral("Invalid character binding range, properties or identity"));
        end = range.start + range.length;
    }
    if (bindings.terminal() && !valid(*bindings.terminal())) return fail(error, QStringLiteral("Invalid terminal character association"));
    return true;
}
QJsonObject bindingJson(const Binding &b) {
    QJsonObject object{{"resourceId", b.resourceId}};
    if (b.local) object.insert("local", QJsonObject::fromVariantMap(b.local->toMap()));
    return object;
}
bool readBinding(const QJsonObject &object, Binding *out, bool range, QString *error) {
    if (!keys(object, range ? QStringList{"resourceId", "local", "start", "length"} : QStringList{"resourceId", "local"})
        || !object.value("resourceId").isString() || !validId(object.value("resourceId").toString()))
        return fail(error, QStringLiteral("Invalid character association identity"));
    Binding b; b.resourceId = object.value("resourceId").toString();
    if (object.contains("local")) {
        if (!object.value("local").isObject()) return fail(error, QStringLiteral("Invalid local character properties"));
        b.local = Properties::fromMap(object.value("local").toObject().toVariantMap());
        if (!b.local) return fail(error, QStringLiteral("Invalid local character properties"));
    }
    *out = std::move(b); return true;
}
}
bool bind(const QString &text, Bindings &bindings, const Table &table, QString *error) {
    const auto resolver = Resolver::fromTable(table, error);
    return resolver && resolver->bind(text, bindings, error);
}
std::optional<Resolver> Resolver::fromTable(const Table &table, QString *error) {
    Resolver result;
    if (!resolutions(table, &result.m_values, error)) return {};
    return result;
}
bool Resolver::bind(const QString &text, Bindings &bindings, QString *error) const {
    if (!bindingsValid(text, bindings, error)) return false;
    auto changed = bindings;
    const auto one = [&](Binding &binding) {
        if (!m_values.contains(binding.resourceId)) return fail(error, QStringLiteral("Missing character resource"));
        binding.inherited = m_values.value(binding.resourceId); const QString why = problem(binding.effective());
        return why.isEmpty() || fail(error, why);
    };
    for (auto &range : changed.entries()) if (!one(range.binding)) return false;
    if (changed.terminal() && !one(*changed.terminal())) return false;
    bindings = std::move(changed); return true;
}
bool remap(Bindings &bindings, const QMap<QString, QString> &ids, QString *error) {
    auto changed = bindings;
    const auto one = [&](Binding &binding) {
        if (!ids.contains(binding.resourceId) || !validId(ids.value(binding.resourceId)))
            return fail(error, QStringLiteral("Missing imported character resource mapping"));
        binding.resourceId = ids.value(binding.resourceId); return true;
    };
    for (auto &range : changed.entries()) if (!one(range.binding)) return false;
    if (changed.terminal() && !one(*changed.terminal())) return false;
    bindings = std::move(changed); return true;
}
QJsonObject bindingData(const Bindings &bindings) {
    QJsonArray entries;
    for (const auto &range : bindings.entries()) {
        auto value = bindingJson(range.binding); value.insert("start", range.start); value.insert("length", range.length); entries.append(value);
    }
    QJsonObject object{{"version", 1}, {"entries", entries}};
    if (bindings.terminal()) object.insert("terminal", bindingJson(*bindings.terminal()));
    return object;
}
bool readBindingData(const QString &text, Bindings &bindings, const QJsonObject &object, QString *error) {
    if (!keys(object, {"version", "entries", "terminal"}) || object.value("version") != 1 || !object.value("entries").isArray()
        || object.value("entries").toArray().size() > 100000) return fail(error, QStringLiteral("Invalid character binding metadata"));
    Bindings next;
    for (const auto &value : object.value("entries").toArray()) {
        if (!value.isObject()) return fail(error, QStringLiteral("Invalid character binding entry"));
        const auto entry = value.toObject(); const auto start = entry.value("start"), length = entry.value("length");
        if (!start.isDouble() || !length.isDouble() || !std::isfinite(start.toDouble()) || !std::isfinite(length.toDouble())
            || start.toDouble() != start.toInt(-1) || length.toDouble() != length.toInt(-1))
            return fail(error, QStringLiteral("Invalid character range number"));
        RangeBinding range; range.start = start.toInt(); range.length = length.toInt();
        if (!readBinding(entry, &range.binding, true, error)) return false; next.entries().append(range);
    }
    if (object.contains("terminal")) {
        if (!object.value("terminal").isObject()) return fail(error, QStringLiteral("Invalid terminal character metadata"));
        Binding terminal; if (!readBinding(object.value("terminal").toObject(), &terminal, false, error)) return false;
        next.terminal() = terminal;
    }
    if (!bindingsValid(text, next, error)) return false;
    bindings = std::move(next); return true;
}
QSet<QString> referenced(const Bindings &bindings) {
    QSet<QString> ids; for (const auto &range : bindings.entries()) ids.insert(range.binding.resourceId);
    if (bindings.terminal()) ids.insert(bindings.terminal()->resourceId); return ids;
}
const Binding *bindingAtUtf16(const QString &text, const Bindings &bindings, int index) {
    // Lookup covers both UTF-16 units of a supplementary character. Only
    // stored range/edit boundaries must reject a surrogate-pair split.
    if (index < 0 || index > text.size()) return nullptr;
    if (index == text.size()) return bindings.terminal() ? &*bindings.terminal() : nullptr;
    const auto it = std::upper_bound(bindings.entries().cbegin(), bindings.entries().cend(), index,
        [](int at, const RangeBinding &range) { return at < range.start; });
    if (it == bindings.entries().cbegin()) return nullptr;
    const auto &range = *std::prev(it);
    return index - range.start < range.length ? &range.binding : nullptr;
}

namespace {
bool rangeValid(const QString &text, int start, int length, QString *error) {
    return (start >= 0 && length >= 0 && start <= text.size() && length <= text.size() - start
        && boundary(text, start) && boundary(text, start + length))
        || fail(error, QStringLiteral("Invalid character identity edit range"));
}
void coalesce(QList<RangeBinding> &ranges) {
    std::sort(ranges.begin(), ranges.end(), [](const auto &a, const auto &b) { return a.start < b.start; });
    QList<RangeBinding> joined;
    for (const auto &range : ranges) {
        if (!joined.isEmpty() && joined.last().start + joined.last().length == range.start
            && joined.last().binding.sameAssociation(range.binding)) joined.last().length += range.length;
        else joined.append(range);
    }
    ranges = std::move(joined);
}
template <typename Transform>
bool transformRange(const QString &text, Bindings &bindings, int start, int length,
                    Transform transform, QString *error) {
    if (!bindingsValid(text, bindings, error) || !rangeValid(text, start, length, error)) return false;
    if (!length) return true;
    Bindings next = bindings; next.entries().clear(); const int end = start + length;
    for (const auto &range : bindings.entries()) {
        const int rangeEnd = range.start + range.length;
        if (rangeEnd <= start || range.start >= end) { next.entries().append(range); continue; }
        if (range.start < start) next.entries().append({range.start, start - range.start, range.binding});
        auto middle = range; middle.start = std::max(start, range.start); middle.length = std::min(end, rangeEnd) - middle.start;
        if (!transform(middle.binding)) return false;
        next.entries().append(std::move(middle));
        if (rangeEnd > end) next.entries().append({end, rangeEnd - end, range.binding});
    }
    coalesce(next.entries());
    if (!bindingsValid(text, next, error)) return false;
    bindings = std::move(next); return true;
}
}
bool setRange(const QString &text, Bindings &bindings, int start, int length,
              const std::optional<Binding> &association, QString *error) {
    if (!bindingsValid(text, bindings, error) || !rangeValid(text, start, length, error)) return false;
    if (association && (!validId(association->resourceId) || (association->local && !problem(*association->local).isEmpty())))
        return fail(error, QStringLiteral("Invalid replacement character association"));
    if (!length) return true;
    Bindings next = bindings; next.entries().clear(); const int end = start + length;
    for (const auto &range : bindings.entries()) {
        const int rangeEnd = range.start + range.length;
        if (rangeEnd <= start || range.start >= end) next.entries().append(range);
        else {
            if (range.start < start) next.entries().append({range.start, start - range.start, range.binding});
            if (rangeEnd > end) next.entries().append({end, rangeEnd - end, range.binding});
        }
    }
    if (association) next.entries().append({start, length, *association});
    coalesce(next.entries());
    if (!bindingsValid(text, next, error)) return false;
    bindings = std::move(next); return true;
}
bool applyLocal(const QString &text, Bindings &bindings, int start, int length,
                const Properties &properties, QString *error) {
    if (!problem(properties).isEmpty()) return fail(error, problem(properties));
    return transformRange(text, bindings, start, length, [&](Binding &binding) { return applyLocal(binding, properties, error); }, error);
}
bool transformLocal(const QString &text, Bindings &bindings, int start, int length,
                    const std::function<bool(Binding &)> &transform, QString *error) {
    return transformRange(text, bindings, start, length, transform, error);
}
bool applyLocal(Binding &binding, const Properties &properties, QString *error) {
        if (!validId(binding.resourceId) || !problem(properties).isEmpty()) return fail(error, QStringLiteral("Invalid character local properties"));
        auto values = binding.local ? binding.local->toMap() : QVariantMap{};
        const auto changes = properties.toMap();
        for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
            if (it.key() == QLatin1String("features")) {
                auto tags = values.value(it.key()).toMap(); const auto incoming = it.value().toMap();
                for (auto tag = incoming.cbegin(); tag != incoming.cend(); ++tag) tags.insert(tag.key(), tag.value());
                values.insert(it.key(), tags);
            } else values.insert(it.key(), it.value());
        }
        if (properties.trackingPoints) values.remove(QStringLiteral("trackingThousandthsEm"));
        if (properties.trackingThousandthsEm) values.remove(QStringLiteral("trackingPoints"));
        const auto merged = Properties::fromMap(values);
        if (!merged) return fail(error, QStringLiteral("Invalid merged character local properties"));
        binding.local = *merged; return true;
}
bool clearLocal(const QString &text, Bindings &bindings, int start, int length, QString *error) {
    return transformRange(text, bindings, start, length, [](Binding &binding) { binding.local.reset(); return true; }, error);
}
std::optional<Binding> insertionBinding(const QString &text, const Bindings &bindings, int start, int removed) {
    if (start < 0 || removed < 0 || start > text.size() || removed > text.size() - start) return {};
    int origin = start;
    if (start == text.size()) origin = bindings.terminal() ? start : start - 1;
    else if (!removed && start && text[start - 1] != QLatin1Char('\n')) origin = start - 1;
    if (const auto *source = bindingAtUtf16(text, bindings, origin)) return *source;
    return {};
}
bool edit(const QString &text, Bindings &bindings, int start, int removed,
          const QString &inserted, const std::optional<Insertion> &explicitInsertion, QString *error) {
    if (!bindingsValid(text, bindings, error) || !rangeValid(text, start, removed, error)
        || !inserted.isValidUtf16() || inserted.size() > std::numeric_limits<int>::max() - (text.size() - removed))
        return fail(error, QStringLiteral("Invalid character identity text edit"));
    std::optional<Binding> insertion;
    if (explicitInsertion) insertion = explicitInsertion->association;
    else insertion = insertionBinding(text, bindings, start, removed);
    if (insertion && (!validId(insertion->resourceId) || (insertion->local && !problem(*insertion->local).isEmpty())))
        return fail(error, QStringLiteral("Invalid character identity insertion"));
    if (!removed && inserted.isEmpty()) return true;
    const int end = start + removed, added = int(inserted.size()), delta = added - removed;
    QString nextText = text; nextText.replace(start, removed, inserted);
    Bindings next = bindings; next.entries().clear();
    for (const auto &range : bindings.entries()) {
        const int rangeEnd = range.start + range.length;
        const int beforeEnd = std::min(start, rangeEnd), afterStart = std::max(end, range.start);
        if (range.start < beforeEnd) next.entries().append({range.start, beforeEnd - range.start, range.binding});
        if (afterStart < rangeEnd) next.entries().append({afterStart + delta, rangeEnd - afterStart, range.binding});
    }
    if (insertion && added) next.entries().append({start, added, *insertion});
    if (explicitInsertion && end == text.size()) next.terminal() = insertion;
    else if (nextText.isEmpty() && !next.terminal()) next.terminal() = insertion;
    coalesce(next.entries());
    if (!bindingsValid(nextText, next, error)) return false;
    bindings = std::move(next); return true;
}

} // namespace CharacterStyles
