#include "aitext.h"
#include "atecodec.h"
#include "document.h"
#include "node.h"
#include "printpdf.h"
#include "pdfblend.h"
#include "textlayout.h"
#include <QFile>
#include <QMetaType>
#include <QRawFont>
#include <QRegularExpression>
#include <QSet>
#include <QUuid>
#include <array>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace AiText {
namespace {
using Value = AteCodec::Node;
using Model = AteCodec::Document;
void require(bool condition, const QString &message) {
    if (!condition) throw std::runtime_error(message.toStdString());
}
Value &key(Value &v, const char *name) {
    Value *p = v.get(name); require(p, QStringLiteral("Missing native text field %1").arg(name)); return *p;
}
Value &at(Value &v, int i) {
    Value *p = v.at(i); require(p, QStringLiteral("Missing native text resource %1").arg(i)); return *p;
}
Value dictionary(std::initializer_list<std::pair<QByteArray, Value>> entries) {
    Value result = Value::dictionary(); QString error;
    for (const auto &entry : entries) require(result.set(entry.first, entry.second, &error), error);
    return result;
}
Value array(std::initializer_list<Value> entries) {
    Value result = Value::array(); QString error;
    for (const auto &entry : entries) require(result.append(entry, &error), error);
    return result;
}
QByteArray nativeNumberSpelling(double number) { return QByteArray::number(number, 'f', 5); }
bool nativeNumber(double number, bool percentage = false) {
    const double encoded = percentage ? number / 100 : number;
    if (!std::isfinite(encoded) || std::abs(encoded) > 1000000) return false;
    bool ok = false; const double decoded = nativeNumberSpelling(encoded).toDouble(&ok);
    return ok && (percentage ? decoded * 100 : decoded) == number;
}
Value real(double n) {
    // A 17-digit spelling can be split into extra operands; ATE numbers
    // use five fractional digits. Retained resource spelling is untouched.
    require(std::isfinite(n) && std::abs(n) <= 1000000, QStringLiteral("Native text number exceeds its supported range"));
    Model scalar; QString error;
    require(AteCodec::parse("/v " + nativeNumberSpelling(n), &scalar, &error), error);
    return key(scalar.root(), "v");
}
Value name(const QByteArray &n) {
    auto v = Value::name(n); require(v.has_value(), QStringLiteral("Invalid native text name")); return *v;
}
QByteArray utf16(const QString &s) {
    QByteArray bytes("\xfe\xff", 2); bytes.reserve(2 + s.size() * 2);
    for (QChar c : s) { bytes += char(c.unicode() >> 8); bytes += char(c.unicode()); }
    return bytes;
}
QString fromUtf16(const QByteArray &bytes) {
    QString result;
    if (!bytes.startsWith(QByteArray("\xfe\xff", 2)) || bytes.size() % 2) return result;
    for (qsizetype i = 2; i < bytes.size(); i += 2) result += QChar((uchar(bytes[i]) << 8) | uchar(bytes[i + 1]));
    return result;
}
QByteArray uuid() { return QUuid::createUuid().toString(QUuid::WithoutBraces).toLatin1(); }
Model resource(const QString &path) {
    QFile file(QStringLiteral(":/illustrator-text/") + path + QStringLiteral(".ate"));
    require(file.open(QIODevice::ReadOnly), QStringLiteral("Native text resource is unavailable: %1").arg(path));
    Model model; QString error;
    require(AteCodec::parse(file.readAll(), &model, &error), error); return model;
}
struct Resources {
    Model primary = resource("point");
    Model undo = resource("undo");
    std::array<Model, 6> seeds{resource("point"), resource("point-alternate"),
        resource("area"), resource("area-alternate"), resource("path"), resource("path-alternate")};
};
const Resources &resources() { static const Resources data; return data; }
QRawFont fontFor(const TextData &text) { return QRawFont::fromFont(text.font()); }
QString fontName(const TextData &text) {
    QString name=QString::fromLatin1(PrintPdf::fontPostScriptName(fontFor(text)));
    if(text.embeddedFonts.contains(EmbeddedFont::key(text.family,text.weight,text.italic)))
        name.remove(QRegularExpression(QStringLiteral("^(?:[A-Z]{6}\\+)+")));
    return name;
}
bool translationOnly(const QTransform &t) {
    return t.isAffine() && std::abs(t.m11()-1) < 1e-8 && std::abs(t.m22()-1) < 1e-8
        && std::abs(t.m12()) < 1e-8 && std::abs(t.m21()) < 1e-8;
}
struct Span { QString text; QVariantMap props; int start = 0; };
QList<Span> spans(const TextData &text) {
    QList<Span> result; qsizetype run=0;
    for (int i=0;i<text.text.size();++i) {
        while (run<text.runs.size() && i>=text.runs[run].start+text.runs[run].length) ++run;
        const QVariantMap props=run<text.runs.size() && i>=text.runs[run].start ? text.runs[run].props : QVariantMap();
        QChar c=text.text[i];
        if(c=='\r' && i+1<text.text.size() && text.text[i+1]=='\n') ++i;
        if(c=='\n') c='\r';
        if(c==QChar(0x2028)) c=QChar(3);
        if(result.isEmpty() || result.last().props!=props) result.append({{},props,i});
        result.last().text+=c;
    }
    const auto terminal=text.terminalCharacterProps();
    if(result.isEmpty() || result.last().props!=terminal) result.append({{},terminal,int(text.text.size())});
    result.last().text+='\r';
    return result;
}
TextData spanStyle(const TextData &base, const Span &span) {
    TextData result=base; result.runs.clear(); result.text=span.text;
    const auto &p=span.props;
    if(p.contains("family")) result.family=p.value("family").toString();
    if(p.contains("size")) result.size=p.value("size").toDouble();
    if(p.contains("weight")) result.weight=p.value("weight").toInt();
    if(p.contains("italic")) result.italic=p.value("italic").toBool();
    if(p.contains("tracking")) result.letterSpacing=p.value("tracking").toDouble();
    result.baselineShift+=p.value("baselineShift",0).toDouble();
    if(p.contains("decoration")) result.decoration=p.value("decoration").toString();
    result.autoLeading=base.autoLeadingAt(span.start);
    result.lineHeight=base.storedLeadingAt(span.start);
    const auto characterScale=base.characterScaleAt(span.start);
    result.characterScaleX=characterScale.x();result.characterScaleY=characterScale.y();
    result.features=base.featuresFor(p);
    return result;
}
Paint spanPaint(const Paint &base,const QVariantMap &props) {
    return TextLayout::runPaint(base,props.contains("fill")?QColor(props.value("fill").toString()):QColor(),props.value("fillSource").toString());
}
bool booleanOpenTypeTag(const QString &tag) {
    return std::any_of(openTypeFlags.cbegin(), openTypeFlags.cend(), [&](const auto &flag) {
        return tag==QLatin1String(flag.tag) || (*flag.pairedTag && tag==QLatin1String(flag.pairedTag));
    });
}
QString propsProblem(const QVariantMap &props) {
    for(auto it=props.cbegin();it!=props.cend();++it) {
        const auto &key=it.key(); const auto &value=it.value();
        if(key=="features") {
            if(value.metaType().id()!=QMetaType::QVariantMap)return QStringLiteral("invalid OpenType character style");
            const auto features=value.toMap();
            for(auto feature=features.cbegin();feature!=features.cend();++feature) {
                const auto &v=feature.value();
                if(!booleanOpenTypeTag(feature.key())
                    || (v.metaType().id()!=QMetaType::Int && v.metaType().id()!=QMetaType::LongLong && v.metaType().id()!=QMetaType::Double)
                    || (v.toDouble()!=0 && v.toDouble()!=1))return QStringLiteral("unsupported OpenType character style");
            }
        } else if(key=="italic" || key=="autoLeading") {
            if(value.metaType().id()!=QMetaType::Bool) return QStringLiteral("invalid Boolean character style");
        } else if(key=="characterScaleX" || key=="characterScaleY") {
            if(!TextData::validCharacterScale(value)) return QStringLiteral("invalid character scale");
        } else if(key=="size" || key=="weight" || key=="tracking" || key=="baselineShift" || key=="leading") {
            switch(value.metaType().id()) {
            case QMetaType::Int: case QMetaType::UInt: case QMetaType::LongLong: case QMetaType::ULongLong:
            case QMetaType::Float: case QMetaType::Double: break;
            default: return QStringLiteral("invalid numeric character style");
            }
            const double number=value.toDouble();
            if(!std::isfinite(number) || (key=="weight" && (number<1 || number>1000 || number!=std::floor(number))))
                return QStringLiteral("invalid numeric character style");
        } else if(QStringList{"family","fill","fillSource","decoration"}.contains(key)) {
            if(value.metaType().id()!=QMetaType::QString) return QStringLiteral("invalid string character style");
        } else return QStringLiteral("advanced mixed character formatting");
    }
    if(props.contains("fill") && !QColor(props.value("fill").toString()).isValid()) return QStringLiteral("invalid text fill");
    return {};
}
QString quantizedCharacterNumbersProblem(const TextData &text) {
    for (qreal percent : {text.characterScaleX, text.characterScaleY}) {
        if (!TextData::validCharacterScale(percent)) return QStringLiteral("invalid character scale");
        if (!nativeNumber(percent, true))
            return QStringLiteral("character scale precision beyond native text encoding");
    }
    if (!std::isfinite(text.size) || text.size <= 0 || !std::isfinite(text.letterSpacing))
        return QStringLiteral("invalid character size or spacing");
    const double tracking = text.letterSpacing / text.size * 1000;
    if (!std::isfinite(tracking) || std::abs(tracking) > 1000000)
        return QStringLiteral("fractional or extreme Illustrator tracking");
    // Field 8 is an integer thousandth-em count. Match the reader's
    // multiplication order: a tolerance on the count admits silent changes
    // in document-unit spacing, including a small nonzero value becoming zero.
    if (text.size * std::round(tracking) / 1000 != text.letterSpacing)
        return QStringLiteral("tracking numeric precision beyond integer native text encoding");
    return {};
}
QString spanProblem(const TextData &text,const Paint &paint,const Document &document,bool profiled) {
    for (const auto &flag:openTypeFlags) {
        if(*flag.pairedTag && text.features.value(QLatin1String(flag.tag),flag.defaultValue)
            !=text.features.value(QLatin1String(flag.pairedTag),flag.defaultValue))
            return QStringLiteral("independently controlled OpenType ligature or swash tags");
    }
    const QString quantizedProblem = quantizedCharacterNumbersProblem(text);
    if (!quantizedProblem.isEmpty()) return quantizedProblem;
    if(!std::isfinite(text.size) || text.size<=0 || text.size>10000 || !std::isfinite(text.letterSpacing)
        || std::abs(text.letterSpacing)>10000 || !std::isfinite(text.baselineShift) || std::abs(text.baselineShift)>10000)
        return QStringLiteral("invalid character size, spacing or baseline");
    if(!std::isfinite(text.lineHeight) || text.lineHeight<0 || text.lineHeight>100000
        || (!text.autoLeading.value_or(text.lineHeight<=0) && text.lineHeight<=0))
        return QStringLiteral("invalid character leading");
    for(const QString &part:text.decoration.split(' ',Qt::SkipEmptyParts))
        if(part!="none" && part!="underline" && part!="line-through") return QStringLiteral("unsupported text decoration");
    if(paint.kind!=Paint::Color || !paint.color.isValid() || paint.color.alpha()!=255 || !paint.global.isEmpty() || paint.overprint || paint.opacity!=1)
        return QStringLiteral("text ink or transparency instructions");
    if(!profiled && !paint.pdfSource.isEmpty() && !PdfBlend::sourceRgb(paint,nullptr,document.defsXml)) return QStringLiteral("original text colour components");
    const QRawFont font=fontFor(text); const QString ps=fontName(text);
    const auto embedded=text.embeddedFonts.value(EmbeddedFont::key(text.family,text.weight,text.italic));
    const QString expectedFamily=embedded?embedded->family():text.family;
    if (!font.isValid() || !QRegularExpression(QStringLiteral("^[A-Za-z0-9_.-]{1,127}$")).match(ps).hasMatch()
        || !font.fontTable("fvar").isEmpty() || font.familyName().compare(expectedFamily,Qt::CaseInsensitive)!=0)
        return QStringLiteral("unresolved or variable text fonts");
    if (font.weight()!=text.weight || (font.style()!=QFont::StyleNormal)!=text.italic)
        return QStringLiteral("synthesized text font styles");
    QString characters=text.text; characters.remove('\n'); characters.remove('\r'); characters.remove(QChar(3)); characters.remove(QChar(0x2028));
    for (quint32 glyph:font.glyphIndexesForString(characters)) if (!glyph) return QStringLiteral("text requiring substitute glyph fonts");
    return {};
}
using Cubic = std::array<QPointF, 4>;
QList<Cubic> cubics(const QPainterPath &path) {
    QList<Cubic> result; QPointF current; bool started = false;
    for (int i = 0; i < path.elementCount(); ++i) {
        const auto p = path.elementAt(i); const QPointF point(p.x, p.y);
        if (p.isMoveTo()) { if (started) return {}; started = true; current = point; }
        else if (p.isLineTo()) { result.append({current, current, point, point}); current = point; }
        else if (p.isCurveTo() && i+2 < path.elementCount()) {
            const auto b = path.elementAt(++i), c = path.elementAt(++i);
            result.append({current, point, QPointF(b.x,b.y), QPointF(c.x,c.y)}); current = {c.x,c.y};
        } else return {};
        if (result.size() > 1024) return {};
    }
    return result;
}
double rangeStart(const QList<Cubic> &segments, double fraction) {
    QList<QPainterPath> paths; double length = 0;
    for (const Cubic &s : segments) {
        QPainterPath p(s[0]); p.cubicTo(s[1],s[2],s[3]); length += p.length(); paths << p;
    }
    double remaining = fraction*length;
    for (qsizetype i=0; i<paths.size(); ++i) {
        const double n=paths[i].length();
        if (remaining <= n || i+1==paths.size()) return double(i)+paths[i].percentAtLength(std::clamp(remaining,0.,n));
        remaining -= n;
    }
    return 0;
}
QString encoded(const QByteArray &bytes) {
    QByteArray ascii; ascii.reserve((bytes.size()+3)/4*5+2);
    for (qsizetype i=0;i<bytes.size();i+=4) {
        quint32 v=0; const int count=int(std::min<qsizetype>(4,bytes.size()-i));
        for (int j=0;j<4;++j) v=(v<<8)|(j<count?uchar(bytes[i+j]):0);
        char digits[5]; for(int j=4;j>=0;--j) { digits[j]=char(33+v%85); v/=85; }
        ascii.append(digits,count+1);
    }
    QString result;
    for (qsizetype i=0;i<ascii.size();i+=100) result += QLatin1Char('%')+QString::fromLatin1(ascii.mid(i,100))+QLatin1Char('\n');
    // Illustrator requires the ASCII85 terminator on one comment line; it
    // must not straddle the wrapping boundary.
    return result + QStringLiteral("%~>\n");
}
QByteArray serialize(const Model &model) {
    QByteArray result; QString error;
    require(AteCodec::serialize(model,&result,&error),error); return result;
}
Value paragraphProperties(const ParagraphStyles::Properties &properties) {
    Value result = Value::dictionary(); QString error;
    const auto put = [&](const char *field, Value value) { require(result.set(field, value, &error), error); };
    const auto &layout = properties.layout;
    if (layout.align) {
        const QString &a = *layout.align;
        put("0", Value::integer(a == "right" ? 1 : a == "center" ? 2 : a == "justify" ? 3 : 0));
    }
    if (layout.indentFirst) put("1", real(*layout.indentFirst));
    if (layout.indentLeft) put("2", real(*layout.indentLeft));
    if (layout.indentRight) put("3", real(*layout.indentRight));
    if (layout.spaceBefore) put("4", real(*layout.spaceBefore));
    if (layout.spaceAfter) put("5", real(*layout.spaceAfter));
    if (properties.configuration) put("6", Value::integer(int(*properties.configuration)));
    if (layout.autoLeadingPercent) put("7", real(*layout.autoLeadingPercent / 100));
    if (layout.leadingType) put("8", Value::integer(1 - *layout.leadingType));
    if (properties.hyphenate) put("9", Value::boolean(*properties.hyphenate));
    return result;
}
Value paragraphBaselineProperties(ParagraphStyles::NativeBaseline baseline,
                                  const ParagraphStyles::Properties &properties) {
    Model seed = resources().primary;
    const Value &canonical = key(key(seed.root(), "1"), "3");
    Value result = Value::dictionary(); QString error;
    for (qsizetype i = 0; i < canonical.size(); ++i) {
        const QByteArray field = canonical.key(i);
        if (field.size() == 1 && field[0] >= '0' && field[0] <= '9') continue;
        if ((baseline == ParagraphStyles::NativeBaseline::EmptyArtworkLegacy || baseline == ParagraphStyles::NativeBaseline::LegacyArtwork
             || baseline == ParagraphStyles::NativeBaseline::PointTextLegacy)
            && (field == "41" || field == "47" || field == "48")) continue;
        if ((baseline == ParagraphStyles::NativeBaseline::LegacyText || baseline == ParagraphStyles::NativeBaseline::LegacyEffectText) && (field == "47" || field == "48")) continue;
        require(result.set(field, *canonical.value(i), &error), error);
    }
    if (ParagraphStyles::inactiveArtworkBaseline(baseline)) {
        // Fixed independent empty-artwork form, never an arbitrary source
        // dictionary and never an assertion about these fields' semantics.
        require(result.set("23", Value::boolean(baseline != ParagraphStyles::NativeBaseline::LegacyArtwork), &error), error);
        require(result.set("32", Value::dictionary(), &error), error);
        require(result.set("34", Value::integer(baseline == ParagraphStyles::NativeBaseline::LegacyArtwork ? 0 : 7), &error), error);
    }
    else if (baseline == ParagraphStyles::NativeBaseline::PointTextTenth) {
        require(result.set("14", real(3.6), &error), error);
        require(result.set("16", real(.05), &error), error);
        require(result.set("31", real(3.6), &error), error);
    }
    else if (baseline == ParagraphStyles::NativeBaseline::LegacyText || baseline == ParagraphStyles::NativeBaseline::LegacyEffectText) {
        Value nested = Value::dictionary();
        if (baseline == ParagraphStyles::NativeBaseline::LegacyText) require(nested.set("38", Value::integer(0), &error), error);
        require(result.set("32", nested, &error), error);
    }
    const Value authored = paragraphProperties(properties);
    for (qsizetype i = 0; i < authored.size(); ++i)
        require(result.set(authored.key(i), *authored.value(i), &error), error);
    return result;
}
bool primaryEmptyArtworkParagraphBaseline(const ParagraphStyles::Table &table) {
    const auto *profile = ParagraphStyles::profile(table, table.primaryProfileId);
    return profile && ParagraphStyles::inactiveArtworkBaseline(ParagraphStyles::normalBaseline(*profile));
}
bool nativeParagraphNumbers(const ParagraphStyles::Properties &properties) {
    // Check the actual encoder/decoder round trip. Percentage fields cross
    // the native ratio boundary too; preserving just the ratio is insufficient.
    const auto exact = [](const std::optional<double> &number, bool percentage = false) {
        return !number || nativeNumber(*number, percentage);
    };
    const auto &layout = properties.layout;
    return exact(layout.indentFirst) && exact(layout.indentLeft) && exact(layout.indentRight)
        && exact(layout.spaceBefore) && exact(layout.spaceAfter) && exact(layout.autoLeadingPercent, true);
}
bool nativeTextNumbers(const TextData &text) {
    // Other eligibility checks reject these sizes. Do not expand unbounded
    // malformed stories while performing the document resource preflight.
    if (text.text.size() > 65535 || text.runs.size() > 2048) return true;
    for (const auto &span : spans(text)) {
        const auto style = spanStyle(text, span);
        if (!nativeNumber(style.size) || !nativeNumber(style.lineHeight) || !nativeNumber(style.baselineShift)) return false;
    }
    if (text.kind == TextData::Point) {
        for (const int start : text.segmentStarts()) {
            const auto paragraph = text.paragraphStyleAt(start);
            for (const double value : {paragraph.indentFirst, paragraph.indentLeft, paragraph.indentRight,
                                      paragraph.spaceBefore, paragraph.spaceAfter})
                if (!nativeNumber(value)) return false;
            if (!nativeNumber(paragraph.autoLeadingPercent, true)) return false;
        }
    }
    return true;
}
template <typename Match>
bool anyNode(const Document &document, Match match) {
    QList<const Node *> pending{document.baseRoot(), document.root()}; QSet<const Node *> visited;
    for (const auto &entry : document.symbols) if (entry.content) pending.append(entry.content.get());
    for (const auto &entry : document.patterns) if (entry.content) pending.append(entry.content.get());
    for (const auto &entry : document.clips) if (entry.content) pending.append(entry.content.get());
    while (!pending.isEmpty()) {
        const auto *node = pending.takeLast();
        if (!node || visited.contains(node)) continue;
        require(visited.size() < 200000, QStringLiteral("Native text resource traversal exceeds node limit"));
        visited.insert(node);
        if (match(*node)) return true;
        for (const auto &child : node->children) pending.append(child.get());
    }
    return false;
}
template <typename Match>
bool anyText(const Document &document, Match match) {
    return anyNode(document, [&](const Node &node) { return node.type == NodeType::Text && match(node.text); });
}

bool containsText(const Document &document, bool nonpointOnly = false) {
    return anyText(document, [nonpointOnly](const TextData &text) { return !nonpointOnly || text.kind != TextData::Point; });
}
QString paragraphResourceProblem(const ParagraphStyles::Table &table) {
    const QString problem = ParagraphStyles::problem(table);
    if (!problem.isEmpty() || table.isEmpty()) return problem;
    const auto *primary = ParagraphStyles::profile(table, table.primaryProfileId);
    if (!primary) return QStringLiteral("missing primary paragraph profile");
    if (primary->nativeBaseline==ParagraphStyles::NativeBaseline::LegacyEffectText)
        return QStringLiteral("alternate text paragraph provenance requires appearance export");
    for (const auto &profile : table.profiles)
        if (!nativeParagraphNumbers(profile.documentDefaults))
            return QStringLiteral("paragraph document defaults exceed native text numeric precision");
    for (const auto &resource : table.resources) {
        if (!nativeParagraphNumbers(resource.properties))
            return QStringLiteral("paragraph style values exceed native text numeric precision");
        const auto *profile = ParagraphStyles::profile(table, resource.profileId);
        if (!profile) return QStringLiteral("missing paragraph source profile");
        if (profile->nativeBaseline != primary->nativeBaseline
            || ParagraphStyles::normalBaseline(*profile) != ParagraphStyles::normalBaseline(*primary))
            return QStringLiteral("mixed native paragraph baselines");
        // One native inventory has only one distinguished Normal resource.
        // A foreign Normal with distinct provenance cannot become a sparse
        // parentless named resource without losing that provenance.
        if (profile->normalNativeBaseline && table.profiles.size() != 1)
            return QStringLiteral("multiple Normal paragraph baseline profiles");
        if (profile == primary) continue;
        if (resource.parentId && *resource.parentId == resource.id)
            return QStringLiteral("foreign self-parent paragraph resource");
        if (resource.parentId) continue;
        // Native output has one document-default dictionary. A foreign root
        // can retain its sparse definition only when omitted fields do not
        // change under that dictionary. Do not invent an extra base style.
        const auto source = ParagraphStyles::apply(ParagraphStyles::apply({}, profile->documentDefaults), resource.properties);
        const auto output = ParagraphStyles::apply(ParagraphStyles::apply({}, primary->documentDefaults), resource.properties);
        if (!(source == output)) return QStringLiteral("foreign sparse paragraph resource defaults");
    }
    if (ParagraphStyles::inactiveArtworkBaseline(primary->nativeBaseline)
        && (table.profiles.size() != 1 || table.resources.size() != 1))
        return QStringLiteral("multiple unused paragraph baseline profiles");
    return {};
}
}

