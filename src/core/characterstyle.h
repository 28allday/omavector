// Named character identity and semantic formatting. Native font indices and
// renderer caches are never persisted here. Ranges use UTF-16 code units.
#pragma once
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QSet>
#include <QSharedDataPointer>
#include <QString>
#include <QVariantMap>
#include <optional>
#include <functional>

namespace CharacterStyles {
struct NativeFontDescriptor {
    enum class Format { Cff = 0, TrueType = 1 };
    Format format = Format::Cff;
    QString version; // source provenance; no source font-table index
    bool operator==(const NativeFontDescriptor &) const = default;
};
struct FontFaceIdentity {
    QString postScriptName;
    std::optional<NativeFontDescriptor> nativeDescriptor;
    bool operator==(const FontFaceIdentity &) const = default;
};
// Opaque process solids only. A pdfcs-* space refers to the existing document
// ICC definition; its channel count and existence need document validation.
// Display RGB is derived through the existing colour pipeline, not an identity.
struct ProcessSolid {
    enum class Model { Gray = 1, Rgb = 3, Cmyk = 4 };
    Model model = Model::Rgb;
    QString colorSpace;
    QList<qreal> components;
    int renderingIntent = 1;
    bool blackPointCompensation = true;
    bool operator==(const ProcessSolid &) const = default;
};
struct Properties {
    std::optional<FontFaceIdentity> font;
    std::optional<qreal> size, leading, characterScaleX, characterScaleY;
    std::optional<qreal> trackingThousandthsEm, baselineShift;
    // App-authored absolute spacing. Native imported styles use thousandths
    // of an em; an explicit pixel edit must not silently change that value.
    // The two tracking units are mutually exclusive in one sparse definition.
    std::optional<qreal> trackingPoints;
    std::optional<bool> autoLeading, underline, strikeThrough;
    // Exactly the admitted Boolean tags; paired native flags are present
    // together and equal. Absence inherits; present false remains explicit.
    QMap<QString, bool> features;
    std::optional<ProcessSolid> fill;
    QVariantMap toMap() const;
    static std::optional<Properties> fromMap(const QVariantMap &);
    bool operator==(const Properties &) const = default;
};
struct Resolved {
    // Font/fill and positive size must come from actual supplied properties.
    // An empty physical identity is invalid; no family fallback is implied.
    FontFaceIdentity font;
    ProcessSolid fill;
    qreal size = 0, leading = 0, characterScaleX = 100, characterScaleY = 100;
    qreal trackingThousandthsEm = 0, baselineShift = 0;
    std::optional<qreal> fixedTrackingPoints;
    bool autoLeading = true, underline = false, strikeThrough = false;
    QMap<QString, bool> features{{"liga", true}, {"dlig", false}, {"hlig", false},
        {"clig", true}, {"frac", false}, {"ordn", false}, {"swsh", false},
        {"cswh", false}, {"titl", false}, {"calt", true}, {"salt", false}, {"ornm", false}};
    // Match the native reader: divide only after multiplying the resolved size.
    qreal trackingPoints() const { return fixedTrackingPoints.value_or(size * trackingThousandthsEm / 1000); }
    bool operator==(const Resolved &) const = default;
};
Resolved apply(Resolved, const Properties &);
Properties complete(const Resolved &);
QString problem(const Properties &);
QString problem(const Resolved &);
// Closed original-carrier projections only. These retain opaque baseline63
// and inactive stroke paint54; they are not editable stroke/scale properties.
enum class NativeBaseline { PointRgb = 0, PointCmyk = 1, PointGrayStroke = 2,
                            PointTenthRgb = 3, PointTenthCmyk = 4 };
struct Profile {
    QString id;
    Properties documentDefaults;
    QString normalResourceId;
    NativeBaseline nativeBaseline = NativeBaseline::PointRgb;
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
    std::optional<Properties> local; // absent direct; present {} inline empty
    Resolved inherited;             // derived, never serialized
    Resolved effective() const { return local ? apply(inherited, *local) : inherited; }
    bool sameAssociation(const Binding &other) const { return resourceId == other.resourceId && local == other.local; }
    bool operator==(const Binding &) const = default;
};
struct RangeBinding {
    int start = 0, length = 0;
    Binding binding;
    bool operator==(const RangeBinding &) const = default;
};
// Independent storage unit enables atomic validation before TextData changes.
// Visible entries are ordered, disjoint and positive-length; gaps are unbound.
// The virtual final CR is separate even when the visible string is empty.
class Bindings {
    struct Data : QSharedData {
        QList<RangeBinding> entries;
        std::optional<Binding> terminal;
    };
    QSharedDataPointer<Data> d;
public:
    Bindings() = default;
    Bindings(QList<RangeBinding> entries, std::optional<Binding> terminal = std::nullopt) {
        if (!entries.isEmpty() || terminal) { d = new Data; d->entries = std::move(entries); d->terminal = std::move(terminal); }
    }
    const QList<RangeBinding> &entries() const { static const QList<RangeBinding> empty; return d ? d->entries : empty; }
    QList<RangeBinding> &entries() { if (!d) d = new Data; return d->entries; }
    const std::optional<Binding> &terminal() const { static const std::optional<Binding> empty; return d ? d->terminal : empty; }
    std::optional<Binding> &terminal() { if (!d) d = new Data; return d->terminal; }
    bool isEmpty() const { return !d || (d->entries.isEmpty() && !d->terminal); }
    bool operator==(const Bindings &other) const {
        return d.constData() == other.d.constData() || (entries() == other.entries() && terminal() == other.terminal());
    }
};
const Resource *find(const Table &, const QString &id);
const Profile *profile(const Table &, const QString &id);
QString problem(const Table &);
// Resolve the inventory once, then validate many stories without rebuilding
// the graph. Copies share immutable Qt containers, including in undo snapshots.
class Resolver {
public:
    static std::optional<Resolver> fromTable(const Table &, QString *error = nullptr);
    bool bind(const QString &, Bindings &, QString *error = nullptr) const;
private:
    QMap<QString, Resolved> m_values;
};
// Inventory validation does not demand a guessed complete native baseline.
// resolve/bind require a complete effective font, positive size and process fill.
std::optional<Resolved> resolve(const Table &, const QString &, QString *error = nullptr);
QJsonObject toJson(const Table &);
std::optional<Table> fromJson(const QJsonObject &, QString *error = nullptr);
QSet<QString> referenced(const Bindings &);
Table subset(const Table &, const QSet<QString> &resourceIds);
struct Merge { Table table; QMap<QString, QString> resourceIds; };
std::optional<Merge> merge(const Table &destination, const Table &incoming, QString *error = nullptr);
// All-or-nothing; malformed ranges, split surrogate pairs, missing references
// and invalid local/effective values leave the input and caches untouched.
bool bind(const QString &text, Bindings &, const Table &, QString *error = nullptr);
bool remap(Bindings &, const QMap<QString, QString> &, QString *error = nullptr);
QJsonObject bindingData(const Bindings &);
bool readBindingData(const QString &text, Bindings &, const QJsonObject &, QString *error = nullptr);
// index == text.size() addresses only the explicit terminal association.
const Binding *bindingAtUtf16(const QString &text, const Bindings &, int index);
// Pure identity edits. These do not materialize public text formatting; the
// caller must validate/rebind the whole text before committing a document edit.
// A missing association leaves that range unbound. Zero-length range edits do
// not change the independent terminal association.
bool setRange(const QString &text, Bindings &, int start, int length,
              const std::optional<Binding> &, QString *error = nullptr);
bool applyLocal(const QString &text, Bindings &, int start, int length,
                const Properties &, QString *error = nullptr);
bool applyLocal(Binding &, const Properties &, QString *error = nullptr);
bool transformLocal(const QString &, Bindings &, int start, int length,
                    const std::function<bool(Binding &)> &, QString *error = nullptr);
bool clearLocal(const QString &text, Bindings &, int start, int length,
                QString *error = nullptr);
struct Insertion {
    std::optional<Binding> association; // present Insertion with null = explicit unbound
};
std::optional<Binding> insertionBinding(const QString &, const Bindings &, int start, int removed);
// Ordinary typing inherits left, except at a hard paragraph start where
// it inherits right. Replacement inherits the first removed character; end
// insertion uses the explicit terminal, otherwise the final visible character.
bool edit(const QString &text, Bindings &, int start, int removed,
          const QString &inserted, const std::optional<Insertion> & = std::nullopt,
          QString *error = nullptr);
} // namespace CharacterStyles
