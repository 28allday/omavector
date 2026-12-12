// Named paragraph resources are associations, independent of one-click presets
// and of the effective formatting used by layout. All ranges are UTF-16.
#pragma once
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QSet>
#include <QString>
#include <QVariantMap>
#include <optional>

class Document;
struct TextData;

struct TextParagraphStyle {
    QString align = QStringLiteral("left");
    qreal indentLeft = 0, indentRight = 0, indentFirst = 0;
    qreal spaceBefore = 0, spaceAfter = 0, autoLeadingPercent = 120;
    int leadingType = 1;
    bool operator==(const TextParagraphStyle &o) const;
    bool operator!=(const TextParagraphStyle &o) const { return !(*this == o); }
};

struct TextParagraphOverride {
    std::optional<QString> align;
    std::optional<qreal> indentLeft, indentRight, indentFirst;
    std::optional<qreal> spaceBefore, spaceAfter, autoLeadingPercent;
    std::optional<int> leadingType;
    QVariantMap toMap() const;
    static std::optional<TextParagraphOverride> fromMap(const QVariantMap &map);
    bool operator==(const TextParagraphOverride &o) const;
    bool operator!=(const TextParagraphOverride &o) const { return !(*this == o); }
};

namespace ParagraphStyles {
// Closed native serialization baselines, not arbitrary unsupported properties.
// Artwork baselines require inactive profiles; their opaque fields are retained.
// PointTextTenth retains the large-canvas native projection. Its field meanings are not inferred and local units stay intact.
// PointTextLegacy retains the point profile without fields 41/47/48;
// it is equivalent for point-only layout.
// LegacyEffectText is retained for the alternate text resource only.
enum class NativeBaseline { PointText = 0, EmptyArtwork = 1, PointTextTenth = 2, EmptyArtworkLegacy = 3, LegacyArtwork = 4, LegacyText = 5, LegacyEffectText = 6, PointTextLegacy = 7 };
inline bool inactiveArtworkBaseline(NativeBaseline baseline) {
    return baseline == NativeBaseline::EmptyArtwork || baseline == NativeBaseline::EmptyArtworkLegacy
        || baseline == NativeBaseline::LegacyArtwork;
}
enum class Configuration { Standard = 1 };
struct Properties {
    TextParagraphOverride layout;
    std::optional<bool> hyphenate;
    std::optional<Configuration> configuration;
    QVariantMap toMap() const;
    static std::optional<Properties> fromMap(const QVariantMap &map);
    bool operator==(const Properties &) const = default;
};
struct Resolved {
    TextParagraphStyle layout;
    bool hyphenate = false;
    Configuration configuration = Configuration::Standard;
    NativeBaseline nativeBaseline = NativeBaseline::PointText;
    bool operator==(const Resolved &) const = default;
};
Resolved apply(Resolved base, const Properties &properties);
Properties complete(const Resolved &resolved);
struct Profile {
    QString id;
    Properties documentDefaults;
    QString normalResourceId;
    NativeBaseline nativeBaseline = NativeBaseline::PointText;
    // Only the Point defaults / Tenth Normal pair
    // needs an override. Absence keeps both dictionaries on nativeBaseline.
    std::optional<NativeBaseline> normalNativeBaseline;
    bool operator==(const Profile &) const = default;
};
inline NativeBaseline normalBaseline(const Profile &profile) {
    return profile.normalNativeBaseline.value_or(profile.nativeBaseline);
}
struct Resource {
    QString id, profileId, name, sourceName;
    std::optional<QString> parentId;
    Properties properties;
    std::optional<QString> nativeUuid;
    bool operator==(const Resource &) const = default;
};
struct Table {
    QList<Profile> profiles;
    QList<Resource> resources;
    QString primaryProfileId;
    bool isEmpty() const { return profiles.isEmpty() && resources.isEmpty(); }
    bool operator==(const Table &) const = default;
};
struct Binding {
    QString resourceId;
    // nullopt is a direct reference; an empty present value is an inline
    // style with no supported local properties. Presence is significant.
    std::optional<Properties> local;
    // Derived, never serialized. Retains semantic paragraph units so clearing
    // local overrides restores the associated style without a Document pointer.
    Resolved inherited;
    bool operator==(const Binding &) const = default;
    Resolved effective() const { return local ? apply(inherited, *local) : inherited; }
};

const Resource *find(const Table &, const QString &id);
const Profile *profile(const Table &, const QString &id);
QString problem(const Table &);
std::optional<Resolved> resolve(const Table &, const QString &resourceId, QString *error = nullptr);
class Resolver {
public:
    static std::optional<Resolver> fromTable(const Table &, QString *error = nullptr);
    bool bind(TextData &, QString *error = nullptr) const;
private:
    QMap<QString, Resolved> m_values;
};
// Atomic: reference/range errors leave the text/document and derived caches intact.
bool bind(TextData &, const Table &, QString *error = nullptr);
bool bindDocument(Document &, QString *error = nullptr);
QJsonObject toJson(const Table &);
std::optional<Table> fromJson(const QJsonObject &, QString *error = nullptr);
QJsonObject bindingData(const TextData &);
bool readBindingData(TextData &, const QJsonObject &, QString *error = nullptr);
QSet<QString> referenced(const TextData &);
Table subset(const Table &, const QSet<QString> &resourceIds);
struct Merge {
    Table table;
    QMap<QString, QString> resourceIds;
};
std::optional<Merge> merge(const Table &destination, const Table &incoming, QString *error = nullptr);
bool remap(TextData &, const QMap<QString, QString> &resourceIds, QString *error = nullptr);
} // namespace ParagraphStyles