QString documentFallbackReason(const Document &document) {
    if (!document.characterStyleResources.isEmpty() || !document.characterStyleResources.primaryProfileId.isEmpty()) return QStringLiteral("named character resources require native identity export");
    const auto &table = document.paragraphStyleResources;
    const QString problem = paragraphResourceProblem(table);
    if (!problem.isEmpty()) return problem;
    try {
        if (anyNode(document, [](const Node &node) { return node.text.hasNamedCharacterStyles(); }))
            return QStringLiteral("named character resources require native identity export");
        if (primaryEmptyArtworkParagraphBaseline(table) && containsText(document))
            return QStringLiteral("unused paragraph baseline cannot format text");
        const auto *profile = ParagraphStyles::profile(table, table.primaryProfileId);
        if (profile && ParagraphStyles::normalBaseline(*profile) == ParagraphStyles::NativeBaseline::PointTextTenth
            && containsText(document, true))
            return QStringLiteral("paragraph baseline cannot format area or path text");
        if (!table.isEmpty() && anyText(document, [](const TextData &text) {
                for (auto it = text.paragraphStyleBindings.cbegin(); it != text.paragraphStyleBindings.cend(); ++it)
                    if (it->local && !nativeParagraphNumbers(*it->local)) return true;
                return false;
            }))
            return QStringLiteral("paragraph local values exceed native text numeric precision");
        if (anyText(document, [](const TextData &text) { return !nativeTextNumbers(text); }))
            return QStringLiteral("text values exceed native text numeric precision");
        QString quantizedProblem;
        anyText(document, [&](const TextData &text) {
            if (text.text.size() > 65535 || text.runs.size() > 2048) return false;
            for (const auto &span : spans(text)) {
                quantizedProblem = quantizedCharacterNumbersProblem(spanStyle(text, span));
                if (!quantizedProblem.isEmpty()) return true;
            }
            return false;
        });
        if (!quantizedProblem.isEmpty()) return quantizedProblem;
    } catch (const std::exception &error) {
        return QString::fromUtf8(error.what());
    }
    return {};
}

