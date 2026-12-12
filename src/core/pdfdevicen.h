#pragma once
#include <QImage>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QStringList>
#include <array>
#include <memory>
#include <qpdf/QPDFObjectHandle.hh>
class QPDF;
class Node;
struct Paint;

// Immutable, bounded colour resources travel separately from editable previews.
namespace PdfDeviceN {
// Natural source process values come first, followed by independent spot
// coverage. RGB components are additive; CMYK components are ink amounts.
// This is distinct from legacy named channels that are all subtractive tints.
struct SourceProcess {
    QString space;
    QByteArray profile;
    int channels = 0;
    int intent = 1;
    bool bpc = true;
    QList<std::array<double,4>> inkBases;
};
struct PaintData {
    QString definition;
    QStringList names;
    QList<QList<double>> samples;
    std::shared_ptr<const SourceProcess> process;
    bool valid() const { return !definition.isEmpty() && !names.isEmpty() && !samples.isEmpty(); }
};
// Build a bounded NChannel space with explicit Process and spot Colorants.
// The caller owns the PDF/resource lifetime. Invalid descriptors throw before
// any resource is created; samples keep their natural source-space values.
QPDFObjectHandle sourceSpace(QPDF &, const PaintData &);
struct ImageData {
    QString definition;
    QStringList names;
    QList<QImage> planes;
    QList<double> solid;
    bool valid() const {
        return !definition.isEmpty() && !names.isEmpty() &&
               (planes.size() == names.size() || solid.size() == names.size());
    }
    double tint(int channel, int x, int y) const {
        return planes.isEmpty()
                   ? solid[channel]
                   : reinterpret_cast<const quint16 *>(planes[channel].constScanLine(y))[x] / 65535.;
    }
    qsizetype bytes() const {
        qsizetype n = 0;
        for (const auto &plane : planes)
            n += plane.sizeInBytes();
        return n;
    }
};
ImageData image(const Node *node, const QSize &size = {});
QString capture(QPDFObjectHandle space, QPDFObjectHandle resources, QString *error);
// False when the retained Process components belong to an ICC CMYK source
// profile. Their values then only equal press plates in that profile, so a
// compositor must convert them rather than copy them channel for channel.
bool deviceProcess(const QString &encoded);
QString id(const QString &encoded);
QString definition(const QString &encoded);
QMap<QString, QString> definitions(const QString &xml);
QPDFObjectHandle restore(QPDF &pdf, const QString &encoded, const QStringList &names);
QString attach(const QString &source, const QString &definition, const QStringList &names,
               const QList<QList<double>> &samples);
QStringList names(const QString &source);
PaintData paint(const Paint &paint);
// Edit one retained paint sample using the same bounded tint evaluator as PDF import.
// The definition stays immutable; failure leaves the paint unchanged.
bool setTint(Paint &paint, const QString &definitions, int sample, const QString &ink,
             double tint, QString *error = nullptr);
QString rename(const QString &source, const QString &before, const QString &after);
} // namespace PdfDeviceN
