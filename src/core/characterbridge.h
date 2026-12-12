// Resolve named formatting into drawing values; all commits are atomic.
#pragma once
#include "characterstyle.h"
#include "pdfblend.h"
struct TextData;
class QRawFont;
namespace CharacterStyles {
// Read the face's own metrics: Qt can echo a synthesized requested style.
struct PhysicalFontStyle {
    int weight;
    bool italic;
    bool operator==(const PhysicalFontStyle &) const = default;
};
std::optional<PhysicalFontStyle> physicalFontStyle(const QRawFont &);
class DrawingContext {
public:
    explicit DrawingContext(const QString &definitions = {}, const QString &workingProfile = QStringLiteral("sRGB"))
        : colors(definitions), workingProfile(workingProfile) {}
    std::optional<QVariantMap> properties(const Resolved &, const TextData &, const QString &characters, bool metrics, QString *error);
private:
    PdfBlend::Colors colors;
    QString workingProfile;
    QMap<QString, QVariantMap> faces;
    std::optional<QVariantMap> face(const QString &, const TextData &, bool required, QString *error);
};
bool project(TextData &, DrawingContext &, QString *error = nullptr);
bool project(TextData &, QString *error = nullptr);
bool formatLegacy(TextData &, int start, int length, const QVariantMap &, QString *error = nullptr);
bool clearLegacy(TextData &, int start, int length, QString *error = nullptr);
bool prepareInsertion(const TextData &, int start, int removed, const QVariantMap &authored, Insertion &, QString *error = nullptr,
                      const std::optional<Insertion> &origin = std::nullopt);
std::optional<QVariantMap> insertionProperties(const TextData &, int start, QString *error = nullptr);
bool editText(TextData &, int start, int removed, const QString &inserted,
              const std::optional<QVariantMap> &, const std::optional<Properties> &,
              const std::optional<Insertion> &, QString *error = nullptr);
}