QString fallbackReason(const Node &node, const Document &document, bool cmyk,
                       const PdfBlend::Colors *colors, const QString &space) {
    if (!document.characterStyleResources.isEmpty() || node.text.hasNamedCharacterStyles())
        return QStringLiteral("named character resources require native identity export");
    if (node.type != NodeType::Text) return {};
    const auto &t=node.text; const auto &s=node.style;
    const QString paragraphProblem = paragraphResourceProblem(document.paragraphStyleResources);
    if (!paragraphProblem.isEmpty()) return paragraphProblem;
    if (primaryEmptyArtworkParagraphBaseline(document.paragraphStyleResources))
        return QStringLiteral("unused paragraph baseline cannot format text");
    const auto *paragraphProfile = ParagraphStyles::profile(document.paragraphStyleResources, document.paragraphStyleResources.primaryProfileId);
    if (paragraphProfile && (ParagraphStyles::normalBaseline(*paragraphProfile) == ParagraphStyles::NativeBaseline::PointTextTenth
                             || ParagraphStyles::normalBaseline(*paragraphProfile) == ParagraphStyles::NativeBaseline::PointTextLegacy) && t.kind != TextData::Point)
        return QStringLiteral("paragraph baseline on area or path text");
    if (!t.paragraphStyleBindings.isEmpty()) {
        if (t.kind != TextData::Point) return QStringLiteral("named paragraph styles on area or path text");
        TextData bound = t; QString error;
        if (!ParagraphStyles::bind(bound, document.paragraphStyleResources, &error)) return error;
        if (bound.paragraphStyleBindings != t.paragraphStyleBindings) return QStringLiteral("unresolved named paragraph styles");
        for (auto it = bound.paragraphStyleBindings.cbegin(); it != bound.paragraphStyleBindings.cend(); ++it) {
            if (it->local && !nativeParagraphNumbers(*it->local))
                return QStringLiteral("paragraph local values exceed native text numeric precision");
            if (it->effective().hyphenate) return QStringLiteral("named paragraph hyphenation");
        }
    }
    if(!t.hasValidCharacterScales()) return QStringLiteral("invalid character scale");
    const QString scaleProblem=TextLayout::characterScaleProblem(t);
    if(!scaleProblem.isEmpty()) return scaleProblem;
    if (t.text.isEmpty() || t.text.size()>65535) return QStringLiteral("empty or very long text stories");
    if (!nativeTextNumbers(t)) return QStringLiteral("text values exceed native text numeric precision");
    if (t.vertical || !t.linkPrev.isEmpty() || !t.linkNext.isEmpty())
        return QStringLiteral("vertical or threaded text");
    for(auto feature=t.features.cbegin();feature!=t.features.cend();++feature)
        if(!booleanOpenTypeTag(feature.key()) || (feature.value()!=0 && feature.value()!=1))
            return QStringLiteral("unsupported OpenType character formatting");
    if (!t.svgPositions.isEmpty() || !t.axes.isEmpty() || (!t.transformCase.isEmpty() && t.transformCase!=QLatin1String("uppercase"))
        || !t.direction.isEmpty() || !t.language.isEmpty() || t.wordSpacing!=0)
        return QStringLiteral("advanced character formatting");
    if (t.hyphenate || !t.tabs.isEmpty() || !t.paragraphTabs.isEmpty()) return QStringLiteral("advanced paragraph formatting");
    if(t.kind!=TextData::Point && (t.indentLeft!=0 || t.indentRight!=0 || t.indentFirst!=0 || t.spaceBefore!=0 || t.spaceAfter!=0
        || !t.paragraphStyles.isEmpty() || t.autoLeading.has_value() || t.autoLeadingPercent!=120 || t.leadingType!=1))
        return QStringLiteral("advanced area or path text formatting");
    if (s.fill.kind!=Paint::Color || s.stroke.paint.kind!=Paint::None || !s.effects.isEmpty()
        || !s.fillEffects.isEmpty() || !s.extras.isEmpty() || node.brush.isValid()) return QStringLiteral("text appearance effects");
    if (cmyk && (!colors || !colors->hasSpace(space) || colors->channels(space)!=4))
        return QStringLiteral("the native text CMYK profile");
    if (!s.fill.color.isValid() || !s.fill.global.isEmpty() || s.fill.overprint
        || s.fill.opacity!=1 || s.fill.color.alpha()!=255) return QStringLiteral("text ink or transparency instructions");
    const bool profiled=colors && colors->hasSpace(space) && colors->channels(space)==(cmyk ? 4 : 3) && (cmyk || space!=QLatin1String("rgb"));
    if (!profiled && !s.fill.pdfSource.isEmpty() && !PdfBlend::sourceRgb(s.fill,nullptr,document.defsXml))
        return QStringLiteral("original text colour components");
    if (!std::isfinite(t.size) || t.size<=0 || t.size>10000 || !std::isfinite(t.lineHeight)
        || t.lineHeight<0 || t.lineHeight>100000 || !std::isfinite(t.letterSpacing) || std::abs(t.letterSpacing)>10000
        || t.scaleX!=100 || t.scaleY!=100) return QStringLiteral("text size or character scaling");
    for (qsizetype i=0;i<t.text.size();++i) {
        const QChar c=t.text[i];
        if ((c.unicode()<32 && c!='\n' && c!='\r') || (c==QChar(0x2028) && t.kind!=TextData::Point) || c==QChar(0x2029))
            return QStringLiteral("text control characters");
        if (c.isHighSurrogate()) { if (i+1>=t.text.size() || !t.text[++i].isLowSurrogate()) return QStringLiteral("invalid Unicode text"); }
        else if (c.isLowSurrogate()) return QStringLiteral("invalid Unicode text");
    }
    if (t.kind==TextData::OnPath && (t.text.contains('\n') || t.text.contains('\r')))
        return QStringLiteral("multiline path text");
    if (t.kind==TextData::Point) {
        if(t.text.contains('\r')) return QStringLiteral("noncanonical point text breaks");
        if(t.anchor!="start" && t.anchor!="middle" && t.anchor!="end") return QStringLiteral("point text alignment");
        const auto segments=t.segmentStarts();
        for(auto it=t.paragraphStyles.cbegin();it!=t.paragraphStyles.cend();++it) {
            if(!segments.contains(it.key()) || !TextParagraphOverride::fromMap(it.value().toMap()))
                return QStringLiteral("invalid paragraph style range or value");
        }
        for(int start:segments) {
            const int paragraph=t.paragraphStart(start);
            if(start!=paragraph && !(t.paragraphStyleAt(start)==t.paragraphStyleAt(paragraph)))
                return QStringLiteral("conflicting soft paragraph styles");
        }
        for(int start:t.paragraphStarts()) {
            const auto style=t.paragraphStyleAt(start);
            if(style.align!="left" && style.align!="center" && style.align!="right") return QStringLiteral("point paragraph alignment");
            for(double value:{style.indentLeft,style.indentRight,style.indentFirst,style.spaceBefore,style.spaceAfter})
                if(!std::isfinite(value) || std::abs(value)>100000) return QStringLiteral("invalid paragraph geometry");
            if(!std::isfinite(style.autoLeadingPercent) || style.autoLeadingPercent<=0 || style.autoLeadingPercent>10000)
                return QStringLiteral("invalid automatic leading percentage");
            if(style.leadingType!=0 && style.leadingType!=1) return QStringLiteral("unsupported paragraph leading mode");
        }
    }
    if (t.kind==TextData::Area && (t.box.isEmpty() || t.firstBaselineMode>1 || !std::isfinite(t.firstBaselineMin) || t.firstBaselineMin<0))
        return QStringLiteral("area-text baseline settings");
    if (t.kind!=TextData::Point && !translationOnly(node.worldTransform())) return QStringLiteral("transformed area or path text");
    if (!node.worldTransform().isAffine() || std::abs(node.worldTransform().determinant())<1e-8)
        return QStringLiteral("singular or projective text transforms");
    const auto transform=node.worldTransform();
    for(double v:{transform.m11(),transform.m12(),transform.m21(),transform.m22(),transform.dx(),transform.dy()})
        if(!std::isfinite(v) || std::abs(v)>1000000) return QStringLiteral("invalid or extreme text transforms");
    if (t.kind==TextData::OnPath) {
        if (!std::isfinite(t.startOffset) || t.startOffset<0 || t.startOffset>1
            || (t.anchor==QLatin1String("start") && t.startOffset==1)
            || (t.anchor==QLatin1String("middle") && std::abs(t.startOffset-.5)>1e-8)
            || (t.anchor==QLatin1String("end") && t.startOffset!=1)) return QStringLiteral("path-text alignment range");
        if (cubics(node.textPathGeometry()).isEmpty()) return QStringLiteral("complex or missing text baselines");
        if (!std::isfinite(t.pathSpacing) || std::abs(t.pathSpacing)>100000) return QStringLiteral("invalid path-text spacing");
    }
    if(t.runs.size()>2048) return QStringLiteral("too many character style runs");
    int end=0;
    for(const auto &run:t.runs) {
        if(run.start<end || run.start<0 || run.start>t.text.size() || run.length<=0 || run.length>t.text.size()-run.start)
            return QStringLiteral("invalid character style ranges");
        end=run.start+run.length;
        if((run.start>0 && t.text[run.start].isLowSurrogate()) || (end<t.text.size() && t.text[end].isLowSurrogate()))
            return QStringLiteral("split Unicode character style ranges");
        const QString problem=propsProblem(run.props);
        if(!problem.isEmpty()) return problem;
        if(t.kind!=TextData::Point && (run.props.contains("autoLeading") || run.props.contains("leading")))
            return QStringLiteral("advanced area or path character leading");
    }
    if(t.terminalProps) {
        const QString problem=propsProblem(*t.terminalProps);
        if(!problem.isEmpty()) return problem;
        if(t.kind!=TextData::Point && (t.terminalProps->contains("autoLeading") || t.terminalProps->contains("leading")))
            return QStringLiteral("advanced area or path character leading");
    }
    for(const auto &span:spans(t)) {
        const QString problem=spanProblem(spanStyle(t,span),spanPaint(s.fill,span.props),document,profiled);
        if(!problem.isEmpty()) return problem;
    }
    return {};
}

