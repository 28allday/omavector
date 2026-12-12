#include "pdfdevicen.h"
#include "pdfblend.h"
#include "pdfcalibrated.h"
#include "node.h"
#include <QBuffer>
#include <QCryptographicHash>
#include <QImageReader>
#include <QJsonArray>
#include <QCache>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QXmlStreamReader>
#include <algorithm>
#include <cmath>
#include <lcms2.h>
#include <map>
#include <set>
#include <qpdf/Pipeline.hh>
#include <qpdf/QPDF.hh>
#include <stdexcept>

namespace PdfDeviceN {
namespace {
using O = QPDFObjectHandle;
constexpr int encodedLimit = 8 * 1024 * 1024;
constexpr int byteLimit = 4 * 1024 * 1024;
constexpr int objectLimit = 16384;
QString encode(const QJsonObject &value) {
    return QString::fromLatin1(QJsonDocument(value).toJson(QJsonDocument::Compact).toBase64());
}
// Retained colour sources are decoded each time an object using them is
// drawn, which is costly on a page of many shaded meshes. Decoding is a pure function of the text, so recent
// results are kept per thread (large sources, such as images, are not).
QJsonObject decode(const QString &value, qsizetype limit = encodedLimit) {
    if (value.size() > limit)
        return {};
    constexpr qsizetype Cached = 256 * 1024;
    thread_local QCache<QString, QJsonObject> recent(16 * 1024 * 1024);
    if (value.size() <= Cached)
        if (const QJsonObject *hit = recent.object(value)) return *hit;
    const auto bytes =
        QByteArray::fromBase64Encoding(value.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    const QJsonObject object = bytes ? QJsonDocument::fromJson(bytes.decoded).object() : QJsonObject();
    if (value.size() <= Cached) recent.insert(value, new QJsonObject(object), std::max<qsizetype>(1, value.size()));
    return object;
}
void require(bool valid) {
    if (!valid)
        throw std::runtime_error("Invalid or oversized retained DeviceN colour resource");
}
QStringList nameArray(const QJsonArray &array) {
    QStringList result;
    QSet<QString> seen;
    if (array.isEmpty() || array.size() > 32)
        return {};
    for (const auto &value : array) {
        const QString name = value.toString();
        if (name.isEmpty() || name == "All" || name.toUtf8().size() > 512 ||
            (seen.contains(name) && name != "None"))
            return {};
        result.append(name);
        seen.insert(name);
    }
    return result;
}
struct Budget {
    int objects = objectLimit;
    qsizetype bytes = byteLimit;
    bool shared = false;
    int sharedReferences = 0;
    std::map<QPDFObjGen, int> streamIds;
    std::set<QPDFObjGen> activeStreams;
    QJsonArray streams;
    QList<O> restoredStreams;
    QList<int> streamStates;
};
class Bytes final : public Pipeline {
  public:
    QByteArray bytes;
    qsizetype limit;
    explicit Bytes(qsizetype maximum) : Pipeline("retained DeviceN", nullptr), limit(maximum) {}
    void write(const unsigned char *p, size_t n) override {
        require(n <= size_t(limit - bytes.size()));
        bytes.append(reinterpret_cast<const char *>(p), qsizetype(n));
    }
    void finish() override {}
};
// Only colour/function fields are copied. Page trees, metadata and actions do
// not travel with a colour resource. Unknown semantic fields refuse retention.
const QSet<QString> keys = {"/FunctionType",
                            "/Domain",
                            "/Range",
                            "/Size",
                            "/BitsPerSample",
                            "/Order",
                            "/Encode",
                            "/Decode",
                            "/C0",
                            "/C1",
                            "/N",
                            "/Functions",
                            "/Bounds",
                            "/WhitePoint",
                            "/BlackPoint",
                            "/Gamma",
                            "/Matrix",
                            "/Alternate",
                            "/Subtype",
                            "/Colorants",
                            "/Process",
                            "/MixingHints",
                            "/ColorSpace",
                            "/Components",
                            "/Solidities",
                            "/PrintingOrder",
                            "/DotGain",
                            "/Type"};
bool keyedNames(const QString &key) {
    return key == "/Colorants" || key == "/Solidities" || key == "/DotGain";
}
QJsonValue copy(O object, Budget &budget, int depth = 0, const QString &parent = {}) {
    require(depth <= 16 && --budget.objects >= 0);
    if (object.isNull())
        return QJsonValue();
    if (object.isBool())
        return object.getBoolValue();
    if (object.isNumber()) {
        const double v = object.getNumericValue();
        require(std::isfinite(v) && std::abs(v) <= 1e12);
        const auto literal = QString::fromStdString(object.unparse());
        require(literal.size() <= 128);
        return QJsonObject{{"number", literal}};
    }
    if (object.isName()) {
        const auto s = QString::fromStdString(object.getName());
        require(s.toUtf8().size() <= 513);
        return QJsonObject{{"name", s}};
    }
    if (object.isArray()) {
        require(object.getArrayNItems() <= budget.objects);
        QJsonArray out;
        for (int i = 0; i < object.getArrayNItems(); ++i)
            out.append(copy(object.getArrayItem(i), budget, depth + 1));
        return out;
    }
    require(object.isDictionary() || object.isStream());
    int streamIndex = -1;
    if (budget.shared && object.isStream()) {
        const auto key = object.getObjGen();
        require(!budget.activeStreams.contains(key));
        if (const auto found = budget.streamIds.find(key); found != budget.streamIds.end()) {
            ++budget.sharedReferences;
            return QJsonObject{{"stream", found->second}};
        }
        streamIndex = budget.streams.size();
        require(streamIndex < objectLimit);
        budget.streamIds.emplace(key, streamIndex);
        budget.activeStreams.insert(key);
        budget.streams.append(QJsonValue());
    }
    O dict = object.isStream() ? object.getDict() : object;
    QJsonObject fields;
    require(dict.getKeys().size() <= 64);
    for (const auto &raw : dict.getKeys()) {
        const QString key = QString::fromStdString(raw);
        if (key == "/Length" || key == "/Filter" || key == "/DecodeParms" || key == "/Metadata")
            continue;
        require(key.toUtf8().size() <= 513 && (keys.contains(key) || (!object.isStream() && keyedNames(parent))));
        fields[key] = copy(dict.getKey(raw), budget, depth + 1, key);
    }
    QJsonObject result{{"dict", fields}};
    if (object.isStream()) {
        Bytes bytes(budget.bytes);
        require(object.pipeStreamData(&bytes, nullptr, 0, qpdf_dl_generalized, true));
        budget.bytes -= bytes.bytes.size();
        result["bytes"] = QString::fromLatin1(bytes.bytes.toBase64());
    }
    if (streamIndex >= 0) {
        budget.streams[streamIndex] = result;
        budget.activeStreams.erase(object.getObjGen());
        return QJsonObject{{"stream", streamIndex}};
    }
    return result;
}
O rebuild(QPDF &pdf, const QJsonValue &value, Budget &budget, int depth = 0, const QString &parent = {}) {
    require(depth <= 16 && --budget.objects >= 0);
    if (value.isNull())
        return O::newNull();
    if (value.isBool())
        return O::newBool(value.toBool());
    if (value.isDouble()) {
        const double v = value.toDouble();
        require(std::isfinite(v) && std::abs(v) <= 1e12);
        return std::floor(v) == v ? O::newInteger(qint64(v))
                                  : O::newReal(QString::number(v, 'f', 12).toStdString());
    }
    if (value.isArray()) {
        O out = O::newArray();
        const auto a = value.toArray();
        require(a.size() <= budget.objects);
        for (const auto &item : a)
            out.appendItem(rebuild(pdf, item, budget, depth + 1));
        return out;
    }
    require(value.isObject());
    const auto object = value.toObject();
    if (object.contains("stream")) {
        const auto reference = object.value("stream");
        const int index = reference.toInt(-1);
        require(budget.shared && object.size() == 1 && reference.isDouble() &&
                reference.toDouble() == index && index >= 0 && index < budget.streams.size());
        require(budget.streamStates[index] != 1);
        if (budget.streamStates[index] == 2)
            return budget.restoredStreams[index];
        budget.streamStates[index] = 1;
        const auto entry = budget.streams[index].toObject();
        require(entry.contains("bytes") && entry.value("dict").isObject());
        // A reference replaces the original stream node, rather than adding
        // an extra level or object to its existing traversal budget.
        ++budget.objects;
        auto stream = rebuild(pdf, entry, budget, depth, parent);
        require(stream.isStream());
        budget.restoredStreams[index] = stream;
        budget.streamStates[index] = 2;
        return stream;
    }
    if (object.contains("number")) {
        const auto literal = object.value("number").toString();
        static const QRegularExpression numeric(QStringLiteral("^[+-]?(?:[0-9]+(?:\\.[0-9]*)?|\\.[0-9]+)$"));
        require(object.size() == 1 && literal.size() <= 128 && numeric.match(literal).hasMatch());
        auto number = O::parse(literal.toStdString());
        const double v = number.getNumericValue();
        require(std::isfinite(v) && std::abs(v) <= 1e12);
        return number;
    }
    if (object.contains("name")) {
        const auto name = object.value("name").toString();
        require(object.size() == 1 && name.startsWith('/') && name.toUtf8().size() <= 513);
        return O::newName(name.toStdString());
    }
    require(object.value("dict").isObject() && object.size() == (object.contains("bytes") ? 2 : 1));
    const auto fields = object.value("dict").toObject();
    require(fields.size() <= 64);
    O dict = O::newDictionary();
    for (auto it = fields.begin(); it != fields.end(); ++it) {
        require(it.key().startsWith('/') && it.key().toUtf8().size() <= 513 &&
                (keys.contains(it.key()) || (!object.contains("bytes") && keyedNames(parent))));
        dict.replaceKey(it.key().toStdString(), rebuild(pdf, it.value(), budget, depth + 1, it.key()));
    }
    if (!object.contains("bytes"))
        return dict;
    const auto encoded = object.value("bytes").toString();
    require(encoded.size() <= (budget.bytes + 2) / 3 * 4);
    const auto data =
        QByteArray::fromBase64Encoding(encoded.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    require(bool(data) && data.decoded.size() <= budget.bytes);
    budget.bytes -= data.decoded.size();
    auto stream = pdf.newStream(data.decoded.toStdString());
    stream.replaceDict(dict);
    return stream;
}
struct Alternates {
    std::map<QPDFObjGen, O> profiles;
    std::set<QPDFObjGen> active;
};
O alternate(O space, O resources, Alternates &cache, int nesting = 0) {
    require(nesting <= 8);
    for (int depth = 0; space.isName() && depth < 8; ++depth) {
        const auto name = space.getName();
        if (name == "/DeviceRGB" || name == "/DeviceCMYK" || name == "/DeviceGray")
            return space;
        require(resources.isDictionary() && resources.getKey("/ColorSpace").isDictionary());
        space = resources.getKey("/ColorSpace").getKey(name);
    }
    require(space.isArray() && space.getArrayNItems() == 2 && space.getArrayItem(0).isName());
    const auto family = space.getArrayItem(0).getName();
    require(family == "/CalRGB" || family == "/CalGray" || family == "/Lab" || family == "/ICCBased");
    if (family == "/ICCBased") {
        auto profile = space.getArrayItem(1);
        require(profile.isStream());
        const auto key = profile.getObjGen();
        require(!cache.active.contains(key));
        if (const auto found = cache.profiles.find(key); found != cache.profiles.end())
            profile = found->second;
        else {
            cache.active.insert(key);
            const auto fallback = profile.getDict().getKey("/Alternate");
            if (!fallback.isNull()) {
                const auto resolved = alternate(fallback, resources, cache, nesting + 1);
                if (resolved.unparse() != fallback.unparse()) {
                    profile = profile.copyStream();
                    profile.getDict().replaceKey("/Alternate", resolved);
                }
            }
            cache.active.erase(key);
            cache.profiles.emplace(key, profile);
        }
        space = space.shallowCopy();
        space.setArrayItem(1, profile);
    }
    return space;
}
QStringList originalNames(const QJsonObject &object) {
    const auto root = object.value("space").toArray();
    const int version = object.value("v").toInt();
    if ((version != 1 && version != 2) ||
        (version == 2 && (!object.value("streams").isArray() || object.value("streams").toArray().size() > objectLimit)) ||
        (root.size() != 4 && root.size() != 5) ||
        root[0].toObject().value("name") != "/DeviceN")
        return {};
    QJsonArray values;
    for (const auto &entry : root[1].toArray()) {
        const QString s = entry.toObject().value("name").toString();
        if (!s.startsWith('/'))
            return {};
        values.append(s.mid(1));
    }
    return nameArray(values);
}
} // namespace
O sourceSpace(QPDF &pdf,const PaintData &paint) {
    require(paint.valid() && paint.process);
    const auto &process=*paint.process;const int n=process.channels,count=paint.names.size();
    require((n==3 || n==4) && count>=n && count<=32 && process.inkBases.size()==count-n
        && process.inkBases.size()<=28 && paint.samples.size()<=4096
        && process.intent>=0 && process.intent<=3 && process.space.toUtf8().size()<=512);
    QJsonArray namesJson,basesJson;
    for (const auto &name:paint.names) namesJson.append(name);
    require(nameArray(namesJson)==paint.names && !paint.names.contains("None"));
    if (n==4) require(paint.names.mid(0,4)==QStringList({"Cyan","Magenta","Yellow","Black"}));
    const auto unit=[](double value){return std::isfinite(value) && value>=0 && value<=1;};
    for (const auto &base:process.inkBases) {
        require(std::all_of(base.cbegin(),base.cend(),unit) && (n==4 || base[3]==0));
        QJsonArray values;for (double value:base) values.append(value);basesJson.append(values);
    }
    for (const auto &sample:paint.samples)
        require(sample.size()==count && std::all_of(sample.cbegin(),sample.cend(),unit));
    const QJsonObject identity{{"space",process.space},{"names",namesJson},{"bases",basesJson},
        {"intent",process.intent},{"bpc",process.bpc}};
    require(paint.definition=="source-gradient-"+QString::fromLatin1(QCryptographicHash::hash(
        QJsonDocument(identity).toJson(QJsonDocument::Compact),QCryptographicHash::Sha256).toHex()));
    PdfBlend::Calibrated calibrated;
    if (process.space=="rgb" || process.space=="cmyk")
        require(process.profile.isEmpty() && n==(process.space=="rgb" ? 3 : 4));
    else if (process.space.startsWith("cal:")) {
        calibrated=PdfBlend::Calibrated(process.space);require(n==3 && calibrated.channels==3 && process.profile.isEmpty());
    } else {
        require(process.profile.size()>=128 && process.profile.size()<=16*1024*1024
            && process.space==PdfBlend::profileId(process.profile));
        const auto handle=cmsOpenProfileFromMem(process.profile.constData(),process.profile.size());
        require(handle);const auto family=cmsGetColorSpace(handle);cmsCloseProfile(handle);
        require(family==(n==3 ? cmsSigRgbData : cmsSigCmykData));
    }
    // All descriptor validation precedes creation of indirect PDF objects.
    const auto array=[](const auto &values,int length) {
        auto out=O::newArray();for (int i=0;i<length;++i) out.appendItem(O::newReal(values[i],17));return out;
    };
    O alternateSpace;
    if (process.space=="rgb" || process.space=="cmyk") alternateSpace=O::newName(n==3 ? "/DeviceRGB" : "/DeviceCMYK");
    else if (calibrated.channels) {
        auto properties=O::newDictionary();properties.replaceKey("/WhitePoint",array(calibrated.white,3));
        properties.replaceKey("/BlackPoint",array(calibrated.black,3));properties.replaceKey("/Gamma",array(calibrated.gamma,3));
        properties.replaceKey("/Matrix",array(calibrated.matrix,9));
        alternateSpace=O::newArray({O::newName("/CalRGB"),properties});
    } else {
        auto profile=pdf.newStream(process.profile.toStdString());profile.getDict().replaceKey("/N",O::newInteger(n));
        profile.getDict().replaceKey("/Alternate",O::newName(n==3 ? "/DeviceRGB" : "/DeviceCMYK"));
        alternateSpace=O::newArray({O::newName("/ICCBased"),profile});
    }
    auto names=O::newArray(),components=O::newArray(),domain=O::newArray(),range=O::newArray(),colorants=O::newDictionary();
    for (int i=0;i<count;++i) {
        auto name=O::newName('/'+paint.names[i].toStdString());names.appendItem(name);
        if (i<n) components.appendItem(name);
        domain.appendItem(O::newInteger(0));domain.appendItem(O::newInteger(1));
    }
    for (int i=0;i<n;++i) {range.appendItem(O::newInteger(0));range.appendItem(O::newInteger(1));}
    const std::array<double,4> paper=n==3 ? std::array<double,4>{1,1,1,0} : std::array<double,4>{};
    for (int k=0;k<process.inkBases.size();++k) {
        auto function=O::newDictionary();function.replaceKey("/FunctionType",O::newInteger(2));
        function.replaceKey("/Domain",O::parse("[0 1]"));function.replaceKey("/Range",range);
        function.replaceKey("/C0",array(paper,n));function.replaceKey("/C1",array(process.inkBases[k],n));
        function.replaceKey("/N",O::newInteger(1));
        const std::string name='/'+paint.names[n+k].toStdString();
        colorants.replaceKey(name,O::newArray({O::newName("/Separation"),O::newName(name),alternateSpace,function}));
    }
    // Keep original inputs on the stack while computing each output channel.
    // RGB multiplies light transmission; CMYK multiplies its complement.
    // Every ink's coverage is independent of process values and of alpha.
    std::string program="{ ";
    for (int c=0;c<n;++c) {
        program+=std::to_string(count-1)+" index ";
        if (n==4) program+="1 exch sub ";
        for (int k=0;k<process.inkBases.size();++k) {
            const double factor=n==3 ? 1-process.inkBases[k][c] : process.inkBases[k][c];
            program+=std::to_string(count+c-n-k)+" index "+QString::number(factor,'f',17).toStdString()+" mul 1 exch sub mul ";
        }
        if (n==4) program+="1 exch sub ";
    }
    program+=std::to_string(count+n)+" "+std::to_string(n)+" roll ";
    for (int i=0;i<count;++i) program+="pop ";
    program+="}";
    auto function=pdf.newStream(program);function.getDict().replaceKey("/FunctionType",O::newInteger(4));
    function.getDict().replaceKey("/Domain",domain);function.getDict().replaceKey("/Range",range);
    auto attrs=O::newDictionary(),processMap=O::newDictionary();attrs.replaceKey("/Subtype",O::newName("/NChannel"));
    attrs.replaceKey("/Colorants",colorants);processMap.replaceKey("/ColorSpace",alternateSpace);processMap.replaceKey("/Components",components);
    attrs.replaceKey("/Process",processMap);
    return O::newArray({O::newName("/DeviceN"),names,alternateSpace,function,attrs});
}
QString capture(O space, O resources, QString *error) {
    try {
        require(space.isArray() && (space.getArrayNItems() == 4 || space.getArrayNItems() == 5) &&
                space.getArrayItem(0).isNameAndEquals("/DeviceN"));
        Alternates alternates;
        auto normalized = space.shallowCopy();
        normalized.setArrayItem(2, alternate(space.getArrayItem(2), resources, alternates));
        if (normalized.getArrayNItems() == 5 && normalized.getArrayItem(4).isDictionary()) {
            auto attrs = normalized.getArrayItem(4).shallowCopy();
            if (attrs.getKey("/Colorants").isDictionary()) {
                auto original = attrs.getKey("/Colorants"), colorants = O::newDictionary();
                for (const auto &key : original.getKeys()) {
                    auto ink = original.getKey(key);
                    require(ink.isArray() && ink.getArrayNItems() == 4 &&
                            ink.getArrayItem(0).isNameAndEquals("/Separation"));
                    ink = ink.shallowCopy();
                    ink.setArrayItem(2, alternate(ink.getArrayItem(2), resources, alternates));
                    colorants.replaceKey(key, ink);
                }
                attrs.replaceKey("/Colorants", colorants);
            }
            if (attrs.getKey("/Process").isDictionary()) {
                auto process = attrs.getKey("/Process").shallowCopy();
                const auto processSpace = alternate(process.getKey("/ColorSpace"), resources, alternates);
                // An ICC CMYK process keeps its own profile. Other families
                // are not ink amounts and stay on the alternate preview.
                if (!processSpace.isNameAndEquals("/DeviceCMYK")) {
                    require(processSpace.isArray() && processSpace.getArrayItem(0).isNameAndEquals("/ICCBased"));
                    auto profile = processSpace.getArrayItem(1);
                    require(profile.getDict().getKey("/N").isInteger() && profile.getDict().getKey("/N").getIntValue() == 4);
                    Bytes bytes(byteLimit);
                    require(profile.pipeStreamData(&bytes, nullptr, 0, qpdf_dl_generalized, true) && bytes.bytes.size() >= 128);
                    auto handle = cmsOpenProfileFromMem(bytes.bytes.constData(), cmsUInt32Number(bytes.bytes.size()));
                    require(handle);
                    const bool cmyk = cmsGetColorSpace(handle) == cmsSigCmykData;
                    cmsCloseProfile(handle);
                    require(cmyk);
                }
                const auto components = process.getKey("/Components");
                require(components.isArray() && components.getArrayNItems() == 4);
                const char *processNames[] = {"/Cyan", "/Magenta", "/Yellow", "/Black"};
                for (int i = 0; i < 4; ++i)
                    require(components.getArrayItem(i).isNameAndEquals(processNames[i]));
                process.replaceKey("/ColorSpace", processSpace);
                attrs.replaceKey("/Process", process);
            }
            normalized.setArrayItem(4, attrs);
        }
        Budget budget;
        budget.shared = true;
        const auto root = copy(normalized, budget);
        QJsonObject object;
        if (budget.sharedReferences) {
            // A shared ICC profile or tint function is stored and decoded once.
            // Existing byte, depth and object limits still apply to the graph.
            object = QJsonObject{{"v", 2}, {"space", root}, {"streams", budget.streams}};
        } else {
            Budget legacy;
            object = QJsonObject{{"v", 1}, {"space", copy(normalized, legacy)}};
        }
        require(!originalNames(object).isEmpty());
        const auto data = encode(object);
        require(data.size() <= encodedLimit);
        return data;
    } catch (const std::exception &e) {
        if (error)
            *error = QString::fromUtf8(e.what());
        return {};
    }
}
bool deviceProcess(const QString &encoded) {
    const auto root = decode(encoded).value("space").toArray();
    if (root.size() != 5)
        return true;
    const auto process = root[4].toObject().value("dict").toObject().value("/Process");
    if (process.isNull() || process.isUndefined())
        return true;
    const auto space = process.toObject().value("dict").toObject().value("/ColorSpace").toObject();
    return space.value("name").toString() == QLatin1String("/DeviceCMYK");
}
QString id(const QString &encoded) {
    return "pdfdevicen-" +
           QString::fromLatin1(
               QCryptographicHash::hash(encoded.toLatin1(), QCryptographicHash::Sha256).toHex());
}
QString definition(const QString &encoded) {
    return QStringLiteral("<omavector:pdf-devicen id=\"%1\" data=\"%2\"/>").arg(id(encoded), encoded);
}
QMap<QString, QString> definitions(const QString &xml) {
    QMap<QString, QString> out;
    qsizetype total = 0;
    QXmlStreamReader reader("<defs xmlns:omavector=\"https://omavector.app/ns\">" + xml + "</defs>");
    while (!reader.atEnd()) {
        reader.readNext();
        if (!reader.isStartElement() || reader.namespaceUri()!=QLatin1String("https://omavector.app/ns") || reader.name() != QLatin1String("pdf-devicen"))
            continue;
        const QString data = reader.attributes().value("data").toString(),
                      name = reader.attributes().value("id").toString();
        if (out.size() >= 64 || data.size() > encodedLimit || total + data.size() > 32 * 1024 * 1024)
            continue;
        total += data.size();
        if (name == id(data) && !originalNames(decode(data)).isEmpty())
            out.insert(name, data);
    }
    return out;
}
O restore(QPDF &pdf, const QString &encoded, const QStringList &names) {
    const auto object = decode(encoded);
    const auto original = originalNames(object);
    QJsonArray check;
    for (const auto &name : names)
        check.append(name);
    require(!original.isEmpty() && original.size() == names.size() && nameArray(check) == names);
    Budget budget;
    budget.shared = object.value("v").toInt() == 2;
    if (budget.shared) {
        budget.streams = object.value("streams").toArray();
        budget.restoredStreams.resize(budget.streams.size());
        budget.streamStates = QList<int>(budget.streams.size(), 0);
    }
    auto space = rebuild(pdf, object.value("space"), budget);
    require(std::all_of(budget.streamStates.cbegin(), budget.streamStates.cend(), [](int state) { return state == 2; }));
    O renamed = O::newArray();
    for (const auto &name : names)
        renamed.appendItem(O::newName('/' + name.toStdString()));
    space.setArrayItem(1, renamed);
    if (space.getArrayNItems() == 5) {
        auto attrs = space.getArrayItem(4);
        if (attrs.isDictionary()) {
            auto colorants = attrs.getKey("/Colorants");
            if (colorants.isDictionary()) {
                O next = O::newDictionary();
                for (int i = 0; i < original.size(); ++i) {
                    auto ink = colorants.getKey('/' + original[i].toStdString());
                    if (ink.isNull())
                        continue;
                    if (ink.isArray() && ink.getArrayNItems() == 4 &&
                        ink.getArrayItem(0).isNameAndEquals("/Separation"))
                        ink.setArrayItem(1, O::newName('/' + names[i].toStdString()));
                    next.replaceKey('/' + names[i].toStdString(), ink);
                }
                attrs.replaceKey("/Colorants", next);
            }
            // Process.Components maps the same names to natural process
            // channels. Keep absent CMYK components while renaming those used.
            auto process = attrs.getKey("/Process");
            if (process.isDictionary()) {
                auto components = process.getKey("/Components");
                if (components.isArray())
                    for (int j = 0; j < components.getArrayNItems(); ++j) {
                        auto item = components.getArrayItem(j);
                        if (!item.isName()) continue;
                        const int i = original.indexOf(QString::fromStdString(item.getName()).mid(1));
                        if (i >= 0) components.setArrayItem(j, O::newName('/' + names[i].toStdString()));
                    }
            }
            // Name-indexed mixing hints must follow the same rename.
            auto hints = attrs.getKey("/MixingHints");
            if (hints.isDictionary())
                for (const auto *key : {"/Solidities", "/DotGain"}) {
                    auto old = hints.getKey(key);
                    if (!old.isDictionary())
                        continue;
                    auto next = O::newDictionary();
                    for (int i = 0; i < original.size(); ++i)
                        if (old.hasKey('/' + original[i].toStdString()))
                            next.replaceKey('/' + names[i].toStdString(),
                                            old.getKey('/' + original[i].toStdString()));
                    hints.replaceKey(key, next);
                }
            if (hints.isDictionary()) {
                auto order = hints.getKey("/PrintingOrder");
                if (order.isArray())
                    for (int j = 0; j < order.getArrayNItems(); ++j) {
                        auto item = order.getArrayItem(j);
                        if (!item.isName())
                            continue;
                        const int i = original.indexOf(QString::fromStdString(item.getName()).mid(1));
                        if (i >= 0)
                            order.setArrayItem(j, O::newName('/' + names[i].toStdString()));
                    }
            }
        }
    }
    return space;
}
QString attach(const QString &source, const QString &definition, const QStringList &names,
               const QList<QList<double>> &samples) {
    auto object = decode(source);
    if (object.isEmpty() || definition.isEmpty() || names.isEmpty() || samples.isEmpty())
        return source;
    QJsonArray colorants, rows;
    for (const auto &name : names)
        colorants.append(name);
    for (const auto &sample : samples) {
        QJsonArray row;
        for (double v : sample)
            row.append(std::isfinite(v) ? std::clamp(v, 0., 1.) : 0);
        rows.append(row);
    }
    object["deviceN"] = definition;
    object["colorants"] = colorants;
    object["inkSamples"] = rows;
    return encode(object);
}
QStringList names(const QString &source) {
    const auto object = decode(source, 128 * 1024 * 1024);
    return object.value("v").toInt() == 1 ? nameArray(object.value("colorants").toArray()) : QStringList();
}
ImageData image(const Node *node, const QSize &requested) {
    if (!node || node->type != NodeType::Image || !node->href.startsWith("data:image/"))
        return {};
    const auto object = decode(node->extraAttrs.value("omavector:pdf-image-source"), 128 * 1024 * 1024);
    ImageData out;
    out.names = nameArray(object.value("colorants").toArray());
    out.definition = object.value("deviceN").toString();
    if (object.value("v").toInt() != 1 || out.names.isEmpty() || !out.definition.startsWith("pdfdevicen-"))
        return {};
    const auto payload = QByteArray::fromBase64(node->href.mid(node->href.indexOf(',') + 1).toLatin1());
    if (object.value("preview").toString() !=
        QString::fromLatin1(QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex()))
        return {};
    QBuffer preview;
    preview.setData(payload);
    preview.open(QIODevice::ReadOnly);
    QImageReader previewReader(&preview, "png");
    const QSize size = previewReader.size();
    if (size.isEmpty() || (!requested.isEmpty() && requested != size) ||
        qint64(size.width()) * size.height() > 32 * 1024 * 1024)
        return {};
    if (object.value("stencil").toBool()) {
        const auto rows = object.value("inkSamples").toArray();
        if (rows.size() != 1)
            return {};
        const auto row = rows[0].toArray();
        if (row.size() != out.names.size())
            return {};
        for (const auto &value : row) {
            const double t = value.toDouble(NAN);
            if (!std::isfinite(t) || t < 0 || t > 1)
                return {};
            out.solid.append(t);
        }
    } else {
        const auto planes = object.value("inkPlanes").toArray();
        if (planes.size() != out.names.size() ||
            qint64(size.width()) * size.height() * planes.size() > 128 * 1024 * 1024)
            return {};
        for (const auto &value : planes) {
            const auto bytes = QByteArray::fromBase64Encoding(value.toString().toLatin1(),
                                                              QByteArray::AbortOnBase64DecodingErrors);
            if (!bytes)
                return {};
            QBuffer buffer;
            buffer.setData(bytes.decoded);
            buffer.open(QIODevice::ReadOnly);
            QImageReader reader(&buffer, "png");
            if (reader.size() != size)
                return {};
            const QImage plane = reader.read();
            if (plane.isNull() || plane.format() != QImage::Format_Grayscale16)
                return {};
            out.planes.append(plane);
        }
    }
    return out.valid() ? out : ImageData();
}
PaintData paint(const Paint &paint) {
    const auto object = decode(paint.pdfSource);
    PaintData out;
    out.names = names(paint.pdfSource);
    out.definition = object.value("deviceN").toString();
    if (out.names.isEmpty() || !out.definition.startsWith("pdfdevicen-"))
        return {};
    QList<QColor> colors;
    if (paint.kind == Paint::Color)
        colors.append(paint.inkColor());
    else if (paint.isGradient())
        for (const auto &stop : paint.stops)
            colors.append(stop.color);
    else if (paint.isMesh())
        for (const auto &corner : paint.mesh.colorSource().corners)
            colors.append(corner.color);
    const auto snapshots = object.value("samples").toArray(), rows = object.value("inkSamples").toArray();
    if (colors.isEmpty() || colors.size() > 4096 || snapshots.size() != colors.size() ||
        rows.size() != colors.size())
        return {};
    for (int i = 0; i < colors.size(); ++i) {
        const auto snapshot = snapshots[i].toArray();
        const QColor saved(snapshot.isEmpty() ? QString() : snapshot[0].toString());
        const auto &c = colors[i];
        if (!saved.isValid() || saved.redF() != c.redF() || saved.greenF() != c.greenF() ||
            saved.blueF() != c.blueF())
            return {};
        const auto row = rows[i].toArray();
        if (row.size() != out.names.size())
            return {};
        QList<double> values;
        for (const auto &value : row) {
            const double t = value.toDouble(NAN);
            if (!std::isfinite(t) || t < 0 || t > 1)
                return {};
            values.append(t);
        }
        out.samples.append(values);
    }
    return out;
}
QString rename(const QString &source, const QString &before, const QString &after) {
    auto object = decode(source, 128 * 1024 * 1024);
    auto values = object.value("colorants").toArray();
    bool changed = false;
    for (int i = 0; i < values.size(); ++i)
        if (values[i].toString() == before) {
            values[i] = after;
            changed = true;
        }
    if (!changed)
        return source;
    object["colorants"] = values;
    return encode(object);
}
} // namespace PdfDeviceN
