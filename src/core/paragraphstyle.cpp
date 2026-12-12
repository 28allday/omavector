#include "paragraphstyle.h"
#include "document.h"
#include "node.h"
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <algorithm>
#include <cmath>
#include <functional>

namespace ParagraphStyles {
namespace {
bool fail(QString *error, const QString &message) { if (error) *error = message; return false; }
bool validId(const QString &id) {
    static const QRegularExpression pattern(QStringLiteral("^[A-Za-z_][A-Za-z0-9_.:-]{0,255}$"));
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
using Resolutions = QMap<QString, Resolved>;
bool resolutions(const Table &table, Resolutions *out, QString *error) {
    if (table.isEmpty()) {
        if (!table.primaryProfileId.isEmpty()) return fail(error, QStringLiteral("Empty paragraph resource table has a primary profile"));
        out->clear(); return true;
    }
    if (table.profiles.isEmpty() || table.resources.isEmpty() || table.profiles.size() > 256 || table.resources.size() > 4096)
        return fail(error, QStringLiteral("Invalid paragraph resource table size"));
    QMap<QString, const Profile *> profiles;
    QMap<QString, const Resource *> resources;
    QSet<QString> names;
    for (const auto &p : table.profiles) {
        if (!validId(p.id) || !validId(p.normalResourceId) || profiles.contains(p.id) || !Properties::fromMap(p.documentDefaults.toMap())
            || (p.nativeBaseline != NativeBaseline::PointText && p.nativeBaseline != NativeBaseline::EmptyArtwork
                && p.nativeBaseline != NativeBaseline::PointTextTenth && p.nativeBaseline != NativeBaseline::EmptyArtworkLegacy
                && p.nativeBaseline != NativeBaseline::LegacyArtwork && p.nativeBaseline != NativeBaseline::LegacyText && p.nativeBaseline != NativeBaseline::LegacyEffectText && p.nativeBaseline != NativeBaseline::PointTextLegacy)
            || (p.normalNativeBaseline && (p.nativeBaseline != NativeBaseline::PointText
                || *p.normalNativeBaseline != NativeBaseline::PointTextTenth)))
            return fail(error, QStringLiteral("Invalid paragraph source profile"));
        profiles.insert(p.id, &p);
    }
    if (!profiles.contains(table.primaryProfileId)) return fail(error, QStringLiteral("Missing primary paragraph source profile"));
    for (const auto &r : table.resources) {
        if (!validId(r.id) || !profiles.contains(r.profileId) || resources.contains(r.id) || !validName(r.name)
            || !validName(r.sourceName, true) || names.contains(r.name) || !Properties::fromMap(r.properties.toMap()))
            return fail(error, QStringLiteral("Invalid or duplicate paragraph resource"));
        if (r.nativeUuid) {
            static const QRegularExpression uuid(QStringLiteral("^[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}$"));
            if (!uuid.match(*r.nativeUuid).hasMatch()) return fail(error, QStringLiteral("Invalid paragraph resource provenance"));
        }
        resources.insert(r.id, &r); names.insert(r.name);
    }
    for (const auto &p : table.profiles)
        if (!resources.contains(p.normalResourceId) || resources[p.normalResourceId]->profileId != p.id)
            return fail(error, QStringLiteral("Missing paragraph profile Normal resource"));
    for (const auto &r : table.resources) {
        if (r.parentId && (!validId(*r.parentId) || !resources.contains(*r.parentId) || resources[*r.parentId]->profileId != r.profileId))
            return fail(error, QStringLiteral("Invalid paragraph parent resource"));
        const auto &p = *profiles[r.profileId];
        if (inactiveArtworkBaseline(p.nativeBaseline) && (r.id != p.normalResourceId || r.parentId))
            return fail(error, QStringLiteral("Empty-artwork paragraph profile must contain only its parentless Normal resource"));
    }
    Resolutions result;
    QMap<QString, int> heights;
    QSet<QString> visiting;
    std::function<bool(const QString &, int)> visit = [&](const QString &id, int depth) {
        if (depth > 64 || visiting.contains(id)) return fail(error, QStringLiteral("Cyclic or excessive paragraph style inheritance"));
        if (result.contains(id)) return true;
        const auto &r = *resources[id]; const auto &p = *profiles[r.profileId];
        Resolved base = apply({}, p.documentDefaults);
        base.nativeBaseline = p.nativeBaseline;
        int height = 0;
        visiting.insert(id);
        if (r.parentId && !(*r.parentId == id && p.normalResourceId == id)) {
            if (!visit(*r.parentId, depth + 1)) return false;
            base = result[*r.parentId];
            height = heights[*r.parentId] + 1;
        }
        // A Normal definition can carry the closed override independently
        // of document defaults. Descendants inherit it through their actual
        // parent chain; unrelated parentless resources keep document defaults.
        if (r.id == p.normalResourceId) base.nativeBaseline = normalBaseline(p);
        if (height > 64) return fail(error, QStringLiteral("Excessive paragraph style inheritance"));
        visiting.remove(id); heights.insert(id, height); result.insert(id, apply(base, r.properties)); return true;
    };
    for (const auto &r : table.resources) if (!visit(r.id, 0)) return false;
    *out = std::move(result); return true;
}
bool bindResolved(TextData &text, const Resolutions &resolved, QString *error) {
    if (text.paragraphStyleBindings.size() > 100000) return fail(error, QStringLiteral("Too many paragraph style bindings"));
    const auto starts = text.segmentStarts();
    auto bindings = text.paragraphStyleBindings;
    for (auto it = bindings.begin(); it != bindings.end(); ++it) {
        if (!std::binary_search(starts.cbegin(), starts.cend(), it.key()) || !resolved.contains(it->resourceId)
            || (it->local && !Properties::fromMap(it->local->toMap())))
            return fail(error, QStringLiteral("Invalid paragraph style binding range or resource"));
        const auto &inherited = resolved[it->resourceId];
        if (inherited.nativeBaseline != NativeBaseline::PointText && inherited.nativeBaseline != NativeBaseline::PointTextTenth
            && inherited.nativeBaseline != NativeBaseline::LegacyText && inherited.nativeBaseline != NativeBaseline::LegacyEffectText && inherited.nativeBaseline != NativeBaseline::PointTextLegacy)
            return fail(error, QStringLiteral("Inactive native paragraph baseline cannot be bound to text"));
        if (inherited.nativeBaseline == NativeBaseline::PointTextLegacy && text.kind != TextData::Point)
            return fail(error, QStringLiteral("Older point paragraph baseline cannot be bound to area or path text"));
        it->inherited = inherited;
    }
    text.paragraphStyleBindings = std::move(bindings);
    // The association carries its true locals. Flattened importer/old SVG
    // layout values must not become a second set of direct overrides.
    for (auto it = text.paragraphStyleBindings.cbegin(); it != text.paragraphStyleBindings.cend(); ++it)
        text.paragraphStyles.remove(it.key());
    return true;
}
QJsonObject profileJson(const Profile &p) {
    QJsonObject object{{"id", p.id}, {"normalResourceId", p.normalResourceId},
        {"documentDefaults", QJsonObject::fromVariantMap(p.documentDefaults.toMap())}};
    if (p.nativeBaseline != NativeBaseline::PointText)
        object.insert("nativeBaseline", p.nativeBaseline == NativeBaseline::EmptyArtwork ? QStringLiteral("empty-artwork-v1")
            : p.nativeBaseline == NativeBaseline::PointTextTenth ? QStringLiteral("point-text-tenth-v1")
            : p.nativeBaseline == NativeBaseline::EmptyArtworkLegacy ? QStringLiteral("empty-artwork-legacy-v1")
            : p.nativeBaseline == NativeBaseline::LegacyEffectText ? QStringLiteral("legacy-effect-text-v1")
            : p.nativeBaseline == NativeBaseline::PointTextLegacy ? QStringLiteral("point-text-legacy-v1")
            : p.nativeBaseline == NativeBaseline::LegacyText ? QStringLiteral("legacy-text-v1")
            : p.nativeBaseline == NativeBaseline::LegacyArtwork ? QStringLiteral("legacy-artwork-v1") : QStringLiteral("invalid"));
    if (p.normalNativeBaseline)
        object.insert("normalNativeBaseline", *p.normalNativeBaseline == NativeBaseline::PointTextTenth
            ? QStringLiteral("point-text-tenth-v1") : QStringLiteral("invalid"));
    return object;
}
QJsonObject resourceJson(const Resource &r) {
    QJsonObject object{{"id", r.id}, {"profileId", r.profileId}, {"name", r.name}, {"sourceName", r.sourceName},
        {"properties", QJsonObject::fromVariantMap(r.properties.toMap())}};
    if (r.parentId) object.insert("parentId", *r.parentId);
    if (r.nativeUuid) object.insert("nativeUuid", *r.nativeUuid);
    return object;
}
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
        definition.remove("name"); definition.remove("sourceName"); definition.remove("nativeUuid");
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

QVariantMap Properties::toMap() const {
    auto map = layout.toMap();
    if (hyphenate) map.insert(QStringLiteral("hyphenate"), *hyphenate);
    if (configuration) map.insert(QStringLiteral("configuration"), int(*configuration));
    return map;
}
std::optional<Properties> Properties::fromMap(const QVariantMap &map) {
    auto layoutMap = map; Properties result;
    if (layoutMap.contains("hyphenate")) {
        const auto value = layoutMap.take("hyphenate");
        if (value.metaType().id() != QMetaType::Bool) return std::nullopt;
        result.hyphenate = value.toBool();
    }
    if (layoutMap.contains("configuration")) {
        const auto value = layoutMap.take("configuration");
        if ((value.metaType().id() != QMetaType::Int && value.metaType().id() != QMetaType::LongLong
            && value.metaType().id() != QMetaType::Double) || value.toDouble() != 1) return std::nullopt;
        result.configuration = Configuration::Standard;
    }
    const auto layout = TextParagraphOverride::fromMap(layoutMap);
    if (!layout) return std::nullopt;
    result.layout = *layout; return result;
}
Resolved apply(Resolved base, const Properties &properties) {
    const auto &s = properties.layout;
#define FIELD(field) if (s.field) base.layout.field = *s.field
    FIELD(align); FIELD(indentLeft); FIELD(indentRight); FIELD(indentFirst);
    FIELD(spaceBefore); FIELD(spaceAfter); FIELD(autoLeadingPercent); FIELD(leadingType);
#undef FIELD
    if (properties.hyphenate) base.hyphenate = *properties.hyphenate;
    if (properties.configuration) base.configuration = *properties.configuration;
    return base;
}
Properties complete(const Resolved &resolved) {
    Properties p; const auto &s = resolved.layout;
#define FIELD(field) p.layout.field = s.field
    FIELD(align); FIELD(indentLeft); FIELD(indentRight); FIELD(indentFirst);
    FIELD(spaceBefore); FIELD(spaceAfter); FIELD(autoLeadingPercent); FIELD(leadingType);
#undef FIELD
    p.hyphenate = resolved.hyphenate; p.configuration = resolved.configuration; return p;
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
    if (!resolved.contains(id)) { fail(error, QStringLiteral("Unknown paragraph resource")); return std::nullopt; }
    return resolved[id];
}
bool bind(TextData &text, const Table &table, QString *error) {
    const auto resolver = Resolver::fromTable(table, error);
    return resolver && resolver->bind(text, error);
}
std::optional<Resolver> Resolver::fromTable(const Table &table, QString *error) {
    Resolver result;
    if (!resolutions(table, &result.m_values, error)) return {};
    return result;
}
bool Resolver::bind(TextData &text, QString *error) const {
    return bindResolved(text, m_values, error);
}
bool bindDocument(Document &document, QString *error) {
    return document.bindTextStyles(error);
}
QJsonObject toJson(const Table &table) {
    QJsonArray profiles, resources;
    for (const auto &p : table.profiles) profiles.append(profileJson(p));
    for (const auto &r : table.resources) resources.append(resourceJson(r));
    return {{"version", 1}, {"primaryProfileId", table.primaryProfileId}, {"profiles", profiles}, {"resources", resources}};
}
std::optional<Table> fromJson(const QJsonObject &json, QString *error) {
    auto invalid = [&]() -> std::optional<Table> { fail(error, QStringLiteral("Invalid paragraph resource metadata")); return std::nullopt; };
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
        NativeBaseline baseline = NativeBaseline::PointText;
        if (p.contains("nativeBaseline")) {
            if (!p.value("nativeBaseline").isString()) return invalid();
            const auto descriptor = p.value("nativeBaseline").toString();
            if (descriptor == QLatin1String("empty-artwork-v1")) baseline = NativeBaseline::EmptyArtwork;
            else if (descriptor == QLatin1String("empty-artwork-legacy-v1")) baseline = NativeBaseline::EmptyArtworkLegacy;
            else if (descriptor == QLatin1String("legacy-effect-text-v1")) baseline = NativeBaseline::LegacyEffectText;
            else if (descriptor == QLatin1String("point-text-legacy-v1")) baseline = NativeBaseline::PointTextLegacy;
            else if (descriptor == QLatin1String("legacy-text-v1")) baseline = NativeBaseline::LegacyText;
            else if (descriptor == QLatin1String("legacy-artwork-v1")) baseline = NativeBaseline::LegacyArtwork;
            else if (descriptor == QLatin1String("point-text-tenth-v1")) baseline = NativeBaseline::PointTextTenth;
            else return invalid();
        }
        std::optional<NativeBaseline> normal;
        if (p.contains("normalNativeBaseline")) {
            if (baseline != NativeBaseline::PointText || !p.value("normalNativeBaseline").isString()
                || p.value("normalNativeBaseline").toString() != QLatin1String("point-text-tenth-v1")) return invalid();
            normal = NativeBaseline::PointTextTenth;
        }
        table.profiles.append({p.value("id").toString(), *props, p.value("normalResourceId").toString(), baseline, normal});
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
QJsonObject bindingData(const TextData &text) {
    QJsonArray entries;
    for (auto it = text.paragraphStyleBindings.cbegin(); it != text.paragraphStyleBindings.cend(); ++it) {
        QJsonObject entry{{"start", it.key()}, {"resourceId", it->resourceId}};
        if (it->local) entry.insert("local", QJsonObject::fromVariantMap(it->local->toMap()));
        entries.append(entry);
    }
    return {{"version", 1}, {"entries", entries}};
}
bool readBindingData(TextData &text, const QJsonObject &json, QString *error) {
    if (!keys(json, {"version", "entries"}) || json.value("version") != 1 || !json.value("entries").isArray()
        || json.value("entries").toArray().size() > 100000) return fail(error, QStringLiteral("Invalid paragraph binding metadata"));
    QMap<int, Binding> bindings; const auto starts = text.segmentStarts();
    for (const auto &value : json.value("entries").toArray()) {
        if (!value.isObject()) return fail(error, QStringLiteral("Invalid paragraph binding entry"));
        const auto entry = value.toObject(); const auto start = entry.value("start"); const auto id = entry.value("resourceId");
        if (!keys(entry, {"start", "resourceId", "local"}) || !start.isDouble() || !std::isfinite(start.toDouble())
            || start.toDouble() != start.toInt(-1) || !std::binary_search(starts.cbegin(), starts.cend(), start.toInt(-1))
            || bindings.contains(start.toInt()) || text.paragraphStyles.contains(start.toInt())
            || !id.isString() || !validId(id.toString())) return fail(error, QStringLiteral("Invalid paragraph binding range or identity"));
        Binding binding; binding.resourceId = id.toString();
        if (entry.contains("local")) {
            if (!entry.value("local").isObject()) return fail(error, QStringLiteral("Invalid local paragraph properties"));
            binding.local = Properties::fromMap(entry.value("local").toObject().toVariantMap());
            if (!binding.local) return fail(error, QStringLiteral("Invalid local paragraph properties"));
        }
        bindings.insert(start.toInt(), binding);
    }
    text.paragraphStyleBindings = std::move(bindings); return true;
}
QSet<QString> referenced(const TextData &text) {
    QSet<QString> ids;
    for (const auto &binding : text.paragraphStyleBindings) ids.insert(binding.resourceId);
    return ids;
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
        bool forkProfile = existing && !(existing->documentDefaults == p.documentDefaults && existing->nativeBaseline == p.nativeBaseline
            && existing->normalNativeBaseline == p.normalNativeBaseline && existing->normalResourceId == p.normalResourceId && existingIdentity(p.normalResourceId) == sourceIdentity(p.normalResourceId));
        QJsonObject profileFields{{"defaults", QJsonObject::fromVariantMap(p.documentDefaults.toMap())},
            {"normal", QString::fromLatin1(sourceIdentity(p.normalResourceId).toHex())}};
        if (p.nativeBaseline != NativeBaseline::PointText) profileFields.insert("nativeBaseline", int(p.nativeBaseline));
        if (p.normalNativeBaseline) profileFields.insert("normalNativeBaseline", int(*p.normalNativeBaseline));
        const QByteArray profileDefinition = QJsonDocument(profileFields).toJson(QJsonDocument::Compact);
        QString mappedProfile; QMap<QString, QString> mappings; QSet<QString> reserved;
        bool selected = false;
        const int profileCandidates = int(destination.profiles.size() + incoming.profiles.size()) + 2;
        for (int variant = 0; variant < profileCandidates; ++variant) {
            mappedProfile = forkProfile ? forkId(p.id, profileDefinition, variant) : p.id;
            const auto *candidateProfile = profile(result.table, mappedProfile);
            if ((candidateProfile && (candidateProfile->documentDefaults != p.documentDefaults || candidateProfile->nativeBaseline != p.nativeBaseline
                || candidateProfile->normalNativeBaseline != p.normalNativeBaseline))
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
                        if (current->profileId != mappedProfile || current->properties != r.properties || current->parentId != expectedParent) continue;
                    } else if (reserved.contains(candidate)) continue;
                    reserved.insert(candidate); mappings.insert(id, candidate); return candidate;
                }
                allocationFailed = true; return {};
            };
            for (const auto &r : incoming.resources) if (r.profileId == p.id) mapResource(r.id);
            if (allocationFailed) { fail(error, QStringLiteral("Cannot allocate imported paragraph resource identities")); return std::nullopt; }
            if (candidateProfile && candidateProfile->normalResourceId != mappings[p.normalResourceId]) {
                if (!forkProfile) { forkProfile = true; variant = -1; }
                continue;
            }
            selected = true; break;
        }
        if (!selected) { fail(error, QStringLiteral("Cannot allocate imported paragraph source profile")); return std::nullopt; }
        profileMap.insert(p.id, mappedProfile); profileIds.insert(mappedProfile); resourceIds = reserved;
        if (!profile(result.table, mappedProfile)) result.table.profiles.append({mappedProfile, p.documentDefaults, mappings[p.normalResourceId], p.nativeBaseline, p.normalNativeBaseline});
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
bool remap(TextData &text, const QMap<QString, QString> &ids, QString *error) {
    auto bindings = text.paragraphStyleBindings;
    for (auto &binding : bindings) {
        if (!ids.contains(binding.resourceId)) return fail(error, QStringLiteral("Missing imported paragraph resource mapping"));
        binding.resourceId = ids[binding.resourceId];
    }
    text.paragraphStyleBindings = std::move(bindings); return true;
}
} // namespace ParagraphStyles