struct Writer::Impl {
    Model output=resources().primary;
    ParagraphStyles::Table paragraphTable;
    QMap<QString, int> paragraphIndices;
    bool prepared = false;
    Value frames=Value::array(), stories=Value::array();
    QStringList usedFonts;
    QStringList cmykPaints;
    QString paintName(const PdfBlend::Components &components) {
        QStringList values;
        // Host PostScript styles retain the original ink components. Rounding
        // here would change the editable CMYK values.
        for(double v:components) values<<QString::number(v,'g',17);
        const QString operands=values.join(' ');
        int index=cmykPaints.indexOf(operands);
        if(index<0) { index=int(cmykPaints.size()); cmykPaints<<operands; }
        return QStringLiteral("OmaVector Text Paint %1").arg(index);
    }
    int fontIndex(const TextData &text) {
        const QString ps=fontName(text); if (!usedFonts.contains(ps)) usedFonts<<ps;
        Value &table=key(key(key(output.root(),"0"),"1"),"0");
        for (int i=0;i<table.size();++i)
            if (fromUtf16(key(key(key(at(table,i),"0"),"0"),"0").bytes())==ps) return i;
        require(table.size()<256,QStringLiteral("Too many native text fonts"));
        // Keep the complete known descriptor layout while supplying the actual
        // physical PostScript face. No indices in the independent UndoFree change.
        Value record=at(table,0); Value &descriptor=key(record,"0"); QString error;
        require(descriptor.set("97",Value::string(uuid()),&error),error);
        Value &font=key(descriptor,"0");
        require(font.set("0",Value::string(utf16(ps)),&error),error);
        const QRawFont raw=fontFor(text);
        require(font.set("2",Value::integer(raw.fontTable("CFF ").isEmpty()?1:0),&error),error);
        // Font version is descriptive. Read the font's own SFNT version rather
        // than keep the resource's default.
        const QByteArray names=raw.fontTable("name");
        const auto u16=[&](qsizetype p) { return p>=0 && p+2<=names.size() ? (uchar(names[p])<<8)|uchar(names[p+1]) : -1; };
        QString version;
        for(int i=0;i<u16(2);++i) {
            const qsizetype p=6+12*qsizetype(i); const int platform=u16(p),len=u16(p+8),offset=u16(p+10),base=u16(4);
            if(u16(p+6)!=5 || len<=0 || offset<0 || base<0 || base+offset+len>names.size()) continue;
            const QByteArray value=names.mid(base+offset,len);
            if(platform==0 || platform==3) version=fromUtf16(QByteArray("\xfe\xff",2)+value);
            else if(platform==1) version=QString::fromLatin1(value);
            if(!version.isEmpty()) break;
        }
        require(font.set("5",Value::string(utf16(version)),&error),error);
        const int result=int(table.size()); require(table.append(record,&error),error); return result;
    }
};
Writer::Writer() = default;
Writer::~Writer() = default;

