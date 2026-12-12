#include "node.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

bool GradientInk::validFor(const QColor &color) const {
    if (name.isEmpty() || name.toUtf8().size() > 512 || space.isEmpty() || space.toUtf8().size() > 512
        || (channels != 3 && channels != 4) || !std::isfinite(tint) || tint < 0 || tint > 1
        || !preview.isValid() || !color.isValid() || preview.alphaF() != 1)
        return false;
    if ((space == QLatin1String("rgb") && channels != 3)
        || (space == QLatin1String("cmyk") && channels != 4)) return false;
    for (double value : base) if (!std::isfinite(value) || value < 0 || value > 1) return false;
    for (double value : {double(preview.redF()), double(preview.greenF()), double(preview.blueF()),
                         double(color.redF()), double(color.greenF()), double(color.blueF())})
        if (!std::isfinite(value) || value < 0 || value > 1) return false;
    if (channels == 3 && base[3] != 0) return false;
    const auto a = color.rgba64(), b = preview.rgba64();
    return a.red() == b.red() && a.green() == b.green() && a.blue() == b.blue();
}

QString GradientInk::data() const {
    if (!validFor(preview)) return {};
    QJsonArray components;
    for (double value : base) components.append(value);
    const QJsonObject object{{"v", 1}, {"name", name}, {"space", space}, {"base", components},
                             {"channels", channels}, {"tint", tint}, {"spot", spot},
                             {"preview", QJsonArray{preview.redF(), preview.greenF(), preview.blueF()}}};
    return QString::fromLatin1(QJsonDocument(object).toJson(QJsonDocument::Compact).toBase64());
}

std::shared_ptr<const GradientInk> GradientInk::fromData(const QString &data, const QColor &color) {
    if (data.isEmpty() || data.size() > 16 * 1024) return {};
    const auto decoded = QByteArray::fromBase64Encoding(data.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded) return {};
    const auto object = QJsonDocument::fromJson(decoded.decoded).object();
    const auto base = object.value("base").toArray(), preview = object.value("preview").toArray();
    if (object.value("v").toDouble(-1) != 1 || base.size() != 4 || preview.size() != 3
        || !object.value("spot").isBool() || !object.value("channels").isDouble()
        || !object.value("tint").isDouble()) return {};
    auto ink = std::make_shared<GradientInk>();
    ink->name = object.value("name").toString(); ink->space = object.value("space").toString();
    ink->channels = object.value("channels").toInt();
    if (object.value("channels").toDouble() != ink->channels) return {};
    ink->tint = object.value("tint").toDouble(); ink->spot = object.value("spot").toBool();
    for (int i = 0; i < 4; ++i) {
        if (!base[i].isDouble()) return {};
        ink->base[i] = base[i].toDouble();
    }
    for (const auto &value : preview)
        if (!value.isDouble() || !std::isfinite(value.toDouble()) || value.toDouble() < 0 || value.toDouble() > 1)
            return {};
    ink->preview = QColor::fromRgbF(preview[0].toDouble(), preview[1].toDouble(), preview[2].toDouble());
    return ink->validFor(color) ? ink : nullptr;
}

QColor Paint::inkColor() const {
    if (kind != Color || global.isEmpty())
        return color;
    if (hasInkPreview())
        return inkPreview;
    if (inkTint >= 1)
        return color;
    const qreal t = std::clamp<qreal>(inkTint, 0, 1);
    return QColor::fromRgbF(1 - t + t * color.redF(), 1 - t + t * color.greenF(), 1 - t + t * color.blueF(),
                            color.alphaF());
}
QString Paint::printData() const {
    if (!overprint && overprintMode == 1 && inkTint == 1 && global.isEmpty())
        return {};
    QJsonObject value{{"v", 1}, {"tint", inkTint}, {"overprint", overprint}, {"opm", overprintMode}, {"global", global}};
    if (kind == Color)
        value["color"] = QJsonArray{color.redF(), color.greenF(), color.blueF(), color.alphaF()};
    if (kind == Color && !pdfSource.isEmpty() && pdfSource.size() <= 1024)
        value["pdfSource"] = pdfSource;
    if (hasInkPreview())
        value["preview"] = QJsonArray{inkPreview.redF(), inkPreview.greenF(), inkPreview.blueF(), inkPreview.alphaF()};
    return QString::fromLatin1(QJsonDocument(value).toJson(QJsonDocument::Compact).toBase64());
}
void Paint::readPrintData(const QString &data) {
    if (data.isEmpty() || data.size() > 2048)
        return;
    const auto decoded = QByteArray::fromBase64Encoding(data.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded)
        return;
    const auto value = QJsonDocument::fromJson(decoded.decoded).object();
    const qreal tint = value.value("tint").toDouble(-1);
    if (value.value("v").toInt() != 1 || !std::isfinite(tint) || tint < 0 || tint > 1 ||
        !value.value("overprint").isBool())
        return;
    QColor source = color;
    if (kind == Color) {
        const auto rgba = value.value("color").toArray();
        if (rgba.size() != 4)
            return;
        for (auto v : rgba)
            if (!v.isDouble() || !std::isfinite(v.toDouble()) || v.toDouble() < 0 || v.toDouble() > 1)
                return;
        source = QColor::fromRgbF(rgba[0].toDouble(), rgba[1].toDouble(), rgba[2].toDouble(), rgba[3].toDouble());
    }
    const QString name = value.value("global").toString();
    if (name.toUtf8().size() > 512)
        return;
    color = source;
    inkTint = tint;
    overprint = value.value("overprint").toBool();
    overprintMode = value.value("opm").toInt(1) == 0 ? 0 : 1;
    global = name;
    if (kind == Color && value.contains("pdfSource") && value.value("pdfSource").toString().size() <= 1024)
        pdfSource = value.value("pdfSource").toString();
    inkPreview = QColor();
    const auto preview = value.value("preview").toArray();
    if (kind == Color && !global.isEmpty() && preview.size() == 4) {
        for (auto v : preview)
            if (!v.isDouble() || !std::isfinite(v.toDouble()) || v.toDouble() < 0 || v.toDouble() > 1)
                return;
        setInkPreview(QColor::fromRgbF(preview[0].toDouble(), preview[1].toDouble(), preview[2].toDouble(), preview[3].toDouble()));
    }
}
