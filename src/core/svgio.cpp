#include "color/colorpipeline.h"
#include "geometry.h"
#include "liveobjects.h"
#include "svgio.h"
#include <functional>
#include <optional>
#include <stdexcept>
#include "readbudget.h"
#include "pdfblend.h"
#include "effects.h"
#include "puppet.h"
#include "puppetscene.h"
#include "document.h"
#include "paragraphstyle.h"
#include "textlayout.h"
#include "renderer.h"
#include <QBuffer>
#include <QCache>
#include <QDir>
#include <QDataStream>
#include <QFileInfo>
#include <QFontDatabase>
#include <QScopedValueRollback>
#include <QUrl>
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QRegularExpression>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>
#include <QtMath>

QString defsOpenTag(const Document &doc);

// Whitespace or commas between numbers in attribute lists. Compiled once:
// long lists of mesh stops would otherwise compile it for every stop.
const QRegularExpression &SvgIo::numberSeparators() {
    static const QRegularExpression separators(QStringLiteral("[\\s,]+"));
    return separators;
}

namespace {
const QString kOmaNs = QStringLiteral("https://omavector.app/ns");
const QString kSvgNs = QStringLiteral("http://www.w3.org/2000/svg");
const QString kInkNs = QStringLiteral("http://www.inkscape.org/namespaces/inkscape");
thread_local const Document *s_outputDocument = nullptr;
// A document with sublayers marks every layer the way Inkscape does, so the
// same layer tree opens there.
thread_local bool s_inkscapeLayers = false;
thread_local QString s_outputPath;
thread_local QSet<QString> s_textBaselines;
// Generated paint servers belong beside the document's original definitions,
// outside the styled text groups that use them.
thread_local QString s_generatedPaintDefs;
thread_local QSet<QString> s_generatedPaintIds;
thread_local EmbeddedFont::Programs *s_fontPrograms = nullptr;

QString sharedFontMetadata(const EmbeddedFont::Programs &programs) {
    if (programs.isEmpty()) return {};
    return QStringLiteral("  <metadata><omavector:font-programs v=\"1\">%1</omavector:font-programs></metadata>\n")
        .arg(EmbeddedFont::encodePrograms(programs));
}

QString generatedPaintId(const QString &base) {
    QString id=base;
    int suffix=1;
    while(s_generatedPaintIds.contains(id) || (s_outputDocument && s_outputDocument->idInUse(id)))
        id=base+QLatin1Char('-')+QString::number(++suffix);
    s_generatedPaintIds.insert(id);
    return id;
}

bool extendedTextStory(const TextData &t) {
    if (t.usesReferencePointLayout() || t.autoLeading.has_value() || t.autoLeadingPercent != 120 || t.leadingType != 1
        || t.terminalProps.has_value() || !t.paragraphStyles.isEmpty() || !t.paragraphStyleBindings.isEmpty() || t.hasNamedCharacterStyles()
        || t.text.contains(QChar(0x2028))) return true;
    if (t.kind == TextData::Point && (t.indentLeft != 0 || t.indentRight != 0 || t.indentFirst != 0)) return true;
    for (const auto &run : t.runs)
        if (run.props.contains(QStringLiteral("autoLeading")) || run.props.contains(QStringLiteral("leading"))
            || run.props.contains(QStringLiteral("features"))) return true;
    return false;
}

bool readExtendedTextStory(TextData &text, const QJsonObject &saved) {
    // Apply the whole editable story atomically. A malformed private record
    // must not partly replace the public SVG's text or formatting.
    if (!saved.value("text").isString() || !saved.value("runs").isArray()) return false;
    TextData t = text;
    t.text = saved.value("text").toString(); t.runs.clear(); t.paragraphTabs.clear(); t.paragraphStyles.clear();
    t.paragraphStyleBindings.clear(); t.characterStyleBindings = {};
    for (int i = 0; i < t.text.size(); ++i) {
        if (t.text[i].isHighSurrogate()) {
            if (++i >= t.text.size() || !t.text[i].isLowSurrogate()) return false;
        } else if (t.text[i].isLowSurrogate()) return false;
    }
    auto number = [](const QJsonValue &v, qreal low, qreal high) {
        return v.isDouble() && std::isfinite(v.toDouble()) && v.toDouble() >= low && v.toDouble() <= high;
    };
    auto characterProps = [&](const QJsonValue &value) {
        if (!value.isObject()) return false;
        const auto props = value.toObject();
        if (props.contains("autoLeading") && !props.value("autoLeading").isBool()) return false;
        if (props.contains("leading") && !number(props.value("leading"), 0, 100000)) return false;
        if (!TextData::validCharacterScaleProperties(props.toVariantMap())) return false;
        return true;
    };
    const bool namedCharacters = saved.value("version").toDouble() == 5;
    const bool namedParagraphs = saved.value("version").toDouble() == 4 || namedCharacters;
    const bool characterScale = saved.value("version").toDouble() == 3 || namedParagraphs;
    if (!namedParagraphs && saved.contains("paragraphStyleBindings")) return false;
    if (!namedCharacters && saved.contains("characterStyleBindings")) return false;
    if (namedCharacters) {
        const QStringList allowed{"version", "text", "runs", "paragraphTabs", "pointLayoutVersion", "characterScaleX", "characterScaleY", "lineHeight", "autoLeading", "autoLeadingPercent", "leadingType", "terminalProps", "paragraphStyles", "paragraphStyleBindings", "characterStyleBindings"};
        for (auto it = saved.begin(); it != saved.end(); ++it) if (!allowed.contains(it.key())) return false;
    }
    if (characterScale) {
        if (!number(saved.value("pointLayoutVersion"), 0, 1)
            || saved.value("pointLayoutVersion").toDouble() != saved.value("pointLayoutVersion").toInt()) return false;
        t.pointLayoutVersion = saved.value("pointLayoutVersion").toInt();
        for (const auto *key : {"characterScaleX", "characterScaleY"})
            if (!saved.value(key).isDouble() || !TextData::validCharacterScale(saved.value(key).toVariant())) return false;
        t.characterScaleX = saved.value("characterScaleX").toDouble();
        t.characterScaleY = saved.value("characterScaleY").toDouble();
    } else {
        if (saved.contains("characterScaleX") || saved.contains("characterScaleY") || saved.contains("pointLayoutVersion")) return false;
        t.characterScaleX = t.characterScaleY = 100;
        t.pointLayoutVersion = 0;
    }
    if (saved.contains("autoLeading")) {
        if (!saved.value("autoLeading").isBool()) return false;
        t.autoLeading = saved.value("autoLeading").toBool();
    } else t.autoLeading.reset();
    if (!number(saved.value("lineHeight"), 0, 100000)
        || !number(saved.value("autoLeadingPercent"), 0, 10000) || saved.value("autoLeadingPercent").toDouble() == 0
        || !number(saved.value("leadingType"), 0, 1) || saved.value("leadingType").toDouble() != saved.value("leadingType").toInt()) return false;
    t.lineHeight = saved.value("lineHeight").toDouble();
    t.autoLeadingPercent = saved.value("autoLeadingPercent").toDouble();
    t.leadingType = saved.value("leadingType").toInt();
    if (t.autoLeading == false && t.lineHeight <= 0) return false;
    int end = 0;
    for (const auto &value : saved.value("runs").toArray()) {
        if (!value.isObject()) return false;
        const auto run = value.toObject();
        const auto from = run.value("start"), count = run.value("length");
        if (!number(from, end, t.text.size()) || from.toDouble() != from.toInt()
            || !number(count, 1, t.text.size() - from.toInt()) || count.toDouble() != count.toInt()
            || !characterProps(run.value("props"))) return false;
        const int start = from.toInt(), length = count.toInt(); end = start + length;
        if ((start > 0 && t.text[start].isLowSurrogate()) || (end < t.text.size() && t.text[end].isLowSurrogate())) return false;
        t.runs << TextRun{start, length, run.value("props").toObject().toVariantMap()};
    }
    t.terminalProps.reset();
    if (saved.contains("terminalProps")) {
        if (!characterProps(saved.value("terminalProps"))) return false;
        t.terminalProps = saved.value("terminalProps").toObject().toVariantMap();
    }
    for (const auto &run : t.runs)
        if (!t.autoLeadingAt(run.start) && t.storedLeadingAt(run.start) <= 0) return false;
    if (!t.autoLeadingAt(t.text.size()) && t.storedLeadingAt(t.text.size()) <= 0) return false;
    if (!saved.value("paragraphStyles").isArray() || !saved.value("paragraphTabs").isArray()) return false;
    const auto segments = t.segmentStarts();
    for (const auto &value : saved.value("paragraphStyles").toArray()) {
        if (!value.isObject()) return false;
        const auto paragraph = value.toObject(); const auto from = paragraph.value("start");
        if (!number(from, 0, t.text.size()) || from.toDouble() != from.toInt()
            || !segments.contains(from.toInt()) || t.paragraphStyles.contains(from.toInt()) || !paragraph.value("props").isObject()) return false;
        const auto props = TextParagraphOverride::fromMap(paragraph.value("props").toObject().toVariantMap());
        if (!props) return false;
        t.paragraphStyles.insert(from.toInt(), *props);
    }
    const auto paragraphs = t.paragraphStarts();
    for (const auto &value : saved.value("paragraphTabs").toArray()) {
        if (!value.isObject()) return false;
        const auto paragraph = value.toObject(); const auto from = paragraph.value("start");
        if (!number(from, 0, t.text.size()) || from.toDouble() != from.toInt()
            || !paragraphs.contains(from.toInt()) || t.paragraphTabs.contains(from.toInt()) || !paragraph.value("stops").isArray()) return false;
        QList<TabStop> stops;
        for (const auto &value : paragraph.value("stops").toArray()) {
            if (!value.isString()) return false;
            const auto parts = value.toString().simplified().split(QLatin1Char(' '));
            if (parts.size() != 3) return false;
            bool ok = false; TabStop stop; stop.pos = parts[0].toDouble(&ok);
            if (!ok || !std::isfinite(stop.pos) || stop.pos < 0 || stop.pos > 100000) return false;
            if (parts[1] != QLatin1String("left") && parts[1] != QLatin1String("center")
                && parts[1] != QLatin1String("right") && parts[1] != QLatin1String("decimal")) return false;
            stop.align = parts[1];
            if (parts[2] != QLatin1String("-")) {
                static const QRegularExpression hexUnit(QStringLiteral("^[0-9a-fA-F]{1,4}$"));
                for (const auto &unit : parts[2].split(QLatin1Char('.'))) {
                    if (!hexUnit.match(unit).hasMatch()) return false;
                    const uint code = unit.toUInt(&ok, 16);
                    if (!ok || code == 0) return false;
                    stop.leader += QChar(ushort(code));
                }
                if (!stop.leader.isValidUtf16()) return false;
            }
            stops << stop;
        }
        t.paragraphTabs.insert(from.toInt(), stops);
    }
    if (!t.hasValidCharacterScales() || (!characterScale && t.hasCharacterScaleFormatting())
        || !TextLayout::characterScaleProblem(t).isEmpty()) return false;
    if (namedParagraphs && (!saved.value("paragraphStyleBindings").isObject()
        || !ParagraphStyles::readBindingData(t, saved.value("paragraphStyleBindings").toObject()))) return false;
    if (namedCharacters && (!saved.value("characterStyleBindings").isObject()
        || !CharacterStyles::readBindingData(t.text, t.characterStyleBindings, saved.value("characterStyleBindings").toObject()))) return false;
    text = std::move(t);
    return true;
}

QSet<QString> textBaselines(const QList<const Node *> &nodes, const Document *doc) {
    QList<const Node *> pending=nodes;
    if(doc) {
        pending<<doc->root();
        for(const auto &symbol:doc->symbols)if(symbol.content)pending<<symbol.content.get();
        for(const auto &clip:doc->clips)if(clip.content)pending<<clip.content.get();
        for(const auto &pattern:doc->patterns)if(pattern.content)pending<<pattern.content.get();
    }
    QSet<QString> result;
    while(!pending.isEmpty()) {
        const Node *node=pending.takeLast();
        if(!node)continue;
        if(node->type==NodeType::Text && node->text.kind==TextData::OnPath && !node->text.pathRef.isEmpty())result.insert(node->text.pathRef);
        for(const auto &child:node->children)pending<<child.get();
    }
    return result;
}

QString imageHash(const QString &href) {
    return QString::fromLatin1(QCryptographicHash::hash(href.toUtf8(), QCryptographicHash::Sha256).toHex());
}

// Some SVG readers ignore PNG ICC profiles. Keep the native linear asset
// separately and give those readers an encoded sRGB output, never a view.
QString portableImage(const QString &href) {
    if (!href.startsWith(QLatin1String("data:image/png;base64,"))) return {};
    static thread_local QCache<QString, QString> cache(16 * 1024 * 1024);
    const QString key = imageHash(href);
    if (const auto *cached = cache.object(key)) return *cached;
    QString result;
    const QImage image = QImage::fromData(QByteArray::fromBase64(href.mid(22).toLatin1()));
    for (const auto &space : OmaColor::workingSpaces()) {
        const QString linear = OmaColor::linearSpace(space);
        if (image.colorSpace() != OmaColor::iccSpace(linear)) continue;
        const QImage output = OmaColor::output(image, linear, QStringLiteral("sRGB")).convertToFormat(QImage::Format_RGBA64);
        QByteArray png; QBuffer buffer(&png); buffer.open(QIODevice::WriteOnly);
        if (output.save(&buffer, "PNG")) result = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
        break;
    }
    cache.insert(key, new QString(result), std::max(1, int(result.size() * 2)));
    return result;
}

// A continuation's display also depends on the head and preceding frames.
// Remember those inputs on import so unedited foreign tspans can be kept,
// while edits to another frame still regenerate the visible fallback.
QString textThreadSignature(const Node *node) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    const Document *doc = node->document();
    int guard = 0;
    while (node && node->type == NodeType::Text && guard++ < 64) {
        hash.addData(node->text.signature().toUtf8());
        if (node->text.linkPrev.isEmpty() || !doc) break;
        node = doc->find(node->text.linkPrev);
    }
    return QString::fromLatin1(hash.result().toHex());
}

// Known style properties, consumed into Style. Anything else stays verbatim.
const QStringList kStyleProps = {
    QStringLiteral("fill"), QStringLiteral("fill-opacity"), QStringLiteral("fill-rule"),
    QStringLiteral("stroke"), QStringLiteral("stroke-opacity"), QStringLiteral("stroke-width"),
    QStringLiteral("stroke-linecap"), QStringLiteral("stroke-linejoin"), QStringLiteral("stroke-miterlimit"),
    QStringLiteral("stroke-dasharray"), QStringLiteral("stroke-dashoffset"), QStringLiteral("opacity"),
    QStringLiteral("mix-blend-mode"), QStringLiteral("font-family"), QStringLiteral("font-size"),
    QStringLiteral("font-weight"), QStringLiteral("font-style"), QStringLiteral("text-anchor"),
    QStringLiteral("letter-spacing"), QStringLiteral("display"), QStringLiteral("line-height"), QStringLiteral("word-spacing"),
    QStringLiteral("baseline-shift"), QStringLiteral("text-decoration"), QStringLiteral("text-transform"),
    QStringLiteral("font-feature-settings"), QStringLiteral("font-variation-settings"), QStringLiteral("paint-order"),
    QStringLiteral("color-interpolation")
};

// "liga" 1, "smcp" on, "ss01" → tag/value pairs (CSS font-feature-settings
// and font-variation-settings share the shape).
QMap<QString, qreal> parseTagSettings(const QString &v) {
    QMap<QString, qreal> out;
    if (v.trimmed() == QLatin1String("normal")) return out;
    static const QRegularExpression re(QStringLiteral("[\"']([A-Za-z0-9 ]{4})[\"']\\s*(on|off|[-+]?[0-9.]+)?"));
    QRegularExpressionMatchIterator it = re.globalMatch(v);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        const QString val = m.captured(2);
        out.insert(m.captured(1), val.isEmpty() || val == QLatin1String("on") ? 1 : val == QLatin1String("off") ? 0 : val.toDouble());
    }
    return out;
}

QString attrsToRaw(const QXmlStreamReader &r) {
    QString s;
    QMap<QString, QString> bindings;
    for (const auto &d : r.namespaceDeclarations()) bindings.insert(d.prefix().toString(), d.namespaceUri().toString());
    // Fragment readers supply the standard SVG, OmaVector and XLink bindings.
    // Preserve every other inherited alias/reset without adding redundant
    // declarations to generated text, which must remain stable on reopen.
    const auto retain = [&](QStringView prefix, QStringView uri) {
        if ((prefix.isEmpty() && uri==kSvgNs) || (prefix==QLatin1String("omavector") && uri==kOmaNs)
            || (prefix==QLatin1String("xlink") && uri==QLatin1String("http://www.w3.org/1999/xlink"))) return;
        bindings.insert(prefix.toString(),uri.toString());
    };
    retain(r.prefix(),r.namespaceUri());
    for (const auto &a : r.attributes())
        if (!a.prefix().isEmpty() && a.prefix() != QLatin1String("xml"))
            retain(a.prefix(),a.namespaceUri());
    for (auto it=bindings.cbegin();it!=bindings.cend();++it) {
        s += it.key().isEmpty() ? QStringLiteral(" xmlns=\"") : QStringLiteral(" xmlns:%1=\"").arg(it.key());
        s += SvgIo::escapeXml(it.value(), true) + QLatin1Char('"');
    }
    for (const QXmlStreamAttribute &a : r.attributes())
        s += QLatin1Char(' ') + a.qualifiedName().toString() + QStringLiteral("=\"") + SvgIo::escapeXml(a.value().toString(), true) + QLatin1Char('"');
    return s;
}

QString storedName(QString prefix, const QString &uri, const QString &local, Document &doc) {
    if (prefix == QLatin1String("xml")) return prefix + ':' + local;
    if (prefix.isEmpty() && (uri.isEmpty() || uri == kSvgNs)) return local;
    if (uri == kOmaNs) return QStringLiteral("omavector:") + local;
    if (uri == kInkNs) return QStringLiteral("inkscape:") + local;
    if (uri == QLatin1String("http://www.w3.org/1999/xlink")) return QStringLiteral("xlink:") + local;
    if (prefix.isEmpty()) prefix = QStringLiteral("ns");
    const auto binding = [&](const QString &key) {
        if (key == QLatin1String("omavector")) return kOmaNs;
        if (key == QLatin1String("inkscape")) return kInkNs;
        if (key == QLatin1String("xlink")) return QStringLiteral("http://www.w3.org/1999/xlink");
        return doc.namespaces.value(key);
    };
    QString chosen=prefix;
    for (int i=1; !binding(chosen).isEmpty() && binding(chosen)!=uri; ++i) chosen=prefix+QString::number(i);
    doc.namespaces.insert(chosen,uri);
    return chosen + ':' + local;
}

QString storedAttribute(const QXmlStreamAttribute &a, Document &doc) {
    return storedName(a.prefix().toString(),a.namespaceUri().toString(),a.name().toString(),doc);
}

bool svgElement(const QXmlStreamReader &r, const char *name) {
    return r.name()==QLatin1String(name) && (r.namespaceUri()==kSvgNs || r.namespaceUri().isEmpty());
}

// Copies the current element's children verbatim (reader positioned on the
// StartElement; returns positioned on its EndElement).
QString rawInner(QXmlStreamReader &r) {
    QString out;
    int depth = 0;
    while (!r.atEnd()) {
        ReadBudget::checkpoint();
        r.readNext();
        switch (r.tokenType()) {
        case QXmlStreamReader::StartElement:
            ++depth;
            out += QLatin1Char('<') + r.qualifiedName().toString() + attrsToRaw(r) + QLatin1Char('>');
            break;
        case QXmlStreamReader::EndElement:
            if (depth == 0) return out;
            --depth;
            out += QStringLiteral("</") + r.qualifiedName().toString() + QLatin1Char('>');
            break;
        case QXmlStreamReader::Characters:
            out += r.isCDATA() ? QStringLiteral("<![CDATA[") + r.text().toString() + QStringLiteral("]]>") : SvgIo::escapeXml(r.text().toString());
            break;
        case QXmlStreamReader::Comment:
            out += QStringLiteral("<!--") + r.text().toString() + QStringLiteral("-->");
            break;
        case QXmlStreamReader::ProcessingInstruction:
            out += QStringLiteral("<?") + r.processingInstructionTarget().toString() + QLatin1Char(' ') + r.processingInstructionData().toString() + QStringLiteral("?>");
            break;
        case QXmlStreamReader::EntityReference:
            out += QLatin1Char('&') + r.name().toString() + QLatin1Char(';');
            break;
        default: break;
        }
    }
    return out;
}

QString rawElement(QXmlStreamReader &r) {
    const QString open = QLatin1Char('<') + r.qualifiedName().toString() + attrsToRaw(r);
    const QString name = r.qualifiedName().toString();
    const QString inner = rawInner(r);
    if (inner.isEmpty()) return open + QStringLiteral("/>");
    return open + QLatin1Char('>') + inner + QStringLiteral("</") + name + QLatin1Char('>');
}

// Fingerprints cover public pixels and their placement, not a second editable
// geometry. XML whitespace and attribute order are immaterial; all values and
// children (including the image URI) participate. Unknown markup fails closed.
QString clipXmlWrapper(const QString &xml,const Document *doc=nullptr) {
    QMap<QString,QString> namespaces=doc?doc->namespaces:QMap<QString,QString>();
    namespaces.remove(QString());namespaces.remove(QStringLiteral("xml"));
    namespaces.insert(QStringLiteral("omavector"),kOmaNs);namespaces.insert(QStringLiteral("inkscape"),kInkNs);
    namespaces.insert(QStringLiteral("xlink"),QStringLiteral("http://www.w3.org/1999/xlink"));
    QString wrapped=QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\"");
    for(auto it=namespaces.cbegin();it!=namespaces.cend();++it)wrapped+=QStringLiteral(" xmlns:%1=\"%2\"").arg(it.key(),SvgIo::escapeXml(it.value(),true));
    return wrapped+QLatin1Char('>')+xml+QStringLiteral("</svg>");
}
QString clipProjectionHash(const QString &xml,const Document *doc=nullptr) {
    const QString wrapper=clipXmlWrapper(xml,doc);
    QXmlStreamReader r(wrapper);QByteArray bytes;QDataStream stream(&bytes,QIODevice::WriteOnly);
    while(!r.atEnd()) {
        r.readNext();
        if(r.isStartElement()) {
            stream<<quint8(1)<<r.namespaceUri().toString()<<r.name().toString();
            QMap<QString,QString> attrs;
            for(const auto &a:r.attributes())if(!(a.namespaceUri()==kOmaNs && a.name()==QLatin1String("clip-raster-phase")))
                attrs.insert(a.namespaceUri().toString()+QLatin1Char('|')+a.name().toString(),a.value().toString());
            stream<<attrs;
        } else if(r.isEndElement())stream<<quint8(2);
        else if(r.isCharacters()&&!r.isWhitespace())stream<<quint8(3)<<r.text().toString();
        else if(r.isProcessingInstruction()||r.isDTD()||r.isEntityReference())return {};
    }
    if(r.hasError())return {};
    return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
}
QString clipGeometryHash(const Node *n,const Node *parent) {
    // Ancestor matrices are published at the normal SVG precision. Bind that
    // representation, so reading the same rounded matrices is not a false edit.
    QTransform publishedParent;
    for(const Node *p=parent;p;p=p->parent)publishedParent=publishedParent*SvgIo::parseTransform(SvgIo::transformToSvg(p->transform,12));
    QByteArray bytes;QDataStream stream(&bytes,QIODevice::WriteOnly);
    stream<<n->path.toSvg(12)<<SvgIo::transformToSvg(n->transform,17)<<n->path.subpathNamesData()<<SvgIo::transformToSvg(publishedParent,17);
    return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());
}

qreal num(const QString &s, qreal def = 0) { bool ok; const qreal v = SvgIo::parseLength(s, &ok); return ok ? v : def; }

// font-family as other applications write it: a list, often led by a
// PostScript face name ("Arial-BoldMT", "TimesNewRomanPSMT"). The first
// installed family wins; a face name that is not a family gives its family
// and the weight and slant its name carries.
struct FontChoice { QString family; int weight = 0; bool italic = false; };

FontChoice fontChoiceFromFaceName(const QString &face) {
    FontChoice c;
    const QString lower = face.toLower();
    c.italic = lower.contains(QLatin1String("italic")) || lower.contains(QLatin1String("oblique"));
    if (lower.contains(QLatin1String("black")) || lower.contains(QLatin1String("heavy"))) c.weight = 900;
    else if (lower.contains(QLatin1String("extrabold")) || lower.contains(QLatin1String("ultrabold"))) c.weight = 800;
    else if (lower.contains(QLatin1String("semibold")) || lower.contains(QLatin1String("demibold"))) c.weight = 600;
    else if (lower.contains(QLatin1String("bold"))) c.weight = 700;
    else if (lower.contains(QLatin1String("medium"))) c.weight = 500;
    else if (lower.contains(QLatin1String("extralight")) || lower.contains(QLatin1String("ultralight"))) c.weight = 200;
    else if (lower.contains(QLatin1String("light"))) c.weight = 300;
    else if (lower.contains(QLatin1String("thin"))) c.weight = 100;
    QString family = face.section(QLatin1Char('-'), 0, 0);
    for (const char *w : {"PSMT", "MT", "PS"}) if (family.endsWith(QLatin1String(w)) && family.size() > int(strlen(w))) family.chop(int(strlen(w)));
    for (int i = 0; i < family.size(); ++i) {
        if (i > 0 && family[i].isUpper() && family[i - 1].isLower()) c.family += QLatin1Char(' ');
        c.family += family[i];
    }
    return c;
}

FontChoice fontChoice(const QString &css) {
    QStringList names;
    for (QString f : css.split(QLatin1Char(','), Qt::SkipEmptyParts)) { f = f.trimmed(); f.remove(QLatin1Char('\'')); f.remove(QLatin1Char('"')); if (!f.isEmpty()) names << f; }
    if (names.isEmpty()) return {};
    for (const QString &name : std::as_const(names)) if (QFontDatabase::hasFamily(name)) return {name};
    for (const QString &name : std::as_const(names)) {
        const FontChoice c = fontChoiceFromFaceName(name);
        if (c.family != name && QFontDatabase::hasFamily(c.family)) return c;
    }
    // Nothing is installed. A face name still says more as its family: font
    // matching knows "Arial", not "ArialMT".
    const bool faceName = names.first().contains(QLatin1Char('-')) || names.first().endsWith(QLatin1String("MT"));
    return faceName ? fontChoiceFromFaceName(names.first()) : FontChoice{names.first()};
}

void applyStyleProp(NodeProps &n, const QString &key, const QString &val, QMap<QString, QString> &leftover) {
    Style &st = n.style;
    if (key == QLatin1String("fill")) { const qreal op = st.fill.opacity; st.fill = Paint::fromSvg(val); if (st.fill.opacity == 1.0) st.fill.opacity = op; }
    else if (key == QLatin1String("fill-opacity")) st.fill.opacity = val.toDouble();
    else if (key == QLatin1String("fill-rule")) st.fillRule = val == QLatin1String("evenodd") ? Qt::OddEvenFill : Qt::WindingFill;
    else if (key == QLatin1String("stroke")) { const qreal op = st.stroke.paint.opacity; st.stroke.paint = Paint::fromSvg(val); if (st.stroke.paint.opacity == 1.0) st.stroke.paint.opacity = op; }
    else if (key == QLatin1String("stroke-opacity")) st.stroke.paint.opacity = val.toDouble();
    else if (key == QLatin1String("stroke-width")) st.stroke.width = num(val, 1);
    else if (key == QLatin1String("stroke-linecap")) st.stroke.cap = val == QLatin1String("round") ? Qt::RoundCap : val == QLatin1String("square") ? Qt::SquareCap : Qt::FlatCap;
    else if (key == QLatin1String("stroke-linejoin")) st.stroke.join = val == QLatin1String("round") ? Qt::RoundJoin : val == QLatin1String("bevel") ? Qt::BevelJoin : Qt::MiterJoin;
    else if (key == QLatin1String("stroke-miterlimit")) st.stroke.miter = val.toDouble();
    else if (key == QLatin1String("stroke-dasharray")) {
        st.stroke.dash.clear();
        if (val != QLatin1String("none"))
            for (const QString &p : val.split(SvgIo::numberSeparators(), Qt::SkipEmptyParts)) st.stroke.dash.append(num(p));
    }
    else if (key == QLatin1String("stroke-dashoffset")) st.stroke.dashOffset = num(val);
    else if (key == QLatin1String("opacity")) st.opacity = val.toDouble();
    else if (key == QLatin1String("mix-blend-mode")) st.blend = val == QLatin1String("normal") ? QString() : val;
    else if (key == QLatin1String("paint-order")) st.strokeBelow = val.trimmed().startsWith(QLatin1String("stroke"));
    else if (key == QLatin1String("display")) { if (val == QLatin1String("none")) n.visible = false; }
    else if (key == QLatin1String("font-family")) { const FontChoice c = fontChoice(val); n.text.family = c.family; if (c.weight) n.text.weight = c.weight; if (c.italic) n.text.italic = true; }
    else if (key == QLatin1String("font-size")) n.text.size = num(val, 16);
    else if (key == QLatin1String("font-weight")) n.text.weight = val == QLatin1String("bold") ? 700 : val == QLatin1String("normal") ? 400 : val.toInt() > 0 ? val.toInt() : 400;
    else if (key == QLatin1String("font-style")) n.text.italic = val == QLatin1String("italic") || val == QLatin1String("oblique");
    else if (key == QLatin1String("text-anchor")) n.text.anchor = val;
    else if (key == QLatin1String("letter-spacing")) n.text.letterSpacing = num(val);
    else if (key == QLatin1String("line-height")) {
        // "28px" / "28" are pixels; a small unitless number ("1.2") is a multiple of the size.
        bool ok; const qreal v = SvgIo::parseLength(val, &ok);
        const bool unitless = !val.trimmed().endsWith(QLatin1String("px"));
        n.text.lineHeight = !ok || val.trimmed() == QLatin1String("normal") ? 0 : (unitless && v < 4 ? v * n.text.size : v);
    }
    else if (key == QLatin1String("word-spacing")) n.text.wordSpacing = num(val);
    else if (key == QLatin1String("baseline-shift")) n.text.baselineShift = val == QLatin1String("super") ? n.text.size * 0.4 : val == QLatin1String("sub") ? -n.text.size * 0.2 : val.endsWith(QLatin1Char('%')) ? val.chopped(1).toDouble() / 100 * n.text.size : num(val);
    else if (key == QLatin1String("text-decoration")) n.text.decoration = val == QLatin1String("none") ? QString() : val;
    else if (key == QLatin1String("text-transform")) n.text.transformCase = val == QLatin1String("none") ? QString() : val;
    else if (key == QLatin1String("font-feature-settings")) { n.text.features.clear(); const auto m = parseTagSettings(val); for (auto it = m.cbegin(); it != m.cend(); ++it) n.text.features.insert(it.key(), int(it.value())); }
    else if (key == QLatin1String("font-variation-settings")) { n.text.axes.clear(); const auto m = parseTagSettings(val); for (auto it = m.cbegin(); it != m.cend(); ++it) n.text.axes.insert(it.key(), it.value()); }
    else leftover.insert(key, val);
}

struct ReadCtx {
    Document &doc;
    QList<Artboard> artboards;
    int wrappedShapes = 0;
    QString inlineGradients;
    QString inlineDefs;       // <defs>, <clipPath> and friends found inside groups
    QMap<QString, QString> inherited;
    bool preserveSpace = false;
    QSizeF viewport{300, 150};
    // Definition readers use separate XML streams. Keep named-story errors
    // sticky so an invalid association cannot silently become raw fallback.
    QString paragraphStyleError;
    EmbeddedFont::Programs fontPrograms;
    QString fontError;
    QSet<QString> repeatedIds;
    QMap<QString, Paint> readMeshes;
};

bool inheritedStyle(const QString &key) {
    return kStyleProps.contains(key) && key != QLatin1String("opacity")
        && key != QLatin1String("mix-blend-mode") && key != QLatin1String("display")
        && key != QLatin1String("baseline-shift");
}

QMap<QString, QString> declarations(const QXmlStreamAttributes &attrs) {
    QMap<QString, QString> result;
    for (const auto &a : attrs) if (a.namespaceUri().isEmpty() && kStyleProps.contains(a.name().toString()))
        result.insert(a.name().toString(), a.value().toString());
    for (const QString &decl : attrs.value(QStringLiteral("style")).toString().split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
        const int colon = decl.indexOf(QLatin1Char(':'));
        if (colon > 0) result.insert(decl.left(colon).trimmed(), decl.mid(colon + 1).trimmed());
    }
    return result;
}

void inheritAttributes(ReadCtx &ctx, const QXmlStreamAttributes &attrs) {
    const auto props = declarations(attrs);
    for (auto it = props.cbegin(); it != props.cend(); ++it) if (inheritedStyle(it.key())) {
        if (it.value() == QLatin1String("initial")) ctx.inherited.remove(it.key());
        else if (it.value() != QLatin1String("inherit") && it.value() != QLatin1String("unset")) ctx.inherited.insert(it.key(), it.value());
    }
    const auto space = attrs.value(QStringLiteral("http://www.w3.org/XML/1998/namespace"), QStringLiteral("space"));
    if (space == QLatin1String("preserve")) ctx.preserveSpace = true;
    else if (space == QLatin1String("default")) ctx.preserveSpace = false;
}

bool isGradientElement(const QXmlStreamReader &r) {
    if (r.namespaceUri() != kSvgNs && !r.namespaceUri().isEmpty()) return false;
    return r.name() == QLatin1String("linearGradient") || r.name() == QLatin1String("radialGradient")
        || r.name() == QLatin1String("meshgradient") || r.name() == QLatin1String("meshGradient");
}

QString gradientSpace(const QXmlStreamAttributes &attrs, const QString &parent) {
    const QString value = declarations(attrs).value(QStringLiteral("color-interpolation"));
    if (value == QLatin1String("initial") || value == QLatin1String("auto")) return QStringLiteral("sRGB");
    return value == QLatin1String("sRGB") || value == QLatin1String("linearRGB") ? value : parent;
}

// Moving definitions out of a group/defs must not lose the gradient's own
// inherited colour space. Paint-server href inherits geometry, not this CSS
// property. Preserve it before flattening the definitions table.
// Appends rather than returns: gradient definitions nest four deep (mesh,
// row, patch, stop), and returning each level's text would copy every byte of a
// large <defs> once per level.
void appendColourDefinition(QString &out, QXmlStreamReader &r, const QString &parent, bool innerOnly = false, ReadBudget::XmlPart meshParent = ReadBudget::XmlPart::Other) {
    const auto part = ReadBudget::xmlPart(r.name(), r.namespaceUri(), meshParent);
    ReadBudget::NodeScope budget(part);
    const QString name = r.qualifiedName().toString();
    const QString space = gradientSpace(r.attributes(), parent);
    QString attrs = attrsToRaw(r);
    if (isGradientElement(r) && !space.isEmpty()) {
        const QString key = QStringLiteral("color-interpolation");
        const auto old = r.attributes().value(key).toString();
        if (r.attributes().hasAttribute(key)) attrs.replace(QStringLiteral(" color-interpolation=\"%1\"").arg(SvgIo::escapeXml(old, true)), QStringLiteral(" color-interpolation=\"%1\"").arg(space));
        else attrs += QStringLiteral(" color-interpolation=\"%1\"").arg(space);
        const auto style = r.attributes().value(QStringLiteral("style")).toString();
        if (!style.isEmpty()) attrs.replace(QStringLiteral(" style=\"%1\"").arg(SvgIo::escapeXml(style, true)), QStringLiteral(" style=\"%1\"").arg(SvgIo::escapeXml(style + QStringLiteral(";color-interpolation:") + space, true)));
    }
    if (!innerOnly) out += QLatin1Char('<') + name + attrs + QLatin1Char('>');
    while (!r.atEnd()) {
        ReadBudget::checkpoint(); r.readNext();
        if (r.isEndElement()) break;
        if (r.isStartElement()) appendColourDefinition(out, r, space, false, part);
        else if (r.isCharacters()) out += SvgIo::escapeXml(r.text().toString());
        else if (r.isComment()) out += QStringLiteral("<!--") + r.text().toString() + QStringLiteral("-->");
        else if (r.isProcessingInstruction()) out += QStringLiteral("<?") + r.processingInstructionTarget().toString() + QLatin1Char(' ') + r.processingInstructionData().toString() + QStringLiteral("?>");
    }
    if (!innerOnly) out += QStringLiteral("</") + name + QLatin1Char('>');
}

std::unique_ptr<Node> readElement(QXmlStreamReader &r, ReadCtx &ctx, bool topLevel);
std::vector<Node *> allModelNodes(Document &doc);

// ── gradients in <defs> ─────────────────────────────────────────────────

qreal fraction(const QString &s, qreal def) {
    const QString t = s.trimmed();
    if (t.isEmpty()) return def;
    if (t.endsWith(QLatin1Char('%'))) return t.chopped(1).toDouble() / 100.0;
    bool ok = false; const qreal v = SvgIo::parseLength(t, &ok);
    return ok ? v : def;
}

struct GradDef {
    Paint p;
    QString href;
    bool hasCoords = false, hasUnits = false, hasTransform = false, hasSpread = false;
    // Which coordinates the element set itself: x1/cx, y1/cy, x2/fx, y2/fy, r.
    // The rest come from the gradient it links to, one by one.
    enum Coord { X1 = 1, Y1 = 2, X2 = 4, Y2 = 8, R = 16 };
    int coords = 0;
};

GradDef readGradient(QXmlStreamReader &r) {
    GradDef d;
    const bool linear = r.name() == QLatin1String("linearGradient");
    d.p.kind = linear ? Paint::Linear : Paint::Radial;
    const QXmlStreamAttributes a = r.attributes();
    auto has = [&](const char *k) { return a.hasAttribute(QLatin1String(k)); };
    auto val = [&](const char *k) { return a.value(QLatin1String(k)).toString(); };
    d.p.ref = val("id");
    d.p.interpolation = gradientSpace(a, {});
    if (a.value(kOmaNs, QStringLiteral("gradient-interpolation")) == QLatin1String("working")) d.p.interpolation.clear();
    d.p.pdfSource=a.value(kOmaNs,QStringLiteral("pdf-source")).toString();
    for (const QXmlStreamAttribute &at : a) if (at.name() == QLatin1String("href")) d.href = at.value().toString();
    if (d.href.startsWith(QLatin1Char('#'))) d.href.remove(0, 1);
    if (has("gradientUnits")) { d.hasUnits = true; d.p.objectBounds = val("gradientUnits") != QLatin1String("userSpaceOnUse"); }
    if (has("gradientTransform")) { d.hasTransform = true; d.p.gradientTransform = SvgIo::parseTransform(val("gradientTransform")); }
    if (has("spreadMethod")) { d.hasSpread = true; const QString s = val("spreadMethod"); d.p.spread = s == QLatin1String("reflect") ? Paint::Reflect : s == QLatin1String("repeat") ? Paint::Repeat : Paint::Pad; }
    if (linear) {
        d.coords = (has("x1") ? GradDef::X1 : 0) | (has("y1") ? GradDef::Y1 : 0) | (has("x2") ? GradDef::X2 : 0) | (has("y2") ? GradDef::Y2 : 0);
        d.hasCoords = d.coords != 0;
        d.p.g1 = QPointF(fraction(val("x1"), 0), fraction(val("y1"), 0));
        d.p.g2 = QPointF(fraction(val("x2"), 1), fraction(val("y2"), 0));
    } else {
        d.coords = (has("cx") ? GradDef::X1 : 0) | (has("cy") ? GradDef::Y1 : 0) | (has("fx") ? GradDef::X2 : 0) | (has("fy") ? GradDef::Y2 : 0) | (has("r") ? GradDef::R : 0);
        d.hasCoords = d.coords != 0;
        d.p.g1 = QPointF(fraction(val("cx"), 0.5), fraction(val("cy"), 0.5));
        d.p.radius = fraction(val("r"), 0.5);
        d.p.g2 = QPointF(has("fx") ? fraction(val("fx"), 0.5) : d.p.g1.x(), has("fy") ? fraction(val("fy"), 0.5) : d.p.g1.y());
    }
    // Children: <stop>; anything else is dropped (animation etc.).
    while (!r.atEnd()) {
        ReadBudget::checkpoint();
        r.readNext();
        if (r.tokenType() == QXmlStreamReader::EndElement) break;
        if (r.tokenType() != QXmlStreamReader::StartElement) continue;
        if (r.name() == QLatin1String("stop")) {
            const QXmlStreamAttributes sa = r.attributes();
            GradientStop st;
            st.offset = std::clamp<qreal>(fraction(sa.value(QStringLiteral("offset")).toString(), 0), 0, 1);
            QString colorStr = sa.value(QStringLiteral("stop-color")).toString();
            QString opStr = sa.value(QStringLiteral("stop-opacity")).toString();
            for (const QString &decl : sa.value(QStringLiteral("style")).toString().split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
                const int c = decl.indexOf(QLatin1Char(':'));
                if (c < 0) continue;
                const QString k = decl.left(c).trimmed(), v = decl.mid(c + 1).trimmed();
                if (k == QLatin1String("stop-color")) colorStr = v; else if (k == QLatin1String("stop-opacity")) opStr = v;
            }
            const Paint pc = Paint::fromSvg(colorStr.isEmpty() ? QStringLiteral("#000000") : colorStr);
            QColor c = pc.kind == Paint::Color ? pc.color : QColor(Qt::black);
            qreal alpha = pc.kind == Paint::Color ? pc.opacity : 1.0;
            if (!opStr.isEmpty()) alpha *= fraction(opStr, 1);
            c.setAlphaF(std::clamp<qreal>(alpha, 0, 1));
            st.color = c;
            st.ink = GradientInk::fromData(sa.value(kOmaNs, QStringLiteral("stop-ink")).toString(), c);
            d.p.stops.append(st);
        }
        r.skipCurrentElement();
    }
    return d;
}

// The colour of a <stop>: stop-color / stop-opacity as attributes or in style="".
QColor stopColor(const QXmlStreamAttributes &sa) {
    QString colorStr = sa.value(QStringLiteral("stop-color")).toString();
    QString opStr = sa.value(QStringLiteral("stop-opacity")).toString();
    for (const QString &decl : sa.value(QStringLiteral("style")).toString().split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
        const int c = decl.indexOf(QLatin1Char(':'));
        if (c < 0) continue;
        const QString k = decl.left(c).trimmed(), v = decl.mid(c + 1).trimmed();
        if (k == QLatin1String("stop-color")) colorStr = v; else if (k == QLatin1String("stop-opacity")) opStr = v;
    }
    const Paint pc = Paint::fromSvg(colorStr.isEmpty() ? QStringLiteral("#000000") : colorStr);
    QColor c = pc.kind == Paint::Color ? pc.color : QColor(Qt::black);
    qreal alpha = pc.kind == Paint::Color ? pc.opacity : 1.0;
    if (!opStr.isEmpty()) alpha *= fraction(opStr, 1);
    c.setAlphaF(std::clamp<qreal>(alpha, 0, 1));
    return c;
}

// A mesh stop's path: one cubic ("c"/"C") or line ("l"/"L") from `from`.
// Fills the two handles and the end point; straight edges get handles at
// the thirds so every edge is a cubic.
bool meshEdgeFromPath(const QString &path, const QPointF &from, QPointF *h1, QPointF *h2, QPointF *end) {
    const QString s = path.trimmed();
    if (s.isEmpty()) return false;
    const QChar cmd = s.at(0);
    QList<qreal> nums;
    for (const QString &t : s.mid(1).split(SvgIo::numberSeparators(), Qt::SkipEmptyParts)) { bool ok = false; const qreal v = t.toDouble(&ok); if (ok) nums << v; }
    const bool rel = cmd.isLower();
    if ((cmd == QLatin1Char('c') || cmd == QLatin1Char('C')) && nums.size() >= 6) {
        const QPointF base = rel ? from : QPointF(0, 0);
        *h1 = base + QPointF(nums[0], nums[1]); *h2 = base + QPointF(nums[2], nums[3]); *end = base + QPointF(nums[4], nums[5]);
        return true;
    }
    if ((cmd == QLatin1Char('l') || cmd == QLatin1Char('L')) && nums.size() >= 2) {
        *end = (rel ? from : QPointF(0, 0)) + QPointF(nums[0], nums[1]);
        *h1 = from + (*end - from) / 3; *h2 = from + (*end - from) * 2 / 3;
        return true;
    }
    return false;
}

// An edge through anchor points, as omavector:path carries it: cubics in
// a row, each from where the last one ended.
QList<MeshGradient::Cubic> meshChainFromPath(const QString &path, const QPointF &from) {
    QList<MeshGradient::Cubic> chain;
    static const QRegularExpression command(QStringLiteral("([cC])([^cC]*)"));
    QPointF at = from;
    for (auto it = command.globalMatch(path); it.hasNext();) {
        const auto match = it.next();
        QList<qreal> nums;
        for (const QString &t : match.captured(2).split(SvgIo::numberSeparators(), Qt::SkipEmptyParts)) { bool ok = false; const qreal v = t.toDouble(&ok); if (!ok) return {}; nums << v; }
        if (nums.size() != 6) return {};
        const QPointF base = match.captured(1) == QLatin1String("c") ? at : QPointF();
        chain.append({at, base + QPointF(nums[0], nums[1]), base + QPointF(nums[2], nums[3]), base + QPointF(nums[4], nums[5])});
        at = chain.last()[3];
    }
    return chain;
}

// <meshgradient> (SVG 2, as Inkscape writes it): rows of patches, each a
// run of <stop path=… stop-color=…>. The first patch carries four edges
// clockwise from its top-left corner (top, right, bottom, left); later
// patches in the row omit the left edge and later rows omit the top, both
// shared with a neighbour. A stop's colour is its edge's start corner.
struct TensorMeshError : std::runtime_error { using std::runtime_error::runtime_error; };
// Fields separated by whitespace (and commas when asked), without
// compiling a regular expression for every element or mesh patch.
QStringList fieldsOf(QStringView text, bool commas) {
    QStringList out; qsizetype start = -1;
    for (qsizetype i = 0; i <= text.size(); ++i) {
        const bool separator = i == text.size() || text[i].isSpace() || (commas && text[i] == u',');
        if (!separator) { if (start < 0) start = i; continue; }
        if (start >= 0) { out << text.mid(start, i - start).toString(); start = -1; }
    }
    return out;
}

// The first pass normally counts every definition while preserving its XML.
// Direct mesh reads must count even children which the mesh reader discards.
// Later reads of the preserved definitions have already paid that budget.
class MeshTokens {
    QXmlStreamReader &xml;
    bool counted;
    struct Level { ReadBudget::XmlPart part; std::unique_ptr<ReadBudget::NodeScope> scope; };
    std::vector<Level> levels;
    void enter() {
        const auto part = ReadBudget::xmlPart(xml.name(), xml.namespaceUri(),
            levels.empty() ? ReadBudget::XmlPart::Other : levels.back().part);
        levels.push_back({part, std::make_unique<ReadBudget::NodeScope>(part)});
    }
public:
    MeshTokens(QXmlStreamReader &reader, bool count) : xml(reader), counted(count) { if (counted) enter(); }
    void next() {
        if (counted && xml.isEndElement() && !levels.empty()) levels.pop_back();
        ReadBudget::checkpoint(); xml.readNext();
        if (counted && xml.isStartElement()) enter();
    }
    void skip() {
        if (!counted) { xml.skipCurrentElement(); return; }
        if (!xml.isStartElement()) return;
        int depth = 1;
        while (depth && !xml.atEnd()) {
            next();
            if (xml.isStartElement()) ++depth;
            else if (xml.isEndElement()) --depth;
        }
    }
};

Paint readMesh(QXmlStreamReader &r, bool countNodes = false) {
    MeshTokens tokens(r, countNodes);
    Paint p;
    p.kind = Paint::Mesh;
    p.objectBounds = false;
    const QXmlStreamAttributes a = r.attributes();
    p.ref = a.value(QStringLiteral("id")).toString();
    const QString retainedColour=a.value(kOmaNs,QStringLiteral("colour-field")).toString();
    if(a.hasAttribute(kOmaNs,QStringLiteral("colour-field")) && retainedColour.isEmpty())throw TensorMeshError("Empty mesh colour data.");
    if(retainedColour.size()>24*1024*1024)throw TensorMeshError("Mesh colour data exceeds its size limit.");
    const QPointF origin(fraction(a.value(QStringLiteral("x")).toString(), 0), fraction(a.value(QStringLiteral("y")).toString(), 0));
    if (a.hasAttribute(QStringLiteral("gradientTransform"))) p.gradientTransform = SvgIo::parseTransform(a.value(QStringLiteral("gradientTransform")).toString());
    else if (a.hasAttribute(QStringLiteral("transform"))) p.gradientTransform = SvgIo::parseTransform(a.value(QStringLiteral("transform")).toString());
    p.mesh.bicubic = a.value(QStringLiteral("type")) == QLatin1String("bicubic");
    // Collect rows of patches, each patch a list of (path, colour).
    struct MeshStop { QString path, chain; QColor color; bool smoothStart, smoothEnd; };
    QList<QList<MeshStop>> patches;
    QList<int> rowOf;
    QList<QString> tensorData;
    QList<bool> hasTensorData;
    int row = -1;
    bool sawRow = false;
    while (!r.atEnd()) {
        tokens.next();
        if (r.tokenType() == QXmlStreamReader::EndElement && r.name() == QLatin1String("meshgradient")) break;
        if (r.tokenType() != QXmlStreamReader::StartElement) continue;
        if (r.name() == QLatin1String("meshrow")) { ++row; sawRow = true; continue; }
        if (r.name() == QLatin1String("meshpatch")) {
            hasTensorData.append(r.attributes().hasAttribute(kOmaNs,QStringLiteral("tensor")));
            tensorData.append(r.attributes().value(kOmaNs,QStringLiteral("tensor")).toString());
            if (!sawRow) row = 0;
            QList<MeshStop> stops;
            while (!r.atEnd()) {
                tokens.next();
                if (r.tokenType() == QXmlStreamReader::EndElement && r.name() == QLatin1String("meshpatch")) break;
                if (r.tokenType() == QXmlStreamReader::StartElement && r.name() == QLatin1String("stop")) {
                    const QXmlStreamAttributes sa = r.attributes();
                    stops.append({sa.value(QStringLiteral("path")).toString(), sa.value(kOmaNs, QStringLiteral("path")).toString(), stopColor(sa),
                                  sa.value(kOmaNs,QStringLiteral("smooth-start"))==QLatin1String("1"),
                                  sa.value(kOmaNs,QStringLiteral("smooth-end"))==QLatin1String("1")});
                    tokens.skip();
                } else if (r.tokenType() == QXmlStreamReader::StartElement) tokens.skip();
            }
            patches.append(stops); rowOf.append(std::max(0, row));
            continue;
        }
        tokens.skip();
    }
    if (patches.isEmpty()) return p;
    const int rows = rowOf.last() + 1;
    int cols = 0;
    for (int i = 0; i < rowOf.size(); ++i) if (rowOf[i] == 0) ++cols;
    const bool tensorMesh=hasTensorData.contains(true) || !retainedColour.isEmpty();
    if (tensorMesh) {
        QList<int> counts(rows,0);
        for(int r:rowOf)++counts[r];
        for(int count:counts)if(count!=cols)throw TensorMeshError("Tensor mesh rows must have the same number of patches.");
    }
    if (rows < 1 || cols < 1) return p;
    MeshGradient &m = p.mesh;
    m.rows = rows; m.cols = cols;
    m.corners.resize((rows + 1) * (cols + 1));
    m.hEdges.resize((rows + 1) * cols);
    m.vEdges.resize(rows * (cols + 1));
    QList<int> colCounter(rows, 0);
    for (int i = 0; i < patches.size(); ++i) {
        const int pr = rowOf[i];
        if (pr >= rows) break;
        const int pc = colCounter[pr]++;
        if (pc >= cols) continue;
        const QList<MeshStop> &stops = patches[i];
        // Which edges this patch spells out, in order.
        QList<int> edges;   // 0 top, 1 right, 2 bottom, 3 left
        if (pr == 0) edges << 0;
        edges << 1 << 2;
        if (pc == 0) edges << 3;
        if(tensorMesh && stops.size()!=edges.size())throw TensorMeshError("Tensor mesh boundary stops are incomplete.");
        if (pr == 0 && pc == 0) m.corner(0, 0).pos = origin;
        int si = 0;
        for (int e : edges) {
            if (si >= stops.size()) break;
            const QString path = stops[si].path;
            const QString chainPath = stops[si].chain;
            const QColor col = stops[si].color;
            const bool smoothStart = stops[si].smoothStart, smoothEnd = stops[si].smoothEnd;
            ++si;
            int sr, sc, er, ec;   // start and end corners
            switch (e) {
            case 0: sr = pr; sc = pc; er = pr; ec = pc + 1; break;
            case 1: sr = pr; sc = pc + 1; er = pr + 1; ec = pc + 1; break;
            case 2: sr = pr + 1; sc = pc + 1; er = pr + 1; ec = pc; break;
            default: sr = pr + 1; sc = pc; er = pr; ec = pc; break;
            }
            const QPointF from = m.corner(sr, sc).pos;
            const QList<MeshGradient::Cubic> chain = chainPath.isEmpty() ? QList<MeshGradient::Cubic>() : meshChainFromPath(chainPath, from);
            QPointF h1, h2, end;
            QList<QPointF> via;
            if (chain.size() > 1) {
                h1 = chain.first()[1]; h2 = chain.last()[2]; end = chain.last()[3];
                for (int k = 0; k + 1 < chain.size(); ++k) via << chain[k][2] << chain[k][3] << chain[k + 1][1];
            } else if (!meshEdgeFromPath(path, from, &h1, &h2, &end)) {
                if(tensorMesh)throw TensorMeshError("Invalid tensor mesh boundary path.");
                end = from; h1 = h2 = from;
            }
            if (e >= 2) {
                // Stored in the line's own direction: the anchor points run backwards.
                QList<QPointF> back;
                for (int k = via.size() - 1; k >= 0; --k) back << via[k];
                via = back;
            }
            m.corner(sr, sc).color = col;
            // The end corner is new unless a neighbour placed it already (shared edges agree).
            const bool endKnown = (e == 2 && pc > 0) || e == 3;
            if (!endKnown) m.corner(er, ec).pos = end;
            switch (e) {
            case 0: m.hEdges[m.hEdgeIndex(pr, pc)] = {h1, h2, via, smoothStart, smoothEnd}; break;
            case 1: m.vEdges[m.vEdgeIndex(pr, pc + 1)] = {h1, h2, via, smoothStart, smoothEnd}; break;
            case 2: m.hEdges[m.hEdgeIndex(pr + 1, pc)] = {h2, h1, via, smoothEnd, smoothStart}; break;   // stored left → right
            default: m.vEdges[m.vEdgeIndex(pr, pc)] = {h2, h1, via, smoothEnd, smoothStart}; break;     // stored top → bottom
            }
        }
    }
    for(int i=0;i<tensorData.size();++i) {
        if(!hasTensorData[i])continue;
        ReadBudget::checkpoint();
        const QString text=tensorData[i];
        if(text.size()>512)throw TensorMeshError("Tensor mesh controls exceed their size limit.");
        const auto fields=fieldsOf(text,true);
        if(fields.size()!=8)throw TensorMeshError("A tensor mesh patch needs four interior controls.");
        std::array<QPointF,4> controls;
        for(int j=0;j<8;++j) {
            bool ok=false;const double value=fields[j].toDouble(&ok);
            if(!ok || !std::isfinite(value) || std::abs(value)>1e12)throw TensorMeshError("Invalid tensor mesh interior coordinate.");
            if(j%2)controls[j/2].setY(value);else controls[j/2].setX(value);
        }
        const int pr=rowOf[i],pc=i-pr*cols;
        if(pr<0 || pr>=rows || pc<0 || pc>=cols || !m.cubicPatch(pr,pc))throw TensorMeshError("Tensor mesh controls require four cubic boundary edges.");
        m.tensorInteriors.insert(pr*cols+pc,controls);
    }
    if(!retainedColour.isEmpty()) {
        const auto bytes=QByteArray::fromBase64Encoding(retainedColour.toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
        if(!bytes)throw TensorMeshError("Invalid mesh colour encoding.");
        try{m.restoreColorField(bytes.decoded);}catch(const std::runtime_error &e){ReadBudget::checkpoint();throw TensorMeshError(e.what());}
    }
    return p;
}

// Only unique, direct children of a root defs block take this route. Their
// definitions cannot shadow another paint, and container readers do not need
// their raw XML. Nested/duplicate definitions take the ordinary path.
void readRootDefinitions(QXmlStreamReader &r, ReadCtx &ctx) {
    ReadBudget::NodeScope budget;
    const QString space = gradientSpace(r.attributes(), ctx.inherited.value("color-interpolation"));
    while (!r.atEnd()) {
        ReadBudget::checkpoint(); r.readNext();
        if (r.isEndElement()) break;
        if (r.isStartElement()) {
            const QString id = r.attributes().value(QStringLiteral("id")).toString();
            if (r.namespaceUri() == kSvgNs && r.name() == QLatin1String("meshgradient")
                && !id.isEmpty() && !ctx.repeatedIds.contains(id)) {
                Paint paint = readMesh(r, true);
                if (paint.mesh.isValid()) ctx.readMeshes.insert(id, std::move(paint));
            } else appendColourDefinition(ctx.doc.defsXml, r, space);
        } else if (r.isCharacters()) ctx.doc.defsXml += SvgIo::escapeXml(r.text().toString());
        else if (r.isComment()) ctx.doc.defsXml += QStringLiteral("<!--") + r.text().toString() + QStringLiteral("-->");
        else if (r.isProcessingInstruction()) ctx.doc.defsXml += QStringLiteral("<?") + r.processingInstructionTarget().toString() + QLatin1Char(' ') + r.processingInstructionData().toString() + QStringLiteral("?>");
    }
}

// Pull gradients (including those nested in groups) into typed paints; the
// rest of the defs stays raw. Failure leaves the defs untouched.
void extractGradients(Document &doc) {
    if (doc.defsXml.trimmed().isEmpty()) { doc.defsXml.clear(); return; }
    QString wrap = QStringLiteral("<defs xmlns=\"http://www.w3.org/2000/svg\"");
    QMap<QString, QString> ns = doc.namespaces; ns.remove(QString());
    if (!ns.contains(QStringLiteral("xlink"))) ns.insert(QStringLiteral("xlink"), QStringLiteral("http://www.w3.org/1999/xlink"));
    for (auto it = ns.cbegin(); it != ns.cend(); ++it) wrap += QStringLiteral(" xmlns:%1=\"%2\"").arg(it.key(), SvgIo::escapeXml(it.value(), true));
    wrap += QLatin1Char('>') + doc.defsXml + QStringLiteral("</defs>");
    QXmlStreamReader r(wrap);
    QString rest;
    QMap<QString, GradDef> defs;
    QStringList order;
    int depth = 0;
    while (!r.atEnd()) {
        ReadBudget::checkpoint();
        r.readNext();
        if (r.tokenType() == QXmlStreamReader::StartElement) {
            if (!depth) { ++depth; continue; }
            if ((r.name() == QLatin1String("linearGradient") || r.name() == QLatin1String("radialGradient")) && r.namespaceUri() == QLatin1String("http://www.w3.org/2000/svg")) {
                GradDef d = readGradient(r);
                if (d.p.ref.isEmpty()) continue;   // anonymous: nothing can reference it
                defs.insert(d.p.ref, d); order << d.p.ref;
            } else if ((r.name() == QLatin1String("meshgradient") || r.name() == QLatin1String("meshGradient")) && r.namespaceUri() == QLatin1String("http://www.w3.org/2000/svg")) {
                GradDef d; d.p = readMesh(r);
                if (d.p.ref.isEmpty() || !d.p.mesh.isValid()) continue;
                defs.insert(d.p.ref, d); order << d.p.ref;
            } else if (r.name()==QLatin1String("pattern") && r.namespaceUri()==kSvgNs && r.attributes().hasAttribute(kOmaNs,QStringLiteral("freeform"))) {
                const auto a=r.attributes();
                const auto gradient=FreeformGradient::fromJson(a.value(kOmaNs,QStringLiteral("freeform")).toString());
                const QString id=a.value(QStringLiteral("id")).toString();
                if (!gradient.isValid() || id.isEmpty()) { rest+=rawElement(r); continue; }
                GradDef d; d.p.kind=Paint::Freeform; d.p.ref=id; d.p.freeform=gradient;
                d.p.objectBounds=a.value(kOmaNs,QStringLiteral("freeform-units"))!=QLatin1String("userSpaceOnUse");
                d.p.gradientTransform=SvgIo::parseTransform(a.value(kOmaNs,QStringLiteral("freeform-transform")).toString());
                defs.insert(id,d); order<<id; r.skipCurrentElement();
            } else { ++depth; rest += QLatin1Char('<') + r.qualifiedName().toString() + attrsToRaw(r) + QLatin1Char('>'); }
        } else if (r.isEndElement()) {
            if (--depth > 0) rest += QStringLiteral("</") + r.qualifiedName().toString() + QLatin1Char('>');
        } else if (depth && (r.tokenType() == QXmlStreamReader::Characters || r.tokenType() == QXmlStreamReader::EntityReference)) {
            if (!r.isWhitespace()) rest += SvgIo::escapeXml(r.text().toString());
        }
    }
    if (r.hasError()) return;
    // href chains: inherit stops and unset geometry from the referenced gradient.
    for (int pass = 0; pass < 8; ++pass) {
        bool changed = false;
        for (const QString &id : order) {
            GradDef &d = defs[id];
            if (d.href.isEmpty() || !defs.contains(d.href) || d.href == id) continue;
            const GradDef &base = defs[d.href];
            if (d.p.stops.isEmpty() && !base.p.stops.isEmpty()) { d.p.stops = base.p.stops; changed = true; }
            if (!d.hasUnits && base.hasUnits) { d.p.objectBounds = base.p.objectBounds; d.hasUnits = true; changed = true; }
            if (!d.hasTransform && base.hasTransform) { d.p.gradientTransform = base.p.gradientTransform; d.hasTransform = true; changed = true; }
            if (!d.hasSpread && base.hasSpread) { d.p.spread = base.p.spread; d.hasSpread = true; changed = true; }
            if (const int take = base.coords & ~d.coords; take && base.p.kind == d.p.kind) {
                if (take & GradDef::X1) d.p.g1.setX(base.p.g1.x());
                if (take & GradDef::Y1) d.p.g1.setY(base.p.g1.y());
                if (take & GradDef::X2) d.p.g2.setX(base.p.g2.x());
                if (take & GradDef::Y2) d.p.g2.setY(base.p.g2.y());
                if (take & GradDef::R) d.p.radius = base.p.radius;
                d.coords |= take; d.hasCoords = true; changed = true;
            }
        }
        if (!changed) break;
    }
    // A radial gradient with no focus of its own focuses on its centre,
    // wherever inheritance left that.
    for (const QString &id : order) {
        GradDef &d = defs[id];
        if (d.p.kind != Paint::Radial) continue;
        if (!(d.coords & GradDef::X2)) d.p.g2.setX(d.p.g1.x());
        if (!(d.coords & GradDef::Y2)) d.p.g2.setY(d.p.g1.y());
    }
    doc.defsXml = rest;
    for (const QString &id : order) doc.gradients.insert(id, defs[id].p);
}

QString refId(const QString &ref) {
    // url(#id) | url('#id') | url("#id")
    QString s = ref.trimmed();
    if (!s.startsWith(QLatin1String("url("))) return {};
    s = s.mid(4);
    if (const int close = s.indexOf(QLatin1Char(')')); close >= 0) s = s.left(close);   // "url(#id) #fallback"
    else if (s.endsWith(QLatin1Char(')'))) s.chop(1);
    s = s.trimmed(); if (s.startsWith(QLatin1Char('\'')) || s.startsWith(QLatin1Char('"'))) s = s.mid(1); if (s.endsWith(QLatin1Char('\'')) || s.endsWith(QLatin1Char('"'))) s.chop(1);
    return s.startsWith(QLatin1Char('#')) ? s.mid(1) : QString();
}

// Every node the editor models: the tree plus the content of every def,
// so a gradient, pattern, clip or symbol used inside a symbol resolves too.
std::vector<Node *> allModelNodes(Document &doc) {
    std::vector<Node *> all;
    doc.root()->collect(all);
    for (auto &d : doc.symbols) if (d.content) d.content->collect(all);
    for (auto &d : doc.clips) if (d.content) d.content->collect(all);
    for (auto &d : doc.patterns) if (d.content) d.content->collect(all);
    return all;
}

// Every paint a node carries: the base pair and each extra's.
std::vector<Paint *> allPaints(Node *n) {
    std::vector<Paint *> out{&n->style.fill, &n->style.stroke.paint};
    for (AppearanceItem &it : n->style.extras) out.push_back(&it.activePaint());
    return out;
}

QList<QPointF> strokeProfile(const QString &value) {
    QList<QPointF> profile;
    for(const QString &point:value.split(QLatin1Char(' '),Qt::SkipEmptyParts)) {
        const QStringList pair=point.split(QLatin1Char(':'));
        if(pair.size()==2)profile.append(QPointF(pair[0].toDouble(),pair[1].toDouble()));
    }
    return profile;
}

// <omavector:appearance>: the extras and effects plain SVG has
// no words for. Fill and stroke children carry ordinary presentation
// attributes, so the same parser reads them; effect children are a type
// plus parameters. `raw` is the element's inner XML.
void parseAppearanceXml(const QString &raw, Style &st) {
    QXmlStreamReader r(QStringLiteral("<w xmlns=\"%1\" xmlns:omavector=\"%2\">").arg(kSvgNs, kOmaNs) + raw + QStringLiteral("</w>"));
    QList<QPair<QString, Effect>> onRows;   // effects that belong to a row, assigned once every row is read
    while (!r.atEnd()) {
        ReadBudget::checkpoint();
        r.readNext();
        if (r.tokenType() != QXmlStreamReader::StartElement) continue;
        const QString name = r.name().toString();
        const QXmlStreamAttributes a = r.attributes();
        if (name == QLatin1String("fill") || name == QLatin1String("stroke")) {
            AppearanceItem it;
            it.kind = name == QLatin1String("fill") ? AppearanceItem::Fill : AppearanceItem::Stroke;
            NodeProps tmp;
            tmp.style.fill = Paint::none();
            tmp.style.stroke.paint = Paint::none();
            QMap<QString, QString> leftover;
            for (const QXmlStreamAttribute &at : a) {
                const QString q = at.name().toString(), v = at.value().toString();
                if(at.namespaceUri()==kOmaNs) {
                    if(q==QLatin1String("stroke-profile"))tmp.style.stroke.profile=strokeProfile(v);
                    else if(q==QLatin1String("marker-start"))tmp.style.stroke.markerStart=v;
                    else if(q==QLatin1String("marker-end"))tmp.style.stroke.markerEnd=v;
                    else if(q==QLatin1String("marker-scale"))tmp.style.stroke.markerScale=std::max<qreal>(.01,v.toDouble());
                } else if (q == QLatin1String("enabled")) it.enabled = v != QLatin1String("false");
                else if (q == QLatin1String("style")) {
                    for (const QString &decl : v.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
                        const int c = decl.indexOf(QLatin1Char(':'));
                        if (c > 0) applyStyleProp(tmp, decl.left(c).trimmed(), decl.mid(c + 1).trimmed(), leftover);
                    }
                } else applyStyleProp(tmp, q, v, leftover);
            }
            if (it.kind == AppearanceItem::Fill) it.paint = tmp.style.fill; else it.stroke = tmp.style.stroke;
            it.activePaint().readPrintData(a.value(QStringLiteral("print-data")).toString());
            it.activePaint().pdfSource=a.value(QStringLiteral("pdf-source")).toString();
            it.blend = tmp.style.blend;
            st.extras.append(it);
        } else if (name == QLatin1String("effect")) {
            const QString type = a.value(QStringLiteral("type")).toString();
            if (type.isEmpty()) continue;
            Effect e = Effects::make(type);
            e.enabled = a.value(QStringLiteral("enabled")) != QLatin1String("false");
            if (a.hasAttribute(QStringLiteral("color"))) { const int al = e.color.alpha(); e.color = QColor(a.value(QStringLiteral("color")).toString()); e.color.setAlpha(al); }
            if (a.hasAttribute(QStringLiteral("opacity"))) e.color.setAlphaF(std::clamp<qreal>(a.value(QStringLiteral("opacity")).toDouble(), 0, 1));
            for (const QXmlStreamAttribute &at : a) {
                const QString q = at.name().toString();
                if (q == QLatin1String("type") || q == QLatin1String("enabled") || q == QLatin1String("color") || q == QLatin1String("opacity") || q == QLatin1String("on")) continue;
                bool ok = false; const qreal v = at.value().toDouble(&ok);
                if (ok) e.params.insert(q, v);
            }
            const QString on = a.value(QStringLiteral("on")).toString();
            if (on.isEmpty()) st.effects.append(e); else onRows.append({on, e});
        }
    }
    for (const auto &pr : onRows) { if (QList<Effect> *list = st.itemEffects(pr.first)) list->append(pr.second); else st.effects.append(pr.second); }
}

// The fallback <filter> a save wrote for browsers is regenerated on the
// next save, so the copy in the file is dropped along with its id.
void stripFallbackFilters(Document &doc) {
    static const QRegularExpression rx(QStringLiteral("<filter\\b[^>]*omavector:fallback=\"true\"[^>]*>.*?</filter>\\s*"), QRegularExpression::DotMatchesEverythingOption);
    static const QRegularExpression idRx(QStringLiteral("\\bid=\"([^\"]*)\""));
    QRegularExpressionMatchIterator it = rx.globalMatch(doc.defsXml);
    while (it.hasNext()) { const QRegularExpressionMatch m = idRx.match(it.next().captured(0)); if (m.hasMatch()) doc.foreignIds.remove(m.captured(1)); }
    doc.defsXml.remove(rx);
}

void resolveGradientPaints(Document &doc) {
    if (doc.gradients.isEmpty()) return;
    std::vector<Node *> all = allModelNodes(doc);
    for (Node *n : all) {
        auto paints=allPaints(n);
        for (auto &o : n->overrides) { if (o.fill) paints.push_back(&*o.fill); if (o.stroke) paints.push_back(&*o.stroke); }
        for (Paint *p : paints) {
            if (p->kind != Paint::Reference) continue;
            const QString id = refId(p->ref);
            if (id.isEmpty() || !doc.gradients.contains(id)) continue;
            const qreal op = p->opacity; const bool overprint=p->overprint; const QString source=p->pdfSource;
            *p = doc.gradients.value(id);
            p->opacity = op; p->overprint=overprint; if(!source.isEmpty())p->pdfSource=source;
        }
    }
}

// The story inside <text>: chunks of characters, <tspan>s that start a
// new line when they move to another baseline (or carry our hard-break
// marker), and a <textPath> that turns the whole thing into text on a path.
// Whitespace collapses the way SVG renders it. `positionedBySpans` says the
// <text> gave no x/y of its own, as other applications write it: the first
// span then places the text and the spans' baselines give the leading.
void readTextStory(Node &n, const QString &inner, ReadCtx &ctx, bool positionedBySpans) {
    QString wrap = QStringLiteral("<text xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" xmlns:omavector=\"%1\"").arg(kOmaNs);
    for (auto it = ctx.doc.namespaces.cbegin(); it != ctx.doc.namespaces.cend(); ++it)
        if (!it.key().isEmpty() && it.key() != QLatin1String("xlink") && it.key() != QLatin1String("omavector")) wrap += QStringLiteral(" xmlns:%1=\"%2\"").arg(it.key(), SvgIo::escapeXml(it.value(), true));
    wrap += QLatin1Char('>') + inner + QStringLiteral("</text>");
    QXmlStreamReader r(wrap);
    QString story;
    bool first = true, any = false;
    const bool area = n.text.kind == TextData::Area;
    bool privateBreak = false, preserveMarkup = false;
    auto modeledFormat = [](const QString &name, const QString &value) {
        const QString v = value.trimmed(), keyword = v.toLower();
        if (v.isEmpty() || v.contains(QLatin1Char('!')) || keyword == QLatin1String("inherit")
            || keyword == QLatin1String("initial") || keyword == QLatin1String("unset")
            || keyword == QLatin1String("revert") || keyword == QLatin1String("revert-layer")) return false;
        if (name == QLatin1String("fill")) {
            const Paint paint = Paint::fromSvg(v);
            return paint.kind == Paint::Color && paint.opacity == 1
                && keyword != QLatin1String("currentcolor") && keyword != QLatin1String("transparent");
        }
        if (name == QLatin1String("font-size") || name == QLatin1String("letter-spacing")
            || name == QLatin1String("baseline-shift")) {
            bool ok = false;
            const qreal number = v.toDouble(&ok);
            return ok && std::isfinite(number) && (name != QLatin1String("font-size") || number > 0);
        }
        if (name == QLatin1String("font-weight")) {
            if (value != v) return false;
            bool ok = false;
            const int weight = v.toInt(&ok);
            return v == QLatin1String("normal") || v == QLatin1String("bold") || (ok && weight >= 1 && weight <= 1000);
        }
        if (name == QLatin1String("font-style"))
            return value == v && (v == QLatin1String("normal") || v == QLatin1String("italic") || v == QLatin1String("oblique"));
        return (name == QLatin1String("font-family") || name == QLatin1String("text-decoration"))
            && !v.contains(QLatin1Char('(')) && (name != QLatin1String("font-family") || !v.contains(QLatin1Char(',')));
    };
    // Formatting on a tspan (font, fill, spacing) becomes a run over the
    // characters it encloses; the stack follows the nesting.
    QList<QVariantMap> fmtStack;
    QList<bool> spaceStack{ctx.preserveSpace};
    int preservedEnd = 0;
    QList<TextRun> runs;
    QList<qreal> lineYs;      // the baseline each line's spans named
    if (!positionedBySpans) lineYs << n.text.pos.y();   // characters before any span sit on the text's own baseline
    auto currentFmt = [&]() { QVariantMap m; for (const QVariantMap &f : fmtStack) for (auto it = f.cbegin(); it != f.cend(); ++it) m.insert(it.key(), it.value()); return m; };
    // A span's formatting sits in presentation attributes or in style="",
    // which wins.
    auto fmtOf = [&](const QXmlStreamAttributes &a) {
        QMap<QString, QString> decl;
        for (const QXmlStreamAttribute &at : a) if (at.namespaceUri().isEmpty() && at.name() != QLatin1String("style")) decl.insert(at.name().toString(), at.value().toString());
        for (const QString &d : a.value(QStringLiteral("style")).toString().split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
            const int c = d.indexOf(QLatin1Char(':'));
            if (c > 0) decl.insert(d.left(c).trimmed(), d.mid(c + 1).trimmed());
        }
        QVariantMap m;
        auto has = [&](const char *k) { return decl.contains(QLatin1String(k)); };
        auto v = [&](const char *k) { return decl.value(QLatin1String(k)); };
        if (has("font-family")) {
            const FontChoice c = fontChoice(v("font-family"));
            m.insert(QStringLiteral("family"), c.family);
            if (c.weight) m.insert(QStringLiteral("weight"), c.weight);
            if (c.italic) m.insert(QStringLiteral("italic"), true);
        }
        if (has("font-size")) m.insert(QStringLiteral("size"), num(v("font-size"), 16));
        if (has("font-weight")) { const QString w = v("font-weight"); m.insert(QStringLiteral("weight"), w == QLatin1String("bold") ? 700 : w == QLatin1String("normal") ? 400 : w.toInt() > 0 ? w.toInt() : 400); }
        if (has("font-style")) m.insert(QStringLiteral("italic"), v("font-style") == QLatin1String("italic") || v("font-style") == QLatin1String("oblique"));
        if(has("font-feature-settings")) {
            const auto parsed=parseTagSettings(v("font-feature-settings"));QVariantMap features;
            for(auto it=parsed.cbegin();it!=parsed.cend();++it)features.insert(it.key(),int(it.value()));
            if(!features.isEmpty())m.insert(QStringLiteral("features"),features);
        }
        if (has("fill")) { const Paint p = Paint::fromSvg(v("fill")); if (p.kind == Paint::Color) m.insert(QStringLiteral("fill"), p.color.name(QColor::HexRgb).toUpper()); }
        if (a.hasAttribute(kOmaNs, QStringLiteral("fill-source"))) m.insert(QStringLiteral("fillSource"), a.value(kOmaNs, QStringLiteral("fill-source")).toString());
        if (has("letter-spacing")) {
            // An em is the size in force for the span.
            const QString spacing = v("letter-spacing").trimmed();
            const qreal size = m.contains(QStringLiteral("size")) ? m.value(QStringLiteral("size")).toDouble() : currentFmt().value(QStringLiteral("size"), n.text.size).toDouble();
            m.insert(QStringLiteral("tracking"), spacing.endsWith(QLatin1String("em")) ? spacing.chopped(2).toDouble() * size : num(spacing));
        }
        if (has("baseline-shift")) m.insert(QStringLiteral("baselineShift"), num(v("baseline-shift")));
        if (has("text-decoration")) m.insert(QStringLiteral("decoration"), v("text-decoration"));
        // Touch Type: one character's own offset, scale and turn.
        if (a.hasAttribute(kOmaNs, QStringLiteral("dx"))) m.insert(QStringLiteral("dx"), num(a.value(kOmaNs, QStringLiteral("dx")).toString()));
        if (a.hasAttribute(kOmaNs, QStringLiteral("dy"))) m.insert(QStringLiteral("dy"), num(a.value(kOmaNs, QStringLiteral("dy")).toString()));
        if (a.hasAttribute(kOmaNs, QStringLiteral("scale"))) m.insert(QStringLiteral("glyphScale"), num(a.value(kOmaNs, QStringLiteral("scale")).toString(), 1));
        if (a.hasAttribute(kOmaNs, QStringLiteral("rotate"))) m.insert(QStringLiteral("glyphRotate"), num(a.value(kOmaNs, QStringLiteral("rotate")).toString()));
        return m;
    };
    auto noteRun = [&](int start, int len) {
        const QVariantMap m = currentFmt();
        if (m.isEmpty() || len <= 0) return;
        if (!runs.isEmpty() && runs.last().start + runs.last().length == start && runs.last().props == m) runs.last().length += len;
        else runs << TextRun{start, len, m};
    };
    auto newLine = [&](bool hard, bool explicitBreak, bool soft) {
        // A positioned first span establishes the baseline; an explicit
        // break before any characters represents an empty first line.
        if (!any && !explicitBreak) return;
        const int start=story.size();
        story += soft ? QChar(0x2028) : (area && !hard) ? QLatin1Char(' ') : QLatin1Char('\n');
        if (explicitBreak) { noteRun(start,1); any=true; }
    };
    while (!r.atEnd()) {
        ReadBudget::checkpoint();
        r.readNext();
        if (r.tokenType() == QXmlStreamReader::EndElement) {
            if (r.name() == QLatin1String("tspan") && !fmtStack.isEmpty()) fmtStack.removeLast();
            if (spaceStack.size() > 1) spaceStack.removeLast();
            continue;
        }
        if (r.tokenType() == QXmlStreamReader::StartElement) {
            if (first) { first = false; continue; }   // the wrapper itself
            const QXmlStreamAttributes a = r.attributes();
            // Native import uses unpositioned spans with private hard breaks.
            // Only those stories may replace their original XML with public
            // SVG baselines; foreign or manually positioned markup stays intact.
            if (!svgElement(r, "tspan")) preserveMarkup = true;
            for (const QXmlStreamAttribute &at : a) {
                const QString name = at.name().toString(), value = at.value().toString();
                if (at.namespaceUri().isEmpty()) {
                    if (name == QLatin1String("style")) {
                        for (const QString &declaration : value.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
                            const int colon = declaration.indexOf(QLatin1Char(':'));
                            if (colon <= 0 || !modeledFormat(declaration.left(colon).trimmed(), declaration.mid(colon + 1).trimmed())) preserveMarkup = true;
                        }
                    } else if (!modeledFormat(name, value)) preserveMarkup = true;
                } else if (at.namespaceUri() == kOmaNs) {
                    if (name != QLatin1String("br") && name != QLatin1String("fill-source")
                        && name != QLatin1String("dx") && name != QLatin1String("dy")
                        && name != QLatin1String("scale") && name != QLatin1String("rotate")) preserveMarkup = true;
                } else if (at.namespaceUri() != QLatin1String("http://www.w3.org/XML/1998/namespace")
                           || name != QLatin1String("space")) preserveMarkup = true;
            }
            const auto space = a.value(QStringLiteral("http://www.w3.org/XML/1998/namespace"), QStringLiteral("space"));
            spaceStack << (space == QLatin1String("preserve") ? true : space == QLatin1String("default") ? false : spaceStack.last());
            if (r.name() == QLatin1String("tspan")) {
                const bool hard = a.value(kOmaNs, QStringLiteral("br")) == QLatin1String("1");
                const bool soft = a.value(kOmaNs, QStringLiteral("br")) == QLatin1String("2");
                privateBreak |= (hard || soft) && svgElement(r, "tspan");
                // A span that names its baseline starts a line only when that
                // baseline is a new one: a styled or kerned stretch repeats
                // the baseline it is already on.
                auto firstNumber = [](const QString &list) { return num(list.split(SvgIo::numberSeparators(), Qt::SkipEmptyParts).value(0)); };
                bool breaks = hard || soft || a.hasAttribute(QStringLiteral("x")) || a.hasAttribute(QStringLiteral("dy"));
                // A span that also turns its glyph is one character placed by
                // hand (text on a path, as Illustrator saves it): it stays in
                // the line, in reading order.
                if (!hard && !soft && a.hasAttribute(QStringLiteral("rotate"))) breaks = false;
                else if (a.hasAttribute(QStringLiteral("y"))) {
                    const qreal y = firstNumber(a.value(QStringLiteral("y")).toString());
                    if (!hard && !soft) breaks = !lineYs.isEmpty() && std::abs(y - lineYs.last()) > 0.01;
                    if (lineYs.isEmpty() || std::abs(y - lineYs.last()) > 0.01) lineYs << y;
                    if (!any && positionedBySpans) {
                        n.text.pos.setY(y);
                        if (a.hasAttribute(QStringLiteral("x"))) n.text.pos.setX(firstNumber(a.value(QStringLiteral("x")).toString()));
                    }
                }
                if (breaks) newLine(hard || !area, soft || (hard && !area), soft);
                fmtStack << fmtOf(a);
            } else if (r.name() == QLatin1String("textPath")) {
                QString href = a.value(QStringLiteral("href")).toString();
                if (href.isEmpty()) href = a.value(QStringLiteral("http://www.w3.org/1999/xlink"), QStringLiteral("href")).toString();
                if (href.startsWith(QLatin1Char('#'))) { n.text.kind = TextData::OnPath; n.text.pathRef = href.mid(1); }
                const QString so = a.value(QStringLiteral("startOffset")).toString().trimmed();
                if (so.endsWith(QLatin1Char('%'))) n.text.startOffset = so.chopped(1).toDouble() / 100;
                else if (!so.isEmpty()) n.extraAttrs.insert(QStringLiteral("__startLen"), so);   // resolved once the path is known
            }
        } else if (r.tokenType() == QXmlStreamReader::Characters || r.tokenType() == QXmlStreamReader::EntityReference) {
            QString t = r.text().toString();
            if (spaceStack.last()) {
                t.replace(QLatin1Char('\n'), QLatin1Char(' '));
                t.replace(QLatin1Char('\r'), QLatin1Char(' '));
                const int start = story.size();
                story += t;
                noteRun(start, t.size());
                preservedEnd = story.size();
                any |= !t.isEmpty();
                continue;
            }
            t.replace(QRegularExpression(QStringLiteral("\\s+")), QStringLiteral(" "));
            if (t.trimmed().isEmpty()) { if (any && !t.isEmpty() && !story.endsWith(QLatin1Char(' ')) && !story.endsWith(QLatin1Char('\n'))) story += QLatin1Char(' '); continue; }
            if (any && !story.endsWith(QLatin1Char(' ')) && !story.endsWith(QLatin1Char('\n')) && t.startsWith(QLatin1Char(' '))) story += QLatin1Char(' ');
            const int runStart = story.size();
            story += t.trimmed();
            noteRun(runStart, story.size() - runStart);
            if (t.endsWith(QLatin1Char(' '))) story += QLatin1Char(' ');
            any = true;
        }
    }
    if (r.hasError()) { QString plain = inner; plain.remove(QRegularExpression(QStringLiteral("<[^>]*>"))); story = plain.simplified(); }
    while (story.size() > preservedEnd && story.endsWith(QLatin1Char(' '))) story.chop(1);
    if (positionedBySpans && lineYs.size() > 1 && n.text.lineHeight == 0 && lineYs.last() > lineYs.first())
        n.text.lineHeight = (lineYs.last() - lineYs.first()) / (lineYs.size() - 1);
    n.text.text = story;
    if (!r.hasError() && n.text.kind == TextData::Point && (story.contains(QLatin1Char('\n')) || story.contains(QChar(0x2028)))
        && privateBreak && !preserveMarkup && n.text.svgPositions.isEmpty()
        && !n.extraAttrs.contains(QStringLiteral("textLength")) && !n.extraAttrs.contains(QStringLiteral("lengthAdjust")))
        n.extraAttrs.insert(QStringLiteral("__pointBreakLayout"), QStringLiteral("true"));
    n.text.runs.clear();
    for (const TextRun &ru : runs) if (ru.start < story.size()) n.text.runs << TextRun{ru.start, std::min(ru.length, int(story.size()) - ru.start), ru.props};
}

// A textPath startOffset given as a length needs the path's length.
void resolveTextPaths(Document &doc) {
    for (Node *n : allModelNodes(doc)) {
        if (n->type != NodeType::Text || !n->extraAttrs.contains(QStringLiteral("__startLen"))) continue;
        const qreal len = n->extraAttrs.take(QStringLiteral("__startLen")).toDouble();
        const QPainterPath g = n->textPathGeometry();
        n->text.startOffset = g.length() > 0 ? std::clamp<qreal>(len / g.length(), 0, 1) : 0;
        n->extraAttrs.insert(QStringLiteral("__textsig"), n->text.signature());
    }
}

void readChildren(QXmlStreamReader &r, Node *into, ReadCtx &ctx) {
    while (!r.atEnd()) {
        ReadBudget::checkpoint();
        r.readNext();
        if (r.tokenType() == QXmlStreamReader::EndElement) return;
        if (r.tokenType() != QXmlStreamReader::StartElement) continue;
        // A prefix declared on an inner element is declared on the root when saved.
        for (const QXmlStreamNamespaceDeclaration &d : r.namespaceDeclarations())
            if (!d.prefix().isEmpty() && !ctx.doc.namespaces.contains(d.prefix().toString())) ctx.doc.namespaces.insert(d.prefix().toString(), d.namespaceUri().toString());
        // A title names its group unless a label already did (an imported page keeps "Artboard 2").
        if (svgElement(r,"title")) { const QString title = r.readElementText(QXmlStreamReader::IncludeChildElements); if (into->name.isEmpty()) into->name = title; continue; }
        if (r.namespaceUri() == kOmaNs && r.name() == QLatin1String("appearance")) { parseAppearanceXml(rawInner(r), into->style); continue; }
        if (auto child = readElement(r, ctx, false)) into->appendChild(std::move(child));
    }
}

std::unique_ptr<Node> readElement(QXmlStreamReader &r, ReadCtx &ctx, bool topLevel) {
    ReadBudget::NodeScope nodeBudget;
    // Illustrator emits gradients beside their shapes, including inside groups
    // and symbol content. They are paint definitions, not selectable artwork.
    if (isGradientElement(r)) { appendColourDefinition(ctx.inlineGradients, r, ctx.inherited.value("color-interpolation")); return {}; }
    const QString local = r.name().toString();
    const bool svgNs = r.namespaceUri() == kSvgNs || r.namespaceUri().isEmpty();
    // Illustrator also writes <defs> and clip paths beside the artwork that
    // uses them. Ids are document-wide, so they join the top-level definitions.
    if (!topLevel && svgNs) {
        if (local == QLatin1String("defs")) { appendColourDefinition(ctx.inlineDefs, r, ctx.inherited.value("color-interpolation"), true); return {}; }
        if (local == QLatin1String("clipPath") || local == QLatin1String("mask") || local == QLatin1String("pattern") || local == QLatin1String("symbol")) { ctx.inlineDefs += rawElement(r); return {}; }
    }
    if(svgNs && local==QLatin1String("g") && r.attributes().value(kOmaNs,QStringLiteral("clip-raster-phase"))==QLatin1String("v1")) {
        QString marker;
        for(const auto &a:r.attributes())if(a.namespaceUri()==kOmaNs && a.name()==QLatin1String("clip-raster-phase"))marker=a.qualifiedName().toString();
        QString raw=rawElement(r);const QString hash=clipProjectionHash(raw,&ctx.doc);
        raw.remove(QRegularExpression(QStringLiteral("\\s")+QRegularExpression::escape(marker)+QStringLiteral("=\"[^\"]*\"")));
        const QString wrapper=clipXmlWrapper(raw,&ctx.doc);
        QXmlStreamReader nested(wrapper);
        if(nested.readNextStartElement() && nested.readNextStartElement()) {
            auto result=readElement(nested,ctx,topLevel);
            if(result&&!hash.isEmpty())result->extraAttrs.insert(QStringLiteral("__clipRasterHash"),hash);
            return result;
        }
        return {};
    }
    auto n = std::make_unique<Node>();
    QMap<QString, QString> leftoverStyle;
    QMap<QString, QString> pending;   // presentation attributes, applied before style=""
    QString styleAttr;
    const QXmlStreamAttributes attrs = r.attributes();
    const auto parentStyle = ctx.inherited;
    QScopedValueRollback<QMap<QString, QString>> inheritedScope(ctx.inherited);
    QScopedValueRollback<bool> spaceScope(ctx.preserveSpace);
    inheritAttributes(ctx, attrs);

    // Browsers see posed ordinary paths. OmaVector restores the original
    // node (including its shape/text type and editable effect) from this
    // bounded private payload. Invalid/future payloads keep the fallback.
    // An envelope distort is kept the same way (omavector:envelope-source).
    static thread_local int puppetDepth=0;
    const bool liveBoundary=attrs.hasAttribute(kOmaNs,QStringLiteral("live-boundary"));
    const bool characterScale=attrs.hasAttribute(kOmaNs,QStringLiteral("character-scale-source"));
    const QString sourceAttr=characterScale?QStringLiteral("character-scale-source"):liveBoundary?QStringLiteral("live-boundary"):attrs.hasAttribute(kOmaNs,QStringLiteral("puppet-source"))?QStringLiteral("puppet-source"):QStringLiteral("envelope-source");
    if (svgNs && local==QLatin1String("g") && puppetDepth<4 && attrs.hasAttribute(kOmaNs,sourceAttr)) {
        const QString encoded=attrs.value(kOmaNs,sourceAttr).toString();
        if (encoded.size()<=((liveBoundary || characterScale)?4:64)*1024*1024) {
            const QByteArray source=QByteArray::fromBase64(encoded.toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
            QMap<QString,QString> namespaces=ctx.doc.namespaces;
            namespaces.remove(QString());
            namespaces.insert(QStringLiteral("omavector"),kOmaNs);
            namespaces.insert(QStringLiteral("inkscape"),kInkNs);
            namespaces.insert(QStringLiteral("xlink"),QStringLiteral("http://www.w3.org/1999/xlink"));
            QString opening=QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\"");
            for(auto it=namespaces.cbegin();it!=namespaces.cend();++it)
                opening+=QStringLiteral(" xmlns:%1=\"%2\"").arg(it.key(),SvgIo::escapeXml(it.value(),true));
            const QByteArray wrapped=(opening+QLatin1Char('>')).toUtf8()+source+"</svg>";
            bool sourceShapeValid=true;
            if(characterScale) {
                // Reject other roots and forged internal marker attributes
                // before their contents can enter a live document context.
                QXmlStreamReader probe(wrapped);
                bool namedParagraphSource=false;
                sourceShapeValid=probe.readNextStartElement() && probe.readNextStartElement() && svgElement(probe,"text");
                if(sourceShapeValid) {
                    const QByteArray bytes=QByteArray::fromBase64(probe.attributes().value(kOmaNs,QStringLiteral("story")).toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
                    const auto record=QJsonDocument::fromJson(bytes);
                    const auto version=record.object().value(QStringLiteral("version"));
                    namedParagraphSource=version.toDouble()==4 || version.toDouble()==5 || record.object().contains(QStringLiteral("paragraphStyleBindings")) || record.object().contains(QStringLiteral("characterStyleBindings"));
                    sourceShapeValid=record.isObject() && version.isDouble()
                        && (version.toDouble()==3 || version.toDouble()==4 || version.toDouble()==5);
                    probe.skipCurrentElement();
                    while(!probe.atEnd()) {
                        probe.readNext();
                        if(probe.isStartElement() || (probe.isCharacters() && !probe.isWhitespace())) sourceShapeValid=false;
                    }
                    sourceShapeValid &= !probe.hasError();
                }
                if (namedParagraphSource && !sourceShapeValid)
                    ctx.paragraphStyleError=QStringLiteral("Invalid named-paragraph character-scale source.");
            }
            QXmlStreamReader saved(wrapped); QScopedValueRollback<int> guard(puppetDepth,puppetDepth+1);
            if (sourceShapeValid && !source.isEmpty() && saved.readNextStartElement() && saved.readNextStartElement()) {
                Document isolatedDocument;
                isolatedDocument.namespaces=ctx.doc.namespaces;
                ReadCtx isolated{isolatedDocument};
                isolated.inherited=ctx.inherited;isolated.preserveSpace=ctx.preserveSpace;isolated.viewport=ctx.viewport;
                isolated.fontPrograms=ctx.fontPrograms;
                auto original=readElement(saved,characterScale?isolated:ctx,topLevel);
                if (!isolated.fontError.isEmpty())ctx.fontError=isolated.fontError;
                if (characterScale && !isolated.paragraphStyleError.isEmpty())
                    ctx.paragraphStyleError=isolated.paragraphStyleError;
                bool valid=false;
                if(original&&liveBoundary)valid=original->livePaintSource>0&&!original->isContainer();
                if(original&&characterScale) {
                    valid=original->type==NodeType::Text && original->extraAttrs.value(QStringLiteral("__characterScaleStory"))==QLatin1String("true")
                        && original->text.hasValidCharacterScales() && TextLayout::characterScaleProblem(original->text).isEmpty();
                    // The owned source contains one text node, not an arbitrary
                    // collection whose remaining content could be discarded.
                    while(!saved.atEnd()) {
                        saved.readNext();
                        if(saved.isStartElement() || (saved.isCharacters() && !saved.isWhitespace())) valid=false;
                    }
                }
                if (original && !characterScale) for (const Effect &e:original->style.effects) if ((e.type==QLatin1String("puppet") && PuppetWarp::fromParameters(e.params).isValid()) || (e.type==QLatin1String("envelope") && Effects::envelopeMesh(e).isValid())) valid=true;
                if (!saved.hasError() && valid) {
                    if(characterScale) ctx.doc.namespaces=isolatedDocument.namespaces;
                    r.skipCurrentElement(); return original;
                }
            }
        }
    }

    NodeType type = NodeType::Unknown;
    if (svgNs) {
        if (local == QLatin1String("g")) type = topLevel || attrs.value(kInkNs, QStringLiteral("groupmode")) == QLatin1String("layer")
            || attrs.value(kOmaNs, QStringLiteral("layer")) == QLatin1String("true") ? NodeType::Layer : NodeType::Group;
        else if (local == QLatin1String("svg")) type = NodeType::Group;
        else if (local == QLatin1String("rect")) type = NodeType::Rect;
        else if (local == QLatin1String("ellipse") || local == QLatin1String("circle")) type = NodeType::Ellipse;
        else if (local == QLatin1String("path")) type = NodeType::Path;
        else if (local == QLatin1String("line")) type = NodeType::Line;
        else if (local == QLatin1String("polyline") || local == QLatin1String("polygon")) type = NodeType::Path;
        else if (local == QLatin1String("text")) type = NodeType::Text;
        else if (local == QLatin1String("image")) type = NodeType::Image;
        else if (local == QLatin1String("use")) type = NodeType::Use;
    }
    n->type = type;
    // Top-level groups that are plainly not layers (they carry a transform or
    // are Inkscape non-layer groups) still become layers: a layer is only an
    // editing notion, the SVG written back is identical.
    if (type == NodeType::Layer && attrs.hasAttribute(kInkNs, QStringLiteral("groupmode")) && attrs.value(kInkNs, QStringLiteral("groupmode")) != QLatin1String("layer"))
        n->type = NodeType::Group;

    qreal cx = 0, cy = 0, rxv = 0, ryv = 0, x = 0, y = 0, w = 0, h = 0;
    QString points, d;
    // A <path> that is really an arc of an ellipse carries the ellipse with it.
    bool hasArc = false; qreal arcStart = 0, arcEnd = 0, ocx = 0, ocy = 0, orx = 0, ory = 0; QString arcKind;
    for (const QXmlStreamAttribute &a : attrs) {
        const QString q = a.qualifiedName().toString();
        const QString v = a.value().toString();
        const bool plain = a.namespaceUri().isEmpty();
        if (plain && q == QLatin1String("id")) n->id = v;
        else if (plain && q == QLatin1String("transform")) n->transform = SvgIo::parseTransform(v);
        else if (plain && q == QLatin1String("style")) styleAttr = v;
        else if (plain && q == QLatin1String("display")) { if (v == QLatin1String("none")) n->visible = false; else n->extraAttrs.insert(q, v); }
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("layer")) { if (v == QLatin1String("true") && (type == NodeType::Group || type == NodeType::Layer)) n->type = NodeType::Layer; }
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("locked")) n->locked = v == QLatin1String("true");
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("compound")) n->compound = v;
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("live-paint")) { n->livePaintGap = std::clamp(v.toDouble(),qreal(0),qreal(200)); if (n->isContainer()) n->type = NodeType::Group; }
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("live-source")) n->livePaintSource = std::max(0,v.toInt());
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("live-face")) n->livePaintFace = v;
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("live-order")) n->livePaintOrder = std::max(0,v.toInt());
        else if (type == NodeType::Path && a.namespaceUri() == kOmaNs && a.name() == QLatin1String("arc-start")) { hasArc = true; arcStart = v.toDouble(); }
        else if (type == NodeType::Path && a.namespaceUri() == kOmaNs && a.name() == QLatin1String("arc-end")) arcEnd = v.toDouble();
        else if (type == NodeType::Path && a.namespaceUri() == kOmaNs && a.name() == QLatin1String("arc-kind")) arcKind = v;
        else if (type == NodeType::Path && a.namespaceUri() == kOmaNs && a.name() == QLatin1String("cx")) ocx = v.toDouble();
        else if (type == NodeType::Path && a.namespaceUri() == kOmaNs && a.name() == QLatin1String("cy")) ocy = v.toDouble();
        else if (type == NodeType::Path && a.namespaceUri() == kOmaNs && a.name() == QLatin1String("rx")) orx = v.toDouble();
        else if (type == NodeType::Path && a.namespaceUri() == kOmaNs && a.name() == QLatin1String("ry")) ory = v.toDouble();
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("brush")) n->brush = BrushSpec::fromString(v);
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("repeat")) { RepeatSpec rs; if (LiveRepeat::decode(v, rs)) n->repeat = rs; }
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("blend")) { BlendSpec bs; if (LiveBlend::decode(v, bs)) { const PathData sp = n->blendSpec.spine; n->blendSpec = bs; n->blendSpec.spine = sp; } }
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("blend-spine")) { n->blendSpec.spine = PathData::parse(v); }
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("intertwine")) {
            n->intertwine.active = true;
            n->intertwine.zones.clear();
            for (const QString &part : v.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
                const QStringList f = part.split(QLatin1Char(','));
                if (f.size() == 5) {
                    IntertwineZone z;
                    z.region = QRectF(f[0].toDouble(), f[1].toDouble(), f[2].toDouble(), f[3].toDouble());
                    z.frontChildId = f[4];
                    if (z.region.width() > 0 && z.region.height() > 0 && !z.frontChildId.isEmpty())
                        n->intertwine.zones.append(z);
                }
            }
        }
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("rect-corners")) { LiveCorners::decodeRectCorners(v, n->cornerRadii, n->cornerStyle); }
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("text-wrap")) { n->textWrap = type != NodeType::Text && (v == QLatin1String("true") || v == QLatin1String("1")); }
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("text-wrap-offset")) { n->textWrapOffset = std::clamp<qreal>(v.toDouble(), 0.0, 200.0); }
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("guide-path")) { n->isGuide = v == QLatin1String("true") || v == QLatin1String("1"); }
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("var-bind")) { n->variableBinding = v.trimmed(); }
        else if (type == NodeType::Image && a.namespaceUri() == kOmaNs && a.name() == QLatin1String("linear-source")) n->extraAttrs.insert(QStringLiteral("__linearSource"), v);
        else if (type == NodeType::Image && a.namespaceUri() == kOmaNs && a.name() == QLatin1String("linear-fallback-hash")) n->extraAttrs.insert(QStringLiteral("__linearFallbackHash"), v);
        else if (plain && kStyleProps.contains(q)) pending.insert(q, v);
        else if (a.namespaceUri() == kOmaNs && a.name() == QLatin1String("name")) n->name = v;
        else if (a.namespaceUri() == kInkNs && a.name() == QLatin1String("label")) { n->name = v; n->extraAttrs.insert(storedAttribute(a,ctx.doc), v); }
        else if (plain && q == QLatin1String("data-name")) { if (n->name.isEmpty()) n->name = v; n->extraAttrs.insert(q, v); }
        else if (plain && type != NodeType::Unknown && type != NodeType::Layer && type != NodeType::Group) {
            if (q == QLatin1String("x")) x = num(v); else if (q == QLatin1String("y")) y = num(v);
            else if (q == QLatin1String("width")) w = num(v); else if (q == QLatin1String("height")) h = num(v);
            else if (q == QLatin1String("cx")) cx = num(v); else if (q == QLatin1String("cy")) cy = num(v);
            else if (q == QLatin1String("r")) rxv = ryv = num(v);
            else if (q == QLatin1String("rx")) rxv = num(v); else if (q == QLatin1String("ry")) ryv = num(v);
            else if (q == QLatin1String("x1")) n->p1.setX(num(v)); else if (q == QLatin1String("y1")) n->p1.setY(num(v));
            else if (q == QLatin1String("x2")) n->p2.setX(num(v)); else if (q == QLatin1String("y2")) n->p2.setY(num(v));
            else if (q == QLatin1String("d")) d = v;
            else if (q == QLatin1String("points")) points = v;
            else if (q == QLatin1String("href") || q == QLatin1String("xlink:href")) n->href = v;
            else n->extraAttrs.insert(q, v);
        }
        // Our own attributes are keyed by namespace, not by whatever prefix
        // the file bound to it, so the lookups below find them.
        else n->extraAttrs.insert(storedAttribute(a,ctx.doc), v);
    }
    if (n->href.isEmpty() && attrs.hasAttribute(QStringLiteral("http://www.w3.org/1999/xlink"), QStringLiteral("href"))) n->href = attrs.value(QStringLiteral("http://www.w3.org/1999/xlink"), QStringLiteral("href")).toString();
    if ((type == NodeType::Image || type == NodeType::Use) && !n->href.isEmpty()) n->extraAttrs.remove(QStringLiteral("xlink:href"));   // consumed; the writer emits href
    if (type == NodeType::Image) {
        const QString source = n->extraAttrs.take(QStringLiteral("__linearSource"));
        const QString hash = n->extraAttrs.take(QStringLiteral("__linearFallbackHash"));
        // An external editor replacing href wins over stale native metadata.
        if (source.startsWith(QLatin1String("data:image/png;base64,")) && hash == imageHash(n->href)) n->href = source;
    }
    if(type==NodeType::Path && attrs.value(kOmaNs,QStringLiteral("clip-geometry"))==QLatin1String("v1")) {
        QJsonObject explicitStyle;const auto rules=declarations(attrs);
        for(auto it=rules.cbegin();it!=rules.cend();++it)if(kStyleProps.contains(it.key()) || it.key()==QLatin1String("mix-blend-mode"))explicitStyle.insert(it.key(),it.value());
        if(!explicitStyle.isEmpty())n->extraAttrs.insert(QStringLiteral("__clipGeometryStyle"),QString::fromUtf8(QJsonDocument(explicitStyle).toJson(QJsonDocument::Compact)));
    }
    if (type == NodeType::Image) n->aspect = n->extraAttrs.take(QStringLiteral("preserveAspectRatio")).simplified();
    if (n->extraAttrs.contains(QStringLiteral("omavector:stroke-profile")))
        n->style.stroke.profile=strokeProfile(n->extraAttrs.take(QStringLiteral("omavector:stroke-profile")));
    // Defaults differ from the Style defaults: SVG fills black with no stroke.
    n->style.fill = Paint::solid(Qt::black);
    n->style.stroke.paint = Paint::none();
    for (auto it = parentStyle.cbegin(); it != parentStyle.cend(); ++it)
        if (it.key() != QLatin1String("color-interpolation") && ctx.inherited.contains(it.key())) applyStyleProp(*n, it.key(), it.value(), leftoverStyle);
    const auto applyDeclaration = [&](const QString &key, const QString &value) {
        if (key == QLatin1String("color-interpolation")) return;
        if (inheritedStyle(key) && (value == QLatin1String("inherit") || value == QLatin1String("initial") || value == QLatin1String("unset"))) return;
        applyStyleProp(*n, key, value, leftoverStyle);
    };
    for (auto it = pending.cbegin(); it != pending.cend(); ++it) applyDeclaration(it.key(), it.value());
    for (const QString &decl : styleAttr.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
        const int c = decl.indexOf(QLatin1Char(':'));
        if (c <= 0) continue;
        const QString key = decl.left(c).trimmed();
        applyDeclaration(key, decl.mid(c + 1).trimmed());
    }
    if (leftoverStyle.contains(QStringLiteral("filter"))) n->extraAttrs.insert(QStringLiteral("filter"), leftoverStyle.take(QStringLiteral("filter")));
    if (declarations(attrs).contains(QStringLiteral("color-interpolation"))) {
        const auto space = gradientSpace(attrs, parentStyle.value(QStringLiteral("color-interpolation")));
        if (!space.isEmpty()) n->extraAttrs.insert(QStringLiteral("color-interpolation"), space);
    }
    if (!leftoverStyle.isEmpty()) {
        QStringList parts;
        for (auto it = leftoverStyle.cbegin(); it != leftoverStyle.cend(); ++it) parts << it.key() + QLatin1Char(':') + it.value();
        n->extraAttrs.insert(QStringLiteral("style"), parts.join(QLatin1Char(';')));
    }

    if (n->extraAttrs.contains(QStringLiteral("omavector:tint"))) { const QColor c(n->extraAttrs.take(QStringLiteral("omavector:tint"))); if (c.isValid()) n->tint = c; }
    if (n->extraAttrs.contains(QStringLiteral("omavector:tint-amount"))) n->tintAmount = std::clamp(n->extraAttrs.take(QStringLiteral("omavector:tint-amount")).toDouble(), 0.0, 1.0);
    if (n->extraAttrs.contains(QStringLiteral("omavector:overrides"))) {
        // part{fill=…;fill-opacity=…;stroke=…;stroke-opacity=…} part2{…}
        const QString text = n->extraAttrs.take(QStringLiteral("omavector:overrides"));
        int i = 0;
        while (i < text.size()) {
            const int open = text.indexOf(QLatin1Char('{'), i), close = open < 0 ? -1 : text.indexOf(QLatin1Char('}'), open);
            if (open < 0 || close < 0) break;
            const QString part = text.mid(i, open - i).trimmed();
            NodeProps::PartOverride o;
            for (const QString &kv : text.mid(open + 1, close - open - 1).split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
                const int eq = kv.indexOf(QLatin1Char('='));
                if (eq < 0) continue;
                const QString k = kv.left(eq).trimmed(), v = kv.mid(eq + 1).trimmed();
                if (k == QLatin1String("fill")) o.fill = Paint::fromSvg(v);
                else if (k == QLatin1String("stroke")) o.stroke = Paint::fromSvg(v);
                else if (k == QLatin1String("fill-source") && o.fill) o.fill->pdfSource=v;
                else if (k == QLatin1String("stroke-source") && o.stroke) o.stroke->pdfSource=v;
                else if (k == QLatin1String("fill-print") && o.fill) o.fill->readPrintData(v);
                else if (k == QLatin1String("stroke-print") && o.stroke) o.stroke->readPrintData(v);
                else if (k == QLatin1String("fill-opacity") && o.fill) o.fill->opacity = std::clamp(v.toDouble(), 0.0, 1.0);
                else if (k == QLatin1String("stroke-opacity") && o.stroke) o.stroke->opacity = std::clamp(v.toDouble(), 0.0, 1.0);
            }
            if (!part.isEmpty() && !o.empty()) n->overrides.insert(part, o);
            i = close + 1;
        }
    }
    // Global colour links ride beside the paints they belong to.
    n->style.fill.global = n->extraAttrs.take(QStringLiteral("omavector:fill-global"));
    n->style.stroke.paint.global = n->extraAttrs.take(QStringLiteral("omavector:stroke-global"));
    n->style.fill.pdfSource=n->extraAttrs.take(QStringLiteral("omavector:fill-source"));
    n->style.stroke.paint.pdfSource=n->extraAttrs.take(QStringLiteral("omavector:stroke-source"));
    n->style.fill.readPrintData(n->extraAttrs.take(QStringLiteral("omavector:fill-print")));
    n->style.stroke.paint.readPrintData(n->extraAttrs.take(QStringLiteral("omavector:stroke-print")));
    // Arrowheads: the presets ride beside the SVG markers, which this reader
    // does not need; a foreign marker reference without them is left alone.
    n->style.stroke.markerStart = n->extraAttrs.take(QStringLiteral("omavector:marker-start"));
    n->style.stroke.markerEnd = n->extraAttrs.take(QStringLiteral("omavector:marker-end"));
    if (n->extraAttrs.contains(QStringLiteral("omavector:marker-scale"))) n->style.stroke.markerScale = std::max<qreal>(0.01, n->extraAttrs.take(QStringLiteral("omavector:marker-scale")).toDouble());
    if (n->style.stroke.hasMarkers()) { n->extraAttrs.remove(QStringLiteral("marker-start")); n->extraAttrs.remove(QStringLiteral("marker-end")); }

    switch (n->type) {
    case NodeType::Rect: n->rect = QRectF(x, y, w, h); n->rx = rxv; n->ry = ryv; break;
    case NodeType::Image: n->rect = QRectF(x, y, w, h); break;
    case NodeType::Use:
        // The instance half of a box written for Illustrator (autoSymbolBox).
        n->rect = n->extraAttrs.take(QStringLiteral("omavector:symbol-box")) == QLatin1String("auto") ? QRectF() : QRectF(x, y, w, h);
        break;
    case NodeType::Ellipse: n->rect = QRectF(cx - rxv, cy - ryv, rxv * 2, ryv * 2); break;
    case NodeType::Path:
        if (hasArc && orx > 0 && ory > 0) {
            // The path was only the portable rendering: it is an ellipse again.
            n->type = NodeType::Ellipse;
            n->rect = QRectF(ocx - orx, ocy - ory, orx * 2, ory * 2);
            n->arcStart = arcStart; n->arcEnd = arcEnd; n->arcKind = arcKind;
            break;
        }
        {
            const QString srcCornerD = n->extraAttrs.take(QStringLiteral("omavector:corner-source-d"));
            const QString cornersAttr = n->extraAttrs.take(QStringLiteral("omavector:corners"));
            if (!srcCornerD.isEmpty() && !cornersAttr.isEmpty()) {
                n->path = PathData::parse(srcCornerD);
                n->path.readCornersData(cornersAttr);
            } else if (!d.isEmpty()) n->path = PathData::parse(d);
            else {
                SubPath sp;
                const QStringList nums = points.split(SvgIo::numberSeparators(), Qt::SkipEmptyParts);
                for (int i = 0; i + 1 < nums.size(); i += 2) sp.anchors.append(Anchor::at(QPointF(nums[i].toDouble(), nums[i + 1].toDouble())));
                sp.closed = local == QLatin1String("polygon");
                if (!sp.anchors.isEmpty()) n->path.subs.append(sp);
            }
            if (srcCornerD.isEmpty() && !cornersAttr.isEmpty()) n->path.readCornersData(cornersAttr);
            n->path.readSubpathNamesData(n->extraAttrs.take(QStringLiteral("omavector:subpath-names")));
        }
        break;
    case NodeType::Line: n->style.fill = Paint::none(); break;
    case NodeType::Text: {
        n->text.pos = QPointF(x, y);
        for(const auto &key:{"x","y","dx","dy","rotate"}) {
            const auto values=attrs.value(QLatin1String(key)).toString().split(SvgIo::numberSeparators(),Qt::SkipEmptyParts);
            if(values.isEmpty())continue;
            const bool coordinate=QLatin1String(key)==QLatin1String("x")||QLatin1String(key)==QLatin1String("y");
            if(coordinate) { if(*key=='x')n->text.pos.setX(num(values.first()));else n->text.pos.setY(num(values.first())); }
            if(coordinate && values.size()==1)continue;
            auto &list=n->text.svgPositions[QLatin1String(key)];
            for(const auto &value:values)list<<num(value);
            n->extraAttrs.remove(QLatin1String(key));
        }
        if (n->extraAttrs.take(QStringLiteral("omavector:kind")) == QLatin1String("area")) n->text.kind = TextData::Area;
        const QStringList box = n->extraAttrs.take(QStringLiteral("omavector:area")).split(SvgIo::numberSeparators(), Qt::SkipEmptyParts);
        if (box.size() == 4) n->text.box = QRectF(box[0].toDouble(), box[1].toDouble(), box[2].toDouble(), box[3].toDouble());
        if (const QString spacing = n->extraAttrs.take(QStringLiteral("omavector:path-spacing")); !spacing.isEmpty()) {
            const qreal value = num(spacing);
            if (std::isfinite(value)) n->text.pathSpacing = value;
        }
        const QStringList baseline = n->extraAttrs.take(QStringLiteral("omavector:first-baseline")).split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (baseline.size()==2) {
            n->text.firstBaselineMode=std::clamp(baseline[0].toInt(),-1,5);
            n->text.firstBaselineMin=std::max<qreal>(0,num(baseline[1]));
        }
        const QString al = n->extraAttrs.take(QStringLiteral("omavector:align"));
        if (!al.isEmpty()) n->text.align = al;
        const QStringList sc = n->extraAttrs.take(QStringLiteral("omavector:scale")).split(SvgIo::numberSeparators(), Qt::SkipEmptyParts);
        if (sc.size() == 2) { n->text.scaleX = sc[0].toDouble(); n->text.scaleY = sc[1].toDouble(); }
        const QString lang = n->extraAttrs.take(QStringLiteral("xml:lang"));
        if (!lang.isEmpty()) n->text.language = lang;
        const QStringList ind = n->extraAttrs.take(QStringLiteral("omavector:indent")).split(SvgIo::numberSeparators(), Qt::SkipEmptyParts);
        if (ind.size() == 3) { n->text.indentLeft = ind[0].toDouble(); n->text.indentRight = ind[1].toDouble(); n->text.indentFirst = ind[2].toDouble(); }
        const QStringList spc = n->extraAttrs.take(QStringLiteral("omavector:space")).split(SvgIo::numberSeparators(), Qt::SkipEmptyParts);
        if (spc.size() == 2) { n->text.spaceBefore = spc[0].toDouble(); n->text.spaceAfter = spc[1].toDouble(); }
        n->text.hyphenate = n->extraAttrs.take(QStringLiteral("omavector:hyphenate")) == QLatin1String("true");
        for (const QString &stop : n->extraAttrs.take(QStringLiteral("omavector:tabs")).split(QLatin1Char(';'), Qt::SkipEmptyParts)) n->text.tabs << TabStop::fromString(stop);
        n->text.vertical = n->extraAttrs.take(QStringLiteral("omavector:vertical")) == QLatin1String("true");
        n->text.ignoreTextWrap = n->extraAttrs.take(QStringLiteral("omavector:ignore-text-wrap")) == QLatin1String("true");
        if (n->extraAttrs.contains(QStringLiteral("omavector:columns")))
            n->text.columns = std::clamp(n->extraAttrs.take(QStringLiteral("omavector:columns")).toInt(), 1, 12);
        if (n->extraAttrs.contains(QStringLiteral("omavector:column-gutter")))
            n->text.columnGutter = std::clamp<qreal>(n->extraAttrs.take(QStringLiteral("omavector:column-gutter")).toDouble(), 0.0, 500.0);
        n->text.autoSize = n->extraAttrs.take(QStringLiteral("omavector:auto-size")) == QLatin1String("true");
        { const QString d = n->extraAttrs.take(QStringLiteral("omavector:direction")); n->extraAttrs.remove(QStringLiteral("direction")); if (d == QLatin1String("ltr") || d == QLatin1String("rtl")) n->text.direction = d; }
        n->text.linkNext = n->extraAttrs.take(QStringLiteral("omavector:link-next"));
        n->text.linkPrev = n->extraAttrs.take(QStringLiteral("omavector:link-prev"));
        break;
    }
    default: break;
    }

    if (n->type == NodeType::Unknown) {
        n->tagName = storedName(r.prefix().toString(),r.namespaceUri().toString(),r.name().toString(),ctx.doc);
        if (r.prefix().isEmpty() && r.namespaceUri().isEmpty()) n->extraAttrs.insert(QStringLiteral("xmlns"),QString());
        n->innerXml = rawInner(r);
    } else if (n->type == NodeType::Text) {
        const QString fontData=n->extraAttrs.take(QStringLiteral("omavector:embedded-fonts"));
        if(!fontData.isEmpty()) {
            QString error;const auto fonts=EmbeddedFont::decode(fontData,&error,&ctx.fontPrograms);
            if(!fonts){ctx.fontError=error;r.raiseError(error);}else n->text.embeddedFonts=*fonts;
        }
        QString inner = rawInner(r);
        // The appearance element rides inside <text>; it is not part of the story.
        static const QRegularExpression appRx(QStringLiteral("<omavector:appearance\\b[^>]*>(.*?)</omavector:appearance>|<omavector:appearance\\b[^>]*/>"), QRegularExpression::DotMatchesEverythingOption);
        if (const QRegularExpressionMatch m = appRx.match(inner); m.hasMatch()) {
            parseAppearanceXml(m.captured(1), n->style);
            inner.remove(m.capturedStart(), m.capturedLength());
            // The indentation around the element is ours, not the story's.
            while (!inner.isEmpty() && inner.back().isSpace()) inner.chop(1);
        }
        n->innerXml = inner;
        n->extraAttrs.remove(QStringLiteral("xml:space"));
        n->extraAttrs.insert(QStringLiteral("__preserveSpace"), ctx.preserveSpace ? QStringLiteral("true") : QStringLiteral("false"));
        readTextStory(*n, inner, ctx,
                      !attrs.hasAttribute(QStringLiteral("x")) && !attrs.hasAttribute(QStringLiteral("y")));
        // Area and tabbed point text contain positioned display lines. Their separate
        // source preserves exact whitespace, discretionary hyphens, runs and
        // overflow without turning displayed hyphens into story characters.
        const QByteArray source = QByteArray::fromBase64(n->extraAttrs.take(QStringLiteral("omavector:story")).toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
        const QJsonObject savedStory = QJsonDocument::fromJson(source).object();
        const auto storyVersion = savedStory.value(QStringLiteral("version"));
        if ((savedStory.contains(QStringLiteral("paragraphStyleBindings")) && storyVersion.toDouble() != 4 && storyVersion.toDouble() != 5)
            || (savedStory.contains(QStringLiteral("characterStyleBindings")) && storyVersion.toDouble() != 5)) {
            ctx.paragraphStyleError=QStringLiteral("Named style bindings require text story version 4 or 5.");
            r.raiseError(ctx.paragraphStyleError);
        }
        if (storyVersion.isDouble() && (storyVersion.toDouble() == 2 || storyVersion.toDouble() == 3 || storyVersion.toDouble() == 4 || storyVersion.toDouble() == 5)) {
            const bool restored=readExtendedTextStory(n->text, savedStory);
            if (!restored && (storyVersion.toDouble() == 4 || storyVersion.toDouble() == 5)) {
                ctx.paragraphStyleError=QStringLiteral("Invalid or unsupported named-paragraph text story.");
                r.raiseError(ctx.paragraphStyleError);
            }
            if (!restored && storyVersion.toDouble() == 3)
                r.raiseError(QStringLiteral("Invalid or unsupported character-scale text story"));
            if (restored && n->text.kind == TextData::Point)
                n->extraAttrs.insert(QStringLiteral("__pointBreakLayout"), QStringLiteral("true"));
            if (restored && (storyVersion.toDouble() == 3 || storyVersion.toDouble() == 4 || storyVersion.toDouble() == 5))
                n->extraAttrs.insert(QStringLiteral("__characterScaleStory"), QStringLiteral("true"));
        }
        bool legacyScaleKeys = savedStory.contains(QStringLiteral("characterScaleX"))
            || savedStory.contains(QStringLiteral("characterScaleY")) || savedStory.contains(QStringLiteral("pointLayoutVersion"));
        for (const auto &value : savedStory.value(QStringLiteral("runs")).toArray()) {
            const auto props = value.toObject().value(QStringLiteral("props")).toObject();
            legacyScaleKeys |= props.contains(QStringLiteral("characterScaleX")) || props.contains(QStringLiteral("characterScaleY"));
        }
        if (!legacyScaleKeys && n->text.kind != TextData::OnPath && storyVersion.isDouble() && storyVersion.toDouble() == 1 && savedStory.value(QStringLiteral("text")).isString() && savedStory.value(QStringLiteral("runs")).isArray()) {
            n->text.text = savedStory.value(QStringLiteral("text")).toString();
            n->text.runs.clear();
            for (const QJsonValue &value : savedStory.value(QStringLiteral("runs")).toArray()) {
                const QJsonObject run = value.toObject();
                const int start = run.value(QStringLiteral("start")).toInt(-1), length = run.value(QStringLiteral("length")).toInt(-1);
                if (start >= 0 && start < n->text.text.size() && length > 0 && length <= n->text.text.size() - start && run.value(QStringLiteral("props")).isObject())
                    n->text.runs << TextRun{start, length, run.value(QStringLiteral("props")).toObject().toVariantMap()};
            }
            const QList<int> starts = n->text.paragraphStarts();
            for (const QJsonValue &value : savedStory.value(QStringLiteral("paragraphTabs")).toArray()) {
                const QJsonObject paragraph = value.toObject();
                const int start = paragraph.value(QStringLiteral("start")).toInt(-1);
                if (!starts.contains(start) || !paragraph.value(QStringLiteral("stops")).isArray()) continue;
                QList<TabStop> stops;
                for (const QJsonValue &stop : paragraph.value(QStringLiteral("stops")).toArray()) {
                    const TabStop parsed = TabStop::fromString(stop.toString());
                    if (stop.isString() && std::isfinite(parsed.pos) && parsed.pos <= 100000) stops << parsed;
                }
                n->text.paragraphTabs.insert(start, stops);
            }
        }
        n->extraAttrs.insert(QStringLiteral("__textsig"), n->text.signature());
    } else if (svgNs && local == QLatin1String("svg")) {
        // A nested SVG establishes a viewport, including inside a pattern.
        // Normalize it to editable groups with an explicit viewport clip.
        auto length = [&](const char *key, qreal base, qreal fallback) {
            const QString value = n->extraAttrs.take(QLatin1String(key)).trimmed();
            return value.isEmpty() ? fallback : value.endsWith('%') ? num(value.chopped(1))*base/100 : num(value);
        };
        const qreal vx=length("x",ctx.viewport.width(),0), vy=length("y",ctx.viewport.height(),0);
        const qreal vw=length("width",ctx.viewport.width(),ctx.viewport.width()), vh=length("height",ctx.viewport.height(),ctx.viewport.height());
        const QRectF viewport(vx,vy,vw,vh);
        const auto values=n->extraAttrs.take("viewBox").split(SvgIo::numberSeparators(),Qt::SkipEmptyParts);
        const QRectF vb=values.size()==4 ? QRectF(num(values[0]),num(values[1]),num(values[2]),num(values[3])) : QRectF();
        const QString aspect=n->extraAttrs.take("preserveAspectRatio");
        QString overflow=n->extraAttrs.take("overflow");
        for(const auto &decl:styleAttr.split(';'))if(decl.section(':',0,0).trimmed()==QLatin1String("overflow"))overflow=decl.section(':',1).trimmed();
        auto content=std::make_unique<Node>(NodeType::Group);
        content->transform.translate(vx,vy);
        if(vb.isValid()) {
            const auto fitted=Geometry::fitRect(vb.size(),viewport,aspect);
            content->transform=QTransform::fromTranslate(-vb.x(),-vb.y())
                *QTransform::fromScale(fitted.width()/vb.width(),fitted.height()/vb.height())
                *QTransform::fromTranslate(fitted.x(),fitted.y());
        }
        QScopedValueRollback<QSizeF> viewportScope(ctx.viewport,vb.isValid()?vb.size():viewport.size());
        readChildren(r,content.get(),ctx);
        if(vw<=0 || vh<=0 || (values.size()==4 && !vb.isValid()))n->visible=false;
        if(overflow!=QLatin1String("visible")) {
            auto clipped=std::make_unique<Node>(NodeType::Group);
            ClipDef clip;clip.content=std::make_shared<Node>(NodeType::Group);
            auto rect=std::make_unique<Node>(NodeType::Rect);rect->rect=viewport;clip.content->appendChild(std::move(rect));
            clipped->clipRef=ctx.doc.nextId("viewport");ctx.doc.clips.insert(clipped->clipRef,clip);
            clipped->appendChild(std::move(content));n->appendChild(std::move(clipped));
        } else n->appendChild(std::move(content));
    } else if (n->isContainer()) {
        readChildren(r, n.get(), ctx);
    } else {
        // Shapes may carry <title>/<desc>/animation children — keep them.
        QString kept;
        while (!r.atEnd()) {
        ReadBudget::checkpoint();
            r.readNext();
            if (r.tokenType() == QXmlStreamReader::EndElement) break;
            if (r.tokenType() != QXmlStreamReader::StartElement) continue;
            if (svgElement(r,"title")) n->name = r.readElementText(QXmlStreamReader::IncludeChildElements);
            else if (r.namespaceUri() == kOmaNs && r.name() == QLatin1String("appearance")) parseAppearanceXml(rawInner(r), n->style);
            else kept += rawElement(r);
        }
        n->innerXml = kept;
    }
    // Explicit labels and child titles take precedence over the ID fallback.
    // Illustrator keeps a layer's name only in its id ("My_layer",
    // other characters as _xHH_). Ids of the generated kind (g12) are not names.
    if (n->type == NodeType::Layer && n->name.isEmpty() && !n->id.isEmpty()) {
        static const QRegularExpression generated(QStringLiteral("^[A-Za-z]+[-_]?\\d+$")), escaped(QStringLiteral("_x([0-9A-Fa-f]{2,4})_"));
        if (!generated.match(n->id).hasMatch()) {
            QString name = n->id;
            for (QRegularExpressionMatch m = escaped.match(name); m.hasMatch(); m = escaped.match(name, m.capturedStart() + 1))
                name.replace(m.capturedStart(), m.capturedLength(), QChar(m.captured(1).toUShort(nullptr, 16)));
            n->name = name.replace(QLatin1Char('_'), QLatin1Char(' ')).trimmed();
        }
    }
    // A fallback filter written for browsers is ours to regenerate.
    if (!n->style.effects.isEmpty() && n->extraAttrs.value(QStringLiteral("filter")).contains(QLatin1String("omavector-fx-"))) n->extraAttrs.remove(QStringLiteral("filter"));
    return n;
}

// Import filter operations with a native equivalent. Keep the filter region
// as a clip after the effect. Unrecognized graphs remain intact in defs.
void resolveGaussianFilters(Document &doc) {
    struct Filter { Effect effect; bool objectBounds = true, graph = false; QRectF region; };
    struct Primitive { QString tag; QMap<QString,QString> values; QStringList merge; };
    QMap<QString, Filter> filters;
    QXmlStreamReader xml(defsOpenTag(doc) + doc.defsXml + doc.preservedTopLevel.join(QString()) + QStringLiteral("</defs>"));
    while (!xml.atEnd()) {
        ReadBudget::checkpoint(); xml.readNext();
        if (!xml.isStartElement() || xml.name() != QLatin1String("filter")) continue;
        const auto a = xml.attributes();
        const QString id = a.value(QStringLiteral("id")).toString();
        bool valid = !id.isEmpty() && a.value(kOmaNs, QStringLiteral("fallback")) != QLatin1String("true")
            && a.value(QStringLiteral("primitiveUnits")) != QLatin1String("objectBoundingBox");
        const QString colour = declarations(a).value("color-interpolation-filters",a.value("color-interpolation-filters").toString());
        Filter filter; filter.objectBounds = a.value(QStringLiteral("filterUnits")) != QLatin1String("userSpaceOnUse");
        auto value = [&](const char *key, qreal fallback) {
            const auto v = a.value(QLatin1String(key)).toString();
            if (v.isEmpty()) { if (!filter.objectBounds) valid = false; return fallback; }
            if (!filter.objectBounds && v.endsWith(QLatin1Char('%'))) valid = false;
            return fraction(v, fallback);
        };
        const qreal x = value("x", -.1), y = value("y", -.1), w = value("width", 1.2), h = value("height", 1.2);
        filter.region = QRectF(x, y, w, h);
        QList<Primitive> primitives;
        while (xml.readNextStartElement()) {
            Primitive p; p.tag = xml.name().toString();
            for (const auto &attr : xml.attributes()) p.values.insert(attr.name().toString(),attr.value().toString());
            const auto style = declarations(xml.attributes());
            for (auto it=style.cbegin();it!=style.cend();++it) p.values[it.key()]=it.value();
            for (const char *key : {"x","y","width","height"}) if(p.values.contains(QLatin1String(key))) valid=false;
            if (p.tag == "feMerge") {
                while(xml.readNextStartElement()) {
                    if(xml.name()!="feMergeNode")valid=false;
                    p.merge.append(xml.attributes().value("in").toString()); xml.skipCurrentElement();
                }
            } else xml.skipCurrentElement();
            primitives.append(p);
        }
        if(primitives.isEmpty())continue;
        auto number = [&](const Primitive &p,const char *key,qreal fallback) {
            if(!p.values.contains(QLatin1String(key)))return fallback;
            bool ok=false;const qreal v=p.values.value(QLatin1String(key)).toDouble(&ok);
            valid &= ok && std::isfinite(v) && std::abs(v)<=10000;return v;
        };
        auto sigma = [&](const Primitive &p,qreal fallback) {
            if(!p.values.contains("stdDeviation"))return fallback;
            const auto values=p.values.value("stdDeviation").split(SvgIo::numberSeparators(),Qt::SkipEmptyParts);
            bool ok=false,secondOk=false;const qreal first=values.value(0).toDouble(&ok),second=values.value(1).toDouble(&secondOk);
            valid &= ok && std::isfinite(first) && first>=0 && first<=10000 && (values.size()==1 || (values.size()==2 && secondOk && first==second));
            return first;
        };
        const Primitive *blur=&primitives[0], *offset=nullptr, *flood=nullptr;
        if(primitives.size()==1 && (blur->tag=="feGaussianBlur" || blur->tag=="feDropShadow")) {
            valid &= blur->values.value("in","SourceGraphic")=="SourceGraphic";
            if(blur->tag=="feDropShadow")offset=flood=blur;
        } else if(primitives.size()==5 && primitives[0].tag=="feGaussianBlur" && primitives[1].tag=="feOffset"
            && primitives[2].tag=="feFlood" && primitives[3].tag=="feComposite" && primitives[4].tag=="feMerge") {
            filter.graph=true;offset=&primitives[1];flood=&primitives[2];
            const auto &composite=primitives[3];
            valid &= (blur->values.value("in","SourceGraphic")=="SourceAlpha" || blur->values.value("in","SourceGraphic")=="SourceGraphic") && !blur->values.value("result").isEmpty()
                && offset->values.value("in",blur->values.value("result"))==blur->values.value("result")
                && !offset->values.value("result").isEmpty() && !flood->values.value("result").isEmpty()
                && composite.values.value("in",flood->values.value("result"))==flood->values.value("result")
                && composite.values.value("in2")==offset->values.value("result") && composite.values.value("operator")=="in"
                && !composite.values.value("result").isEmpty()
                && primitives[4].merge==QStringList{composite.values.value("result"),QStringLiteral("SourceGraphic")};
        } else valid=false;
        filter.effect=Effects::make(offset ? "drop-shadow" : "blur");
        filter.effect.params[offset?"blur":"radius"]=2*sigma(*blur,offset && !filter.graph?2:0);
        const QString space=(flood?flood:blur)->values.value("color-interpolation-filters",colour);
        valid &= space.isEmpty() || space=="linearRGB" || space=="sRGB";
        // Mixed primitive colour spaces need an explicit filter graph renderer.
        for(const auto &p:primitives)valid &= p.values.value("color-interpolation-filters",colour)==space;
        if(space=="sRGB")filter.effect.params["svg-srgb"]=1;
        if(offset) {
            filter.effect.params["dx"]=number(*offset,"dx",filter.graph?0:2);
            filter.effect.params["dy"]=number(*offset,"dy",filter.graph?0:2);
            const auto paint=Paint::fromSvg(flood->values.value("flood-color","black"));
            valid &= paint.kind==Paint::Color && paint.color.isValid();
            filter.effect.color=paint.color;
            filter.effect.color.setAlphaF(std::clamp(paint.opacity*number(*flood,"flood-opacity",1),qreal(0),qreal(1)));
        }
        if (valid && filter.region.isValid() && std::isfinite(x) && std::isfinite(y) && std::isfinite(w) && std::isfinite(h)) filters.insert(id, filter);
    }
    for (Node *n : allModelNodes(doc)) {
        const auto it = filters.constFind(refId(n->extraAttrs.value(QStringLiteral("filter"))));
        if (it == filters.constEnd() || !n->style.effects.isEmpty()) continue;
        QPainterPath region; region.addRect(it->region);
        const QRectF bounds = n->localPath().controlPointRect();
        const QTransform box(bounds.width(), 0, 0, bounds.height(), bounds.x(), bounds.y());
        // Intermediate filter outputs clip to the filter region too. A graph
        // can collapse to one shadow only when that clip cannot cut its blur.
        if (it->graph && !(it->objectBounds ? box.mapRect(it->region) : it->region)
            .contains(Effects::grownBounds(bounds,{it->effect}))) continue;
        if (!n->clipRef.isEmpty()) {
            const auto clip = doc.clips.constFind(n->clipRef);
            if (clip == doc.clips.constEnd()) continue;
            QPainterPath existing = clip->unitedPath();
            if (clip->objectBounds != it->objectBounds) {
                if (it->objectBounds && !box.isInvertible()) continue;
                existing = (it->objectBounds ? box.inverted() : box).map(existing);
            }
            region = region.intersected(existing);
        }
        ClipDef clip; clip.objectBounds = it->objectBounds;
        clip.content = std::make_shared<Node>(NodeType::Group);
        auto path = std::make_unique<Node>(NodeType::Path); path->path = PathData::fromPainterPath(region);
        clip.content->appendChild(std::move(path));
        const QString clipId = doc.nextId(QStringLiteral("svg-filter-clip"));
        doc.clips.insert(clipId, clip); n->clipRef = clipId;
        n->style.effects.append(it->effect);
        n->extraAttrs.remove(QStringLiteral("filter"));
    }
}
} // namespace

// ── public helpers ──────────────────────────────────────────────────────

// ── clipPath and mask in <defs> ─────────────────────────────────────────

// The document's namespaces as an opening tag, so a raw defs chunk can be
// re-parsed with prefixes intact.
QString defsOpenTag(const Document &doc) {
    QString wrap = QStringLiteral("<defs xmlns=\"http://www.w3.org/2000/svg\"");
    QMap<QString, QString> ns = doc.namespaces;
    ns.remove(QString());
    if (!ns.contains(QStringLiteral("xlink"))) ns.insert(QStringLiteral("xlink"), QStringLiteral("http://www.w3.org/1999/xlink"));
    for (auto it = ns.cbegin(); it != ns.cend(); ++it) wrap += QStringLiteral(" xmlns:%1=\"%2\"").arg(it.key(), SvgIo::escapeXml(it.value(), true));
    return wrap + QLatin1Char('>');
}

bool isClipElement(const QXmlStreamReader &r) {
    return r.namespaceUri() == kSvgNs && (r.name() == QLatin1String("clipPath") || r.name() == QLatin1String("mask"));
}

ClipDef readClipDef(QXmlStreamReader &r, ReadCtx &ctx, QString *id) {
    ClipDef d;
    d.isMask = r.name() == QLatin1String("mask");
    const QXmlStreamAttributes a = r.attributes();
    *id = a.value(QStringLiteral("id")).toString();
    const QString unitsKey = d.isMask ? QStringLiteral("maskContentUnits") : QStringLiteral("clipPathUnits");
    d.objectBounds = a.value(unitsKey) == QLatin1String("objectBoundingBox");
    if (d.isMask) {
        d.alphaMask = a.value(QStringLiteral("mask-type")) == QLatin1String("alpha");
        for (const QString &decl : a.value(QStringLiteral("style")).toString().split(QLatin1Char(';'))) {
            if (decl.section(':', 0, 0).trimmed() == QLatin1String("mask-type")) d.alphaMask = decl.section(':', 1).trimmed() == QLatin1String("alpha");
        }
        d.pdfLuminosity = a.value(kOmaNs, QStringLiteral("pdf-luminosity")) == QLatin1String("1");
        bool ok = false; const qreal backdrop = a.value(kOmaNs, QStringLiteral("mask-backdrop")).toDouble(&ok);
        if (ok && std::isfinite(backdrop)) d.luminosityBackdrop = std::clamp(backdrop, qreal(0), qreal(1));
        const QString table = a.value(kOmaNs, QStringLiteral("mask-transfer")).toString();
        if (!table.isEmpty() && table.size() <= 131072) {
            const auto values = table.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (values.size() >= 2 && values.size() <= 4097) for (const QString &value : values) {
                const qreal v = value.toDouble(&ok);
                if (!ok || !std::isfinite(v)) { d.maskTransfer.clear(); break; }
                d.maskTransfer.append(std::clamp(v, qreal(0), qreal(1)));
            }
        }
        if (a.hasAttribute(QStringLiteral("maskUnits"))) { d.regionObjectBounds = a.value(QStringLiteral("maskUnits")) != QLatin1String("userSpaceOnUse"); d.hasRegion = true; }
        QRectF r = d.regionObjectBounds ? QRectF(-0.1, -0.1, 1.2, 1.2) : QRectF(0, 0, 0, 0);
        if (a.hasAttribute(QStringLiteral("x"))) { r.moveLeft(fraction(a.value(QStringLiteral("x")).toString(), r.x())); d.hasRegion = true; }
        if (a.hasAttribute(QStringLiteral("y"))) { r.moveTop(fraction(a.value(QStringLiteral("y")).toString(), r.y())); d.hasRegion = true; }
        if (a.hasAttribute(QStringLiteral("width"))) { r.setWidth(fraction(a.value(QStringLiteral("width")).toString(), r.width())); d.hasRegion = true; }
        if (a.hasAttribute(QStringLiteral("height"))) { r.setHeight(fraction(a.value(QStringLiteral("height")).toString(), r.height())); d.hasRegion = true; }
        if (d.hasRegion) d.region = r;
    }
    for (const QXmlStreamAttribute &at : a) {
        const QString q = at.qualifiedName().toString();
        if (q == QLatin1String("id") || q == unitsKey) continue;
        if (d.isMask && (q == QLatin1String("mask-type") || (at.namespaceUri() == kOmaNs && (at.name() == QLatin1String("pdf-luminosity") || at.name() == QLatin1String("mask-backdrop") || at.name() == QLatin1String("mask-transfer"))))) continue;
        if (d.isMask && (q == QLatin1String("maskUnits") || q == QLatin1String("x") || q == QLatin1String("y") || q == QLatin1String("width") || q == QLatin1String("height"))) continue;
        d.extraAttrs.insert(storedAttribute(at,ctx.doc), at.value().toString());
    }
    auto content = std::make_unique<Node>(NodeType::Group);
    readChildren(r, content.get(), ctx);
    d.content = std::shared_ptr<Node>(content.release());
    return d;
}

// Parse one raw chunk, moving every top-level clipPath/mask into
// doc.clips and returning what is left. `wrapped` says the chunk is
// already a full element rather than the inside of <defs>.
// Reads the clip and mask definitions directly inside <defs> from `r`;
// every other element and text is written to `rest`.
bool readClipsIn(QXmlStreamReader &r, Document &doc, ReadCtx &ctx, QString &rest, bool &found) {
    bool inDefs = false;
    while (!r.atEnd()) {
        ReadBudget::checkpoint();
        r.readNext();
        if (r.tokenType() == QXmlStreamReader::StartElement) {
            if (!inDefs) { inDefs = true; continue; }
            if (isClipElement(r)) {
                QString id;
                ClipDef d = readClipDef(r, ctx, &id);
                if (id.isEmpty()) continue;      // nothing can reference it
                doc.clips.insert(id, d);
                found = true;
            } else rest += rawElement(r);
        } else if (inDefs && (r.tokenType() == QXmlStreamReader::Characters || r.tokenType() == QXmlStreamReader::EntityReference)) {
            if (!r.isWhitespace()) rest += SvgIo::escapeXml(r.text().toString());
        }
    }
    return !r.hasError();
}

// The top-level elements and text of definitions this reader wrote itself,
// as ranges; comments and processing instructions between them are left
// out, as the XML reader would. Markup it never writes there (CDATA, DTDs,
// unbalanced or unterminated tags) gives nothing, and the caller parses.
struct DefsPiece { qsizetype begin = 0, end = 0; bool element = false; };
std::optional<QList<DefsPiece>> topLevelPieces(QStringView s) {
    QList<DefsPiece> pieces;
    const qsizetype n = s.size();
    qsizetype i = 0, elementStart = 0;
    int depth = 0;
    while (i < n) {
        const qsizetype lt = s.indexOf(u'<', i);
        if (lt < 0) { if (depth) return std::nullopt; pieces.append({i, n, false}); break; }
        if (!depth && lt > i) pieces.append({i, lt, false});
        const QStringView at = s.sliced(lt);
        qsizetype next = -1;
        if (at.startsWith(u"<!--")) { next = s.indexOf(u"-->", lt + 4); if (next < 0) return std::nullopt; next += 3; }
        else if (at.startsWith(u"<?")) { next = s.indexOf(u"?>", lt + 2); if (next < 0) return std::nullopt; next += 2; }
        else if (at.startsWith(u"<![CDATA[")) { if (!depth) return std::nullopt; next = s.indexOf(u"]]>", lt + 9); if (next < 0) return std::nullopt; next += 3; }
        else if (at.startsWith(u"<!")) return std::nullopt;
        else {
            QChar quote; qsizetype gt = -1;
            for (qsizetype k = lt + 1; k < n; ++k) {
                const QChar c = s[k];
                if (!quote.isNull()) { if (c == quote) quote = QChar(); }
                else if (c == u'"' || c == u'\'') quote = c;
                else if (c == u'<') return std::nullopt;
                else if (c == u'>') { gt = k; break; }
            }
            if (gt < 0) return std::nullopt;
            next = gt + 1;
            if (at.startsWith(u"</")) {
                if (--depth < 0) return std::nullopt;
                if (!depth) pieces.append({elementStart, next, true});
            } else if (s[gt - 1] == u'/') { if (!depth) pieces.append({lt, next, true}); }
            else if (!depth++) elementStart = lt;
        }
        i = next;
    }
    if (depth) return std::nullopt;
    return pieces;
}

QString extractClipsFrom(const QString &chunk, Document &doc, ReadCtx &ctx, bool wrapped) {
    Q_UNUSED(wrapped);
    if (chunk.trimmed().isEmpty()) return chunk;
    const QString open = defsOpenTag(doc);
    QString rest;
    bool found = false;
    // Large definitions are mostly gradients. Reading only the clip and
    // mask elements keeps the rest as written instead of tokenising and
    // rewriting all of it to find them.
    if (const auto pieces = topLevelPieces(chunk)) {
        rest.reserve(chunk.size());
        for (const DefsPiece &piece : *pieces) {
            ReadBudget::checkpoint();
            const QStringView text = QStringView(chunk).sliced(piece.begin, piece.end - piece.begin);
            if (!piece.element) {
                if (std::any_of(text.cbegin(), text.cend(), [](QChar c) { return c != u' ' && c != u'\t' && c != u'\n' && c != u'\r'; })) rest += text;
                continue;
            }
            QStringView name = text.sliced(1);
            for (qsizetype k = 0; k < name.size(); ++k)
                if (name[k] == u' ' || name[k] == u'\t' || name[k] == u'\n' || name[k] == u'\r' || name[k] == u'/' || name[k] == u'>') { name.truncate(k); break; }
            if (const qsizetype colon = name.lastIndexOf(u':'); colon >= 0) name = name.sliced(colon + 1);
            if (name != u"clipPath" && name != u"mask") { rest += text; continue; }
            QXmlStreamReader r(open + text + QStringLiteral("</defs>"));
            if (!readClipsIn(r, doc, ctx, rest, found)) return chunk;   // leave it raw rather than lose it
        }
        return found ? rest : chunk;
    }
    QXmlStreamReader r(open + chunk + QStringLiteral("</defs>"));
    if (!readClipsIn(r, doc, ctx, rest, found)) return chunk;          // leave it raw rather than lose it
    return found ? rest : chunk;
}

void extractClipDefs(Document &doc, ReadCtx &ctx) {
    doc.defsXml = extractClipsFrom(doc.defsXml, doc, ctx, false);
    // Our own arrowhead markers are regenerated on save; only foreign ones stay.
    doc.defsXml.remove(QRegularExpression(QStringLiteral("<marker\\s[^>]*\\bid=\"omk-[^\"]*\"[\\s\\S]*?</marker>\\s*")));
    QStringList keptTopLevel;
    for (const QString &raw : std::as_const(doc.preservedTopLevel)) {
        const QString left = extractClipsFrom(raw, doc, ctx, true);
        if (!left.trimmed().isEmpty()) keptTopLevel << left;
    }
    doc.preservedTopLevel = keptTopLevel;
}

// ── patterns in <defs> ──────────────────────────────────────────────────

// Read one <pattern>. `href` chains are resolved by the caller, so the
// "was it set" flags travel with it.
struct PatDef {
    PatternDef p;
    QString href;
    bool hasTile[4] = {false, false, false, false};   // x y width height
    bool hasUnits = false, hasContentUnits = false, hasTransform = false, hasViewBox = false, hasContent = false;
};

PatDef readPattern(QXmlStreamReader &r, ReadCtx &ctx, QString *id) {
    PatDef d;
    const QXmlStreamAttributes a = r.attributes();
    *id = a.value(QStringLiteral("id")).toString();
    auto has = [&](const char *k) { return a.hasAttribute(QLatin1String(k)); };
    auto val = [&](const char *k) { return a.value(QLatin1String(k)).toString(); };
    for (const QXmlStreamAttribute &at : a) if (at.name() == QLatin1String("href")) d.href = at.value().toString();
    if (d.href.startsWith(QLatin1Char('#'))) d.href.remove(0, 1);
    if (has("patternUnits")) { d.hasUnits = true; d.p.objectBounds = val("patternUnits") != QLatin1String("userSpaceOnUse"); }
    if (has("patternContentUnits")) { d.hasContentUnits = true; d.p.contentObjectBounds = val("patternContentUnits") == QLatin1String("objectBoundingBox"); }
    if (has("patternTransform")) { d.hasTransform = true; d.p.patternTransform = SvgIo::parseTransform(val("patternTransform")); }
    if (has("viewBox")) {
        const QStringList n = val("viewBox").split(SvgIo::numberSeparators(), Qt::SkipEmptyParts);
        if (n.size() == 4) { d.hasViewBox = true; d.p.viewBox = QRectF(n[0].toDouble(), n[1].toDouble(), n[2].toDouble(), n[3].toDouble()); }
    }
    QRectF t = d.p.tile;
    if (has("x")) { d.hasTile[0] = true; t.moveLeft(fraction(val("x"), 0)); }
    if (has("y")) { d.hasTile[1] = true; t.moveTop(fraction(val("y"), 0)); }
    if (has("width")) { d.hasTile[2] = true; t.setWidth(fraction(val("width"), 1)); }
    if (has("height")) { d.hasTile[3] = true; t.setHeight(fraction(val("height"), 1)); }
    d.p.tile = t;
    QScopedValueRollback<QSizeF> viewportScope(ctx.viewport,d.hasViewBox?d.p.viewBox.size():d.p.contentObjectBounds?QSizeF(1,1):d.p.tile.size());
    static const QStringList consumed = {QStringLiteral("id"), QStringLiteral("patternUnits"), QStringLiteral("patternContentUnits"),
                                         QStringLiteral("patternTransform"), QStringLiteral("viewBox"), QStringLiteral("x"),
                                         QStringLiteral("y"), QStringLiteral("width"), QStringLiteral("height"),
                                         QStringLiteral("href"), QStringLiteral("xlink:href")};
    for (const QXmlStreamAttribute &at : a) {
        if (at.namespaceUri() == kOmaNs && at.name() == QLatin1String("tile-type")) {
            d.p.tileType = at.value().toString().trimmed();
            continue;
        }
        if (at.namespaceUri() == kOmaNs && at.name() == QLatin1String("brick-offset")) {
            bool ok = false; const qreal off = at.value().toDouble(&ok);
            if (ok && std::isfinite(off)) d.p.brickOffset = std::clamp<qreal>(off, 0.0, 1.0);
            continue;
        }
        const QString q = at.qualifiedName().toString();
        if (consumed.contains(q)) continue;
        d.p.extraAttrs.insert(storedAttribute(at,ctx.doc), at.value().toString());
    }
    auto content = std::make_unique<Node>(NodeType::Group);
    readChildren(r, content.get(), ctx);
    d.hasContent = content->childCount() > 0;
    d.p.content = std::shared_ptr<Node>(content.release());
    return d;
}

QString extractPatternsFrom(const QString &chunk, Document &doc, ReadCtx &ctx, QMap<QString, PatDef> &defs, QStringList &order) {
    // An absent XML local name proves this extraction pass has no work.
    // Avoid rebuilding all mesh controls just to discover there is no pattern.
    if (!chunk.contains(QLatin1String("pattern"))) return chunk;
    if (chunk.trimmed().isEmpty()) return chunk;
    const QString xml = defsOpenTag(doc) + chunk + QStringLiteral("</defs>");
    QXmlStreamReader r(xml);
    QString rest;
    bool inDefs = false, found = false;
    while (!r.atEnd()) {
        ReadBudget::checkpoint();
        r.readNext();
        if (r.tokenType() == QXmlStreamReader::StartElement) {
            if (!inDefs) { inDefs = true; continue; }
            const bool freeform = r.attributes().hasAttribute(kOmaNs, QStringLiteral("freeform"))
                && !r.attributes().value(QStringLiteral("id")).isEmpty()
                && FreeformGradient::fromJson(r.attributes().value(kOmaNs, QStringLiteral("freeform")).toString()).isValid();
            if (r.namespaceUri() == kSvgNs && r.name() == QLatin1String("pattern") && !freeform) {
                QString id;
                PatDef d = readPattern(r, ctx, &id);
                if (id.isEmpty()) continue;
                defs.insert(id, d);
                order << id;
                found = true;
            } else rest += rawElement(r);
        } else if (inDefs && (r.tokenType() == QXmlStreamReader::Characters || r.tokenType() == QXmlStreamReader::EntityReference)) {
            if (!r.isWhitespace()) rest += SvgIo::escapeXml(r.text().toString());
        }
    }
    if (r.hasError()) return chunk;
    return found ? rest : chunk;
}

// Derived patterns that only re-transform a base (what the writer emits for
// a per-object pattern transform): folded back into the paint on read.
using FoldedPatterns = QHash<QString, QPair<QString, QTransform>>;   // id → (base id, paint transform)

FoldedPatterns extractPatterns(Document &doc, ReadCtx &ctx) {
    QMap<QString, PatDef> defs;
    QStringList order;
    doc.defsXml = extractPatternsFrom(doc.defsXml, doc, ctx, defs, order);
    QStringList keptTopLevel;
    for (const QString &raw : std::as_const(doc.preservedTopLevel)) {
        const QString left = extractPatternsFrom(raw, doc, ctx, defs, order);
        if (!left.trimmed().isEmpty()) keptTopLevel << left;
    }
    doc.preservedTopLevel = keptTopLevel;
    // A def that adds nothing but a patternTransform to its base is a
    // per-object transform, not a pattern of its own — unless something
    // derives from it in turn.
    FoldedPatterns folded;
    {
        QSet<QString> bases, referenced;
        for (const QString &id : std::as_const(order)) if (!defs[id].href.isEmpty()) bases.insert(defs[id].href);
        // Only a variant some paint actually uses folds; an unreferenced one
        // is a library pattern in its own right and must survive a save.
        for (Node *n : allModelNodes(doc)) for (const Paint *p : allPaints(n)) if (p->kind == Paint::Reference) referenced.insert(refId(p->ref));
        for (const QString &id : std::as_const(order)) {
            const PatDef &d = defs[id];
            if (d.href.isEmpty() || d.href == id || !defs.contains(d.href) || bases.contains(id) || !referenced.contains(id)) continue;
            if (!d.hasTransform || d.hasContent || d.hasUnits || d.hasContentUnits || d.hasViewBox || !d.p.extraAttrs.isEmpty()) continue;
            if (d.hasTile[0] || d.hasTile[1] || d.hasTile[2] || d.hasTile[3]) continue;
            folded.insert(id, {d.href, d.p.patternTransform});
        }
    }
    // href chains: inherit content, tile geometry and units from the base.
    for (int pass = 0; pass < 8; ++pass) {
        bool changed = false;
        for (const QString &id : std::as_const(order)) {
            PatDef &d = defs[id];
            if (d.href.isEmpty() || !defs.contains(d.href) || d.href == id) continue;
            const PatDef &base = defs[d.href];
            if (!d.hasContent && base.hasContent) { d.p.content = base.p.content; d.hasContent = true; changed = true; }
            if (!d.hasUnits && base.hasUnits) { d.p.objectBounds = base.p.objectBounds; d.hasUnits = true; changed = true; }
            if (!d.hasContentUnits && base.hasContentUnits) { d.p.contentObjectBounds = base.p.contentObjectBounds; d.hasContentUnits = true; changed = true; }
            if (!d.hasTransform && base.hasTransform) { d.p.patternTransform = base.p.patternTransform; d.hasTransform = true; changed = true; }
            if (!d.hasViewBox && base.hasViewBox) { d.p.viewBox = base.p.viewBox; d.hasViewBox = true; changed = true; }
            for (int i = 0; i < 4; ++i) {
                if (d.hasTile[i] || !base.hasTile[i]) continue;
                QRectF t = d.p.tile;
                if (i == 0) t.moveLeft(base.p.tile.x());
                else if (i == 1) t.moveTop(base.p.tile.y());
                else if (i == 2) t.setWidth(base.p.tile.width());
                else t.setHeight(base.p.tile.height());
                d.p.tile = t;
                d.hasTile[i] = true;
                changed = true;
            }
        }
        if (!changed) break;
    }
    for (const QString &id : std::as_const(order)) if (!folded.contains(id)) doc.patterns.insert(id, defs[id].p);
    // The folded transform is what the derived def showed, on top of the
    // base's own: base × T = derived.
    for (auto it = folded.begin(); it != folded.end(); ++it) {
        const QString base = it.value().first;
        if (!doc.patterns.contains(base)) continue;
        it.value().second = doc.patterns.value(base).patternTransform.inverted() * it.value().second;
    }
    return folded;
}

void resolvePatternPaints(Document &doc, const FoldedPatterns &folded) {
    if (doc.patterns.isEmpty()) return;
    std::vector<Node *> all = allModelNodes(doc);
    for (Node *n : all) {
        std::vector<Paint *> paints = allPaints(n);
        for (auto &o : n->overrides) { if (o.fill) paints.push_back(&*o.fill); if (o.stroke) paints.push_back(&*o.stroke); }
        for (Paint *p : paints) {
            if (p->kind != Paint::Reference) continue;
            QString id = refId(p->ref);
            QTransform extra;
            if (folded.contains(id)) { extra = folded.value(id).second; id = folded.value(id).first; }
            if (id.isEmpty() || !doc.patterns.contains(id)) continue;
            p->kind = Paint::Pattern;
            p->ref = id;
            p->patternTransform = extra;
        }
    }
}

// ── symbols in <defs> ───────────────────────────────────────────────────

SymbolDef readSymbol(QXmlStreamReader &r, ReadCtx &ctx, QString *id) {
    SymbolDef d;
    const QXmlStreamAttributes a = r.attributes();
    QScopedValueRollback<QMap<QString, QString>> inheritedScope(ctx.inherited);
    QScopedValueRollback<bool> spaceScope(ctx.preserveSpace);
    inheritAttributes(ctx, a);
    *id = a.value(QStringLiteral("id")).toString();
    // A box this writer added for Illustrator is not part of the symbol.
    const bool autoBox = a.value(QStringLiteral("omavector:symbol-box")) == QLatin1String("auto");
    if (!autoBox && a.hasAttribute(QStringLiteral("viewBox"))) {
        const QStringList n = a.value(QStringLiteral("viewBox")).toString().split(SvgIo::numberSeparators(), Qt::SkipEmptyParts);
        if (n.size() == 4) d.viewBox = QRectF(n[0].toDouble(), n[1].toDouble(), n[2].toDouble(), n[3].toDouble());
    }
    for (const QXmlStreamAttribute &at : a) {
        const QString q = at.qualifiedName().toString();
        if (q == QLatin1String("id") || q == QLatin1String("viewBox") || q == QLatin1String("omavector:symbol-box")) continue;
        d.extraAttrs.insert(storedAttribute(at,ctx.doc), at.value().toString());
    }
    auto content = std::make_unique<Node>(NodeType::Group);
    content->name=a.value(QStringLiteral("http://www.inkscape.org/namespaces/inkscape"),QStringLiteral("label")).toString();
    readChildren(r, content.get(), ctx);   // <title> lands in content->name
    d.content = std::shared_ptr<Node>(content.release());
    return d;
}

QString extractSymbolsFrom(const QString &chunk, Document &doc, ReadCtx &ctx) {
    if (!chunk.contains(QLatin1String("symbol"))) return chunk;
    if (chunk.trimmed().isEmpty()) return chunk;
    const QString xml = defsOpenTag(doc) + chunk + QStringLiteral("</defs>");
    QXmlStreamReader r(xml);
    QString rest;
    bool inDefs = false, found = false;
    while (!r.atEnd()) {
        ReadBudget::checkpoint();
        r.readNext();
        if (r.tokenType() == QXmlStreamReader::StartElement) {
            if (!inDefs) { inDefs = true; continue; }
            if (r.namespaceUri() == kSvgNs && r.name() == QLatin1String("symbol")) {
                QString id;
                SymbolDef d = readSymbol(r, ctx, &id);
                if (id.isEmpty()) continue;      // nothing can reference it
                doc.symbols.insert(id, d);
                found = true;
            } else rest += rawElement(r);
        } else if (inDefs && (r.tokenType() == QXmlStreamReader::Characters || r.tokenType() == QXmlStreamReader::EntityReference)) {
            if (!r.isWhitespace()) rest += SvgIo::escapeXml(r.text().toString());
        }
    }
    if (r.hasError()) return chunk;
    return found ? rest : chunk;
}

void extractSymbols(Document &doc, ReadCtx &ctx) {
    doc.defsXml = extractSymbolsFrom(doc.defsXml, doc, ctx);
    QStringList keptTopLevel;
    for (const QString &raw : std::as_const(doc.preservedTopLevel)) {
        const QString left = extractSymbolsFrom(raw, doc, ctx);
        if (!left.trimmed().isEmpty()) keptTopLevel << left;
    }
    doc.preservedTopLevel = keptTopLevel;
}

// The public painted-clip projection contains ONE geometry definition and two
// ordinary SVG uses. Private state contains appearance/editing metadata only,
// never a second copy of d. Validate the complete relationship before restoring
// one live path. Edited projections fall back to their current visible paints.
void restorePaintedClipProjections(Document &doc, ReadCtx &ctx) {
    const QString key=QStringLiteral("omavector:clip-paint-source");
    QList<Node *> groups;QMap<QString,int> references;
    // Restoration only removes public phase references. Initial counts are
    // conservative for later candidates and avoid scanning the document per clip.
    for(Node *node:allModelNodes(doc)) {
        if(node->isContainer() && node->extraAttrs.contains(key))groups<<node;
        if(node->type==NodeType::Use)++references[node->href];
    }
    // A validated outer projection discards its public paint subtrees. Parse
    // nested candidates first: private attributes and hashes are user-editable,
    // so a child must never remain in this worklist after its parent deletes it.
    const auto depth=[](const Node *n){int value=0;for(;n;n=n->parent)++value;return value;};
    std::stable_sort(groups.begin(),groups.end(),[&](const Node *a,const Node *b){return depth(a)>depth(b);});
    for(Node *group:groups) {
        const QString encoded=group->extraAttrs.take(key);
        const auto rasterState=QJsonDocument::fromJson(QByteArray::fromBase64(group->extraAttrs.take(QStringLiteral("omavector:clip-raster-state")).toLatin1())).array();
        const bool raster=!rasterState.isEmpty();
        group->extraAttrs.remove(QStringLiteral("omavector:ai-clip-order"));
        auto target=[&](const Node *use)->const Node * {
            if(!use || use->type!=NodeType::Use || !use->href.startsWith('#'))return nullptr;
            const auto it=doc.symbols.constFind(use->href.mid(1));
            if(it==doc.symbols.cend() || !it->content || !it->content->transform.isIdentity() || it->content->children.size()!=1)return nullptr;
            const Node *path=it->content->children.front().get();return path->type==NodeType::Path ? path : nullptr;
        };
        Node *fill=group->children.size()==3 ? group->children[0].get() : nullptr;
        Node *content=group->children.size()==3 ? group->children[1].get() : nullptr;
        Node *stroke=group->children.size()==3 ? group->children[2].get() : nullptr;
        const Node *geometry=target(fill);
        QString geometryHref=fill?fill->href:QString();
        if(raster && content) {
            const auto clip=doc.clips.constFind(content->clipRef);
            if(clip!=doc.clips.cend() && clip->content && clip->content->children.size()==1) {
                const Node *use=clip->content->children.front().get();geometry=target(use);geometryHref=use->href;
            }
        }
        std::unique_ptr<Node> mask;
        if(encoded.size()<=4*1024*1024) {
            const QByteArray source=QByteArray::fromBase64(encoded.toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
            const QString wrapped=clipXmlWrapper(QString::fromUtf8(source),&doc);
            QXmlStreamReader reader(wrapped);Document isolated;ReadCtx privateContext{isolated};
            privateContext.fontPrograms=ctx.fontPrograms;
            if(!source.isEmpty() && reader.readNextStartElement() && reader.readNextStartElement())mask=readElement(reader,privateContext,false);
            bool extra=false;while(!reader.atEnd()){reader.readNext();if(reader.isStartElement() || (reader.isCharacters()&&!reader.isWhitespace()))extra=true;}
            if(reader.hasError() || extra || !mask || mask->type!=NodeType::Path || !mask->path.subs.isEmpty()
                || !mask->children.empty() || !privateContext.inlineDefs.isEmpty() || !privateContext.inlineGradients.isEmpty())mask.reset();
        }
        bool valid=mask && geometry && stroke && target(stroke)==geometry && content->type==NodeType::Group
            && fill->children.empty() && stroke->children.empty()
            && fill->innerXml==mask->innerXml && stroke->innerXml==mask->innerXml
            && fill->href==stroke->href && mask->id==fill->href.mid(1) && !doc.root()->find(mask->id)
            && fill->transform.isIdentity() && stroke->transform.isIdentity() && fill->rect.isNull() && stroke->rect.isNull()
            && fill->visible==mask->visible && stroke->visible==mask->visible && fill->locked==mask->locked && stroke->locked==mask->locked
            && fill->style==Node::clipPaintPhase(mask->style,false) && stroke->style==Node::clipPaintPhase(mask->style,true)
            && fill->clipRef.isEmpty() && fill->maskRef.isEmpty() && stroke->clipRef.isEmpty() && stroke->maskRef.isEmpty()
            && content->transform.isIdentity() && geometry->visible && !geometry->locked
            && geometry->extraAttrs.value(QStringLiteral("omavector:clip-geometry"))==QLatin1String("v1")
            && !geometry->extraAttrs.contains(QStringLiteral("__clipGeometryStyle"));
        if(valid) {
            auto fillAttrs=fill->extraAttrs,strokeAttrs=stroke->extraAttrs;
            fillAttrs.remove(QStringLiteral("omavector:subpath-names"));strokeAttrs.remove(QStringLiteral("omavector:subpath-names"));
            valid=fillAttrs==mask->extraAttrs && strokeAttrs==mask->extraAttrs && fill->brush==mask->brush && stroke->brush==mask->brush
                && fill->name==mask->name && stroke->name==mask->name && fill->overrides.isEmpty() && stroke->overrides.isEmpty()
                && fill->tintAmount==0 && stroke->tintAmount==0;
        }
        if(raster) {
            valid=mask && geometry && fill && stroke && content->type==NodeType::Group && content->transform.isIdentity()
                && mask->id==geometryHref.mid(1) && !doc.root()->find(mask->id)
                && geometry->visible && !geometry->locked
                && geometry->extraAttrs.value(QStringLiteral("omavector:clip-geometry"))==QLatin1String("v1")
                && !geometry->extraAttrs.contains(QStringLiteral("__clipGeometryStyle"))
                && rasterState.size()==4 && rasterState[0].toString()==clipProjectionHash(QString::fromUtf8(QByteArray::fromBase64(encoded.toLatin1())),&doc)
                && rasterState[1].toString()==clipGeometryHash(geometry,group)
                && !fill->extraAttrs.value(QStringLiteral("__clipRasterHash")).isEmpty()
                && rasterState[2].toString()==fill->extraAttrs.value(QStringLiteral("__clipRasterHash"))
                && rasterState[3].toString()==stroke->extraAttrs.value(QStringLiteral("__clipRasterHash"));
        }
        if(valid) {
            const auto clip=doc.clips.constFind(content->clipRef);
            valid=clip!=doc.clips.cend() && !clip->isMask && !clip->objectBounds && clip->content
                && clip->content->transform.isIdentity() && clip->content->children.size()==1;
            if(valid) {
                const Node *use=clip->content->children.front().get();
                valid=use->type==NodeType::Use && use->href==geometryHref && use->transform.isIdentity() && use->rect.isNull() && use->visible
                    && use->extraAttrs.value(QStringLiteral("clip-rule"))==(mask->style.fillRule==Qt::OddEvenFill?QLatin1String("evenodd"):QLatin1String("nonzero"));
            }
            valid &= references.value(geometryHref)==(raster?1:3);
        }
        if(valid) {
            const QString id=mask->id;
            mask->path=geometry->path;mask->transform=geometry->transform;
            auto clipped=group->takeChild(1);group->children.clear();group->appendChild(std::move(clipped));group->appendChild(std::move(mask));
            group->extraAttrs.insert(QStringLiteral("omavector:ai-clip-order"),QStringLiteral("fill-content-stroke"));
            doc.symbols.remove(id);
        } else {
            // A foreign editor changed paint/order/style: keep that public
            // appearance, rather than replacing it with stale private state.
            for(auto &child:group->children)if(const Node *shape=target(child.get())) {
                // Keep the use's composite opacity/effects outside its inherited
                // paint; explicit attributes edited on the geometry win inside.
                auto painted=shape->clone();painted->id.clear();painted->style=child->style;painted->brush=child->brush;
                painted->style.opacity=1;painted->style.blend.clear();painted->style.effects.clear();
                const auto declared=QJsonDocument::fromJson(shape->extraAttrs.value(QStringLiteral("__clipGeometryStyle")).toUtf8()).object();
                QMap<QString,QString> leftover;
                for(auto it=declared.begin();it!=declared.end();++it)applyStyleProp(*painted,it.key(),it.value().toString(),leftover);
                painted->extraAttrs.remove(QStringLiteral("omavector:clip-geometry"));painted->extraAttrs.remove(QStringLiteral("__clipGeometryStyle"));
                auto holder=std::make_unique<Node>(NodeType::Group);holder->setProps(child->props());holder->type=NodeType::Group;
                holder->href.clear();holder->symbolRef.clear();holder->extraAttrs.remove(QStringLiteral("omavector:subpath-names"));
                holder->appendChild(std::move(painted));holder->parent=group;child=std::move(holder);
            }
        }
    }
}

// <use> may point at any element kept in <defs>: Illustrator's Export As SVG
// stores an image once and places it by reference, and its Save As SVG clips
// through <clipPath><use/></clipPath>. Such a target is a symbol in all but
// name, so it becomes one and its instances resolve like any other.
void promoteUseTargets(Document &doc, ReadCtx &ctx) {
    static const QSet<QString> drawable{QStringLiteral("g"), QStringLiteral("rect"), QStringLiteral("circle"), QStringLiteral("ellipse"), QStringLiteral("line"), QStringLiteral("polyline"),
        QStringLiteral("polygon"), QStringLiteral("path"), QStringLiteral("text"), QStringLiteral("image"), QStringLiteral("use")};
    for (int round = 0; round < 8; ++round) {   // a promoted group may use further definitions
        QSet<QString> wanted;
        for (Node *n : allModelNodes(doc)) {
            if (n->type != NodeType::Use || !n->href.startsWith(QLatin1Char('#'))) continue;
            const QString id = n->href.mid(1);
            if (!doc.symbols.contains(id) && !doc.root()->find(id)) wanted.insert(id);
        }
        if (wanted.isEmpty() || doc.defsXml.trimmed().isEmpty()) return;
        const QString xml = defsOpenTag(doc) + doc.defsXml + QStringLiteral("</defs>");
        QXmlStreamReader r(xml);
        QString rest;
        bool inDefs = false, found = false;
        while (!r.atEnd()) {
            ReadBudget::checkpoint();
            r.readNext();
            if (r.tokenType() == QXmlStreamReader::StartElement) {
                if (!inDefs) { inDefs = true; continue; }
                const QString id = r.attributes().value(QStringLiteral("id")).toString();
                if (r.namespaceUri() == kSvgNs && wanted.contains(id) && drawable.contains(r.name().toString())) {
                    SymbolDef d;
                    auto content = std::make_unique<Node>(NodeType::Group);
                    if (auto child = readElement(r, ctx, false)) {
                        child->id = child->extraAttrs.take(QStringLiteral("omavector:definition-node-id"));
                        content->name = child->extraAttrs.take(QStringLiteral("omavector:definition-name"));
                        content->appendChild(std::move(child));
                    }
                    // Keep a drawable definition drawable in portable SVG.
                    // A clipPath use cannot reference a symbol in SVG 1.1.
                    d.extraAttrs.insert(QStringLiteral("omavector:use-target"), QStringLiteral("1"));
                    d.content = std::shared_ptr<Node>(content.release());
                    doc.symbols.insert(id, d);
                    found = true;
                } else rest += rawElement(r);
            } else if (inDefs && (r.tokenType() == QXmlStreamReader::Characters || r.tokenType() == QXmlStreamReader::EntityReference)) {
                if (!r.isWhitespace()) rest += SvgIo::escapeXml(r.text().toString());
            }
        }
        if (r.hasError() || !found) return;
        doc.defsXml = rest;
    }
}

// <use href="#id"> → a typed symbol instance when the id is a symbol; any
// other target stays as the raw href (an in-tree clone, resolved live).
void resolveUseRefs(Document &doc) {
    if (doc.symbols.isEmpty()) return;
    for (Node *n : allModelNodes(doc)) {
        if (n->type != NodeType::Use || !n->href.startsWith(QLatin1Char('#'))) continue;
        const QString id = n->href.mid(1);
        if (!doc.symbols.contains(id)) continue;
        n->symbolRef = id;
        n->href.clear();
    }
}

// Turn clip-path="url(#id)" / mask="url(#id)" on nodes into typed refs.
// Anything that does not resolve stays a raw attribute and round-trips.
void resolveClipRefs(Document &doc) {
    if (doc.clips.isEmpty()) return;
    std::vector<Node *> all = allModelNodes(doc);
    for (Node *n : all) {
        for (int pass = 0; pass < 2; ++pass) {
            const bool mask = pass == 1;
            const QString key = mask ? QStringLiteral("mask") : QStringLiteral("clip-path");
            QString value = n->extraAttrs.value(key);
            bool fromStyle = false;
            if (value.isEmpty() && n->extraAttrs.contains(QStringLiteral("style"))) {
                for (const QString &decl : n->extraAttrs.value(QStringLiteral("style")).split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
                    const int c = decl.indexOf(QLatin1Char(':'));
                    if (c <= 0 || decl.left(c).trimmed() != key) continue;
                    value = decl.mid(c + 1).trimmed();
                    fromStyle = true;
                }
            }
            const QString id = refId(value);
            if (id.isEmpty()) continue;
            auto it = doc.clips.constFind(id);
            if (it == doc.clips.constEnd() || it->isMask != mask) continue;
            (mask ? n->maskRef : n->clipRef) = id;
            if (fromStyle) {
                QStringList kept;
                for (const QString &decl : n->extraAttrs.value(QStringLiteral("style")).split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
                    const int c = decl.indexOf(QLatin1Char(':'));
                    if (c > 0 && decl.left(c).trimmed() == key) continue;
                    kept << decl;
                }
                if (kept.isEmpty()) n->extraAttrs.remove(QStringLiteral("style"));
                else n->extraAttrs.insert(QStringLiteral("style"), kept.join(QLatin1Char(';')));
            } else n->extraAttrs.remove(key);
        }
    }
}

static bool forbiddenXmlCharAt(const QString &s, qsizetype i) {
    const char16_t u = s[i].unicode();
    if (u < 0x20) return u != u'\t' && u != u'\n' && u != u'\r';
    if (u < 0xD800) return false;
    if (u >= 0xFFFE) return true;
    if (u >= 0xE000) return false;
    if (u < 0xDC00) return i + 1 >= s.size() || !s[i + 1].isLowSurrogate();
    return i == 0 || !s[i - 1].isHighSurrogate();
}
static bool hasForbiddenXmlChar(const QString &s) {
    const QChar *d = s.constData();
    for (qsizetype i = 0, n = s.size(); i < n; ++i) {
        const char16_t u = d[i].unicode();
        if ((u < 0x20 && u != u'\t' && u != u'\n' && u != u'\r') || (u >= 0xD800 && forbiddenXmlCharAt(s, i))) return true;
    }
    return false;
}

QString SvgIo::escapeXml(const QString &s, bool attribute) {
    // Data URLs and encoded PDF/font resources normally need no escaping.
    // Keep their implicitly shared storage instead of appending megabytes
    // one QChar at a time.
    if (!s.contains(QLatin1Char('&')) && !s.contains(QLatin1Char('<')) && !s.contains(QLatin1Char('>'))
        && (!attribute || (!s.contains(QLatin1Char('"')) && !s.contains(QLatin1Char('\r'))
            && !s.contains(QLatin1Char('\n')) && !s.contains(QLatin1Char('\t'))))
        && !hasForbiddenXmlChar(s)) return s;
    QString o;
    o.reserve(s.size());
    for (qsizetype i = 0; i < s.size(); ++i) {
        const QChar c = s[i];
        // XML 1.0 has no way to carry these, even as a character reference.
        if (forbiddenXmlCharAt(s, i)) continue;
        if (c == QLatin1Char('&')) o += QLatin1String("&amp;");
        else if (c == QLatin1Char('<')) o += QLatin1String("&lt;");
        else if (c == QLatin1Char('>')) o += QLatin1String("&gt;");
        else if (attribute && c == QLatin1Char('"')) o += QLatin1String("&quot;");
        else if (attribute && c == QLatin1Char('\r')) o += QLatin1String("&#13;");
        else if (attribute && c == QLatin1Char('\n')) o += QLatin1String("&#10;");
        else if (attribute && c == QLatin1Char('\t')) o += QLatin1String("&#9;");
        else o += c;
    }
    return o;
}

qreal SvgIo::parseLength(const QString &in, bool *ok) {
    const QString s = in.trimmed();
    static const QRegularExpression re(QStringLiteral("^([-+]?(?:\\d+\\.?\\d*|\\.\\d+)(?:[eE][-+]?\\d+)?)\\s*(px|pt|pc|mm|cm|in|%|em|ex)?$"));
    const QRegularExpressionMatch m = re.match(s);
    if (!m.hasMatch()) { if (ok) *ok = false; return 0; }
    if (ok) *ok = true;
    const qreal v = m.captured(1).toDouble();
    const QString u = m.captured(2);
    if (u == QLatin1String("pt")) return v * 96.0 / 72.0;
    if (u == QLatin1String("pc")) return v * 16.0;
    if (u == QLatin1String("mm")) return v * 96.0 / 25.4;
    if (u == QLatin1String("cm")) return v * 96.0 / 2.54;
    if (u == QLatin1String("in")) return v * 96.0;
    if (u == QLatin1String("em")) return v * 16.0;
    return v;
}

QTransform SvgIo::parseTransform(const QString &s, bool *ok) {
    QTransform t;
    static const QRegularExpression re(QStringLiteral("(matrix|translate|scale|rotate|skewX|skewY)\\s*\\(([^)]*)\\)"));
    QRegularExpressionMatchIterator it = re.globalMatch(s);
    bool any = false;
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        any = true;
        const QString fn = m.captured(1);
        QList<qreal> a;
        for (const QString &p : m.captured(2).split(SvgIo::numberSeparators(), Qt::SkipEmptyParts)) a.append(p.toDouble());
        QTransform part;
        if (fn == QLatin1String("matrix") && a.size() == 6) part = QTransform(a[0], a[1], a[2], a[3], a[4], a[5]);
        else if (fn == QLatin1String("translate") && !a.isEmpty()) part.translate(a[0], a.size() > 1 ? a[1] : 0);
        else if (fn == QLatin1String("scale") && !a.isEmpty()) part.scale(a[0], a.size() > 1 ? a[1] : a[0]);
        else if (fn == QLatin1String("rotate") && !a.isEmpty()) {
            if (a.size() >= 3) { part.translate(a[1], a[2]); part.rotate(a[0]); part.translate(-a[1], -a[2]); }
            else part.rotate(a[0]);
        }
        else if (fn == QLatin1String("skewX") && !a.isEmpty()) part.shear(std::tan(qDegreesToRadians(a[0])), 0);
        else if (fn == QLatin1String("skewY") && !a.isEmpty()) part.shear(0, std::tan(qDegreesToRadians(a[0])));
        // SVG applies transforms left-to-right as post-multiplication in
        // column-vector terms; Qt's row-vector convention makes that part * t.
        t = part * t;
    }
    if (ok) *ok = any || s.trimmed().isEmpty();
    return t;
}

QString SvgIo::transformToSvg(const QTransform &t, int prec) {
    if (t.isIdentity()) return QString();
    if (t.type() == QTransform::TxTranslate) return QStringLiteral("translate(%1 %2)").arg(formatNumber(t.dx(), prec), formatNumber(t.dy(), prec));
    return QStringLiteral("matrix(%1 %2 %3 %4 %5 %6)").arg(formatNumber(t.m11(), prec), formatNumber(t.m12(), prec), formatNumber(t.m21(), prec), formatNumber(t.m22(), prec), formatNumber(t.dx(), prec), formatNumber(t.dy(), prec));
}

// ── read ────────────────────────────────────────────────────────────────

namespace {
// Illustrator SVG exports commonly put their paint in simple class rules.
// Resolve this closed subset before reading nodes so it also reaches inherited
// group paint, gradient stops and text spans. Remove the resolved sheets: keeping
// them would override later edits when another SVG viewer opens the saved file.
// Whether the bytes can hold a <style> element: "style" opening a tag,
// bare or after a namespace prefix. Entity declarations could hide markup,
// so a document with any is scanned in full. style="" attributes alone
// (in every OmaVector document) do not cost a full XML pass.
bool mayHoldStyleElement(const QByteArray &data) {
    if (data.contains("<!ENTITY")) return true;
    for (qsizetype at = data.indexOf("style"); at >= 0; at = data.indexOf("style", at + 5)) {
        qsizetype i = at - 1;
        if (i >= 0 && data[i] == ':') {
            --i;
            while (i >= 0 && (std::isalnum(uchar(data[i])) || data[i] == '_' || data[i] == '-' || data[i] == '.' || uchar(data[i]) >= 0x80)) --i;
        }
        if (i >= 0 && data[i] == '<') return true;
    }
    return false;
}

QByteArray inlineClassStyles(const QByteArray &data) {
    if (!mayHoldStyleElement(data)) return data;
    struct Rule { QStringList classes; QString declarations; };
    QList<Rule> rules;
    QXmlStreamReader scan(data);
    qsizetype styleBytes = 0;
    const QRegularExpression comments(QStringLiteral("/\\*.*?\\*/"), QRegularExpression::DotMatchesEverythingOption);
    const QRegularExpression selector(QStringLiteral("^\\.[A-Za-z_][A-Za-z0-9_-]*$"));
    const QRegularExpression rule(QStringLiteral("\\s*([^{}]+)\\{([^{}]*)\\}"));
    while (!scan.atEnd()) {
        ReadBudget::checkpoint(); scan.readNext();
        if (!scan.isStartElement() || scan.namespaceUri() != kSvgNs || scan.name() != QLatin1String("style")) continue;
        const auto attrs = scan.attributes();
        if ((!attrs.value("type").isEmpty() && attrs.value("type") != QLatin1String("text/css"))
            || !attrs.value("media").isEmpty()) return data;
        QString css = scan.readElementText();
        styleBytes += css.size();
        if (styleBytes > 1024*1024 || css.contains('!') || css.contains('@') || css.contains('\\')) return data;
        css.remove(comments);
        qsizetype at = 0;
        while (at < css.size() && !css.mid(at).trimmed().isEmpty()) {
            const auto match = rule.match(css, at, QRegularExpression::NormalMatch, QRegularExpression::AnchorAtOffsetMatchOption);
            if (!match.hasMatch() || rules.size() >= 4096) return data;
            Rule parsed;
            for (const QString &part : match.captured(1).split(',')) {
                const QString name = part.trimmed();
                if (!selector.match(name).hasMatch()) return data;
                parsed.classes.append(name.mid(1));
            }
            parsed.declarations = match.captured(2).trimmed() + ';';
            rules.append(parsed); at = match.capturedEnd();
        }
    }
    if (scan.hasError() || rules.isEmpty()) return data;
    QByteArray resolved;
    QXmlStreamReader reader(data); QXmlStreamWriter writer(&resolved);
    while (!reader.atEnd()) {
        ReadBudget::checkpoint(); reader.readNext();
        if (!reader.isStartElement() || reader.namespaceUri() != kSvgNs) { writer.writeCurrentToken(reader); continue; }
        if (reader.name() == QLatin1String("style")) { reader.skipCurrentElement(); continue; }
        const auto attrs = reader.attributes();
        const auto classes = fieldsOf(attrs.value("class"), false);
        QString style;
        // Equal-specificity class rules cascade in sheet order, regardless of
        // the order of names in class="". Inline declarations take precedence.
        for (const auto &entry : rules) {
            bool matches = false;
            for (const auto &name : entry.classes) matches |= classes.contains(name);
            if (matches) style += entry.declarations;
        }
        if (style.isEmpty()) { writer.writeCurrentToken(reader); continue; }
        writer.writeStartElement(reader.qualifiedName().toString());
        for (const auto &ns : reader.namespaceDeclarations()) writer.writeNamespace(ns.namespaceUri().toString(), ns.prefix().toString());
        for (const auto &attr : attrs) if (attr.qualifiedName() != QLatin1String("style")) writer.writeAttribute(attr);
        writer.writeAttribute(QStringLiteral("style"), style + attrs.value("style").toString());
        if (resolved.size() > 512LL*1024*1024) throw std::runtime_error("Resolved SVG styles exceed the document size limit.");
    }
    return reader.hasError() ? data : resolved;
}
}

bool SvgIo::read(Document &doc, const QByteArray &data, QString *error) {
    const QByteArray styledData = inlineClassStyles(data);
    QXmlStreamReader r(styledData);
    ReadCtx ctx{doc, {}, 0, {}, {}, {}, false};
    QRectF viewBox;
    qreal width = 0, height = 0;
    bool sawRoot = false;
    bool nativeDocument = false;
    bool rootLinear = false;
    bool sawParagraphStyleResources = false, sawCharacterStyleResources = false;
    QSet<QString> generatedPaints;
    doc.illustratorData = {};
    doc.paragraphStyleResources = {}; doc.characterStyleResources = {};
    doc.namespaces.clear(); doc.rootAttrs.clear(); doc.defsXml.clear(); doc.gradients.clear(); doc.clips.clear(); doc.patterns.clear(); doc.symbols.clear(); doc.foreignIds.clear(); doc.metadataXml.clear(); doc.preservedTopLevel.clear();
    {
        // Every id in the file is reserved before any node gets a generated one.
        QXmlStreamReader scan(data);
        QList<QPair<QString,QString>> parents;
        bool sawFontPrograms=false;
        while (!scan.atEnd()) {
            ReadBudget::checkpoint();
            scan.readNext();
            if (scan.isEndElement()) { if (!parents.isEmpty()) parents.removeLast(); continue; }
            if (scan.tokenType() != QXmlStreamReader::StartElement) continue;
            if (scan.namespaceUri()==kOmaNs && scan.name()==QLatin1String("font-programs")
                && parents.size()==2 && parents[0]==qMakePair(kSvgNs,QStringLiteral("svg"))
                && parents[1]==qMakePair(kSvgNs,QStringLiteral("metadata"))) {
                if (sawFontPrograms || scan.attributes().value("v")!=QLatin1String("1")) {
                    if(error)*error=QStringLiteral("Invalid or repeated shared font programs.");return false;
                }
                sawFontPrograms=true;nativeDocument=true;
                const auto fonts=EmbeddedFont::decodePrograms(scan.readElementText(),error);
                if (!fonts || scan.hasError())return false;
                ctx.fontPrograms=*fonts;
                continue;
            }
            parents.append({scan.namespaceUri().toString(),scan.name().toString()});
            nativeDocument |= scan.namespaceUri() == kOmaNs;
            for (const auto &attribute : scan.attributes()) nativeDocument |= attribute.namespaceUri() == kOmaNs;
            const QString id = scan.attributes().value(QStringLiteral("id")).toString();
            if (!id.isEmpty()) {
                if (doc.foreignIds.contains(id)) ctx.repeatedIds.insert(id);
                doc.foreignIds.insert(id);
            }
            if(!id.isEmpty() && scan.attributes().value(kOmaNs,QStringLiteral("character-scale-paint"))==QLatin1String("true"))
                generatedPaints.insert(id);
        }
    }
    ImportTiming::mark("svg: ids scanned");
    if (!nativeDocument) ctx.inherited.insert(QStringLiteral("color-interpolation"), QStringLiteral("sRGB"));
    std::unique_ptr<Node> implicitLayer;
    while (!r.atEnd()) {
        ReadBudget::checkpoint();
        r.readNext();
        if (r.tokenType() != QXmlStreamReader::StartElement) continue;
        // A prefix declared on an inner element is kept on the root when saved,
        // so prefixed attributes and elements stay well-formed.
        for (const QXmlStreamNamespaceDeclaration &d : r.namespaceDeclarations())
            if (!d.prefix().isEmpty() && !doc.namespaces.contains(d.prefix().toString())) doc.namespaces.insert(d.prefix().toString(), d.namespaceUri().toString());
        if (!sawRoot) {
            if (!svgElement(r,"svg")) { if (error) *error = QStringLiteral("Not an SVG document (root element is <%1>).").arg(r.qualifiedName()); return false; }
            sawRoot = true;
            rootLinear = declarations(r.attributes()).value(QStringLiteral("color-interpolation"),
                r.attributes().value(QStringLiteral("color-interpolation")).toString()) == QLatin1String("linearRGB");
            inheritAttributes(ctx, r.attributes());
            for (const QXmlStreamNamespaceDeclaration &d : r.namespaceDeclarations()) doc.namespaces.insert(d.prefix().toString(), d.namespaceUri().toString());
            for (const QXmlStreamAttribute &a : r.attributes()) {
                const QString q = a.qualifiedName().toString();
                const QString v = a.value().toString();
                if (q == QLatin1String("width")) width = num(v);
                else if (q == QLatin1String("height")) height = num(v);
                else if (q == QLatin1String("viewBox")) {
                    const QStringList p = v.split(SvgIo::numberSeparators(), Qt::SkipEmptyParts);
                    if (p.size() == 4) viewBox = QRectF(p[0].toDouble(), p[1].toDouble(), p[2].toDouble(), p[3].toDouble());
                }
                else {
                    const QString key=storedAttribute(a,doc);
                    if (a.namespaceUri()==kOmaNs && a.name()==QLatin1String("ai-page-origin")) {
                        const auto fields=fieldsOf(v,false);
                        bool xOk=false,yOk=false;
                        const double x=fields.value(0).toDouble(&xOk),y=fields.value(1).toDouble(&yOk);
                        if (fields.size()!=2 || !xOk || !yOk || !std::isfinite(x) || !std::isfinite(y) || std::abs(x)>1e7 || std::abs(y)>1e7) {
                            if (error) *error=QStringLiteral("Invalid Illustrator page origin.");
                            return false;
                        }
                        doc.rootAttrs.insert(key,QStringLiteral("%1 %2").arg(QString::number(x,'g',17),QString::number(y,'g',17)));
                    } else if (a.namespaceUri()==kOmaNs && a.name()==QLatin1String("ai-large-canvas-scale")) {
                        bool ok=false;const double scale=v.trimmed().toDouble(&ok);
                        if(!ok || (scale!=1 && scale!=10)) {
                            if(error)*error=QStringLiteral("Unsupported Illustrator large canvas scale.");
                            return false;
                        }
                        // The SVG tree and artboards already use physical
                        // points. This records how to write native coordinates.
                        doc.rootAttrs.insert(key,QString::number(scale,'g',17));
                    } else doc.rootAttrs.insert(key,v);
                }
            }
            ctx.viewport=viewBox.isValid()?viewBox.size():QSizeF(width>0?width:300,height>0?height:150);
            continue;
        }
        if (svgElement(r,"defs")) {
            try { readRootDefinitions(r, ctx); }
            catch (const TensorMeshError &problem) { if (error) *error=QString::fromUtf8(problem.what()); return false; }
            continue;
        }
        if (svgElement(r,"metadata")) {
            // Our artboards live here; everything else is kept as-is.
            while (!r.atEnd()) {
        ReadBudget::checkpoint();
                r.readNext();
                if (r.tokenType() == QXmlStreamReader::EndElement) break;
                if (r.tokenType() != QXmlStreamReader::StartElement) continue;
                if (r.namespaceUri()==kOmaNs && r.name()==QLatin1String("font-programs")) {
                    r.skipCurrentElement();continue; // validated and loaded before reading any text
                }
                if (r.namespaceUri() == kOmaNs && r.name() == QLatin1String("document")) {
                    nativeDocument = true;
                    {
                        const QXmlStreamAttributes da = r.attributes();
                        const QString unit = da.value(QStringLiteral("units")).toString();
                        if (QStringList{"px", "pt", "pc", "mm", "cm", "in", "custom"}.contains(unit)) doc.units.unit = unit;
                        bool unitsOk = false;
                        const int decimals = da.value(QStringLiteral("unit-decimals")).toInt(&unitsOk);
                        if (unitsOk && decimals >= 0 && decimals <= 6) doc.units.decimals = decimals;
                        const qreal customScale = da.value(QStringLiteral("unit-scale")).toDouble(&unitsOk);
                        if (unitsOk && std::isfinite(customScale) && customScale >= .000001 && customScale <= 1000000) doc.units.customScale = customScale;
                        const QString customName = da.value(QStringLiteral("unit-name")).toString();
                        if (QRegularExpression(QStringLiteral("^[A-Za-z]{1,8}$")).match(customName).hasMatch()
                            && !QStringList{"px", "pt", "pc", "mm", "cm", "in", "custom"}.contains(customName.toLower())) doc.units.customName = customName;
                        doc.units.originArtboard = da.value(QStringLiteral("origin-artboard")).toString();
                        const qreal ox = da.value(QStringLiteral("origin-x")).toDouble(&unitsOk);
                        if (unitsOk && std::isfinite(ox) && std::abs(ox) <= 1e12) doc.units.origin.setX(ox);
                        const qreal oy = da.value(QStringLiteral("origin-y")).toDouble(&unitsOk);
                        if (unitsOk && std::isfinite(oy) && std::abs(oy) <= 1e12) doc.units.origin.setY(oy);
                        doc.guidesLocked = da.value(QStringLiteral("guides-locked")) == QLatin1String("true");
                        if (da.hasAttribute(QStringLiteral("color-profile"))) doc.colorProfile = da.value(QStringLiteral("color-profile")).toString();
                        if (da.hasAttribute(QStringLiteral("ocio-config"))) doc.colorConfig = da.value(QStringLiteral("ocio-config")).toString();
                        doc.colorConfigHash = da.value(QStringLiteral("ocio-hash")).toString();
                        doc.guidesVisible = da.value(QStringLiteral("guides-hidden")) != QLatin1String("true");
                    }
                    while (!r.atEnd()) {
        ReadBudget::checkpoint();
                        r.readNext();
                        if (r.tokenType() == QXmlStreamReader::EndElement) break;
                        if (r.tokenType() != QXmlStreamReader::StartElement) continue;
                        if (r.namespaceUri() == kOmaNs && r.name() == QLatin1String("paragraph-style-resources")) {
                            if (sawParagraphStyleResources) {
                                if (error) *error=QStringLiteral("Duplicate paragraph style resource table.");
                                return false;
                            }
                            sawParagraphStyleResources=true;
                            const QString json=r.readElementText();
                            if (r.hasError() || json.size()>16*1024*1024) {
                                if (error) *error=QStringLiteral("Invalid or oversized paragraph style resource table.");
                                return false;
                            }
                            const auto payload=QJsonDocument::fromJson(json.toUtf8());
                            if (!payload.isObject()) {
                                if (error) *error=QStringLiteral("Invalid paragraph style resource JSON.");
                                return false;
                            }
                            const auto table=ParagraphStyles::fromJson(payload.object(), error);
                            if (!table) return false;
                            doc.paragraphStyleResources=*table;
                            continue; // readElementText already consumed the closing tag.
                        } else if (r.namespaceUri() == kOmaNs && r.name() == QLatin1String("character-style-resources")) {
                            if (sawCharacterStyleResources) { if (error) *error=QStringLiteral("Duplicate character style resource table."); return false; }
                            sawCharacterStyleResources=true;
                            const QString json=r.readElementText();
                            if (r.hasError() || json.size()>16*1024*1024) { if (error) *error=QStringLiteral("Invalid or oversized character style resource table."); return false; }
                            const auto payload=QJsonDocument::fromJson(json.toUtf8());
                            if (!payload.isObject()) { if (error) *error=QStringLiteral("Invalid character style resource JSON."); return false; }
                            const auto table=CharacterStyles::fromJson(payload.object(), error);
                            if (!table) return false;
                            doc.characterStyleResources=*table; continue;
                        } else if (r.namespaceUri() == kOmaNs && r.name() == QLatin1String("variables")) {
                            doc.variablesCsv = r.readElementText(QXmlStreamReader::SkipChildElements);
                            continue;
                        } else if (r.namespaceUri() == kOmaNs && r.name() == QLatin1String("export-asset")) {
                            const QXmlStreamAttributes a = r.attributes();
                            ExportAsset ea;
                            ea.id = a.value(QStringLiteral("id")).toString();
                            ea.nodeId = a.value(QStringLiteral("node")).toString();
                            ea.name = a.value(QStringLiteral("name")).toString();
                            if (!ea.id.isEmpty() && !ea.nodeId.isEmpty()) doc.exportAssets << ea;
                            r.skipCurrentElement();
                            continue;
                        } else if (r.name() == QLatin1String("artboard")) {
                            const QXmlStreamAttributes a = r.attributes();
                            Artboard ab;
                            ab.id = a.value(QStringLiteral("id")).toString();
                            ab.name = a.value(QStringLiteral("name")).toString();
                            ab.rect = QRectF(a.value(QStringLiteral("x")).toDouble(), a.value(QStringLiteral("y")).toDouble(), a.value(QStringLiteral("width")).toDouble(), a.value(QStringLiteral("height")).toDouble());
                            const QString bg = a.value(QStringLiteral("background")).toString();
                            ab.transparent = bg == QLatin1String("none");
                            if (!ab.transparent && !bg.isEmpty()) ab.background = QColor(bg);
                            if (ab.transparent) {
                                const QColor remembered(a.value(QStringLiteral("background-color")).toString());
                                if (remembered.isValid()) ab.background = remembered;
                            }
                            if (a.hasAttribute(QStringLiteral("bleed"))) ab.bleed = std::max<qreal>(0, a.value(QStringLiteral("bleed")).toDouble());
                            if (a.hasAttribute(QStringLiteral("margin"))) ab.margin = std::max<qreal>(0, a.value(QStringLiteral("margin")).toDouble());
                            if (a.hasAttribute(QStringLiteral("ruler-origin-x")) || a.hasAttribute(QStringLiteral("ruler-origin-y"))) {
                                bool xOk=false, yOk=false;
                                const double x=a.value(QStringLiteral("ruler-origin-x")).toDouble(&xOk);
                                const double y=a.value(QStringLiteral("ruler-origin-y")).toDouble(&yOk);
                                if (!xOk || !yOk || !std::isfinite(x) || !std::isfinite(y) || std::abs(x)>1e7 || std::abs(y)>1e7) {
                                    if (error) *error=QStringLiteral("Invalid artboard ruler origin.");
                                    return false;
                                }
                                ab.rulerOrigin={x,y};
                            }
                            if (r.namespaceUri()==kOmaNs && a.hasAttribute(QStringLiteral("ruler-par"))) {
                                bool ok=false;
                                const double par=a.value(QStringLiteral("ruler-par")).toDouble(&ok);
                                if (!ok || !std::isfinite(par) || par<.1 || par>10) {
                                    if (error) *error=QStringLiteral("Invalid artboard ruler pixel aspect ratio.");
                                    return false;
                                }
                                ab.rulerPAR=par;
                            }
                            if (r.namespaceUri()==kOmaNs && a.hasAttribute(QStringLiteral("display-mark"))) {
                                const QString text=a.value(QStringLiteral("display-mark")).toString();
                                bool ok=false;
                                const qulonglong mark=text.toULongLong(&ok,10);
                                if (!ok || mark>2147483647ULL || !QRegularExpression(QStringLiteral("\\A[0-9]+\\z")).match(text).hasMatch()) {
                                    if (error) *error=QStringLiteral("Invalid artboard display marks.");
                                    return false;
                                }
                                ab.displayMark=quint32(mark);
                            }
                            ctx.artboards.append(ab);
                        } else if (r.name() == QLatin1String("text-style")) {
                            const QXmlStreamAttributes a = r.attributes();
                            TextStyle st;
                            st.name = a.value(QStringLiteral("name")).toString();
                            TextData &t = st.props;
                            auto v = [&](const char *k) { return a.value(QLatin1String(k)).toString(); };
                            if (a.hasAttribute(QStringLiteral("family"))) t.family = v("family");
                            if (a.hasAttribute(QStringLiteral("size"))) t.size = v("size").toDouble();
                            if (a.hasAttribute(QStringLiteral("weight"))) t.weight = v("weight").toInt();
                            t.italic = v("italic") == QLatin1String("true");
                            t.lineHeight = v("leading").toDouble();
                            t.letterSpacing = v("tracking").toDouble();
                            t.wordSpacing = v("word-spacing").toDouble();
                            t.baselineShift = v("baseline-shift").toDouble();
                            if (a.hasAttribute(QStringLiteral("scale"))) { const QStringList sc = v("scale").split(QLatin1Char(' ')); if (sc.size() == 2) { t.scaleX = sc[0].toDouble(); t.scaleY = sc[1].toDouble(); } }
                            if (r.namespaceUri()==kOmaNs && a.hasAttribute(QStringLiteral("character-scale"))) {
                                const auto pair=v("character-scale").split(QLatin1Char(' '),Qt::SkipEmptyParts);
                                bool xOk=false,yOk=false;const double x=pair.value(0).toDouble(&xOk),y=pair.value(1).toDouble(&yOk);
                                if(pair.size()!=2 || !xOk || !yOk || !TextData::validCharacterScale(x) || !TextData::validCharacterScale(y)) {
                                    r.raiseError(QStringLiteral("Invalid character scale in text style"));
                                } else {t.characterScaleX=x;t.characterScaleY=y;}
                            }
                            if (a.hasAttribute(QStringLiteral("align"))) t.align = v("align");
                            t.anchor = t.align == QLatin1String("center") ? QStringLiteral("middle") : t.align == QLatin1String("right") ? QStringLiteral("end") : QStringLiteral("start");
                            t.decoration = v("decoration");
                            t.transformCase = v("case");
                            t.language = v("lang");
                            { const auto m = parseTagSettings(v("features")); for (auto it = m.cbegin(); it != m.cend(); ++it) t.features.insert(it.key(), int(it.value())); }
                            { const auto m = parseTagSettings(v("axes")); for (auto it = m.cbegin(); it != m.cend(); ++it) t.axes.insert(it.key(), it.value()); }
                            if (r.namespaceUri() == kOmaNs) {
                                if (a.hasAttribute(QStringLiteral("auto-leading"))) {
                                    if (v("auto-leading") == "true") t.autoLeading = true;
                                    else if (v("auto-leading") == "false") t.autoLeading = false;
                                    else r.raiseError(QStringLiteral("Invalid automatic leading mode in text preset"));
                                }
                                QVariantMap paragraph;
                                for (const auto &field : {QPair<const char *, const char *>{"auto-leading-percent", "autoLeadingPercent"}, {"leading-type", "leadingType"},
                                        {"indent-left", "indentLeft"}, {"indent-right", "indentRight"}, {"indent-first", "indentFirst"}, {"space-before", "spaceBefore"}, {"space-after", "spaceAfter"}}) {
                                    if (!a.hasAttribute(QLatin1String(field.first))) continue;
                                    bool ok = false; const auto number = v(field.first).toDouble(&ok);
                                    if (!ok || !std::isfinite(number)) { r.raiseError(QStringLiteral("Invalid paragraph number in text preset")); break; }
                                    paragraph[QLatin1String(field.second)] = number;
                                }
                                const auto layout = TextParagraphOverride::fromMap(paragraph);
                                if (!layout) r.raiseError(QStringLiteral("Invalid paragraph values in text preset"));
                                else {
                                    if (layout->autoLeadingPercent) t.autoLeadingPercent = *layout->autoLeadingPercent;
                                    if (layout->leadingType) t.leadingType = *layout->leadingType;
                                    if (layout->indentLeft) t.indentLeft = *layout->indentLeft; if (layout->indentRight) t.indentRight = *layout->indentRight; if (layout->indentFirst) t.indentFirst = *layout->indentFirst;
                                    if (layout->spaceBefore) t.spaceBefore = *layout->spaceBefore; if (layout->spaceAfter) t.spaceAfter = *layout->spaceAfter;
                                }
                                if (t.autoLeading && (!std::isfinite(t.lineHeight) || t.lineHeight < 0 || t.lineHeight > 100000 || (!*t.autoLeading && t.lineHeight <= 0)))
                                    r.raiseError(QStringLiteral("Invalid retained leading in text preset"));
                            }
                            if (!st.name.isEmpty() && doc.textStyleIndex(st.name) < 0) doc.textStyles.append(st);
                        } else if (r.name() == QLatin1String("brush-preset")) {
                            BrushPreset preset;
                            preset.name = r.attributes().value(QStringLiteral("name")).toString().trimmed();
                            preset.brush = BrushSpec::fromString(r.attributes().value(QStringLiteral("brush")).toString());
                            if (!preset.name.isEmpty() && preset.brush.isValid() && doc.brushPresetIndex(preset.name) < 0) doc.brushPresets << preset;
                        } else if (r.name() == QLatin1String("graphic-style")) {
                            const QXmlStreamAttributes a = r.attributes();
                            GraphicStyle gs;
                            gs.name = a.value(QStringLiteral("name")).toString();
                            NodeProps tmp;
                            tmp.style.fill = Paint::none();
                            tmp.style.stroke.paint = Paint::none();
                            QMap<QString, QString> leftover;
                            for (const QXmlStreamAttribute &at : a) {
                                const QString q = at.name().toString(), v = at.value().toString();
                                if (q == QLatin1String("name")) continue;
                                if (q == QLatin1String("style")) { for (const QString &decl : v.split(QLatin1Char(';'), Qt::SkipEmptyParts)) { const int c = decl.indexOf(QLatin1Char(':')); if (c > 0) applyStyleProp(tmp, decl.left(c).trimmed(), decl.mid(c + 1).trimmed(), leftover); } }
                                else applyStyleProp(tmp, q, v, leftover);
                            }
                            parseAppearanceXml(rawInner(r), tmp.style);
                            gs.style = tmp.style;
                            if (!gs.name.isEmpty() && doc.graphicStyleIndex(gs.name) < 0) doc.graphicStyles.append(gs);
                            continue;   // rawInner consumed the element
                        } else if (r.name() == QLatin1String("slice")) {
                            const QXmlStreamAttributes a = r.attributes();
                            Slice sl;
                            sl.id = a.value(QStringLiteral("id")).toString();
                            sl.name = a.value(QStringLiteral("name")).toString();
                            sl.rect = QRectF(a.value(QStringLiteral("x")).toDouble(), a.value(QStringLiteral("y")).toDouble(), a.value(QStringLiteral("width")).toDouble(), a.value(QStringLiteral("height")).toDouble());
                            if (!sl.id.isEmpty() && doc.sliceIndex(sl.id) < 0 && !sl.rect.isEmpty()) doc.slices << sl;
                        } else if (r.name() == QLatin1String("global-color")) {
                            GlobalColor g;
                            g.name = r.attributes().value(QStringLiteral("name")).toString();
                            g.color = QColor(r.attributes().value(QStringLiteral("color")).toString());
                            g.spot = r.attributes().value(QStringLiteral("spot")) == QLatin1String("1");
                            if (!g.name.isEmpty() && g.color.isValid() && doc.globalColorIndex(g.name) < 0) doc.globalColors << g;
                        } else if (r.name() == QLatin1String("swatch")) {
                            const QColor c(r.attributes().value(QStringLiteral("color")).toString());
                            if (c.isValid() && !doc.swatches.contains(c)) doc.swatches << c;
                        } else if (r.name() == QLatin1String("selection")) {
                            Document::SavedSelection ss;
                            ss.name = r.attributes().value(QStringLiteral("name")).toString();
                            ss.ids = r.attributes().value(QStringLiteral("ids")).toString().split(QLatin1Char(' '), Qt::SkipEmptyParts);
                            if (!ss.name.isEmpty() && doc.savedSelectionIndex(ss.name) < 0) doc.savedSelections << ss;
                        } else if (r.name() == QLatin1String("grid")) {
                            const QXmlStreamAttributes a = r.attributes();
                            Grid g;
                            g.id = a.value(QStringLiteral("id")).toString();
                            g.name = a.value(QStringLiteral("name")).toString();
                            const QString kind = a.value(QStringLiteral("kind")).toString();
                            g.kind = kind == QLatin1String("iso") || kind == QLatin1String("polar") || kind == QLatin1String("perspective1") || kind == QLatin1String("perspective2") ? kind : QStringLiteral("rect");
                            if (g.isPerspective()) {
                                auto &p=g.perspective; p.twoPoint=kind==QLatin1String("perspective2");
                                p.origin={a.value(QStringLiteral("px")).toDouble(),a.value(QStringLiteral("py")).toDouble()};
                                p.horizon=a.value(QStringLiteral("horizon")).toDouble(); p.left=a.value(QStringLiteral("left-vp")).toDouble(); p.right=a.value(QStringLiteral("right-vp")).toDouble();
                                p.plane=a.value(QStringLiteral("plane")).toInt(); p.drawing=a.value(QStringLiteral("draw-plane"))!=QLatin1String("false");
                                if (!p.valid()) { p=PerspectiveGrid(); p.twoPoint=kind==QLatin1String("perspective2"); }
                            }
                            if (a.hasAttribute(QStringLiteral("size"))) g.size = std::max<qreal>(1, a.value(QStringLiteral("size")).toDouble());
                            if (a.hasAttribute(QStringLiteral("angle"))) g.angle = std::clamp<qreal>(a.value(QStringLiteral("angle")).toDouble(), 5, 85);
                            if (a.hasAttribute(QStringLiteral("divisions"))) g.divisions = std::clamp(a.value(QStringLiteral("divisions")).toInt(), 2, 90);
                            if (a.hasAttribute(QStringLiteral("ox")) && a.hasAttribute(QStringLiteral("oy"))) { g.hasOrigin = true; g.origin = QPointF(a.value(QStringLiteral("ox")).toDouble(), a.value(QStringLiteral("oy")).toDouble()); }
                            if (a.hasAttribute(QStringLiteral("color"))) { const QColor c(a.value(QStringLiteral("color")).toString()); if (c.isValid()) g.color = c; }
                            if (g.id.isEmpty() || doc.gridIndex(g.id) >= 0) g.id = doc.nextGridId();
                            if (g.name.isEmpty()) g.name = QStringLiteral("Grid %1").arg(doc.grids.size() + 1);
                            doc.grids.append(g);
                            if (a.value(QStringLiteral("active")) == QLatin1String("true")) doc.activeGrid = g.id;
                        } else if (r.name() == QLatin1String("guide")) {
                            const QXmlStreamAttributes a = r.attributes();
                            Guide g;
                            g.id = a.value(QStringLiteral("id")).toString();
                            g.horizontal = a.value(QStringLiteral("axis")) == QLatin1String("h");
                            g.pos = a.value(QStringLiteral("pos")).toDouble();
                            if (a.hasAttribute(QStringLiteral("color"))) { const QColor c(a.value(QStringLiteral("color")).toString()); if (c.isValid()) g.color = c; }
                            g.locked = a.value(QStringLiteral("locked")) == QLatin1String("true");
                            if (g.id.isEmpty() || doc.guideIndex(g.id) >= 0) g.id = doc.nextGuideId();
                            doc.guides.append(g);
                        }
                        r.skipCurrentElement();
                    }
                } else if (r.namespaceUri() == kOmaNs && r.name() == QLatin1String("illustrator")) {
                    const QString encoded = r.readElementText();
                    if (encoded.size() > 256*1024*1024) { if (error) *error = QStringLiteral("Illustrator recovery data is too large."); return false; }
                    const auto bytes = QByteArray::fromBase64(encoded.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
                    const auto payload = QJsonDocument::fromJson(bytes);
                    if (!payload.isObject() || payload.object().value(QStringLiteral("schema")).toInt() != 1) { if (error) *error = QStringLiteral("Invalid or unsupported Illustrator recovery data."); return false; }
                    doc.illustratorData = payload.object();
                } else doc.metadataXml += rawElement(r);
            }
            continue;
        }
        if (svgElement(r,"title")) { doc.rootAttrs.insert(QStringLiteral("__title"), r.readElementText(QXmlStreamReader::IncludeChildElements)); continue; }
        if (isGradientElement(r)) { appendColourDefinition(ctx.inlineGradients, r, ctx.inherited.value("color-interpolation")); continue; }
        const QString local = r.name().toString();
        const bool structural = local == QLatin1String("style") || local == QLatin1String("script") || local == QLatin1String("namedview") || local == QLatin1String("linearGradient") || local == QLatin1String("radialGradient") || local == QLatin1String("pattern") || local == QLatin1String("clipPath") || local == QLatin1String("mask") || local == QLatin1String("symbol") || local == QLatin1String("marker") || local == QLatin1String("filter") || local == QLatin1String("desc");
        if (structural || (r.namespaceUri() != kSvgNs && !r.namespaceUri().isEmpty())) { doc.preservedTopLevel.append(rawElement(r)); continue; }
        auto n = readElement(r, ctx, true);
        if (!n) continue;
        if (n->type == NodeType::Layer) {
            if (implicitLayer) { doc.root()->appendChild(std::move(implicitLayer)); }
            doc.root()->appendChild(std::move(n));
        } else {
            if (!implicitLayer) { implicitLayer = std::make_unique<Node>(NodeType::Layer); implicitLayer->name = QStringLiteral("Layer 1"); }
            implicitLayer->appendChild(std::move(n));
            ++ctx.wrappedShapes;
        }
    }
    ImportTiming::mark("svg: main read");
    if (r.hasError()) { if (error) *error = r.errorString(); return false; }
    if (!sawRoot) { if (error) *error = QStringLiteral("No <svg> element found."); return false; }
    if (implicitLayer) doc.root()->appendChild(std::move(implicitLayer));
    if (doc.root()->childCount() == 0) { auto l = std::make_unique<Node>(NodeType::Layer); l->name = QStringLiteral("Layer 1"); doc.root()->appendChild(std::move(l)); }
    // Layers nest inside layers (sublayers) only: one marked as a layer
    // inside an ordinary group is a group. Imported PDF/AI pages wrap their
    // layers in a page group (omavector:pdf-page); those stay layers.
    {
        std::vector<Node *> all; doc.root()->collect(all);
        // A page's own clipping group (the page box, with nothing else on it)
        // sits between the wrapper and the layers in some writers' pages.
        auto pageWrapped = [&](const Node *n) {
            bool page = false;
            for (const Node *p = n->parent; p && p != doc.root() && p->type != NodeType::Layer; p = p->parent) {
                if (p->type != NodeType::Group) return false;
                if (p->extraAttrs.contains(QStringLiteral("omavector:pdf-page"))) { page = true; continue; }
                const bool clipped = !p->clipRef.isEmpty() || p->extraAttrs.contains(QStringLiteral("clip-path"));   // typed after this pass
                if (!clipped || !p->name.isEmpty() || !p->transform.isIdentity() || p->style.opacity < 1 || !p->style.blend.isEmpty() || !p->maskRef.isEmpty() || p->extraAttrs.contains(QStringLiteral("mask"))) return false;
            }
            return page;
        };
        for (Node *n : all) if (n->type == NodeType::Layer && n->parent != doc.root() && n->parent->type != NodeType::Layer && !pageWrapped(n)) n->type = NodeType::Group;
    }
    // A single Illustrator page from the native AI/EPS reader (its page group
    // carries a page marker and optionally the native isolated RGB context,
    // inside the importer's artboard
    // wrapper) made only of layers: those are the document's layers, each
    // taking the wrappers' transforms, rather than sublayers of a layer named
    // after the file. The page marker moves to the root.
    if (doc.root()->childCount() == 1) {
        auto plain = [](const Node *n) {
            return (n->type == NodeType::Layer || n->type == NodeType::Group) && n->visible && !n->locked && n->style.opacity >= 1 && n->style.blend.isEmpty()
                && n->clipRef.isEmpty() && n->maskRef.isEmpty() && !n->extraAttrs.contains(QStringLiteral("clip-path")) && !n->extraAttrs.contains(QStringLiteral("mask"))
                && std::all_of(n->extraAttrs.keyBegin(), n->extraAttrs.keyEnd(), [](const QString &k) { return k == QLatin1String("inkscape:label") || k == QLatin1String("data-name") || k == QLatin1String("omavector:pdf-page") || k == QLatin1String("omavector:pdf-group"); })
                && (!n->extraAttrs.contains(QStringLiteral("omavector:pdf-group")) ||
                    (n->extraAttrs.value(QStringLiteral("omavector:pdf-page")) == QLatin1String("1") &&
                     n->extraAttrs.value(QStringLiteral("omavector:pdf-group")) == PdfBlend::group(QStringLiteral("rgb"),true,false)))
                && (!n->extraAttrs.contains(QStringLiteral("omavector:pdf-page")) || n->extraAttrs.value(QStringLiteral("omavector:pdf-page")) == QLatin1String("1"));
        };
        Node *page = nullptr; bool marked = false; QTransform wrappers; QString pageGroup;
        for (Node *n = doc.root()->child(0); n && plain(n) && n->childCount() > 0; n = n->child(0)) {
            const QString group=n->extraAttrs.value(QStringLiteral("omavector:pdf-group"));
            if (!group.isEmpty()) {
                // Moving one whole-page context to the root preserves the
                // layer hierarchy. Nested/different contexts must stay put.
                if (!pageGroup.isEmpty() || doc.root()->extraAttrs.contains(QStringLiteral("omavector:pdf-group")) || doc.root()->extraAttrs.contains(QStringLiteral("omavector:pdf-context"))) break;
                pageGroup=group;
            }
            marked = marked || n->extraAttrs.contains(QStringLiteral("omavector:pdf-page"));
            wrappers = wrappers * n->transform;
            if (std::all_of(n->children.cbegin(), n->children.cend(), [](const auto &c) { return c->type == NodeType::Layer; })) { if (marked) page = n; break; }
            if (n->childCount() != 1) break;
        }
        if (page) {
            auto taken = doc.root()->takeChild(0);
            while (page->childCount()) {
                auto layer = page->takeChild(0);
                layer->transform = layer->transform * wrappers;
                // Promoting the page selects the root's SVG colour renderer,
                // but its native layers still use PDF backdrop semantics.
                // In particular, clipping must not isolate blended children.
                if (!pageGroup.isEmpty() && !layer->extraAttrs.contains(QStringLiteral("omavector:pdf-group"))
                    && !layer->extraAttrs.contains(QStringLiteral("omavector:pdf-context")))
                    layer->extraAttrs.insert(QStringLiteral("omavector:pdf-context"),PdfBlend::group(QString(),false,false));
                doc.root()->appendChild(std::move(layer));
            }
            doc.root()->extraAttrs.insert(QStringLiteral("omavector:pdf-page"), QStringLiteral("1"));
            if (!pageGroup.isEmpty()) {
                doc.root()->extraAttrs.insert(QStringLiteral("omavector:pdf-group"),pageGroup);
                // Root rendering selects the encoded-colour compositor from
                // this marker, not from a child group.
                doc.rootAttrs.insert(QStringLiteral("omavector:svg-compositing"),QStringLiteral("sRGB"));
                doc.rootAttrs.insert(QStringLiteral("color-interpolation"),QStringLiteral("sRGB"));
            }
        }
    }
    // Every def is pulled out first, then references resolve across the
    // tree AND the defs' content (a symbol may use a gradient, a pattern a
    // symbol, and so on).
    // Definitions found inside groups join them; reading one can uncover more.
    FoldedPatterns foldedPatterns;
    for (int pass = 0; pass < 4; ++pass) {
        doc.defsXml += ctx.inlineDefs;
        ctx.inlineDefs.clear();
        extractClipDefs(doc, ctx);
        foldedPatterns.insert(extractPatterns(doc, ctx));
        extractSymbols(doc, ctx);
        promoteUseTargets(doc, ctx);
        if (ctx.inlineDefs.isEmpty()) break;
    }
    resolveClipRefs(doc);
    restorePaintedClipProjections(doc,ctx);
    // Read container definitions first so their inline gradients join the same
    // table and href inheritance can cross between inline and <defs> resources.
    doc.defsXml += ctx.inlineGradients;
    doc.gradients.insert(ctx.readMeshes);
    try { extractGradients(doc); }
    catch(const TensorMeshError &problem) { if(error)*error=QString::fromUtf8(problem.what());return false; }
    stripFallbackFilters(doc);
    resolveGradientPaints(doc);
    resolveClipRefs(doc);
    resolvePatternPaints(doc, foldedPatterns);
    resolveUseRefs(doc);
    resolveTextPaths(doc);
    resolveGaussianFilters(doc);
    ImportTiming::mark("svg: references resolved");
    if (!ctx.paragraphStyleError.isEmpty()) { if (error) *error=ctx.paragraphStyleError; return false; }
    if (!ctx.fontError.isEmpty()) { if (error) *error=ctx.fontError; return false; }
    // Metadata may follow artwork, and bindings can live in any definition.
    // Resolve only after the entire graph is available; bindDocument validates
    // every story before it changes any derived formatting.
    if (!ParagraphStyles::bindDocument(doc, error)) return false;
    // Public fallback paints disappear with a successfully restored story.
    // Keep every referenced definition, including references in retained
    // foreign markup, so an invalid private story still displays its paths.
    if(!generatedPaints.isEmpty()) {
        QSet<QString> used;
        QString raw=doc.defsXml+doc.metadataXml+doc.preservedTopLevel.join(QLatin1Char('\n'));
        const auto attrs=[&](const QMap<QString,QString> &values) { for(const auto &value:values) raw+=QLatin1Char('\n')+value; };
        const auto paint=[&](const Paint &p) { used.insert(p.ref); if(p.kind==Paint::Reference) used.insert(refId(p.ref)); };
        attrs(doc.rootAttrs);
        for(Node *node:allModelNodes(doc)) {
            for(const Paint *p:allPaints(node)) paint(*p);
            for(const auto &part:node->overrides) { if(part.fill)paint(*part.fill); if(part.stroke)paint(*part.stroke); }
            raw+=node->innerXml;attrs(node->extraAttrs);
        }
        for(const auto &style:doc.graphicStyles) {
            paint(style.style.fill);paint(style.style.stroke.paint);
            for(const auto &row:style.style.extras)paint(row.activePaint());
        }
        for(const auto &definition:doc.patterns)attrs(definition.extraAttrs);
        for(const auto &definition:doc.clips)attrs(definition.extraAttrs);
        for(const auto &definition:doc.symbols)attrs(definition.extraAttrs);
        for(const QString &id:std::as_const(generatedPaints)) if(!used.contains(id) && !raw.contains(id)) {
            doc.gradients.remove(id);doc.patterns.remove(id);doc.foreignIds.remove(id);
        }
    }
    for (Node *node : allModelNodes(doc))
        if (node->type == NodeType::Text && node->text.kind == TextData::Area)
            node->extraAttrs.insert(QStringLiteral("__threadsig"), textThreadSignature(node));
    // Node and def ids are tracked by their owners; the rest stay reserved.
    { std::vector<Node *> all = allModelNodes(doc); for (Node *n : all) doc.foreignIds.remove(n->id); }
    for (auto it = doc.gradients.cbegin(); it != doc.gradients.cend(); ++it) doc.foreignIds.remove(it.key());
    for (auto it = doc.clips.cbegin(); it != doc.clips.cend(); ++it) doc.foreignIds.remove(it.key());
    for (auto it = doc.patterns.cbegin(); it != doc.patterns.cend(); ++it) doc.foreignIds.remove(it.key());
    for (auto it = foldedPatterns.cbegin(); it != foldedPatterns.cend(); ++it) doc.foreignIds.remove(it.key());
    for (auto it = doc.symbols.cbegin(); it != doc.symbols.cend(); ++it) doc.foreignIds.remove(it.key());

    doc.artboards = ctx.artboards;
    if (doc.artboards.isEmpty()) {
        Artboard ab;
        ab.id = QStringLiteral("artboard1");
        ab.name = QStringLiteral("Artboard 1");
        if (viewBox.isValid() && !viewBox.isEmpty()) ab.rect = viewBox;
        else if (width > 0 && height > 0) ab.rect = QRectF(0, 0, width, height);
        else { const QRectF b = doc.root()->worldBounds(); ab.rect = b.isEmpty() ? QRectF(0, 0, 800, 600) : b; }
        doc.artboards.append(ab);
    }
    // Definition children need identities too: gradient/appearance tables use
    // node ids, so anonymous shapes in different symbols or patterns must not
    // overwrite one another's paint assignments on save.
    const std::vector<Node *> all = allModelNodes(doc);
    // Foreign SVG may repeat an id. References already resolved to the first
    // element with it (as getElementById does), and the save tables are keyed
    // by node id, so every later duplicate gets a fresh identity.
    // Artwork comes first in `all`, so a clash with a definition's content
    // renames the content. Content repeated between definitions (a pattern
    // inheriting another's tiles, as this writer saves them) is left alone.
    {
        std::vector<Node *> artwork; doc.root()->collect(artwork);
        const QSet<const Node *> inTree(artwork.cbegin(), artwork.cend());
        QHash<QString, const Node *> owner;
        for (Node *n : all) {
            if (n->id.isEmpty()) continue;
            const auto it = owner.constFind(n->id);
            if (it == owner.cend()) owner.insert(n->id, n);
            else if (*it != n && (inTree.contains(n) || inTree.contains(*it))) n->id.clear();
        }
    }
    doc.assignMissingIds(all);
    doc.reserveIds(doc.root());
    // SVG defaults to encoded sRGB interpolation/compositing. Native files
    // written before this marker keep their linear-light canvas.
    // Retain source components through the PDF colour compositor;
    // the root itself carries context without adding an editable wrapper.
    const QString svgSpace = doc.rootAttrs.value(QStringLiteral("omavector:svg-compositing"));
    const bool retainedColour = std::any_of(all.cbegin(), all.cend(), [](const Node *n) {
        return n->extraAttrs.contains(QStringLiteral("omavector:pdf-group")) || n->extraAttrs.contains(QStringLiteral("omavector:pdf-context"));
    });
    const bool sourceSrgb = svgSpace == QLatin1String("sRGB") || (!nativeDocument && svgSpace.isEmpty()
        && !retainedColour && !rootLinear);
    if (sourceSrgb) {
        doc.rootAttrs.insert(QStringLiteral("omavector:svg-compositing"), QStringLiteral("sRGB"));
        doc.rootAttrs.insert(QStringLiteral("color-interpolation"), QStringLiteral("sRGB"));
        doc.root()->extraAttrs.insert(QStringLiteral("omavector:pdf-page"), QStringLiteral("1"));
        doc.root()->extraAttrs.insert(QStringLiteral("omavector:svg-page"), QStringLiteral("1"));
        doc.root()->extraAttrs.insert(QStringLiteral("omavector:pdf-group"), PdfBlend::group(QStringLiteral("rgb"), true, false));
    }
    else if (!nativeDocument && rootLinear) doc.rootAttrs.insert(QStringLiteral("omavector:svg-compositing"), QStringLiteral("linearRGB"));
    doc.activeLayerId = doc.firstLayer() ? doc.firstLayer()->id : QString();
    return true;
}

// ── write ───────────────────────────────────────────────────────────────

namespace {
// Gradient ids for the save in progress: node id → (fill id, stroke id).
struct GradientTable {
    QList<QPair<QString, Paint>> defs;
    QHash<QString, QPair<QString, QString>> byNode;
    QHash<QString, QString> byExtra;     // "<node id>|<extra index>" → gradient id
    QHash<QString,QRectF> freeformBounds,freeformAreas;
};
const GradientTable *s_gradients = nullptr;

// Fallback <filter>s for this save: node id → filter id, and the defs.
struct FilterTable {
    QHash<QString, QString> byNode;
    QList<QPair<QString, QString>> defs;   // id, primitives
};
const FilterTable *s_filters = nullptr;

// Per-object pattern transforms for this save: each distinct (base,
// transform) becomes a derived <pattern href="#base" patternTransform>.
struct PatternTable {
    QList<std::tuple<QString, QString, QTransform>> defs;   // id, base id, the composed transform
    QHash<QString, QString> byKey;                          // "<node id>|fill", "<node id>|stroke", "<key>|<extra index>" → id
};
const PatternTable *s_patterns = nullptr;

PatternTable collectPatternVariants(const QList<const Node *> &roots, const Document *doc) {
    PatternTable t;
    if (!doc) return t;
    QSet<QString> taken;
    auto same = [](const QTransform &a, const QTransform &b) {
        return std::abs(a.m11() - b.m11()) < 1e-9 && std::abs(a.m12() - b.m12()) < 1e-9 && std::abs(a.m21() - b.m21()) < 1e-9
            && std::abs(a.m22() - b.m22()) < 1e-9 && std::abs(a.dx() - b.dx()) < 1e-9 && std::abs(a.dy() - b.dy()) < 1e-9;
    };
    auto claim = [&](const Paint &p) -> QString {
        if (!p.isPattern() || p.patternTransform.isIdentity() || !doc->patterns.contains(p.ref)) return {};
        const QTransform composed = doc->patterns.value(p.ref).patternTransform * p.patternTransform;
        for (const auto &[id, base, tr] : t.defs) if (base == p.ref && same(tr, composed)) return id;
        QString id; int n = 0;
        do { id = QStringLiteral("%1-t%2").arg(p.ref).arg(++n); } while (taken.contains(id) || doc->idInUse(id));
        taken.insert(id);
        t.defs.append({id, p.ref, composed});
        return id;
    };
    auto claimStyle = [&](const QString &key, const Style &st) {
        if (const QString id = claim(st.fill); !id.isEmpty()) t.byKey.insert(key + QStringLiteral("|fill"), id);
        if (const QString id = claim(st.stroke.paint); !id.isEmpty()) t.byKey.insert(key + QStringLiteral("|stroke"), id);
        for (int i = 0; i < st.extras.size(); ++i) if (const QString id = claim(st.extras[i].activePaint()); !id.isEmpty()) t.byKey.insert(key + QLatin1Char('|') + QString::number(i), id);
    };
    std::vector<const Node *> all;
    for (const Node *r : roots) { all.push_back(r); std::vector<Node *> sub; const_cast<Node *>(r)->collect(sub); for (Node *x : sub) all.push_back(x); }
    for (const Node *n : all) claimStyle(n->id, n->style);
    for (const GraphicStyle &gs : doc->graphicStyles) claimStyle(QStringLiteral("gs:") + gs.name, gs.style);
    return t;
}

QString patternVariantXml(const QString &id, const QString &base, const QTransform &tr, int indent) {
    const QString pad(indent * 2, QLatin1Char(' '));
    return pad + QStringLiteral("<pattern id=\"%1\" href=\"#%2\" patternTransform=\"%3\"/>\n").arg(SvgIo::escapeXml(id, true), SvgIo::escapeXml(base, true), SvgIo::transformToSvg(tr, 17));
}

// Every gradient paint in `nodes` gets an id: the one it was read under if
// it is unclaimed or identical, otherwise a fresh one. Unclaimed library
// gradients are kept so foreign content that references them still works.
GradientTable collectGradients(const QList<const Node *> &roots, const Document *doc) {
    GradientTable t;
    QSet<QString> taken;
    QRectF paintBounds(0,0,1,1),paintArea=paintBounds;
    auto find = [&](const Paint &p) -> QString { for (const auto &d : t.defs) if (d.second.sameGradient(p) && (!p.isFreeform() || (t.freeformBounds.value(d.first)==paintBounds && t.freeformAreas.value(d.first)==paintArea))) return d.first; return {}; };
    auto unique = [&](QString base) {
        if (base.isEmpty()) base = QStringLiteral("gradient");
        QString id = base; int n = 1;
        auto used = [&](const QString &x) { return taken.contains(x) || (doc && doc->idInUse(x)); };
        while (used(id)) id = QStringLiteral("%1-%2").arg(base).arg(++n);
        return id;
    };
    std::vector<const Node *> all;
    for (const Node *r : roots) { all.push_back(r); std::vector<Node *> sub; const_cast<Node *>(r)->collect(sub); for (Node *x : sub) all.push_back(x); }
    auto claim = [&](const Paint &p) {
        QString id = find(p);
        if (id.isEmpty()) {
            // Its own id is free if nobody claimed it yet (the library copy is replaced).
            if (!p.ref.isEmpty() && !taken.contains(p.ref) && !(doc && doc->idUsedOutsideGradients(p.ref))) id = p.ref;
            else id = unique(p.ref);
            taken.insert(id);
            t.defs.append({id, p});
            if (p.isFreeform()) { t.freeformBounds.insert(id,paintBounds); t.freeformAreas.insert(id,paintArea); }
        }
        return id;
    };
    auto hasFreeform = [](const Style &st) {
        if (st.fill.isFreeform() || st.stroke.paint.isFreeform()) return true;
        for (const auto &item:st.extras) if (item.activePaint().isFreeform()) return true;
        return false;
    };
    auto claimStyle = [&](const QString &key, const Style &st, QRectF bounds = QRectF(0,0,1,1), const QPainterPath &path = QPainterPath()) {
        paintBounds=bounds;
        const qreal grow=std::max<qreal>(st.stroke.width*std::max<qreal>(st.stroke.miter,st.stroke.hasMarkers()?st.stroke.markerScale*6:1),1);
        paintArea=bounds.adjusted(-grow,-grow,grow,grow);
        QPair<QString, QString> ids;
        if (st.fill.isGradientPaint()) {
            if (st.fill.isFreeform() && !path.isEmpty()) paintArea=paintArea.united(Effects::pathWithEffects(path,st.fillEffects).controlPointRect());
            ids.first = claim(st.fill);
        }
        if (st.stroke.paint.isGradientPaint()) {
            if (st.stroke.paint.isFreeform() && !path.isEmpty()) paintArea=paintArea.united(Effects::pathWithEffects(path,st.strokeEffects).controlPointRect().adjusted(-grow,-grow,grow,grow));
            ids.second = claim(st.stroke.paint);
        }
        if (!ids.first.isEmpty() || !ids.second.isEmpty()) t.byNode.insert(key, ids);
        for (int i = 0; i < st.extras.size(); ++i) if (st.extras[i].activePaint().isGradientPaint()) {
            const auto &item=st.extras[i]; const qreal extraGrow=item.kind==AppearanceItem::Stroke?item.stroke.width*std::max<qreal>(item.stroke.miter,item.stroke.hasMarkers()?item.stroke.markerScale*6:1):1;
            paintArea=bounds.adjusted(-extraGrow,-extraGrow,extraGrow,extraGrow);
            if (item.activePaint().isFreeform() && !path.isEmpty()) paintArea=paintArea.united(Effects::pathWithEffects(path,item.effects).controlPointRect().adjusted(-extraGrow,-extraGrow,extraGrow,extraGrow));
            t.byExtra.insert(key + QLatin1Char('|') + QString::number(i), claim(item.activePaint()));
        }
    };
    for (const Node *n : all) {
        const QPainterPath path=hasFreeform(n->style)?n->paintPath():QPainterPath();
        claimStyle(n->id,n->style,path.isEmpty()?QRectF(0,0,1,1):path.boundingRect(),path);
        for (auto it=n->overrides.cbegin();it!=n->overrides.cend();++it) {
            Style s; s.fill=it->fill.value_or(Paint::none()); s.stroke.paint=it->stroke.value_or(Paint::none());
            const Node *part=doc?doc->findReferencedNode(it.key()):nullptr;
            const QPainterPath partPath=part && hasFreeform(s)?part->paintPath():QPainterPath();
            claimStyle(n->id+QStringLiteral("|part:")+it.key(),s,partPath.isEmpty()?QRectF(0,0,1,1):partPath.boundingRect(),partPath);
        }
    }
    if (doc) for (const GraphicStyle &gs : doc->graphicStyles) claimStyle(QStringLiteral("gs:") + gs.name, gs.style);
    if (doc) for (auto it = doc->gradients.cbegin(); it != doc->gradients.cend(); ++it) if (!taken.contains(it.key())) { taken.insert(it.key()); t.defs.append({it.key(), it.value()}); }
    return t;
}

// Effects a browser can follow become a <filter> on the node; the rest
// are OmaVector's alone. Ids are stable across saves because the reader
// drops the previous fallback (stripFallbackFilters).
FilterTable collectFilters(const QList<const Node *> &roots, const Document *doc) {
    FilterTable t;
    QSet<QString> taken;
    std::vector<const Node *> all;
    for (const Node *r : roots) { all.push_back(r); std::vector<Node *> sub; const_cast<Node *>(r)->collect(sub); for (Node *x : sub) all.push_back(x); }
    for (const Node *n : all) {
        if (n->type == NodeType::Unknown) continue;
        const QString prims = Effects::svgFilterPrimitives(n->style.effects);
        if (prims.isEmpty()) continue;
        QString id = QStringLiteral("omavector-fx-") + n->id; int k = 1;
        while (taken.contains(id) || (doc && doc->idInUse(id))) id = QStringLiteral("omavector-fx-%1-%2").arg(n->id).arg(++k);
        taken.insert(id);
        t.byNode.insert(n->id, id);
        t.defs.append({id, prims});
    }
    return t;
}

QString filterXml(const QString &id, const QString &prims, int indent) {
    const QString pad(indent * 2, QLatin1Char(' '));
    return pad + QStringLiteral("<filter id=\"%1\" omavector:fallback=\"true\" x=\"-50%\" y=\"-50%\" width=\"200%\" height=\"200%\" color-interpolation-filters=\"linearRGB\">\n").arg(SvgIo::escapeXml(id, true))
         + prims + pad + QStringLiteral("</filter>\n");
}

QString meshXml(const QString &id, const Paint &p, int indent) {
    const QString pad(indent * 2, QLatin1Char(' '));
    const MeshGradient &m = p.mesh;
    if (!m.isValid()) return {};
    const auto coordinate=[&](qreal value){return (m.tensorInteriors.isEmpty() && !m.colorRoot)?formatNumber(value,4):QString::number(value,'g',17);};
    QString s = pad + QStringLiteral("<meshgradient id=\"%1\" x=\"%2\" y=\"%3\" gradientUnits=\"userSpaceOnUse\"").arg(SvgIo::escapeXml(id, true), coordinate(m.corner(0, 0).pos.x()), coordinate(m.corner(0, 0).pos.y()));
    if (!p.gradientTransform.isIdentity()) s += QStringLiteral(" gradientTransform=\"%1\"").arg(SvgIo::transformToSvg(p.gradientTransform));
    if(m.colorRoot)s+=QStringLiteral(" omavector:colour-field=\"%1\"").arg(QString::fromLatin1(m.colorFieldData().toBase64()));
    if (m.bicubic) s += QStringLiteral(" type=\"bicubic\"");
    s += QStringLiteral(">\n");
    auto rel = [&](const QPointF &from, const QPointF &h1, const QPointF &h2, const QPointF &end) {
        return QStringLiteral("c %1,%2 %3,%4 %5,%6").arg(coordinate(h1.x() - from.x()), coordinate(h1.y() - from.y()), coordinate(h2.x() - from.x()), coordinate(h2.y() - from.y()), coordinate(end.x() - from.x()), coordinate(end.y() - from.y()));
    };
    // An edge through anchor points: other readers get one cubic close to
    // it, OmaVector the whole chain in omavector:path.
    auto edge = [&](QList<MeshGradient::Cubic> chain, bool backwards) {
        if (backwards) {
            QList<MeshGradient::Cubic> back;
            for (auto it = chain.crbegin(); it != chain.crend(); ++it) back.append({(*it)[3], (*it)[2], (*it)[1], (*it)[0]});
            chain = back;
        }
        const MeshGradient::Cubic one = MeshGradient::fitChain(chain);
        QString path = rel(one[0], one[1], one[2], one[3]);
        if (chain.size() > 1) {
            QStringList all;
            for (const auto &c : chain) all << rel(c[0], c[1], c[2], c[3]);
            path += QStringLiteral("\" omavector:path=\"") + all.join(QLatin1Char(' '));
        }
        return path;
    };
    auto stop = [&](const QString &path, const QColor &c, const MeshGradient::Edge &e, bool backwards) {
        QString t = pad + QStringLiteral("      <stop path=\"%1\" stop-color=\"%2\"").arg(path, Paint::solid(c).toSvg());
        if (c.alphaF() < 1) t += QStringLiteral(" stop-opacity=\"%1\"").arg(formatNumber(c.alphaF(), 4));
        if (backwards ? e.smoothEnd : e.smoothStart) t += QStringLiteral(" omavector:smooth-start=\"1\"");
        if (backwards ? e.smoothStart : e.smoothEnd) t += QStringLiteral(" omavector:smooth-end=\"1\"");
        return t + QStringLiteral("/>\n");
    };
    for (int r = 0; r < m.rows; ++r) {
        s += pad + QStringLiteral("  <meshrow>\n");
        for (int c = 0; c < m.cols; ++c) {
            s += pad + QStringLiteral("    <meshpatch");
            const auto tensor=m.tensorInteriors.constFind(r*m.cols+c);
            if(tensor!=m.tensorInteriors.cend()) {
                QStringList values;for(const auto &point:*tensor)values<<QString::number(point.x(),'g',17)<<QString::number(point.y(),'g',17);
                s+=QStringLiteral(" omavector:tensor=\"%1\"").arg(values.join(QLatin1Char(' ')));
            }
            s+=QStringLiteral(">\n");
            if (r == 0) s += stop(edge(m.hEdgeChain(r, c), false), m.corner(r, c).color, m.hEdges[m.hEdgeIndex(r,c)], false);
            s += stop(edge(m.vEdgeChain(r, c + 1), false), m.corner(r, c + 1).color, m.vEdges[m.vEdgeIndex(r,c+1)], false);
            s += stop(edge(m.hEdgeChain(r + 1, c), true), m.corner(r + 1, c + 1).color, m.hEdges[m.hEdgeIndex(r+1,c)], true);
            if (c == 0) s += stop(edge(m.vEdgeChain(r, c), true), m.corner(r + 1, c).color, m.vEdges[m.vEdgeIndex(r,c)], true);
            s += pad + QStringLiteral("    </meshpatch>\n");
        }
        s += pad + QStringLiteral("  </meshrow>\n");
    }
    s += pad + QStringLiteral("</meshgradient>\n");
    return s;
}

QString gradientXml(const QString &id, const Paint &p, int indent) {
    if (p.isFreeform()) {
        auto attr=[](const QString &k,const QString &v){return QLatin1Char(' ')+k+QStringLiteral("=\"")+SvgIo::escapeXml(v,true)+QLatin1Char('"');};
        const QString pad(indent*2,QLatin1Char(' '));
        const QRectF bounds=s_gradients?s_gradients->freeformBounds.value(id,QRectF(0,0,1,1)):QRectF(0,0,1,1);
        const QRectF area=s_gradients?s_gradients->freeformAreas.value(id,bounds):bounds;
        if (!p.freeform.isValid() || area.isEmpty()) return {};
        const qreal scale=std::min<qreal>(2,1024/std::max(area.width(),area.height()));
        QImage img(std::max(1,int(std::ceil(area.width()*scale))),std::max(1,int(std::ceil(area.height()*scale))),OmaColor::PaintFormat); img.fill(Qt::transparent);
        const QString space=s_outputDocument?s_outputDocument->colorProfile:QStringLiteral("sRGB");
        FreeformGradient g=p.freeform; for (auto &point : g.points) point.color=OmaColor::linearColor(point.color,space);
        const QTransform units=p.objectBounds?QTransform(std::max<qreal>(bounds.width(),1e-6),0,0,std::max<qreal>(bounds.height(),1e-6),bounds.x(),bounds.y()):QTransform();
        g.render(img,p.gradientTransform*units*QTransform::fromTranslate(-area.x(),-area.y())*QTransform::fromScale(scale,scale));
        img=OmaColor::output(img,OmaColor::linearSpace(space),QStringLiteral("sRGB")).convertToFormat(QImage::Format_RGBA8888);
        QByteArray png; QBuffer buffer(&png); buffer.open(QIODevice::WriteOnly); img.save(&buffer,"PNG");
        QString result=pad+QStringLiteral("<pattern")+attr(QStringLiteral("id"),id)+attr(QStringLiteral("patternUnits"),QStringLiteral("userSpaceOnUse"))+attr(QStringLiteral("x"),formatNumber(area.x(),6))+attr(QStringLiteral("y"),formatNumber(area.y(),6))+attr(QStringLiteral("width"),formatNumber(area.width(),6))+attr(QStringLiteral("height"),formatNumber(area.height(),6))
            +attr(QStringLiteral("viewBox"),QStringLiteral("%1 %2 %3 %4").arg(formatNumber(area.x(),6),formatNumber(area.y(),6),formatNumber(area.width(),6),formatNumber(area.height(),6)))
            +attr(QStringLiteral("preserveAspectRatio"),QStringLiteral("none"))
            +attr(QStringLiteral("omavector:freeform"),p.freeform.toJson())+attr(QStringLiteral("omavector:freeform-units"),p.objectBounds?QStringLiteral("objectBoundingBox"):QStringLiteral("userSpaceOnUse"))+attr(QStringLiteral("omavector:freeform-transform"),SvgIo::transformToSvg(p.gradientTransform,9))+QStringLiteral(">\n");
        result+=pad+QStringLiteral("  <image")+attr(QStringLiteral("x"),formatNumber(area.x(),6))+attr(QStringLiteral("y"),formatNumber(area.y(),6))+attr(QStringLiteral("width"),formatNumber(area.width(),6))+attr(QStringLiteral("height"),formatNumber(area.height(),6))+attr(QStringLiteral("preserveAspectRatio"),QStringLiteral("none"))+attr(QStringLiteral("xlink:href"),QStringLiteral("data:image/png;base64,")+QString::fromLatin1(png.toBase64()))+QStringLiteral("/>\n");
        return result+pad+QStringLiteral("</pattern>\n");
    }
    if (p.kind == Paint::Mesh) return meshXml(id, p, indent);
    const QString pad(indent * 2, QLatin1Char(' '));
    QString s = pad + (p.kind == Paint::Linear ? QStringLiteral("<linearGradient") : QStringLiteral("<radialGradient"));
    s += QStringLiteral(" id=\"%1\"").arg(SvgIo::escapeXml(id, true));
    // Retained gradient geometry must survive an SVG save before native export.
    const bool inkStops = std::any_of(p.stops.cbegin(), p.stops.cend(), [](const auto &stop) { return stop.hasInk(); });
    const bool precise = !p.pdfSource.isEmpty() || inkStops;
    const int precision=precise ? 12 : 4;
    if (p.kind == Paint::Linear) s += QStringLiteral(" x1=\"%1\" y1=\"%2\" x2=\"%3\" y2=\"%4\"").arg(formatNumber(p.g1.x(), precision), formatNumber(p.g1.y(), precision), formatNumber(p.g2.x(), precision), formatNumber(p.g2.y(), precision));
    else {
        s += QStringLiteral(" cx=\"%1\" cy=\"%2\" r=\"%3\"").arg(formatNumber(p.g1.x(), precision), formatNumber(p.g1.y(), precision), formatNumber(p.radius, precision));
        if (p.g2 != p.g1) s += QStringLiteral(" fx=\"%1\" fy=\"%2\"").arg(formatNumber(p.g2.x(), precision), formatNumber(p.g2.y(), precision));
    }
    if (!p.objectBounds) s += QStringLiteral(" gradientUnits=\"userSpaceOnUse\"");
    if (!p.interpolation.isEmpty()) s += QStringLiteral(" color-interpolation=\"%1\"").arg(SvgIo::escapeXml(p.interpolation, true));
    else s += QStringLiteral(" omavector:gradient-interpolation=\"working\"");
    if (!p.gradientTransform.isIdentity()) s += QStringLiteral(" gradientTransform=\"%1\"").arg(SvgIo::transformToSvg(p.gradientTransform,precision));
    if (p.spread != Paint::Pad) s += QStringLiteral(" spreadMethod=\"%1\"").arg(p.spread == Paint::Reflect ? QStringLiteral("reflect") : QStringLiteral("repeat"));
    s += QStringLiteral(">\n");
    // SVG clamps each offset to the one before it, so stops go out in offset order
    // whatever order they were added in.
    QList<GradientStop> ordered = p.stops;
    std::stable_sort(ordered.begin(), ordered.end(), [](const GradientStop &x, const GradientStop &y) { return x.offset < y.offset; });
    for (const GradientStop &st : ordered) {
        QString color=Paint::solid(st.color).toSvg();
        const auto rgba=st.color.rgba64();
        // Source-managed ramps contain 16-bit preview samples. Standard CSS
        // percentages retain them without an 8-bit save/reopen colour shift.
        if (precise && (rgba.red()%257 || rgba.green()%257 || rgba.blue()%257))
            color=QStringLiteral("rgb(%1%,%2%,%3%)").arg(formatNumber(st.color.redF()*100,8),formatNumber(st.color.greenF()*100,8),formatNumber(st.color.blueF()*100,8));
        const QString offset=precise ? QString::number(st.offset,'g',17) : formatNumber(st.offset,4);
        s += pad + QStringLiteral("  <stop offset=\"%1\" stop-color=\"%2\"").arg(offset, color);
        if (st.color.alphaF() < 1) s += QStringLiteral(" stop-opacity=\"%1\"").arg(formatNumber(st.color.alphaF(),precise ? 8 : 4));
        if (st.hasInk()) s += QStringLiteral(" omavector:stop-ink=\"%1\"").arg(st.ink->data());
        s += QStringLiteral("/>\n");
    }
    s += pad + (p.kind == Paint::Linear ? QStringLiteral("</linearGradient>\n") : QStringLiteral("</radialGradient>\n"));
    return s;
}

void writeNode(QString &out, const Node *n, int indent);

QString clipDefXml(const QString &id, const ClipDef &d, int indent) {
    const QString pad(indent * 2, QLatin1Char(' '));
    const QString tag = d.isMask ? QStringLiteral("mask") : QStringLiteral("clipPath");
    QString out = pad + QLatin1Char('<') + tag + QStringLiteral(" id=\"") + SvgIo::escapeXml(id, true) + QLatin1Char('"');
    if (d.objectBounds) out += QLatin1Char(' ') + (d.isMask ? QStringLiteral("maskContentUnits") : QStringLiteral("clipPathUnits")) + QStringLiteral("=\"objectBoundingBox\"");
    if (d.isMask) {
        if (d.alphaMask) out += QStringLiteral(" mask-type=\"alpha\"");
        if (d.pdfLuminosity) out += QStringLiteral(" omavector:pdf-luminosity=\"1\"");
        if (d.luminosityBackdrop != 0) out += QStringLiteral(" omavector:mask-backdrop=\"%1\"").arg(formatNumber(d.luminosityBackdrop, 6));
        if (!d.maskTransfer.isEmpty()) {
            QStringList values; for (qreal v : d.maskTransfer) values.append(formatNumber(v, 6));
            out += QStringLiteral(" omavector:mask-transfer=\"%1\"").arg(values.join(QLatin1Char(' ')));
        }
    }
    if (d.isMask && d.hasRegion) {
        if (!d.regionObjectBounds) out += QStringLiteral(" maskUnits=\"userSpaceOnUse\"");
        auto num = [&](qreal v) { return d.regionObjectBounds ? formatNumber(v * 100, 4) + QLatin1Char('%') : formatNumber(v, 4); };
        out += QStringLiteral(" x=\"%1\" y=\"%2\" width=\"%3\" height=\"%4\"").arg(num(d.region.x()), num(d.region.y()), num(d.region.width()), num(d.region.height()));
    }
    for (auto it = d.extraAttrs.cbegin(); it != d.extraAttrs.cend(); ++it)
        out += QLatin1Char(' ') + it.key() + QStringLiteral("=\"") + SvgIo::escapeXml(it.value(), true) + QLatin1Char('"');
    out += QStringLiteral(">\n");
    if (d.content) for (const auto &c : d.content->children) writeNode(out, c.get(), indent + 1);
    out += pad + QStringLiteral("</") + tag + QStringLiteral(">\n");
    return out;
}

QString patternXml(const QString &id, const PatternDef &d, int indent) {
    const QString pad(indent * 2, QLatin1Char(' '));
    QString out = pad + QStringLiteral("<pattern id=\"") + SvgIo::escapeXml(id, true) + QLatin1Char('"');
    auto attr = [](const QString &k, const QString &v) { return QLatin1Char(' ') + k + QStringLiteral("=\"") + SvgIo::escapeXml(v, true) + QLatin1Char('"'); };
    out += attr(QStringLiteral("patternUnits"), d.objectBounds ? QStringLiteral("objectBoundingBox") : QStringLiteral("userSpaceOnUse"));
    if (d.contentObjectBounds) out += attr(QStringLiteral("patternContentUnits"), QStringLiteral("objectBoundingBox"));
    out += attr(QStringLiteral("x"), QString::number(d.tile.x(),'g',17)) + attr(QStringLiteral("y"), QString::number(d.tile.y(),'g',17))
         + attr(QStringLiteral("width"), QString::number(d.tile.width(),'g',17)) + attr(QStringLiteral("height"), QString::number(d.tile.height(),'g',17));
    if (!d.patternTransform.isIdentity()) out += attr(QStringLiteral("patternTransform"), SvgIo::transformToSvg(d.patternTransform,17));
    if (d.viewBox.isValid() && d.viewBox.width() > 0)
        out += attr(QStringLiteral("viewBox"), QStringLiteral("%1 %2 %3 %4").arg(QString::number(d.viewBox.x(),'g',17), QString::number(d.viewBox.y(),'g',17), QString::number(d.viewBox.width(),'g',17), QString::number(d.viewBox.height(),'g',17)));
    if (!d.tileType.isEmpty() && d.tileType != QLatin1String("grid")) {
        out += attr(QStringLiteral("omavector:tile-type"), d.tileType);
        if (std::abs(d.brickOffset - 0.5) > 1e-6)
            out += attr(QStringLiteral("omavector:brick-offset"), QString::number(d.brickOffset, 'g', 12));
    }
    for (auto it = d.extraAttrs.cbegin(); it != d.extraAttrs.cend(); ++it) out += attr(it.key(), it.value());
    out += QStringLiteral(">\n");
    if (d.content) {
        const bool transformed=!d.content->transform.isIdentity();
        if(transformed) out+=pad+QStringLiteral("  <g")
            +attr(QStringLiteral("id"),generatedPaintId(QStringLiteral("omavector-pattern-root-")
                +QString::fromLatin1(QCryptographicHash::hash(id.toUtf8(),QCryptographicHash::Sha256).toHex())))
            +attr(QStringLiteral("transform"),SvgIo::transformToSvg(d.content->transform,12))+QStringLiteral(">\n");
        for (const auto &c : d.content->children) writeNode(out, c.get(), indent + (transformed?2:1));
        if(transformed) out+=pad+QStringLiteral("  </g>\n");
    }
    out += pad + QStringLiteral("</pattern>\n");
    return out;
}

// Illustrator clips a symbol to its viewport and ignores overflow="visible",
// so a symbol without a viewBox loses whatever lies left of or above its
// origin. A symbol that has none is therefore written with a box around
// everything it paints, and each instance with the same box as x, y, width
// and height: the two cancel exactly, so every other reader sees the same
// artwork. Both carry omavector:symbol-box="auto" and are dropped on reading,
// which keeps the document as it was.
QRectF autoSymbolBox(const SymbolDef &d) {
    if ((d.viewBox.isValid() && d.viewBox.width() > 0) || !d.content) return {};
    // A definition another element only refers to is written as that element
    // itself (symbolXml), with no viewport to clip it.
    if (d.extraAttrs.value(QStringLiteral("omavector:use-target")) == QLatin1String("1") && d.content->children.size() == 1 && d.content->transform.isIdentity()) return {};
    QRectF box = SceneRenderer::visualLocalBounds(d.content.get());
    if (!d.content->transform.isIdentity()) box = d.content->transform.mapRect(box);
    if (!box.isValid() || box.isEmpty() || !std::isfinite(box.x()) || !std::isfinite(box.y())
        || !std::isfinite(box.width()) || !std::isfinite(box.height())) return {};
    const qreal pad = std::max<qreal>(2, std::max(box.width(), box.height()) * .02);
    const QPointF from(std::floor(box.left() - pad), std::floor(box.top() - pad));
    return QRectF(from, QPointF(std::ceil(box.right() + pad), std::ceil(box.bottom() + pad)));
}

QString symbolXml(const QString &id, const SymbolDef &d, int indent) {
    if (d.extraAttrs.value(QStringLiteral("omavector:use-target")) == QLatin1String("1")
        && d.content && d.content->children.size() == 1 && d.content->transform.isIdentity() && !d.viewBox.isValid()) {
        auto child = d.content->children.front()->clone();
        child->extraAttrs.insert(QStringLiteral("omavector:definition-node-id"), child->id);
        if (!d.content->name.isEmpty()) child->extraAttrs.insert(QStringLiteral("omavector:definition-name"), d.content->name);
        QString projection; writeNode(projection, child.get(), indent);
        const QString originalId = QStringLiteral(" id=\"") + SvgIo::escapeXml(child->id, true) + QLatin1Char('"');
        const int end = projection.indexOf(QLatin1Char('>')), at = projection.indexOf(originalId);
        // Retain the model id during writing so gradient/filter tables still
        // resolve it; only the public definition's root id is its href target.
        if (at >= 0 && at < end) {
            projection.replace(at, originalId.size(), QStringLiteral(" id=\"") + SvgIo::escapeXml(id, true) + QLatin1Char('"'));
            return projection;
        }
    }
    const QString pad(indent * 2, QLatin1Char(' '));
    auto attr = [](const QString &k, const QString &v) { return QLatin1Char(' ') + k + QStringLiteral("=\"") + SvgIo::escapeXml(v, true) + QLatin1Char('"'); };
    QString out = pad + QStringLiteral("<symbol") + attr(QStringLiteral("id"), id);
    if (d.viewBox.isValid() && d.viewBox.width() > 0)
        out += attr(QStringLiteral("viewBox"), QStringLiteral("%1 %2 %3 %4").arg(formatNumber(d.viewBox.x()), formatNumber(d.viewBox.y()), formatNumber(d.viewBox.width()), formatNumber(d.viewBox.height())));
    else if (const QRectF box = autoSymbolBox(d); box.isValid())
        out += attr(QStringLiteral("viewBox"), QStringLiteral("%1 %2 %3 %4").arg(formatNumber(box.x()), formatNumber(box.y()), formatNumber(box.width()), formatNumber(box.height())))
             + attr(QStringLiteral("omavector:symbol-box"), QStringLiteral("auto"));
    for (auto it = d.extraAttrs.cbegin(); it != d.extraAttrs.cend(); ++it) out += attr(it.key(), it.value());
    out += QStringLiteral(">\n");
    if (d.content && !d.content->name.isEmpty()) out += pad + QStringLiteral("  <title>") + SvgIo::escapeXml(d.content->name) + QStringLiteral("</title>\n");
    if (d.content) for (const auto &c : d.content->children) writeNode(out, c.get(), indent + 1);
    out += pad + QStringLiteral("</symbol>\n");
    return out;
}

// A mesh reference carries its average colour as the SVG fallback, so a
// viewer without mesh gradients (every browser today) paints something.
QString meshRef(const QString &id, const Paint &p) { return QStringLiteral("url(#%1) %2").arg(id, Paint::solid(p.mesh.average()).toSvg()); }

QString paintSvg(const Paint &p, const QString &nodeId, bool fill) {
    if (p.isGradientPaint() && s_gradients && s_gradients->byNode.contains(nodeId)) {
        const auto ids = s_gradients->byNode.value(nodeId);
        const QString id = fill ? ids.first : ids.second;
        if (!id.isEmpty()) return p.isMesh() ? meshRef(id, p) : QStringLiteral("url(#%1)").arg(id);
    }
    if (p.isPattern() && s_patterns) {
        const QString id = s_patterns->byKey.value(nodeId + (fill ? QStringLiteral("|fill") : QStringLiteral("|stroke")));
        if (!id.isEmpty()) return QStringLiteral("url(#%1)").arg(id);
    }
    return p.toSvg();
}
QString paintSvgExtra(const Paint &p, const QString &key, int index) {
    if (p.isGradientPaint() && s_gradients) {
        const QString id = s_gradients->byExtra.value(key + QLatin1Char('|') + QString::number(index));
        if (!id.isEmpty()) return p.isMesh() ? meshRef(id, p) : QStringLiteral("url(#%1)").arg(id);
    }
    if (p.isPattern() && s_patterns) {
        const QString id = s_patterns->byKey.value(key + QLatin1Char('|') + QString::number(index));
        if (!id.isEmpty()) return QStringLiteral("url(#%1)").arg(id);
    }
    return p.toSvg();
}

// ── markers in <defs> ───────────────────────────────────────────────────
// One <marker> per preset, colour and scale in use: the marker is drawn in
// the stroke's colour, scaled by the stroke width (markerUnits), oriented
// along the path and reversed at a start.
QString markerDefId(const QString &preset, const StrokeStyle &ss) {
    const QColor c = ss.paint.representative();
    QString id = QStringLiteral("omk-%1-%2").arg(preset, c.isValid() ? c.name(QColor::HexRgb).mid(1) : QStringLiteral("000000"));
    if (ss.markerScale != 1) id += QStringLiteral("-s%1").arg(QString::number(ss.markerScale, 'f', 2).replace(QLatin1Char('.'), QLatin1Char('_')));
    return id;
}
QString markerXml(const QString &id, const QString &preset, const StrokeStyle &ss, int indent) {
    const QString pad(indent * 2, QLatin1Char(' '));
    const qreal scale = std::max<qreal>(ss.markerScale, 0.01);
    QTransform t; t.scale(scale, scale);
    const QPainterPath shape = t.map(Geometry::markerShape(preset));
    const QRectF b = shape.boundingRect().adjusted(-0.5, -0.5, 0.5, 0.5);
    const QColor c = ss.paint.representative();
    return pad + QStringLiteral("<marker id=\"%1\" orient=\"auto-start-reverse\" markerUnits=\"strokeWidth\" viewBox=\"%2 %3 %4 %5\" markerWidth=\"%4\" markerHeight=\"%5\" refX=\"0\" refY=\"0\">\n").arg(id, formatNumber(b.x()), formatNumber(b.y()), formatNumber(b.width()), formatNumber(b.height()))
         + pad + QStringLiteral("  <path d=\"%1\" fill=\"%2\"/>\n").arg(PathData::fromPainterPath(shape).toSvg(), c.isValid() ? c.name(QColor::HexRgb).toUpper() : QStringLiteral("#000000"))
         + pad + QStringLiteral("</marker>\n");
}
// Every marker def the given roots need, in a stable order.
QString markerDefsXml(const QList<const Node *> &roots, int indent) {
    QMap<QString, QString> defs;
    for (const Node *root : roots) {
        std::vector<Node *> all{const_cast<Node *>(root)}; const_cast<Node *>(root)->collect(all);
        for (const Node *n : all) {
            const StrokeStyle &ss = n->style.stroke;
            if (!ss.hasMarkers() || ss.paint.kind == Paint::None) continue;
            for (const QString &preset : {ss.markerStart, ss.markerEnd}) if (!preset.isEmpty()) { const QString id = markerDefId(preset, ss); if (!defs.contains(id)) defs.insert(id, markerXml(id, preset, ss, indent)); }
        }
    }
    QString out; for (const QString &x : defs) out += x; return out;
}

// stroke, stroke-width and the rest of a stroke's attributes.
QString strokeAttrsFor(const StrokeStyle &ss, const QString &paintValue) {
    QString s;
    auto attr = [&](const QString &k, const QString &v) { s += QLatin1Char(' ') + k + QStringLiteral("=\"") + SvgIo::escapeXml(v, true) + QLatin1Char('"'); };
    attr(QStringLiteral("stroke"), paintValue);
    attr(QStringLiteral("stroke-width"), formatNumber(ss.width));
    if (ss.paint.opacity < 1) attr(QStringLiteral("stroke-opacity"), formatNumber(ss.paint.opacity));
    if (ss.cap != Qt::FlatCap) attr(QStringLiteral("stroke-linecap"), ss.cap == Qt::RoundCap ? QStringLiteral("round") : QStringLiteral("square"));
    if (ss.join != Qt::MiterJoin) attr(QStringLiteral("stroke-linejoin"), ss.join == Qt::RoundJoin ? QStringLiteral("round") : QStringLiteral("bevel"));
    if (ss.join == Qt::MiterJoin && ss.miter != 4.0) attr(QStringLiteral("stroke-miterlimit"), formatNumber(ss.miter));
    if (!ss.dash.isEmpty()) {
        QStringList d; for (qreal v : ss.dash) d << formatNumber(v);
        attr(QStringLiteral("stroke-dasharray"), d.join(QLatin1Char(' ')));
        if (ss.dashOffset != 0) attr(QStringLiteral("stroke-dashoffset"), formatNumber(ss.dashOffset));
    }
    if(ss.variable()) {
        QStringList points;
        for(const QPointF &point:ss.profile)points<<QString::number(point.x(),'g',17)+QLatin1Char(':')+QString::number(point.y(),'g',17);
        attr(QStringLiteral("omavector:stroke-profile"),points.join(QLatin1Char(' ')));
    }
    if (ss.hasMarkers()) {
        // Real markers for any reader, the preset names for this one. An
        // unpainted stroke draws no markers, so it has no <marker> defs.
        const bool painted = ss.paint.kind != Paint::None;
        if (!ss.markerStart.isEmpty()) { if (painted) attr(QStringLiteral("marker-start"), QStringLiteral("url(#%1)").arg(markerDefId(ss.markerStart, ss))); attr(QStringLiteral("omavector:marker-start"), ss.markerStart); }
        if (!ss.markerEnd.isEmpty()) { if (painted) attr(QStringLiteral("marker-end"), QStringLiteral("url(#%1)").arg(markerDefId(ss.markerEnd, ss))); attr(QStringLiteral("omavector:marker-end"), ss.markerEnd); }
        if (ss.markerScale != 1) attr(QStringLiteral("omavector:marker-scale"), QString::number(ss.markerScale,'g',17));
    }
    return s;
}

// <omavector:appearance> for a style: the extras and the effects. `key` is
// the node id (or "gs:<name>" for a graphic style) the gradient table knows.
QString appearanceXml(const Style &st, const QString &key, int indent) {
    if (!st.hasStack()) return {};
    const QString pad(indent * 2, QLatin1Char(' '));
    auto attr = [](const QString &k, const QString &v) { return QLatin1Char(' ') + k + QStringLiteral("=\"") + SvgIo::escapeXml(v, true) + QLatin1Char('"'); };
    QString out = pad + QStringLiteral("<omavector:appearance>\n");
    for (int i = 0; i < st.extras.size(); ++i) {
        const AppearanceItem &it = st.extras[i];
        QString s = pad + QStringLiteral("  <omavector:") + (it.kind == AppearanceItem::Fill ? QStringLiteral("fill") : QStringLiteral("stroke"));
        if (!it.activePaint().pdfSource.isEmpty()) s += attr(QStringLiteral("pdf-source"),it.activePaint().pdfSource);
        if (!it.activePaint().printData().isEmpty()) s += attr(QStringLiteral("print-data"),it.activePaint().printData());
        if (!it.enabled) s += attr(QStringLiteral("enabled"), QStringLiteral("false"));
        if (it.kind == AppearanceItem::Fill) {
            s += attr(QStringLiteral("fill"), paintSvgExtra(it.paint, key, i));
            if (it.paint.kind != Paint::None && it.paint.opacity < 1) s += attr(QStringLiteral("fill-opacity"), formatNumber(it.paint.opacity));
        } else s += strokeAttrsFor(it.stroke, paintSvgExtra(it.stroke.paint, key, i));
        if (!it.blend.isEmpty()) s += attr(QStringLiteral("style"), QStringLiteral("mix-blend-mode:") + it.blend);
        out += s + QStringLiteral("/>\n");
    }
    // Effects: the object's own, then each row's with `on` naming the row.
    auto effects = [&](const QList<Effect> &list, const QString &on) {
        for (const Effect &e : list) {
            QString s = pad + QStringLiteral("  <omavector:effect") + attr(QStringLiteral("type"), e.type);
            if (!on.isEmpty()) s += attr(QStringLiteral("on"), on);
            if (!e.enabled) s += attr(QStringLiteral("enabled"), QStringLiteral("false"));
            if (Effects::hasColor(e.type)) {
                // Always written: the reader starts from the effect's default
                // opacity, so a missing attribute would not mean 1.
                s += attr(QStringLiteral("color"), e.color.name(QColor::HexRgb).toUpper());
                s += attr(QStringLiteral("opacity"), formatNumber(e.color.alphaF()));
            }
            for (auto it = e.params.cbegin(); it != e.params.cend(); ++it) s += attr(it.key(), e.type==QLatin1String("puppet")?QString::number(it.value(),'g',17):formatNumber(it.value()));
            out += s + QStringLiteral("/>\n");
        }
    };
    effects(st.effects, QString());
    effects(st.fillEffects, QStringLiteral("fill"));
    effects(st.strokeEffects, QStringLiteral("stroke"));
    for (int i = 0; i < st.extras.size(); ++i) effects(st.extras[i].effects, QStringLiteral("extra:%1").arg(i));
    return out + pad + QStringLiteral("</omavector:appearance>\n");
}

QString styleAttrs(const NodeProps &n, bool isLine, bool isText) {
    QString s;
    auto attr = [&](const QString &k, const QString &v) { s += QLatin1Char(' ') + k + QStringLiteral("=\"") + SvgIo::escapeXml(v, true) + QLatin1Char('"'); };
    const Style &st = n.style;
    if (!isLine) {
        attr(QStringLiteral("fill"), paintSvg(st.fill, n.id, true));
        if (st.fill.kind != Paint::None && st.fill.opacity < 1) attr(QStringLiteral("fill-opacity"), formatNumber(st.fill.opacity));
        if (st.fillRule == Qt::OddEvenFill) attr(QStringLiteral("fill-rule"), QStringLiteral("evenodd"));
    }
    // An unpainted stroke still keeps its settings (SVG allows stroke-width
    // and friends beside stroke="none"), so turning it back on restores them.
    const StrokeStyle &ss = st.stroke;
    const bool strokeSettings = ss.width != 1.0 || ss.cap != Qt::FlatCap || ss.join != Qt::MiterJoin || ss.miter != 4.0 || !ss.dash.isEmpty() || ss.hasMarkers() || ss.variable();
    if (ss.paint.kind != Paint::None || isLine || strokeSettings) s += strokeAttrsFor(ss, paintSvg(ss.paint, n.id, false));
    if (st.strokeBelow && !isLine) attr(QStringLiteral("paint-order"), QStringLiteral("stroke"));
    if (!st.fill.pdfSource.isEmpty()) attr(QStringLiteral("omavector:fill-source"),st.fill.pdfSource);
    if (!st.stroke.paint.pdfSource.isEmpty()) attr(QStringLiteral("omavector:stroke-source"),st.stroke.paint.pdfSource);
    if (!st.fill.printData().isEmpty()) attr(QStringLiteral("omavector:fill-print"),st.fill.printData());
    if (!st.stroke.paint.printData().isEmpty()) attr(QStringLiteral("omavector:stroke-print"),st.stroke.paint.printData());
    if (st.fill.kind == Paint::Color && !st.fill.global.isEmpty()) attr(QStringLiteral("omavector:fill-global"), st.fill.global);
    if (st.stroke.paint.kind == Paint::Color && !st.stroke.paint.global.isEmpty()) attr(QStringLiteral("omavector:stroke-global"), st.stroke.paint.global);
    if (st.opacity < 1) attr(QStringLiteral("opacity"), formatNumber(st.opacity));
    if (!st.blend.isEmpty()) attr(QStringLiteral("style"), QStringLiteral("mix-blend-mode:") + st.blend);
    if (isText) {
        const TextData &t = n.text;
        attr(QStringLiteral("font-family"), t.family);
        attr(QStringLiteral("font-size"), formatNumber(t.size));
        if (t.weight != 400) attr(QStringLiteral("font-weight"), QString::number(t.weight));
        if (t.italic) attr(QStringLiteral("font-style"), QStringLiteral("italic"));
        // Area text positions every line itself, so the anchor stays start.
        if (t.kind != TextData::Area && t.anchor != QLatin1String("start")) attr(QStringLiteral("text-anchor"), t.anchor);
        if (t.letterSpacing != 0) attr(QStringLiteral("letter-spacing"), formatNumber(t.letterSpacing));
        if (t.wordSpacing != 0) attr(QStringLiteral("word-spacing"), formatNumber(t.wordSpacing));
        if (t.lineHeight > 0) attr(QStringLiteral("line-height"),
            (t.kind == TextData::Point && t.text.contains(QLatin1Char('\n'))
                ? QString::number(t.lineHeight, 'g', 17) : formatNumber(t.lineHeight)) + QStringLiteral("px"));
        if (t.kind == TextData::OnPath && t.pathSpacing != 0) attr(QStringLiteral("omavector:path-spacing"), formatNumber(t.pathSpacing));
        if (t.firstBaselineMode>=0 || t.firstBaselineMin>0)
            attr(QStringLiteral("omavector:first-baseline"), QStringLiteral("%1 %2").arg(t.firstBaselineMode).arg(formatNumber(t.firstBaselineMin)));
        if (t.baselineShift != 0) attr(QStringLiteral("baseline-shift"), formatNumber(t.baselineShift));
        if (!t.decoration.isEmpty()) attr(QStringLiteral("text-decoration"), t.decoration);
        if (!t.transformCase.isEmpty()) attr(QStringLiteral("text-transform"), t.transformCase);
        if (!t.features.isEmpty()) {
            QStringList parts; for (auto it = t.features.cbegin(); it != t.features.cend(); ++it) parts << QStringLiteral("\"%1\" %2").arg(it.key()).arg(it.value());
            attr(QStringLiteral("font-feature-settings"), parts.join(QLatin1String(", ")));
        }
        if (!t.axes.isEmpty()) {
            QStringList parts; for (auto it = t.axes.cbegin(); it != t.axes.cend(); ++it) parts << QStringLiteral("\"%1\" %2").arg(it.key(), formatNumber(it.value()));
            attr(QStringLiteral("font-variation-settings"), parts.join(QLatin1String(", ")));
        }
        if (!t.language.isEmpty()) attr(QStringLiteral("xml:lang"), t.language);
        if (!t.embeddedFonts.isEmpty()) attr(QStringLiteral("omavector:embedded-fonts"), EmbeddedFont::encode(t.embeddedFonts,s_fontPrograms));
        // A case transform that changes the length (ß → SS) makes the written
        // lines display characters, so the source travels separately too.
        if (extendedTextStory(t) || t.kind == TextData::Area || (t.kind == TextData::Point && t.text.contains(QLatin1Char('\n')))
            || t.text.contains(QLatin1Char('\t')) || !t.paragraphTabs.isEmpty()
            || TextLayout::displayText(t).size() != t.text.size()) {
            attr(QStringLiteral("omavector:story"), SvgIo::textStoryData(t));
        }
        if (t.kind == TextData::Area) {
            attr(QStringLiteral("omavector:kind"), QStringLiteral("area"));
            attr(QStringLiteral("omavector:area"), QStringLiteral("%1 %2 %3 %4").arg(formatNumber(t.box.x()), formatNumber(t.box.y()), formatNumber(t.box.width()), formatNumber(t.box.height())));
            if (t.align != QLatin1String("left")) attr(QStringLiteral("omavector:align"), t.align);
        }
        if (t.scaleX != 100 || t.scaleY != 100) attr(QStringLiteral("omavector:scale"), QStringLiteral("%1 %2").arg(formatNumber(t.scaleX), formatNumber(t.scaleY)));
        if (t.indentLeft != 0 || t.indentRight != 0 || t.indentFirst != 0) attr(QStringLiteral("omavector:indent"), QStringLiteral("%1 %2 %3").arg(formatNumber(t.indentLeft), formatNumber(t.indentRight), formatNumber(t.indentFirst)));
        if (t.spaceBefore != 0 || t.spaceAfter != 0) attr(QStringLiteral("omavector:space"), QStringLiteral("%1 %2").arg(formatNumber(t.spaceBefore), formatNumber(t.spaceAfter)));
        if (t.hyphenate) attr(QStringLiteral("omavector:hyphenate"), QStringLiteral("true"));
        if (!t.tabs.isEmpty()) { QStringList stops; for (const TabStop &ts : t.tabs) stops << ts.toString(); attr(QStringLiteral("omavector:tabs"), stops.join(QLatin1Char(';'))); }
        const bool originalDefault = !n.innerXml.isEmpty() && n.extraAttrs.value(QStringLiteral("__textsig")) == t.signature()
            && n.extraAttrs.value(QStringLiteral("__preserveSpace")) == QLatin1String("false");
        if (!originalDefault && (t.kind == TextData::Area || t.text.contains(QLatin1Char('\t')) || t.text.contains(QLatin1String("  "))
            || t.text.startsWith(QLatin1Char(' ')) || t.text.endsWith(QLatin1Char(' '))
            || n.extraAttrs.value(QStringLiteral("__preserveSpace")) == QLatin1String("true")))
            attr(QStringLiteral("xml:space"), QStringLiteral("preserve"));
        else attr(QStringLiteral("xml:space"), QStringLiteral("default"));
        if (t.vertical) attr(QStringLiteral("omavector:vertical"), QStringLiteral("true"));
        if (t.ignoreTextWrap) attr(QStringLiteral("omavector:ignore-text-wrap"), QStringLiteral("true"));
        if (t.columns > 1) {
            attr(QStringLiteral("omavector:columns"), QString::number(t.columns));
            if (std::abs(t.columnGutter - 16.0) > 1e-6)
                attr(QStringLiteral("omavector:column-gutter"), formatNumber(t.columnGutter));
        }
        if (t.autoSize) attr(QStringLiteral("omavector:auto-size"), QStringLiteral("true"));
        if (!t.direction.isEmpty()) { attr(QStringLiteral("direction"), t.direction); attr(QStringLiteral("omavector:direction"), t.direction); }
        if (!t.linkNext.isEmpty()) attr(QStringLiteral("omavector:link-next"), t.linkNext);
        if (!t.linkPrev.isEmpty()) attr(QStringLiteral("omavector:link-prev"), t.linkPrev);
    }
    return s;
}

QString formattedTextXml(const TextData &t, const QString &chars, const std::function<int(int)> &sourceAt) {
    if (!t.hasRuns()) return SvgIo::escapeXml(chars);
    QString out;
    // Formatted stretches become their own tspans, with real SVG attributes.
    int pos = 0;
    while (pos < chars.size()) {
        const QVariantMap props = t.propsAt(sourceAt(pos));
        int segEnd = pos + 1;
        while (segEnd < chars.size() && t.propsAt(sourceAt(segEnd)) == props) ++segEnd;
        const QString seg = SvgIo::escapeXml(chars.mid(pos, segEnd - pos));
        if (props.isEmpty()) out += seg;
        else {
            QString s = QStringLiteral("<tspan");
            auto at = [&](const QString &k, const QString &v) { s += QLatin1Char(' ') + k + QStringLiteral("=\"") + SvgIo::escapeXml(v, true) + QLatin1Char('"'); };
            if (props.contains(QStringLiteral("family"))) at(QStringLiteral("font-family"), props.value(QStringLiteral("family")).toString());
            if (props.contains(QStringLiteral("size"))) at(QStringLiteral("font-size"), formatNumber(props.value(QStringLiteral("size")).toDouble()));
            if (props.contains(QStringLiteral("weight"))) at(QStringLiteral("font-weight"), QString::number(props.value(QStringLiteral("weight")).toInt()));
            if (props.contains(QStringLiteral("italic"))) at(QStringLiteral("font-style"), props.value(QStringLiteral("italic")).toBool() ? QStringLiteral("italic") : QStringLiteral("normal"));
            if(props.contains(QStringLiteral("features"))) {
                // CSS replaces the complete feature-settings property, so
                // include inherited settings alongside this run's overrides.
                const auto features=t.featuresFor(props);QStringList values;
                for(auto it=features.cbegin();it!=features.cend();++it)values << QStringLiteral("'%1' %2").arg(it.key()).arg(it.value());
                at(QStringLiteral("font-feature-settings"),values.isEmpty()?QStringLiteral("normal"):values.join(QLatin1String(", ")));
            }
            if (props.contains(QStringLiteral("fill"))) at(QStringLiteral("fill"), props.value(QStringLiteral("fill")).toString());
            if (props.contains(QStringLiteral("fillSource"))) at(QStringLiteral("omavector:fill-source"), props.value(QStringLiteral("fillSource")).toString());
            if (props.contains(QStringLiteral("tracking"))) at(QStringLiteral("letter-spacing"), formatNumber(props.value(QStringLiteral("tracking")).toDouble()));
            if (props.contains(QStringLiteral("baselineShift"))) at(QStringLiteral("baseline-shift"), formatNumber(props.value(QStringLiteral("baselineShift")).toDouble()));
            if (props.contains(QStringLiteral("decoration"))) at(QStringLiteral("text-decoration"), props.value(QStringLiteral("decoration")).toString());
            if (props.contains(QStringLiteral("dx"))) at(QStringLiteral("omavector:dx"), formatNumber(props.value(QStringLiteral("dx")).toDouble()));
            if (props.contains(QStringLiteral("dy"))) at(QStringLiteral("omavector:dy"), formatNumber(props.value(QStringLiteral("dy")).toDouble()));
            if (props.contains(QStringLiteral("glyphScale"))) at(QStringLiteral("omavector:scale"), formatNumber(props.value(QStringLiteral("glyphScale")).toDouble(), 4));
            if (props.contains(QStringLiteral("glyphRotate"))) at(QStringLiteral("omavector:rotate"), formatNumber(props.value(QStringLiteral("glyphRotate")).toDouble()));
            out += s + QLatin1Char('>') + seg + QStringLiteral("</tspan>");
        }
        pos = segEnd;
    }
    return out;
}

// The story as SVG content: plain characters for one line, a <tspan> per
// laid-out line otherwise (so any renderer shows the same lines, area text
// included — the hard breaks are marked so the paragraphs come back), and
// <textPath> for text on a path.
QString textStoryXml(const Node *n) {
    const Node *head = n;
    int guard = 0;
    while (n->document() && head->text.kind == TextData::Area && !head->text.linkPrev.isEmpty() && guard++ < 64) {
        const Node *previous = n->document()->find(head->text.linkPrev);
        if (!previous || previous->type != NodeType::Text) break;
        head = previous;
    }
    const TextData &t = head->text;
    // A small rounding error in leading accumulates down a point story.
    // Keep its visible fallback baselines as precise as the editable value.
    std::optional<ScopedFullPrecision> multilinePrecision;
    if (t.kind == TextData::Point && (extendedTextStory(t) || t.text.contains(QLatin1Char('\n')))) multilinePrecision.emplace();
    if (t.kind == TextData::OnPath) {
        QString so = formatNumber(std::clamp<qreal>(t.startOffset, 0, 1) * 100, 3) + QLatin1Char('%');
        return QStringLiteral("<textPath href=\"#%1\" startOffset=\"%2\">%3</textPath>").arg(SvgIo::escapeXml(t.pathRef, true), so, formattedTextXml(t, QString(t.text).replace(QLatin1Char('\n'), QLatin1Char(' ')), [](int pos) { return pos; }));
    }
    if (t.kind == TextData::Point && !extendedTextStory(t) && t.indentLeft == 0 && t.indentRight == 0 && t.indentFirst == 0
        && !t.text.contains(QLatin1Char('\n')) && !t.text.contains(QLatin1Char('\t')) && !t.hasRuns()) return SvgIo::escapeXml(t.text);
    const TextLayoutResult lay = n->textLayout();
    // The characters written are the story's own, not the case-transformed
    // ones the layout shows (text-transform does that on the way back in).
    const bool sameLength = TextLayout::displayText(t).size() == t.text.size();
    QString out;
    for (const TextLine &line : lay.lines) {
        // Point text keeps its anchor, so the x written is the anchor point.
        const bool positionedPoint = t.kind == TextData::Point && (extendedTextStory(t) || t.indentLeft != 0 || t.indentRight != 0 || t.indentFirst != 0);
        const qreal x = t.kind == TextData::Area || positionedPoint ? line.origin.x() : t.pos.x();
        out += QStringLiteral("<tspan x=\"%1\" y=\"%2\"").arg(formatNumber(x), formatNumber(line.origin.y() + t.baselineShift));
        if (positionedPoint) out += QStringLiteral(" text-anchor=\"start\"");
        if (head != n) {
            // The frame's own stored style stays editable; its visible story
            // uses the head's type settings in other SVG viewers too.
            auto at = [&](const QString &key, const QString &value) { out += QLatin1Char(' ') + key + QStringLiteral("=\"") + SvgIo::escapeXml(value, true) + QLatin1Char('"'); };
            at(QStringLiteral("font-family"), t.family);
            at(QStringLiteral("font-size"), formatNumber(t.size));
            at(QStringLiteral("font-weight"), QString::number(t.weight));
            at(QStringLiteral("font-style"), t.italic ? QStringLiteral("italic") : QStringLiteral("normal"));
            at(QStringLiteral("letter-spacing"), formatNumber(t.letterSpacing));
            at(QStringLiteral("word-spacing"), formatNumber(t.wordSpacing));
            at(QStringLiteral("baseline-shift"), formatNumber(t.baselineShift));
            at(QStringLiteral("text-decoration"), t.decoration.isEmpty() ? QStringLiteral("none") : t.decoration);
            at(QStringLiteral("text-transform"), t.transformCase.isEmpty() ? QStringLiteral("none") : t.transformCase);
            QStringList features, axes;
            for (auto it = t.features.cbegin(); it != t.features.cend(); ++it) features << QStringLiteral("\"%1\" %2").arg(it.key()).arg(it.value());
            for (auto it = t.axes.cbegin(); it != t.axes.cend(); ++it) axes << QStringLiteral("\"%1\" %2").arg(it.key(), formatNumber(it.value()));
            at(QStringLiteral("font-feature-settings"), features.isEmpty() ? QStringLiteral("normal") : features.join(QLatin1String(", ")));
            at(QStringLiteral("font-variation-settings"), axes.isEmpty() ? QStringLiteral("normal") : axes.join(QLatin1String(", ")));
        }
        if (line.hardBreak && (t.kind == TextData::Area || (t.kind == TextData::Point && line.start>0)))
            out += QStringLiteral(" omavector:br=\"1\"");
        else if (line.start > 0 && t.text.at(line.start - 1) == QChar(0x2028))
            out += QStringLiteral(" omavector:br=\"2\"");
        auto sourceAt = [&](int pos) { return line.sourceIndices.isEmpty() ? line.start + pos : line.sourceIndices.value(pos, line.start); };
        QString chars;
        if (sameLength && !line.sourceIndices.isEmpty()) {
            for (int i = 0; i < line.sourceIndices.size(); ++i)
                chars += line.discretionaryHyphen && i + 1 == line.sourceIndices.size() ? QLatin1Char('-') : t.text.at(sourceAt(i));
        } else chars = sameLength ? t.text.mid(line.start, line.text.size()) : line.text;
        out += QLatin1Char('>');
        auto appendFormatted = [&](const QString &chars, int offset) {
            out += offset >= 0 && (sameLength || !line.sourceIndices.isEmpty())
                ? formattedTextXml(t, chars, [&](int pos) { return sourceAt(offset + pos); }) : SvgIo::escapeXml(chars);
        };
        if (line.tabSpans.isEmpty()) appendFormatted(chars, 0);
        else for (const TextTabSpan &span : line.tabSpans) {
            out += QStringLiteral("<tspan x=\"%1\" y=\"%2\" text-anchor=\"start\">").arg(formatNumber(span.origin.x()), formatNumber(span.origin.y() + t.baselineShift));
            appendFormatted(span.start < 0 ? span.text : chars.mid(span.start, span.text.size()), span.start);
            out += QStringLiteral("</tspan>");
        }
        out += QStringLiteral("</tspan>");
    }
    // Area overflow is held in omavector:story; only visible frame lines
    // belong in the rendered SVG fallback, including continuation frames.
    return out;
}

void writeNode(QString &out, const Node *n, int indent) {
    // Text follows the exact baseline, including shape parameters and its
    // transform. Rounding these on save can move glyphs along curved paths.
    // A multiline point story must retain its base character metrics as well
    // as its run metadata. Rounding tracking here can make a saved story
    // ineligible for native text export when the SVG is reopened.
    std::optional<ScopedFullPrecision> baselinePrecision;
    if(s_textBaselines.contains(n->id)
        || (n->type == NodeType::Text && n->text.kind == TextData::Point
            && (extendedTextStory(n->text) || n->text.text.contains(QLatin1Char('\n')))))baselinePrecision.emplace();
    const QString pad(indent * 2, QLatin1Char(' '));
    auto attr = [](const QString &k, const QString &v) { return QLatin1Char(' ') + k + QStringLiteral("=\"") + SvgIo::escapeXml(v, true) + QLatin1Char('"'); };
    static thread_local bool nativePuppet=false;
    static thread_local bool nativeBoundary=false;
    static thread_local bool nativeCharacterScale=false;
    if(!nativeBoundary && n->livePaintSource>0 && n->paintPath()!=n->localPath()) {
        QString source;{QScopedValueRollback<bool> guard(nativeBoundary,true);writeNode(source,n,0);}
        auto rendered=n->clone();rendered->type=NodeType::Path;rendered->path=PathData::fromPainterPath(n->paintPath());rendered->livePaintSource=0;
        out+=pad+QStringLiteral("<g")+attr(QStringLiteral("omavector:live-boundary"),QString::fromLatin1(source.toUtf8().toBase64()))+QStringLiteral(">\n");
        writeNode(out,rendered.get(),indent+1);out+=pad+QStringLiteral("</g>\n");return;
    }
    // A live envelope bends the outline only inside OmaVector; plain viewers
    // get the bent path, and the untouched original rides along to reopen.
    bool puppet=false, envelope=false;
    if (!nativePuppet && (n->hasOwnStyle() || n->isContainer()) && !n->isUse())
        for (const Effect &e:n->style.effects) {
            if (e.type==QLatin1String("puppet") && e.enabled && PuppetWarp::fromParameters(e.params).isValid()) puppet=true;
            if (e.type==QLatin1String("envelope") && e.enabled && n->hasOwnStyle() && Effects::envelopeMesh(e).isValid()) envelope=true;
        }
    if (puppet || envelope) {
        QString source;
        { QScopedValueRollback<bool> guard(nativePuppet,true); writeNode(source,n,0); }
        auto posed=PuppetScene::needsScene(n)?PuppetScene::posed(n):n->clone();
        if(!PuppetScene::needsScene(n)) {
            posed->type=NodeType::Path; posed->compound.clear(); posed->children.clear();
            posed->path=PathData::fromPainterPath(n->paintPath()); posed->text=TextData(); posed->innerXml.clear();
            if (n->type==NodeType::Line) posed->style.fill=Paint::none();
            for (int i=posed->style.effects.size()-1;i>=0;--i) if (Effects::isPath(posed->style.effects[i].type)) posed->style.effects.removeAt(i);
        }
        out+=pad+QStringLiteral("<g")+attr(puppet?QStringLiteral("omavector:puppet-source"):QStringLiteral("omavector:envelope-source"),QString::fromLatin1(source.toUtf8().toBase64()))+QStringLiteral(">\n");
        writeNode(out,posed.get(),indent+1);
        out+=pad+QStringLiteral("</g>\n"); return;
    }
    const bool scaledText=n->type==NodeType::Text && n->text.usesReferencePointLayout() && !nativeCharacterScale;
    const bool scaledAppearance=scaledText && (!n->style.effects.isEmpty() || !n->style.fillEffects.isEmpty()
        || !n->style.strokeEffects.isEmpty() || !n->style.extras.isEmpty() || n->brush.isValid()
        || n->style.stroke.variable() || n->style.stroke.hasMarkers() || n->style.fill.isMesh() || n->style.stroke.paint.isMesh()
        || n->style.fill.isFreeform() || n->style.stroke.paint.isFreeform());
    const auto vectorPaint=[](const Paint &paint){return !paint.isMesh() && !paint.isFreeform();};
    bool scaledRaster=scaledAppearance && (n->brush.isValid() || !n->clipRef.isEmpty() || !n->maskRef.isEmpty()
        || !n->extraAttrs.value(QStringLiteral("filter")).isEmpty()
        || n->extraAttrs.value(QStringLiteral("style")).contains(QRegularExpression(QStringLiteral("(?:^|;)\\s*filter\\s*:"),QRegularExpression::CaseInsensitiveOption))
        || Effects::anyRaster(n->style.effects) || Effects::anyRaster(n->style.fillEffects) || Effects::anyRaster(n->style.strokeEffects)
        || !vectorPaint(n->style.fill) || !vectorPaint(n->style.stroke.paint));
    if(scaledAppearance)for(const AppearanceItem &row:n->style.extras)
        if(row.enabled && (Effects::anyRaster(row.effects) || !vectorPaint(row.activePaint())))scaledRaster=true;
    QString extra;
    const Node *paintedBoundary=nullptr;
    if(n->type==NodeType::Use && s_outputDocument)if(const Node *target=s_outputDocument->useTarget(n))
        if(target->parent && target->parent->paintedClipMask()==target)paintedBoundary=target;
    if(paintedBoundary)extra+=attr(QStringLiteral("clip-rule"),paintedBoundary->style.fillRule==Qt::OddEvenFill?QStringLiteral("evenodd"):QStringLiteral("nonzero"));
    for (auto it = n->extraAttrs.cbegin(); it != n->extraAttrs.cend(); ++it) {
        if(paintedBoundary && it.key()==QLatin1String("clip-rule"))continue;
        if (it.key().startsWith(QLatin1String("__"))) continue;
        if(scaledRaster && it.key()==QLatin1String("filter"))continue;
        if(it.key()==QLatin1String("style")) {
            QString value=it.value();
            if(scaledRaster) {
                // The image already contains this filter. Preserve unrelated
                // foreign CSS without filtering the resulting image again.
                QStringList keep;
                for(const QString &declaration:value.split(QLatin1Char(';'),Qt::SkipEmptyParts))
                    if(declaration.section(QLatin1Char(':'),0,0).trimmed().compare(QLatin1String("filter"),Qt::CaseInsensitive)!=0)keep<<declaration;
                value=keep.join(QLatin1Char(';'));
            }
            if(!n->style.blend.isEmpty())value+=QStringLiteral(";mix-blend-mode:")+n->style.blend;
            if(!value.isEmpty())extra+=attr(QStringLiteral("style"),value);
            continue;
        }
        extra += attr(it.key(), it.value());
    }
    if (n->type == NodeType::Unknown) {
        out += pad + QLatin1Char('<') + n->tagName + (n->id.isEmpty() ? QString() : attr(QStringLiteral("id"), n->id)) + extra;
        out += n->innerXml.isEmpty() ? QStringLiteral("/>\n") : QLatin1Char('>') + n->innerXml + QStringLiteral("</") + n->tagName + QStringLiteral(">\n");
        return;
    }
    // An arc of an ellipse is written as the path every reader draws, with
    // the ellipse riding along so it comes back editable.
    QString scaledSource;
    if(scaledText) {
        const QString problem=TextLayout::characterScaleProblem(n->text);
        if(!problem.isEmpty()) throw std::runtime_error((QStringLiteral("Cannot save character-scaled text: ")+problem).toStdString());
        QScopedValueRollback<bool> guard(nativeCharacterScale,true);
        writeNode(scaledSource,n,0);
        if(scaledSource.toUtf8().toBase64().size()>4*1024*1024)
            throw std::runtime_error("Character-scaled text source exceeds the SVG restoration limit");
    }
    const QString tag = scaledText ? QStringLiteral("g") : n->isArc() ? QStringLiteral("path") : svgTagFor(n->type);
    QString s = pad + QLatin1Char('<') + tag + (n->id.isEmpty() ? QString() : attr(QStringLiteral("id"), n->id));
    if (n->type == NodeType::Text && !n->name.isEmpty() && n->name != n->id) s += attr(QStringLiteral("omavector:name"), n->name);
    // Keep imported rotation/scale coefficients when the working copy is
    // saved; rounding them changes every glyph and point in the object.
    if (!n->transform.isIdentity()) s += attr(QStringLiteral("transform"), SvgIo::transformToSvg(n->transform, 12));
    if (!scaledRaster && !n->clipRef.isEmpty()) s += attr(QStringLiteral("clip-path"), QStringLiteral("url(#%1)").arg(n->clipRef));
    if (!scaledRaster && !n->maskRef.isEmpty()) s += attr(QStringLiteral("mask"), QStringLiteral("url(#%1)").arg(n->maskRef));
    if (!scaledRaster && s_filters && s_filters->byNode.contains(n->id)) s += attr(QStringLiteral("filter"), QStringLiteral("url(#%1)").arg(s_filters->byNode.value(n->id)));
    if (!n->visible) s += attr(QStringLiteral("display"), QStringLiteral("none"));
    if (n->type == NodeType::Layer) {
        s += attr(QStringLiteral("omavector:layer"), QStringLiteral("true"));
        if (s_inkscapeLayers && !n->extraAttrs.contains(QStringLiteral("inkscape:groupmode"))) s += attr(QStringLiteral("inkscape:groupmode"), QStringLiteral("layer"));
        if (s_inkscapeLayers && !n->name.isEmpty() && !n->extraAttrs.contains(QStringLiteral("inkscape:label"))) s += attr(QStringLiteral("inkscape:label"), n->name);
        if (n->locked) s += attr(QStringLiteral("omavector:locked"), QStringLiteral("true"));
    } else if (n->locked) s += attr(QStringLiteral("omavector:locked"), QStringLiteral("true"));
    if (n->isCompound()) s += attr(QStringLiteral("omavector:compound"), n->compound);
    if (n->isLivePaint()) s += attr(QStringLiteral("omavector:live-paint"), formatNumber(n->livePaintGap));
    if (n->livePaintSource > 0) s += attr(QStringLiteral("omavector:live-source"), QString::number(n->livePaintSource));
    if (!n->livePaintFace.isEmpty()) s += attr(QStringLiteral("omavector:live-face"), n->livePaintFace) + attr(QStringLiteral("omavector:live-order"), QString::number(n->livePaintOrder));
    if (n->brush.isValid()) s += attr(QStringLiteral("omavector:brush"), n->brush.toString());
    if (n->isRepeat()) s += attr(QStringLiteral("omavector:repeat"), LiveRepeat::encode(n->repeat));
    if (n->isLiveBlend()) {
        s += attr(QStringLiteral("omavector:blend"), LiveBlend::encode(n->blendSpec));
        if (!n->blendSpec.spine.isEmpty()) s += attr(QStringLiteral("omavector:blend-spine"), n->blendSpec.spine.toSvg());
    }
    if (n->isIntertwine()) {
        QStringList enc;
        for (const IntertwineZone &z : n->intertwine.zones)
            enc << QStringLiteral("%1,%2,%3,%4,%5").arg(formatNumber(z.region.x()), formatNumber(z.region.y()), formatNumber(z.region.width()), formatNumber(z.region.height()), z.frontChildId);
        s += attr(QStringLiteral("omavector:intertwine"), enc.isEmpty() ? QStringLiteral("1") : enc.join(QLatin1Char(';')));
    }
    if (n->textWrap) {
        s += attr(QStringLiteral("omavector:text-wrap"), QStringLiteral("true"));
        if (std::abs(n->textWrapOffset - 6.0) > 1e-6)
            s += attr(QStringLiteral("omavector:text-wrap-offset"), formatNumber(n->textWrapOffset));
    }
    if (n->isGuide) s += attr(QStringLiteral("omavector:guide-path"), QStringLiteral("true"));
    if (!n->variableBinding.isEmpty()) s += attr(QStringLiteral("omavector:var-bind"), n->variableBinding);
    switch (n->type) {
    case NodeType::Rect:
        s += attr(QStringLiteral("x"), formatNumber(n->rect.x())) + attr(QStringLiteral("y"), formatNumber(n->rect.y())) + attr(QStringLiteral("width"), formatNumber(n->rect.width())) + attr(QStringLiteral("height"), formatNumber(n->rect.height()));
        if (n->rx > 0) s += attr(QStringLiteral("rx"), formatNumber(n->rx));
        if (n->ry > 0 && n->ry != n->rx) s += attr(QStringLiteral("ry"), formatNumber(n->ry));
        if (n->hasCustomCorners()) {
            const qreal uni = n->rx > 0 ? n->rx : n->ry;
            const bool anyArr = n->cornerRadii[0] > 1e-6 || n->cornerRadii[1] > 1e-6 || n->cornerRadii[2] > 1e-6 || n->cornerRadii[3] > 1e-6;
            const std::array<qreal, 4> rads = anyArr ? n->cornerRadii : std::array<qreal, 4>{uni, uni, uni, uni};
            s += attr(QStringLiteral("omavector:rect-corners"), LiveCorners::encodeRectCorners(rads, n->cornerStyle));
        }
        break;
    case NodeType::Image: {
        const QString fallback = portableImage(n->href);
        QString href = fallback.isEmpty() ? n->href : fallback;
        if (s_outputDocument && fallback.isEmpty()) {
            const QString local = s_outputDocument->imagePath(href);
            if (!local.isEmpty() && ((s_outputPath.isEmpty() && !s_outputDocument->assetBaseDir.isEmpty()) || (!s_outputPath.isEmpty() && QFileInfo(s_outputPath).absolutePath() != s_outputDocument->resourceBaseDir())))
                href = QString::fromLatin1(QUrl::toPercentEncoding(s_outputPath.isEmpty() ? local : QDir(QFileInfo(s_outputPath).absolutePath()).relativeFilePath(local), "/"));
        }
        s += attr(QStringLiteral("x"), formatNumber(n->rect.x())) + attr(QStringLiteral("y"), formatNumber(n->rect.y())) + attr(QStringLiteral("width"), formatNumber(n->rect.width())) + attr(QStringLiteral("height"), formatNumber(n->rect.height()));
        // The SVG 1.1 spelling: Illustrator shows no picture for a bare href,
        // and every reader of the newer one still accepts this.
        s += attr(QStringLiteral("xlink:href"), href);
        if (!fallback.isEmpty()) s += attr(QStringLiteral("omavector:linear-source"), n->href) + attr(QStringLiteral("omavector:linear-fallback-hash"), imageHash(fallback));
        if (!n->aspect.isEmpty()) s += attr(QStringLiteral("preserveAspectRatio"), n->aspect);
        break;
    }
    case NodeType::Ellipse:
        if (n->isArc()) {
            s += attr(QStringLiteral("d"), PathData::fromPainterPath(n->localPath()).toSvg())
               + attr(QStringLiteral("omavector:cx"), formatNumber(n->rect.center().x())) + attr(QStringLiteral("omavector:cy"), formatNumber(n->rect.center().y()))
               + attr(QStringLiteral("omavector:rx"), formatNumber(n->rect.width() / 2)) + attr(QStringLiteral("omavector:ry"), formatNumber(n->rect.height() / 2))
               + attr(QStringLiteral("omavector:arc-start"), formatNumber(n->arcStart)) + attr(QStringLiteral("omavector:arc-end"), formatNumber(n->arcEnd));
            if (!n->arcKind.isEmpty() && n->arcKind != QLatin1String("slice")) s += attr(QStringLiteral("omavector:arc-kind"), n->arcKind);
        } else
        s += attr(QStringLiteral("cx"), formatNumber(n->rect.center().x())) + attr(QStringLiteral("cy"), formatNumber(n->rect.center().y())) + attr(QStringLiteral("rx"), formatNumber(n->rect.width() / 2)) + attr(QStringLiteral("ry"), formatNumber(n->rect.height() / 2));
        break;
    case NodeType::Line:
        s += attr(QStringLiteral("x1"), formatNumber(n->p1.x())) + attr(QStringLiteral("y1"), formatNumber(n->p1.y())) + attr(QStringLiteral("x2"), formatNumber(n->p2.x())) + attr(QStringLiteral("y2"), formatNumber(n->p2.y()));
        break;
    case NodeType::Path: {
        // Saving must preserve the editable anchors, including accumulated
        // relative coordinates. Decimal rounding can move antialiased edges
        // even when the displacement is too small to see in the node editor.
        ScopedFullPrecision geometryPrecision;
        if (n->livePaintFace.isEmpty() && n->path.hasLiveCorners()) {
            s += attr(QStringLiteral("d"), PathData::fromPainterPath(n->path.toPainterPath()).toSvg());
            s += attr(QStringLiteral("omavector:corner-source-d"), n->path.toSvg());
            s += attr(QStringLiteral("omavector:corners"), n->path.cornersData());
        } else {
            s += attr(QStringLiteral("d"), n->livePaintFace.isEmpty() ? n->path.toSvg() : PathData::fromPainterPath(n->localPath()).toSvg());
        }
        if (n->livePaintFace.isEmpty()) {
            const QString names = n->path.subpathNamesData();
            if (!names.isEmpty()) s += attr(QStringLiteral("omavector:subpath-names"), names);
        }
        break;
    }
    case NodeType::Text:
        if(scaledText) break;
        if(!n->text.svgPositions.contains("x"))s += attr("x",formatNumber(n->text.pos.x()));
        if(!n->text.svgPositions.contains("y"))s += attr("y",formatNumber(n->text.pos.y()));
        for(auto it=n->text.svgPositions.cbegin();it!=n->text.svgPositions.cend();++it) {
            QStringList values;for(qreal value:it.value())values<<formatNumber(value,6);
            s += attr(it.key(),values.join(' '));
        }
        break;
    case NodeType::Use:
        s += attr(QStringLiteral("href"), n->symbolRef.isEmpty() ? n->href : QLatin1Char('#') + n->symbolRef);
        // Illustrator requires the SVG 1.1 spelling for <use>.
        // Keep SVG 2 href as well so both readers resolve the same symbol.
        s += attr(QStringLiteral("xlink:href"), n->symbolRef.isEmpty() ? n->href : QLatin1Char('#') + n->symbolRef);
        if (n->rect.x() != 0 || n->rect.y() != 0) s += attr(QStringLiteral("x"), formatNumber(n->rect.x())) + attr(QStringLiteral("y"), formatNumber(n->rect.y()));
        if (n->rect.width() > 0 && n->rect.height() > 0) s += attr(QStringLiteral("width"), formatNumber(n->rect.width())) + attr(QStringLiteral("height"), formatNumber(n->rect.height()));
        if (n->rect.x() == 0 && n->rect.y() == 0 && !(n->rect.width() > 0 && n->rect.height() > 0) && !n->symbolRef.isEmpty() && s_outputDocument) {
            const auto symbol = s_outputDocument->symbols.constFind(n->symbolRef);
            if (symbol != s_outputDocument->symbols.constEnd())
                if (const QRectF box = autoSymbolBox(*symbol); box.isValid())
                    s += attr(QStringLiteral("x"), formatNumber(box.x())) + attr(QStringLiteral("y"), formatNumber(box.y()))
                       + attr(QStringLiteral("width"), formatNumber(box.width())) + attr(QStringLiteral("height"), formatNumber(box.height()))
                       + attr(QStringLiteral("omavector:symbol-box"), QStringLiteral("auto"));
        }
        if (n->tint.isValid() && n->tintAmount > 0) s += attr(QStringLiteral("omavector:tint"), n->tint.name(QColor::HexRgb).toUpper()) + attr(QStringLiteral("omavector:tint-amount"), formatNumber(n->tintAmount));
        if (!n->overrides.isEmpty()) {
            QStringList parts;
            for (auto it = n->overrides.cbegin(); it != n->overrides.cend(); ++it) {
                if (it->empty()) continue;
                QStringList kv;
                if (it->fill) { kv << QStringLiteral("fill=") + paintSvg(*it->fill,n->id+QStringLiteral("|part:")+it.key(),true); if(!it->fill->pdfSource.isEmpty()) kv<<QStringLiteral("fill-source=")+it->fill->pdfSource; if(!it->fill->printData().isEmpty()) kv<<QStringLiteral("fill-print=")+it->fill->printData(); if (it->fill->kind != Paint::None && it->fill->opacity < 1) kv << QStringLiteral("fill-opacity=") + formatNumber(it->fill->opacity); }
                if (it->stroke) { kv << QStringLiteral("stroke=") + paintSvg(*it->stroke,n->id+QStringLiteral("|part:")+it.key(),false); if(!it->stroke->pdfSource.isEmpty()) kv<<QStringLiteral("stroke-source=")+it->stroke->pdfSource; if(!it->stroke->printData().isEmpty()) kv<<QStringLiteral("stroke-print=")+it->stroke->printData(); if (it->stroke->kind != Paint::None && it->stroke->opacity < 1) kv << QStringLiteral("stroke-opacity=") + formatNumber(it->stroke->opacity); }
                parts << it.key() + QLatin1Char('{') + kv.join(QLatin1Char(';')) + QLatin1Char('}');
            }
            if (!parts.isEmpty()) s += attr(QStringLiteral("omavector:overrides"), parts.join(QLatin1Char(' ')));
        }
        break;
    default: break;
    }
    if (n->hasOwnStyle() && !scaledText) s += styleAttrs(*n, n->type == NodeType::Line, n->type == NodeType::Text);
    else {
        // Containers and instances: only what applies to the composite.
        if (n->style.opacity < 1) s += attr(QStringLiteral("opacity"), formatNumber(n->style.opacity));
        if (!n->style.blend.isEmpty() && !n->extraAttrs.contains(QStringLiteral("style"))) s += attr(QStringLiteral("style"), QStringLiteral("mix-blend-mode:") + n->style.blend);
    }
    s += extra;
    // A layer marked for Inkscape carries its name in inkscape:label instead.
    const bool labelled = s_inkscapeLayers && n->type == NodeType::Layer && !n->extraAttrs.contains(QStringLiteral("inkscape:label"));
    const bool hasTitle = !n->name.isEmpty() && !labelled && n->extraAttrs.value(QStringLiteral("inkscape:label")) != n->name;
    const QString stack = appearanceXml(n->style, n->id, indent + 1);
    if(scaledText) {
        s+=attr(QStringLiteral("omavector:character-scale-source"),QString::fromLatin1(scaledSource.toUtf8().toBase64()));
        out+=s+QStringLiteral(">\n");
        if(hasTitle)out+=pad+QStringLiteral("  <title>")+SvgIo::escapeXml(n->name)+QStringLiteral("</title>\n");
        if(scaledRaster) {
            // The editable source retains the complete appearance stack.
            // A bounded image preserves effects/brushes in ordinary SVG
            // readers, which do not understand the private stack metadata.
            Document emptyDocument;
            const Document &document=s_outputDocument?*s_outputDocument:n->document()?*n->document():emptyDocument;
            qint64 emittedPixels=0;
            const auto raster=[&](std::unique_ptr<Node> source,const QString &blend) {
            source->transform={};source->style.opacity=1;source->style.blend.clear();source->visible=true;
            Node holder(NodeType::Group);holder.owner=const_cast<Document *>(&document);holder.appendChild(std::move(source));
            QRectF bounds=SceneRenderer::visualLocalBounds(holder.child(0)).adjusted(-1,-1,1,1);
            if(!std::isfinite(bounds.x()) || !std::isfinite(bounds.y()) || !std::isfinite(bounds.width()*bounds.height()))
                throw std::runtime_error("Character-scaled appearance has non-finite bounds");
            if(bounds.isValid() && !bounds.isEmpty()) {
                const qreal scale=std::min<qreal>(2,std::sqrt(16.*1024*1024/(bounds.width()*bounds.height())));
                const QRect pixels=QTransform::fromScale(scale,scale).mapRect(bounds).toAlignedRect();
                if(pixels.width()>16384 || pixels.height()>16384)throw std::runtime_error("Character-scaled appearance exceeds SVG image size limit");
                emittedPixels+=qint64(pixels.width())*pixels.height();
                if(emittedPixels>64*1024*1024)throw std::runtime_error("Character-scaled appearance exceeds SVG image pixel budget");
                bounds=QRectF(pixels.x()/scale,pixels.y()/scale,pixels.width()/scale,pixels.height()/scale);
                QImage image(pixels.size(),OmaColor::PaintFormat);if(image.isNull())throw std::runtime_error("Cannot allocate SVG text appearance");
                image.fill(Qt::transparent);
                { QPainter painter(&image);RenderOptions options;options.view=QTransform::fromScale(scale,scale);options.view.translate(-bounds.x(),-bounds.y());
                  options.drawArtboards=false;options.checkerboard=false;options.rootOverride=&holder;options.baseDir=document.resourceBaseDir();SceneRenderer::render(painter,document,options); }
                image=OmaColor::output(image,OmaColor::linearSpace(document.colorProfile),"sRGB").convertToFormat(QImage::Format_RGBA64);
                image.setColorSpace(OmaColor::iccSpace("sRGB"));
                QByteArray bytes;QBuffer buffer(&bytes);buffer.open(QIODevice::WriteOnly);if(!image.save(&buffer,"PNG"))throw std::runtime_error("Cannot encode SVG text appearance");
                const QString href=QStringLiteral("data:image/png;base64,")+QString::fromLatin1(bytes.toBase64());
                out+=pad+QStringLiteral("  <image")+attr(QStringLiteral("x"),formatNumber(bounds.x()))+attr(QStringLiteral("y"),formatNumber(bounds.y()))
                    +attr(QStringLiteral("width"),formatNumber(bounds.width()))+attr(QStringLiteral("height"),formatNumber(bounds.height()))
                    +(blend.isEmpty()?QString():attr(QStringLiteral("style"),QStringLiteral("mix-blend-mode:")+blend))
                    +attr(QStringLiteral("preserveAspectRatio"),QStringLiteral("none"))
                    +attr(QStringLiteral("href"),href)+attr(QStringLiteral("xlink:href"),href)+QStringLiteral("/>\n");
            }
            };
            const bool rowBlends=std::any_of(n->style.extras.cbegin(),n->style.extras.cend(),[](const AppearanceItem &row){return row.enabled && !row.blend.isEmpty();});
            const bool isolated=n->style.opacity<1 || !n->style.blend.isEmpty() || !n->clipRef.isEmpty() || !n->maskRef.isEmpty()
                || Effects::anyRaster(n->style.effects) || !n->extraAttrs.value(QStringLiteral("filter")).isEmpty()
                || n->extraAttrs.value(QStringLiteral("isolation"))==QLatin1String("isolate");
            if(rowBlends && !isolated) {
                // These rows blend against preceding document artwork. Keep
                // their order and blend on separate public elements, even
                // when a row needs pixels for its brush or raster effects.
                const auto source=[&] {
                    auto copy=n->clone();
                    copy->style.effects.removeIf([](const Effect &effect){return Effects::isCopies(effect.type);});
                    return copy;
                };
                for(const QTransform &copy:Effects::copyTransforms(n->style.effects,n->paintPath().boundingRect())) {
                    if(!copy.isIdentity())out+=pad+QStringLiteral("  <g")+attr(QStringLiteral("transform"),SvgIo::transformToSvg(copy,17))+QStringLiteral(">\n");
                    auto base=source();base->style.extras.clear();raster(std::move(base),{});
                    for(const AppearanceItem &row:n->style.extras)if(row.enabled) {
                        auto layer=source();layer->style.fill=Paint::none();layer->style.stroke.paint=Paint::none();
                        layer->style.fillEffects.clear();layer->style.strokeEffects.clear();
                        layer->style.extras={row};layer->style.extras[0].blend.clear();
                        raster(std::move(layer),row.blend);
                    }
                    if(!copy.isIdentity())out+=pad+QStringLiteral("  </g>\n");
                }
            } else raster(n->clone(),{});
            out+=pad+QStringLiteral("</g>\n");return;
        }
        const auto layout=n->textLayout();
        const QPainterPath wholePath=n->paintPath();
        const QRectF paintBounds=wholePath.boundingRect();
        QMap<QString,QString> publicPaints;
        const QString paintPrefix=QStringLiteral("omavector-character-scale-")
            +QString::fromLatin1(QCryptographicHash::hash(scaledSource.toUtf8(),QCryptographicHash::Sha256).toHex());
        const auto publicPaint=[&](const Paint &paint,bool fill,int row) {
            const QString original=row<0?paintSvg(paint,n->id,fill):paintSvgExtra(paint,n->id,row);
            const QString key=(fill?QStringLiteral("fill"):QStringLiteral("stroke"))+(row<0?QString():QString::number(row));
            const Document *document=s_outputDocument?s_outputDocument:n->owner;
            if(paint.isPattern() && document && document->patterns.contains(paint.ref)) {
                const auto &definition=document->patterns.value(paint.ref);
                if(!definition.objectBounds && !definition.contentObjectBounds)return original;
                if(publicPaints.contains(key))return publicPaints.value(key);
                const QString id=generatedPaintId(paintPrefix+QLatin1Char('-')+key);
                const QRectF tile=definition.tileRect(paintBounds);
                // Inherit the original content instead of serializing a copy:
                // IDs remain unique, internal references retain their targets,
                // and a pattern using itself cannot recurse in this writer.
                QString derived=QStringLiteral("    <pattern")+attr(QStringLiteral("id"),id)
                    +attr(QStringLiteral("omavector:character-scale-paint"),QStringLiteral("true"))
                    +attr(QStringLiteral("xlink:href"),QLatin1Char('#')+paint.ref)
                    +attr(QStringLiteral("patternUnits"),QStringLiteral("userSpaceOnUse"))
                    +attr(QStringLiteral("patternContentUnits"),QStringLiteral("userSpaceOnUse"))
                    +attr(QStringLiteral("x"),QString::number(tile.x(),'g',17))+attr(QStringLiteral("y"),QString::number(tile.y(),'g',17))
                    +attr(QStringLiteral("width"),QString::number(tile.width(),'g',17))+attr(QStringLiteral("height"),QString::number(tile.height(),'g',17))
                    +attr(QStringLiteral("patternTransform"),SvgIo::transformToSvg(definition.patternTransform*paint.patternTransform,17));
                if(definition.contentObjectBounds && !definition.viewBox.isValid()) {
                    // viewBox maps content into the resolved tile. A zero
                    // origin gives exactly scale(B.width,B.height), with the
                    // tile's x/y supplying the separate brush translation.
                    if(paintBounds.width()<=0 || paintBounds.height()<=0)
                        return QStringLiteral("none");
                    derived+=attr(QStringLiteral("viewBox"),QStringLiteral("0 0 %1 %2")
                        .arg(QString::number(tile.width()/paintBounds.width(),'g',17),QString::number(tile.height()/paintBounds.height(),'g',17)))
                        +attr(QStringLiteral("preserveAspectRatio"),QStringLiteral("none"));
                }
                s_generatedPaintDefs+=derived+QStringLiteral("/>\n");
                const QString result=QStringLiteral("url(#")+id+QLatin1Char(')');publicPaints.insert(key,result);return result;
            }
            if(!paint.objectBounds || (paint.kind!=Paint::Linear && paint.kind!=Paint::Radial)
                || !original.startsWith(QLatin1String("url(#")) || !original.endsWith(QLatin1Char(')')))return original;
            if(publicPaints.contains(key))return publicPaints.value(key);
            const QString id=generatedPaintId(paintPrefix+QLatin1Char('-')+key);
            const QTransform units(std::max<qreal>(paintBounds.width(),1e-6),0,0,
                std::max<qreal>(paintBounds.height(),1e-6),paintBounds.x(),paintBounds.y());
            // A gradient inherited by several paths must use the whole
            // story's bounds, rather than each fragment's smaller bounds.
            s_generatedPaintDefs+=QStringLiteral("    <")+(paint.kind==Paint::Linear?QStringLiteral("linearGradient"):QStringLiteral("radialGradient"))
                +attr(QStringLiteral("id"),id)+attr(QStringLiteral("xlink:href"),original.mid(4,original.size()-5))
                +attr(QStringLiteral("omavector:character-scale-paint"),QStringLiteral("true"))
                +attr(QStringLiteral("gradientUnits"),QStringLiteral("userSpaceOnUse"))
                +attr(QStringLiteral("gradientTransform"),SvgIo::transformToSvg(paint.gradientTransform*units,17))
                +QStringLiteral("/>\n");
            const QString result=QStringLiteral("url(#")+id+QLatin1Char(')');publicPaints.insert(key,result);return result;
        };
        // Every path uses the same final geometry as the renderer. The
        // private source restores one editable story; ordinary SVG readers
        // receive vector outlines rather than incorrectly scaled tspans.
        const auto pathXml=[&](const QPainterPath &path,const Paint &paint,const StrokeStyle *stroke,bool sourceFill,int row,const QString &blend) {
            if(path.isEmpty() || paint.kind==Paint::None)return;
            NodeProps piece=n->props();piece.extraAttrs.clear();piece.style.opacity=1;piece.style.blend=blend;
            piece.style.fill=stroke?Paint::none():paint;
            piece.style.stroke=stroke?*stroke:StrokeStyle();
            if(!stroke)piece.style.stroke.paint=Paint::none();
            piece.style.strokeBelow=false;piece.style.fillRule=path.fillRule();
            QString attributes=styleAttrs(piece,false,false);
            if(!stroke)attributes+=attr(QStringLiteral("stroke"),QStringLiteral("none"));
            if(paint.opacity==1)attributes+=attr(stroke?QStringLiteral("stroke-opacity"):QStringLiteral("fill-opacity"),QStringLiteral("1"));
            const QString paintAttribute=stroke?QStringLiteral("stroke"):QStringLiteral("fill");
            attributes.replace(attr(paintAttribute,paintSvg(paint,n->id,!stroke)),attr(paintAttribute,publicPaint(paint,sourceFill,row)));
            out+=pad+QStringLiteral("  <path")+attr(QStringLiteral("d"),PathData::fromPainterPath(path).toSvg(12))
                +attributes+QStringLiteral("/>\n");
        };
        const auto fill=[&](const Paint &paint,const QList<Effect> &effects,int row,const QString &blend) {
            if(paint.kind==Paint::None)return;
            if(row<0 && !layout.pieces.isEmpty()) {
                for(const auto &piece:layout.pieces)pathXml(Effects::pathWithEffects(Effects::pathWithEffects(piece.path,n->style.effects),effects),
                    TextLayout::runPaint(paint,piece.color,piece.pdfSource),nullptr,true,row,blend);
            } else pathXml(Effects::pathWithEffects(wholePath,effects),paint,nullptr,true,row,blend);
        };
        const auto stroke=[&](const StrokeStyle &style,const QList<Effect> &effects,int row,const QString &blend) {
            if(style.paint.kind==Paint::None || style.width<=0)return;
            const QPainterPath route=Effects::pathWithEffects(wholePath,effects);
            // Variable widths and markers are real geometry, painted in the
            // same whole-story coordinate system as an ordinary stroke.
            if(style.variable())pathXml(Geometry::variableStrokeOutline(route,style),style.paint,nullptr,false,row,blend);
            else {
                StrokeStyle plain=style;plain.markerStart.clear();plain.markerEnd.clear();
                pathXml(route,style.paint,&plain,false,row,blend);
            }
            if(style.hasMarkers())pathXml(Geometry::markerPaths(route,style),style.paint,nullptr,false,row,blend);
        };
        for(const QTransform &copy:Effects::copyTransforms(n->style.effects,paintBounds)) {
            if(!copy.isIdentity())out+=pad+QStringLiteral("  <g")+attr(QStringLiteral("transform"),SvgIo::transformToSvg(copy,17))+QStringLiteral(">\n");
            if(n->style.strokeBelow)stroke(n->style.stroke,n->style.strokeEffects,-1,{});
            fill(n->style.fill,n->style.fillEffects,-1,{});
            if(!n->style.strokeBelow)stroke(n->style.stroke,n->style.strokeEffects,-1,{});
            for(int i=0;i<n->style.extras.size();++i) {
                const auto &row=n->style.extras[i];if(!row.enabled)continue;
                if(row.kind==AppearanceItem::Fill)fill(row.paint,row.effects,i,row.blend);
                else stroke(row.stroke,row.effects,i,row.blend);
            }
            if(!copy.isIdentity())out+=pad+QStringLiteral("  </g>\n");
        }
        out+=pad+QStringLiteral("</g>\n");return;
    }
    if (n->type == NodeType::Text) {
        const bool unchanged = !n->innerXml.isEmpty() && n->extraAttrs.value(QStringLiteral("__textsig")) == n->text.signature()
            && n->extraAttrs.value(QStringLiteral("__pointBreakLayout")) != QLatin1String("true")
            && !(n->text.kind == TextData::Point && extendedTextStory(n->text))
            && (n->text.kind != TextData::Area || n->extraAttrs.value(QStringLiteral("__threadsig")) == textThreadSignature(n));
        out += s + QLatin1Char('>') + (unchanged ? n->innerXml : textStoryXml(n));
        if (!stack.isEmpty()) out += QLatin1Char('\n') + stack + pad;
        out += QStringLiteral("</text>\n");
        return;
    }
    if (n->isContainer()) {
        out += s + QStringLiteral(">\n");
        if (hasTitle) out += pad + QStringLiteral("  <title>") + SvgIo::escapeXml(n->name) + QStringLiteral("</title>\n");
        out += stack;
        if(const Node *mask=n->paintedClipMask()) {
            // The portable form shares a neutral geometry. SVG inheritance
            // gives its two uses independent paint without duplicating anchors.
            auto source=mask->clone();source->path={};source->transform={};
            QString state;{QScopedValueRollback<bool> rawSource(nativePuppet,true);QScopedValueRollback<bool> rawBoundary(nativeBoundary,true);ScopedFullPrecision precise;writeNode(state,source.get(),0);}
            // Put the bounded appearance-only state on the already opened group.
            const qsizetype opening=out.lastIndexOf(s+QStringLiteral(">\n"));
            out.insert(opening+s.size(),attr(QStringLiteral("omavector:clip-paint-source"),QString::fromLatin1(state.toUtf8().toBase64())));
            QString geometry=pad+QStringLiteral("  <defs><path")+attr(QStringLiteral("id"),mask->id)
                +attr(QStringLiteral("omavector:clip-geometry"),QStringLiteral("v1"))
                +attr(QStringLiteral("d"),mask->path.toSvg(12));
            if(!mask->transform.isIdentity())geometry+=attr(QStringLiteral("transform"),SvgIo::transformToSvg(mask->transform,17));
            const QString names=mask->path.subpathNamesData();if(!names.isEmpty())geometry+=attr(QStringLiteral("omavector:subpath-names"),names);
            geometry+=QStringLiteral("/></defs>\n");out+=geometry;
            const bool advanced=mask->style.hasStack() || mask->brush.isValid() || mask->style.stroke.variable()
                || mask->style.stroke.hasMarkers() || mask->style.fill.isMesh() || mask->style.stroke.paint.isMesh()
                || mask->style.fill.isFreeform() || mask->style.stroke.paint.isFreeform() || mask->livePaintSource>0
                || mask->extraAttrs.contains(QStringLiteral("filter"))
                || mask->extraAttrs.value(QStringLiteral("style")).contains(QRegularExpression(QStringLiteral("(?:^|;)\\s*filter\\s*:"),QRegularExpression::CaseInsensitiveOption));
            if(advanced) {
                Document empty;const Document &document=s_outputDocument?*s_outputDocument:empty;
                // Raster effects use device-space offsets in the renderer.
                // Render in document coordinates, then cancel the SVG parent's
                // transform on the public images. Reflections/rotations must not
                // apply a second time to pixels already containing those effects.
                bool invertible=false;const QTransform placement=n->worldTransform().inverted(&invertible);
                if(!invertible || !placement.isAffine() || !mask->worldTransform().isAffine())
                    throw std::runtime_error("Cannot save painted clip effects through a non-invertible or projective parent transform");
                qint64 emittedPixels=0;
                const auto rasterPhase=[&](bool stroke) {
                    auto phase=mask->clone();phase->transform=mask->worldTransform();phase->style=Node::clipPaintPhase(mask->style,stroke);
                    QString xml=pad+QStringLiteral("  <g")+attr(QStringLiteral("omavector:clip-raster-phase"),QStringLiteral("v1"));
                    if(!placement.isIdentity())xml+=attr(QStringLiteral("transform"),SvgIo::transformToSvg(placement,17));
                    if(!mask->visible)xml+=attr(QStringLiteral("display"),QStringLiteral("none"));
                    if(!phase->style.blend.isEmpty())xml+=attr(QStringLiteral("style"),QStringLiteral("mix-blend-mode:")+phase->style.blend);
                    xml+=QStringLiteral(">\n");
                    phase->style.blend.clear();
                    const auto raster=[&](std::unique_ptr<Node> piece,const QString &blend) {
                        piece->visible=true;piece->style.blend.clear();
                        Node holder(NodeType::Group);holder.owner=const_cast<Document *>(&document);holder.appendChild(std::move(piece));
                        QRectF bounds=SceneRenderer::visualLocalBounds(&holder).adjusted(-2,-2,2,2);
                        if(!std::isfinite(bounds.x()) || !std::isfinite(bounds.y()) || !std::isfinite(bounds.width()*bounds.height()))
                            throw std::runtime_error("Painted clip appearance has non-finite bounds");
                        if(bounds.isEmpty())return;
                        const qreal scale=std::min<qreal>(2,std::sqrt(16.*1024*1024/(bounds.width()*bounds.height())));
                        const QRect pixels=QTransform::fromScale(scale,scale).mapRect(bounds).toAlignedRect();
                        emittedPixels+=qint64(pixels.width())*pixels.height();
                        if(pixels.width()>16384 || pixels.height()>16384 || emittedPixels>64*1024*1024)
                            throw std::runtime_error("Painted clip appearance exceeds SVG image budget");
                        bounds=QRectF(pixels.x()/scale,pixels.y()/scale,pixels.width()/scale,pixels.height()/scale);
                        QImage image(pixels.size(),OmaColor::PaintFormat);if(image.isNull())throw std::runtime_error("Cannot allocate SVG clip appearance");image.fill(Qt::transparent);
                        {QPainter painter(&image);RenderOptions options;options.view=QTransform::fromScale(scale,scale);options.view.translate(-bounds.x(),-bounds.y());
                         options.drawArtboards=false;options.checkerboard=false;options.rootOverride=&holder;options.baseDir=document.resourceBaseDir();SceneRenderer::render(painter,document,options);}
                        image=OmaColor::output(image,OmaColor::linearSpace(document.colorProfile),"sRGB").convertToFormat(QImage::Format_RGBA64);image.setColorSpace(OmaColor::iccSpace("sRGB"));
                        QByteArray bytes;QBuffer buffer(&bytes);buffer.open(QIODevice::WriteOnly);if(!image.save(&buffer,"PNG"))throw std::runtime_error("Cannot encode SVG clip appearance");
                        const QString href=QStringLiteral("data:image/png;base64,")+QString::fromLatin1(bytes.toBase64());
                        xml+=pad+QStringLiteral("    <image")+attr(QStringLiteral("x"),formatNumber(bounds.x(),17))+attr(QStringLiteral("y"),formatNumber(bounds.y(),17))
                            +attr(QStringLiteral("width"),formatNumber(bounds.width(),17))+attr(QStringLiteral("height"),formatNumber(bounds.height(),17))
                            +attr(QStringLiteral("preserveAspectRatio"),QStringLiteral("none"))
                            +(blend.isEmpty()?QString():attr(QStringLiteral("style"),QStringLiteral("mix-blend-mode:")+blend))
                            +attr(QStringLiteral("href"),href)+attr(QStringLiteral("xlink:href"),href)+QStringLiteral("/>\n");
                    };
                    const bool rowBlends=std::any_of(phase->style.extras.cbegin(),phase->style.extras.cend(),[](const AppearanceItem &row){return row.enabled&&!row.blend.isEmpty();});
                    const bool isolated=phase->style.opacity<1 || !mask->style.blend.isEmpty() || Effects::anyRaster(phase->style.effects)
                        || !phase->extraAttrs.value(QStringLiteral("filter")).isEmpty() || phase->extraAttrs.value(QStringLiteral("isolation"))==QLatin1String("isolate");
                    if(rowBlends&&!isolated) {
                        for(const QTransform &copy:Effects::copyTransforms(phase->style.effects,phase->paintPath().boundingRect())) {
                            const auto source=[&]{auto p=phase->clone();p->transform=copy*phase->transform;p->style.effects.removeIf([](const Effect &e){return Effects::isCopies(e.type);});return p;};
                            auto base=source();base->style.extras.clear();raster(std::move(base),{});
                            for(const AppearanceItem &row:phase->style.extras)if(row.enabled) {
                                auto layer=source();layer->style.fill=Paint::none();layer->style.stroke.paint=Paint::none();layer->style.fillEffects.clear();layer->style.strokeEffects.clear();
                                layer->style.extras={row};layer->style.extras[0].blend.clear();raster(std::move(layer),row.blend);
                            }
                        }
                    } else raster(std::move(phase),{});
                    return xml+pad+QStringLiteral("  </g>\n");
                };
                const QString fill=rasterPhase(false),stroke=rasterPhase(true);
                QJsonArray signature{clipProjectionHash(state,&document),clipGeometryHash(mask,n),clipProjectionHash(fill,&document),clipProjectionHash(stroke,&document)};
                out.insert(opening+s.size(),attr(QStringLiteral("omavector:clip-raster-state"),QString::fromLatin1(QJsonDocument(signature).toJson(QJsonDocument::Compact).toBase64())));
                out+=fill;writeNode(out,n->children.front().get(),indent+1);out+=stroke;
                out+=pad+QStringLiteral("</g>\n");return;
            }
            const auto phase=[&](bool stroke) {
                auto copy=mask->clone();copy->transform={};copy->style=Node::clipPaintPhase(mask->style,stroke);
                QString xml;{QScopedValueRollback<bool> rawPhase(nativePuppet,true);QScopedValueRollback<bool> rawBoundary(nativeBoundary,true);ScopedFullPrecision precise;writeNode(xml,copy.get(),indent+1);}
                if(xml.count(QRegularExpression(QStringLiteral("<path\\b")))!=1)throw std::runtime_error("Painted clip phase did not serialize as one primitive");
                xml.replace(QRegularExpression(QStringLiteral("\\sd=\"[^\"]*\"")),QString());
                const QString stem=mask->id+(stroke?QStringLiteral("-stroke-phase"):QStringLiteral("-fill-phase"));
                QString id=stem;int suffix=1;while(s_outputDocument && s_outputDocument->idInUse(id))id=stem+QString::number(++suffix);
                xml.replace(attr(QStringLiteral("id"),mask->id),attr(QStringLiteral("id"),id));
                xml.replace(QStringLiteral("<path"),QStringLiteral("<use")+attr(QStringLiteral("href"),QLatin1Char('#')+mask->id)+attr(QStringLiteral("xlink:href"),QLatin1Char('#')+mask->id));
                xml.replace(QStringLiteral("</path>"),QStringLiteral("</use>"));out+=xml;
            };
            phase(false);writeNode(out,n->children.front().get(),indent+1);phase(true);
        } else for (const auto &c : n->children) writeNode(out, c.get(), indent + 1);
        out += pad + QStringLiteral("</g>\n");
        return;
    }
    if (!hasTitle && n->innerXml.isEmpty() && stack.isEmpty()) { out += s + QStringLiteral("/>\n"); return; }
    out += s + QStringLiteral(">\n");
    if (hasTitle) out += pad + QStringLiteral("  <title>") + SvgIo::escapeXml(n->name) + QStringLiteral("</title>\n");
    out += stack;
    if (!n->innerXml.isEmpty()) out += pad + QStringLiteral("  ") + n->innerXml + QLatin1Char('\n');
    out += pad + QStringLiteral("</") + tag + QStringLiteral(">\n");
}
} // namespace

QString SvgIo::textStoryData(const TextData &t) {
    QJsonArray runs;
    for (const auto &run : t.runs)
        runs << QJsonObject{{"start", run.start}, {"length", run.length}, {"props", QJsonObject::fromVariantMap(run.props)}};
    QJsonArray tabs;
    for (auto it = t.paragraphTabs.cbegin(); it != t.paragraphTabs.cend(); ++it) {
        QJsonArray stops; for (const auto &stop : it.value()) stops << stop.toString();
        tabs << QJsonObject{{"start", it.key()}, {"stops", stops}};
    }
    const bool namedParagraphs=!t.paragraphStyleBindings.isEmpty();
    const bool namedCharacters=t.hasNamedCharacterStyles();
    QJsonObject story{{"version", namedCharacters ? 5 : namedParagraphs ? 4 : t.usesReferencePointLayout() ? 3 : extendedTextStory(t) ? 2 : 1}, {"text", t.text}, {"runs", runs}, {"paragraphTabs", tabs}};
    if (t.usesReferencePointLayout() || namedParagraphs || namedCharacters) {
        story.insert("pointLayoutVersion", t.pointLayoutVersion);
        story.insert("characterScaleX", t.characterScaleX);
        story.insert("characterScaleY", t.characterScaleY);
    }
    if (extendedTextStory(t)) {
        story.insert("lineHeight", t.lineHeight);
        if (t.autoLeading) story.insert("autoLeading", *t.autoLeading);
        story.insert("autoLeadingPercent", t.autoLeadingPercent);
        story.insert("leadingType", t.leadingType);
        if (t.terminalProps) story.insert("terminalProps", QJsonObject::fromVariantMap(*t.terminalProps));
        QJsonArray paragraphs;
        for (auto it = t.paragraphStyles.cbegin(); it != t.paragraphStyles.cend(); ++it)
            paragraphs << QJsonObject{{"start", it.key()}, {"props", QJsonObject::fromVariantMap(it.value().toMap())}};
        story.insert("paragraphStyles", paragraphs);
    }
    if (namedParagraphs || namedCharacters) story.insert("paragraphStyleBindings", ParagraphStyles::bindingData(t));
    if (namedCharacters) story.insert("characterStyleBindings", CharacterStyles::bindingData(t.characterStyleBindings));
    return QString::fromLatin1(QJsonDocument(story).toJson(QJsonDocument::Compact).toBase64());
}

QString SvgIo::write(const Document &doc, const QString &outputPath) {
    EmbeddedFont::Programs fonts;
    QScopedValueRollback<EmbeddedFont::Programs *> sharedFonts(s_fontPrograms,&fonts);
    QScopedValueRollback<const Document *> context(s_outputDocument, &doc);
    QScopedValueRollback<QString> generatedDefs(s_generatedPaintDefs,QString());
    QScopedValueRollback<QSet<QString>> generatedIds(s_generatedPaintIds,{});
    QScopedValueRollback<QSet<QString>> baselines(s_textBaselines, textBaselines({},&doc));
    QScopedValueRollback<QString> location(s_outputPath, outputPath.isEmpty() ? doc.filePath : outputPath);
    bool sublayers = false;
    for (const auto &l : doc.root()->children) for (const auto &c : l->children) if (l->type == NodeType::Layer && c->type == NodeType::Layer) sublayers = true;
    QScopedValueRollback<bool> inkscapeLayers(s_inkscapeLayers, sublayers);
    QString out = QStringLiteral("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    const QRectF bounds = doc.artboardsBounds();
    out += QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\"");
    QMap<QString, QString> ns = doc.namespaces;
    ns.remove(QString());
    ns.insert(QStringLiteral("omavector"), kOmaNs);
    ns.insert(QStringLiteral("inkscape"), kInkNs);
    ns.insert(QStringLiteral("xlink"), QStringLiteral("http://www.w3.org/1999/xlink"));
    // Placed artwork and layered rasters carry inkscape: attributes on nodes of a
    // document that never declared the prefix; declare what the nodes use.
    {
        static const QMap<QString, QString> known{{QStringLiteral("inkscape"), QStringLiteral("http://www.inkscape.org/namespaces/inkscape")}, {QStringLiteral("sodipodi"), QStringLiteral("http://sodipodi.sourceforge.net/DTD/sodipodi-0.dtd")}};
        std::function<void(const Node *)> walk = [&](const Node *n) {
            for (auto it = n->extraAttrs.cbegin(); it != n->extraAttrs.cend(); ++it) {
                const int colon = it.key().indexOf(QLatin1Char(':'));
                if (colon <= 0) continue;
                const QString prefix = it.key().left(colon);
                if (!ns.contains(prefix) && known.contains(prefix)) ns.insert(prefix, known.value(prefix));
            }
            for (const auto &child : n->children) walk(child.get());
        };
        walk(doc.root());
        if (sublayers && !ns.contains(QStringLiteral("inkscape"))) ns.insert(QStringLiteral("inkscape"), known.value(QStringLiteral("inkscape")));
        for (auto it = known.cbegin(); it != known.cend(); ++it) if (!ns.contains(it.key()) && doc.defsXml.contains(it.key() + QLatin1Char(':'))) ns.insert(it.key(), it.value());
    }
    for (auto it = ns.cbegin(); it != ns.cend(); ++it) out += QStringLiteral(" xmlns:%1=\"%2\"").arg(it.key(), escapeXml(it.value(), true));
    out += QStringLiteral(" width=\"%1\" height=\"%2\" viewBox=\"%3 %4 %1 %2\"").arg(formatNumber(bounds.width()), formatNumber(bounds.height()), formatNumber(bounds.x()), formatNumber(bounds.y()));
    auto rootAttributes = doc.rootAttrs;
    for (const auto &key : {QStringLiteral("color-interpolation"), QStringLiteral("color-interpolation-filters")})
        if (!rootAttributes.contains(key)) rootAttributes.insert(key, QStringLiteral("linearRGB"));
    for (auto it = rootAttributes.cbegin(); it != rootAttributes.cend(); ++it) {
        if (it.key().startsWith(QLatin1String("__"))) continue;
        out += QStringLiteral(" %1=\"%2\"").arg(it.key(), escapeXml(it.value(), true));
    }
    out += QStringLiteral(">\n");
    if (doc.rootAttrs.contains(QStringLiteral("__title"))) out += QStringLiteral("  <title>") + escapeXml(doc.rootAttrs.value(QStringLiteral("__title"))) + QStringLiteral("</title>\n");
    // Gradients used inside defs' content get ids too (a symbol may be filled
    // with a gradient), so the def contents count as roots for the table.
    QList<const Node *> roots; for (const auto &c : doc.baseRoot()->children) roots << c.get();
    for (const auto &d : doc.symbols) if (d.content) roots << d.content.get();
    for (const auto &d : doc.clips) if (d.content) roots << d.content.get();
    for (const auto &d : doc.patterns) if (d.content) roots << d.content.get();
    const GradientTable table = collectGradients(roots, &doc);
    s_gradients = &table;
    const FilterTable filters = collectFilters(roots, &doc);
    s_filters = &filters;
    const PatternTable variants = collectPatternVariants(roots, &doc);
    s_patterns = &variants;
    const QString markerDefs = markerDefsXml(roots, 2);
    const bool typedDefs = !table.defs.isEmpty() || !filters.defs.isEmpty() || !doc.clips.isEmpty() || !doc.patterns.isEmpty() || !doc.symbols.isEmpty() || !markerDefs.isEmpty();
    if (typedDefs || !doc.defsXml.trimmed().isEmpty()) {
        out += QStringLiteral("  <defs>");
        if (typedDefs) {
            out += QLatin1Char('\n');
            for (const auto &d : table.defs) out += gradientXml(d.first, d.second, 2);
            for (auto it = doc.symbols.cbegin(); it != doc.symbols.cend(); ++it) out += symbolXml(it.key(), it.value(), 2);
            for (auto it = doc.patterns.cbegin(); it != doc.patterns.cend(); ++it) out += patternXml(it.key(), it.value(), 2);
            for (const auto &[id, base, tr] : variants.defs) out += patternVariantXml(id, base, tr, 2);
            for (auto it = doc.clips.cbegin(); it != doc.clips.cend(); ++it) out += clipDefXml(it.key(), it.value(), 2);
            for (const auto &f : filters.defs) out += filterXml(f.first, f.second, 2);
            out += markerDefs;
            out += QStringLiteral("  ");
        }
        out += doc.defsXml + QStringLiteral("</defs>\n");
    }
    out += QStringLiteral("  <metadata>\n    <omavector:document version=\"1\"");
    if (doc.guidesLocked) out += QStringLiteral(" guides-locked=\"true\"");
    if (doc.colorProfile != QLatin1String("sRGB") && !doc.colorProfile.isEmpty()) out += QStringLiteral(" color-profile=\"%1\"").arg(escapeXml(doc.colorProfile, true));
    out += QStringLiteral(" ocio-config=\"%1\" ocio-hash=\"%2\"").arg(escapeXml(doc.colorConfig, true), escapeXml(doc.colorConfigHash.isEmpty() && doc.colorConfig == QLatin1String(OmaColor::ConfigId) ? OmaColor::fingerprint() : doc.colorConfigHash, true));
    if (doc.units != UnitSettings{}) {
        const auto &u = doc.units;
        out += QStringLiteral(" units=\"%1\" unit-decimals=\"%2\" unit-scale=\"%3\" unit-name=\"%4\" origin-artboard=\"%5\" origin-x=\"%6\" origin-y=\"%7\"")
            .arg(escapeXml(u.unit, true), QString::number(u.decimals), QString::number(u.customScale, 'g', 17), escapeXml(u.customName, true), escapeXml(u.originArtboard, true), QString::number(u.origin.x(), 'g', 17), QString::number(u.origin.y(), 'g', 17));
    }
    if (!doc.guidesVisible) out += QStringLiteral(" guides-hidden=\"true\"");
    out += QStringLiteral(">\n");
    for (const Artboard &ab : doc.artboards) {
        out += QStringLiteral("      <omavector:artboard id=\"%1\" name=\"%2\" x=\"%3\" y=\"%4\" width=\"%5\" height=\"%6\" background=\"%7\"%8/>\n")
                   .arg(escapeXml(ab.id, true), escapeXml(ab.name, true), formatNumber(ab.rect.x()), formatNumber(ab.rect.y()), formatNumber(ab.rect.width()), formatNumber(ab.rect.height()), ab.transparent ? QStringLiteral("none") : ab.background.name().toUpper())
                   .arg((ab.transparent ? QStringLiteral(" background-color=\"%1\"").arg(ab.background.name(QColor::HexArgb).toUpper()) : QString())
                        + (ab.bleed > 0 ? QStringLiteral(" bleed=\"%1\"").arg(formatNumber(ab.bleed)) : QString())
                        + (ab.margin > 0 ? QStringLiteral(" margin=\"%1\"").arg(formatNumber(ab.margin)) : QString())
                        + (ab.rulerOrigin.x()!=0 || ab.rulerOrigin.y()!=0
                            ? QStringLiteral(" ruler-origin-x=\"%1\" ruler-origin-y=\"%2\"").arg(QString::number(ab.rulerOrigin.x(),'g',17),QString::number(ab.rulerOrigin.y(),'g',17)) : QString())
                        + (ab.rulerPAR!=1 ? QStringLiteral(" ruler-par=\"%1\"").arg(QString::number(ab.rulerPAR,'g',17)) : QString())
                        + (ab.displayMark!=0 ? QStringLiteral(" display-mark=\"%1\"").arg(ab.displayMark) : QString()));
    }
    for (const Guide &g : doc.guides) {
        QString s = QStringLiteral("      <omavector:guide id=\"%1\" axis=\"%2\" pos=\"%3\"").arg(escapeXml(g.id, true), g.horizontal ? QStringLiteral("h") : QStringLiteral("v"), formatNumber(g.pos));
        if (g.color.isValid()) s += QStringLiteral(" color=\"%1\"").arg(g.color.name(QColor::HexRgb).toUpper());
        if (g.locked) s += QStringLiteral(" locked=\"true\"");
        out += s + QStringLiteral("/>\n");
    }
    for (const Grid &g : doc.grids) {
        QString s = QStringLiteral("      <omavector:grid id=\"%1\" name=\"%2\" kind=\"%3\" size=\"%4\"").arg(escapeXml(g.id, true), escapeXml(g.name, true), g.kind, formatNumber(g.size));
        if (g.isPerspective()) { const auto &p=g.perspective; s += QStringLiteral(" px=\"%1\" py=\"%2\" horizon=\"%3\" left-vp=\"%4\" right-vp=\"%5\" plane=\"%6\" draw-plane=\"%7\"").arg(QString::number(p.origin.x(),'g',17),QString::number(p.origin.y(),'g',17),QString::number(p.horizon,'g',17),QString::number(p.left,'g',17),QString::number(p.right,'g',17)).arg(p.plane).arg(p.drawing ? QStringLiteral("true") : QStringLiteral("false")); }
        if (g.kind == QLatin1String("iso")) s += QStringLiteral(" angle=\"%1\"").arg(formatNumber(g.angle));
        if (g.kind == QLatin1String("polar")) s += QStringLiteral(" divisions=\"%1\"").arg(g.divisions);
        if (g.hasOrigin) s += QStringLiteral(" ox=\"%1\" oy=\"%2\"").arg(formatNumber(g.origin.x()), formatNumber(g.origin.y()));
        if (g.color.isValid()) s += QStringLiteral(" color=\"%1\"").arg(g.color.name(QColor::HexRgb).toUpper());
        if (g.id == doc.activeGrid) s += QStringLiteral(" active=\"true\"");
        out += s + QStringLiteral("/>\n");
    }
    for (const Document::SavedSelection &ss : doc.savedSelections)
        out += QStringLiteral("      <omavector:selection name=\"%1\" ids=\"%2\"/>\n").arg(escapeXml(ss.name, true), escapeXml(ss.ids.join(QLatin1Char(' ')), true));
    if (!doc.paragraphStyleResources.isEmpty())
        out += QStringLiteral("      <omavector:paragraph-style-resources>%1</omavector:paragraph-style-resources>\n")
            .arg(escapeXml(QString::fromUtf8(QJsonDocument(ParagraphStyles::toJson(doc.paragraphStyleResources)).toJson(QJsonDocument::Compact))));
    if (!doc.characterStyleResources.isEmpty())
        out += QStringLiteral("      <omavector:character-style-resources>%1</omavector:character-style-resources>\n")
            .arg(escapeXml(QString::fromUtf8(QJsonDocument(CharacterStyles::toJson(doc.characterStyleResources)).toJson(QJsonDocument::Compact))));
    for (const TextStyle &st : doc.textStyles) {
        const TextData &t = st.props;
        ScopedFullPrecision presetPrecision;
        QString line = QStringLiteral("      <omavector:text-style name=\"%1\" family=\"%2\" size=\"%3\" weight=\"%4\"").arg(escapeXml(st.name, true), escapeXml(t.family, true), formatNumber(t.size)).arg(t.weight);
        if (t.italic) line += QStringLiteral(" italic=\"true\"");
        if (t.lineHeight > 0) line += QStringLiteral(" leading=\"%1\"").arg(formatNumber(t.lineHeight));
        if (t.autoLeading) line += QStringLiteral(" auto-leading=\"%1\"").arg(*t.autoLeading ? QStringLiteral("true") : QStringLiteral("false"));
        if (t.autoLeadingPercent != 120) line += QStringLiteral(" auto-leading-percent=\"%1\"").arg(formatNumber(t.autoLeadingPercent));
        if (t.leadingType != 1) line += QStringLiteral(" leading-type=\"%1\"").arg(t.leadingType);
        const auto paragraphNumber = [&](const char *name, qreal value) { if (value != 0) line += QStringLiteral(" %1=\"%2\"").arg(QLatin1String(name), formatNumber(value)); };
        paragraphNumber("indent-left", t.indentLeft); paragraphNumber("indent-right", t.indentRight); paragraphNumber("indent-first", t.indentFirst);
        paragraphNumber("space-before", t.spaceBefore); paragraphNumber("space-after", t.spaceAfter);
        if (t.letterSpacing != 0) line += QStringLiteral(" tracking=\"%1\"").arg(formatNumber(t.letterSpacing));
        if (t.wordSpacing != 0) line += QStringLiteral(" word-spacing=\"%1\"").arg(formatNumber(t.wordSpacing));
        if (t.baselineShift != 0) line += QStringLiteral(" baseline-shift=\"%1\"").arg(formatNumber(t.baselineShift));
        if (t.scaleX != 100 || t.scaleY != 100) line += QStringLiteral(" scale=\"%1 %2\"").arg(formatNumber(t.scaleX), formatNumber(t.scaleY));
        if (t.characterScaleX != 100 || t.characterScaleY != 100) line += QStringLiteral(" character-scale=\"%1 %2\"")
            .arg(QString::number(t.characterScaleX,'g',17),QString::number(t.characterScaleY,'g',17));
        if (t.align != QLatin1String("left")) line += QStringLiteral(" align=\"%1\"").arg(t.align);
        if (!t.decoration.isEmpty()) line += QStringLiteral(" decoration=\"%1\"").arg(escapeXml(t.decoration, true));
        if (!t.transformCase.isEmpty()) line += QStringLiteral(" case=\"%1\"").arg(t.transformCase);
        if (!t.language.isEmpty()) line += QStringLiteral(" lang=\"%1\"").arg(escapeXml(t.language, true));
        if (!t.features.isEmpty()) { QStringList parts; for (auto it = t.features.cbegin(); it != t.features.cend(); ++it) parts << QStringLiteral("'%1' %2").arg(it.key()).arg(it.value()); line += QStringLiteral(" features=\"%1\"").arg(parts.join(QLatin1String(", "))); }
        if (!t.axes.isEmpty()) { QStringList parts; for (auto it = t.axes.cbegin(); it != t.axes.cend(); ++it) parts << QStringLiteral("'%1' %2").arg(it.key(), formatNumber(it.value())); line += QStringLiteral(" axes=\"%1\"").arg(parts.join(QLatin1String(", "))); }
        out += line + QStringLiteral("/>\n");
    }
    for (const GraphicStyle &gs : doc.graphicStyles) {
        NodeProps tmp; tmp.id = QStringLiteral("gs:") + gs.name; tmp.style = gs.style;
        const QString stack = appearanceXml(gs.style, tmp.id, 4);
        out += QStringLiteral("      <omavector:graphic-style name=\"%1\"").arg(escapeXml(gs.name, true)) + styleAttrs(tmp, false, false);
        out += stack.isEmpty() ? QStringLiteral("/>\n") : QStringLiteral(">\n") + stack + QStringLiteral("      </omavector:graphic-style>\n");
    }
    for (const BrushPreset &preset : doc.brushPresets)
        out += QStringLiteral("      <omavector:brush-preset name=\"%1\" brush=\"%2\"/>\n").arg(escapeXml(preset.name, true), escapeXml(preset.brush.toString(), true));
    for (const QColor &c : doc.swatches) out += QStringLiteral("      <omavector:swatch color=\"%1\"/>\n").arg(c.name(QColor::HexRgb).toUpper());
    for (const Slice &sl : doc.slices)
        out += QStringLiteral("      <omavector:slice id=\"%1\" name=\"%2\" x=\"%3\" y=\"%4\" width=\"%5\" height=\"%6\"/>\n").arg(escapeXml(sl.id, true), escapeXml(sl.name, true), formatNumber(sl.rect.x()), formatNumber(sl.rect.y()), formatNumber(sl.rect.width()), formatNumber(sl.rect.height()));
    for (const GlobalColor &g : doc.globalColors) out += QStringLiteral("      <omavector:global-color name=\"%1\" color=\"%2\"%3/>\n").arg(escapeXml(g.name, true), g.color.name(QColor::HexRgb).toUpper(), g.spot ? QStringLiteral(" spot=\"1\"") : QString());
    if (!doc.variablesCsv.isEmpty())
        out += QStringLiteral("      <omavector:variables>%1</omavector:variables>\n").arg(escapeXml(doc.variablesCsv));
    for (const ExportAsset &ea : doc.exportAssets)
        out += QStringLiteral("      <omavector:export-asset id=\"%1\" node=\"%2\" name=\"%3\"/>\n").arg(escapeXml(ea.id, true), escapeXml(ea.nodeId, true), escapeXml(ea.name, true));
    out += QStringLiteral("    </omavector:document>\n");
    if (!doc.illustratorData.isEmpty()) out += QStringLiteral("    <omavector:illustrator>%1</omavector:illustrator>\n").arg(QString::fromLatin1(QJsonDocument(doc.illustratorData).toJson(QJsonDocument::Compact).toBase64()));
    if (!doc.metadataXml.trimmed().isEmpty()) out += QStringLiteral("    ") + doc.metadataXml + QLatin1Char('\n');
    out += QStringLiteral("  </metadata>\n");
    for (const QString &raw : doc.preservedTopLevel) out += QStringLiteral("  ") + raw + QLatin1Char('\n');
    for (const auto &c : doc.baseRoot()->children) writeNode(out, c.get(), 1);
    if(!s_generatedPaintDefs.isEmpty()) out+=QStringLiteral("  <defs>\n")+s_generatedPaintDefs+QStringLiteral("  </defs>\n");
    s_gradients = nullptr;
    s_patterns = nullptr;
    s_filters = nullptr;
    out += sharedFontMetadata(fonts);
    out += QStringLiteral("</svg>\n");
    return out;
}

QString SvgIo::writeFragment(const QList<const Node *> &nodes, const Document *doc) {
    EmbeddedFont::Programs fonts;
    QScopedValueRollback<EmbeddedFont::Programs *> sharedFonts(s_fontPrograms,&fonts);
    QScopedValueRollback<const Document *> context(s_outputDocument,doc);
    QScopedValueRollback<QString> generatedDefs(s_generatedPaintDefs,QString());
    QScopedValueRollback<QSet<QString>> generatedIds(s_generatedPaintIds,{});
    QScopedValueRollback<QSet<QString>> baselines(s_textBaselines, textBaselines(nodes,doc));
    QString out = QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\"");
    QMap<QString,QString> namespaces=doc ? doc->namespaces : QMap<QString,QString>{};namespaces.remove(QString());
    namespaces.insert(QStringLiteral("omavector"),kOmaNs);
    namespaces.insert(QStringLiteral("xlink"),QStringLiteral("http://www.w3.org/1999/xlink"));
    // Names and editor attributes travel with copied nodes and definitions.
    namespaces.insert(QStringLiteral("inkscape"),kInkNs);
    if(!namespaces.contains(QStringLiteral("sodipodi")))namespaces.insert(QStringLiteral("sodipodi"),QStringLiteral("http://sodipodi.sourceforge.net/DTD/sodipodi-0.dtd"));
    for(auto it=namespaces.cbegin();it!=namespaces.cend();++it)out+=QStringLiteral(" xmlns:%1=\"%2\"").arg(it.key(),escapeXml(it.value(),true));
    out+=QStringLiteral(">\n");
    const GradientTable table = collectGradients(nodes, nullptr);
    s_gradients = &table;
    const PatternTable variants = collectPatternVariants(nodes, doc);
    s_patterns = &variants;
    // Clip, mask and pattern defs the copied nodes reference travel with them.
    QMap<QString, ClipDef> usedClips;
    QMap<QString, PatternDef> usedPatterns;
    QMap<QString, SymbolDef> usedSymbols;
    QList<GlobalColor> usedGlobals;
    QSet<QString> usedParagraphStyles, usedCharacterStyles;
    if (doc) {
        // Symbols pull in whatever their content references, and nested
        // symbols pull in theirs, so the scan runs until nothing new appears.
        std::vector<const Node *> pending(nodes.cbegin(), nodes.cend());
        while (!pending.empty()) {
            const Node *n = pending.back(); pending.pop_back();
            std::vector<Node *> sub{const_cast<Node *>(n)};
            const_cast<Node *>(n)->collect(sub);
            for (const Node *m : sub) {
                if (m->type == NodeType::Text) { usedParagraphStyles.unite(ParagraphStyles::referenced(m->text)); usedCharacterStyles.unite(CharacterStyles::referenced(m->text.characterStyleBindings)); }
                for (const QString &ref : {m->clipRef, m->maskRef})
                    if (!ref.isEmpty() && doc->clips.contains(ref) && !usedClips.contains(ref)) {
                        usedClips.insert(ref, doc->clips.value(ref));
                        if(doc->clips.value(ref).content)pending.push_back(doc->clips.value(ref).content.get());
                    }
                std::vector<Paint *> paints = allPaints(const_cast<Node *>(m));
                for (auto &o : const_cast<Node *>(m)->overrides) { if (o.fill) paints.push_back(&*o.fill); if (o.stroke) paints.push_back(&*o.stroke); }
                for (const Paint *p : paints) {
                    if (p->kind == Paint::Pattern && doc->patterns.contains(p->ref) && !usedPatterns.contains(p->ref)) {
                        usedPatterns.insert(p->ref, doc->patterns.value(p->ref));
                        if(doc->patterns.value(p->ref).content)pending.push_back(doc->patterns.value(p->ref).content.get());
                    }
                    // A global colour travels by name, so the paste can link to it there.
                    if (!p->global.isEmpty()) {
                        const int gi = doc->globalColorIndex(p->global);
                        if (gi >= 0 && !usedGlobals.contains(doc->globalColors[gi])) usedGlobals << doc->globalColors[gi];
                    }
                }
                // Symbol instances and brushed paths both need their symbol.
                for (const QString &symId : {m->type == NodeType::Use ? m->symbolRef : QString(), m->brush.isValid() ? m->brush.symbol : QString()}) {
                    if (symId.isEmpty() || !doc->symbols.contains(symId) || usedSymbols.contains(symId)) continue;
                    const SymbolDef &d = doc->symbols.value(symId);
                    usedSymbols.insert(symId, d);
                    if (d.content) pending.push_back(d.content.get());
                }
            }
        }
    }
    QList<const Node*> profileNodes=nodes;
    for(const auto &def:usedClips)if(def.content)profileNodes.append(def.content.get());
    for(const auto &def:usedPatterns)if(def.content)profileNodes.append(def.content.get());
    for(const auto &def:usedSymbols)if(def.content)profileNodes.append(def.content.get());
    QStringList maskContexts;for(const auto &def:usedClips)maskContexts.append(def.extraAttrs.value("omavector:pdf-mask"));
    const auto characterStyles=doc ? CharacterStyles::subset(doc->characterStyleResources, usedCharacterStyles) : CharacterStyles::Table{};
    const auto characterProfile = [&](const CharacterStyles::Properties &props) {
        if (props.fill && props.fill->colorSpace.startsWith(QLatin1String("pdfcs-")))
            maskContexts.append(PdfBlend::group(props.fill->colorSpace, false, false));
    };
    for (const auto &profile : characterStyles.profiles) characterProfile(profile.documentDefaults);
    for (const auto &resource : characterStyles.resources) characterProfile(resource.properties);
    QStringList retainedInks;
    const QString pdfProfiles=doc?PdfBlend::profilesFor(doc->defsXml,profileNodes,maskContexts,&retainedInks):QString();
    if(doc)for(const auto &name:retainedInks) {
        const int i=doc->globalColorIndex(name);
        if(i>=0&&!usedGlobals.contains(doc->globalColors[i]))usedGlobals.append(doc->globalColors[i]);
    }
    const QString markerDefs = markerDefsXml(nodes, 2);
    if (!table.defs.isEmpty() || !usedClips.isEmpty() || !usedPatterns.isEmpty() || !usedSymbols.isEmpty() || !markerDefs.isEmpty() || !pdfProfiles.isEmpty()) {
        out += QStringLiteral("  <defs>\n");
        out += markerDefs;
        out += pdfProfiles;
        for (const auto &d : table.defs) out += gradientXml(d.first, d.second, 2);
        for (auto it = usedSymbols.cbegin(); it != usedSymbols.cend(); ++it) out += symbolXml(it.key(), it.value(), 2);
        for (auto it = usedPatterns.cbegin(); it != usedPatterns.cend(); ++it) out += patternXml(it.key(), it.value(), 2);
        for (const auto &[id, base, tr] : variants.defs) out += patternVariantXml(id, base, tr, 2);
        for (auto it = usedClips.cbegin(); it != usedClips.cend(); ++it) out += clipDefXml(it.key(), it.value(), 2);
        out += QStringLiteral("  </defs>\n");
    }
    if (doc || !usedGlobals.isEmpty()) {
        out += QStringLiteral("  <metadata>\n    <omavector:document");
        if (doc) out += QStringLiteral(" color-profile=\"%1\" ocio-config=\"%2\" ocio-hash=\"%3\"")
            .arg(escapeXml(doc->colorProfile, true), escapeXml(doc->colorConfig, true), escapeXml(doc->colorConfigHash, true));
        out += QStringLiteral(">\n");
        const auto paragraphStyles=doc ? ParagraphStyles::subset(doc->paragraphStyleResources, usedParagraphStyles) : ParagraphStyles::Table{};
        if (!paragraphStyles.isEmpty())
            out += QStringLiteral("      <omavector:paragraph-style-resources>%1</omavector:paragraph-style-resources>\n")
                .arg(escapeXml(QString::fromUtf8(QJsonDocument(ParagraphStyles::toJson(paragraphStyles)).toJson(QJsonDocument::Compact))));
        if (!characterStyles.isEmpty())
            out += QStringLiteral("      <omavector:character-style-resources>%1</omavector:character-style-resources>\n")
                .arg(escapeXml(QString::fromUtf8(QJsonDocument(CharacterStyles::toJson(characterStyles)).toJson(QJsonDocument::Compact))));
        for (const GlobalColor &g : usedGlobals) out += QStringLiteral("      <omavector:global-color name=\"%1\" color=\"%2\"%3/>\n").arg(escapeXml(g.name, true), g.color.name(QColor::HexRgb).toUpper(), g.spot ? QStringLiteral(" spot=\"1\"") : QString());
        out += QStringLiteral("    </omavector:document>\n  </metadata>\n");
    }
    for (const Node *n : nodes) {
        // Bake the ancestors' transforms so a paste lands where the copy was.
        auto c = n->clone();
        c->transform = n->worldTransform();
        if (doc) {
            // A linked image is named by its full path: relative to this
            // document's folder it would break in any other.
            std::vector<Node *> sub{c.get()}; c->collect(sub);
            for (Node *m : sub) if (m->type == NodeType::Image) { const QString local = doc->imagePath(m->href); if (!local.isEmpty() && QFileInfo::exists(local)) m->href = QUrl::fromLocalFile(local).toString(); }
        }
        const QString context=PdfBlend::copyContext(n);
        if(!context.isEmpty()&&!n->extraAttrs.contains("omavector:pdf-group"))
            c->extraAttrs[c->isContainer()?"omavector:pdf-group":"omavector:pdf-context"]=context;
        writeNode(out,c.get(),1);
    }
    if(!s_generatedPaintDefs.isEmpty()) out+=QStringLiteral("  <defs>\n")+s_generatedPaintDefs+QStringLiteral("  </defs>\n");
    s_gradients = nullptr;
    s_patterns = nullptr;
    out += sharedFontMetadata(fonts);
    out += QStringLiteral("</svg>\n");
    return out;
}

QString SvgIo::meshDefinition(const QString &id, const MeshGradient &mesh, const QTransform &matrix) {
    Paint p; p.kind = Paint::Mesh; p.mesh = mesh; p.gradientTransform = matrix;
    return meshXml(id, p, 0);
}