void Writer::prepare(const Document &document) {
    // Keep hidden/unbound text and definition trees from silently activating
    // a preservation-only baseline, even if add() is never called for them.
    const QString admissionProblem = documentFallbackReason(document);
    require(admissionProblem.isEmpty(), admissionProblem);
    if (!d) d = std::make_unique<Impl>();
    if (d->prepared) {
        require(d->paragraphTable == document.paragraphStyleResources, QStringLiteral("Paragraph resources changed during native export"));
        return;
    }
    const auto &table = document.paragraphStyleResources;
    d->paragraphTable = table; d->prepared = true;
    if (table.isEmpty()) return;
    const auto *profile = ParagraphStyles::profile(table, table.primaryProfileId);
    require(profile, QStringLiteral("Missing primary paragraph profile"));
    QList<const ParagraphStyles::Resource *> ordered;
    ordered.append(ParagraphStyles::find(table, profile->normalResourceId));
    for (const auto &resource : table.resources)
        if (resource.id != profile->normalResourceId) ordered.append(&resource);
    for (int i = 0; i < ordered.size(); ++i) {
        require(ordered[i], QStringLiteral("Missing paragraph resource"));
        d->paragraphIndices.insert(ordered[i]->id, i);
    }
    Value nativeTable = Value::array(), displayTable = Value::array(); QString error;
    for (const auto *resource : ordered) {
        // A retained UUID is source provenance. Conflicting versions of one
        // source style may coexist after paste; give each output a new UUID.
        const QByteArray nativeId = uuid();
        Value sheet = dictionary({{"97", Value::string(nativeId)}, {"0", Value::string(utf16(resource->name))},
                                  {"5", resource->id == profile->normalResourceId
                                      ? paragraphBaselineProperties(ParagraphStyles::normalBaseline(*profile), resource->properties)
                                      : paragraphProperties(resource->properties)}});
        if (resource->parentId) {
            require(d->paragraphIndices.contains(*resource->parentId), QStringLiteral("Missing native paragraph parent"));
            require(sheet.set("6", Value::integer(d->paragraphIndices.value(*resource->parentId)), &error), error);
        }
        require(nativeTable.append(dictionary({{"0", sheet}}), &error), error);
        require(displayTable.append(dictionary({{"0", Value::integer(d->paragraphIndices.value(resource->id))}}), &error), error);
    }
    require(key(key(d->output.root(), "0"), "6").set("0", nativeTable, &error), error);
    // Adobe's style catalogue follows this separate list, not the presence
    // of definitions or story references. Every definition is
    // registered in this order, including unused styles.
    require(key(key(d->output.root(), "0"), "6").set("1", displayTable, &error), error);
    // Known source defaults remain separate from Normal's sparse definition.
    // Each dictionary retains its own closed baseline. Compatible AI can
    // carry different baselines for the two; neither replaces the other.
    const Value defaults = paragraphBaselineProperties(profile->nativeBaseline, profile->documentDefaults);
    require(key(d->output.root(), "1").set("3", defaults, &error), error);
}

QString Writer::add(const Node &node, const Document &document, const QTransform &world,
                    const QRectF &page, const QPointF &origin, const PdfBlend::Colors *colors, const QString &space) {
    const bool cmyk=colors && colors->hasSpace(space) && colors->channels(space)==4;
    const QString reason=fallbackReason(node,document,cmyk,colors,space);
    require(reason.isEmpty(),QStringLiteral("Unsupported native text: %1").arg(reason));
    prepare(document);
    require(d->stories.size()<1024,QStringLiteral("Native text exceeds 1024 stories"));
    const TextData &t=node.text; QString content=t.text; content.replace("\r\n","\n"); content.replace('\r','\n');
    content.replace('\n','\r'); content.replace(QChar(0x2028),QChar(3)); content+='\r';
    const int index=int(d->stories.size()); const QByteArray storyId=uuid();
    Model seed=resources().seeds[2*int(t.kind)+1];
    Value &seedStory=at(key(key(seed.root(),"1"),"1"),0);
    if(key(key(seedStory,"0"),"0").bytes()==utf16(content)) seed=resources().seeds[2*int(t.kind)];
    Value &sourceStory=at(key(key(seed.root(),"1"),"1"),0);
    Value &templateStory=at(key(key(d->output.root(),"1"),"1"),0);
    require(key(key(sourceStory,"0"),"0").bytes()!=utf16(content),QStringLiteral("Native text cache content must differ"));
    Value frameData,frameGeometry; QString confiningPath;
    if(t.kind==TextData::Point) {
        const QPointF baseline=world.map(t.pos)-page.topLeft();
        const Value a=real(world.m11()),b=real(world.m12()),c=real(world.m21()),e=real(world.m22());
        // Compensate using the written coefficients. Rounding a rotation after
        // offsetting Illustrator's large canvas origin otherwise moves the text.
        const double x=origin.x()+baseline.x()-a.toReal()*origin.x()-c.toReal()*origin.y();
        const double y=origin.y()+baseline.y()-page.height()-b.toReal()*origin.x()-e.toReal()*origin.y();
        frameData=dictionary({{"2",array({a,b,c,e,real(x),real(y)})}});
        frameGeometry=dictionary({{"97",Value::string(uuid())},{"0",array({real(origin.x()),real(origin.y())})},{"2",frameData}});
    } else {
        require(translationOnly(world),QStringLiteral("Unsupported transformed native text frame"));
        QList<Cubic> curves;
        if(t.kind==TextData::Area) {
            const auto &b=t.box; const QPointF points[]={b.bottomLeft(),b.topLeft(),b.topRight(),b.bottomRight(),b.bottomLeft()};
            for(int i=0;i<4;++i) curves.append({points[i],points[i],points[i+1],points[i+1]});
            frameData=dictionary({{"0",Value::integer(1)},{"7",real(18)},{"8",real(18)}});
            const auto layout=node.textLayout();
            const int mode=t.firstBaselineMode<0?0:t.firstBaselineMode;
            const double minimum=t.firstBaselineMode<0 && !layout.lines.isEmpty()
                ? layout.lines.first().origin.y()-t.box.top() : t.firstBaselineMin;
            QString error;
            require(frameData.set("10",dictionary({{"0",Value::integer(mode)},{"1",real(minimum)}}),&error),error);
        } else {
            curves=cubics(node.textPathGeometry());
            Model pathSeed=resources().seeds[4];
            Value settings=key(key(key(at(key(key(key(pathSeed.root(),"0"),"8"),"0"),0),"0"),"2"),"11");
            const double first=t.anchor==QLatin1String("start") ? rangeStart(curves,t.startOffset) : 0;
            frameData=dictionary({{"0",Value::integer(2)},{"6",array({real(first),real(curves.size())})},{"11",settings}});
        }
        Value geometry=Value::array(); QString error;
        for(const auto &curve:curves) for(const auto &point:curve) {
            const QPointF p=world.map(point)-QPointF(page.left(),page.bottom())+origin;
            require(geometry.append(real(p.x()),&error) && geometry.append(real(p.y()),&error),error);
        }
        frameGeometry=dictionary({{"97",Value::string(uuid())},{"1",dictionary({{"0",geometry}})},{"2",frameData}});
        // ATE owns layout geometry, but Illustrator also needs a host artwork
        // path for selection, scripting and editing the frame. Without this
        // record the story renders but its frame cannot be edited.
        // Host artwork uses page-relative, upward-positive PostScript space.
        const auto hostPoint=[&](const QPointF &point) {
            const QPointF p=world.map(point);
            return QStringLiteral("%1 %2").arg(QString::number(p.x()-page.left(),'f',12),
                                               QString::number(page.bottom()-p.y(),'f',12));
        };
        const bool closed=t.kind==TextData::Area || curves.first()[0]==curves.last()[3];
        confiningPath=QStringLiteral("/Art :\nX=\n%1 As\n").arg(closed?4:3);
        if(closed) confiningPath+=QStringLiteral("0 D\n");
        confiningPath+=hostPoint(curves.first()[0])+QStringLiteral(" m\n");
        for(const auto &curve:curves) {
            if(curve[0]==curve[1] && curve[2]==curve[3])
                confiningPath+=hostPoint(curve[3])+QStringLiteral(" L\n");
            else confiningPath+=hostPoint(curve[1])+' '+hostPoint(curve[2])+' '+hostPoint(curve[3])+QStringLiteral(" C\n");
        }
        confiningPath+=(closed?QStringLiteral("n\n"):QStringLiteral("N\n"))+QStringLiteral("X+\n; /ConfiningPath ,\n");
    }
    Value characterRuns=Value::array(); QString characterError; int characterCount=0;
    for(const auto &span:spans(t)) {
        const TextData style=spanStyle(t,span); const Paint ink=spanPaint(node.style.fill,span.props);
        const QColor color=ink.color;
        PdfBlend::Components components{color.redF(),color.greenF(),color.blueF(),0};
        if(colors && colors->hasSpace(space)) components=colors->exportComponents(ink,space);
        else if(!ink.pdfSource.isEmpty()) require(PdfBlend::sourceRgb(ink,&components,document.defsXml),QStringLiteral("Unsupported native text colour components"));
        // ATE's numeric lexer cannot carry full process-ink precision. Adobe
        // stores the precise ink in a named PostScript style and references it
        // from CAITextPaint, with a short inline fallback for the text engine.
        const Value operands=cmyk ? array({real(1),real(components[0]),real(components[1]),real(components[2]),real(components[3])})
                                  : array({real(1),real(components[0]),real(components[1]),real(components[2])});
        Value paint=dictionary({{"99",name(cmyk ? "CAITextPaint" : "SimplePaint")},{"0",dictionary({{"0",Value::integer(cmyk ? 2 : 1)},{"1",operands}})}});
        if(cmyk) require(paint.set("5",Value::string(utf16(d->paintName(components))),&characterError),characterError);
        Value features=dictionary({{"0",Value::integer(d->fontIndex(style))},{"1",real(style.size)},{"4",Value::boolean(style.autoLeading.value_or(style.lineHeight<=0))},
            // Tracking is an integer thousandth-em field. A real token would
            // be read as 16.16 fixed point, magnifying it by 65536.
            {"5",real(style.lineHeight)},{"8",Value::integer(qRound64(style.letterSpacing/style.size*1000))},
            {"9",real(style.baselineShift)},{"15",Value::integer(style.decoration.contains("line-through")?1:0)},
            {"16",Value::integer(style.decoration.contains("underline")?1:0)},
            {"53",paint},{"89",real(style.size)},{"92",real(0)}});
        if(t.transformCase==QLatin1String("uppercase")) require(features.set("12",Value::integer(2),&characterError),characterError);
        for(const auto &flag:openTypeFlags)
            require(features.set(flag.field,Value::boolean(style.features.value(QLatin1String(flag.tag),flag.defaultValue)!=0),&characterError),characterError);
        if(style.characterScaleX!=100)require(features.set("6",real(style.characterScaleX/100),&characterError),characterError);
        if(style.characterScaleY!=100)require(features.set("7",real(style.characterScaleY/100),&characterError),characterError);
        Value characterStyle=dictionary({{"97",Value::string(uuid())},{"0",Value::string(utf16({}))},{"5",Value::integer(0)},{"6",features}});
        require(characterRuns.append(dictionary({{"0",dictionary({{"0",characterStyle}})},{"1",Value::integer(span.text.size())}}),&characterError),characterError);
        characterCount+=span.text.size();
    }
    require(characterCount==content.size(),QStringLiteral("Native character style lengths do not match the story"));
    Value paragraphRuns=Value::array(),viewRuns=Value::array(); QString error;
    int paragraphCount=0,segmentStart=0;
    for(int at=0;at<content.size();++at) {
        if(content[at]!='\r' && content[at]!=QChar(3)) continue;
        const auto paragraph=t.paragraphStyleAt(t.kind==TextData::Point?segmentStart:0);
        const QString alignment=t.kind==TextData::Point ? paragraph.align : t.kind==TextData::Area ? t.align : t.anchor;
        const int align=alignment=="center"||alignment=="middle"?2:alignment=="right"||alignment=="end"?1:alignment=="justify"?3:0;
        Value paragraphFeatures=dictionary({{"0",Value::integer(align)}});
        if(t.kind==TextData::Point || !d->paragraphTable.isEmpty()) {
            require(paragraphFeatures.set("1",real(paragraph.indentFirst),&error),error);
            require(paragraphFeatures.set("2",real(paragraph.indentLeft),&error),error);
            require(paragraphFeatures.set("3",real(paragraph.indentRight),&error),error);
            require(paragraphFeatures.set("4",real(paragraph.spaceBefore),&error),error);
            require(paragraphFeatures.set("5",real(paragraph.spaceAfter),&error),error);
            require(paragraphFeatures.set("6",Value::integer(1),&error),error);
            require(paragraphFeatures.set("7",real(paragraph.autoLeadingPercent/100),&error),error);
            require(paragraphFeatures.set("8",Value::integer(1-paragraph.leadingType),&error),error);
            require(paragraphFeatures.set("9",Value::boolean(t.hyphenate),&error),error);
        }
        Value paragraphStyle=dictionary({{"97",Value::string(uuid())},{"0",Value::string(utf16({}))},
            {"5",paragraphFeatures},{"6",Value::integer(0)}});
        auto binding = t.paragraphStyleBindings.constFind(segmentStart);
        const bool inheritedBinding = binding == t.paragraphStyleBindings.cend();
        if (inheritedBinding)
            binding = t.paragraphStyleBindings.constFind(t.paragraphStart(segmentStart));
        if (binding != t.paragraphStyleBindings.cend()) {
            require(d->paragraphIndices.contains(binding->resourceId), QStringLiteral("Missing native paragraph association"));
            const int resourceIndex = d->paragraphIndices.value(binding->resourceId);
            auto local = binding->local;
            // A legacy soft-segment override changes only its present fields;
            // the hard paragraph's named association remains its dependency.
            // An exact soft binding replaces that association and its locals.
            const auto soft = t.paragraphStyles.constFind(segmentStart);
            if (inheritedBinding && soft != t.paragraphStyles.cend()) {
                if (!local) local = ParagraphStyles::Properties{};
#define PARAGRAPH_FIELD(field) if (soft->field) local->layout.field = soft->field
                PARAGRAPH_FIELD(align);
                PARAGRAPH_FIELD(indentLeft); PARAGRAPH_FIELD(indentRight); PARAGRAPH_FIELD(indentFirst);
                PARAGRAPH_FIELD(spaceBefore); PARAGRAPH_FIELD(spaceAfter); PARAGRAPH_FIELD(autoLeadingPercent);
                PARAGRAPH_FIELD(leadingType);
#undef PARAGRAPH_FIELD
            }
            paragraphStyle = local
                ? dictionary({{"97", Value::string(uuid())}, {"0", Value::string(utf16({}))},
                              {"5", paragraphProperties(*local)}, {"6", Value::integer(resourceIndex)}})
                : Value::integer(resourceIndex);
        }
        const int length=at-segmentStart+1; paragraphCount+=length;
        require(paragraphRuns.append(dictionary({{"0",dictionary({{"0",paragraphStyle}})},{"1",Value::integer(length)}}),&error),error);
        require(viewRuns.append(dictionary({{"0",dictionary({{"1",Value::integer(1)}})},{"1",Value::integer(length)}}),&error),error);
        segmentStart=at+1;
    }
    require(paragraphCount==content.size(),QStringLiteral("Native paragraph style lengths do not match the story"));
    Value model=dictionary({{"0",Value::string(utf16(content))},{"5",dictionary({{"0",paragraphRuns}})},
        {"6",dictionary({{"0",characterRuns}})},
        {"10",key(key(templateStory,"0"),"10")}});
    Value cache=key(key(sourceStory,"1"),"2");
    Value &cacheFrame=at(key(at(cache,0),"6"),0);
    require(key(cacheFrame,"99").bytes()=="F",QStringLiteral("Invalid native text cache frame"));
    require(cacheFrame.set("10",Value::integer(index),&error),error);
    Value view=dictionary({{"4",key(key(templateStory,"1"),"4")},{"5",key(key(templateStory,"1"),"5")},
        {"0",array({dictionary({{"0",Value::integer(index)}})})},{"1",dictionary({{"0",viewRuns}})},{"2",cache}});
    require(d->frames.append(dictionary({{"0",frameGeometry}}),&error),error);
    require(d->stories.append(dictionary({{"0",model},{"1",view}}),&error),error);
    return QStringLiteral("/AI11Text :\n0 /FreeUndo ,\n0 /FrameIndex ,\n%1 /StoryIndex ,\n%3\n2 /TextAntialiasing ,\n;\n"
        "%_/ArtDictionary :\n%_(%2) /UnicodeString (AI24 TextStoryRawDataUUID) ,\n%_;\n%_\n"
        "0 1 0 0 0 Xy\n0 J 0 j 1 w 10 M []0 d\n0 XR\n0 0 Xd\n6 () XW\n").arg(index).arg(QString::fromLatin1(storyId),confiningPath);
}

QString Writer::setup(const QPointF &origin) const {
    if(!d || (!d->stories.size() && d->paragraphTable.isEmpty())) return {};
    require(!primaryEmptyArtworkParagraphBaseline(d->paragraphTable) || !d->stories.size(),
            QStringLiteral("Unused paragraph baseline cannot contain native stories"));
    Model output=d->output; QString error;
    require(key(key(output.root(),"0"),"8").set("0",d->frames,&error),error);
    require(key(output.root(),"1").set("1",d->stories,&error),error);
    QString result;
    for(const QString &font:d->usedFonts)
        result+=QStringLiteral("%AI3_BeginEncoding: _%1 %1\n[/_%1/%1 0 0 0 TZ\n%AI3_EndEncoding AdobeType\n").arg(font);
    if(!d->cmykPaints.isEmpty()) {
        result+=QStringLiteral("%AI9_BeginArtStyles\n");
        for(qsizetype i=0;i<d->cmykPaints.size();++i)
            result+=QStringLiteral("/KnownStyle :\n(OmaVector Text Paint %1) /Name ,\n/SimpleStyle :\n0 O\n%2 k\n"
                "0 1 0 0 0 Xy\n0 J 0 j 1 w 10 M []0 d\n0 XR\n0 1 Xd\n/Paint ;\n/Def ;\n").arg(i).arg(d->cmykPaints[i]);
        result+=QStringLiteral("%AI9_EndArtStyles\n");
    }
    result+=QStringLiteral("%AI11_BeginTextDocument\n/AI11TextDocument : /ASCII85Decode ,\n")+encoded(serialize(output));
    result+=QStringLiteral("%1 %2 /RulerOrigin ,\n;\n/AI11UndoFreeTextDocument : /ASCII85Decode ,\n")
        .arg(QString::number(origin.x(),'f',5),QString::number(origin.y(),'f',5));
    result+=encoded(serialize(resources().undo))+QStringLiteral(";\n%AI11_EndTextDocument\n");
    return result;
}
QStringList Writer::fonts() const { return d?d->usedFonts:QStringList(); }
}
