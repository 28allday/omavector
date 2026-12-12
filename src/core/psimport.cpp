#include "psimport.h"
#include "psrecords.h"
#include "aiprivate.h"
#include "aitext.h"
#include <array>
#include "pdfblend.h"
#include "pdfimport.h"
#include "pdffont.h"
#include "pngimage.h"
#include "node.h"
#include "mesh.h"
#include "devicecmyk.h"
#include "printcolor.h"
#include "printpdf.h"
#include "vectorimport.h"
#include "svgio.h"
#include "textlayout.h"
#include "readbudget.h"
#include <QBuffer>
#include <QByteArrayView>
#include <QColorSpace>
#include <QCryptographicHash>
#include <QFile>
#include <QRawFont>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QHash>
#include <QImage>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QPainterPath>
#include <QPainterPathStroker>
#include <QRegularExpression>
#include <QSet>
#include <QtEndian>
#include <algorithm>
#include <climits>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <zlib.h>
#include <unicode/ucnv.h>

namespace {

// ── values ───────────────────────────────────────────────────────────────

struct Value;
struct DictData;
struct ArrayData { std::vector<Value> items; bool readOnly = false; ~ArrayData(); };
struct StringData { QByteArray bytes; };
struct FileData;
using ArrayPtr = std::shared_ptr<ArrayData>;
using DictPtr = std::shared_ptr<DictData>;
using StringPtr = std::shared_ptr<StringData>;
using FilePtr = std::shared_ptr<FileData>;

struct Value {
    enum Type : quint8 { Null, Int, Real, Bool, Name, String, Array, Dict, Mark, Operator, File, Save };
    Type type = Null;
    bool exec = false;        // executable (procedure, executable name)
    qint64 i = 0;
    double r = 0;
    QByteArray name;          // Name, Operator
    StringPtr str; int strStart = 0, strLen = 0;
    ArrayPtr arr; int arrStart = 0, arrLen = 0;
    DictPtr dict;
    FilePtr file;
    int op = -1;

    static Value integer(qint64 v) { Value x; x.type = Int; x.i = v; return x; }
    static Value real(double v) { Value x; x.type = Real; x.r = v; return x; }
    static Value boolean(bool v) { Value x; x.type = Bool; x.i = v; return x; }
    static Value lit(const QByteArray &n) { Value x; x.type = Name; x.name = n; return x; }
    static Value execName(const QByteArray &n) { Value x; x.type = Name; x.name = n; x.exec = true; return x; }
    static Value mark() { Value x; x.type = Mark; return x; }
    static Value string(const QByteArray &b) { Value x; x.type = String; x.str = std::make_shared<StringData>(); x.str->bytes = b; x.strLen = b.size(); return x; }
    static Value array(std::vector<Value> items, bool executable = false) { Value x; x.type = Array; x.arr = std::make_shared<ArrayData>(); x.arr->items = std::move(items); x.arrLen = int(x.arr->items.size()); x.exec = executable; return x; }
    static Value dictionary(DictPtr d) { Value x; x.type = Dict; x.dict = std::move(d); return x; }
    double number() const { return type == Int ? double(i) : r; }
    bool isNumber() const { return type == Int || type == Real; }
    QByteArray bytes() const { return type == String && str ? str->bytes.mid(strStart, strLen) : QByteArray(); }
    Value at(int k) const { return arr && k >= 0 && k < arrLen ? arr->items[size_t(arrStart + k)] : Value(); }
    void set(int k, const Value &v) { if (arr && k >= 0 && k < arrLen) arr->items[size_t(arrStart + k)] = v; }
    QByteArray keyString() const {
        switch (type) {
        case Name: return name;
        case String: return bytes();
        case Int: return QByteArray::number(i);
        case Real: return QByteArray::number(r);
        case Bool: return i ? "true" : "false";
        default: return QByteArray("\x01") + QByteArray::number(qint64(reinterpret_cast<quintptr>(arr ? (void *)arr.get() : dict ? (void *)dict.get() : (void *)this)));
        }
    }
};
struct DictData { std::unordered_map<QByteArray, Value> map; std::vector<QByteArray> order; bool readOnly = false;
    DictData() = default; DictData(const DictData &) = default; ~DictData();
    void put(const QByteArray &k, const Value &v) { if (!map.count(k)) order.push_back(k); map[k] = v; }
    const Value *get(const QByteArray &k) const { auto it = map.find(k); return it == map.end() ? nullptr : &it->second; }
};

// Arrays and dictionaries are released from a work list, not by recursion,
// so a program that nests them a million deep cannot overflow the stack.
// A container released while the list is draining hands its nested
// containers to the list instead of releasing them itself.
thread_local std::vector<Value> *releasePending = nullptr;
template <class Collect> void releaseNested(Collect collect) {
    if (releasePending) { collect(*releasePending); return; }
    std::vector<Value> pending;
    releasePending = &pending;
    collect(pending);
    while (!pending.empty()) { Value v = std::move(pending.back()); pending.pop_back(); }
    releasePending = nullptr;
}
ArrayData::~ArrayData() {
    releaseNested([this](std::vector<Value> &out) { for (Value &v : items) if (v.arr || v.dict) out.push_back(std::move(v)); });
}
DictData::~DictData() {
    releaseNested([this](std::vector<Value> &out) { for (auto &kv : map) if (kv.second.arr || kv.second.dict) out.push_back(std::move(kv.second)); });
}

struct PsError { QByteArray name; QByteArray where; };
struct PsExit {};
struct PsStop {};
struct PsUnsupported { QByteArray operation; };

// ── scanner ──────────────────────────────────────────────────────────────

class Scanner {
public:
    explicit Scanner(const QByteArray &src) : m_src(src) {}
    int pos = 0;
    const QByteArray &source() const { return m_src; }
    bool atEnd() const { return pos >= m_src.size(); }
    // The next token, or Null at the end. Procedures come back whole.
    Value next() {
      // A stray delimiter (such as an unmatched ')') is skipped in a loop, not by recursion.
      while (true) {
        ImportBudget::charge(ImportBudget::Operations,1);
        skipSpace();
        if (atEnd()) return Value();
        const char c = m_src[pos];
        if (c == '(') return readString();
        if (c == '<') {
            if (pos + 1 < m_src.size() && m_src[pos + 1] == '<') { pos += 2; return Value::execName("<<"); }
            if (pos + 1 < m_src.size() && m_src[pos + 1] == '~') return readAscii85();
            return readHex();
        }
        if (c == '>' && pos + 1 < m_src.size() && m_src[pos + 1] == '>') { pos += 2; return Value::execName(">>"); }
        if (c == '[' || c == ']') { ++pos; return Value::execName(QByteArray(1, c)); }
        if (c == '{') { ++pos; return readProcedure(); }
        if (c == '}') { ++pos; return Value::execName("}"); }
        if (c == '/') {
            ++pos;
            bool immediate = false;
            if (pos < m_src.size() && m_src[pos] == '/') { ++pos; immediate = true; }
            const QByteArray n = readRegular();
            Value v = Value::lit(n); if (immediate) v.exec = true, v.i = 1;   // i=1 marks //immediate
            return v;
        }
        const QByteArray tok = readRegular();
        if (tok.isEmpty()) { ++pos; continue; }
        return numberOrName(tok);
      }
    }
    QByteArray readLine() {
        int start = pos;
        while (pos < m_src.size() && m_src[pos] != '\n' && m_src[pos] != '\r') ++pos;
        QByteArray line = m_src.mid(start, pos - start);
        if (pos < m_src.size() && m_src[pos] == '\r') ++pos;
        if (pos < m_src.size() && m_src[pos] == '\n') ++pos;
        return line;
    }
    QByteArray readRaw(int n) { QByteArray b = m_src.mid(pos, n); pos += b.size(); return b; }
    // Skip a single whitespace after an operator such as readstring's data start.
    void skipOneSpace() { if (pos < m_src.size() && isspace(uchar(m_src[pos]))) ++pos; }
    static Value numberOrName(const QByteArray &tok) {
        bool ok = false;
        const qlonglong iv = tok.toLongLong(&ok);
        if (ok) return Value::integer(iv);
        const double dv = tok.toDouble(&ok);
        if (ok && (tok.contains('.') || tok.contains('e') || tok.contains('E'))) return Value::real(dv);
        // radix numbers 16#FF
        const int hash = tok.indexOf('#');
        if (hash > 0) { bool okb = false; const int base = tok.left(hash).toInt(&okb); if (okb && base >= 2 && base <= 36) { const qlonglong v = tok.mid(hash + 1).toLongLong(&ok, base); if (ok) return Value::integer(v); } }
        return Value::execName(tok);
    }
private:
    // Retain temporary slices too; QByteArray shares the backing storage.
    const QByteArray m_src;
    int m_depth=0;
    static bool isDelim(char c) { return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}' || c == '/' || c == '%'; }
    void skipSpace() {
        while (pos < m_src.size()) {
            const char c = m_src[pos];
            if (isspace(uchar(c)) || c == 0) ++pos;
            else if (c == '%') { while (pos < m_src.size() && m_src[pos] != '\n' && m_src[pos] != '\r') ++pos; }
            else break;
        }
    }
    QByteArray readRegular() {
        const int start = pos;
        while (pos < m_src.size() && !isspace(uchar(m_src[pos])) && !isDelim(m_src[pos])) ++pos;
        return m_src.mid(start, pos - start);
    }
    Value readString() {
        ++pos; int depth = 1; QByteArray out;
        while (pos < m_src.size()) {
            char c = m_src[pos++];
            if (c == '\\') {
                if (pos >= m_src.size()) break;
                c = m_src[pos++];
                switch (c) {
                case 'n': out += '\n'; break; case 'r': out += '\r'; break; case 't': out += '\t'; break; case 'b': out += '\b'; break; case 'f': out += '\f'; break;
                case '\n': break; case '\r': if (pos < m_src.size() && m_src[pos] == '\n') ++pos; break;
                default:
                    if (c >= '0' && c <= '7') { int v = c - '0'; for (int k = 0; k < 2 && pos < m_src.size() && m_src[pos] >= '0' && m_src[pos] <= '7'; ++k) v = v * 8 + (m_src[pos++] - '0'); out += char(v); }
                    else out += c;
                }
            } else if (c == '(') { ++depth; out += c; }
            else if (c == ')') { if (--depth == 0) break; out += c; }
            else out += c;
        }
        return Value::string(out);
    }
    Value readHex() {
        ++pos; QByteArray hex;
        while (pos < m_src.size() && m_src[pos] != '>') { if (isxdigit(uchar(m_src[pos]))) hex += m_src[pos]; ++pos; }
        ++pos;
        if (hex.size() % 2) hex += '0';
        return Value::string(QByteArray::fromHex(hex));
    }
    Value readAscii85() {
        pos += 2; const int start = pos;
        const int end = m_src.indexOf("~>", pos);
        const int stop = end < 0 ? m_src.size() : end;
        QByteArray data = decode85(m_src.mid(start, stop - start), true);
        pos = end < 0 ? m_src.size() : end + 2;
        return Value::string(data);
    }
public:
    static QByteArray decode85(const QByteArray &in, bool charge = false) {
        QByteArray out; quint32 tuple = 0; int count = 0; qsizetype charged = 0;
        for (char c : in) {
            if (charge && out.size() - charged >= 65536) { ImportBudget::charge(ImportBudget::Decoded, out.size() - charged); charged = out.size(); }
            if (isspace(uchar(c))) continue;
            if (c == 'z' && count == 0) { out.append(4, '\0'); continue; }
            if (c < '!' || c > 'u') continue;
            tuple = tuple * 85 + quint32(c - '!');
            if (++count == 5) { for (int k = 3; k >= 0; --k) out += char((tuple >> (8 * k)) & 0xFF); tuple = 0; count = 0; }
        }
        if (count > 0) { for (int k = count; k < 5; ++k) tuple = tuple * 85 + 84; for (int k = 3; k >= 5 - count; --k) out += char((tuple >> (8 * k)) & 0xFF); }
        if (charge) ImportBudget::charge(ImportBudget::Decoded, out.size() - charged);
        return out;
    }
private:
    Value readProcedure() {
        if(++m_depth>128)throw PsError{"limitcheck","procedure nesting"};
        struct Depth {int &value;~Depth(){--value;}} depth{m_depth};
        std::vector<Value> items;
        while (true) {
            Value v = next();
            if (v.type == Value::Null) break;
            if (v.type == Value::Name && v.exec && v.name == "}") break;
            ImportBudget::charge(ImportBudget::Decoded,sizeof(Value));
            items.push_back(v);
        }
        return Value::array(std::move(items), true);
    }
};

// A file object: the main program, or a filter over it.
struct FileData {
    Scanner *scanner = nullptr;      // the program file
    QByteArray buffer; int bufPos = 0; bool isFilter = false; bool eof = false;
    QByteArray readAll(int n) {
        if (!isFilter) return scanner ? scanner->readRaw(n) : QByteArray();
        QByteArray b = buffer.mid(bufPos, n); bufPos += b.size(); if (bufPos >= buffer.size()) eof = true; return b;
    }
};

// ── graphics state ───────────────────────────────────────────────────────

struct FontInfo {
    DictPtr dict;
    QTransform matrix;         // glyph space → user space
    QString family; int weight = 400; bool italic = false;
    bool type3 = false;
    Value encoding;            // array of names, or null
};
struct GState {
    // Illustrator 8 process-colour operators: the inks a paint was set with,
    // kept on the SVG so a re-export sends the same inks.
    bool hasInks = false, hasStrokeInks = false;
    std::array<double, 4> inks{}, strokeInks{};
    Paint fillInk, strokeInk;
    PdfBlend::Components aiFillComponents{};
    int aiFillChannels=0;
    bool fillOverprint = false, strokeOverprint = false;
    QTransform ctm;
    QColor color = Qt::black;
    QColor strokeColor = Qt::black;   // Illustrator keeps fill and stroke colours apart
    bool aiClipMarked = false;        // Illustrator: the current path is a mask (W) awaiting its render operator
    QString pattern;           // url() when a pattern is set
    SvgBuilder::Stroke pen;
    int openGroups = 0;
    FontInfo font;
    QPainterPath path;         // device space
    QPointF current; bool hasCurrent = false;
    std::vector<QPainterPath> clips;
    QByteArray colorSpace = "DeviceGray"; Value colorSpaceValue;
    double flat = 1;
};

QString familyFor(const QByteArray &fontName, int *weight, bool *italic) {
    QString n = QString::fromLatin1(fontName);
    const QString lower = n.toLower();
    *italic = lower.contains(QLatin1String("italic")) || lower.contains(QLatin1String("oblique"));
    // The same weights the PDF reader gives these style words.
    const auto has = [&](const char *word) { return lower.contains(QLatin1String(word)); };
    *weight = has("black") || has("heavy") ? 900 : has("extrabold") || has("ultrabold") ? 800 : has("semibold") || has("demibold") ? 600
        : has("bold") ? 700 : has("medium") ? 500 : has("light") ? 300 : has("thin") ? 100 : 400;
    QString fam = n.section(QLatin1Char('-'), 0, 0);
    for (const char *w : {"Bold", "Italic", "Oblique", "Regular", "Roman", "Light", "Black", "MT", "PS"}) if (fam.endsWith(QLatin1String(w)) && fam.size() > int(strlen(w))) fam.chop(int(strlen(w)));
    QString spaced;
    for (int i = 0; i < fam.size(); ++i) { if (i > 0 && fam[i].isUpper() && fam[i - 1].isLower()) spaced += QLatin1Char(' '); spaced += fam[i]; }
    static const QHash<QString, QString> aliases = {{"Times", "Times New Roman"}, {"Courier", "Courier New"}, {"Helvetica", "Helvetica"}, {"Palatino", "Palatino"}, {"New Century Schlbk", "New Century Schoolbook"}, {"Avant Garde", "Avant Garde"}};
    return aliases.value(spaced.trimmed(), spaced.trimmed().isEmpty() ? QStringLiteral("Helvetica") : spaced.trimmed());
}

// StandardEncoding as glyph names (Appendix E); the rest of the table is empty.
Value standardEncoding() {
    std::vector<Value> names(256);
    static const char *low[] = {"space", "exclam", "quotedbl", "numbersign", "dollar", "percent", "ampersand", "quoteright", "parenleft", "parenright", "asterisk", "plus", "comma", "hyphen", "period", "slash",
        "zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine", "colon", "semicolon", "less", "equal", "greater", "question", "at",
        "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z", "bracketleft", "backslash", "bracketright", "asciicircum", "underscore", "quoteleft",
        "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o", "p", "q", "r", "s", "t", "u", "v", "w", "x", "y", "z", "braceleft", "bar", "braceright", "asciitilde"};
    for (int i = 32; i <= 126; ++i) names[size_t(i)] = Value::lit(low[i - 32]);
    static const std::pair<int, const char *> high[] = {{161, "exclamdown"}, {162, "cent"}, {163, "sterling"}, {164, "fraction"}, {165, "yen"}, {166, "florin"}, {167, "section"}, {168, "currency"}, {169, "quotesingle"},
        {170, "quotedblleft"}, {171, "guillemotleft"}, {172, "guilsinglleft"}, {173, "guilsinglright"}, {174, "fi"}, {175, "fl"}, {177, "endash"}, {178, "dagger"}, {179, "daggerdbl"}, {180, "periodcentered"}, {182, "paragraph"},
        {183, "bullet"}, {184, "quotesinglbase"}, {185, "quotedblbase"}, {186, "quotedblright"}, {187, "guillemotright"}, {188, "ellipsis"}, {189, "perthousand"}, {191, "questiondown"}, {193, "grave"}, {194, "acute"},
        {195, "circumflex"}, {196, "tilde"}, {197, "macron"}, {198, "breve"}, {199, "dotaccent"}, {200, "dieresis"}, {202, "ring"}, {203, "cedilla"}, {205, "hungarumlaut"}, {206, "ogonek"}, {207, "caron"}, {208, "emdash"},
        {225, "AE"}, {227, "ordfeminine"}, {232, "Lslash"}, {233, "Oslash"}, {234, "OE"}, {235, "ordmasculine"}, {241, "ae"}, {245, "dotlessi"}, {248, "lslash"}, {249, "oslash"}, {250, "oe"}, {251, "germandbls"}};
    for (const auto &h : high) names[size_t(h.first)] = Value::lit(h.second);
    for (auto &v : names) if (v.type == Value::Null) v = Value::lit(".notdef");
    return Value::array(std::move(names));
}
Value isoLatin1Encoding() {
    Value v = standardEncoding();
    static const char *latin[] = {"space", "exclamdown", "cent", "sterling", "currency", "yen", "brokenbar", "section", "dieresis", "copyright", "ordfeminine", "guillemotleft", "logicalnot", "hyphen", "registered", "macron",
        "degree", "plusminus", "twosuperior", "threesuperior", "acute", "mu", "paragraph", "periodcentered", "cedilla", "onesuperior", "ordmasculine", "guillemotright", "onequarter", "onehalf", "threequarters", "questiondown",
        "Agrave", "Aacute", "Acircumflex", "Atilde", "Adieresis", "Aring", "AE", "Ccedilla", "Egrave", "Eacute", "Ecircumflex", "Edieresis", "Igrave", "Iacute", "Icircumflex", "Idieresis", "Eth", "Ntilde", "Ograve", "Oacute",
        "Ocircumflex", "Otilde", "Odieresis", "multiply", "Oslash", "Ugrave", "Uacute", "Ucircumflex", "Udieresis", "Yacute", "Thorn", "germandbls", "agrave", "aacute", "acircumflex", "atilde", "adieresis", "aring", "ae",
        "ccedilla", "egrave", "eacute", "ecircumflex", "edieresis", "igrave", "iacute", "icircumflex", "idieresis", "eth", "ntilde", "ograve", "oacute", "ocircumflex", "otilde", "odieresis", "divide", "oslash", "ugrave",
        "uacute", "ucircumflex", "udieresis", "yacute", "thorn", "ydieresis"};
    for (int i = 160; i <= 255; ++i) v.set(i, Value::lit(latin[i - 160]));
    v.set(39, Value::lit("quotesingle")); v.set(96, Value::lit("grave"));
    return v;
}
QString glyphNameToText(const QByteArray &g);

Value aiData(Scanner &scanner, Value token, int depth = 0) {
    if (depth > 64) throw std::runtime_error("Illustrator text nesting exceeds 64 levels.");
    ImportBudget::charge(ImportBudget::Decoded, sizeof(Value));
    if (token.type == Value::Name && token.exec && (token.name == "<<" || token.name == "[")) {
        const bool dictionary = token.name == "<<";
        auto dict = std::make_shared<DictData>(); std::vector<Value> list;
        while (!scanner.atEnd()) {
            Value next = scanner.next();
            if (next.type == Value::Name && next.exec && next.name == (dictionary ? ">>" : "]"))
                return dictionary ? Value::dictionary(dict) : Value::array(std::move(list));
            if (dictionary) {
                if (next.type != Value::Name || next.exec) throw std::runtime_error("Invalid Illustrator text dictionary.");
                dict->put(next.name, aiData(scanner, scanner.next(), depth+1));
            } else list.push_back(aiData(scanner, next, depth+1));
        }
        throw std::runtime_error("Truncated Illustrator text dictionary.");
    }
    if (token.type == Value::Name && token.exec) {
        if (token.name == "true" || token.name == "false") return Value::boolean(token.name == "true");
        throw std::runtime_error("Unexpected Illustrator text value.");
    }
    if (token.type == Value::Null) throw std::runtime_error("Missing Illustrator text value.");
    return token;
}
Value aiKey(const Value &dict, const char *key) {
    const Value *value = dict.dict ? dict.dict->get(key) : nullptr;
    return value ? *value : Value();
}
bool aiSameData(const Value &a, const Value &b, int depth = 0) {
    ImportBudget::charge(ImportBudget::Operations, 1);
    if (depth > 64 || a.type != b.type || a.exec != b.exec) return false;
    switch (a.type) {
    case Value::Null: return true;
    case Value::Int: case Value::Bool: return a.i == b.i;
    case Value::Real: return std::isfinite(a.r) && a.r == b.r;
    case Value::Name: return a.name == b.name;
    case Value::String: return a.bytes() == b.bytes();
    case Value::Array:
        if (!a.arr || !b.arr || a.arrLen != b.arrLen) return false;
        for (int i = 0; i < a.arrLen; ++i) if (!aiSameData(a.at(i), b.at(i), depth + 1)) return false;
        return true;
    case Value::Dict:
        if (!a.dict || !b.dict || a.dict->map.size() != b.dict->map.size()) return false;
        for (const auto &entry : a.dict->map) {
            const auto *other = b.dict->get(entry.first);
            if (!other || !aiSameData(entry.second, *other, depth + 1)) return false;
        }
        return true;
    default: return false;
    }
}
QString aiString(const Value &value) {
    const QByteArray bytes = value.bytes();
    if (bytes.startsWith("\xfe\xff")) {
        QString text; text.reserve((bytes.size()-2)/2);
        for (qsizetype i=2; i+1<bytes.size(); i+=2) text += QChar(qFromBigEndian<quint16>(bytes.constData()+i));
        return text;
    }
    return QString::fromLatin1(bytes);
}

QString illustratorArtworkName(const QByteArray &bytes, bool xmlUid = true);

// ── the interpreter ──────────────────────────────────────────────────────

class Interp {
public:
    Interp(SvgBuilder &b, const QByteArray &program, ImportReport *report, bool illustrator = false) : m_b(b), m_scanner(program), m_report(report) {
        m_file = std::make_shared<FileData>(); m_file->scanner = &m_scanner;
        m_illustrator = illustrator; m_aiLenient = illustrator;
        m_systemdict = std::make_shared<DictData>(); m_userdict = std::make_shared<DictData>(); m_globaldict = std::make_shared<DictData>();
        m_fontDirectory = std::make_shared<DictData>(); m_errordict = std::make_shared<DictData>(); m_statusdict = std::make_shared<DictData>();
        installOperators();
        if (illustrator) installIllustratorOperators();
        m_systemdict->put("systemdict", Value::dictionary(m_systemdict));
        m_systemdict->put("userdict", Value::dictionary(m_userdict));
        m_systemdict->put("globaldict", Value::dictionary(m_globaldict));
        m_systemdict->put("FontDirectory", Value::dictionary(m_fontDirectory));
        m_systemdict->put("errordict", Value::dictionary(m_errordict));
        m_systemdict->put("statusdict", Value::dictionary(m_statusdict));
        m_systemdict->put("$error", Value::dictionary(std::make_shared<DictData>()));
        m_systemdict->put("StandardEncoding", standardEncoding());
        m_systemdict->put("ISOLatin1Encoding", isoLatin1Encoding());
        m_systemdict->put("null", Value());
        m_systemdict->put("true", Value::boolean(true));
        m_systemdict->put("false", Value::boolean(false));
        m_systemdict->put("languagelevel", Value::integer(2));
        m_systemdict->put("version", Value::string("3010"));
        m_systemdict->put("product", Value::string("OmaVector PostScript"));
        m_systemdict->put("revision", Value::integer(1));
        m_systemdict->put("serialnumber", Value::integer(1));
        m_dicts = {m_systemdict, m_globaldict, m_userdict};
        m_gs.ctm = QTransform();
        m_gs.font = builtinFont("Helvetica", 1);
    }
    void setPageBox(const QRectF &box) { m_pageBox = box; }
    void setSymbolOrigin(const QPointF &origin) { m_aiSymbolOrigin=origin; }
    void setModernIllustrator(bool cmyk = false, const QByteArray &profile = {}, const QByteArray &rgbProfile = {}) {
        m_aiModern = true; m_aiCmyk = cmyk; m_aiCmykProfile = profile; m_aiRgbProfile=rgbProfile;
    }
    // Approximate records the strict reader refuses; see PsImport::toSvgIllustratorPrivate.
    void setTolerant(bool tolerant) { m_aiTolerant = tolerant; }
    void setFontProvider(const PsImport::FontProvider &fonts) { m_aiFontProvider=fonts; }
    QString nativeBlendSpace(QString requested) {
        if (requested.isEmpty()) requested=m_aiCmyk ? QStringLiteral("cmyk") : QStringLiteral("rgb");
        if (requested==QLatin1String("cmyk")) { aiCmyk(0,0,0,0); return m_aiCmykSpace; }
        if (requested==QLatin1String("rgb")) {
            aiRgb(0,0,0);
            // Preserve the ICC paint samples, while keeping a standard sRGB
            // page in the canonical context used for native layer promotion.
            // Retained raster samples require the native source-paint context:
            // promoting it into an SVG root changes their blend interpretation.
            if (!m_aiRetainedRaster && !m_aiRgbProfile.isEmpty() && QColorSpace::fromIccProfile(m_aiRgbProfile)==QColorSpace(QColorSpace::SRgb))
                return QStringLiteral("rgb");
            return m_aiRgbSpace;
        }
        return requested;
    }
    bool run(QString *error) {
        try {
            while (true) {
                Value v = m_scanner.next();
                if (v.type == Value::Null && m_scanner.atEnd()) break;
                if (v.type == Value::Null) continue;
                execute(v, true);
                if (m_stopped) break;
            }
            if (m_aiGradientPreset) unsupported("incomplete gradient preset");
            if (!m_aiTabletData.isEmpty()) unsupported("incomplete Illustrator tablet data");
        } catch (const PsUnsupported &e) {
            if (error) *error = QStringLiteral("PostScript operation %1 requires complete conversion").arg(QString::fromLatin1(e.operation));
            closeAll(); return false;
        } catch (const PsError &e) {
            if (error) *error = QStringLiteral("PostScript %1 in %2").arg(QString::fromLatin1(e.name), QString::fromLatin1(e.where));
            closeAll(); return false;
        } catch (const PsStop &) {
            if (error) *error = QStringLiteral("PostScript stopped");
            closeAll(); return false;
        } catch (const PsExit &) {
        } catch (const std::exception &e) {
            if (error) *error = QString::fromUtf8(e.what());
            closeAll(); return false;
        }
        closeAll();
        if (!m_aiAllParagraphStyles.isEmpty()) {
            const QString json=QString::fromUtf8(QJsonDocument(ParagraphStyles::toJson(m_aiAllParagraphStyles)).toJson(QJsonDocument::Compact));
            out().appendDocumentMetadata(QStringLiteral("<omavector:paragraph-style-resources>%1</omavector:paragraph-style-resources>").arg(json.toHtmlEscaped()));
        }
        if (m_aiOmittedUnusedTextStyles && m_report)
            m_report->add("ai.unused-effect-text-styles", "changed", 1, "Unused effect text styles",
                "Unused Illustrator text style definitions and effect-input metadata are not retained. The saved artwork was imported without activating these unsupported text styles.");
        return true;
    }
    // systemdict refers to itself, and a program can build its own cycles, so
    // every container still reachable is emptied here or it would never be freed.
    ~Interp() {
        std::vector<ArrayPtr> arrays; std::vector<DictPtr> dicts; std::unordered_set<const void *> seen;
        std::vector<Value> work(m_ops.begin(), m_ops.end());
        auto addDict = [&](const DictPtr &d) { if (d && seen.insert(d.get()).second) dicts.push_back(d); };
        for (const DictPtr &d : m_dicts) addDict(d);
        for (const DictPtr &d : {m_systemdict, m_userdict, m_globaldict, m_fontDirectory, m_errordict, m_statusdict}) addDict(d);
        auto addState = [&](const GState &g) { work.push_back(g.colorSpaceValue); work.push_back(g.font.encoding); addDict(g.font.dict); };
        addState(m_gs); for (const GState &g : m_gstack) addState(g);
        for (size_t next = 0; !work.empty() || next < dicts.size() || next < arrays.size();) {
            if (!work.empty()) {
                Value v = std::move(work.back()); work.pop_back();
                if (v.arr && seen.insert(v.arr.get()).second) arrays.push_back(v.arr);
                addDict(v.dict);
                continue;
            }
            // Expand one collected container per pass: arrays and dictionaries share the cursor.
            if (next < arrays.size()) for (const Value &c : arrays[next]->items) if (c.arr || c.dict) work.push_back(c);
            if (next < dicts.size()) for (const auto &kv : dicts[next]->map) if (kv.second.arr || kv.second.dict) work.push_back(kv.second);
            ++next;
        }
        for (const ArrayPtr &a : arrays) a->items.clear();
        for (const DictPtr &d : dicts) { d->map.clear(); d->order.clear(); }
    }
    bool drewSomething() const { return !m_b.isEmpty(); }
    bool sawShowpage() const { return m_showpage; }

private:
    SvgBuilder &m_b; Scanner m_scanner; ImportReport *m_report; FilePtr m_file;
    std::vector<Value> m_ops;
    std::vector<DictPtr> m_dicts;
    DictPtr m_systemdict, m_userdict, m_globaldict, m_fontDirectory, m_errordict, m_statusdict;
    GState m_gs; std::vector<GState> m_gstack;
    std::vector<std::function<void()>> m_operators;
    std::unordered_map<QByteArray, int> m_opIndex;
    QRectF m_pageBox = QRectF(0, 0, 612, 792);
    bool m_stopped = false, m_showpage = false, m_packing = false;
    int m_execDepth = 0;
    std::mt19937 m_rng{12345};

    // ── stack helpers
    [[noreturn]] void fail(const char *name, const char *where = "") { throw PsError{name, where}; }
    [[noreturn]] void unsupported(const char *name) { throw PsUnsupported{name}; }
    Value pop(const char *where = "") { if (m_ops.empty()) fail("stackunderflow", where); Value v = std::move(m_ops.back()); m_ops.pop_back(); return v; }
    double popNum(const char *where = "") { Value v = pop(where); if (!v.isNumber()) fail("typecheck", where); return v.number(); }
    // Integers outside the 32-bit range PostScript implementations use are a rangecheck,
    // never an undefined conversion.
    int popInt(const char *where = "") { const double d = std::round(popNum(where)); if (!std::isfinite(d) || d < INT_MIN || d > INT_MAX) fail("rangecheck", where); return int(d); }
    qint64 popInt64(const char *where = "") { const Value v = pop(where); if (v.type == Value::Int) return v.i; if (v.type != Value::Real) fail("typecheck", where); const double d = std::round(v.r); if (!std::isfinite(d) || std::abs(d) >= 9.2e18) fail("rangecheck", where); return qint64(d); }
    // A number as an index or a 64-bit integer: truncated, and a rangecheck when it cannot be represented.
    int intOf(const Value &v, const char *where = "") { const double d = v.number(); if (!std::isfinite(d) || d <= -2147483649.0 || d >= 2147483648.0) fail("rangecheck", where); return int(d); }
    qint64 int64Of(const Value &v, const char *where = "") { if (v.type == Value::Int) return v.i; const double d = v.number(); if (!std::isfinite(d) || std::abs(d) >= 9.2e18) fail("rangecheck", where); return qint64(d); }
    qint64 popTrunc64(const char *where = "") { const Value v = pop(where); if (!v.isNumber()) fail("typecheck", where); return int64Of(v, where); }
    static constexpr size_t kMaxOperands = 65536;
    void push(Value v) { if (m_ops.size() >= kMaxOperands) fail("stackoverflow"); m_ops.push_back(std::move(v)); }
    // Pushing `count` values at once: charged to the work budget and checked against the stack limit first.
    void reserveOperands(qint64 count, const char *where) { ImportBudget::charge(ImportBudget::Operations, std::max<qint64>(0, count)); if (count > qint64(kMaxOperands) - qint64(m_ops.size())) fail("stackoverflow", where); }
    Value &top(const char *where = "") { if (m_ops.empty()) fail("stackunderflow", where); return m_ops.back(); }

    // ── dictionaries
    const Value *lookup(const QByteArray &key) const {
        for (auto it = m_dicts.rbegin(); it != m_dicts.rend(); ++it) if (const Value *v = (*it)->get(key)) return v;
        return nullptr;
    }
    DictPtr where(const QByteArray &key) const {
        for (auto it = m_dicts.rbegin(); it != m_dicts.rend(); ++it) if ((*it)->get(key)) return *it;
        return nullptr;
    }
    void def(const QByteArray &key, const Value &v) { m_dicts.back()->put(key, v); }
    // Return the dictionary stack to a saved depth. It only ever shrinks: a
    // procedure that cleared the stack must not leave null dictionaries behind.
    void restoreDicts(size_t saved) { if (m_dicts.size() > saved) m_dicts.resize(saved); }
    // Run a named operator as the program currently defines it.
    void callNamed(const char *name) { const Value *v = lookup(name); if (!v) fail("undefined", name); const Value found = *v; execValue(found); }

    // ── execution
    // Every path that re-enters execution (procedures, name chains, executable
    // strings and files) shares one depth limit.
    struct ExecDepth {
        int &depth;
        explicit ExecDepth(Interp &in) : depth(in.m_execDepth) { if (depth >= 2000) in.fail("execstackoverflow"); ++depth; }
        ~ExecDepth() { --depth; }
        ExecDepth(const ExecDepth &) = delete; ExecDepth &operator=(const ExecDepth &) = delete;
    };
    void execute(const Value &v, bool direct) {
        if (v.type == Value::Name && v.exec) {
            if(!m_aiTabletData.isEmpty() && v.name!="XD") unsupported("interrupted Illustrator tablet data");
            if(v.name!="Xt" && v.name!="XD" && v.name!="OVaiName")m_aiTabletTarget=-1;
            // XMLUID and Mask can occur in either order in one artwork
            // dictionary. A named target is usable only by the immediately
            // following mask, with its boolean operands between them.
            if (v.name!="true" && v.name!="false" && v.name!="OVaiOpacityMask") m_aiNamedMaskTarget=-1;
            // A named object's mask and postfix Xy/[stroke-state]/Xd/XW
            // appearance may follow in that same dictionary. Graphics-state
            // resets emitted between Xy and XW draw nothing and keep the target.
            if (v.name!="true" && v.name!="false" && v.name!="OVaiOpacityMask"
                && v.name!="Xy" && v.name!="Xd" && v.name!="XW" && v.name!="OVaiUnusedPointEffect"
                && v.name!="J" && v.name!="j" && v.name!="w" && v.name!="M"
                && v.name!="[" && v.name!="]" && v.name!="d" && v.name!="XR") m_aiNamedAppearanceTarget=-1;
            if (m_aiGradientPreset) {
                static const char *next[] = {"", "Bb", "Bg", "BB", "XW", "Bh"};
                // A default paint without a gradient goes straight to its group marker.
                // A fill preset can describe a linear gradient, omitting the
                // radial highlight record. Its named definition is still
                // checked by Bg before the preset is accepted.
                const bool linearFill=m_aiGradientPreset==5 && m_aiGradientPresetFill && v.name=="Bg";
                if (v.i || (v.name != next[m_aiGradientPreset] && !linearFill && !(m_aiGradientPreset == 1 && v.name == "XW"))) unsupported("gradient preset operation");
                if (linearFill) m_aiGradientPresetRadial=false;
            }
            if (v.i == 1) { const Value *r = lookup(v.name); if (!r) fail("undefined", v.name.constData()); push(*r); return; }   // //name
            const Value *r = lookup(v.name);
            if (!r) { if (m_aiLenient) return; fail("undefined", v.name.constData()); }
            Value found = *r;
            if (found.type == Value::Operator) { runOperator(found); return; }
            if (found.type == Value::Array && found.exec) { runProcedure(found); return; }
            if (found.type == Value::Name && found.exec) { ExecDepth depth(*this); ImportBudget::charge(ImportBudget::Operations, 1); execute(found, false); return; }
            push(found);
            return;
        }
        if (v.type == Value::Operator) { runOperator(v); return; }
        if (v.type == Value::Array && v.exec && !direct) { runProcedure(v); return; }
        push(v);
    }
    void runProcedure(const Value &proc) {
        ImportBudget::charge(ImportBudget::Operations, 1);
        ExecDepth depth(*this);
        for (int k = 0; k < proc.arrLen; ++k) {
            const Value &item = proc.arr->items[size_t(proc.arrStart + k)];
            if (item.type == Value::Array && item.exec) push(item);   // nested procedure bodies are data until exec'd
            else execute(item, false);
        }
    }
    void runOperator(const Value &v) { ImportBudget::charge(ImportBudget::Operations, 1); if (v.op >= 0 && v.op < int(m_operators.size())) m_operators[size_t(v.op)](); }
    void execValue(const Value &v) {
        // `exec`: procedures run, executable names look up, strings are parsed and run, everything else pushes.
        if (v.type == Value::Array && v.exec) runProcedure(v);
        else if (v.type == Value::String && v.exec) { ExecDepth depth(*this); QByteArray src = v.bytes(); Scanner s(src); while (true) { Value t = s.next(); if (t.type == Value::Null && s.atEnd()) break; execute(t, true); } }
        else if (v.type == Value::File && v.exec) runFile(v.file);
        else execute(v, false);
    }
    void runFile(const FilePtr &f) {
        if (!f || f->isFilter) return;
        ExecDepth depth(*this);
        while (true) { Value t = m_scanner.next(); if (t.type == Value::Null && m_scanner.atEnd()) break; execute(t, true); if (m_stopped) break; }
    }

    // ── graphics helpers
    QPointF dev(double x, double y) const { return m_gs.ctm.map(QPointF(x, y)); }
    QPointF user(const QPointF &d) const { return m_gs.ctm.inverted().map(d); }
    double lineScale() const { return std::sqrt(std::abs(m_gs.ctm.determinant())); }
    void closeAll() { while (!m_gstack.empty()) grestore(); for (int i = 0; i < m_gs.openGroups; ++i) out().endGroup(); m_gs.openGroups = 0; }
    void gsave() { if (m_gstack.size() >= 1024) fail("limitcheck", "gsave"); m_gstack.push_back(m_gs); m_gs.openGroups = 0; }
    void grestore() {
        if (m_gstack.empty()) return;
        for (int i = 0; i < m_gs.openGroups; ++i) out().endGroup();
        QPainterPath keep = m_gs.path; QPointF cur = m_gs.current; bool has = m_gs.hasCurrent;
        m_gs = m_gstack.back(); m_gstack.pop_back();
        // The current path survives grestore in PostScript.
        m_gs.path = keep; m_gs.current = cur; m_gs.hasCurrent = has;
    }
    QString paint() const { return m_gs.pattern.isEmpty() ? SvgBuilder::colorName(m_gs.color) : m_gs.pattern; }
    SvgBuilder::Stroke devicePen() const {
        SvgBuilder::Stroke s = m_gs.pen; const double k = lineScale();
        s.width = std::max(0.0, s.width * k); if (s.width < 0.05 && m_gs.pen.width <= 0) s.width = 0.5;   // a zero-width line is the thinnest visible one
        for (qreal &d : s.dash) d *= k; s.dashOffset *= k;
        return s;
    }
    void needCurrent(const char *op) { if (!m_gs.hasCurrent) fail("nocurrentpoint", op); }
    void moveTo(double x, double y) { m_gs.current = dev(x, y); m_gs.hasCurrent = true; m_gs.path.moveTo(m_gs.current); }
    void lineTo(double x, double y) { needCurrent("lineto"); m_gs.current = dev(x, y); m_gs.path.lineTo(m_gs.current); }
    void curveTo(double x1, double y1, double x2, double y2, double x3, double y3) { needCurrent("curveto"); m_gs.current = dev(x3, y3); m_gs.path.cubicTo(dev(x1, y1), dev(x2, y2), m_gs.current); }
    void arc(double x, double y, double r, double a1, double a2, bool ccw) {
        // Device-space arc through user-space transform: sample as cubic segments.
        // At most one full turn in the arc's direction, however far apart the angles are.
        double total = a2 - a1;
        if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(r) || !std::isfinite(a1) || !std::isfinite(total)) fail("rangecheck", ccw ? "arc" : "arcn");
        if (ccw && total < 0) { total = std::fmod(total, 360.0); if (total < 0) total += 360; }
        if (!ccw && total > 0) { total = std::fmod(total, 360.0); if (total > 0) total -= 360; }
        total = std::clamp(total, -360.0, 360.0);
        a1 = std::fmod(a1, 360.0);
        const int segs = std::max(1, int(std::ceil(std::abs(total) / 90.0)));
        const double step = total / segs;
        const QPointF startPt(x + r * std::cos(a1 * M_PI / 180), y + r * std::sin(a1 * M_PI / 180));
        if (m_gs.hasCurrent) lineTo(startPt.x(), startPt.y()); else moveTo(startPt.x(), startPt.y());
        for (int s = 0; s < segs; ++s) {
            const double t0 = (a1 + step * s) * M_PI / 180, t1 = (a1 + step * (s + 1)) * M_PI / 180;
            const double k = 4.0 / 3.0 * std::tan((t1 - t0) / 4);
            const QPointF p0(x + r * std::cos(t0), y + r * std::sin(t0)), p3(x + r * std::cos(t1), y + r * std::sin(t1));
            const QPointF p1(p0.x() - k * r * std::sin(t0), p0.y() + k * r * std::cos(t0)), p2(p3.x() + k * r * std::sin(t1), p3.y() - k * r * std::cos(t1));
            curveTo(p1.x(), p1.y(), p2.x(), p2.y(), p3.x(), p3.y());
        }
    }
    void fillPath(bool evenOdd) { out().fillPath(m_gs.path, QTransform(), paint(), evenOdd, 1); m_gs.path = QPainterPath(); m_gs.hasCurrent = false; }
    void strokePath() { out().strokePath(m_gs.path, QTransform(), paint(), devicePen(), 1); m_gs.path = QPainterPath(); m_gs.hasCurrent = false; }
    void clipPath(bool evenOdd) {
        if (m_gs.path.isEmpty()) return;
        const QString id = out().addClip(m_gs.path, QTransform(), evenOdd);
        out().beginGroup(QString(), id); ++m_gs.openGroups;
        m_gs.clips.push_back(m_gs.path);
    }

    // ── colour
    void setRgb(double r, double g, double b) { m_gs.color = QColor::fromRgbF(std::clamp(r, 0.0, 1.0), std::clamp(g, 0.0, 1.0), std::clamp(b, 0.0, 1.0)); m_gs.pattern.clear(); m_gs.hasInks = false; }
    void setCmyk(double c, double m, double y, double k) { const auto rgb = DeviceCmyk::toRgb(c, m, y, k); setRgb(rgb[0], rgb[1], rgb[2]); }
    int colorSpaceComponents(const Value &cs) {
        QByteArray fam = cs.type == Value::Name ? cs.name : cs.type == Value::Array && cs.arrLen > 0 ? cs.at(0).name : QByteArray("DeviceGray");
        if (fam == "DeviceRGB" || fam == "CalRGB" || fam == "Lab") return 3;
        if (fam == "DeviceCMYK") return 4;
        if (fam == "DeviceN" && cs.type == Value::Array && cs.arrLen > 1) return std::max(1, cs.at(1).arrLen);
        if (fam == "Pattern") return 0;
        return 1;
    }
    void setColorFromSpace(std::vector<double> comps, int depth = 0) {
        // Colour-space arrays are mutable and may contain themselves.
        if (depth > 8) fail("limitcheck", "colour space nesting");
        const Value &cs = m_gs.colorSpaceValue;
        QByteArray fam = cs.type == Value::Name ? cs.name : cs.type == Value::Array && cs.arrLen > 0 ? cs.at(0).name : QByteArray("DeviceGray");
        auto at = [&](size_t i, double d = 0) { return i < comps.size() ? comps[i] : d; };
        if(fam!="DeviceRGB" && fam!="DeviceGray" && fam!="Indexed" && fam!="Pattern")unsupported("colour space");
        if (fam == "DeviceRGB" || fam == "CalRGB") setRgb(at(0), at(1), at(2));
        else if (fam == "DeviceCMYK") setCmyk(at(0), at(1), at(2), at(3, 0));
        else if (fam == "Separation" || fam == "DeviceN") {
            // Run the tint transform, then colour in the alternate space.
            if (cs.type == Value::Array && cs.arrLen >= 4) {
                const size_t before = m_ops.size();
                for (double c : comps) push(Value::real(c));
                execValue(cs.at(3));
                std::vector<double> alt;
                while (m_ops.size() > before) { alt.push_back(popNum("tint")); }
                std::reverse(alt.begin(), alt.end());
                const Value saved = m_gs.colorSpaceValue; m_gs.colorSpaceValue = cs.at(2);
                setColorFromSpace(alt, depth + 1);
                m_gs.colorSpaceValue = saved;
            } else { const double t = 1 - std::clamp(at(0), 0.0, 1.0); setRgb(t, t, t); }
        } else if (fam == "Indexed") {
            if (cs.type == Value::Array && cs.arrLen >= 4) {
                const Value hival = cs.at(2);
                if (!hival.isNumber() || !std::isfinite(hival.number()) || hival.number() < 0 || hival.number() > 4095) fail("rangecheck", "Indexed hival");
                const double wanted = at(0);
                const int idx = std::isfinite(wanted) ? int(std::clamp(wanted, 0.0, std::floor(hival.number()))) : 0;
                const Value base = cs.at(1); const int n = colorSpaceComponents(base);
                std::vector<double> out;
                const Value lookup = cs.at(3);
                if (lookup.type == Value::String) { const QByteArray t = lookup.bytes(); for (int k = 0; k < n; ++k) { const qint64 at = qint64(idx) * n + k; out.push_back(at < t.size() ? uchar(t[qsizetype(at)]) / 255.0 : 0); } }
                else { const size_t before = m_ops.size(); push(Value::integer(idx)); execValue(lookup); QByteArray t = m_ops.size() > before ? pop().bytes() : QByteArray(); for (int k = 0; k < n; ++k) out.push_back(k < t.size() ? uchar(t[k]) / 255.0 : 0); }
                const Value saved = m_gs.colorSpaceValue; m_gs.colorSpaceValue = base; setColorFromSpace(out, depth + 1); m_gs.colorSpaceValue = saved;
            }
        } else if (fam == "Pattern") {
            // setpattern went through here with a pattern dictionary on the stack
        } else setRgb(at(0), at(0), at(0));
    }

    // ── fonts
    FontInfo builtinFont(const QByteArray &name, double size) {
        FontInfo f;
        f.dict = std::make_shared<DictData>();
        f.dict->put("FontName", Value::lit(name));
        f.dict->put("FontType", Value::integer(1));
        f.dict->put("FontMatrix", Value::array({Value::real(0.001), Value::real(0), Value::real(0), Value::real(0.001), Value::real(0), Value::real(0)}));
        f.dict->put("Encoding", standardEncoding());
        f.dict->put("FontBBox", Value::array({Value::real(-200), Value::real(-250), Value::real(1000), Value::real(950)}));
        f.dict->put("PaintType", Value::integer(0));
        f.dict->put("CharStrings", Value::dictionary(std::make_shared<DictData>()));
        f.matrix = QTransform(0.001 * size, 0, 0, 0.001 * size, 0, 0);
        f.family = familyFor(name, &f.weight, &f.italic);
        f.encoding = f.dict->get("Encoding") ? *f.dict->get("Encoding") : Value();
        return f;
    }
    FontInfo fontFromDict(const DictPtr &d) {
        FontInfo f; f.dict = d;
        const Value *fm = d->get("FontMatrix");
        f.matrix = fm && fm->type == Value::Array && fm->arrLen >= 6 ? QTransform(fm->at(0).number(), fm->at(1).number(), fm->at(2).number(), fm->at(3).number(), fm->at(4).number(), fm->at(5).number()) : QTransform(0.001, 0, 0, 0.001, 0, 0);
        const Value *fn = d->get("FontName");
        f.family = familyFor(fn && fn->type == Value::Name ? fn->name : QByteArray("Helvetica"), &f.weight, &f.italic);
        const Value *ft = d->get("FontType");
        f.type3 = ft && ft->isNumber() && int(ft->number()) == 3 && (d->get("BuildChar") || d->get("BuildGlyph"));
        f.encoding = d->get("Encoding") ? *d->get("Encoding") : standardEncoding();
        return f;
    }
    QFont qtFont(const FontInfo &f) const { QFont q(f.family); q.setPixelSize(1000); q.setWeight(QFont::Weight(std::clamp(f.weight, 100, 900))); q.setItalic(f.italic); return q; }
    QString glyphText(const FontInfo &f, int code) const {
        const Value g = f.encoding.type == Value::Array ? f.encoding.at(code) : Value();
        if (g.type == Value::Name) { const QString t = glyphNameToText(g.name); if (!t.isEmpty()) return t; }
        return code >= 32 && code < 127 ? QString(QChar(code)) : QString();
    }
    // Draw a string with the current font; ax/ay per glyph, cx/cy for `cchar`.
    void showString(const QByteArray &s, double ax = 0, double ay = 0, int cchar = -1, double cx = 0, double cy = 0, const std::vector<QPointF> *displacements = nullptr, bool draw = true) {
        needCurrent("show");
        FontInfo &f = m_gs.font;
        if (f.type3) { showType3(s, ax, ay, cchar, cx, cy); return; }
        const QFontMetricsF fm(qtFont(f));
        // Glyph space (1000 units) → user space through FontMatrix; the run's
        // origin is the current point.
        const QTransform glyphToUser = f.matrix;
        const double size = std::sqrt(std::abs(glyphToUser.determinant())) * 1000.0;
        if (!std::isfinite(size) || size <= 0) return;
        QString text; QPointF pen = user(m_gs.current);
        QPointF runStart = pen;
        QTransform textMatrix = QTransform(glyphToUser.m11() * 1000 / size, glyphToUser.m12() * 1000 / size, glyphToUser.m21() * 1000 / size, glyphToUser.m22() * 1000 / size, 0, 0) * QTransform::fromTranslate(runStart.x(), runStart.y()) * m_gs.ctm;
        auto flush = [&]() {
            if (draw && !text.isEmpty()) { SvgBuilder::Font face{f.family, f.weight, f.italic}; out().text(text, textMatrix, size, face, paint(), 1); }
            text.clear();
        };
        for (int k = 0; k < s.size(); ++k) {
            const int code = uchar(s[k]);
            const QString g = glyphText(f, code);
            const double w = fm.horizontalAdvance(g.isEmpty() ? QStringLiteral(" ") : g);   // glyph units
            text += g.isEmpty() ? QStringLiteral(" ") : g;
            QPointF adv = glyphToUser.map(QPointF(w, 0)) - glyphToUser.map(QPointF(0, 0));
            if (displacements && k < int(displacements->size())) adv = (*displacements)[size_t(k)];
            adv += QPointF(ax, ay);
            if (code == cchar) adv += QPointF(cx, cy);
            pen += adv;
            // Extra spacing beyond the glyph advance breaks the run so positions stay honest.
            if (displacements || (std::abs(ax) + std::abs(ay) > 1e-9) || code == cchar) { flush(); runStart = pen; textMatrix = QTransform(glyphToUser.m11() * 1000 / size, glyphToUser.m12() * 1000 / size, glyphToUser.m21() * 1000 / size, glyphToUser.m22() * 1000 / size, 0, 0) * QTransform::fromTranslate(runStart.x(), runStart.y()) * m_gs.ctm; }
        }
        flush();
        m_gs.current = dev(pen.x(), pen.y());
    }
    void showType3(const QByteArray &s, double ax, double ay, int cchar, double cx, double cy) {
        FontInfo f = m_gs.font;
        for (int k = 0; k < s.size(); ++k) {
            const int code = uchar(s[k]);
            const QPointF origin = user(m_gs.current);
            gsave();
            m_gs.ctm = f.matrix * QTransform::fromTranslate(origin.x(), origin.y()) * m_gs.ctm;
            m_gs.path = QPainterPath(); m_gs.hasCurrent = false;
            m_charWidth = QPointF(0, 0);
            const size_t before = m_ops.size();
            push(Value::dictionary(f.dict));
            const size_t dicts = m_dicts.size();
            if (const Value *bg = f.dict->get("BuildGlyph")) { const Value g = f.encoding.type == Value::Array ? f.encoding.at(code) : Value::lit(".notdef"); push(g); m_dicts.push_back(f.dict); try { execValue(*bg); } catch (...) { restoreDicts(dicts); grestore(); throw; } restoreDicts(dicts); }
            else if (const Value *bc = f.dict->get("BuildChar")) { push(Value::integer(code)); m_dicts.push_back(f.dict); try { execValue(*bc); } catch (...) { restoreDicts(dicts); grestore(); throw; } restoreDicts(dicts); }
            while (m_ops.size() > before) m_ops.pop_back();
            const QPointF adv = f.matrix.map(m_charWidth) - f.matrix.map(QPointF(0, 0));
            grestore();
            QPointF next = origin + adv + QPointF(ax, ay);
            if (code == cchar) next += QPointF(cx, cy);
            m_gs.current = dev(next.x(), next.y()); m_gs.hasCurrent = true;
        }
    }
    QPointF m_charWidth;
    QPointF stringWidth(const QByteArray &s) {
        const FontInfo &f = m_gs.font;
        double w = 0;
        if (f.type3) { const Value *wd = f.dict->get("FontBBox"); Q_UNUSED(wd); w = 500.0 * s.size(); }
        else { const QFontMetricsF fm(qtFont(f)); for (char c : s) { const QString g = glyphText(f, uchar(c)); w += fm.horizontalAdvance(g.isEmpty() ? QStringLiteral(" ") : g); } }
        return f.matrix.map(QPointF(w, 0)) - f.matrix.map(QPointF(0, 0));
    }
    void charPath(const QByteArray &s) {
        needCurrent("charpath");
        const FontInfo &f = m_gs.font;
        QFont q = qtFont(f);
        QPainterPath p;
        double x = 0;
        const QFontMetricsF fm(q);
        for (char c : s) { const QString g = glyphText(f, uchar(c)); p.addText(QPointF(x, 0), q, g); x += fm.horizontalAdvance(g.isEmpty() ? QStringLiteral(" ") : g); }
        // Qt draws glyphs y-down in a 1000-unit em; flip into glyph space, then FontMatrix and the CTM.
        const QPointF origin = user(m_gs.current);
        const QTransform t = QTransform(1, 0, 0, -1, 0, 0) * f.matrix * QTransform::fromTranslate(origin.x(), origin.y()) * m_gs.ctm;
        m_gs.path.addPath(t.map(p));
        const QPointF adv = f.matrix.map(QPointF(x, 0)) - f.matrix.map(QPointF(0, 0));
        m_gs.current = dev(origin.x() + adv.x(), origin.y() + adv.y());
    }

    // ── images
    QByteArray readSource(const Value &src, int needed) {
        QByteArray out;
        if (src.type == Value::String) return src.bytes();
        if (src.type == Value::File && src.file) {
            if (src.file->isFilter) return src.file->readAll(needed);
            m_scanner.skipOneSpace();
            return m_scanner.readRaw(needed);
        }
        if (src.type == Value::Array && src.exec) {
            int guard = 0;
            while (out.size() < needed && guard++ < 100000) {
                const size_t before = m_ops.size();
                execValue(src);
                if (m_ops.size() <= before) break;
                Value v = pop("image data");
                if (v.type != Value::String) break;
                const QByteArray chunk = v.bytes();
                if (chunk.isEmpty()) break;
                out += chunk;
            }
        }
        return out;
    }
    void drawImage(int w, int h, int bpc, const QTransform &imageMatrix, const std::vector<Value> &sources, int ncomp, bool mask, bool multi, const std::vector<double> &decode) {
        if (w <= 0 || h <= 0 || w > 20000 || h > 20000 || qint64(w)*h>32*1024*1024 || ncomp<1 || ncomp>4
            || (bpc!=1 && bpc!=2 && bpc!=4 && bpc!=8)) unsupported("image format or size");
        if(ncomp==4 || (multi && bpc!=8))unsupported("image components");
        ImportBudget::Reservation raster(ImportBudget::Raster,qint64(w)*h*(4+ncomp));
        const int rowBytes = (w * (multi ? 1 : ncomp) * bpc + 7) / 8;
        QByteArray data;
        if (multi) {
            // One source per component: interleave.
            std::vector<QByteArray> planes;
            for (const Value &s : sources) planes.push_back(readSource(s, rowBytes * h));
            data.resize(w * h * ncomp);
            for (int p = 0; p < h * w; ++p) for (int c = 0; c < ncomp; ++c) data[p * ncomp + c] = c < int(planes.size()) && p < planes[size_t(c)].size() ? planes[size_t(c)][p] : char(0);
        } else data = readSource(sources.empty() ? Value() : sources[0], rowBytes * h);
        QImage img(w, h, QImage::Format_ARGB32);
        const double maxv = std::pow(2.0, bpc) - 1;
        const int comps = mask ? 1 : ncomp;
        const int rb = (w * comps * bpc + 7) / 8;
        for (int y = 0; y < h; ++y) {
            QRgb *out = reinterpret_cast<QRgb *>(img.scanLine(y));
            const uchar *row = reinterpret_cast<const uchar *>(data.constData()) + qint64(y) * rb;
            const bool ok = qint64(y + 1) * rb <= data.size();
            for (int x = 0; x < w; ++x) {
                if (!ok) { out[x] = qRgba(0, 0, 0, 0); continue; }
                double c[4] = {0, 0, 0, 0};
                for (int k = 0; k < comps; ++k) {
                    const int si = x * comps + k; int v;
                    if (bpc == 8) v = row[si]; else if (bpc == 16) v = (row[si * 2] << 8) | row[si * 2 + 1]; else { const int bit = si * bpc; v = (row[bit >> 3] >> (8 - bpc - (bit & 7))) & int(maxv); }
                    double f = v / maxv;
                    if (decode.size() >= size_t(2 * comps)) f = decode[size_t(2 * k)] + f * (decode[size_t(2 * k + 1)] - decode[size_t(2 * k)]);
                    c[k] = f;
                }
                if (mask) { const bool paintIt = decode.size() >= 2 && decode[0] > decode[1] ? c[0] > 0.5 : c[0] < 0.5; out[x] = paintIt ? m_gs.color.rgba() : qRgba(0, 0, 0, 0); }
                else if (comps == 1) { const int g = int(std::clamp(c[0], 0.0, 1.0) * 255); out[x] = qRgb(g, g, g); }
                else if (comps == 3) out[x] = qRgb(int(std::clamp(c[0], 0.0, 1.0) * 255), int(std::clamp(c[1], 0.0, 1.0) * 255), int(std::clamp(c[2], 0.0, 1.0) * 255));
                else { const double k = c[3]; out[x] = qRgb(int((1 - c[0]) * (1 - k) * 255), int((1 - c[1]) * (1 - k) * 255), int((1 - c[2]) * (1 - k) * 255)); }
            }
        }
        const QByteArray png=fastPng(img);
        // Unit square (y up) → image sample space (y down) → user space → device.
        const QTransform unitToImage(w, 0, 0, -h, 0, h);
        out().image(png, QStringLiteral("image/png"), unitToImage * imageMatrix.inverted() * m_gs.ctm, 1);
    }
    void imageOperator(bool mask, bool color) {
        // Dictionary form or the operand form.
        if (!m_ops.empty() && top().type == Value::Dict) {
            DictPtr d = pop().dict;
            auto numOf = [&](const char *k, double dflt) { const Value *v = d->get(k); return v && v->isNumber() ? v->number() : dflt; };
            const int w = int(numOf("Width", 0)), h = int(numOf("Height", 0)), bpc = mask ? 1 : int(numOf("BitsPerComponent", 8));
            const Value *im = d->get("ImageMatrix");
            const QTransform m = im && im->type == Value::Array && im->arrLen >= 6 ? QTransform(im->at(0).number(), im->at(1).number(), im->at(2).number(), im->at(3).number(), im->at(4).number(), im->at(5).number()) : QTransform(w, 0, 0, -h, 0, h);
            std::vector<double> decode; if (const Value *dv = d->get("Decode"); dv && dv->type == Value::Array) for (int k = 0; k < dv->arrLen; ++k) decode.push_back(dv->at(k).number());
            const Value *ds = d->get("DataSource");
            std::vector<Value> sources; bool multi = false;
            if (ds && ds->type == Value::Array && !ds->exec) { multi = true; for (int k = 0; k < ds->arrLen; ++k) sources.push_back(ds->at(k)); }
            else if (ds) sources.push_back(*ds);
            const int ncomp = mask ? 1 : colorSpaceComponents(m_gs.colorSpaceValue);
            drawImage(w, h, bpc, m, sources, std::max(1, ncomp), mask, multi, decode);
            return;
        }
        bool multi = false; int ncomp = 1;
        if (color) { ncomp = popInt("colorimage"); multi = pop("colorimage").i != 0; }
        std::vector<Value> sources;
        if (multi) { for (int k = 0; k < ncomp; ++k) sources.push_back(pop("colorimage")); std::reverse(sources.begin(), sources.end()); }
        else sources.push_back(pop("image"));
        const Value mv = pop("image");
        const QTransform m = mv.type == Value::Array && mv.arrLen >= 6 ? QTransform(mv.at(0).number(), mv.at(1).number(), mv.at(2).number(), mv.at(3).number(), mv.at(4).number(), mv.at(5).number()) : QTransform();
        std::vector<double> decode;
        int bpc = 8;
        if (mask) { const Value pol = pop("imagemask"); decode = pol.type == Value::Bool && pol.i ? std::vector<double>{1, 0} : std::vector<double>{0, 1}; bpc = 1; }
        else bpc = popInt("image");
        const int h = popInt("image"), w = popInt("image");
        drawImage(w, h, bpc, m, sources, ncomp, mask, multi, decode);
    }

    // ── filters: read from the program file
    FilePtr makeFilter(const QByteArray &name, const Value &source) {
        auto f = std::make_shared<FileData>(); f->isFilter = true;
        // Source data: the rest of the file from the current position (or a string).
        int consumed = 0;
        const bool fromFile = source.type == Value::File && source.file && !source.file->isFilter;
        if (fromFile) m_scanner.skipOneSpace();
        // The program file is viewed in place, not copied for every filter opened on it.
        const QByteArray &program = m_scanner.source(); const int programPos = std::clamp(m_scanner.pos, 0, int(program.size()));
        const QByteArray raw = fromFile ? QByteArray::fromRawData(program.constData() + programPos, program.size() - programPos)
            : source.type == Value::String ? source.bytes()
            : source.type == Value::File && source.file ? source.file->buffer.mid(source.file->bufPos) : QByteArray();
        if (name == "ASCIIHexDecode") {
            QByteArray hex; int i = 0;
            for (; i < raw.size(); ++i) { const char c = raw[i]; if (c == '>') { ++i; break; } if (isxdigit(uchar(c))) hex += c; }
            if (hex.size() % 2) hex += '0';
            ImportBudget::charge(ImportBudget::Decoded, hex.size() / 2);
            f->buffer = QByteArray::fromHex(hex); consumed = i;
        } else if (name == "ASCII85Decode") {
            const int end = raw.indexOf("~>");
            f->buffer = Scanner::decode85(raw.left(end < 0 ? raw.size() : end), true); consumed = end < 0 ? raw.size() : end + 2;
        } else if (name == "RunLengthDecode") {
            QByteArray out; int i = 0;
            while (i < raw.size()) { ImportBudget::charge(ImportBudget::Decoded,128); const int l = uchar(raw[i++]); if (l == 128) break; if (l < 128) { out += raw.mid(i, l + 1); i += l + 1; } else { if (i < raw.size()) out += QByteArray(257 - l, raw[i]); ++i; } }
            f->buffer = out; consumed = i;
        } else if (name == "FlateDecode") {
            // Inflate until the stream ends; zlib tells us how much it consumed.
            z_stream zs{}; inflateInit(&zs);
            zs.next_in = const_cast<Bytef *>(reinterpret_cast<const Bytef *>(raw.constData())); zs.avail_in = uInt(raw.size());
            QByteArray out; char chunk[65536]; int rc;
            do { zs.next_out = reinterpret_cast<Bytef *>(chunk); zs.avail_out = sizeof chunk; rc = inflate(&zs, Z_NO_FLUSH); if (rc != Z_OK && rc != Z_STREAM_END) break; try { ImportBudget::charge(ImportBudget::Decoded,sizeof chunk-zs.avail_out); }
                catch(...) {inflateEnd(&zs);throw;}
                out.append(chunk, int(sizeof chunk - zs.avail_out)); } while (rc != Z_STREAM_END);
            consumed = int(zs.total_in); inflateEnd(&zs);
            f->buffer = out;
        } else if (name == "DCTDecode") {
            // A JPEG: hand the decoded pixels on as 8-bit samples, and skip to its end marker.
            int end = raw.indexOf("\xFF\xD9");
            const QByteArray jpeg = raw.left(end < 0 ? raw.size() : end + 2);
            QImage img = QImage::fromData(jpeg).convertToFormat(QImage::Format_RGB888);
            QByteArray out;
            for (int y = 0; y < img.height(); ++y) out.append(reinterpret_cast<const char *>(img.constScanLine(y)), img.width() * 3);
            f->buffer = out; consumed = end < 0 ? raw.size() : end + 2;
            m_dctSize = img.size();
        } else unsupported("filter");
        if (fromFile) m_scanner.pos += consumed;
        return f;
    }
    QSize m_dctSize;

    // ── patterns (Level 2 tiling patterns run their PaintProc into a pattern element)
    void makePattern(const DictPtr &pat, const QTransform &matrix) {
        DictPtr out = std::make_shared<DictData>(*pat);
        out->put("Implementation", Value::array({Value::real(matrix.m11()), Value::real(matrix.m12()), Value::real(matrix.m21()), Value::real(matrix.m22()), Value::real(matrix.dx()), Value::real(matrix.dy())}));
        push(Value::dictionary(out));
    }
    void setPattern(const DictPtr &pat) {
        const Value *bbox = pat->get("BBox"); const Value *proc = pat->get("PaintProc"); const Value *impl = pat->get("Implementation");
        const Value *xs = pat->get("XStep"), *ys = pat->get("YStep");
        if (!bbox || bbox->type != Value::Array || bbox->arrLen < 4 || !proc) unsupported("pattern type");
        const QRectF box(QPointF(bbox->at(0).number(), bbox->at(1).number()), QPointF(bbox->at(2).number(), bbox->at(3).number()));
        QTransform matrix = impl && impl->type == Value::Array && impl->arrLen >= 6 ? QTransform(impl->at(0).number(), impl->at(1).number(), impl->at(2).number(), impl->at(3).number(), impl->at(4).number(), impl->at(5).number()) : QTransform();
        if (m_patternDepth > 3) unsupported("pattern nesting");
        // Draw the cell with a fresh builder in pattern space.
        // Ids in the cell are scoped by the builder it will be defined in.
        SvgBuilder cell = out().child();
        SvgBuilder *saved = &m_b; Q_UNUSED(saved);
        Interp *self = this;
        GState savedGs = m_gs; std::vector<GState> savedStack = m_gstack;
        m_gs = GState(); m_gs.font = savedGs.font; m_gstack.clear();
        m_gs.ctm = QTransform();
        ++m_patternDepth;
        SvgBuilder *outer = m_builder; m_builder = &cell;
        try { push(Value::dictionary(pat)); execValue(*proc); } catch (...) { m_builder = outer; --m_patternDepth; m_gs = savedGs; m_gstack = savedStack; throw; }
        closeAll();
        m_builder = outer; --m_patternDepth;
        m_gs = savedGs; m_gstack = savedStack;
        const double w = xs && xs->isNumber() ? xs->number() : box.width(), h = ys && ys->isNumber() ? ys->number() : box.height();
        m_gs.pattern = self->out().addPattern(cell.fragment(), cell.defs(), QRectF(box.x(), box.y(), w > 0 ? w : box.width(), h > 0 ? h : box.height()), matrix);out().mergeColors(cell);
    }
    int m_patternDepth = 0;
    SvgBuilder *m_builder = nullptr;
    // Illustrator 8 patterns from the setup section, by name: the tile drawn
    // in pattern space (the page's coordinates, y up) and its bounds.
    struct AiPattern { QString fragment, defs; QRectF box; };
    QMap<QString, AiPattern> m_aiPatterns;
    QRectF m_aiTile;
    // (name) llx lly urx ury [ (colour) @ (tile) & ... ] E
    void aiDefinePattern() {
        const Value layers = pop("E"); const double ury = popNum("E"), urx = popNum("E"), lly = popNum("E"), llx = popNum("E"); const Value name = pop("E");
        if (layers.type != Value::Array || name.type != Value::String) fail("typecheck", "E");
        if (m_patternDepth > 3) unsupported("pattern nesting");
        AiPattern pat; pat.box = QRectF(QPointF(llx, lly), QPointF(urx, ury)).normalized();
        SvgBuilder cell = out().child();
        GState savedGs = m_gs; std::vector<GState> savedStack = m_gstack;
        m_gs = GState(); m_gs.font = savedGs.font; m_gstack.clear();
        const bool savedCompound = m_aiCompound; m_aiCompound = false;
        const auto savedSubpathNames = m_aiSubpathNames; m_aiSubpathNames.clear();
        const int savedSubpathTarget = m_aiSubpathTarget; m_aiSubpathTarget = -1;
        const QRectF savedTile = m_aiTile; m_aiTile = pat.box;
        SvgBuilder *outer = m_builder; m_builder = &cell; ++m_patternDepth;
        auto restore = [&] { m_builder = outer; --m_patternDepth; m_gs = savedGs; m_gstack = savedStack; m_aiCompound = savedCompound; m_aiTile = savedTile;
            m_aiSubpathNames = savedSubpathNames; m_aiSubpathTarget = savedSubpathTarget; };
        try {
            for (int i = 0; i + 1 < layers.arrLen; i += 2) {
                Value colour = layers.at(i); colour.exec = true; execValue(colour);
                Value tile = layers.at(i + 1); tile.exec = true; execValue(tile);
            }
            closeAll();
        } catch (...) { restore(); throw; }
        restore();
        pat.fragment = cell.fragment(); pat.defs = cell.defs();out().mergeColors(cell);
        m_aiPatterns.insert(QString::fromLatin1(name.bytes()), pat);
    }
    // (name) px py sx sy angle rf r k ka [a b c d tx ty] p|P
    void aiPatternPaint(const char *n, bool fill) {
        const Value m = pop(n); popNum(n); popNum(n); popNum(n); popNum(n); const double angle = popNum(n), sy = popNum(n), sx = popNum(n), py = popNum(n), px = popNum(n); const Value name = pop(n);
        if (!fill) return;   // a stroke pattern: the stroke colour stands
        if (name.type != Value::String) fail("typecheck", n);
        const auto it = m_aiPatterns.constFind(QString::fromLatin1(name.bytes()));
        if (it == m_aiPatterns.constEnd()) return;   // an unknown pattern: the fill colour stands
        QTransform t = m.type == Value::Array && m.arrLen >= 6 ? QTransform(m.at(0).number(), m.at(1).number(), m.at(2).number(), m.at(3).number(), m.at(4).number(), m.at(5).number()) : QTransform();
        if (std::abs(t.determinant()) < 1e-9) t = QTransform();   // Illustrator writes a zero matrix for a plain fill
        QTransform turn; turn.rotate(angle);
        t = t * QTransform::fromScale(sx != 0 ? sx : 1, sy != 0 ? sy : 1) * turn * QTransform::fromTranslate(px, py);
        m_gs.pattern = out().addPattern(it->fragment, it->defs, it->box, t);
        m_gs.hasInks = false; m_gs.fillInk = Paint();
    }
    // The builder drawing goes to: a pattern cell while its PaintProc runs, else the page.
    SvgBuilder &out() { return m_builder ? *m_builder : m_b; }

    // ── operator table
    // ── Illustrator 3–8 dialect ──
    // The operators of the published Adobe Illustrator file format (versions
    // 3 to 8, and files written to it since). Coordinates are page points.
    bool m_illustrator = false, m_aiLenient = false;   // the setup section tolerates plug-in data it does not know
    bool m_aiModern = false;
    bool m_aiTolerant = false;
    bool m_aiCmyk = false;
    bool m_aiObjectVisible=true, m_aiObjectLocked=false;
    QString aiObjectAttributes() const { return SvgBuilder::objectAttributes(m_aiObjectVisible,m_aiObjectLocked); }
    QByteArray m_aiCmykProfile;
    QByteArray m_aiRgbProfile;
    QString m_aiCmykSpace = QStringLiteral("cmyk");
    QString m_aiRgbSpace = QStringLiteral("rgb");
    std::shared_ptr<PdfBlend::Colors> m_aiColors;
    std::shared_ptr<PdfBlend::Colors> m_aiRgbColors;
    qreal m_aiAlpha = 1;
    QString m_aiBlend;
    int m_aiLastGroup = -1;
    quint64 m_aiVectorPaints = 0;
    QHash<int, quint64> m_aiGroupVectorStarts;
    bool m_aiLastGroupHasVectors = false;
    int m_aiLastArtwork = -1;
    int m_aiTabletTarget = -1;
    QByteArray m_aiTabletData;
    int m_aiNamedMaskTarget = -1;
    int m_aiNamedAppearanceTarget = -1;
    int m_aiLastMeshArtwork = -1;
    int m_aiLastTextArtwork = -1, m_aiTextParent = -1, m_aiTextLayer = -1;
    bool m_aiTextAppearancePending = false;
    bool m_aiLastArtworkLayer = false;
    QMap<int, QString> m_aiSubpathNames;
    int m_aiSubpathTarget = -1;
    bool m_aiRasterTerminator = false;
    bool m_aiGroupAppearance = false;
    int m_aiPostfixGroup = -1, m_aiPostfixParent = -1, m_aiPostfixLayer = -1;
    double m_aiPostfixAlpha = 1;
    QString m_aiPostfixBlend;
    QString m_aiPostfixContext;
    double m_aiGroupAlpha = 1;
    QString m_aiGroupBlend;
    QString m_aiGroupContext;
    bool m_aiCachedRaster = false;
    bool m_aiRetainedRaster = false;
    int m_aiCachedRasterGroup = -1, m_aiCachedRasterArtwork = -1;
    Value m_aiTextDocument, m_aiUndoTextDocument;
    PsImport::FontProvider m_aiFontProvider;
    struct LegacyFont {
        SvgBuilder::Font face;
        QFont metrics;
        EmbeddedFont::Ptr embedded;
        QString problem;
        bool standard = false;
    };
    QMap<QByteArray, LegacyFont> m_aiLegacyFonts;

    EmbeddedFont::Map m_aiEmbeddedFonts;
    QMap<QByteArray,QPair<QByteArray,EmbeddedFont::Ptr>> m_aiFontResources;
    QByteArray m_aiUndoTextBytes;
    ParagraphStyles::Table m_aiAllParagraphStyles, m_aiUndoParagraphStyles;
    ParagraphStyles::Table m_aiParagraphStyles;
    QByteArray m_aiDeferredParagraphFailure;
    bool m_aiOmittedUnusedTextStyles = false;
    bool m_aiUnusedPointInputs = false;
    QPointF m_aiRulerOrigin;
    QPointF m_aiSymbolOrigin;
    bool m_aiSymbolDefinition=false;
    struct AiSymbol { QByteArray program; QString id; bool reading=false; };
    QHash<QByteArray, std::shared_ptr<AiSymbol>> m_aiSymbols;
    bool m_aiCompound = false, m_aiCompoundFill = false, m_aiCompoundStroke = false, m_aiEvenOdd = false, m_aiGuide = false;
    QSet<int> m_aiClosedContours;
    struct AiColour { QColor preview; QString space; PdfBlend::Components components{}; QString spot; double tint=1; QString process; PdfBlend::Components processBase{}; int processChannels=0; PdfBlend::Components spotBase{}; double gray=-1; };
    AiColour m_aiRasterTint;
    int m_aiRasterTintChannels=0;
    struct AiStop { double ramp; AiColour color; double midpoint=50; };
    struct AiGradient { bool radial = false; QList<QPair<qreal, QColor>> stops; QString source; bool unsupportedMidpoint=false; bool mixedColours=false; };
    QHash<QByteArray, AiGradient> m_aiGradients;
    QByteArray m_aiGradName; int m_aiGradType = 0; std::vector<AiStop> m_aiStops;
    struct AiRamp { int type=-1; std::vector<QByteArray> channels; };
    std::vector<AiRamp> m_aiRamps;
    struct AiGradientInstance { int kind=0; QByteArray name; double x = 0, y = 0, angle = 0, length = 1, hangle = 0, hlength = 0, aspect = 1; bool highlight = false, active = false, hasPaintMatrix = false, hasWholePaintMatrix = false; int paintMatrixCount = 0; QTransform matrix, paintMatrix, wholePaintMatrix; };
    std::array<AiGradientInstance,2> m_aiPaintGradients;
    int m_aiGradientTarget = -1;
    int m_aiGradientPreset = 0;
    bool m_aiGradientPresetRadial = false;
    bool m_aiGradientPresetFill = false;
    std::array<AiGradientInstance,2> m_aiGradientPresetSaved;
    QHash<QByteArray, QByteArray> m_aiFontAliases; QHash<QByteArray, Value> m_aiFontEncodings;
    QSet<QString> m_aiInkDefinitions;
    QHash<QString,QColor> m_aiProcessColors;
    QHash<QString,Paint> m_aiPaintStyles;
    QSet<QByteArray> m_aiNeutralTextStyles;
    struct { bool active = false; int type = 0, align = 0; QRectF box; QTransform cur, lineStart; QByteArray fontName = "Helvetica"; double size = 12, scale = 100, tracking = 0, leading = 0, rise = 0; int render = 0; Value encoding; } m_aiText;
    struct LegacyCapsRun {
        QString text;
        QByteArray identity;
        QFont metrics;
        QTransform matrix,graphics;
        qreal size=0,scale=100,verticalScale=100,tracking=0,rise=0,charSpace=0;
        qreal literal=0,uppercase=0;
        bool valid=false,automatic=false;
    };
    QMap<int,QVector<LegacyCapsRun>> m_aiCapsRuns;
    QMap<QByteArray,QRawFont> m_aiCapsProofFonts;
    QSet<int> m_aiCapsOverflow;
    QVector<LegacyCapsRun> m_aiCapsClosedRuns;
    int m_aiCapsClosedGroup=-1,m_aiCapsLastGroup=-1,m_aiCapsLastRun=-1,m_aiCapsCount=0;
    bool m_aiCapsTm=false,m_aiCapsTc=false,m_aiCapsShown=false;
    qreal m_aiCapsCharSpace=0,m_aiCapsVerticalScale=100;
    std::vector<int> m_aiGroups, m_aiLayers;
    struct AiClipGroup { int group=-1, start=-1, end=-1; bool evenOdd=false, paintBelow=false, splitPaint=false; QPainterPath path; };
    std::vector<AiClipGroup> m_aiClipGroups;

    static bool aiMappedParagraphField(const QByteArray &field) {
        return field.size() == 1 && field[0] >= '0' && field[0] <= '9';
    }
    static const Value &aiParagraphBaselineDefaults(ParagraphStyles::NativeBaseline baseline) {
        static const Value point = [] {
            QFile file(QStringLiteral(":/illustrator-text/point.ate"));
            if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("Native paragraph baseline is unavailable.");
            const QByteArray wrapped = "<<\n" + file.readAll() + "\n>>";
            Scanner scanner(wrapped);
            const Value document = aiData(scanner, scanner.next());
            return aiKey(aiKey(document, "1"), "3");
        }();
        static const Value emptyArtwork = [] {
            // The literal form of unused Normal resources. These fields have no assigned layout semantics.
            auto fields = std::make_shared<DictData>(*point.dict);
            fields->put("23", Value::boolean(true));
            fields->put("32", Value::dictionary(std::make_shared<DictData>()));
            fields->put("34", Value::integer(7));
            return Value::dictionary(std::move(fields));
        }();
        static const Value pointTextTenth = [] {
            // The literal form of large-canvas point text. Preserve it, without interpreting these
            // field numbers or deriving it from the current document scale.
            auto fields = std::make_shared<DictData>(*point.dict);
            fields->put("14", Value::real(3.6));
            fields->put("16", Value::real(.05));
            fields->put("31", Value::real(3.6));
            return Value::dictionary(std::move(fields));
        }();
        static const Value emptyArtworkLegacy = [] {
            // The inactive form without three opaque fields of the
            // empty-artwork projection. Their absence is retained, without
            // assigning field semantics.
            auto fields = std::make_shared<DictData>();
            for (const auto &entry : emptyArtwork.dict->map)
                if (entry.first != "41" && entry.first != "47" && entry.first != "48")
                    fields->put(entry.first, entry.second);
            return Value::dictionary(std::move(fields));
        }();
        static const Value legacyArtwork = [] {
            // A second complete inactive projection. These opaque fields have no assigned meaning.
            auto fields = std::make_shared<DictData>(*emptyArtworkLegacy.dict);
            fields->put("23", Value::boolean(false));
            fields->put("34", Value::integer(0));
            return Value::dictionary(std::move(fields));
        }();
        static const Value pointTextLegacy = [] {
            // The point profile without the same three keys.
            // Preserve absence; do not infer the opaque fields' meanings.
            auto fields = std::make_shared<DictData>();
            for (const auto &entry : point.dict->map)
                if (entry.first != "41" && entry.first != "47" && entry.first != "48")
                    fields->put(entry.first, entry.second);
            return Value::dictionary(std::move(fields));
        }();
        static const Value legacyText = [] {
            // A separate closed live-text form.
            // Preserve the opaque fields exactly, without inferring semantics.
            auto fields = std::make_shared<DictData>();
            for (const auto &entry : point.dict->map)
                if (entry.first != "47" && entry.first != "48") fields->put(entry.first, entry.second);
            auto nested = std::make_shared<DictData>();
            nested->put("38", Value::integer(0));
            fields->put("32", Value::dictionary(std::move(nested)));
            return Value::dictionary(std::move(fields));
        }();
        static const Value legacyEffectText = [] {
            auto fields=std::make_shared<DictData>(*legacyText.dict);
            fields->put("32",Value::dictionary(std::make_shared<DictData>()));
            return Value::dictionary(std::move(fields));
        }();
        if (baseline == ParagraphStyles::NativeBaseline::PointTextLegacy) return pointTextLegacy;
        if (baseline == ParagraphStyles::NativeBaseline::LegacyEffectText) return legacyEffectText;
        if (baseline == ParagraphStyles::NativeBaseline::LegacyText) return legacyText;
        if (baseline == ParagraphStyles::NativeBaseline::EmptyArtwork) return emptyArtwork;
        if (baseline == ParagraphStyles::NativeBaseline::EmptyArtworkLegacy) return emptyArtworkLegacy;
        if (baseline == ParagraphStyles::NativeBaseline::LegacyArtwork) return legacyArtwork;
        if (baseline == ParagraphStyles::NativeBaseline::PointTextTenth) return pointTextTenth;
        return point;
    }
    static bool aiExactParagraphBaseline(const Value &features, ParagraphStyles::NativeBaseline selected) {
        if (!features.dict) return false;
        auto actual = std::make_shared<DictData>(), expected = std::make_shared<DictData>();
        for (const auto &entry : features.dict->map)
            if (!aiMappedParagraphField(entry.first)) actual->put(entry.first, entry.second);
        const auto &baseline = aiParagraphBaselineDefaults(selected);
        for (const auto &entry : baseline.dict->map)
            if (!aiMappedParagraphField(entry.first)) expected->put(entry.first, entry.second);
        // Compare both complete projections: no missing or extra key is an
        // accepted variation, including a missing empty dictionary.
        return aiSameData(Value::dictionary(actual), Value::dictionary(expected));
    }
    static bool aiAbsentOrEmptyArray(const Value &container, const char *field) {
        if (!container.dict) return false;
        const Value *value = container.dict->get(field);
        // Absence is the native form. Explicit null,
        // a wrong container type, and a nonempty array are not absence.
        return !value || (value->type == Value::Array && value->arr && value->arrLen == 0);
    }
    static bool aiUnusedParagraphTables(const Value &resources, const Value &objects) {
        if (!resources.dict || !aiAbsentOrEmptyArray(objects, "1")) return false;
        const Value *frames = resources.dict->get("8");
        if (!frames) return true;
        // Native files may omit the frame container entirely. A present container
        // must supply its typed empty table; incomplete dictionaries are not
        // evidence that the document has no frames.
        const Value *table = frames->dict ? frames->dict->get("0") : nullptr;
        return table && table->type == Value::Array && table->arr && table->arrLen == 0;
    }
    static bool aiKnownUnusedEffectParagraphs(const Value &document, bool pointInputs = false) {
        const auto resources=aiKey(document,"0"), objects=aiKey(document,"1");
        const auto table=aiKey(aiKey(resources,"6"),"0");
        const auto normal=aiKey(table.at(0),"0"), defaults=aiKey(objects,"3");
        if (!table.arr || table.arrLen!=1 || !normal.dict || normal.dict->get("6")) return false;
        for (const auto &entry : normal.dict->map)
            if (entry.first!="0" && entry.first!="5" && entry.first!="97") return false;
        const auto name=aiKey(normal,"0"), uuid=aiKey(normal,"97");
        const auto textName=aiString(name);
        if (name.type!=Value::String || textName.isEmpty() || textName.size()>1024 || !textName.isValidUtf16()
            || (name.bytes().startsWith("\xfe\xff") && name.bytes().size()%2)) return false;
        for (QChar ch : textName) if (ch.unicode()<32) return false;
        if (uuid.type!=Value::Null && (uuid.type!=Value::String
            || !QRegularExpression(QStringLiteral("^[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}$")).match(aiString(uuid)).hasMatch())) return false;
        // Exact serialization of inactive area or point text inputs
        // to a saved live-effect appearance. No meanings are assigned to these
        // opaque fields, and no active text is admitted by this exception.
        auto expected=std::make_shared<DictData>();
        for (const auto &entry : aiParagraphBaselineDefaults(ParagraphStyles::NativeBaseline::PointText).dict->map)
            if (entry.first!="47" && entry.first!="48") expected->put(entry.first,entry.second);
        expected->put("32",Value::dictionary(std::make_shared<DictData>()));
        const auto baseline=Value::dictionary(std::move(expected));
        if (!aiSameData(aiKey(normal,"5"),baseline) || !aiSameData(defaults,baseline)) return false;
        const auto stories=aiKey(objects,"1"), frames=aiKey(aiKey(resources,"8"),"0");
        if (!stories.arr || stories.arrLen<1 || stories.arrLen>1000 || !frames.arr || frames.arrLen!=stories.arrLen) return false;
        for(int input=0;input<stories.arrLen;++input) {
        const auto story=stories.at(input), model=aiKey(story,"0"), view=aiKey(story,"1");
        const auto encoded=aiKey(model,"0"); const auto raw=aiString(encoded);
        if (!model.dict || !view.dict || encoded.type!=Value::String || !encoded.bytes().startsWith("\xfe\xff")
            || encoded.bytes().size()%2 || raw.size()<2 || !raw.isValidUtf16() || !raw.endsWith('\r')) return false;
        for (const auto *field : {"5","6"}) {
            const auto runs=aiKey(aiKey(model,field),"0");
            if (!runs.arr || runs.arrLen<1) return false;
            qint64 covered=0;
            for (int i=0;i<runs.arrLen;++i) {
                const auto run=runs.at(i), count=aiKey(run,"1");
                if (!run.dict || !aiKey(run,"0").dict || count.type!=Value::Int || count.i<=0 || count.i>raw.size()-covered) return false;
                covered+=count.i;
            }
            if (covered!=raw.size()) return false;
        }
        const auto frame=aiKey(frames.at(input),"0"), kind=aiKey(aiKey(frame,"2"),"0");
        const auto points=aiKey(aiKey(frame,"1"),"0"), matrix=aiKey(aiKey(frame,"2"),"2");
        if (pointInputs) {
            const auto origin=aiKey(frame,"0"), shape=aiKey(frame,"2"), references=aiKey(view,"0");
            if (!frame.dict || !origin.arr || origin.arrLen!=2 || !shape.dict || !shape.dict->map.empty()
                || !references.arr || references.arrLen!=1 || aiKey(references.at(0),"0").type!=Value::Int
                || aiKey(references.at(0),"0").i!=input) return false;
            for (const auto &entry : frame.dict->map)
                if (entry.first!="0" && entry.first!="2" && entry.first!="97") return false;
            for (int i=0;i<2;++i) if (!origin.at(i).isNumber() || !std::isfinite(origin.at(i).number())
                || std::abs(origin.at(i).number())>1e7) return false;
            continue;
        }
        if (!frame.dict || kind.type!=Value::Int || kind.i!=1 || !points.arr || points.arrLen<8 || points.arrLen%8
            || !matrix.arr || matrix.arrLen!=6) return false;
        for (const auto &values : {points,matrix}) for (int i=0;i<values.arrLen;++i)
            if (!values.at(i).isNumber() || !std::isfinite(values.at(i).number()) || std::abs(values.at(i).number())>1e7) return false;
        }
        return true;
    }
    ParagraphStyles::Properties aiParagraphProperties(const Value &features, bool canonicalDefaults = false,
                                                      ParagraphStyles::NativeBaseline baseline = ParagraphStyles::NativeBaseline::PointText) {
        if (features.type == Value::Null) return {};
        if (!features.dict) unsupported("AI11 paragraph resource features");
        for (const auto &entry : features.dict->map) {
            if (aiMappedParagraphField(entry.first)) continue;
            if (m_aiTolerant) {
                // Settings outside this model are dropped from a tolerant read.
                if (m_report) m_report->add("ai.paragraph-unmapped", "changed", 1, "Paragraph styles",
                    "Some Illustrator paragraph settings are not retained.");
                continue;
            }
            // Normal and document defaults contain Adobe's dense baseline.
            // Admit only the built-in defaults' typed values outside
            // this model. Never discard authored sparse overrides, even when
            // their current value happens to equal that baseline.
            if (!canonicalDefaults) unsupported("AI11 unsupported sparse paragraph resource feature");
            const Value &canonical = aiParagraphBaselineDefaults(baseline);
            const Value *expected = canonical.dict ? canonical.dict->get(entry.first) : nullptr;
            if (!expected || !aiSameData(entry.second, *expected)) unsupported("AI11 unsupported paragraph resource default");
        }
        QVariantMap properties;
        const auto number = [&](const char *key) {
            const auto value = aiKey(features, key);
            if (!value.isNumber() || !std::isfinite(value.number())) unsupported("AI11 paragraph resource number");
            return value.number();
        };
        const auto alignment = aiKey(features, "0");
        if (alignment.type != Value::Null) {
            const double value = number("0");
            if (value != std::floor(value) || value < 0 || value > 3) unsupported("AI11 paragraph resource alignment");
            properties.insert(QStringLiteral("align"), QStringList{QStringLiteral("left"), QStringLiteral("right"), QStringLiteral("center"), QStringLiteral("justify")}.at(int(value)));
        }
        for (const auto &field : std::array<std::pair<const char *, const char *>, 5>{{
                 {"1", "indentFirst"}, {"2", "indentLeft"}, {"3", "indentRight"}, {"4", "spaceBefore"}, {"5", "spaceAfter"}}})
            if (aiKey(features, field.first).type != Value::Null) properties.insert(QLatin1String(field.second), number(field.first));
        if (aiKey(features, "6").type != Value::Null) {
            if (number("6") != 1) unsupported("AI11 paragraph resource configuration");
            properties.insert(QStringLiteral("configuration"), 1);
        }
        if (aiKey(features, "7").type != Value::Null) properties.insert(QStringLiteral("autoLeadingPercent"), number("7") * 100);
        if (aiKey(features, "8").type != Value::Null) {
            const double value = number("8");
            if (value != 0 && value != 1) unsupported("AI11 paragraph resource leading mode");
            properties.insert(QStringLiteral("leadingType"), 1 - int(value));
        }
        const auto hyphenate = aiKey(features, "9");
        if (hyphenate.type != Value::Null) {
            if (hyphenate.type != Value::Bool) unsupported("AI11 paragraph resource hyphenation");
            properties.insert(QStringLiteral("hyphenate"), bool(hyphenate.i));
        }
        const auto result = ParagraphStyles::Properties::fromMap(properties);
        if (!result) unsupported("AI11 invalid paragraph resource properties");
        return *result;
    }
    struct AiMeshColor {
        QString space;
        PdfBlend::Components values{};
    };
    QString aiMeshPaintSource(const MeshGradient &mesh,const QList<AiMeshColor> &sources) {
        const bool mixed=std::any_of(sources.cbegin(),sources.cend(),[&](const auto &s){return s.space!=sources.first().space;});
        // A mesh interpolates in one colour space. Keep homogeneous source
        // components exactly; mixed node colours enter the document's working
        // space before interpolation, retaining their original tuples too.
        const QString space=mixed ? nativeBlendSpace(m_aiCmyk ? QStringLiteral("cmyk") : QStringLiteral("rgb")) : sources.first().space;
        std::unique_ptr<PdfBlend::Colors> colors;
        if(mixed) colors=std::make_unique<PdfBlend::Colors>(out().defs());
        QList<PdfBlend::Components> values;QList<QColor> previews;QJsonArray originals;
        for(qsizetype i=0;i<sources.size();++i) {
            const auto &source=sources[i];
            values.append(mixed ? colors->convert(source.values,source.space,space) : source.values);
            previews.append(mesh.corners[i].color);
            if(mixed) originals.append(QJsonArray{source.space,source.values[0],source.values[1],source.values[2],source.values[3]});
        }
        QString source=PdfBlend::source(space,values,previews);
        auto data=QJsonDocument::fromJson(QByteArray::fromBase64(source.toLatin1())).object();
        // Retaining colour components must not opt native mesh geometry into
        // the conservative boundary coverage used by imported PDF shadings.
        data["meshCoverage"]="center";
        if(mixed) data["aiMeshSources"]=originals;
        source=QString::fromLatin1(QJsonDocument(data).toJson(QJsonDocument::Compact).toBase64());
        return QStringLiteral(" omavector:fill-source=\"%1\"").arg(source);
    }
    void aiRectangularMesh(const QByteArray &bytes) {
        // The Cartesian RGB profile of saved 3D appearances.
        // Curved patches and other colour models remain unsupported here.
        Scanner scanner(bytes);
        auto record=[&](const char *key) {
            const auto value=aiData(scanner,scanner.next());
            const auto name=scanner.next(),op=scanner.next();
            if(name.type!=Value::Name || name.exec || name.name!=key || op.type!=Value::Name || !op.exec || op.name!="X#") unsupported("Illustrator mesh record");
            return value;
        };
        auto marker=[&](const char *name) {
            const auto value=scanner.next(),op=scanner.next();
            if(value.type!=Value::Name || value.exec || value.name!=name || op.type!=Value::Name || !op.exec || op.name!="X#") unsupported("Illustrator mesh marker");
        };
        auto numbers=[&](const Value &v,int count) {
            if(!v.arr || v.arrLen!=count) unsupported("Illustrator mesh array");
            for(int i=0;i<count;++i)if(!v.at(i).isNumber() || !std::isfinite(v.at(i).number()) || std::abs(v.at(i).number())>1e7) unsupported("Illustrator mesh number");
        };
        const auto version=record("Version"),type=record("Type"),size=record("Size");
        numbers(size,2);
        if(version.type!=Value::Int || version.i!=2 || type.type!=Value::Name || type.exec || type.name!="Cartesian" || size.at(0).number()!=2 || size.at(1).number()!=2) unsupported("Illustrator mesh profile");
        marker("Data");
        MeshGradient mesh=MeshGradient::grid(QRectF(0,0,1,1),2,2,Qt::black);
        mesh.bicubic=true;   // Illustrator's mesh colour is always smooth
        QList<AiMeshColor> sources(mesh.corners.size());AiMeshColor colorSource;
        std::array<bool,9> corners{};std::array<bool,6> horizontal{},vertical{};
        std::array<double,4> splits{};QColor color;bool haveColor=false;
        auto near=[](QPointF a,QPointF b){return QLineF(a,b).length()<1e-7;};
        auto setEdge=[&](QList<MeshGradient::Edge> &edges,std::array<bool,6> &seen,int index,QPointF a,QPointF b,bool smoothA,bool smoothB) {
            if(seen[index] && (!near(edges[index].h1,a) || !near(edges[index].h2,b)
                || edges[index].smoothStart!=smoothA || edges[index].smoothEnd!=smoothB)) unsupported("Illustrator mesh shared edge");
            seen[index]=true;edges[index]={a,b,{},smoothA,smoothB};
        };
        for(int c=0;c<2;++c)for(int r=0;r<2;++r) {
            const auto patch=record("P"),split=record("R");numbers(patch,2);numbers(split,1);
            if(patch.at(0).number()!=c || patch.at(1).number()!=r) unsupported("Illustrator mesh patch order");
            splits[c*2+r]=split.at(0).number();
            std::array<QPointF,4> points,incoming,outgoing;std::array<QColor,4> colors;
            std::array<bool,4> smoothIncoming{},smoothOutgoing{};
            std::array<AiMeshColor,4> nodeSources;
            for(int n=0;n<4;++n) {
                auto value=aiData(scanner,scanner.next());auto key=scanner.next(),op=scanner.next();
                auto valid=[&](const char *name){return key.type==Value::Name && !key.exec && key.name==name && op.type==Value::Name && op.exec && op.name=="X#";};
                if(valid("CS")) {
                    if(!value.arr || value.arrLen!=6 || value.at(3).type!=Value::Name || value.at(3).exec || value.at(3).name!="DeviceRGB" || value.at(4).type!=Value::String || value.at(5).type!=Value::Name || value.at(5).exec || value.at(5).name!="Process") unsupported("Illustrator mesh colour");
                    for(int k=0;k<3;++k)if(!value.at(k).isNumber() || !std::isfinite(value.at(k).number()) || value.at(k).number()<0 || value.at(k).number()>1) unsupported("Illustrator mesh colour component");
                    color=aiRgb(value.at(0).number(),value.at(1).number(),value.at(2).number());haveColor=true;
                    colorSource={m_aiRgbSpace,{value.at(0).number(),value.at(1).number(),value.at(2).number(),0}};
                    value=aiData(scanner,scanner.next());key=scanner.next();op=scanner.next();
                }
                if(!valid("N") || !haveColor) unsupported("Illustrator mesh node");numbers(value,10);
                if(value.at(0).number()!=1) unsupported("Illustrator mesh colour tint");
                const double opacity=value.at(1).number();
                if(opacity<0 || opacity>1) unsupported("Illustrator mesh node opacity");
                for(int k:{6,9})if(value.at(k).number()!=0 && value.at(k).number()!=1) unsupported("Illustrator mesh tangent flag");
                smoothIncoming[n]=value.at(6).number()!=0;smoothOutgoing[n]=value.at(9).number()!=0;
                points[n]={value.at(2).number(),value.at(3).number()};incoming[n]={value.at(4).number(),value.at(5).number()};outgoing[n]={value.at(7).number(),value.at(8).number()};colors[n]=color;
                colors[n].setAlphaF(opacity);nodeSources[n]=colorSource;
            }
            marker("E");
            if(std::abs(points[0].y()-points[1].y())>1e-7 || std::abs(points[2].y()-points[3].y())>1e-7 || std::abs(points[0].x()-points[3].x())>1e-7 || std::abs(points[1].x()-points[2].x())>1e-7 || points[0].x()<=points[1].x() || points[0].y()<=points[3].y()) unsupported("Illustrator nonrectangular mesh");
            for(int n=0;n<4;++n) {
                if(!near(incoming[n],points[n]* (2./3)+points[(n+1)%4]/3) || !near(outgoing[n],points[n]*(2./3)+points[(n+3)%4]/3)) unsupported("Illustrator curved mesh");
                const int rr=r+(n>=2),cc=c+(n==1 || n==2),index=mesh.cornerIndex(rr,cc);
                if(corners[index] && (!near(mesh.corners[index].pos,points[n]) || mesh.corners[index].color!=colors[n])) unsupported("Illustrator mesh shared corner");
                corners[index]=true;mesh.corners[index]={points[n],colors[n]};sources[index]=nodeSources[n];
            }
            setEdge(mesh.hEdges,horizontal,mesh.hEdgeIndex(r,c),incoming[0],outgoing[1],smoothIncoming[0],smoothOutgoing[1]);
            setEdge(mesh.hEdges,horizontal,mesh.hEdgeIndex(r+1,c),outgoing[3],incoming[2],smoothOutgoing[3],smoothIncoming[2]);
            setEdge(mesh.vEdges,vertical,mesh.vEdgeIndex(r,c),outgoing[0],incoming[3],smoothOutgoing[0],smoothIncoming[3]);
            setEdge(mesh.vEdges,vertical,mesh.vEdgeIndex(r,c+1),incoming[1],outgoing[2],smoothIncoming[1],smoothOutgoing[2]);
        }
        if(!scanner.source().mid(scanner.pos).trimmed().isEmpty()) unsupported("Illustrator extra mesh data");
        const auto top=mesh.corner(0,0).pos,bottom=mesh.corner(2,2).pos;
        if(splits[0]!=0 || splits[3]!=-1 || std::abs(splits[1]-(top.y()-mesh.corner(1,0).pos.y())/(top.y()-bottom.y()))>1e-7 || std::abs(splits[2]-(top.x()-mesh.corner(0,1).pos.x())/(top.x()-bottom.x()))>1e-7) unsupported("Illustrator mesh split profile");
        if(m_aiCompound || m_gs.hasCurrent || !m_gs.path.isEmpty()) unsupported("Illustrator mesh graphics state");
        // Like paths and foreign artwork, a mesh consumes an appearance
        // record that precedes its paint, before any postfix target exists.
        if(m_aiGroupAppearance) {
            m_aiAlpha=m_aiGroupAlpha;m_aiBlend=m_aiGroupBlend;m_aiGroupAppearance=false;
        }
        // Illustrator's cubic Cartesian patches have zero corner mixed
        // derivatives. Anchored edge parameterization is not recovered;
        // use the bounded approximation rather than guessing knots.
        for(int r=0;r<mesh.rows;++r)for(int c=0;c<mesh.cols;++c)mesh.makeZeroTwistTensor(r,c);
        QPainterPath bounds; bounds.addRect(mesh.bounds().adjusted(-1,-1,1,1));
        m_aiLastArtwork=m_aiLastMeshArtwork=out().markPosition();m_aiLastArtworkLayer=false;
        ++m_aiVectorPaints;
        out().fillPath(bounds,m_gs.ctm,out().addMesh(mesh),false,m_aiAlpha,m_aiBlend,aiObjectAttributes()+aiMeshPaintSource(mesh,sources));
        if(m_report)m_report->add("ai.native-mesh","changed",1,"Illustrator mesh","The rectangular RGB mesh was converted to editable mesh controls.");
    }
    void aiCartesianMesh(const QByteArray &bytes) {
        // Any Cartesian RGB mesh, for a tolerant read. Patches come as
        // [column row] /P, corners 0-3 clockwise from (row, column), each
        // node with handles towards the next and the previous corner.
        // Anchor points Illustrator allows on a mesh line (/S, /A) are listed
        // before the corner that ends their edge, in the line's own
        // direction (left to right, top to bottom) as [point toStart toEnd];
        // the edge keeps them.
        Scanner scanner(bytes);
        auto record=[&](Value *value,QByteArray *key) {
            // A view avoids copying the entire remaining mesh for every
            // record; large Cartesian meshes otherwise cost quadratic work.
            if (QByteArrayView(scanner.source()).sliced(scanner.pos).trimmed().isEmpty()) return false;
            const Value first=scanner.next();
            Value name;
            if (first.type==Value::Name && !first.exec) {
                // A marker (/Data X#) or a name-valued record (/Cartesian /Type X#).
                name=scanner.next();
                if (name.type==Value::Name && name.exec && name.name=="X#") { *value={}; *key=first.name; return true; }
                *value=first;
            } else { *value=aiData(scanner,first); name=scanner.next(); }
            const Value op=scanner.next();
            if (name.type!=Value::Name || name.exec || op.type!=Value::Name || !op.exec || op.name!="X#") unsupported("Illustrator mesh record");
            *key=name.name; return true;
        };
        auto numbers=[&](const Value &v,int count) {
            if (!v.arr || v.arrLen!=count) unsupported("Illustrator mesh array");
            for (int i=0;i<count;++i) if (!v.at(i).isNumber() || !std::isfinite(v.at(i).number()) || std::abs(v.at(i).number())>1e7) unsupported("Illustrator mesh number");
        };
        Value value; QByteArray key;
        auto expect=[&](const char *name) { if (!record(&value,&key) || key!=name) unsupported("Illustrator mesh profile"); };
        expect("Version"); if (value.type!=Value::Int || (value.i!=1 && value.i!=2)) unsupported("Illustrator mesh profile");
        const int version=value.i;
        expect("Type"); if (value.type!=Value::Name || value.exec || value.name!="Cartesian") unsupported("Illustrator mesh profile");
        expect("Size"); numbers(value,2);
        const int cols=int(value.at(0).number()), rows=int(value.at(1).number());
        if (cols!=value.at(0).number() || rows!=value.at(1).number() || cols<1 || rows<1 || cols>64 || rows>64) unsupported("Illustrator mesh size");
        expect("Data");
        MeshGradient mesh=MeshGradient::grid(QRectF(0,0,1,1),rows,cols,Qt::black);
        mesh.bicubic=true;   // Illustrator's mesh colour is always smooth
        QList<AiMeshColor> sources(mesh.corners.size());AiMeshColor colorSource;
        std::vector<char> corners(mesh.corners.size()), horizontal(mesh.hEdges.size()), vertical(mesh.vEdges.size()), patches(size_t(rows)*cols);
        // Both versions can omit /CS for DeviceGray (notably opacity meshes).
        // An explicit named or device colour record overrides that default.
        QColor color; bool haveColor=false; int nodeChannels=1;
        auto near=[](QPointF a,QPointF b) { return QLineF(a,b).length()<=1e-4*std::max<qreal>(1,std::max(std::abs(a.x()),std::abs(a.y()))); };
        auto setEdge=[&](QList<MeshGradient::Edge> &edges,std::vector<char> &seen,int index,const MeshGradient::Edge &edge) {
            if (seen[index]) {
                const auto &known=edges[index];
                bool same=near(known.h1,edge.h1) && near(known.h2,edge.h2) && known.via.size()==edge.via.size()
                    && known.smoothStart==edge.smoothStart && known.smoothEnd==edge.smoothEnd;
                for (int i=0;same && i<edge.via.size();++i) same=near(known.via[i],edge.via[i]);
                if (!same) unsupported("Illustrator mesh shared edge");
            }
            seen[index]=1; edges[index]=edge;
        };
        struct Anchor { QPointF pos, toStart, toEnd; };
        for (int count=0;count<rows*cols;++count) {
            expect("P"); numbers(value,2);
            const int c=int(value.at(0).number()), r=int(value.at(1).number());
            if (c!=value.at(0).number() || r!=value.at(1).number() || c<0 || r<0 || c>=cols || r>=rows || patches[size_t(r)*cols+c]) unsupported("Illustrator mesh patch order");
            patches[size_t(r)*cols+c]=1;
            expect("R"); numbers(value,1);
            std::array<QPointF,4> points, toNext, toPrevious; std::array<QColor,4> colors;
            std::array<bool,4> smoothNext{},smoothPrevious{};
            std::array<AiMeshColor,4> nodeSources;
            std::array<QList<Anchor>,4> anchors; // anchors[n]: the edge that ends at corner n
            int nodes=0;
            for (;;) {
                if (!record(&value,&key)) unsupported("Truncated Illustrator mesh patch");
                if (key=="E") break;
                if (key=="CS") {
                    if (value.type==Value::Name && !value.exec) {
                        nodeChannels=value.name=="DeviceRGB" ? 3 : value.name=="DeviceGray" ? 1 : value.name=="DeviceCMYK" ? 4 : 0;
                        if (!nodeChannels) unsupported("Illustrator mesh colour space");
                        haveColor=false;
                        continue;
                    }
                    nodeChannels=0;
                    if (!value.arr || value.arrLen!=6 || value.at(3).type!=Value::Name || value.at(3).exec || value.at(3).name!="DeviceRGB" || value.at(4).type!=Value::String || value.at(5).type!=Value::Name || value.at(5).exec || value.at(5).name!="Process") unsupported("Illustrator mesh colour");
                    for (int k=0;k<3;++k) if (!value.at(k).isNumber() || !std::isfinite(value.at(k).number()) || value.at(k).number()<0 || value.at(k).number()>1) unsupported("Illustrator mesh colour component");
                    color=aiRgb(value.at(0).number(),value.at(1).number(),value.at(2).number()); haveColor=true;
                    colorSource={m_aiRgbSpace,{value.at(0).number(),value.at(1).number(),value.at(2).number(),0}};
                } else if (key=="S" || key=="A") {
                    numbers(value,7);
                    if (nodes>=4 || value.at(6).number()!=1) unsupported("Illustrator mesh anchor");
                    anchors[nodes].append({{value.at(0).number(),value.at(1).number()},{value.at(2).number(),value.at(3).number()},{value.at(4).number(),value.at(5).number()}});
                } else if (key=="N") {
                    // Named colours carry a tint; device spaces carry their
                    // channels directly. Version 2 adds node opacity before
                    // the coordinates. Each tangent has a Boolean editing link,
                    // not a rational weight: zero still draws its full Bezier
                    // control polygon (also present in the saved PDF shading).
                    const int components=nodeChannels ? nodeChannels : 1;
                    numbers(value,components+(version==2 ? 9 : 8));
                    if (nodeChannels) {
                        for (int k=0;k<nodeChannels;++k)
                            if (value.at(k).number()<0 || value.at(k).number()>1) unsupported("Illustrator mesh colour component");
                        if (nodeChannels==3) {
                            color=aiRgb(value.at(0).number(),value.at(1).number(),value.at(2).number());
                            colorSource={m_aiRgbSpace,{value.at(0).number(),value.at(1).number(),value.at(2).number(),0}};
                        } else if (nodeChannels==4) {
                            color=aiCmyk(value.at(0).number(),value.at(1).number(),value.at(2).number(),value.at(3).number());
                            colorSource={m_aiCmykSpace,{value.at(0).number(),value.at(1).number(),value.at(2).number(),value.at(3).number()}};
                        }
                        else {
                            const double gray=value.at(0).number();
                            color=m_aiCmyk ? aiCmyk(0,0,0,1-gray) : aiRgb(gray,gray,gray);
                            colorSource=m_aiCmyk ? AiMeshColor{m_aiCmykSpace,{0,0,0,1-gray}} : AiMeshColor{m_aiRgbSpace,{gray,gray,gray,0}};
                        }
                        haveColor=true;
                    } else if (value.at(0).number()!=1) unsupported("Illustrator mesh colour tint");
                    if (nodes>=4 || !haveColor) unsupported("Illustrator mesh node");
                    const int coordinates=components+(version==2 ? 1 : 0);
                    const double opacity=version==2 ? value.at(components).number() : 1;
                    if (opacity<0 || opacity>1) unsupported("Illustrator mesh node opacity");
                    for (int k:{coordinates+4,coordinates+7}) if (value.at(k).number()!=0 && value.at(k).number()!=1) unsupported("Illustrator mesh tangent flag");
                    smoothNext[nodes]=value.at(coordinates+4).number()!=0;
                    smoothPrevious[nodes]=value.at(coordinates+7).number()!=0;
                    points[nodes]={value.at(coordinates).number(),value.at(coordinates+1).number()};
                    toNext[nodes]={value.at(coordinates+2).number(),value.at(coordinates+3).number()};
                    toPrevious[nodes]={value.at(coordinates+5).number(),value.at(coordinates+6).number()};
                    colors[nodes]=color;
                    // Opacity belongs to this node, not the persistent /CS
                    // colour: the next node may reuse that colour at any alpha.
                    colors[nodes].setAlphaF(opacity);nodeSources[nodes]=colorSource; ++nodes;
                } else unsupported("Illustrator mesh record");
            }
            if (nodes!=4) unsupported("Illustrator mesh node count");
            for (int n=0;n<4;++n) {
                const int index=mesh.cornerIndex(r+(n>=2),c+(n==1 || n==2));
                if (corners[index] && (!near(mesh.corners[index].pos,points[n]) || mesh.corners[index].color!=colors[n])) unsupported("Illustrator mesh shared corner");
                corners[index]=1; mesh.corners[index]={points[n],colors[n]};sources[index]=nodeSources[n];
            }
            // One mesh line from `start` to `end` in its own direction.
            auto line=[&](QPointF startHandle,QPointF endHandle,const QList<Anchor> &along,bool smoothStart,bool smoothEnd) {
                MeshGradient::Edge edge{startHandle,endHandle,{},smoothStart,smoothEnd};
                for (const auto &a:along) edge.via<<a.toStart<<a.pos<<a.toEnd;
                return edge;
            };
            setEdge(mesh.hEdges,horizontal,mesh.hEdgeIndex(r,c),line(toNext[0],toPrevious[1],anchors[1],smoothNext[0],smoothPrevious[1]));
            setEdge(mesh.vEdges,vertical,mesh.vEdgeIndex(r,c+1),line(toNext[1],toPrevious[2],anchors[2],smoothNext[1],smoothPrevious[2]));
            setEdge(mesh.hEdges,horizontal,mesh.hEdgeIndex(r+1,c),line(toPrevious[3],toNext[2],anchors[3],smoothPrevious[3],smoothNext[2]));
            setEdge(mesh.vEdges,vertical,mesh.vEdgeIndex(r,c),line(toPrevious[0],toNext[3],anchors[0],smoothPrevious[0],smoothNext[3]));
        }
        if (record(&value,&key)) unsupported("Illustrator extra mesh data");
        if (m_aiCompound || m_gs.hasCurrent || !m_gs.path.isEmpty()) unsupported("Illustrator mesh graphics state");
        if (m_aiGroupAppearance) {
            m_aiAlpha=m_aiGroupAlpha;m_aiBlend=m_aiGroupBlend;m_aiGroupAppearance=false;
        }
        // Illustrator's cubic Cartesian patches have zero corner mixed
        // derivatives. Anchored edge parameterization is not recovered;
        // use the bounded approximation rather than guessing knots.
        for(int r=0;r<mesh.rows;++r)for(int c=0;c<mesh.cols;++c)mesh.makeZeroTwistTensor(r,c);
        QPainterPath bounds; bounds.addRect(mesh.bounds().adjusted(-1,-1,1,1));
        m_aiLastArtwork=m_aiLastMeshArtwork=out().markPosition();m_aiLastArtworkLayer=false;
        ++m_aiVectorPaints;
        out().fillPath(bounds,m_gs.ctm,out().addMesh(mesh),false,m_aiAlpha,m_aiBlend,aiObjectAttributes()+aiMeshPaintSource(mesh,sources));
        if (m_report) m_report->add("ai.native-mesh","changed",1,"Illustrator mesh","The mesh was converted to editable mesh controls.");
    }
    Value aiStyleFeatures(const Value &sheet, bool paragraph = false) {
        const auto objects=aiKey(m_aiTextDocument,"1"),resources=aiKey(m_aiTextDocument,"0");
        const auto defaults=aiKey(objects,paragraph?"3":"2"),table=aiKey(aiKey(resources,paragraph?"6":"5"),"0");
        if(!defaults.dict)unsupported("AI11 multiline style defaults");
        auto merged=std::make_shared<DictData>(*defaults.dict);QSet<int> visiting;
        std::function<void(const Value &,int,int)> inherit;
        inherit=[&](const Value &entry,int own,int depth) {
            ImportBudget::charge(ImportBudget::Operations,1);
            if(depth>64)unsupported("AI11 multiline style inheritance depth");
            if(entry.type==Value::Null)return;
            if(entry.isNumber()) {
                const double n=entry.number();
                if(!table.arr || !std::isfinite(n) || n<0 || n>=table.arrLen || n!=std::floor(n))unsupported("AI11 multiline style reference");
                const int index=int(n);const auto resource=aiKey(table.at(index),"0");
                if(!resource.dict)unsupported("AI11 multiline style reference");
                if(visiting.contains(index))unsupported("AI11 multiline cyclic style inheritance");
                visiting.insert(index);inherit(resource,index,depth+1);visiting.remove(index);return;
            }
            if(!entry.dict)unsupported("AI11 multiline style dictionary");
            const auto parent=aiKey(entry,paragraph?"6":"5");
            if(parent.type!=Value::Null) {
                if(!parent.isNumber() || !std::isfinite(parent.number()) || parent.number()!=std::floor(parent.number()))unsupported("AI11 multiline parent style reference");
                if(!(own==0 && parent.number()==0))inherit(parent,-1,depth+1);
            }
            const auto features=aiKey(entry,paragraph?"5":"6");
            if(features.type!=Value::Null && !features.dict)unsupported("AI11 multiline style features");
            if(features.dict)for(const auto &v:features.dict->map)merged->put(v.first,v.second);
        };
        inherit(sheet,-1,0);return Value::dictionary(merged);
    }
    QByteArray aiRecoverFontLayout(const QByteArray &identity, const QByteArray &bytes) {
        QRawFont font(bytes,1000,QFont::PreferNoHinting);if(!font.isValid())return bytes;
        if(!font.fontTable("fvar").isEmpty())return bytes;
        const auto dGlyph=font.glyphIndexesForString(QStringLiteral("d"));
        const bool needAscent=(dGlyph.isEmpty() || !dGlyph.first()) && PdfFontProgram::recoveredAscender(font)==0;
        const bool needPairs=font.fontTable("GPOS").isEmpty() && font.fontTable("kern").isEmpty() && font.fontTable("kerx").isEmpty();
        if(!needAscent && !needPairs)return bytes;
        const qreal units=font.unitsPerEm();if(units<16 || units>16384)return bytes;font.setPixelSize(units);
        const auto resources=aiKey(m_aiTextDocument,"0"),objects=aiKey(m_aiTextDocument,"1");
        const auto stories=aiKey(objects,"1"),frames=aiKey(aiKey(resources,"8"),"0"),fonts=aiKey(aiKey(resources,"1"),"0");
        QMap<quint32,qreal> pairs;QSet<quint32> ambiguous,uncertainGlyphs;QHash<quint32,quint32> sourceGlyphs;
        qreal ascender=0;bool conflictingAscent=false;
        for(int si=0;si<stories.arrLen;++si) {
            ImportBudget::checkpoint();const auto story=stories.at(si),model=aiKey(story,"0"),view=aiKey(story,"1");
            const auto runs=aiKey(aiKey(model,"6"),"0"),refs=aiKey(view,"0");
            if(runs.arrLen!=1 || refs.arrLen!=1)continue;
            Value features;
            try {features=aiStyleFeatures(aiKey(aiKey(runs.at(0),"0"),"0"));}catch(const PsUnsupported &){continue;}
            const auto number=[&](const char *key,double fallback) {const auto v=aiKey(features,key);return v.type==Value::Null?fallback:v.isNumber()?v.number():std::numeric_limits<double>::quiet_NaN();};
            const double fi=number("0",-1),size=number("1",0),tracking=number("8",0);
            if(!std::isfinite(fi) || fi<0 || fi>=fonts.arrLen || fi!=std::floor(fi)
               || aiString(aiKey(aiKey(aiKey(fonts.at(int(fi)),"0"),"0"),"0")).toUtf8()!=identity
               || !std::isfinite(size) || size<=0 || size>100000 || !std::isfinite(tracking)
               || number("6",1)!=1 || number("7",1)!=1 || number("9",0)!=0 || number("10",0)!=0 || number("11",1)!=1)continue;
            const auto ref=aiKey(refs.at(0),"0");
            if(!ref.isNumber() || !std::isfinite(ref.number()) || ref.number()<0 || ref.number()>=frames.arrLen || ref.number()!=std::floor(ref.number()))continue;
            const auto frame=aiKey(frames.at(int(ref.number())),"0"),settings=aiKey(frame,"2");
            const auto frameKind=aiKey(settings,"0");
            const bool area=frameKind.isNumber() && frameKind.number()==1;
            const bool point=frameKind.type==Value::Null || (frameKind.isNumber() && frameKind.number()==0);
            if((!area && !point) || aiKey(settings,"3").number()>1 || aiKey(settings,"4").number()>1)continue;
            // Saved view positions are usable only for unambiguous, unscaled
            // single-style Latin glyph sequences. Complex shaping remains
            // represented by its original font tables, never inferred here.
            QString text=aiString(aiKey(model,"0"));if(number("12",0)==2)text=text.toUpper();else if(number("12",0)!=0)continue;
            QList<Value> lines;
            std::function<void(const Value &,int)> collect=[&](const Value &node,int depth) {
                ImportBudget::charge(ImportBudget::Operations,1);if(depth>32)return;
                if(aiKey(node,"99").name=="L"){lines<<node;return;}
                const auto children=node.arr?node:aiKey(node,"6");for(int i=0;i<children.arrLen;++i)collect(children.at(i),depth+1);
            };
            collect(aiKey(view,"2"),0);if(lines.isEmpty())continue;
            const auto first=lines.first(),base=aiKey(first,"10"),baseline=aiKey(settings,"10");
            const auto mode=aiKey(baseline,"0"),minimum=aiKey(baseline,"1");
            if(area && needAscent && (mode.type==Value::Null || (mode.isNumber() && mode.number()==1))
               && base.isNumber() && std::isfinite(base.number()) && base.number()>0 && base.number()<=size*4
               && (minimum.type==Value::Null || (minimum.isNumber() && minimum.number()<base.number()-1e-4))) {
                const qreal measured=base.number()/size;
                if(ascender && std::abs(ascender-measured)>1./65536)conflictingAscent=true;
                else if(!ascender)ascender=measured;
            }
            if(!needPairs)continue;
            // Justification and differing per-character overrides cannot be
            // mistaken for font kerning. Only the simple paragraph modes fit.
            bool justified=aiKey(aiKey(objects,"3"),"0").number()>2;
            const auto paragraphs=aiKey(aiKey(model,"5"),"0");
            for(int pi=0;pi<paragraphs.arrLen;++pi) {
                const auto sheet=aiKey(aiKey(paragraphs.at(pi),"0"),"0");
                try {const auto resolved=aiStyleFeatures(sheet,true);const auto align=aiKey(resolved,"0");
                    if(!align.isNumber() || align.number()<0 || align.number()>2)justified=true;
                } catch(const PsUnsupported &) {justified=true;}
            }
            if(justified)continue;
            for(const auto &line:lines) {
                const auto segments=aiKey(line,"6");if(segments.arrLen!=1)continue;
                const auto segment=segments.at(0),range=aiKey(segment,"15"),start=aiKey(segment,"20"),length=aiKey(range,"0"),glyphs=aiKey(segment,"6");
                if(!start.isNumber() || !length.isNumber() || start.number()!=std::floor(start.number()) || length.number()!=std::floor(length.number())
                   || start.number()<0 || length.number()<2 || start.number()+length.number()>text.size() || glyphs.arrLen!=1)continue;
                const auto group=glyphs.at(0),positions=aiKey(group,"21"),indices=aiKey(positions,"0"),x=aiKey(positions,"1"),y=aiKey(positions,"2");
                if(aiKey(group,"99").name!="G" || indices.arrLen!=length.number() || x.arrLen!=indices.arrLen+1 || y.arrLen!=1)continue;
                bool valid=true;
                for(int i=0;i<indices.arrLen;++i) {
                    const auto id=indices.at(i);
                    if(!id.isNumber() || !std::isfinite(id.number()) || id.number()<=0 || id.number()>65535 || id.number()!=std::floor(id.number()))valid=false;
                }
                for(int i=0;i<x.arrLen;++i)if(!x.at(i).isNumber() || !std::isfinite(x.at(i).number()) || std::abs(x.at(i).number())>1e8)valid=false;
                // Per-glyph width/spacing adjustments are layout effects, not
                // a reusable font pair. Accept only the uniform tracking we
                // already subtracted from the saved advance.
                const auto adjustments=aiKey(group,"6"),values=aiKey(adjustments,"0"),counts=aiKey(adjustments,"1");
                if(adjustments.type!=Value::Null) {
                    if(!values.arr || !counts.arr || values.arrLen!=counts.arrLen)valid=false;
                    int covered=0;
                    for(int i=0;i<values.arrLen;++i) {
                        const auto value=values.at(i),count=counts.at(i);
                        if(!value.dict || !count.isNumber() || !std::isfinite(count.number()) || count.number()<=0 || count.number()>indices.arrLen-covered || count.number()!=std::floor(count.number())){valid=false;break;}
                        covered+=int(count.number());
                        for(const auto &v:value.dict->map)if(v.first!="3" || !v.second.isNumber() || !std::isfinite(v.second.number()) || std::abs(v.second.number()-tracking*size/1000)>.0001)valid=false;
                    }
                    if(covered!=indices.arrLen)valid=false;
                }
                if(!valid)continue;
                const QString part=text.mid(int(start.number()),int(length.number()));
                bool simple=true;for(QChar c:part)if((c.unicode()<32 || c.unicode()>126) && c!='\r')simple=false;
                if(!simple)continue;
                const auto ids=font.glyphIndexesForString(part);const auto advances=font.advancesForGlyphIndexes(ids);
                if(ids.size()!=part.size() || advances.size()!=ids.size())continue;
                // An alternate/substituted glyph can have the same character
                // count. Do not turn its positions into the default cmap
                // glyph's kerning if source glyph identities disagree.
                for(int i=0;i<ids.size();++i)if(ids[i] && !part[i].isSpace()) {
                    const auto native=quint32(indices.at(i).number());
                    if(sourceGlyphs.contains(ids[i]) && sourceGlyphs.value(ids[i])!=native)uncertainGlyphs.insert(ids[i]);
                    else sourceGlyphs.insert(ids[i],native);
                }
                for(int i=0;i+1<part.size();++i) {
                    if(part[i].isSpace() || part[i+1].isSpace() || !ids[i] || !ids[i+1])continue;
                    if(!x.at(i).isNumber() || !x.at(i+1).isNumber())continue;
                    const qreal saved=x.at(i+1).number()-x.at(i).number();
                    const qreal delta=(saved/size-tracking/1000)*units-advances[i].x();
                    if(!std::isfinite(delta) || std::abs(delta)>2*units || std::abs(delta-std::round(delta))>.25)continue;
                    const quint32 key=(ids[i]<<16)|ids[i+1];const qreal value=std::round(delta)/units;
                    if(pairs.contains(key) && pairs[key]!=value)ambiguous.insert(key);
                    else pairs.insert(key,value);
                    if(pairs.size()>4096)return bytes;
                }
            }
        }
        for(auto key:ambiguous)pairs.remove(key);
        for(auto it=pairs.begin();it!=pairs.end();) {
            if(it.value()==0 || uncertainGlyphs.contains(it.key()>>16) || uncertainGlyphs.contains(it.key()&0xffff))it=pairs.erase(it);
            else ++it;
        }
        if(conflictingAscent)ascender=0;
        if(pairs.isEmpty() && !ascender)return bytes;
        const auto recovered=PdfFontProgram(bytes).withLayoutMetrics(pairs,ascender);
        return recovered.isEmpty()?bytes:recovered;
    }
    void aiReadParagraphResources(const QByteArray &source, bool alternate = false) {
        const auto resources = aiKey(m_aiTextDocument, "0"), objects = aiKey(m_aiTextDocument, "1");
        const auto table = aiKey(aiKey(resources, "6"), "0");
        m_aiParagraphStyles = {};
        bool namedInventory = false;
        for (int i = 0; i < table.arrLen; ++i)
            namedInventory |= !aiString(aiKey(aiKey(table.at(i), "0"), "0")).isEmpty();
        // A bounded model can carry anonymous resource dictionaries.
        // Keep their effective-format route; do not invent named identities.
        if (namedInventory) {
            if (table.type != Value::Array || !table.arr || table.arrLen < 1 || table.arrLen > 4096) unsupported("AI11 paragraph resource table");
            // Definitions can survive while Adobe hides their names from the
            // catalogue. This model represents a complete catalogue in table
            // order; do not silently register hidden or reordered resources.
            const Value display = aiKey(aiKey(resources, "6"), "1");
            if (display.type != Value::Array || !display.arr || display.arrLen != table.arrLen)
                unsupported("AI11 paragraph resource catalogue");
            for (int i = 0; i < display.arrLen; ++i) {
                const Value entry = display.at(i), index = aiKey(entry, "0");
                if (!entry.dict || entry.dict->map.size() != 1 || index.type != Value::Int || index.i != i)
                    unsupported("AI11 paragraph resource catalogue order");
            }
            const QString profileId = QStringLiteral("ai-paragraph-") + QString::fromLatin1(QCryptographicHash::hash(source, QCryptographicHash::Sha256).toHex());
            using Baseline = ParagraphStyles::NativeBaseline;
            Baseline nativeBaseline = Baseline::PointText, normalBaseline = Baseline::PointText;
            const auto normal = aiKey(table.at(0), "0");
            const auto normalFeatures = aiKey(normal, "5"), defaults = aiKey(objects, "3");
            const bool normalEmpty = aiExactParagraphBaseline(normalFeatures, Baseline::EmptyArtwork);
            const bool defaultsEmpty = aiExactParagraphBaseline(defaults, Baseline::EmptyArtwork);
            const bool normalLegacy = aiExactParagraphBaseline(normalFeatures, Baseline::EmptyArtworkLegacy);
            const bool defaultsLegacy = aiExactParagraphBaseline(defaults, Baseline::EmptyArtworkLegacy);
            const bool normalArtwork = aiExactParagraphBaseline(normalFeatures, Baseline::LegacyArtwork);
            const bool defaultsArtwork = aiExactParagraphBaseline(defaults, Baseline::LegacyArtwork);
            // A tolerant read keeps standard point-text defaults when Adobe's
            // default paragraph profile is not one this model can preserve.
            const auto unknownProfile = [&](const char *what) {
                if (!m_aiTolerant) unsupported(what);
                if (m_report) m_report->add("ai.paragraph-defaults", "changed", 1, "Paragraph styles",
                    "Illustrator's default paragraph settings were not recognised; standard defaults are used.");
            };
            if (normalEmpty || defaultsEmpty || normalLegacy || defaultsLegacy || normalArtwork || defaultsArtwork) {
                if (!((normalEmpty && defaultsEmpty) || (normalLegacy && defaultsLegacy) || (normalArtwork && defaultsArtwork)) || table.arrLen != 1
                    || aiKey(normal, "0").type != Value::String
                    || aiKey(normal, "6").type != Value::Null
                    || !aiUnusedParagraphTables(resources, objects))
                    unknownProfile("AI11 unused paragraph baseline resources");
                else nativeBaseline = normalBaseline = normalArtwork ? Baseline::LegacyArtwork
                    : normalLegacy ? Baseline::EmptyArtworkLegacy : Baseline::EmptyArtwork;
            } else if (aiExactParagraphBaseline(normalFeatures, Baseline::PointTextTenth)) {
                normalBaseline = Baseline::PointTextTenth;
                if (aiExactParagraphBaseline(defaults, Baseline::PointTextTenth))
                    nativeBaseline = Baseline::PointTextTenth;
                else if (!aiExactParagraphBaseline(defaults, Baseline::PointText))
                    unknownProfile("AI11 unsupported paragraph baseline pair");
                // Compatible AI files can hold canonical document defaults
                // with the distinct closed Normal form.
                // Preserve this pair without interpreting its field numbers.
            } else if (aiExactParagraphBaseline(normalFeatures, Baseline::PointTextLegacy)
                       && aiExactParagraphBaseline(defaults, Baseline::PointTextLegacy)) {
                nativeBaseline = normalBaseline = Baseline::PointTextLegacy;
            } else if (alternate && aiExactParagraphBaseline(normalFeatures, Baseline::LegacyEffectText)
                       && aiExactParagraphBaseline(defaults, Baseline::LegacyEffectText)) {
                nativeBaseline = normalBaseline = Baseline::LegacyEffectText;
            } else if (aiExactParagraphBaseline(normalFeatures, Baseline::LegacyText)
                       && aiExactParagraphBaseline(defaults, Baseline::LegacyText)) {
                nativeBaseline = normalBaseline = Baseline::LegacyText;
            } else if (!aiExactParagraphBaseline(normalFeatures, Baseline::PointText)
                       || !aiExactParagraphBaseline(defaults, Baseline::PointText)) {
                // Sparse named Normal/default dictionaries leave opaque fields
                // for Illustrator to fill in. They are not the closed Point
                // baseline just because their remaining fields match.
                unknownProfile("AI11 unsupported paragraph baseline pair");
            }
            QList<std::optional<int>> parents;
            for (int i = 0; i < table.arrLen; ++i) {
                ImportBudget::charge(ImportBudget::Operations, 1);
                const auto sheet = aiKey(table.at(i), "0"), name = aiKey(sheet, "0"), uuid = aiKey(sheet, "97"), parent = aiKey(sheet, "6");
                if (!sheet.dict || name.type != Value::String || (uuid.type != Value::Null && uuid.type != Value::String)) unsupported("AI11 paragraph resource identity");
                if (name.bytes().startsWith("\xfe\xff") && name.bytes().size() % 2) unsupported("AI11 paragraph resource name encoding");
                ParagraphStyles::Resource resource;
                resource.profileId = profileId; resource.name = resource.sourceName = aiString(name);
                if (uuid.type != Value::Null) resource.nativeUuid = aiString(uuid);
                // Native slots are local to this exact source document; names,
                // filenames and random application IDs are never identities.
                resource.id = profileId + QStringLiteral(":p:%1:").arg(i)
                    + QString::fromLatin1(QCryptographicHash::hash(uuid.bytes(), QCryptographicHash::Sha256).toHex().left(16));
                resource.properties = aiParagraphProperties(aiKey(sheet, "5"), i == 0, normalBaseline);
                std::optional<int> parentIndex;
                if (parent.type != Value::Null) {
                    const double value = parent.number();
                    if (!parent.isNumber() || !std::isfinite(value) || value != std::floor(value) || value < 0 || value >= table.arrLen) unsupported("AI11 paragraph resource parent");
                    parentIndex = int(value);
                }
                parents.append(parentIndex); m_aiParagraphStyles.resources.append(resource);
            }
            for (int i = 0; i < parents.size(); ++i)
                if (parents[i]) m_aiParagraphStyles.resources[i].parentId = m_aiParagraphStyles.resources[*parents[i]].id;
            m_aiParagraphStyles.primaryProfileId = profileId;
            const std::optional<Baseline> normalOverride = normalBaseline == nativeBaseline
                ? std::nullopt : std::optional<Baseline>(normalBaseline);
            m_aiParagraphStyles.profiles.append({profileId, aiParagraphProperties(defaults, true, nativeBaseline),
                                                m_aiParagraphStyles.resources.first().id, nativeBaseline, normalOverride});
            if (!ParagraphStyles::problem(m_aiParagraphStyles).isEmpty()) unsupported("AI11 invalid paragraph resource graph");

        }
        const auto characters = aiKey(aiKey(resources, "5"), "0");
        int namedCharacters = 0;
        for (int i = 1; i < characters.arrLen; ++i)
            if (!aiString(aiKey(aiKey(characters.at(i), "0"), "0")).isEmpty()) ++namedCharacters;
        if (namedCharacters && m_report)
            m_report->add("ai.named-character-style-identity", "changed", 1, "Named character styles",
                          "Effective character formatting remains editable; named character style definitions and associations are not retained.");
    }
    ParagraphStyles::Binding aiParagraphBinding(const Value &sheet) {
        ParagraphStyles::Binding result;
        int index = 0;
        if (sheet.type != Value::Null) {
            const auto reference = sheet.isNumber() ? sheet : aiKey(sheet, "6");
            const double value = reference.number();
            if (!reference.isNumber() || !std::isfinite(value) || value != std::floor(value) || value < 0 || value >= m_aiParagraphStyles.resources.size()) unsupported("AI11 paragraph association reference");
            index = int(value);
            if (!sheet.isNumber()) {
                if (!sheet.dict) unsupported("AI11 paragraph association sheet");
                const auto name = aiKey(sheet, "0");
                if (name.type != Value::Null && (name.type != Value::String || !aiString(name).isEmpty())) unsupported("AI11 named inline paragraph style");
                result.local = aiParagraphProperties(aiKey(sheet, "5"));
            }
        }
        if (m_aiParagraphStyles.resources.isEmpty()) unsupported("AI11 missing paragraph resources");
        result.resourceId = m_aiParagraphStyles.resources[index].id;
        return result;
    }
    void aiModernText(int storyIndex, int frameIndex, const QByteArray &hostPath) {
        if (!m_aiDeferredParagraphFailure.isEmpty()) unsupported(m_aiDeferredParagraphFailure.constData());
        const auto *profile = ParagraphStyles::profile(m_aiParagraphStyles, m_aiParagraphStyles.primaryProfileId);
        if (profile && ParagraphStyles::inactiveArtworkBaseline(ParagraphStyles::normalBaseline(*profile)))
            unsupported("AI11 unused paragraph baseline on text");
        const Value resources = aiKey(m_aiTextDocument, "0"), objects = aiKey(m_aiTextDocument, "1");
        const Value story = aiKey(objects, "1").at(storyIndex), model = aiKey(story, "0"), view = aiKey(story, "1");
        const Value encodedText=aiKey(model,"0"); const QByteArray storyBytes=encodedText.bytes();
        // Detect the extended route in bytes, before aiString can discard an
        // incomplete UTF-16 unit. Single-line, area and path text decode as usual.
        const bool utf16=storyBytes.startsWith("\xfe\xff");
        bool rawMultiline=false;
        const int stride=utf16?2:1, first=utf16?2:0;
        for(int i=first;i+stride<=storyBytes.size();i+=stride) {
            const quint16 c=utf16?qFromBigEndian<quint16>(storyBytes.constData()+i):uchar(storyBytes[i]);
            if(((c==13 || c==10) && i+stride<storyBytes.size()) || c==3 || c==0x2028 || c==0x2029) rawMultiline=true;
        }
        QString rawText=rawMultiline?QString():aiString(encodedText), text=rawText;
        if (text.endsWith('\r') || text.endsWith('\n')) text.chop(1);
        if (!rawMultiline && text.isEmpty()) return;
        const Value frames = aiKey(aiKey(resources, "8"), "0");
        const Value frameRef = aiKey(view, "0").at(frameIndex);
        if (aiKey(view,"0").arrLen!=1) unsupported("AI11 threaded text");
        if(rawMultiline) {
            const auto index=aiKey(frameRef,"0"); const double number=index.number();
            if(frames.type!=Value::Array || !frames.arr || !frameRef.dict || !index.isNumber()
                || !std::isfinite(number) || number<0 || number>=frames.arrLen || number!=std::floor(number))
                unsupported("AI11 multiline frame reference");
        }
        const Value frame = aiKey(frames.at(int(aiKey(frameRef, "0").number())), "0");
        const Value frameData = aiKey(frame, "2"), pos = aiKey(frame, "0"), matrix = aiKey(frameData, "2");
        if(rawMultiline) {
            const auto value=aiKey(frameData,"0"); const double number=value.number();
            if(!frame.dict || (frame.dict->get("2") && !frameData.dict)) unsupported("AI11 multiline frame data");
            if(frameData.dict && frameData.dict->get("0") && (!value.isNumber() || !std::isfinite(number)
                || number<0 || number>2 || number!=std::floor(number))) unsupported("AI11 multiline frame kind");
        }
        const int kind=int(aiKey(frameData,"0").number());
        if (profile && (ParagraphStyles::normalBaseline(*profile) == ParagraphStyles::NativeBaseline::PointTextTenth
                        || ParagraphStyles::normalBaseline(*profile) == ParagraphStyles::NativeBaseline::PointTextLegacy) && kind != 0)
            unsupported("AI11 paragraph baseline on nonpoint text");
        if (frameRef.type == Value::Null || kind<0 || kind>2 || (kind==0 && ((matrix.type!=Value::Null && matrix.arrLen!=6) || pos.arrLen!=2)) || aiKey(frameData,"1").number()==2) unsupported("AI11 text frame");
        // The point-story route keeps CR-to-LF one-to-one:
        // character ranges include exactly one virtual final paragraph marker.
        const bool multilinePoint=kind==0 && rawMultiline;
        QList<Value> pointFeatures; QMap<int,TextParagraphOverride> pointParagraphs; int pointAlign=-1;
        if(multilinePoint) {
            if(encodedText.type!=Value::String || !utf16 || storyBytes.size()%2 || storyBytes.size()<6
                || storyBytes.size()>2+65536*2 || qFromBigEndian<quint16>(storyBytes.constData()+storyBytes.size()-2)!=13)
                unsupported("AI11 multiline story encoding or termination");
            for(int i=2;i<storyBytes.size();i+=2) {
                const QChar c(qFromBigEndian<quint16>(storyBytes.constData()+i));
                if((c.unicode()<32 && c!='\r' && c!=QChar(3)) || c==QChar(0x2028) || c==QChar(0x2029))
                    unsupported("AI11 ambiguous native line break");
                if(c.isHighSurrogate()) {
                    i+=2;
                    if(i>=storyBytes.size() || !QChar(qFromBigEndian<quint16>(storyBytes.constData()+i)).isLowSurrogate())
                        unsupported("AI11 multiline Unicode");
                } else if(c.isLowSurrogate()) unsupported("AI11 multiline Unicode");
            }
        }
        if(rawMultiline) {
            rawText=aiString(encodedText); text=rawText;
            if(text.endsWith('\r') || text.endsWith('\n')) text.chop(1);
            if(text.isEmpty()) return;
        }
        const auto integer=[&](const Value &value,int maximum,const char *what) {
            const double number=value.number();
            if(!value.isNumber() || !std::isfinite(number) || number<0 || number>maximum || number!=std::floor(number)) unsupported(what);
            return int(number);
        };
        const auto resolve=[&](const Value &sheet,bool paragraph) {
            if(!paragraph)return aiStyleFeatures(sheet);
            const auto defaults=aiKey(objects,paragraph?"3":"2");
            if(!defaults.dict) unsupported("AI11 multiline style defaults");
            auto merged=std::make_shared<DictData>(*defaults.dict);
            const auto table=aiKey(aiKey(resources,paragraph?"6":"5"),"0");
            QSet<int> visiting;
            std::function<void(const Value &,int,int)> inherit;
            inherit=[&](const Value &entry,int ownIndex,int depth) {
                ImportBudget::charge(ImportBudget::Operations,1);
                if(depth>64) unsupported("AI11 multiline style inheritance depth");
                if(entry.type==Value::Null) return; // no override: document defaults
                if(entry.isNumber()) {
                    const int index=integer(entry,table.arrLen-1,"AI11 multiline style reference");
                    const auto resource=aiKey(table.at(index),"0");
                    if(!table.arr || !resource.dict) unsupported("AI11 multiline style reference");
                    if(visiting.contains(index)) unsupported("AI11 multiline cyclic style inheritance");
                    visiting.insert(index); inherit(resource,index,depth+1); visiting.remove(index); return;
                }
                if(!entry.dict) unsupported("AI11 multiline style dictionary");
                const auto parent=aiKey(entry,paragraph?"6":"5");
                if(parent.type!=Value::Null) {
                    const int index=integer(parent,table.arrLen-1,"AI11 multiline parent style reference");
                    // Adobe's default resource zero may name itself as
                    // its base. All other self/cross cycles are malformed.
                    if(index!=ownIndex || index!=0) inherit(parent,-1,depth+1);
                }
                const auto features=aiKey(entry,paragraph?"5":"6");
                if(features.type!=Value::Null && !features.dict) unsupported("AI11 multiline style features");
                if(features.dict) for(const auto &entry:features.dict->map) merged->put(entry.first,entry.second);
            };
            // Adobe can omit a point story's paragraph runs when it uses
            // Normal Paragraph Style (resource zero). The document defaults
            // may then hold other values, so all eight mapped paragraph
            // fields are read apart from them.
            if(paragraph && sheet.type==Value::Null && table.type!=Value::Null) {
                if(table.type!=Value::Array || !table.arr) unsupported("AI11 default paragraph style table");
                if(table.arrLen>0) inherit(Value::integer(0),-1,0);
            } else inherit(sheet,-1,0);
            return Value::dictionary(std::move(merged));
        };
        const auto paragraphStyle=[&](const Value &features) {
            const auto feature=[&](const char *key,double legacyDefault) {
                const auto value=aiKey(features,key);
                // The single-line form may omit paragraph features. Use
                // their defaults without weakening the complete, typed
                // extended-story contract.
                return !multilinePoint && value.type==Value::Null ? Value::real(legacyDefault) : value;
            };
            const int align=integer(feature("0",0),2,"AI11 paragraph alignment");
            if(pointAlign<0) pointAlign=align;
            TextParagraphOverride result;
            result.align=align==1 ? QStringLiteral("right") : align==2 ? QStringLiteral("center") : QStringLiteral("left");
            const auto number=[&](const char *key,double legacyDefault=0) {
                const auto value=feature(key,legacyDefault);
                if(!value.isNumber() || !std::isfinite(value.number()) || std::abs(value.number())>100000)
                    unsupported("AI11 paragraph numeric style");
                return value.number();
            };
            result.indentFirst=number("1"); result.indentLeft=number("2"); result.indentRight=number("3");
            result.spaceBefore=number("4"); result.spaceAfter=number("5");
            // /6 is a separate, opaque configuration field. Top and
            // bottom alignment are in /8, not /6.
            if(integer(feature("6",1),1,"AI11 paragraph configuration")!=1)
                unsupported("AI11 paragraph configuration");
            const int nativeMode=integer(feature("8",0),1,"AI11 paragraph leading mode");
            result.leadingType=1-nativeMode;
            const double factor=number("7",1.2);
            if(factor<=0 || factor>100) unsupported("AI11 automatic leading percentage");
            result.autoLeadingPercent=factor*100;
            return result;
        };
        if(multilinePoint) {
            if(pos.type!=Value::Array || pos.arrLen!=2 || (matrix.type!=Value::Null && (matrix.type!=Value::Array || matrix.arrLen!=6)))
                unsupported("AI11 multiline frame transform");
            for(int i=0;i<pos.arrLen;++i)
                if(!pos.at(i).isNumber() || !std::isfinite(pos.at(i).number())) unsupported("AI11 multiline frame origin");
            for(int i=0;i<matrix.arrLen;++i)
                if(!matrix.at(i).isNumber() || !std::isfinite(matrix.at(i).number())) unsupported("AI11 multiline frame transform");
            const auto characterHolder=aiKey(model,"6"), characterRuns=aiKey(characterHolder,"0");
            if(!characterHolder.dict || !characterRuns.arr || characterRuns.arrLen==0) unsupported("AI11 multiline character runs");
            int covered=0;
            for(int i=0;i<characterRuns.arrLen;++i) {
                const auto run=characterRuns.at(i);
                const int count=integer(aiKey(run,"1"),int(rawText.size())-covered,"AI11 multiline character coverage");
                if(count==0 || !run.dict || !aiKey(run,"0").dict) unsupported("AI11 multiline character coverage");
                const int end=covered+count;
                if(end<rawText.size() && rawText[end].isLowSurrogate()) unsupported("AI11 multiline split Unicode run");
                const auto features=resolve(aiKey(aiKey(run,"0"),"0"),false);
                const auto fontTable=aiKey(aiKey(resources,"1"),"0");
                const int fontIndex=integer(aiKey(features,"0"),fontTable.arrLen-1,"AI11 multiline font reference");
                const auto fontFace=aiKey(aiKey(aiKey(fontTable.at(fontIndex),"0"),"0"),"0");
                if(fontTable.type!=Value::Array || !fontTable.arr || fontFace.type!=Value::String || aiString(fontFace).isEmpty())
                    unsupported("AI11 multiline font reference");
                for(const char *key:{"1","5","6","7","8","9","10","11","12","13","14","15","16"}) {
                    const auto value=aiKey(features,key);
                    if(!value.isNumber() || !std::isfinite(value.number())) unsupported("AI11 multiline numeric text style");
                }
                if(aiKey(features,"6").number()<=0 || aiKey(features,"6").number()>100
                    || aiKey(features,"7").number()<=0 || aiKey(features,"7").number()>100)
                    unsupported("AI11 invalid character scaling");
                if(!std::isfinite(aiKey(features,"1").number()*aiKey(features,"8").number()/1000.))
                    unsupported("AI11 multiline tracking");
                const auto automatic=aiKey(features,"4"), leading=aiKey(features,"5");
                if(automatic.type!=Value::Bool || !leading.isNumber() || !std::isfinite(leading.number())
                    || leading.number()<0 || (!automatic.i && leading.number()<=0) || leading.number()>100000)
                    unsupported("AI11 invalid character leading");
                pointFeatures << features;
                covered=end;
            }
            if(covered!=rawText.size()) unsupported("AI11 multiline character coverage");
            int paragraphStart=0;
            const auto retainParagraph=[&](int from,int to,const Value &features) {
                const auto style=paragraphStyle(features);
                for(int at=from;at<to;++at) {
                    ImportBudget::charge(ImportBudget::Operations,1);
                    const auto found=pointParagraphs.constFind(paragraphStart);
                    // Native paragraph style runs also split at ETX. Adobe
                    // applies one paragraph style across those visual segments;
                    // do not silently flatten contradictory native overrides.
                    if(found!=pointParagraphs.cend() && !(found.value()==style))
                        unsupported("AI11 conflicting soft paragraph styles");
                    if(found==pointParagraphs.cend()) pointParagraphs.insert(paragraphStart,style);
                    if(rawText[at]=='\r') paragraphStart=at+1;
                }
            };
            const auto paragraphHolder=aiKey(model,"5"), paragraphRuns=aiKey(paragraphHolder,"0");
            if(!model.dict || !model.dict->get("5")) retainParagraph(0,int(rawText.size()),resolve(Value(),true));
            else {
                if(!paragraphHolder.dict || !paragraphRuns.arr || paragraphRuns.arrLen==0) unsupported("AI11 multiline paragraph runs");
                covered=0;
                for(int i=0;i<paragraphRuns.arrLen;++i) {
                    const auto run=paragraphRuns.at(i);
                    const int count=integer(aiKey(run,"1"),int(rawText.size())-covered,"AI11 multiline paragraph coverage");
                    if(count==0 || !run.dict || !aiKey(run,"0").dict) unsupported("AI11 multiline paragraph coverage");
                    const int end=covered+count;
                    const auto separator=[](QChar c) { return c=='\r' || c==QChar(3); };
                    if((covered>0 && !separator(rawText[covered-1])) || !separator(rawText[end-1]))
                        unsupported("AI11 multiline paragraph boundary");
                    retainParagraph(covered,end,resolve(aiKey(aiKey(run,"0"),"0"),true)); covered=end;
                }
                if(covered!=rawText.size()) unsupported("AI11 multiline paragraph coverage");
            }
        }
        if(kind==0 && !multilinePoint) {
            const auto holder=aiKey(model,"5"), paragraphRuns=aiKey(holder,"0");
            if(model.dict && model.dict->get("5")) {
                if(!holder.dict || !paragraphRuns.arr || paragraphRuns.arrLen==0) unsupported("AI11 point paragraph styles");
                for(int i=0;i<paragraphRuns.arrLen;++i) {
                    const auto style=paragraphStyle(resolve(aiKey(aiKey(paragraphRuns.at(i),"0"),"0"),true));
                    if(i>0 && !(pointParagraphs.value(0)==style)) unsupported("AI11 conflicting point paragraph styles");
                    pointParagraphs.insert(0,style);
                }
            } else pointParagraphs.insert(0,paragraphStyle(resolve(Value(),true)));
        }
        // Point-frame matrices operate on the canvas-space frame origin.
        // Rotation about a large Illustrator canvas origin would otherwise
        // send the text off the page.
        // Adobe omits the identity matrix for untransformed point text.
        // An explicitly malformed matrix must still reject the native route.
        const QTransform frameMatrix=matrix.type==Value::Null ? QTransform() :
            QTransform(matrix.at(0).number(),matrix.at(1).number(),matrix.at(2).number(),matrix.at(3).number(),matrix.at(4).number(),matrix.at(5).number());
        const QPointF origin=frameMatrix.map(QPointF(pos.at(0).number(),pos.at(1).number()));
        if(multilinePoint && (!std::isfinite(frameMatrix.determinant()) || std::abs(frameMatrix.determinant())<1e-8
            || !std::isfinite(origin.x()) || !std::isfinite(origin.y()))) unsupported("AI11 multiline frame transform");
        const QTransform transform(frameMatrix.m11(), -frameMatrix.m12(), -frameMatrix.m21(), frameMatrix.m22(),
            origin.x()-m_aiRulerOrigin.x(), m_aiRulerOrigin.y()-origin.y());
        const Value fonts = aiKey(aiKey(resources, "1"), "0");
        const Value runs = aiKey(aiKey(model, "6"), "0");
        if(kind!=0) {
            // A nonpoint terminal style belongs to exactly one virtual final
            // marker. Do not infer it from clamped or incomplete run coverage.
            if(encodedText.type!=Value::String || (utf16 && storyBytes.size()%2)
                || !rawText.isValidUtf16() || rawText.size()!=text.size()+1
                || (rawText.back()!='\r' && rawText.back()!='\n') || runs.type!=Value::Array || !runs.arr)
                unsupported("AI11 area or path story termination");
            int covered=0;
            for(int i=0;i<runs.arrLen;++i) {
                const int count=integer(aiKey(runs.at(i),"1"),int(rawText.size())-covered,"AI11 area or path character run length");
                if(count<=0) unsupported("AI11 area or path character run length");
                covered+=count;
                if(covered<rawText.size() && rawText[covered].isLowSurrogate())
                    unsupported("AI11 split area or path Unicode character");
            }
            if(covered!=rawText.size()) unsupported("AI11 area or path character run coverage");
        }
        QList<SvgBuilder::TextPiece> pieces; QList<QVariantMap> pointCharacterProps, nonpointCharacterProps; int start = 0;
        EmbeddedFont::Map storyFonts;
        bool nonpointFeatureOverrides=false;
        double scaleX=1, scaleY=1, leading=0, opacity=1;
        int capsMode=-1;
        QString fillSource, fillPrint, storyStroke; bool sameSource=true, printColour=false, overprint=false, processRuns=true;
        for (int i=0; i<runs.arrLen; ++i) {
            const Value run = runs.at(i), sheet = aiKey(aiKey(run,"0"),"0");
            // Only multiline point stories populate pointFeatures. All other
            // frames resolve the same complete native character inheritance.
            const Value features=multilinePoint ? pointFeatures[i] : resolve(sheet,false);
            auto attr = [&](const char *key) { return aiKey(features,key); };
            const Value face = aiKey(aiKey(aiKey(fonts.at(int(attr("0").number())),"0"),"0"),"0");
            const double size = attr("1").number();
            const auto caps=attr("12");
            const int mode=caps.type==Value::Null ? 0 : integer(caps,2,"AI11 capitalization");
            if (mode==1 || (capsMode>=0 && capsMode!=mode)) unsupported("AI11 mixed or small capitalization");
            capsMode=mode;
            if (size <= 0 || size > 100000 || attr("10").number() != 0 ||
                attr("13").number()!=0 || attr("14").number()!=0 || attr("11").number()==2)
                unsupported("AI11 text style");
            const double horizontal=attr("6").type==Value::Null ? 1 : attr("6").number(), vertical=attr("7").type==Value::Null ? 1 : attr("7").number();
            if ((attr("6").type!=Value::Null && !attr("6").isNumber()) || (attr("7").type!=Value::Null && !attr("7").isNumber())
                || !std::isfinite(horizontal) || !std::isfinite(vertical)
                || horizontal<=0 || horizontal>100 || vertical<=0 || vertical>100 ||
                (kind!=0 && i>0 && (horizontal!=scaleX || vertical!=scaleY))) unsupported("AI11 unsupported text scaling");
            scaleX=horizontal; scaleY=vertical;
            if(kind==0) {
                const auto automatic=attr("4"), stored=attr("5");
                const bool autoLeading=automatic.type==Value::Null || bool(automatic.i);
                const double manual=stored.type==Value::Null ? 0 : stored.number();
                if((automatic.type!=Value::Null && automatic.type!=Value::Bool)
                    || (stored.type!=Value::Null && !stored.isNumber()) || !std::isfinite(manual)
                    || manual<0 || manual>100000 || (!autoLeading && manual<=0)) unsupported("AI11 character leading");
                pointCharacterProps.append(QVariantMap{{QStringLiteral("autoLeading"),autoLeading},{QStringLiteral("leading"),manual}});
                // Preserve the separate Boolean OpenType fields.
                // Default-valued flags need no override over the empty
                // story feature map; every run and the terminal starts there.
                QVariantMap openType;
                for(const auto &flag:AiText::openTypeFlags) {
                    const Value value=attr(flag.field);
                    if(value.type==Value::Null)continue;
                    if(value.type!=Value::Bool)unsupported("AI11 OpenType character feature");
                    const int enabled=int(bool(value.i));
                    if(enabled==flag.defaultValue && QByteArray(flag.field)!="20" && QByteArray(flag.field)!="27")continue;
                    openType.insert(QLatin1String(flag.tag),enabled);
                    if(*flag.pairedTag)openType.insert(QLatin1String(flag.pairedTag),enabled);
                }
                if(!openType.isEmpty())pointCharacterProps.last().insert(QStringLiteral("features"),openType);
                if(horizontal!=1 || vertical!=1) {
                    pointCharacterProps.last().insert(QStringLiteral("characterScaleX"),horizontal*100);
                    pointCharacterProps.last().insert(QStringLiteral("characterScaleY"),vertical*100);
                }
                if(i==0) leading=manual;
            } else if (attr("4").type!=Value::Null && !attr("4").i) leading=attr("5").number();
            const FontInfo font = builtinFont(aiString(face).toUtf8(), size);
            if(m_aiFontProvider) {
                const auto identity=aiString(face).toUtf8();const auto bytes=m_aiFontProvider(identity);
                if(!bytes.isEmpty()) {
                    auto cached=m_aiFontResources.value(identity);EmbeddedFont::Ptr embedded;
                    if(cached.second) {
                        if(cached.first!=bytes)unsupported("AI11 conflicting embedded font resource");
                        embedded=cached.second;
                    } else {
                        QByteArray selected=bytes;
                        QFont local(font.family);local.setWeight(QFont::Weight(font.weight));local.setItalic(font.italic);
                        const auto raw=QRawFont::fromFont(local);
                        if(PrintPdf::fontPostScriptName(raw)==identity) {
                            const auto complete=PdfFontProgram::installedSource(raw);
                            if(!complete.isEmpty() && PdfFontProgram(bytes).compatibleFullFont(complete))selected=complete;
                        }
                        selected=aiRecoverFontLayout(identity,selected);
                        QString error;embedded=EmbeddedFont::load(selected,&error);
                        if(!embedded)throw std::runtime_error(error.toStdString());
                        m_aiFontResources.insert(identity,{bytes,embedded});
                    }
                    const QString key=EmbeddedFont::key(font.family,attr("2").i?std::max(700,font.weight):font.weight,font.italic || attr("3").i);
                    if(storyFonts.contains(key) && storyFonts.value(key)!=embedded)unsupported("AI11 ambiguous embedded font style");
                    storyFonts.insert(key,embedded);m_aiEmbeddedFonts.insert(key,embedded);
                }
            }
            const auto readTextPaint=[&](const char *field,const char *overprintField,bool &processSample) {
                const Value paint=attr(field), colourData=aiKey(paint,"0"), colour=aiKey(colourData,"1");
                const QString paintName=aiString(aiKey(paint,"5")); Paint retainedPaint;
                if (!paintName.isEmpty() && !aiNamedPaint(paintName,&retainedPaint)) unsupported("AI11 named text paint");
                const int colourType=aiKey(colourData,"0").type==Value::Null ? (colour.arrLen==5 ? 2 : colour.arrLen==2 ? 0 : 1) : int(aiKey(colourData,"0").number());
                QColor fill=Qt::black; QString source; processSample=false;
                if (!paintName.isEmpty()) {
                    fill=retainedPaint.inkColor(); source=retainedPaint.pdfSource; printColour=true;
                    // Simple named styles use the document's RGB or CMYK reader.
                    // Their components stay with each span in the retained profile.
                    const auto saved=QJsonDocument::fromJson(QByteArray::fromBase64(source.toLatin1())).object();
                    const QString space=saved.value("space").toString();
                    processSample=space==m_aiRgbSpace || space==m_aiCmykSpace;
                } else if (colourType==0 && colour.arrLen==2) {
                    const double gray=colour.at(1).number(); fill=aiRgb(gray,gray,gray); source=aiRgbSource(gray,gray,gray);
                    processSample=true;
                } else if (colourType==1 && colour.arrLen==4) {
                    const double r=colour.at(1).number(), g=colour.at(2).number(), b=colour.at(3).number();
                    fill=aiRgb(r,g,b); source=aiRgbSource(r,g,b); printColour|=!m_aiRgbProfile.isEmpty();
                    processSample=true;
                } else if (colourType==2 && colour.arrLen==5) {
                    const double c=colour.at(1).number(), m=colour.at(2).number(), y=colour.at(3).number(), k=colour.at(4).number();
                    fill=aiCmyk(c,m,y,k); source=aiCmykSource(c,m,y,k); printColour=true;
                    processSample=true;
                } else if (colour.type!=Value::Null) unsupported("AI11 text colour");
                if (paintName.isEmpty()) retainedPaint=Paint::solid(QColor(SvgBuilder::colorName(fill)));
                retainedPaint.pdfSource=source; retainedPaint.overprint|=bool(attr(overprintField).i);
                return retainedPaint;
            };
            bool processSample=false;
            const Paint retainedPaint=readTextPaint("53","59",processSample);
            const QColor fill=retainedPaint.inkColor(); const QString source=retainedPaint.pdfSource;
            processRuns&=retainedPaint.global.isEmpty() && !retainedPaint.overprint
                && (processSample || source.isEmpty() || PdfBlend::sourceRgb(retainedPaint,nullptr,out().defs()));
            const QString runPrint=retainedPaint.printData();
            const Value blend=attr("55"), alpha=aiKey(blend,"1"); const double runOpacity=alpha.type==Value::Null ? 1 : alpha.number();
            if (aiKey(blend,"0").number()!=0 || aiKey(blend,"3").number()!=0 || runOpacity<0 || runOpacity>1 ||
                (i>0 && (runOpacity!=opacity || retainedPaint.overprint!=overprint))) unsupported("AI11 mixed text transparency");
            opacity=runOpacity; overprint=retainedPaint.overprint;
            if (i==0) { fillSource=source; fillPrint=runPrint; }
            else { sameSource&=fillSource==source; if (runPrint!=fillPrint) unsupported("AI11 mixed text print colours"); }
            const bool visible=(attr("56").type==Value::Null || attr("56").i) && (attr("77").type==Value::Null || attr("77").i);
            // A uniform native character stroke is an editable object stroke.
            // Do not flatten differing run strokes into a single appearance.
            for(const char *key:{"56","57","58","60","77","78"})
                if(attr(key).type!=Value::Null && attr(key).type!=Value::Bool) unsupported("AI11 text paint flag");
            const bool stroked=attr("57").i && (attr("78").type==Value::Null || attr("78").i);
            QString strokeAttributes;
            if(stroked) {
                const auto number=[&](const char *key,double fallback) {
                    const auto value=attr(key);
                    if(value.type==Value::Null)return fallback;
                    if(!value.isNumber() || !std::isfinite(value.number()))unsupported("AI11 text stroke number");
                    return value.number();
                };
                const double width=number("63",1),miter=number("64",4);
                if(width<=0 || width>100000 || miter<1 || miter>100000
                    || number("61",0)!=0 || number("62",0)!=0 || number("65",0)!=0)
                    unsupported("AI11 text stroke geometry");
                for(const char *key:{"66","67"})
                    if(attr(key).type!=Value::Null && (attr(key).type!=Value::Array || attr(key).arrLen))
                        unsupported("AI11 text stroke dash");
                if(visible && attr("58").type!=Value::Null && !attr("58").i)
                    unsupported("AI11 text stroke paint order");
                if(kind!=0 && (horizontal!=1 || vertical!=1))unsupported("AI11 scaled nonpoint text stroke");
                bool strokeProcess=false;const Paint stroke=readTextPaint("54","60",strokeProcess);
                strokeAttributes=QStringLiteral(" stroke=\"%1\" stroke-width=\"%2\" stroke-miterlimit=\"%3\"")
                    .arg(SvgBuilder::colorName(stroke.inkColor()),QString::number(width,'g',17),QString::number(miter,'g',17));
                if(!stroke.pdfSource.isEmpty())strokeAttributes+=QStringLiteral(" omavector:stroke-source=\"%1\"").arg(stroke.pdfSource);
                if(!stroke.printData().isEmpty())strokeAttributes+=QStringLiteral(" omavector:stroke-print=\"%1\"").arg(stroke.printData());
            }
            if(i==0)storyStroke=strokeAttributes;
            else if(storyStroke!=strokeAttributes)unsupported("AI11 mixed text strokes");
            if (!visible && runs.arrLen>1) unsupported("AI11 mixed text fill visibility");
            pieces.append({start, size, {font.family,font.weight,font.italic}, visible ? SvgBuilder::colorName(fill) : QStringLiteral("none"), size*attr("8").number()/1000.});
            auto &piece=pieces.last();
            piece.pdfSource=source;
            if(kind!=0) {
                QVariantMap sparse;
                for(const auto &flag:AiText::openTypeFlags) {
                    const Value value=attr(flag.field);
                    if(value.type!=Value::Null && value.type!=Value::Bool)
                        unsupported("AI11 OpenType character feature");
                    const int enabled=value.type==Value::Null ? flag.defaultValue : int(bool(value.i));
                    piece.features.insert(QLatin1String(flag.tag),enabled);
                    if(*flag.pairedTag)piece.features.insert(QLatin1String(flag.pairedTag),enabled);
                    if(enabled==flag.defaultValue)continue;
                    sparse.insert(QLatin1String(flag.tag),enabled);
                    if(*flag.pairedTag)sparse.insert(QLatin1String(flag.pairedTag),enabled);
                }
                nonpointFeatureOverrides|=!sparse.isEmpty();
                nonpointCharacterProps.append(sparse.isEmpty()?QVariantMap():QVariantMap{{QStringLiteral("features"),sparse}});
            }
            // Point character scale leaves rise in document units. The
            // area/path route uses the completed-layout transform.
            piece.baselineShift=kind==0 ? attr("9").number() : attr("9").number()/vertical;
            if (attr("2").i) piece.font.weight=std::max(700,piece.font.weight);
            if (attr("3").i) piece.font.italic=true;
            if (attr("16").number()==1) piece.decoration=QStringLiteral("underline");
            if (attr("15").number()==1) piece.decoration+=(piece.decoration.isEmpty()?QString():QStringLiteral(" "))+QStringLiteral("line-through");
            start += int(aiKey(run,"1").number());
        }
        if (pieces.isEmpty()) unsupported("AI11 text style runs");
        for(int i=0;i<pieces.size();++i) {
            const auto &piece=pieces[i];const auto font=storyFonts.value(EmbeddedFont::key(piece.font.family,piece.font.weight,piece.font.italic));
            if(!font)continue;
            const int end=i+1<pieces.size()?std::min(pieces[i+1].start,int(text.size())):int(text.size());
            QString used=text.mid(piece.start,std::max(0,end-piece.start));if(capsMode==2)used=used.toUpper();
            used.remove(QRegularExpression(QStringLiteral("[\\p{Cc}\\p{Cf}\\p{Zl}\\p{Zp}]")));
            QFont selected(font->family());selected.setPixelSize(1000);const auto raw=QRawFont::fromFont(selected);
            if(!raw.isValid())unsupported("AI11 embedded font layout");
            for(quint32 glyph:raw.glyphIndexesForString(used))if(!glyph)unsupported("AI11 incomplete embedded font character map");
        }
        if (!sameSource && printColour && !processRuns) unsupported("AI11 mixed text ink colours");
        QString attributes=aiObjectAttributes()+storyStroke;
        if(!storyFonts.isEmpty())attributes+=QStringLiteral(" omavector:embedded-fonts=\"%1\"").arg(EmbeddedFont::encode(storyFonts));
        if (capsMode==2) attributes+=QStringLiteral(" text-transform=\"uppercase\"");
        if (!fillSource.isEmpty()) attributes+=QStringLiteral(" omavector:fill-source=\"%1\"").arg(fillSource);
        // Identical source samples inherit from the base paint. Other process
        // samples accompany their own span, including sub-byte differences.
        for(auto &piece:pieces) if(piece.pdfSource==fillSource) piece.pdfSource.clear();
        if (!fillPrint.isEmpty()) attributes+=QStringLiteral(" omavector:fill-print=\"%1\"").arg(fillPrint);
        if (opacity!=1) attributes+=QStringLiteral(" %1=\"%2\"").arg(storyStroke.isEmpty()?QStringLiteral("fill-opacity"):QStringLiteral("opacity"),SvgBuilder::number(opacity));
        if (leading>0) attributes+=QStringLiteral(" line-height=\"%1px\"").arg(multilinePoint ? QString::number(leading,'g',17) : SvgBuilder::number(leading));
        if (kind!=0 && (scaleX!=1 || scaleY!=1)) attributes+=QStringLiteral(" omavector:scale=\"%1 %2\"").arg(SvgBuilder::number(scaleX*100),SvgBuilder::number(scaleY*100));
        const Value para=aiKey(objects,"3"), paragraphRuns=aiKey(aiKey(model,"5"),"0");
        if (kind != 0 && !m_aiParagraphStyles.isEmpty()) {
            for (int i = 0; i < paragraphRuns.arrLen; ++i) {
                const auto sheet = aiKey(aiKey(paragraphRuns.at(i), "0"), "0");
                const auto reference = sheet.isNumber() ? sheet : aiKey(sheet, "6");
                if (reference.type != Value::Null && integer(reference, int(m_aiParagraphStyles.resources.size()) - 1, "AI11 nonpoint paragraph reference") != 0)
                    unsupported("AI11 named paragraph styles on area or path text");
            }
        }
        const Value override=aiKey(aiKey(paragraphRuns.at(0),"0"),"0");
        const Value alignment=aiKey(aiKey(override,"5"),"0");
        const int align=kind==0 ? pointAlign : int((alignment.type!=Value::Null ? alignment : aiKey(para,"0")).number());
        // Each paragraph may override the document default. A single uniform
        // frame cannot silently stand in for differing paragraph layouts.
        for (int i=1; kind!=0 && i<paragraphRuns.arrLen; ++i) {
            const Value other=aiKey(aiKey(aiKey(aiKey(paragraphRuns.at(i),"0"),"0"),"5"),"0");
            if (int((other.type!=Value::Null ? other : aiKey(para,"0")).number())!=align) unsupported("AI11 mixed paragraph alignment");
        }
        if (align<0 || align>6) unsupported("AI11 paragraph alignment");
        TextData nonpointSemantic; bool retainNonpointStory=false;
        if (capsMode==2) nonpointSemantic.transformCase=QStringLiteral("uppercase");
        if(kind!=0) {
            nonpointSemantic.kind=kind==1 ? TextData::Area : TextData::OnPath;
            nonpointSemantic.lineHeight=leading;
            for(int i=0;i<pieces.size();++i) {
                const auto &piece=pieces[i]; auto &props=nonpointCharacterProps[i];
                props.insert(QStringLiteral("family"),piece.font.family);
                props.insert(QStringLiteral("size"),piece.size);
                props.insert(QStringLiteral("weight"),piece.font.weight);
                props.insert(QStringLiteral("italic"),piece.font.italic);
                props.insert(QStringLiteral("tracking"),piece.letterSpacing);
                // The retained nonpoint route has no root rise. Every tspan
                // and semantic run carries the same absolute local rise.
                props.insert(QStringLiteral("baselineShift"),piece.baselineShift);
                props.insert(QStringLiteral("decoration"),piece.decoration);
                props.insert(QStringLiteral("fill"),piece.paint);
                props.insert(QStringLiteral("fillSource"),piece.pdfSource.isEmpty()?fillSource:piece.pdfSource);
                const int from=std::min(piece.start,int(text.size()));
                const int to=i+1<pieces.size()?std::min(pieces[i+1].start,int(text.size())):int(text.size());
                if(to>from)nonpointSemantic.runs.append({from,to-from,props});
                if(i+1==pieces.size())nonpointSemantic.terminalProps=props;
            }
            const bool distinctTerminal=nonpointSemantic.terminalProps
                && *nonpointSemantic.terminalProps!=nonpointSemantic.propsAt(int(text.size())-1);
            retainNonpointStory=nonpointFeatureOverrides || distinctTerminal;
            // Preserve the plain model/spelling for ordinary default
            // stories. Feature-bearing stories need full public CSS values
            // but sparse semantic values over an empty story feature map.
            if(!retainNonpointStory)for(auto &piece:pieces)piece.features.clear();
        }
        const auto retainNonpoint=[&] {
            if(!retainNonpointStory)return;
            nonpointSemantic.text=text;
            attributes+=QStringLiteral(" omavector:story=\"%1\"").arg(SvgIo::textStoryData(nonpointSemantic));
        };
        if (kind==0) {
            if(multilinePoint) { text.replace('\r','\n'); text.replace(QChar(3),QChar(0x2028)); }
            else if (text.contains('\r') || text.contains('\n') || text.contains(QChar(3))) unsupported("AI11 multiline text");
            if (align==1 || align==2) attributes+=QStringLiteral(" text-anchor=\"%1\"").arg(align==1 ? "end" : "middle");
            TextData semantic; semantic.text=text; semantic.lineHeight=leading;
            if (capsMode==2) semantic.transformCase=QStringLiteral("uppercase");
            semantic.autoLeading=pointCharacterProps.first().value(QStringLiteral("autoLeading")).toBool();
            semantic.paragraphStyles=pointParagraphs;
            if (!m_aiParagraphStyles.isEmpty()) {
                if (!rawText.isValidUtf16() || rawText.size() != text.size() + 1 || !rawText.endsWith('\r')) unsupported("AI11 paragraph association story termination");
                const auto holder = aiKey(model, "5"), nativeRuns = aiKey(holder, "0");
                const auto retain = [&](int from, int count, const ParagraphStyles::Binding &binding) {
                    for (int at = from; at < from + count; ++at)
                        if (at == 0 || rawText[at - 1] == '\r' || rawText[at - 1] == QChar(3)) semantic.paragraphStyleBindings.insert(at, binding);
                };
                if (holder.type == Value::Null) retain(0, int(rawText.size()), aiParagraphBinding(Value()));
                else {
                    if (!holder.dict || !nativeRuns.arr || nativeRuns.arrLen == 0) unsupported("AI11 paragraph association runs");
                    int covered = 0;
                    for (int i = 0; i < nativeRuns.arrLen; ++i) {
                        const auto run = nativeRuns.at(i);
                        const auto sheet = aiKey(aiKey(run, "0"), "0");
                        if (!run.dict || !aiKey(run, "0").dict || sheet.type == Value::Null) unsupported("AI11 paragraph association sheet");
                        const int count = integer(aiKey(run, "1"), int(rawText.size()) - covered, "AI11 paragraph association coverage");
                        if (count <= 0 || (covered && rawText[covered - 1] != '\r' && rawText[covered - 1] != QChar(3))
                            || (rawText[covered + count - 1] != '\r' && rawText[covered + count - 1] != QChar(3))) unsupported("AI11 paragraph association boundary");
                        retain(covered, count, aiParagraphBinding(sheet)); covered += count;
                    }
                    if (covered != rawText.size()) unsupported("AI11 paragraph association coverage");
                }
                QString problem;
                if (!ParagraphStyles::bind(semantic, m_aiParagraphStyles, &problem)) unsupported("AI11 invalid paragraph associations");
            }
            // TextPiece's base rise is a presentation attribute for one piece,
            // but otherwise belongs to its first tspan. Use a consistent base
            // so retained per-run rise is additive exactly once after reload.
            const double baseRise=pieces.first().baselineShift;
            if(pieces.size()>1 && baseRise!=0)
                attributes+=QStringLiteral(" baseline-shift=\"%1\"").arg(QString::number(baseRise,'g',17));
            for(int i=0;i<pieces.size();++i) {
                const auto &piece=pieces[i]; auto props=pointCharacterProps[i];
                props.insert(QStringLiteral("family"),piece.font.family);
                props.insert(QStringLiteral("size"),piece.size);
                props.insert(QStringLiteral("weight"),piece.font.weight);
                props.insert(QStringLiteral("italic"),piece.font.italic);
                props.insert(QStringLiteral("tracking"),piece.letterSpacing);
                props.insert(QStringLiteral("baselineShift"),piece.baselineShift-baseRise);
                props.insert(QStringLiteral("decoration"),piece.decoration);
                props.insert(QStringLiteral("fill"),piece.paint);
                props.insert(QStringLiteral("fillSource"),piece.pdfSource.isEmpty()?fillSource:piece.pdfSource);
                const int from=std::clamp(piece.start,0,int(text.size()));
                const int to=i+1<pieces.size()?std::clamp(pieces[i+1].start,from,int(text.size())):int(text.size());
                if(to>from) semantic.runs.append({from,to-from,props});
                if(i+1==pieces.size()) semantic.terminalProps=props;
            }
            // Preserve fractional font metrics for the admitted point-text
            // subset even when every native character scale is exactly one.
            TextData precise = semantic;
            precise.pointLayoutVersion = 1;
            if (TextLayout::characterScaleProblem(precise).isEmpty()) semantic.pointLayoutVersion = 1;
            const QString scaleProblem=TextLayout::characterScaleProblem(semantic);
            if(!scaleProblem.isEmpty()) unsupported((QStringLiteral("AI11 ")+scaleProblem).toUtf8().constData());
            attributes+=QStringLiteral(" omavector:story=\"%1\"").arg(SvgIo::textStoryData(semantic));
            out().text(text,transform,pieces,1,attributes);
        } else {
            const Value points=aiKey(aiKey(frame,"1"),"0");
            if (points.arrLen<8 || points.arrLen%8) unsupported("AI11 text path");
            QPointF frameShift;
            if (matrix.type!=Value::Null) {
                if (!matrix.arr || matrix.arrLen!=6) unsupported("AI11 text path matrix");
                for (int i=0;i<6;++i) if (!matrix.at(i).isNumber() || !std::isfinite(matrix.at(i).number())) unsupported("AI11 text path matrix");
                if (matrix.at(0).number()!=1 || matrix.at(1).number()!=0 || matrix.at(2).number()!=0 || matrix.at(3).number()!=1)
                    unsupported("AI11 transformed nonpoint text");
                frameShift=QPointF(matrix.at(4).number(),matrix.at(5).number());
            }
            QList<QPointF> precise;
            if(!hostPath.isEmpty()) {
                // ATE quantizes canvas coordinates to floats. The host path
                // retains the author's doubles. Use it only when its segment
                // structure and coordinates agree with the layout record.
                Scanner scanner(hostPath);QList<double> operands;QPointF current,first;bool moved=false,ended=false;
                const auto append=[&](const QPointF &a,const QPointF &b,const QPointF &end) {
                    if(!moved || ended || precise.size()+4>points.arrLen/2)unsupported("AI11 host text path");
                    precise<<current<<a<<b<<end;current=end;
                };
                while(!scanner.atEnd()) {
                    const Value token=scanner.next();
                    if(token.type==Value::Null && scanner.atEnd())break;
                    if(token.isNumber()) {
                        if(!std::isfinite(token.number()) || operands.size()>=6)unsupported("AI11 host text coordinates");
                        operands<<token.number();continue;
                    }
                    const auto command=token.name;
                    const auto p=[&](int i) {return QPointF(operands[i],operands[i+1]);};
                    if(command=="m" && operands.size()==2 && !moved) {current=first=p(0);moved=true;}
                    else if((command=="l" || command=="L") && operands.size()==2)append(current,p(0),p(0));
                    else if((command=="c" || command=="C") && operands.size()==6)append(p(0),p(2),p(4));
                    else if((command=="v" || command=="V") && operands.size()==4)append(current,p(0),p(2));
                    else if((command=="y" || command=="Y") && operands.size()==4)append(p(0),p(2),p(2));
                    else if((command=="n" || command=="N") && operands.isEmpty() && moved && !ended) {
                        if(command=="n" && current!=first)append(current,first,first);
                        ended=true;
                    // Confining paths are never painted: width and the
                    // Illustrator paint flag cannot affect their geometry.
                    // Keep these local to this parser, and still require a
                    // nonpainting terminator plus agreement with the ATE path.
                    } else if(command=="w" && operands.size()==1 && operands[0]>=0) {
                    } else if(command=="Ap" && operands.size()==1 && (operands[0]==0 || operands[0]==1)) {
                    } else if(!(((command=="X=" || command=="X+") && operands.isEmpty()) ||
                                ((command=="As" || command=="D") && operands.size()==1)))unsupported("AI11 host text operator");
                    operands.clear();
                }
                if(!ended || !operands.isEmpty() || precise.size()!=points.arrLen/2)unsupported("AI11 host text segments");
                for(int i=0;i<points.arrLen;++i) {
                    const double origin=i%2 ? m_aiRulerOrigin.y() : m_aiRulerOrigin.x();
                    const double coordinate=i%2 ? -precise[i/2].y() : precise[i/2].x();
                    const double stored=points.at(i).number()+(i%2 ? frameShift.y() : frameShift.x());
                    const double tolerance=1e-5+2*double(std::numeric_limits<float>::epsilon())*std::max({1.,std::abs(origin),std::abs(stored)});
                    if(std::abs(coordinate+origin-stored)>tolerance)unsupported("AI11 inconsistent host text path");
                }
            }
            auto point=[&](int i) { return precise.isEmpty() ? QPointF(points.at(i).number()+frameShift.x()-m_aiRulerOrigin.x(), m_aiRulerOrigin.y()-points.at(i+1).number()-frameShift.y()) : precise[i/2]; };
            QPainterPath path; path.moveTo(point(0));
            for (int i=0; i<points.arrLen; i+=8) path.cubicTo(point(i+2),point(i+4),point(i+6));
            if (kind==1) {
                if (aiKey(frameData,"3").number()>1 || aiKey(frameData,"4").number()>1) unsupported("AI11 area text layout");
                QPainterPath rectangle; rectangle.addRect(path.boundingRect());
                if (!path.subtracted(rectangle).isEmpty() || !rectangle.subtracted(path).isEmpty()) unsupported("AI11 shaped text frame");
                const QString alignName=align==1 ? "right" : align==2 ? "center" : align>=3 ? "justify" : "left";
                const auto &piece=pieces.front();
                const Value firstBaseline=aiKey(frameData,"10"), mode=aiKey(firstBaseline,"0");
                const int baselineMode=mode.type==Value::Null ? 1 : int(mode.number());
                const double baselineMin=aiKey(firstBaseline,"1").number();
                if (baselineMode<0 || baselineMode>5 || baselineMin<0) unsupported("AI11 first baseline");
                attributes+=QStringLiteral(" omavector:first-baseline=\"%1 %2\"").arg(baselineMode).arg(baselineMin);
                if (!retainNonpointStory && pieces.size()==1 && piece.baselineShift!=0) attributes+=QStringLiteral(" baseline-shift=\"%1\"").arg(SvgBuilder::number(piece.baselineShift));
                if (!retainNonpointStory && pieces.size()==1 && !piece.decoration.isEmpty()) attributes+=QStringLiteral(" text-decoration=\"%1\"").arg(piece.decoration);
                text.replace('\r','\n'); text.replace(QChar(3),'\n');
                retainNonpoint();
                out().areaText(text,path.boundingRect(),pieces,alignName,1,attributes);
            } else {
                const Value range=aiKey(frameData,"6"), settings=aiKey(frameData,"11");
                if (aiKey(settings,"1").number()!=0 || aiKey(settings,"2").type!=Value::Null)
                    unsupported("AI11 path text effect or alignment");
                if (!pieces.isEmpty() && pieces.front().size>0 && std::isfinite(pieces.front().size)) {
                    TextData face; face.family=pieces.front().font.family; face.weight=pieces.front().font.weight;
                    face.embeddedFonts=storyFonts;
                    face.italic=pieces.front().font.italic; face.size=1024;
                    const QRawFont raw=QRawFont::fromFont(face.font());
                    // Some faces report no cap height; their H's height is the cap height.
                    qreal cap=raw.isValid() ? raw.capHeight() : 0;
                    if (raw.isValid() && cap<=0) {
                        const auto glyphs=raw.glyphIndexesForString(QStringLiteral("H"));
                        if (!glyphs.isEmpty()) cap=raw.pathForGlyph(glyphs.first()).boundingRect().height();
                    }
                    const qreal raise=AiText::pathSpacingCapHeight*cap/1024*pieces.front().size;
                    if (raise>0 && std::isfinite(raise))
                        attributes+=QStringLiteral(" omavector:path-spacing=\"%1\"").arg(SvgBuilder::number(raise));
                }
                // Illustrator stores the endpoint as segment index + cubic t,
                // rather than a percentage of the complete baseline length.
                // Keep the trimmed cubic editable, including both handles.
                const int count=points.arrLen/8;
                const double first=range.arrLen ? range.at(0).number() : 0;
                const double last=range.arrLen ? range.at(1).number() : count;
                const bool closed=point(0)==point(points.arrLen-2);
                if ((range.arrLen && range.arrLen!=2) || !std::isfinite(first) || !std::isfinite(last) ||
                    first<0 || first>=count || last>(closed ? first+count : count) || last<=first)
                    unsupported("AI11 path text range");
                auto split=[](const std::array<QPointF,4> &c, double t, bool right) {
                    const QPointF a=c[0]*(1-t)+c[1]*t, b=c[1]*(1-t)+c[2]*t, d=c[2]*(1-t)+c[3]*t;
                    const QPointF e=a*(1-t)+b*t, f=b*(1-t)+d*t, g=e*(1-t)+f*t;
                    return right ? std::array<QPointF,4>{g,f,d,c[3]} : std::array<QPointF,4>{c[0],a,e,g};
                };
                QPainterPath trimmed;
                for (int i=int(std::floor(first)); i<last; ++i) {
                    const int segment=i%count;
                    auto c=std::array<QPointF,4>{point(8*segment),point(8*segment+2),point(8*segment+4),point(8*segment+6)};
                    const double from=std::max(0.,first-i), to=std::min(1.,last-i);
                    if (to<1) c=split(c,to,false);
                    if (from>0) c=split(c,from/to,true);
                    if (trimmed.isEmpty()) trimmed.moveTo(c[0]);
                    trimmed.cubicTo(c[1],c[2],c[3]);
                }
                if (aiKey(settings,"0").i) trimmed=trimmed.toReversed();
                double offset=0;
                if (align==1 || align==2) {
                    attributes+=QStringLiteral(" text-anchor=\"%1\"").arg(align==1 ? "end" : "middle");
                    offset=trimmed.length()*(align==1 ? 1 : .5);
                } else if (align!=0) unsupported("AI11 justified path text");
                retainNonpoint();
                out().pathText(text,trimmed,pieces,offset,attributes);
            }
        }
    }

    std::vector<double> aiNumbers() { std::vector<double> v; while (!m_ops.empty() && top().isNumber()) v.push_back(popNum()); std::reverse(v.begin(), v.end()); return v; }
    QColor aiCmyk(double c, double m, double y, double k) {
        if (m_aiModern) {
            if (!m_aiColors) {
                const bool assumed = m_aiCmykProfile.isEmpty();
                const QByteArray profile = assumed ? PrintColor::profileBytes() : m_aiCmykProfile;
                const QString definitions = profile.isEmpty() ? QString() : PdfBlend::profileDefinition(profile);
                m_aiColors = std::make_shared<PdfBlend::Colors>(definitions);
                if (!profile.isEmpty() && m_aiColors->channels(PdfBlend::profileId(profile)) == 4) {
                    m_aiCmykSpace = PdfBlend::profileId(profile);
                    out().addDefinitions(definitions);
                }
                if (assumed && m_report) m_report->add("ai.assumed-cmyk-profile", "changed", 1, "CMYK colours",
                    m_aiCmykSpace == QLatin1String("cmyk")
                        ? QStringLiteral("The file has no usable CMYK profile. A device conversion is used for preview; original ink values are retained.")
                        : QStringLiteral("The file has no usable CMYK profile. The %1 profile is used for preview and retained with the artwork; original ink values are unchanged.").arg(PrintColor::profileName()));
            }
            return m_aiColors->preview({c,m,y,k},m_aiCmykSpace);
        }
        const auto rgb = DeviceCmyk::toRgb(std::clamp(c, 0.0, 1.0), std::clamp(m, 0.0, 1.0), std::clamp(y, 0.0, 1.0), std::clamp(k, 0.0, 1.0));
        return QColor::fromRgbF(rgb[0], rgb[1], rgb[2]);
    }
    QColor aiRgb(double r, double g, double b) {
        r=std::clamp(r,0.,1.); g=std::clamp(g,0.,1.); b=std::clamp(b,0.,1.);
        if (m_aiModern && !m_aiRgbProfile.isEmpty()) {
            if (!m_aiRgbColors) {
                const QString definitions=PdfBlend::profileDefinition(m_aiRgbProfile);
                m_aiRgbColors=std::make_shared<PdfBlend::Colors>(definitions);
                if (m_aiRgbColors->channels(PdfBlend::profileId(m_aiRgbProfile))==3) {
                    m_aiRgbSpace=PdfBlend::profileId(m_aiRgbProfile); out().addDefinitions(definitions);
                }
            }
            return m_aiRgbColors->preview({r,g,b,0},m_aiRgbSpace);
        }
        return QColor::fromRgbF(r,g,b);
    }
    QString aiRgbSource(double r, double g, double b) {
        const QColor preview=aiRgb(r,g,b);
        return PdfBlend::source(m_aiRgbSpace,{{r,g,b,0}},{preview});
    }
    QString aiCmykSource(double c, double m, double y, double k) {
        const QColor preview=aiCmyk(c,m,y,k);
        return PdfBlend::source(m_aiCmykSpace,{{c,m,y,k}},{preview});
    }
    bool aiNamedPaint(const QString &name, Paint *paint) const {
        const auto found=m_aiPaintStyles.constFind(name);
        if (found==m_aiPaintStyles.cend()) return false;
        *paint=*found; return true;
    }
    // A colour specification on the stack, by its style (gradient stops).
    QString aiAlternateCmyk(const QString &source, const PdfBlend::Components &alternate) const {
        auto data=QJsonDocument::fromJson(QByteArray::fromBase64(source.toLatin1())).object(); QJsonArray values;
        for (double value:alternate) values.append(std::clamp(value,0.,1.));
        data["alternateCmyk"]=values;
        return QString::fromLatin1(QJsonDocument(data).toJson(QJsonDocument::Compact).toBase64());
    }
    void aiRegisterSpot(const QString &name, const PdfBlend::Components &base, bool rgb, const PdfBlend::Components *alternate=nullptr) {
        const auto preview=[&](double tint) { return rgb
            ? aiRgb(1-(1-base[0])*tint,1-(1-base[1])*tint,1-(1-base[2])*tint)
            : aiCmyk(base[0]*tint,base[1]*tint,base[2]*tint,base[3]*tint); };
        const QColor solid(SvgBuilder::colorName(preview(1)));
        out().addSpot(name,solid);
        if (!m_aiInkDefinitions.contains(name) && m_aiInkDefinitions.size()<60) {
            QList<QColor> samples; for (int i=0; i<=256; ++i) samples.append(preview(i/256.));
            QString source=PdfBlend::source(rgb ? m_aiRgbSpace : m_aiCmykSpace,{base},{solid});
            if (rgb && alternate) source=aiAlternateCmyk(source,*alternate);
            out().addDefinitions(PdfBlend::inkDefinition(name,solid,samples,source));
            m_aiInkDefinitions.insert(name);
        }
    }
    Paint aiProcessColor(const char *op) {
        const int type=popInt(op);if(type!=0&&type!=1)unsupported(op);const int channels=type==1 ? 3 : 4;
        const double inverse=popNum(op);
        const auto value=pop(op);
        if(value.type!=Value::String || !std::isfinite(inverse) || inverse<0 || inverse>1)unsupported(op);
        const QString name=illustratorArtworkName(value.bytes(),false);
        if(name.isEmpty() || name.toUtf8().size()>512)unsupported("global process colour name");
        PdfBlend::Components base{};
        for(int i=channels-1;i>=0;--i){base[i]=popNum(op);if(base[i]<0||base[i]>1)unsupported("global process colour component");}
        if(channels==3)for(int i=0;i<4;++i)popNum(op);
        const QColor original=channels==3?aiRgb(base[0],base[1],base[2]):aiCmyk(base[0],base[1],base[2],base[3]);
        const QColor color(SvgBuilder::colorName(original));
        if(m_aiProcessColors.contains(name)){if(m_aiProcessColors.value(name)!=color)unsupported("conflicting global process colour");}
        else {if(m_aiProcessColors.size()>=4096)unsupported("global process colour limit");m_aiProcessColors.insert(name,color);out().addProcessColor(name,color);}
        const double tint=1-inverse;PdfBlend::Components sample{};
        for(int i=0;i<channels;++i)sample[i]=channels==3?1-(1-base[i])*tint:base[i]*tint;
        const QColor preview=channels==3?aiRgb(sample[0],sample[1],sample[2]):aiCmyk(sample[0],sample[1],sample[2],sample[3]);
        Paint paint=Paint::solid(color);paint.global=name;paint.inkTint=tint;paint.setInkPreview(preview);
        paint.pdfSource=PdfBlend::processSource(channels==3?m_aiRgbSpace:m_aiCmykSpace,base,channels,color,tint,preview);
        return paint;
    }
    AiColour aiColorSpec(int style) {
        const auto rgb=[&](double r,double g,double b) { const QColor preview=aiRgb(r,g,b); return AiColour{preview,m_aiRgbSpace,{r,g,b,0},{},1}; };
        const auto cmyk=[&](double c,double m,double y,double k) { const QColor preview=aiCmyk(c,m,y,k); return AiColour{preview,m_aiCmykSpace,{c,m,y,k},{},1}; };
        switch (style) {
        case 0: { const double g = popNum("Bs"); auto color=rgb(g,g,g);color.gray=g;return color; }
        case 1: { const double k = popNum("Bs"), y = popNum("Bs"), m = popNum("Bs"), c = popNum("Bs"); return cmyk(c,m,y,k); }
        case 2: { const double b = popNum("Bs"), g = popNum("Bs"), r = popNum("Bs"); for (int i = 0; i < 4; ++i) popNum("Bs"); return rgb(r,g,b); }
        case 3: {
            const double tint=1-std::clamp(popNum("Bs"),0.,1.); const auto bytes=pop("Bs").bytes();
            const QString name=m_aiModern ? QString::fromUtf8(bytes) : QString::fromLatin1(bytes);
            const double k=popNum("Bs"), y=popNum("Bs"), m=popNum("Bs"), c=popNum("Bs");
            aiRegisterSpot(name,{c,m,y,k},false); auto result=cmyk(c*tint,m*tint,y*tint,k*tint); result.spot=name; result.tint=tint; result.spotBase={c,m,y,k}; return result;
        }
        case 4: {
            pop("Bs"); const double tint=1-std::clamp(popNum("Bs"),0.,1.); const auto bytes=pop("Bs").bytes();
            const QString name=m_aiModern ? QString::fromUtf8(bytes) : QString::fromLatin1(bytes);
            const double b=popNum("Bs"), g=popNum("Bs"), r=popNum("Bs"); PdfBlend::Components alternate{};
            for (int i=3; i>=0; --i) alternate[i]=popNum("Bs");
            aiRegisterSpot(name,{r,g,b,0},true,&alternate); auto result=rgb(1-(1-r)*tint,1-(1-g)*tint,1-(1-b)*tint); result.spot=name; result.tint=tint; result.spotBase={r,g,b,0}; return result;
        }
        case 5: {
            const Paint paint=aiProcessColor("Bs");AiColour result;result.preview=paint.inkColor();result.tint=paint.inkTint;result.process=paint.global;
            if(!PdfBlend::processBase(paint,&result.processBase,&result.space,&result.processChannels))unsupported("global gradient colour source");
            for(int i=0;i<result.processChannels;++i)result.components[i]=result.processChannels==3?1-(1-result.processBase[i])*result.tint:result.processBase[i]*result.tint;
            return result;
        }
        case 6: { const double alpha=popNum("Bs"); const int type=popInt("Bs"); if (type<0 || type>5 || alpha<0 || alpha>1) unsupported("Bs opacity"); AiColour colour=aiColorSpec(type); colour.preview.setAlphaF(alpha); return colour; }
        default: fail("rangecheck", "colour stop");
        }
    }
    void aiSetFill(const QColor &c) { m_gs.color = c; m_gs.pattern.clear(); m_gs.hasInks = false; m_gs.fillInk = Paint::solid(c); m_gs.aiFillChannels=0; }
    void aiSetStroke(const QColor &c) { m_gs.strokeColor = c; m_gs.hasStrokeInks = false; m_gs.strokeInk = Paint::solid(c); }
    void aiSetRgb(double r, double g, double b, bool stroke) {
        const QColor preview=aiRgb(r,g,b);
        if (stroke) aiSetStroke(preview); else aiSetFill(preview);
        (stroke ? m_gs.strokeInk : m_gs.fillInk).pdfSource=aiRgbSource(r,g,b);
        if(!stroke){m_gs.aiFillChannels=3;m_gs.aiFillComponents={r,g,b,0};}
    }
    void aiSetFillInks(double c, double m, double y, double k) { aiSetFill(aiCmyk(c, m, y, k)); m_gs.hasInks = true; m_gs.inks = {c, m, y, k}; m_gs.aiFillChannels=4;m_gs.aiFillComponents=m_gs.inks; }
    void aiSetStrokeInks(double c, double m, double y, double k) { aiSetStroke(aiCmyk(c, m, y, k)); m_gs.hasStrokeInks = true; m_gs.strokeInks = {c, m, y, k}; }
    QString inkAttribute(const char *kind, const std::array<double, 4> &inks, const QColor &preview) const {
        return QStringLiteral(" omavector:%1-source=\"%2\"").arg(QLatin1String(kind), PdfBlend::source(m_aiCmykSpace, {PdfBlend::Components{inks[0], inks[1], inks[2], inks[3]}}, {preview}));
    }
    QString aiPrint(bool stroke) const {
        Paint p = stroke ? m_gs.strokeInk : m_gs.fillInk;
        p.overprint = stroke ? m_gs.strokeOverprint : m_gs.fillOverprint;
        const QString data = p.printData();
        QString attrs = data.isEmpty() ? QString() : QStringLiteral(" omavector:%1-print=\"%2\"").arg(stroke ? "stroke" : "fill", data);
        if (stroke ? m_gs.hasStrokeInks : m_gs.hasInks && m_gs.pattern.isEmpty())
            attrs += inkAttribute(stroke ? "stroke" : "fill", stroke ? m_gs.strokeInks : m_gs.inks, stroke ? m_gs.strokeColor : m_gs.color);
        else if (!p.pdfSource.isEmpty()) attrs+=QStringLiteral(" omavector:%1-source=\"%2\"").arg(stroke ? "stroke" : "fill",p.pdfSource);
        return attrs;
    }
    void aiCustomColor(const char *op, bool stroke, bool typed) {
        const int type = typed ? popInt(op) : 0;
        if (type != 0 && type != 1) unsupported(op);
        const double tint = 1 - std::clamp(popNum(op), 0.0, 1.0);
        const Value name = pop(op);
        if (name.type != Value::String) fail("typecheck", op);
        QColor base, preview; QList<QColor> samples; QString alternate;
        if (type == 1) {
            const double b = popNum(op), g = popNum(op), r = popNum(op);
            PdfBlend::Components alternateInks{}; int count=0;
            for (int i=3; i>=0 && !m_ops.empty() && top().isNumber(); --i) { alternateInks[i]=popNum(op); ++count; }
            base = aiRgb(r, g, b);
            preview = aiRgb(1 - (1-r)*tint, 1 - (1-g)*tint, 1 - (1-b)*tint);
            const QColor savedBase(SvgBuilder::colorName(base));
            alternate=PdfBlend::source(m_aiRgbSpace,{{r,g,b,0}},{savedBase});
            if (count==4) alternate=aiAlternateCmyk(alternate,alternateInks);
            for (int i=0; i<=256; ++i) { const double t=i/256.; samples.append(aiRgb(1-(1-r)*t,1-(1-g)*t,1-(1-b)*t)); }
        } else {
            const double k = popNum(op), y = popNum(op), m = popNum(op), c = popNum(op);
            base = aiCmyk(c, m, y, k); preview = aiCmyk(c*tint, m*tint, y*tint, k*tint);
            const QColor savedBase(SvgBuilder::colorName(base));
            alternate = PdfBlend::source(m_aiCmykSpace, {{c,m,y,k}}, {savedBase});
            for (int i=0; i<=256; ++i) {
                const double t=i/256.;
                samples.append(aiCmyk(c*t,m*t,y*t,k*t));
            }
        }
        Paint paint = Paint::solid(QColor(SvgBuilder::colorName(base)));
        paint.global = m_aiModern ? QString::fromUtf8(name.bytes()) : QString::fromLatin1(name.bytes()); paint.inkTint = tint;
        paint.setInkPreview(preview);
        out().addSpot(paint.global, paint.color);
        if (!alternate.isEmpty() && !m_aiInkDefinitions.contains(paint.global) && m_aiInkDefinitions.size() < 60) {
            out().addDefinitions(PdfBlend::inkDefinition(paint.global, paint.color, samples, alternate));
            m_aiInkDefinitions.insert(paint.global);
        }
        if (stroke) { aiSetStroke(preview); m_gs.strokeInk = paint; }
        else { aiSetFill(preview); m_gs.fillInk = paint; }
    }
    void aiClip(const QPainterPath &path) {
        if (path.isEmpty()) return;
        const QString id = out().addClip(path, QTransform(), m_aiEvenOdd);
        if (m_aiModern && !m_aiClipGroups.empty()) {
            out().groupClip(m_aiClipGroups.back().group, id); m_gs.clips.push_back(path); return;
        }
        out().beginGroup(QString(), id); ++m_gs.openGroups;
        m_gs.clips.push_back(path);
    }
    // Bm and Xm record a gradient's resolved placement on Illustrator's
    // canvas even inside a symbol definition, whose artwork is otherwise in
    // the symbol's own coordinates. Bring it there the way a nested
    // instance's matrix is brought.
    QTransform aiSymbolPlacement(const QTransform &canvas) const {
        return m_aiSymbolDefinition ? canvas*QTransform(1,0,0,-1,m_aiSymbolOrigin.x(),m_aiSymbolOrigin.y()) : canvas;
    }
    QString aiGradientPaint(const QPainterPath &path, bool stroke = false) {
        const auto &m_aiGrad = m_aiPaintGradients[stroke ? 1 : 0];
        const auto it = m_aiGradients.constFind(m_aiGrad.name);
        if (it == m_aiGradients.constEnd()) return paint();
        if (it->unsupportedMidpoint) unsupported("Bs gradient midpoint");
        if (it->mixedColours && m_report) m_report->add("ai.gradient-colour-source","changed",1,QString::fromUtf8(m_aiGrad.name),
            "This gradient mixes colour spaces or different spot inks. Its RGB appearance is retained; its original ink mixture is not available for print separations.");
        SvgBuilder::Gradient g; g.radial = it->radial; g.stops = it->stops; g.source=it->source; g.extendStart = g.extendEnd = true; g.matrix = m_aiGrad.matrix;
        if(m_aiGrad.aspect!=1 && (!m_aiModern || !g.radial || !m_aiGrad.hasPaintMatrix))unsupported("Bg radial aspect without resolved placement");
        if(m_aiModern && !g.radial && m_aiGrad.kind==5 && !m_aiGrad.hasPaintMatrix)unsupported("Bg unresolved legacy linear placement");
        g.encoded = true;   // Illustrator blends gradient colours in encoded space
        const double a = m_aiGrad.angle * M_PI / 180;
        double len = std::max(m_aiGrad.length, 1e-9);
        QPointF origin(m_aiGrad.x, m_aiGrad.y);
        double focusLength = std::clamp(m_aiGrad.hlength, 0.0, 0.99) * len;
        if (m_aiModern) {
            g.matrix.setMatrix(g.matrix.m11(),g.matrix.m12(),0,g.matrix.m21(),g.matrix.m22(),0,0,0,1);
            bool ok=false; const QTransform inverse=g.matrix.inverted(&ok);
            if (!ok) unsupported("Bg transform");
            QPainterPath outline = path;
            if (stroke) {
                // A gradient within a stroke is normalised against its full,
                // undashed outline, including caps and joins.
                const auto pen = devicePen(); QPainterPathStroker stroker;
                stroker.setWidth(pen.width); stroker.setMiterLimit(pen.miter);
                stroker.setCapStyle(pen.cap==1 ? Qt::RoundCap : pen.cap==2 ? Qt::SquareCap : Qt::FlatCap);
                stroker.setJoinStyle(pen.join==1 ? Qt::RoundJoin : pen.join==2 ? Qt::BevelJoin : Qt::MiterJoin);
                outline = stroker.createStroke(path);
            }
            const QPainterPath local=inverse.map(outline);
            if (!g.radial) {
                QTransform axis; axis.rotate(-m_aiGrad.angle);
                const QRectF bounds=axis.map(local).boundingRect();
                origin=axis.inverted().map(QPointF(bounds.left()+m_aiGrad.x*bounds.width(),bounds.center().y()));
                len *= bounds.width();
            } else {
                const QRectF bounds=local.boundingRect();
                origin=bounds.center()+QPointF(m_aiGrad.x*bounds.width(),m_aiGrad.y*bounds.height());
                len *= std::hypot(bounds.width()*(m_aiGrad.x-.5),bounds.height()*(m_aiGrad.y-.5))/std::sqrt(2.);
                focusLength = m_aiGrad.hlength*std::hypot(bounds.width(),bounds.height())/std::sqrt(8.);
            }
        }
        if (!g.radial) { g.p0 = origin; g.p1 = origin + QPointF(std::cos(a) * len, std::sin(a) * len); }
        else {
            g.p1 = origin; g.r1 = len; g.r0 = 0;
            const double h = m_aiGrad.hangle * M_PI / 180;
            g.p0 = m_aiGrad.highlight ? origin + QPointF(std::cos(h)*focusLength,std::sin(h)*focusLength) : g.p1;
        }
        if (m_aiModern && (stroke || g.radial || m_aiGrad.kind==5) && m_aiGrad.hasPaintMatrix) {
            // Bm records the resolved gradient placement. In particular its
            // axes follow rotated and sheared artwork, whereas Bg's
            // authoring matrix uses the inverse rotation convention. Legacy
            // linear Bg kind 5 also has absolute, not bounds-relative,
            // authoring coordinates; its resolved Bm avoids scaling twice.
            g.matrix = stroke && !g.radial && m_aiGrad.paintMatrixCount > 1 && m_aiGrad.hasWholePaintMatrix
                ? m_aiGrad.wholePaintMatrix : m_aiGrad.paintMatrix;
            if (!g.radial) { g.p0={0,0}; g.p1={1,0}; }
            else {
                const double h=m_aiGrad.hangle*M_PI/180;
                const double focus=m_aiGrad.highlight ? m_aiGrad.hlength : 0;
                // Bh's angle uses the opposite vertical direction from Bm.
                // Its length is a fraction of the resolved radius, including
                // when the authored radius extends beyond the path bounds.
                g.p1={0,0}; g.r1=1; g.p0={std::cos(h)*focus,-std::sin(h)*focus};
            }
        }
        return out().addGradient(g);
    }
    QString aiGradientPrint(bool stroke = false) const {
        Paint print;print.overprint=stroke ? m_gs.strokeOverprint : m_gs.fillOverprint;const QString data=print.printData();
        return data.isEmpty() ? QString() : QStringLiteral(" omavector:%1-print=\"%2\"").arg(stroke ? "stroke" : "fill",data);
    }
    void aiGradientFill(const QPainterPath &path,const QString &attributes) {
        out().fillPath(path,QTransform(),aiGradientPaint(path),m_aiEvenOdd,m_aiAlpha,m_aiBlend,attributes+aiGradientPrint(),m_aiClosedContours);
    }
    QString aiSubpathAttributes(const QPainterPath &path) const {
        if (m_aiSubpathNames.isEmpty()) return {};
        QJsonArray names;
        for (int i = 0; i < path.elementCount(); ++i)
            if (path.elementAt(i).isMoveTo()) names.append(m_aiSubpathNames.value(i));
        return QStringLiteral(" omavector:subpath-names=\"%1\"").arg(
            SvgIo::escapeXml(QString::fromUtf8(QJsonDocument(names).toJson(QJsonDocument::Compact)), true));
    }
    void aiPaintPath(const QPainterPath &path, bool fill, bool stroke, const QByteArray &guide = {}) {
        // An embedded image is followed by an empty F/N path terminator.
        // Its postfix name still belongs to that image, not a new path.
        const bool rasterTerminator=m_aiRasterTerminator;m_aiRasterTerminator=false;
        if(rasterTerminator && path.isEmpty())return;
        m_aiLastArtwork=-1;
        if (path.isEmpty()) return;
        // The same appearance record precedes a path/compound or follows a
        // closed group with an explicit XW target. Actual painting consumes
        // the pending record as sequential path state; otherwise it would be
        // overwritten by the next group and its opacity/blend lost.
        if (m_aiGroupAppearance && (fill || stroke)) {
            m_aiAlpha=m_aiGroupAlpha;m_aiBlend=m_aiGroupBlend;m_aiGroupAppearance=false;
        }
        if (fill || stroke) ++m_aiVectorPaints;
        const bool linkedClip=m_gs.aiClipMarked && m_aiModern && !m_aiClipGroups.empty();
        if(linkedClip) {
            auto &clip=m_aiClipGroups.back();
            if (clip.start>=0) {
                // Older artwork repeats a painted clipping shape as an
                // unpainted mask. Only an exactly identical redundant mask
                // can share the existing editable clipping path.
                if (fill || stroke || clip.evenOdd!=m_aiEvenOdd || clip.path!=path)
                    unsupported("multiple Illustrator clipping paths in one group");
                m_gs.aiClipMarked=false;
                if (m_report) m_report->add("ai.repeated-clip","changed",1,{},
                    "An identical unpainted clipping path was combined with its painted clipping shape.");
                return;
            }
            clip.start=out().markPosition();clip.evenOdd=m_aiEvenOdd;clip.path=path;
            clip.paintBelow=fill && !stroke;
            clip.splitPaint=fill && stroke;
            m_gs.aiClipMarked=false;m_gs.clips.push_back(path);
        } else if (m_gs.aiClipMarked) { m_gs.aiClipMarked = false; aiClip(path); }
        m_aiLastArtwork=out().markArtwork();m_aiLastArtworkLayer=false;
        m_aiTabletTarget=m_aiLastArtwork;
        if(!guide.isEmpty() || (m_aiModern && (linkedClip || (fill && stroke)))) {
            const QString objectAttributes=guide.isEmpty() ? aiObjectAttributes()
                : SvgBuilder::objectAttributes(false,m_aiObjectLocked)
                    +QStringLiteral(" omavector:nonprinting=\"true\" omavector:ai-guide=\"%1\"").arg(QString::fromLatin1(guide));
            out().fillStrokePath(path,QTransform(),!fill ? QStringLiteral("none") : m_aiPaintGradients[0].active ? aiGradientPaint(path) : paint(),m_aiEvenOdd,
                !stroke ? QStringLiteral("none") : m_aiPaintGradients[1].active ? aiGradientPaint(path,true) : SvgBuilder::colorName(m_gs.strokeColor),devicePen(),m_aiAlpha,m_aiBlend,
                (m_aiPaintGradients[0].active ? aiGradientPrint() : aiPrint(false))+(m_aiPaintGradients[1].active ? aiGradientPrint(true) : aiPrint(true))+objectAttributes+aiSubpathAttributes(path),m_aiClosedContours);
            if(linkedClip)m_aiClipGroups.back().end=out().markPosition();
            return;
        }
        // A filled and stroked path is two objects kept together, as the PDF reader does it.
        const int both = fill && stroke ? out().beginGroup({}, {},1,{},false,m_aiObjectVisible,m_aiObjectLocked) : 0;
        const QString attributes=(both ? QString() : aiObjectAttributes())+aiSubpathAttributes(path);
        if (fill) { if (m_aiPaintGradients[0].active) aiGradientFill(path,attributes); else out().fillPath(path, QTransform(), paint(), m_aiEvenOdd, m_aiAlpha, m_aiBlend, aiPrint(false)+attributes,m_aiClosedContours); }
        if (stroke) out().strokePath(path, QTransform(), m_aiPaintGradients[1].active ? aiGradientPaint(path,true) : SvgBuilder::colorName(m_gs.strokeColor), devicePen(), m_aiAlpha, m_aiBlend, (m_aiPaintGradients[1].active ? aiGradientPrint(true) : aiPrint(true))+attributes,m_aiClosedContours);
        if (both) out().endGroup(both);
    }
    // A path render operator: close, then paint now, or hold the path for the
    // compound path it is part of.
    void aiRender(bool fill, bool stroke, bool close) {
        m_aiSubpathTarget = -1;
        if (close && m_gs.hasCurrent) { m_gs.path.closeSubpath(); m_aiClosedContours.insert(m_gs.path.elementCount()-1); }
        if (m_aiGuide) { m_gs.hasCurrent = false; return; }
        if (m_aiText.active && m_aiText.type == 1 && !fill && !stroke) { m_gs.hasCurrent = false; return; }   // an area frame's n: TP reads the path
        // Illustrator 8 paints every subpath of a compound path; a gradient
        // instance around the last one fills the whole compound.
        if (m_aiCompound) {
            m_aiCompoundFill |= fill; m_aiCompoundStroke |= stroke;
            if (m_gs.hasCurrent) for (int i = m_gs.path.elementCount() - 1; i >= 0; --i)
                if (m_gs.path.elementAt(i).isMoveTo()) { m_aiSubpathTarget = i; break; }
            m_gs.hasCurrent = false; return;
        }
        const QPainterPath p = m_gs.path; m_gs.path = QPainterPath(); m_gs.hasCurrent = false;
        aiPaintPath(p, fill, stroke);
        m_aiPaintGradients = {};
        m_aiClosedContours.clear();
        m_aiSubpathNames.clear();
    }
    LegacyFont aiLegacyFont(const QByteArray &identity, const FontInfo &fallback, const QString &used) {
        if (!m_aiLegacyFonts.contains(identity)) {
            if (identity.isEmpty() || identity.size()>512 || m_aiLegacyFonts.size()>=512)
                unsupported("legacy Illustrator font resources");
            LegacyFont result;
            result.face={fallback.family,fallback.weight,fallback.italic};
            result.metrics=qtFont(fallback);
            // These names mean the standard PostScript aliases.
            // A custom name must resolve to its own PostScript face instead.
            static const QSet<QByteArray> standard{
                "Times-Roman","Times-Bold","Times-Italic","Times-BoldItalic",
                "Helvetica","Helvetica-Bold","Helvetica-Oblique","Helvetica-BoldOblique",
                "Courier","Courier-Bold","Courier-Oblique","Courier-BoldOblique",
                "Symbol","ZapfDingbats"};
            const auto sourceIdentity=[](QByteArray name) {
                while(name.size()>7 && name[6]=='+' && std::all_of(name.cbegin(),name.cbegin()+6,[](char c){return c>='A' && c<='Z';}))
                    name.remove(0,7);
                return name;
            };
            const auto bytes=m_aiFontProvider ? m_aiFontProvider(identity) : QByteArray();
            if (!bytes.isEmpty()) {
                PdfFontProgram program(bytes);
                if (!program.valid() || sourceIdentity(program.postScriptName())!=sourceIdentity(identity))
                    result.problem=QStringLiteral("The supplied font program does not match the requested PostScript face.");
                else {
                    QString error;
                    result.embedded=EmbeddedFont::load(bytes,&error);
                    if (!result.embedded) result.problem=error;
                    else {
                        // EmbeddedFont has already normalized SFNT/raw CFF.
                        // Read style from that isolated OpenType face, while
                        // retaining the source program's logical family name.
                        result.metrics=QFont(result.embedded->family());
                        result.metrics.setPixelSize(1000);
                        result.metrics.setHintingPreference(QFont::PreferNoHinting);
                        const auto normalized=QRawFont::fromFont(result.metrics);
                        if(!normalized.isValid() || normalized.familyName()!=result.embedded->family()
                           || PrintPdf::fontPostScriptName(normalized)!=program.postScriptName() || program.familyName().isEmpty())
                            result.problem=QStringLiteral("The supplied font cannot retain its identity in isolated text layout.");
                        else {
                            result.face={program.familyName(),normalized.weight(),normalized.style()!=QFont::StyleNormal};
                            result.metrics.setWeight(QFont::Weight(result.face.weight));
                            result.metrics.setItalic(result.face.italic);
                        }
                    }
                }
            } else if (standard.contains(identity)) result.standard=true;
            else {
                // Searching candidate family spellings never authorizes a
                // substitute: the selected face's PostScript name must match.
                const auto exact=[&](const QFont &candidate) {
                    const auto raw=QRawFont::fromFont(candidate);
                    return raw.isValid() && PrintPdf::fontPostScriptName(raw)==identity;
                };
                bool found=exact(result.metrics);
                if (!found) {
                    const auto normalized=[](QString name){name.remove(' ');name.remove('-');return name.toCaseFolded();};
                    const auto wanted=normalized(fallback.family);
                    int checked=0;
                    for(const auto &family:QFontDatabase::families()) {
                        ImportBudget::checkpoint();
                        if(++checked>4096)break;
                        if(normalized(family)!=wanted)continue;
                        QFont candidate=result.metrics;candidate.setFamily(family);
                        if(exact(candidate)){result.metrics=candidate;found=true;break;}
                    }
                }
                if(found) {
                    const auto raw=QRawFont::fromFont(result.metrics);
                    result.face={raw.familyName(),raw.weight(),raw.style()!=QFont::StyleNormal};
                    QFont retained(result.face.family);retained.setPixelSize(1000);
                    retained.setWeight(QFont::Weight(result.face.weight));retained.setItalic(result.face.italic);
                    if(exact(retained))result.metrics=retained;
                    else result.problem=QStringLiteral("The requested PostScript face cannot be retained by the text style.");
                } else result.problem=QStringLiteral("The requested PostScript face is unavailable; the font selected by Qt is a substitute.");
            }
            m_aiLegacyFonts.insert(identity,result);
        }
        LegacyFont result=m_aiLegacyFonts.value(identity);
        QString problem=result.problem;
        if(problem.isEmpty() && !result.standard) {
            const auto raw=QRawFont::fromFont(result.metrics);
            if(!raw.isValid() || (result.embedded && raw.familyName()!=result.embedded->family()))problem=QStringLiteral("The requested font cannot be used for text layout.");
            else {
                QString visible=used;
                visible.remove(QRegularExpression(QStringLiteral("[\\p{Cc}\\p{Cf}\\p{Zl}\\p{Zp}]")));
                for(quint32 glyph:raw.glyphIndexesForString(visible))
                    if(!glyph){problem=QStringLiteral("The requested font has no glyph for a character used by this text.");break;}
            }
        }
        if(!problem.isEmpty()) {
            if(!m_aiTolerant)throw PsUnsupported{QByteArray("legacy Illustrator font ")+identity+": "+problem.toUtf8()};
            if(m_report)m_report->add("ai.legacy-font","changed",1,QString::fromLatin1(identity),
                problem+QStringLiteral(" This candidate requires appearance verification."));
        }
        return result;
    }
    QRawFont aiCapsProofFont(const LegacyFont &selected) {
        const auto existing=m_aiCapsProofFonts.constFind(m_aiText.fontName);
        if(existing!=m_aiCapsProofFonts.cend())return *existing;
        const auto chosen=QRawFont::fromFont(selected.metrics);
        const auto bytes=selected.embedded?selected.embedded->source():PdfFontProgram::installedSource(chosen);
        QRawFont proof;
        if(!bytes.isEmpty()) {
            const auto normalized=PdfFontProgram(bytes).isolatedOpenType(QStringLiteral("OmaVector Legacy Case Proof"));
            ImportBudget::charge(ImportBudget::Decoded,qint64(bytes.size())+qint64(normalized.size())*2);
            proof=QRawFont(normalized,1000,QFont::PreferNoHinting);
            // A correct family/PS name does not prove that a platform font
            // cache returned this program. Never recover style from another
            // same-name font's outlines, mapping or advance tables.
            bool same=proof.isValid() && chosen.isValid() && proof.fontTable("fvar").isEmpty();
            for(const char *tag:{"hhea","hmtx","maxp","cmap","glyf","loca","CFF ","CFF2","GSUB","GPOS"})
                if(proof.fontTable(tag)!=chosen.fontTable(tag))same=false;
            const auto expectedHead=proof.fontTable("head"),actualHead=chosen.fontTable("head");
            if(expectedHead.size()<20 || actualHead.size()<20 || expectedHead.mid(18,2)!=actualHead.mid(18,2))same=false;
            if(!same)proof=QRawFont();
        }
        m_aiCapsProofFonts.insert(m_aiText.fontName,proof);return proof;
    }
    void aiRecordCaps(const QString &text, const LegacyFont &selected, bool area) {
        m_aiCapsLastGroup=-1;m_aiCapsLastRun=-1;
        if(m_aiGroups.empty())return;
        const int group=m_aiGroups.back();
        if(m_aiCapsOverflow.contains(group))return;
        if(m_aiCapsRuns.value(group).size()>=128 || ++m_aiCapsCount>4096) {
            m_aiCapsRuns.remove(group);m_aiCapsOverflow.insert(group);return;
        }
        ImportBudget::charge(ImportBudget::Decoded,qint64(text.size())*2+256+sizeof(QTransform));
        LegacyCapsRun run;
        run.identity=m_aiText.fontName;run.metrics=selected.metrics;run.matrix=m_aiText.cur;run.graphics=m_gs.ctm;
        run.size=m_aiText.size;run.scale=m_aiText.scale;run.verticalScale=m_aiCapsVerticalScale;
        run.tracking=m_aiText.tracking;run.rise=m_aiText.rise;run.charSpace=m_aiCapsCharSpace;
        run.valid=!area && m_aiText.active && m_aiText.render==0 && m_aiText.align==0
            && m_aiCapsTm && m_aiCapsTc && !m_aiCapsShown && !selected.standard && selected.problem.isEmpty()
            && !text.isEmpty() && text.size()<=256 && run.scale>0 && run.scale<=1000
            && run.verticalScale==100 && run.size>0 && run.size<=10000 && run.rise==0;
        for(QChar c:text)if(c.unicode()<32 || c.unicode()>126)run.valid=false;
        if(!run.valid) {m_aiCapsRuns.remove(group);m_aiCapsOverflow.insert(group);return;}
        run.text=text;
        const auto raw=aiCapsProofFont(selected);
        const auto head=raw.fontTable("head"),hhea=raw.fontTable("hhea"),hmtx=raw.fontTable("hmtx");
        const int units=head.size()>=20?qFromBigEndian<quint16>(head.constData()+18):0;
        const int metrics=hhea.size()>=36?qFromBigEndian<quint16>(hhea.constData()+34):0;
        const auto advance=[&](const QString &letters, qreal &width) {
            if(!units || !metrics || hmtx.size()<metrics*4)return false;
            const auto glyphs=raw.glyphIndexesForString(letters);
            if(glyphs.size()!=letters.size())return false;
            for(auto glyph:glyphs) {
                if(!glyph)return false;
                width+=qFromBigEndian<quint16>(hmtx.constData()+4*std::min<int>(glyph,metrics-1))*run.size/units;
            }
            return std::isfinite(width);
        };
        if(!raw.isValid() || !advance(text,run.literal) || !advance(text.toUpper(),run.uppercase)) {
            m_aiCapsRuns.remove(group);m_aiCapsOverflow.insert(group);return;
        }
        m_aiCapsLastGroup=group;m_aiCapsLastRun=m_aiCapsRuns[group].size();m_aiCapsRuns[group].append(std::move(run));
        m_aiCapsShown=true;
    }
    void aiRecoverCaps() {
        const auto &runs=m_aiCapsClosedRuns;
        if(m_aiCapsClosedGroup<0 || m_aiLastArtwork!=m_aiCapsClosedGroup || runs.size()<3 || runs.size()>128)return;
        const auto &first=runs.first();int decisive=0;
        for(int i=0;i<runs.size();++i) {
            const auto &run=runs[i];
            if(!run.valid || !run.automatic || run.identity!=first.identity || run.metrics!=first.metrics || run.graphics!=first.graphics
                || run.size!=first.size || run.scale!=first.scale || run.verticalScale!=first.verticalScale
                || run.tracking!=first.tracking || run.rise!=first.rise
                || run.matrix.m11()!=first.matrix.m11() || run.matrix.m12()!=first.matrix.m12()
                || run.matrix.m21()!=first.matrix.m21() || run.matrix.m22()!=first.matrix.m22())return;
            const qreal tolerance=.002+.001*run.text.size();
            if(!std::isfinite(run.charSpace) || !std::isfinite(run.tracking))return;
            // Final-form Tc already includes tracking and pair adjustment.
            // Confirm the rendered uppercase pairs can retain that spacing.
            const QString upper=run.text.toUpper();
            const QFontMetricsF fm(run.metrics);
            const qreal pairTolerance=.002+run.size/1000*.04;
            for(int j=0;j<upper.size();++j) {
                const QChar next=j+1<upper.size()?upper[j+1]:i+1<runs.size()?runs[i+1].text.toUpper().front():QChar();
                if(next.isNull())continue;
                const QString left(upper[j]),right(next);
                const qreal kern=(fm.horizontalAdvance(left+right)-fm.horizontalAdvance(left)-fm.horizontalAdvance(right))/1000*run.size;
                if(std::abs(kern+run.tracking*run.size/1000-run.charSpace)>pairTolerance)return;
            }
            if(i+1==runs.size())continue; // same marked story/style as the proven preceding runs
            bool invertible=false;const auto inverse=run.matrix.inverted(&invertible);
            if(!invertible)return;
            const auto delta=inverse.map(runs[i+1].matrix.map(QPointF()))-inverse.map(run.matrix.map(QPointF()));
            const qreal observed=delta.x()*100/run.scale;
            if(!std::isfinite(observed) || !std::isfinite(delta.y()) || observed<=0 || std::abs(delta.y())>tolerance)return;
            const qreal spacing=run.text.size()*run.charSpace;
            if(std::abs(observed-run.uppercase-spacing)>tolerance)return;
            if(std::abs(observed-run.literal-spacing)>std::max<qreal>(.1,10*tolerance))++decisive;
        }
        if(decisive>=2)out().legacyTextUppercase(m_aiCapsClosedGroup,runs.size());
    }
    void aiShowText(const QByteArray &bytes) {
        if(bytes.isEmpty())return;
        const bool area=m_aiText.type==1 && !m_aiText.box.isEmpty();
        // Hidden area text neither paints nor advances the point-text cursor.
        if(area && m_aiText.render==3)return;
        FontInfo f = builtinFont(m_aiText.fontName, m_aiText.size);
        QString decoded;
        for(char ch:bytes) {
            const int code=uchar(ch);
            if(code=='\r' || code=='\n'){decoded+=QLatin1Char('\n');continue;}
            const Value explicitGlyph=m_aiText.encoding.type==Value::Array ? m_aiText.encoding.at(code) : Value();
            QString glyph;
            if(explicitGlyph.type==Value::Name) {
                glyph=glyphNameToText(explicitGlyph.name);
                // The shared decoder accepts a numeric prefix. A retained
                // mapping must be exactly uniXXXX and one valid text unit.
                if(explicitGlyph.name.startsWith("uni") && (explicitGlyph.name.size()!=7
                    || !std::all_of(explicitGlyph.name.cbegin()+3,explicitGlyph.name.cend(),[](char c) {
                        return (c>='0' && c<='9') || (c>='a' && c<='f') || (c>='A' && c<='F');
                    }) || (!glyph.isEmpty() && (glyph.front().isSurrogate() || glyph.front().unicode()<0x20
                        || glyph.front().unicode()==0xfffe || glyph.front().unicode()==0xffff))))glyph.clear();
                if(glyph.isEmpty()) {
                    const auto problem=QStringLiteral("Byte %1 names /%2, which cannot be retained as Unicode text.")
                        .arg(code).arg(QString::fromLatin1(explicitGlyph.name));
                    if(!m_aiTolerant)throw PsUnsupported{QByteArray("legacy Illustrator encoding: ")+problem.toUtf8()};
                    if(m_report)m_report->add("ai.legacy-encoding","changed",1,QString::fromLatin1(m_aiText.fontName),
                        problem+QStringLiteral(" This candidate requires appearance verification."));
                }
            } else glyph=glyphText(f,code);
            decoded+=glyph.isEmpty()?QString(QChar(code)):glyph;
        }
        if(area && decoded.trimmed().isEmpty())return;
        QString used=decoded;used.remove('\n');
        LegacyFont selected;
        selected.face={f.family,f.weight,f.italic};selected.metrics=qtFont(f);
        // Hidden point text still advances later visible text. A new line or
        // unused alias alone has no font-dependent metrics to validate.
        if(!used.isEmpty())selected=aiLegacyFont(m_aiText.fontName,f,used);
        aiRecordCaps(decoded,selected,area);
        QString fontAttributes;
        if(selected.embedded) {
            EmbeddedFont::Map fonts;
            fonts.insert(EmbeddedFont::key(selected.face.family,selected.face.weight,selected.face.italic),selected.embedded);
            fontAttributes=QStringLiteral(" omavector:embedded-fonts=\"%1\"").arg(EmbeddedFont::encode(fonts));
        }
        if(area) {
            // Point text charges its full attributes in SvgBuilder::text.
            // This areaText overload only charges the text itself.
            ImportBudget::charge(ImportBudget::Output,qint64(fontAttributes.size())*2);
            static const char *aligns[]={"left","center","right","justify","justify"};
            out().areaText(decoded,m_aiText.box,m_aiText.size,selected.face,
                m_aiText.render==1?SvgBuilder::colorName(m_gs.strokeColor):paint(),
                QLatin1String(aligns[std::clamp(m_aiText.align,0,4)]),1,aiPrint(m_aiText.render==1)+fontAttributes);
            return;
        }
        const double size=m_aiText.size,sx=m_aiText.scale/100.0;
        const qreal spacing=size*m_aiText.tracking/1000.0;
        const QFontMetricsF fm(selected.metrics);
        QString text;
        auto flushLine=[&](bool newline) {
            if(!text.isEmpty()) {
                const double width=fm.horizontalAdvance(text)/1000.0*size+spacing*text.size();
                const double shift=m_aiText.align==1?-width/2:m_aiText.align==2?-width:0;
                const QTransform matrix=QTransform::fromTranslate(shift,0)*QTransform::fromScale(sx,1)
                    *QTransform::fromTranslate(0,m_aiText.rise)*m_aiText.cur;
                if(m_aiText.render!=3 && !text.trimmed().isEmpty())
                    out().text(text,matrix,size,selected.face,m_aiText.render==1?SvgBuilder::colorName(m_gs.strokeColor):paint(),
                        1,spacing,aiPrint(m_aiText.render==1)+aiObjectAttributes()+fontAttributes);
                m_aiText.cur=QTransform::fromTranslate(width*sx,0)*m_aiText.cur;text.clear();
            }
            if(newline){m_aiText.cur=QTransform::fromTranslate(0,-(m_aiText.leading>0?m_aiText.leading:size*1.2))*m_aiText.lineStart;m_aiText.lineStart=m_aiText.cur;}
        };
        for(QChar ch:decoded) {if(ch=='\n')flushLine(true);else text+=ch;}
        flushLine(false);
    }
    void installIllustratorOperators() {
        // paths
        op("m", [this] { const double y = popNum("m"), x = popNum("m"); moveTo(x, y); });
        for (const char *n : {"l", "L"}) op(n, [this] { const double y = popNum("L"), x = popNum("L"); lineTo(x, y); });
        for (const char *n : {"c", "C"}) op(n, [this] { const double y3 = popNum("c"), x3 = popNum("c"), y2 = popNum("c"), x2 = popNum("c"), y1 = popNum("c"), x1 = popNum("c"); curveTo(x1, y1, x2, y2, x3, y3); });
        for (const char *n : {"v", "V"}) op(n, [this] { const double y3 = popNum("v"), x3 = popNum("v"), y2 = popNum("v"), x2 = popNum("v"); needCurrent("v"); const QPointF cur = user(m_gs.current); curveTo(cur.x(), cur.y(), x2, y2, x3, y3); });
        for (const char *n : {"y", "Y"}) op(n, [this] { const double y3 = popNum("y"), x3 = popNum("y"), y1 = popNum("y"), x1 = popNum("y"); curveTo(x1, y1, x3, y3, x3, y3); });
        op("h", [this] { if (m_gs.hasCurrent) { m_gs.path.closeSubpath(); m_aiClosedContours.insert(m_gs.path.elementCount()-1); } });
        // H identifies an open clipping contour; h closes it. Illustrator
        // requires one of these markers before W even when paint follows.
        op("H", [] {});
        op("W", [this] { m_gs.aiClipMarked = true; });
        op("f", [this] { aiRender(true, false, true); });  op("F", [this] { aiRender(true, false, false); });
        op("s", [this] { aiRender(false, true, true); });  op("S", [this] { aiRender(false, true, false); });
        op("b", [this] { aiRender(true, true, true); });   op("B", [this] { aiRender(true, true, false); });
        op("n", [this] { aiRender(false, false, true); }); op("N", [this] { aiRender(false, false, false); });
        op("*u", [this] {
            if (m_aiCompound) unsupported("nested compound path");
            m_aiLastArtwork = m_aiSubpathTarget = -1; m_aiSubpathNames.clear();
            m_aiCompound = true; m_aiCompoundFill = m_aiCompoundStroke = false; m_aiPaintGradients = {}; m_aiClosedContours.clear(); m_gs.path = QPainterPath(); m_gs.hasCurrent = false;
        });
        op("*U", [this] { m_aiCompound = false; const QPainterPath p = m_gs.path; m_gs.path = QPainterPath(); m_gs.hasCurrent = false;
            aiPaintPath(p, m_aiCompoundFill, m_aiCompoundStroke);
            m_aiPaintGradients = {}; m_aiClosedContours.clear(); m_aiSubpathNames.clear(); m_aiSubpathTarget = -1; });
        op("*", [this] {
            const Value value=pop("*");
            const QByteArray render=value.type==Value::String ? value.bytes() : QByteArray();
            if(render.size()!=1 || !QByteArray("nNfFsSbB").contains(render)) unsupported("Illustrator guide render operator");
            // Legacy AI brackets guide geometry with two * records (AI7
            // section 6). Modern private artwork uses a single postfix *.
            // Toggling that postfix leaks guide state into all later paths.
            if(!m_aiModern && !m_aiGuide) { m_aiGuide=true; return; }
            if(m_aiCompound || m_gs.aiClipMarked) unsupported("Illustrator compound or clipping guide");
            m_aiGuide=false;
            const char operation=render[0];
            if(operation>='a' && operation<='z' && m_gs.hasCurrent) {
                m_gs.path.closeSubpath();m_aiClosedContours.insert(m_gs.path.elementCount()-1);
            }
            const QPainterPath path=m_gs.path;m_gs.path=QPainterPath();m_gs.hasCurrent=false;
            aiPaintPath(path,render=="f" || render=="F" || render=="b" || render=="B",
                render=="s" || render=="S" || render=="b" || render=="B",render);
            m_aiPaintGradients={};m_aiClosedContours.clear();m_aiSubpathNames.clear();m_aiSubpathTarget=-1;
        });
        op("Xt", [this] {
            const Value value=pop("Xt");
            const QByteArray hex=value.type==Value::String ? value.bytes() : QByteArray();
            if(m_aiTabletTarget<0 || m_gs.hasCurrent || !m_gs.path.isEmpty() || m_aiCompound
                || !m_ops.empty() || hex.isEmpty() || hex.size()>65536 || hex.size()%4)
                unsupported("Illustrator tablet profile");
            for(char c:hex)if(!((c>='0' && c<='9') || (c>='a' && c<='f') || (c>='A' && c<='F')))
                unsupported("Illustrator tablet profile encoding");
            // AITabletProfile stores (offset,value) pairs with hundredth
            // path offsets and eight-bit tablet values. Keep the exact bytes;
            // these samples do not replace an already painted path's style.
            const QByteArray samples=QByteArray::fromHex(hex);
            int previous=-1;
            for(qsizetype i=0;i<samples.size();i+=2) {
                const int offset=uchar(samples[i]);
                if(offset>100 || offset<previous)unsupported("Illustrator tablet profile offsets");
                previous=offset;
            }
            m_aiTabletData=hex;
        });
        op("XD", [this] {
            const Value channel=pop("XD");
            if(channel.type!=Value::Int || channel.i<0 || channel.i>=5 || !m_ops.empty()
                || m_aiTabletData.isEmpty() || !out().pathTabletData(m_aiTabletTarget,int(channel.i),m_aiTabletData))
                unsupported("Illustrator tablet profile target");
            m_aiTabletData.clear();
        });
        // attributes
        op("w", [this] { m_gs.pen.width = popNum("w"); });
        op("j", [this] { m_gs.pen.join = std::clamp(popInt("j"), 0, 2); });
        op("J", [this] { m_gs.pen.cap = std::clamp(popInt("J"), 0, 2); });
        op("M", [this] { m_gs.pen.miter = popNum("M"); });
        op("i", [this] { popNum("i"); });
        op("d", [this] { const double off = popNum("d"); const Value a = pop("d"); m_gs.pen.dash.clear(); for (int k = 0; k < a.arrLen; ++k) if (a.at(k).isNumber()) m_gs.pen.dash << a.at(k).number(); m_gs.pen.dashOffset = off; });
        op("XR", [this] { m_aiEvenOdd = popInt("XR") == 1; });
        op("A", [this] { const int value=popInt("A"); if(value<0 || value>1) unsupported("A artwork lock"); m_aiObjectLocked=value!=0; });
        op("Xw", [this] { const int value=popInt("Xw"); if(value<0 || value>1) unsupported("Xw artwork visibility"); m_aiObjectVisible=value==0; });
        for (const char *n : {"D", "Ap", "Ar", "Np", "AE", "Ae", "As"}) op(n, [this, n] { if (!m_ops.empty() && top().isNumber()) pop(n); });
        op("Xy", [this] {
            auto v = aiNumbers();
            // Keep the original group contract before the tolerant path
            // simplifies unsupported sequential appearances. It is committed
            // only if XW identifies the exact closed vector group below.
            QString postfixContext=QStringLiteral("");
            if (v.size()==5 && (v[2]==0 || v[2]==1) && (v[3]==0 || v[3]==1 || v[3]==2)
                && (v[2]!=0 || v[3]==1))
                postfixContext=PdfBlend::group({},v[2]!=0,v[3]==1);
            if (m_aiTolerant && v.size() == 5 && (v[2] != 0 || v[3] == 1)) {
                // Sequential appearances still need approximation; an exact
                // closed vector target can retain its group contract at XW.
                if (m_report) m_report->add("ai.group-knockout", "changed", 1, "Transparency groups",
                    "Some isolation and knockout settings outside explicit vector-group targets require approximate import.");
                v[2] = 0; if (v[3] == 1) v[3] = 0;
            }
            if (v.size() != 5 || !std::isfinite(v[0]) || !std::isfinite(v[1]) || v[0] < 0 || v[0] > 15 || v[1] < 0 || v[1] > 1 || v[2] != 0 || v[3] == 1) unsupported("Xy");
            static const char *blends[] = {"", "multiply", "screen", "overlay", "soft-light", "hard-light", "color-dodge", "color-burn", "darken", "lighten", "difference", "exclusion", "hue", "saturation", "color", "luminosity"};
            const QString blend = QLatin1String(blends[int(v[0])]);
            m_aiPostfixGroup=-1;
            // A vector group, mesh or text's Xy is only a possible postfix.
            // Commit it at the explicit empty XW 6 target, never at Xy itself.
            const int appearanceTarget=m_aiLastArtwork>=0 ? m_aiLastArtwork : m_aiNamedAppearanceTarget;
            const bool mesh=m_aiLastMeshArtwork>=0 && appearanceTarget==m_aiLastMeshArtwork;
            const bool text=m_aiLastTextArtwork>=0 && appearanceTarget==m_aiLastTextArtwork;
            const bool vectorGroup=m_aiLastGroup>=0 && m_aiLastGroupHasVectors && appearanceTarget==m_aiLastGroup;
            if (m_aiModern && (v[3]==0 || (v[3]==2 && (mesh || text))) && (mesh || text || vectorGroup) && !m_gs.hasCurrent && m_gs.path.isEmpty()) {
                m_aiPostfixGroup=appearanceTarget;
                m_aiPostfixParent=m_aiGroups.empty() ? -1 : m_aiGroups.back();
                m_aiPostfixLayer=m_aiLayers.empty() ? -1 : m_aiLayers.back();
                m_aiPostfixAlpha=v[1]; m_aiPostfixBlend=blend;
                m_aiPostfixContext=(vectorGroup || text) ? postfixContext : QString();
            }
            // XW identifies the target after Xy: a closed group (6) or
            // the currently open layer (7). Applying Xy immediately can
            // accidentally restyle an earlier group in another layer.
            if (v[3] == 2) { m_aiGroupAppearance=true; m_aiGroupAlpha=v[1]; m_aiGroupBlend=blend; m_aiGroupContext=postfixContext; }
            else {
                m_aiAlpha = v[1]; m_aiBlend = blend;
                // A cached effect can carry its appearance after its own
                // containing group closes. Keep the ordinary sequential paint
                // state above, and target only that closed raster group, or
                // the closed group around it: a text's cached effect nests the
                // raster one group deeper and blends that outer group. Art is
                // numbered in drawing order, so a raster numbered after the
                // group lies inside it. A neutral record
                // on an enclosing group changes nothing and is left alone.
                const bool rasterGroup=m_aiLastGroup==m_aiCachedRasterGroup;
                const bool enclosing=m_aiLastGroup>=0 && m_aiLastGroup<m_aiCachedRasterGroup
                    && (v[1]!=1 || !blend.isEmpty());
                if (v[3]==0 && m_aiCachedRaster && m_aiCachedRasterGroup>=0
                    && (rasterGroup || enclosing) && m_aiLastArtwork==m_aiLastGroup
                    && m_aiCachedRasterArtwork>m_aiLastGroup
                    && !m_gs.hasCurrent && m_gs.path.isEmpty()) {
                    m_aiGroupAppearance=true; m_aiGroupAlpha=v[1]; m_aiGroupBlend=blend; m_aiGroupContext=postfixContext;
                }
            }
        });
        op("Xd", [this] {
            const double second=popNum("Xd"), first=popNum("Xd");
            if (first==0 && second==0) return;
            // Native files end transformed fills/strokes with a
            // default-paint record, without artwork: Xd/Bb/[Bh]/Bg/BB/XW.
            // Linear and radial records differ. Validate the entire sequence
            // before accepting it; other appearance programs remain unsupported.
            const bool gradientFill=first==0 && second==1;
            const bool completedSubpath=m_aiCompound && !m_gs.hasCurrent && !m_gs.path.isEmpty();
            if (!m_aiModern || (first!=1 && !gradientFill) || (second!=0 && second!=1) || !m_ops.empty()
                || ((!m_gs.path.isEmpty() || m_aiCompound) && !completedSubpath) || m_aiGradientTarget>=0 || m_aiGroupAppearance)
                unsupported("Xd");
            // Adobe also emits these defaults between completed compound
            // contours. Keep the live compound paint separate from the preset.
            m_aiGradientPresetSaved=m_aiPaintGradients;
            m_aiGradientPreset=1; m_aiGradientPresetFill=gradientFill; m_aiGradientPresetRadial=gradientFill || second==0;
        });
        op("XW", [this] {
            const Value name = pop("XW"); const int kind = popInt("XW");
            const bool textPending=m_aiTextAppearancePending;m_aiTextAppearancePending=false;
            if (kind!=6 || !name.bytes().isEmpty()) m_aiNamedAppearanceTarget=-1;
            const int postfixGroup=m_aiPostfixGroup; m_aiPostfixGroup=-1;
            if (m_aiGradientPreset==1) {
                // A container's own default appearance: no art style, nothing painted.
                if (kind!=1 || !name.bytes().isEmpty() || !m_ops.empty()) unsupported("gradient preset target");
                m_aiGradientPreset=0; m_aiPaintGradients=m_aiGradientPresetSaved; m_aiGradientPresetSaved={}; return;
            } else if (m_aiGradientPreset) {
                if (m_aiGradientPreset!=4 || kind!=6 || !name.bytes().isEmpty() || !m_ops.empty()) unsupported("gradient preset target");
                m_aiGradientPreset=0; m_aiPaintGradients=m_aiGradientPresetSaved; m_aiGradientPresetSaved={}; return;
            }
            const int appearanceTarget=m_aiLastArtwork>=0 ? m_aiLastArtwork : m_aiNamedAppearanceTarget;
            if(kind==6 && name.bytes().isEmpty() && m_aiLastTextArtwork>=0 && appearanceTarget==m_aiLastTextArtwork
                && (textPending || postfixGroup==m_aiLastTextArtwork)
                && m_aiTextParent==(m_aiGroups.empty() ? -1 : m_aiGroups.back())
                && m_aiTextLayer==(m_aiLayers.empty() ? -1 : m_aiLayers.back())
                && !m_gs.hasCurrent && m_gs.path.isEmpty()) {
                // Xy state is shared: Illustrator can omit an unchanged Xy
                // before the next text's explicit XW target. Character paint
                // and this object appearance are distinct composition steps.
                const bool captured=postfixGroup==m_aiLastTextArtwork;
                out().textAppearance(m_aiLastTextArtwork,
                    captured ? m_aiPostfixAlpha : m_aiGroupAppearance ? m_aiGroupAlpha : m_aiAlpha,
                    captured ? m_aiPostfixBlend : m_aiGroupAppearance ? m_aiGroupBlend : m_aiBlend,
                    captured ? m_aiPostfixContext : m_aiGroupAppearance ? m_aiGroupContext : QStringLiteral(""));
                m_aiGroupAppearance=false;
            }
            if ((!m_aiGroupAppearance || postfixGroup==m_aiLastMeshArtwork) && kind==6 && name.bytes().isEmpty() && postfixGroup>=0
                && (postfixGroup==m_aiLastGroup || postfixGroup==m_aiLastMeshArtwork)
                && (postfixGroup==m_aiLastArtwork || postfixGroup==m_aiNamedAppearanceTarget)
                && m_aiPostfixParent==(m_aiGroups.empty() ? -1 : m_aiGroups.back())
                && m_aiPostfixLayer==(m_aiLayers.empty() ? -1 : m_aiLayers.back())
                && !m_gs.hasCurrent && m_gs.path.isEmpty()) {
                out().groupAppearance(postfixGroup,m_aiPostfixAlpha,m_aiPostfixBlend,m_aiPostfixContext);
                // Explicit (Xy kind 2) appearances can target a mesh too.
                // Do not subsequently apply that record to an earlier group.
                m_aiGroupAppearance=false;
            }
            if (m_aiGroupAppearance) {
                // A plug-in's cached raster may end with the neutral group
                // appearance. It needs no additional group transformation.
                const bool cachedIdentity=kind==1 && m_aiCachedRaster && m_aiGroupAlpha==1 && m_aiGroupBlend.isEmpty();
                if (!cachedIdentity) {
                    const int target=kind==7 && !m_aiLayers.empty() ? m_aiLayers.back() : (kind==6 || kind==9) ? m_aiLastGroup : -1;
                    if (target<0 || !name.bytes().isEmpty()) unsupported("XW appearance target");
                    out().groupAppearance(target,m_aiGroupAlpha,m_aiGroupBlend,m_aiGroupContext);
                }
                m_aiGroupAppearance=false;
            }
            if (kind==1 && m_aiNeutralTextStyles.contains(name.bytes()) && !m_aiCachedRaster) {
                if (m_report) m_report->add("ai.neutral-text-appearance","changed",1,{},
                    "A neutral Illustrator text appearance was reduced to its editable text and paint.");
                return;
            }
            if (!name.bytes().isEmpty() || (kind != 6 && kind != 7 && kind != 9 && kind != 0)) {
                if (m_aiTolerant && kind == 1 && !m_aiCachedRaster && !name.bytes().isEmpty()) {
                    // A graphic style on editing-only artwork: Illustrator has
                    // already drawn its expanded appearance as ordinary art.
                    if (m_report) m_report->add("ai.art-style", "changed", 1, "Graphic styles",
                        "Illustrator graphic styles are imported as their saved appearance; the live style settings are not retained.");
                    return;
                }
                if (!m_aiCachedRaster || kind != 1) unsupported("XW");
                if (m_report) m_report->add("ai.cached-appearance", "changed", 1, "Illustrator effect", "The saved raster appearance is preserved; its Adobe live effect cannot be edited.");
                m_aiCachedRaster = false;
                m_aiCachedRasterGroup = m_aiCachedRasterArtwork = -1;
            }
        });
        op("OVaiRectangularMesh", [this] { const auto data=pop("mesh data").bytes(); if (m_aiTolerant) aiCartesianMesh(data); else aiRectangularMesh(data); });
        op("OVaiForeignPdf", [this] {
            const Value bounds=pop(); const QByteArray pdf=pop().bytes();
            if (bounds.arrLen!=4 || m_aiCompound || m_gs.hasCurrent || !m_gs.path.isEmpty())
                unsupported("Illustrator foreign artwork state");
            QSizeF size; QString error;
            const auto symbol=PdfImport::toSymbol(pdf,out(),&size,&error,m_report);
            if (symbol.isEmpty()) throw std::runtime_error(error.toStdString());
            const QRectF box(QPointF(bounds.at(0).number(),bounds.at(1).number()),QPointF(bounds.at(2).number(),bounds.at(3).number()));
            if (size.isEmpty() || std::abs(box.width()-size.width())>std::max(.01,size.width()*1e-4)
                || std::abs(box.height()-size.height())>std::max(.01,size.height()*1e-4))
                unsupported("Illustrator foreign PDF bounds");
            if (m_aiGroupAppearance) {
                m_aiAlpha=m_aiGroupAlpha;m_aiBlend=m_aiGroupBlend;m_aiGroupAppearance=false;
            }
            m_aiLastGroup=m_aiLastArtwork=out().markPosition();m_aiLastArtworkLayer=false;m_aiLastGroupHasVectors=true;
            ++m_aiVectorPaints;
            const auto transform=QTransform::fromScale(box.width()/size.width(),box.height()/size.height())
                *QTransform::fromTranslate(box.x(),box.y())*m_gs.ctm;
            out().useSymbol(symbol,transform,m_aiAlpha,m_aiBlend,aiObjectAttributes());
            if (m_report) m_report->add("ai.foreign-artwork","changed",1,"Embedded PDF artwork",
                "The embedded PDF artwork was retained as editable objects inside its Illustrator container.");
        });
        op("OVaiTextDocument", [this] {
            const double y=popNum(), x=popNum(); const QByteArray bytes=pop().bytes();
            const QByteArray wrapped = "<<\n"+bytes+"\n>>"; Scanner scanner(wrapped);
            m_aiTextDocument = aiData(scanner,scanner.next()); m_aiRulerOrigin=QPointF(x,y);
            m_aiDeferredParagraphFailure.clear();
            // Cache the complete inactive-input contract even when paragraph
            // styles parse normally (including a tolerant paragraph read).
            m_aiUnusedPointInputs=aiKnownUnusedEffectParagraphs(m_aiTextDocument,true);
            try { aiReadParagraphResources(bytes); m_aiAllParagraphStyles=m_aiParagraphStyles; }
            catch (const PsUnsupported &failure) {
                if (failure.operation!="AI11 unsupported paragraph baseline pair") throw;
                if (!m_aiUnusedPointInputs && !aiKnownUnusedEffectParagraphs(m_aiTextDocument)) throw;
                m_aiParagraphStyles={}; m_aiDeferredParagraphFailure=failure.operation;
                m_aiOmittedUnusedTextStyles=true;
            }
        });
        op("OVaiExpandedBrush", [this] {
            const double alpha = popNum("OVaiExpandedBrush");
            if (!m_aiModern || !std::isfinite(alpha) || alpha < 0 || alpha > 1
                || m_aiGroups.empty() || !m_aiLastGroupHasVectors || m_aiLastGroup <= m_aiGroups.back()
                || m_aiLastArtwork != m_aiLastGroup || m_aiCachedRaster || m_aiGroupAppearance
                || m_aiCompound || m_gs.hasCurrent || !m_gs.path.isEmpty() || !m_ops.empty())
                unsupported("expanded calligraphic brush appearance");
            const int group = m_aiGroups.back();
            out().endGroup(group); m_aiGroups.pop_back(); m_aiGroupVectorStarts.remove(group);
            out().groupAppearance(group, alpha, {});
            m_aiLastGroup = m_aiLastArtwork = group; m_aiLastArtworkLayer = false;
            if (m_report) m_report->add("ai.expanded-calligraphic-brush", "changed", 1, "Calligraphic brushes",
                "The saved brush appearance is preserved as editable vector outlines; Illustrator brush settings are not retained.");
        });
        op("OVaiPluginResult", [this] { const auto name=pop("OVaiPluginResult").bytes();
            if (!m_aiTolerant) unsupported("Illustrator plug-in record");
            if (m_report) m_report->add("ai.plugin-result","changed",1,QString::fromLatin1(name),
                "The saved result of this Illustrator plug-in is imported as editable artwork; its live plug-in settings are not retained.");
        });
        op("OVaiNeutralTextStyle", [this] { m_aiNeutralTextStyles.insert(pop().bytes()); });
        op("OVaiUndoTextDocument", [this] { m_aiUndoTextBytes=pop().bytes(); });
        op("OVaiText", [this] {
            const int freeUndo=popInt(), frame=popInt(), story=popInt(); const auto path=pop().bytes();
            if (freeUndo<0 || freeUndo>1) unsupported("AI11 text document selector");
            m_aiLastArtwork=out().markArtwork();m_aiLastArtworkLayer=false;
            const auto retainTarget=[&] {
                m_aiLastArtwork=m_aiLastTextArtwork=out().markTextArtwork();
                m_aiTextParent=m_aiGroups.empty() ? -1 : m_aiGroups.back();
                m_aiTextLayer=m_aiLayers.empty() ? -1 : m_aiLayers.back();
                m_aiTextAppearancePending=m_aiLastTextArtwork>=0;
            };
            if (!freeUndo) { aiModernText(story,frame,path);retainTarget();return; }
            if (m_aiUndoTextBytes.isEmpty() || m_aiSymbolDefinition) unsupported("AI11 missing alternate text document");
            const Value primary=m_aiTextDocument; const auto primaryStyles=m_aiParagraphStyles;
            const auto deferred=m_aiDeferredParagraphFailure;
            const bool unusedPointInputs=m_aiUnusedPointInputs;m_aiUnusedPointInputs=false;
            if (!m_aiUndoTextDocument.dict) {
                const QByteArray wrapped="<<\n"+m_aiUndoTextBytes+"\n>>"; Scanner scanner(wrapped);
                m_aiUndoTextDocument=aiData(scanner,scanner.next());m_aiTextDocument=m_aiUndoTextDocument;
                aiReadParagraphResources(m_aiUndoTextBytes,true);
                const auto merged=ParagraphStyles::merge(m_aiAllParagraphStyles,m_aiParagraphStyles);
                if (!merged) unsupported("AI11 alternate paragraph resources");
                m_aiAllParagraphStyles=merged->table;
                for (auto &resource:m_aiParagraphStyles.resources) {
                    const auto *mapped=ParagraphStyles::find(merged->table,merged->resourceIds.value(resource.id));
                    if (!mapped) unsupported("AI11 alternate paragraph resource mapping");
                    resource=*mapped;
                }
                m_aiUndoParagraphStyles=m_aiParagraphStyles;
            }
            m_aiTextDocument=m_aiUndoTextDocument;m_aiParagraphStyles=m_aiUndoParagraphStyles;m_aiDeferredParagraphFailure.clear();
            aiModernText(story,frame,path);
            retainTarget();
            m_aiTextDocument=primary;m_aiParagraphStyles=primaryStyles;m_aiDeferredParagraphFailure=deferred;
            m_aiUnusedPointInputs=unusedPointInputs;
        });
        op("OVaiUnvalidatedEffectInput", [this] {
            if (m_aiUnusedPointInputs) unsupported("unvalidated Illustrator point effect input");
        });
        op("OVaiUnusedPointEffect", [this] {
            const int story=popInt("unused point story");
            const auto stories=aiKey(aiKey(m_aiTextDocument,"1"),"1");
            const int target=m_aiNamedAppearanceTarget;
            if (!m_aiUnusedPointInputs
                || story<0 || story>=stories.arrLen || !m_aiCachedRaster
                || target<0 || target!=m_aiLastGroup || m_aiCachedRasterGroup<=target || m_aiCachedRasterArtwork<=target
                || m_aiLastArtwork>=0 || m_aiCompound || m_aiGroupAppearance
                || m_gs.hasCurrent || !m_gs.path.isEmpty() || !m_ops.empty())
                unsupported("unused Illustrator point effect input target");
            // This is metadata for an already painted effect cache, not a
            // request to draw its source story as additional visible text.
            if (m_report) m_report->add("ai.inactive-effect-text", "changed", 1, "Illustrator effect input",
                "The saved effect appearance is retained. Its inactive source text and live effect editing are not retained.");
            m_aiNamedAppearanceTarget=-1;
        });
        op("OVaiUnusedEffectName", [this] { pop("OVaiUnusedEffectName");
            // A fully commented area-text input has no visible artwork to
            // name. Admit its metadata only inside the exact saved raster
            // effect whose unsupported text definitions were left inactive.
            if (!m_aiOmittedUnusedTextStyles || m_aiDeferredParagraphFailure.isEmpty() || !m_aiCachedRaster
                || m_aiCachedRasterGroup<0 || m_aiCachedRasterArtwork<=m_aiCachedRasterGroup
                || m_aiLastArtwork>=0 || m_aiCompound || m_aiGroupAppearance
                || m_gs.hasCurrent || !m_gs.path.isEmpty() || !m_ops.empty())
                unsupported("unused Illustrator effect input target");
        });
        op("OVaiName", [this] { const auto name=pop().bytes();
            if (m_aiCompound) {
                if (m_aiSubpathTarget < 0 || m_gs.hasCurrent) unsupported("named Illustrator subpath target");
                m_aiSubpathNames.insert(m_aiSubpathTarget, QString::fromUtf8(name));
                m_aiSubpathTarget = -1; return;
            }
            // A name left over from editing-only (%_) artwork has no target;
            // a tolerant read drops it, as names never change the drawing.
            if(m_aiLastArtwork<0 && m_aiTolerant) return;
            if(m_aiLastArtwork<0)unsupported("named Illustrator artwork target");
            // XMLUID is the final artwork name, including for layers whose
            // earlier Ln label can differ (or use legacy encoded bytes).
            const bool named=out().nameArtwork(m_aiLastArtwork,QString::fromUtf8(name));
            if(!named && !m_aiTolerant)unsupported("empty named Illustrator artwork");
            m_aiNamedMaskTarget=named && !m_aiLastArtworkLayer ? m_aiLastArtwork : -1;
            m_aiNamedAppearanceTarget=m_aiNamedMaskTarget;
            m_aiLastArtwork=-1;m_aiRasterTerminator=false; });
        op("OVaiPaintStyle", [this] {
            const QByteArray program=pop().bytes(), name=pop().bytes();
            SvgBuilder child=out().child(); Interp parser(child,program,m_report,true);
            parser.setModernIllustrator(m_aiCmyk,m_aiCmykProfile,m_aiRgbProfile);
            parser.m_aiLenient=false;
            parser.m_aiColors=m_aiColors; parser.m_aiCmykSpace=m_aiCmykSpace;
            parser.m_aiRgbColors=m_aiRgbColors; parser.m_aiRgbSpace=m_aiRgbSpace; parser.m_aiInkDefinitions=m_aiInkDefinitions;
            QString error; if (!parser.run(&error)) return;
            Paint paint=parser.m_gs.fillInk; if (paint.kind!=Paint::Color) return; paint.overprint=parser.m_gs.fillOverprint;
            if (parser.m_gs.hasInks) { const auto &v=parser.m_gs.inks; paint.pdfSource=parser.aiCmykSource(v[0],v[1],v[2],v[3]); }
            out().addDefinitions(child.defs());out().mergeColors(child);
            m_aiColors=parser.m_aiColors; m_aiCmykSpace=parser.m_aiCmykSpace;
            m_aiRgbColors=parser.m_aiRgbColors; m_aiRgbSpace=parser.m_aiRgbSpace; m_aiInkDefinitions=parser.m_aiInkDefinitions;
            if (!paint.global.isEmpty() && !PdfBlend::processBase(paint,nullptr,nullptr,nullptr)) out().addSpot(paint.global,paint.color);
            m_aiPaintStyles.insert(QString::fromUtf8(name),paint);
        });
        op("OVaiSymbol", [this] { const QByteArray code=pop().bytes(), name=pop().bytes(); m_aiSymbols.insert(name,std::make_shared<AiSymbol>(AiSymbol{code,{}})); });
        op("OVaiInstance", [this] {
            const Value matrix=pop(); const QByteArray name=pop().bytes();
            if (!m_aiSymbols.contains(name) || matrix.arrLen!=6) unsupported("SymbolInstance");
            AiSymbol &symbol=*m_aiSymbols[name];
            if (symbol.id.isEmpty()) {
                if (symbol.reading) unsupported("Cyclic SymbolInstance");
                symbol.reading=true;
                struct Reading { AiSymbol &symbol; ~Reading(){symbol.reading=false;} } reading{symbol};
                ReadBudget::NodeScope depth;
                SvgBuilder child=out().child(); Interp parser(child,symbol.program,m_report,true); parser.setModernIllustrator(m_aiCmyk,m_aiCmykProfile,m_aiRgbProfile); parser.setTolerant(m_aiTolerant);
                parser.m_aiGradients=m_aiGradients; parser.m_aiSymbols=m_aiSymbols;
                parser.m_aiTextDocument=m_aiTextDocument; parser.m_aiRulerOrigin=m_aiRulerOrigin;
                parser.m_aiFontProvider=m_aiFontProvider; parser.m_aiEmbeddedFonts=m_aiEmbeddedFonts;parser.m_aiFontResources=m_aiFontResources;
                parser.m_aiFontAliases=m_aiFontAliases;parser.m_aiFontEncodings=m_aiFontEncodings;parser.m_aiLegacyFonts=m_aiLegacyFonts;
                parser.m_aiParagraphStyles=m_aiParagraphStyles; parser.m_aiAllParagraphStyles=m_aiAllParagraphStyles;
                parser.m_aiUndoTextBytes=m_aiUndoTextBytes; parser.m_aiNeutralTextStyles=m_aiNeutralTextStyles;
                parser.m_aiDeferredParagraphFailure=m_aiDeferredParagraphFailure;
                parser.m_aiOmittedUnusedTextStyles=m_aiOmittedUnusedTextStyles;
                parser.m_aiUnusedPointInputs=m_aiUnusedPointInputs;
                parser.m_aiPaintStyles=m_aiPaintStyles;
                parser.m_aiSymbolOrigin=m_aiSymbolOrigin; parser.m_aiSymbolDefinition=true;
                QString error; if (!parser.run(&error)) throw std::runtime_error(error.toStdString());
                symbol.id=out().addSymbol(child.fragment(),child.defs(),QString::fromUtf8(name));out().mergeColors(child);
            }
            QTransform transform(matrix.at(0).number(),matrix.at(1).number(),matrix.at(2).number(),matrix.at(3).number(),matrix.at(4).number(),matrix.at(5).number());
            if (m_aiSymbolDefinition) transform*=QTransform(1,0,0,-1,m_aiSymbolOrigin.x(),m_aiSymbolOrigin.y());
            // Names, flags and postfix XW appearance belong to the instance.
            // A wrapper would change Illustrator's editable hierarchy.
            m_aiLastGroup=out().markPosition();
            out().useSymbol(symbol.id,transform,1,{},SvgBuilder::objectAttributes(m_aiObjectVisible,m_aiObjectLocked));
            m_aiLastArtwork=m_aiLastGroup;m_aiLastArtworkLayer=false;
        });
        op("OVaiOpacityMask", [this] {
            const bool disabled=pop().i, inverted=pop().i, clipping=pop().i; const QByteArray code=pop().bytes();
            const int target=m_aiLastArtwork>=0 && !m_aiLastArtworkLayer ? m_aiLastArtwork : m_aiNamedMaskTarget;
            m_aiNamedMaskTarget=-1;
            if (disabled) return;
            if (target<0) unsupported("Illustrator opacity mask target");
            ReadBudget::NodeScope depth;
            // Illustrator's luminosity mask: the mask artwork over a black
            // (clipping) or white backdrop, its luminance inverted on request,
            // all in the artwork's own gamma-encoded values as in its PDF copy.
            SvgBuilder content=out().child();
            const int group=content.beginGroup({},{},1,{},false,true,false,{},false,
                QStringLiteral(" omavector:pdf-group=\"%1\"").arg(PdfBlend::group(QStringLiteral("gray"),false,false)));
            Interp parser(content,code,m_report,true); parser.setModernIllustrator(m_aiCmyk,m_aiCmykProfile,m_aiRgbProfile); parser.setTolerant(m_aiTolerant);
            parser.m_aiGradients=m_aiGradients; parser.m_aiSymbols=m_aiSymbols; parser.m_aiRulerOrigin=m_aiRulerOrigin;
            parser.m_aiPaintStyles=m_aiPaintStyles; parser.m_gs.ctm=m_gs.ctm;
            parser.m_aiFontProvider=m_aiFontProvider;parser.m_aiEmbeddedFonts=m_aiEmbeddedFonts;parser.m_aiFontResources=m_aiFontResources;
            parser.m_aiFontAliases=m_aiFontAliases;parser.m_aiFontEncodings=m_aiFontEncodings;parser.m_aiLegacyFonts=m_aiLegacyFonts;
            QString error; if (!parser.run(&error)) throw std::runtime_error(error.toStdString());
            content.endGroup(group);
            const qreal backdrop=clipping ? 0 : 1;
            const QString source=QString::fromLatin1(QJsonDocument(QJsonObject{{"v",1},{"space","gray"},{"backdrop",QJsonArray{backdrop,0,0,0}}})
                .toJson(QJsonDocument::Compact).toBase64());
            const QRectF canvas(-65536,-65536,131072,131072);
            const QString mask=out().addMask(content,canvas,false,backdrop,inverted ? QList<qreal>{1,0} : QList<qreal>{},source);
            out().groupMask(target,mask);
        });
        op("O", [this] { m_gs.fillOverprint = popInt("O") != 0; });
        op("R", [this] { m_gs.strokeOverprint = popInt("R") != 0; });
        op("XT", [this] { pop("XT"); pop("XT"); });
        // colour
        op("g", [this] { const double g = popNum("g"); aiSetFill(aiRgb(g, g, g));m_gs.aiFillChannels=1;m_gs.aiFillComponents={g,0,0,0}; });
        op("G", [this] { const double g = popNum("G"); aiSetStroke(aiRgb(g, g, g)); });
        op("k", [this] { const double k = popNum("k"), y = popNum("k"), m = popNum("k"), c = popNum("k"); aiSetFillInks(c, m, y, k); });
        op("K", [this] { const double k = popNum("K"), y = popNum("K"), m = popNum("K"), c = popNum("K"); aiSetStrokeInks(c, m, y, k); });
        // Xa/XA select the RGB operands. The preceding CMYK alternate must
        // not turn neutral RGB colours into press-ink previews on reopening.
        // Actual process inks use k/K and retain their source components.
        auto rgbSpec = [this](const char *n) {
            const double b = popNum(n), g = popNum(n), r = popNum(n);
            for (int i = 0; i < 4 && !m_ops.empty() && top().isNumber(); ++i) popNum(n);
            return std::array<double,3>{r,g,b};
        };
        op("Xa", [this, rgbSpec] { const auto c=rgbSpec("Xa"); aiSetRgb(c[0],c[1],c[2],false); });
        op("XA", [this, rgbSpec] { const auto c=rgbSpec("XA"); aiSetRgb(c[0],c[1],c[2],true); });
        op("x", [this] { aiCustomColor("x", false, false); });
        op("X", [this] { aiCustomColor("X", true, false); });
        op("Xx", [this] { aiCustomColor("Xx", false, true); });
        op("XX", [this] { aiCustomColor("XX", true, true); });
        auto globalProcess = [this](const char *op, bool stroke) {
            const Paint paint=aiProcessColor(op);
            if(stroke){aiSetStroke(paint.inkColor());m_gs.strokeInk=paint;}
            else {
                aiSetFill(paint.inkColor());m_gs.fillInk=paint;PdfBlend::Components base{};QString space;int channels=0;
                if(!PdfBlend::processBase(paint,&base,&space,&channels))unsupported("global process colour source");
                m_gs.aiFillChannels=channels;for(int i=0;i<channels;++i)m_gs.aiFillComponents[i]=channels==3?1-(1-base[i])*paint.inkTint:base[i]*paint.inkTint;
            }
        };
        op("Xk", [globalProcess] { globalProcess("Xk", false); });
        op("XK", [globalProcess] { globalProcess("XK", true); });
        for (const char *n : {"p", "P", "E", "XF", "Mb", "Md", "MB", "`", "~", "@", "&"}) op(n, [this, n] { unsupported(n); });
        op("XG", [this] { pop("XG"); pop("XG"); m_aiRasterTintChannels=0; });   // the link of an embedded image; a linked-only image (XF) is not readable
        // groups, masks and layers
        op("u", [this] {
            // Native symbol programs have one outer container. Remember its
            // role so a later export does not add another group around it.
            const bool symbolRoot=m_aiSymbolDefinition && m_aiGroups.empty() && m_aiClipGroups.empty() && out().isEmpty();
            m_aiLastArtwork=-1;
            m_aiGroups.push_back(out().beginGroup({}, {},1,{},false,m_aiObjectVisible,m_aiObjectLocked,{},false,
                symbolRoot ? QStringLiteral(" omavector:ai-symbol-root=\"true\"") : QString()));
            m_aiGroupVectorStarts.insert(m_aiGroups.back(), m_aiVectorPaints);
        });
        op("U", [this] { if (!m_aiGroups.empty()) { m_aiLastGroup = m_aiGroups.back();
            m_aiCapsClosedGroup=m_aiLastGroup;m_aiCapsClosedRuns=m_aiCapsRuns.take(m_aiLastGroup);
            if(m_aiCapsOverflow.remove(m_aiLastGroup))m_aiCapsClosedRuns.clear();
            m_aiLastGroupHasVectors = m_aiGroupVectorStarts.contains(m_aiLastGroup)
                && m_aiVectorPaints > m_aiGroupVectorStarts.value(m_aiLastGroup);
            m_aiGroupVectorStarts.remove(m_aiLastGroup);
            out().endGroup(m_aiLastGroup, m_aiModern); m_aiLastArtwork=m_aiLastGroup;m_aiLastArtworkLayer=false; m_aiGroups.pop_back(); } });
        op("*w", [this] { m_aiGroups.push_back(out().beginGroup({}, {},1,{},false,m_aiObjectVisible,m_aiObjectLocked)); m_aiGroupVectorStarts.insert(m_aiGroups.back(), m_aiVectorPaints); });
        op("*W", [this] { if (!m_aiGroups.empty()) { out().endGroup(m_aiGroups.back()); m_aiGroupVectorStarts.remove(m_aiGroups.back()); m_aiGroups.pop_back(); } });
        op("q", [this] { m_aiLastArtwork=-1; gsave(); m_gs.aiClipMarked = false; if (m_aiModern) m_aiClipGroups.push_back({out().beginGroup({}, {},1,{},false,m_aiObjectVisible,m_aiObjectLocked)}); });
        op("Q", [this] { if (m_aiModern && !m_aiClipGroups.empty()) {
            // Clipped artwork receives the same postfix Xy/XW appearance as
            // an ordinary U group. Keep that target instead of an older group.
            const auto clip=m_aiClipGroups.back();
            if(clip.start>=0 && !out().linkClipArtwork(clip.group,clip.start,clip.end,clip.evenOdd,clip.paintBelow,clip.splitPaint))unsupported("Illustrator clipping path scope");
            m_aiLastGroup=clip.group; out().endGroup(m_aiLastGroup);m_aiLastArtwork=m_aiLastGroup;m_aiLastArtworkLayer=false; m_aiClipGroups.pop_back();
        }
            if(m_aiModern) {
                // Adobe's artwork stream carries paint settings across Q.
                // A later sibling can omit an unchanged width, cap or dash.
                // Restore the clipping/coordinate scope, retaining that
                // sequential artwork state; real PostScript grestore keeps
                // its usual full graphics-state semantics.
                GState artwork=m_gs;
                grestore();
                artwork.ctm=m_gs.ctm;artwork.clips=std::move(m_gs.clips);
                artwork.openGroups=m_gs.openGroups;artwork.aiClipMarked=m_gs.aiClipMarked;
                m_gs=std::move(artwork);
            } else grestore();
        });
        op("Lb", [this] { const auto v = aiNumbers(); const bool visible = v.empty() || v[0] != 0; const bool locked = v.size() > 2 && v[2] == 0;
            const QString attributes=v.size()>3 && v[3]==0 ? QStringLiteral(" omavector:nonprinting=\"true\"") : QString();
            m_aiLayers.push_back(out().beginGroup(QString(), {}, 1, {}, true, visible, locked, {}, false, attributes));m_aiLastArtwork=m_aiLayers.back();m_aiLastArtworkLayer=true; });
        op("Ln", [this] { const Value s = pop("Ln"); if (!m_aiLayers.empty()) out().renameGroup(m_aiLayers.back(), m_aiModern ? illustratorArtworkName(s.bytes(),false) : QString::fromLatin1(s.bytes())); });
        op("LB", [this] { if (!m_aiLayers.empty()) { m_aiLastArtwork=m_aiLayers.back();m_aiLastArtworkLayer=true;out().endGroup(m_aiLayers.back()); m_aiLayers.pop_back(); } });
        // gradients
        op("Bn", [this] { pop("Bn"); });
        op("Bd", [this] { popInt("Bd"); const int type = popInt("Bd"); const Value name = pop("Bd"); m_aiGradName = name.keyString(); m_aiGradType = type; m_aiStops.clear();m_aiRamps.clear(); });
        auto stop = [this] {
            const double ramp = popNum("Bs"), midpoint=popNum("Bs"); const int style = popInt("Bs"); const AiColour c = aiColorSpec(style);
            for (AiStop &s : m_aiStops) if (std::abs(s.ramp - ramp) < 1e-6) {
                // Modern Bs supplies the named process paint after BS's
                // printable fallback at the same ramp point.
                if (m_aiModern && !c.process.isEmpty()) { s.color=c; s.midpoint=midpoint; }
                return;
            }
            m_aiStops.push_back({ramp,c,midpoint});
        };
        op("Bs", stop); op("BS", stop);
        op("Br", [this] {
            // Br's image ramps can supply the document-colour conversion of
            // a grayscale stop, whose gray working profile is not embedded.
            // Constant channels are integers instead of byte strings (AI7,
            // section 3.5.2). Retain only the two endpoints, not the raster ramp.
            std::vector<Value> values;
            while (!m_ops.empty() && top().type != Value::Mark) values.push_back(pop("Br"));
            AiRamp ramp;
            if (!values.empty() && values.front().type==Value::Int) {
                ramp.type=int(values.front().i);
                for (auto it=values.rbegin();it!=values.rend()-1;++it) {
                    QByteArray endpoints;
                    if (it->type==Value::String && !it->bytes().isEmpty()) {
                        const auto bytes=it->bytes();endpoints.append(bytes.front());endpoints.append(bytes.back());
                    } else if (it->type==Value::Int && it->i>=0 && it->i<=255) endpoints=QByteArray(2,char(it->i));
                    ramp.channels.push_back(endpoints);
                }
            }
            if (m_aiRamps.size()>=4096) unsupported("Br gradient ramp limit");
            m_aiRamps.push_back(std::move(ramp));
        });
        op("BD", [this] {
            m_ops.clear();
            // Ramps follow the authored stop order; each runs from the lower
            // offset to the higher one. Only accept complete RGB ramps whose
            // ordinary endpoints agree with the authored colours and whose
            // shared grayscale endpoints agree with each other. A stale or
            // unsupported imaging table must never replace editing colours.
            if (m_aiModern && !m_aiCmyk && m_aiStops.size()>1 && m_aiRamps.size()+1==m_aiStops.size()
                && std::any_of(m_aiStops.begin(),m_aiStops.end(),[](const AiStop &s){return s.color.gray>=0;})) {
                std::vector<PdfBlend::Components> converted(m_aiStops.size());
                std::vector<bool> assigned(m_aiStops.size(),false);bool valid=true;
                for (size_t i=0;valid && i<m_aiRamps.size();++i) {
                    const auto &ramp=m_aiRamps[i];
                    if (ramp.type!=4 || ramp.channels.size()!=7
                        || !std::all_of(ramp.channels.begin(),ramp.channels.end(),[](const QByteArray &c){return c.size()==2;})) {valid=false;break;}
                    const bool ascending=m_aiStops[i].ramp<m_aiStops[i+1].ramp;
                    for (int end=0;end<2;++end) {
                        const size_t index=i+end;const auto &color=m_aiStops[index].color;
                        const int endpoint=ascending ? end : 1-end;
                        if (color.space!=m_aiRgbSpace || !color.spot.isEmpty() || !color.process.isEmpty()) {valid=false;break;}
                        for (int c=0;c<3;++c) {
                            const double component=uchar(ramp.channels[c+4][endpoint])/255.;
                            if ((assigned[index] && std::abs(converted[index][c]-component)>1e-10)
                                || (color.gray<0 && std::abs(color.components[c]-component)>1./255.+1e-9)) valid=false;
                            converted[index][c]=component;
                        }
                        assigned[index]=true;
                    }
                }
                if (valid) for (size_t i=0;i<m_aiStops.size();++i) if (m_aiStops[i].color.gray>=0) {
                    auto &color=m_aiStops[i].color;const double alpha=color.preview.alphaF();
                    color.components=converted[i];color.preview=aiRgb(converted[i][0],converted[i][1],converted[i][2]);color.preview.setAlphaF(alpha);
                }
            }
            std::stable_sort(m_aiStops.begin(), m_aiStops.end(), [](const AiStop &a, const AiStop &b) { return a.ramp < b.ramp; });
            AiGradient g; g.radial = m_aiGradType == 1;
            QList<PdfBlend::Components> originals; QList<QColor> previews; QList<double> tints; QJsonArray authoringStops;
            const QString space=m_aiStops.empty() ? QString() : m_aiStops.front().color.space;
            const QString spot=m_aiStops.empty() ? QString() : m_aiStops.front().color.spot;
            const bool retained=std::all_of(m_aiStops.begin(),m_aiStops.end(),[&](const AiStop &s){return s.color.space==space && s.color.spot==spot;});
            // ICC conversion is nonlinear. Sample the original colour ramp,
            // retaining a source tuple for every editable preview stop.
            bool midpoints=false;
            for (size_t i=0; i<m_aiStops.size(); ++i) {
                authoringStops.append(g.stops.size());
                const auto &a=m_aiStops[i]; const auto &b=m_aiStops[std::min(i+1,m_aiStops.size()-1)];
                // The last stop has no following interval. Unsupported
                // unused setup gradients must not block unrelated artwork.
                // A stop's Midpoint bends the ramp to its next stop
                // (PdfBlend::gradientMidpointExponent); the sampled preview
                // stops follow the bend, and the authored value travels with
                // the source so the AI copy writes it back. Mixed colour
                // spaces and spot ramps keep their straight-line model.
                const double exponent=i+1<m_aiStops.size() ? PdfBlend::gradientMidpointExponent(a.midpoint) : 1;
                if (exponent!=1) {
                    if (exponent<=0 || !retained || !spot.isEmpty()) g.unsupportedMidpoint=true;
                    midpoints=true;
                }
                int count=retained && i+1<m_aiStops.size() ? std::clamp(int(std::ceil((b.ramp-a.ramp)*2.56)),1,256) : 1;
                if (exponent!=1 && retained) count=std::max(count,32);
                for (int j=0; j<count; ++j) {
                    const double t=double(j)/count, u=PdfBlend::gradientMidpointMix(t,exponent,PdfBlend::gradientMidpointReversed(a.midpoint)); PdfBlend::Components components{};
                    for (int channel=0; channel<4; ++channel) components[channel]=a.color.components[channel]*(1-u)+b.color.components[channel]*u;
                    QColor preview=a.color.preview;
                    if (retained && j) preview=space==m_aiCmykSpace ? aiCmyk(components[0],components[1],components[2],components[3]) : aiRgb(components[0],components[1],components[2]);
                    preview.setAlphaF(a.color.preview.alphaF()*(1-u)+b.color.preview.alphaF()*u);
                    g.stops.append({std::clamp((a.ramp+(b.ramp-a.ramp)*t)/100.,0.,1.),preview});
                    originals.append(components); previews.append(preview); tints.append(a.color.tint*(1-u)+b.color.tint*u);
                    if (g.stops.size()>4096) unsupported("Bs gradient stop limit");
                }
            }
            if (retained) {
                g.source=PdfBlend::source(space,originals,previews,1,true,spot,spot.isEmpty() ? QList<double>() : tints);
                // Preview sampling must not turn a three-stop Illustrator
                // gradient into hundreds of authoring stops on the way back.
                auto source=QJsonDocument::fromJson(QByteArray::fromBase64(g.source.toLatin1())).object();
                source["aiStops"]=authoringStops;
                if (std::any_of(m_aiStops.begin(),m_aiStops.end(),[](const AiStop &s){return s.color.gray>=0;})) {
                    QJsonArray grays;for (const auto &stop:m_aiStops) grays.append(stop.color.gray>=0 ? QJsonValue(stop.color.gray) : QJsonValue());
                    source["aiGrayStops"]=grays;
                }
                if (midpoints) { QJsonArray values; for (const auto &stop:m_aiStops) values.append(stop.midpoint); source["aiMidpoints"]=values; }
                // Process ramps are reconstructed from original components.
                // Keep their preview snapshots at the same precision as the
                // importer, so an editable native round trip does not quantize
                // the gradient before compositing in its CMYK profile.
                if (spot.isEmpty()) {
                    auto samples=source.value("samples").toArray();
                    for (int i=0;i<samples.size();++i) {
                        auto row=samples[i].toArray();const auto rgb=previews[i].rgba64();
                        row[0]=QStringLiteral("#%1%2%3").arg(rgb.red(),4,16,QLatin1Char('0'))
                            .arg(rgb.green(),4,16,QLatin1Char('0')).arg(rgb.blue(),4,16,QLatin1Char('0'));
                        samples[i]=row;
                    }
                    source["samples"]=samples;
                }
                QJsonArray processStops;bool hasProcess=false;
                for(const auto &stop:m_aiStops) {
                    QJsonObject entry;
                    if(!stop.color.process.isEmpty()) {
                        QJsonArray base;for(double value:stop.color.processBase)base.append(value);
                        entry={{"name",stop.color.process},{"base",base},{"channels",stop.color.processChannels},{"tint",stop.color.tint}};hasProcess=true;
                    }
                    processStops.append(entry);
                }
                if(hasProcess)source["aiProcessStops"]=processStops;
                g.source=QString::fromLatin1(QJsonDocument(source).toJson(QJsonDocument::Compact).toBase64());
            }
            else {
                g.mixedColours=true;
                const bool commonSpace=std::all_of(m_aiStops.begin(),m_aiStops.end(),[&](const AiStop &stop){return stop.color.space==space;});
                if (commonSpace) {
                    PdfBlend::Colors fallback;
                    const auto *colors=space==m_aiCmykSpace && m_aiColors ? m_aiColors.get()
                        : space==m_aiRgbSpace && m_aiRgbColors ? m_aiRgbColors.get() : &fallback;
                    PdfBlend::InkGradient recipe; recipe.space=space; QStringList names; bool consistent=true;
                    for (const auto &authored:m_aiStops) if (!authored.color.spot.isEmpty()) {
                        const auto &color=authored.color; const int existing=names.indexOf(color.spot);
                        if (existing<0) { names.append(color.spot); recipe.inks.append({color.spot,color.spotBase}); }
                        else consistent &= recipe.inks[existing].base==color.spotBase;
                    }
                    const int channels=colors->channels(space);
                    for (const auto &authored:m_aiStops) {
                        const auto &color=authored.color; PdfBlend::SourceInkStop stop;
                        stop.offset=std::clamp(authored.ramp/100.,0.,1.); stop.color=color.preview;
                        stop.inks.resize(names.size()); stop.process=color.components;
                        if (!color.spot.isEmpty()) {
                            stop.name=color.spot; stop.spot=true; stop.base=color.spotBase; stop.tint=color.tint;
                            stop.process=channels==3 ? PdfBlend::Components{1,1,1,0} : PdfBlend::Components{};
                            stop.inks[names.indexOf(color.spot)]=color.tint;
                        } else if (!color.process.isEmpty()) {
                            stop.name=color.process; stop.base=color.processBase; stop.tint=color.tint;
                        }
                        recipe.stops.append(stop);
                    }
                    Paint mixed=Paint::linear(Qt::black,Qt::white); mixed.interpolation=QStringLiteral("sRGB");
                    if (consistent && PdfBlend::setInkGradient(mixed,recipe,*colors)) {
                        g.stops.clear(); for (const auto &stop:mixed.stops) g.stops.append({stop.offset,stop.color});
                        g.source=mixed.pdfSource; g.mixedColours=false;
                    }
                }
            }
            if (g.stops.size() >= 2) m_aiGradients.insert(m_aiGradName, g);
            m_aiStops.clear();
        });
        op("Bb", [this] {
            const int target = !m_ops.empty() && top().isNumber() ? popInt("Bb") : 0;
            if (target<0 || target>1 || (!m_aiModern && target) || m_aiGradientTarget>=0) unsupported("Bb paint target");
            if (m_aiGradientPreset) { if (target!=(m_aiGradientPresetFill ? 0 : 1)) unsupported("gradient preset paint"); m_aiGradientPreset=m_aiGradientPresetRadial ? 5 : 2; }
            m_aiGradientTarget=target; m_aiPaintGradients[target]={};
        });
        op("BB", [this] {
            const int terminal=popInt("BB");
            if (m_aiGradientPreset) { if (terminal!=(m_aiGradientPresetFill ? 0 : 1)) unsupported("gradient preset terminator"); m_aiGradientPreset=4; }
            m_aiGradientTarget = -1;
        });
        op("Bh", [this] {
            if (m_aiGradientTarget<0) unsupported("Bh outside gradient");
            auto &m_aiGrad=m_aiPaintGradients[m_aiGradientTarget];
            m_aiGrad.hlength = popNum("Bh"); m_aiGrad.hangle = popNum("Bh"); const double y=popNum("Bh"), x=popNum("Bh"); m_aiGrad.highlight = true;
            if (m_aiGradientPreset) {
                if (x!=0 || y!=0 || !std::isfinite(m_aiGrad.hlength) || m_aiGrad.hlength<0 || m_aiGrad.hlength>1
                    || !std::isfinite(m_aiGrad.hangle) || !m_ops.empty()) unsupported("gradient preset highlight");
                m_aiGradientPreset=2;
            }
        });
        op("Bg", [this] {
            if (m_aiGradientTarget<0) unsupported("Bg outside gradient");
            auto &m_aiGrad=m_aiPaintGradients[m_aiGradientTarget];
            const auto v=aiNumbers();
            if (v.size()!=10 && v.size()!=11) unsupported("Bg operands");
            m_aiGrad.aspect=v.size()==11 ? v[10] : 1;
            if(!std::isfinite(m_aiGrad.aspect) || m_aiGrad.aspect<=0)unsupported("Bg radial aspect");
            m_aiGrad.matrix = QTransform(v[4],v[5],v[6],v[7],v[8],v[9]);
            m_aiGrad.length=v[3]; m_aiGrad.angle=v[2]; m_aiGrad.y=v[1]; m_aiGrad.x=v[0];
            m_aiGrad.name = pop("Bg").keyString(); const int kind=popInt("Bg"); m_aiGrad.kind=kind;
            if (m_aiGradientPreset) { if (kind!=2 || !m_aiGradients.contains(m_aiGrad.name) || m_aiGradients.value(m_aiGrad.name).radial!=m_aiGradientPresetRadial) unsupported("gradient preset definition"); m_aiGradientPreset=3; }
            m_aiGrad.active = true;
        });
        op("Bm", [this] {
            const double f=popNum("Bm"),e=popNum("Bm"),d=popNum("Bm"),c=popNum("Bm"),b=popNum("Bm"),a=popNum("Bm");
            if (m_aiModern && m_aiGradientTarget>=0) {
                auto &gradient=m_aiPaintGradients[m_aiGradientTarget];gradient.paintMatrix=aiSymbolPlacement(QTransform(a,b,c,d,e,f));gradient.hasPaintMatrix=true;++gradient.paintMatrixCount;
                if (!gradient.paintMatrix.isInvertible()) unsupported("Bm gradient transform");
            }
        });
        op("Xm", [this] {
            const double f=popNum("Xm"),e=popNum("Xm"),d=popNum("Xm"),c=popNum("Xm"),b=popNum("Xm"),a=popNum("Xm");
            if (m_aiModern && m_aiGradientTarget>=0) {
                auto &gradient=m_aiPaintGradients[m_aiGradientTarget];
                gradient.wholePaintMatrix=aiSymbolPlacement(QTransform(a,b,c,d,e,f));
                gradient.hasWholePaintMatrix=gradient.wholePaintMatrix.isInvertible();
            }
        });
        op("Bc", [this] { for (int i = 0; i < 6; ++i) popNum("Bc"); });
        // palette (normally skipped with its section)
        op("Pb", [this] { pop("Pb"); pop("Pb"); }); for (const char *n : {"PB", "Pc", "Pn", "Np", "@", "&"}) op(n, [] {});
        op("E", [this] { aiDefinePattern(); });
        op("_", [this] { QPainterPath r; r.addRect(m_aiTile); aiPaintPath(r, true, false); });   // the tile filled with the layer's colour
        op("p", [this] { aiPatternPaint("p", true); });
        op("P", [this] { aiPatternPaint("P", false); });
        // images
        op("Xh", [this] { for (int i = 0; i < 4; ++i) pop("Xh"); }); op("XH", [] {});
        op("XN", [this] { const Value name = pop("XN"); m_aiRasterTintChannels=0; if (name.name != "DeviceRGB" && name.name != "DeviceCMYK" && name.name != "DeviceGray") unsupported("XN"); });
        op("XC", [this] {
            const Value name=pop("XC");
            const int channels=name.name=="DeviceRGB" ? 3 : name.name=="DeviceCMYK" ? 4 : name.name=="DeviceGray" ? 1 : 0;
            if(!channels)unsupported("XC colour space");
            PdfBlend::Components tint{};
            for(int c=channels-1;c>=0;--c) {
                tint[c]=popNum("XC");
                if(!std::isfinite(tint[c]) || tint[c]<0 || tint[c]>1)unsupported("XC tint");
            }
            const QColor preview=channels==4 ? aiCmyk(tint[0],tint[1],tint[2],tint[3]) : aiRgb(tint[0],tint[1],tint[2]);
            m_aiRasterTint={preview,channels==4 ? m_aiCmykSpace : channels==3 ? m_aiRgbSpace : QStringLiteral("gray"),tint,{},1};m_aiRasterTintChannels=channels;
        });
        auto raster = [this](bool binary, bool compressed=false) {
            const int packedSize=compressed ? popInt("compressed raster size") : 0;
            if(compressed && (packedSize<4 || packedSize>128*1024*1024)) unsupported("compressed raster size");
            if (binary) for (int i=0; i<4; ++i) popInt("XI");
            const int mask = popInt("XI"), binascii = popInt("XI"); popInt("XI"); const int alpha = popInt("XI"), type = popInt("XI"), bits = popInt("XI");
            const int fullH = popInt("XI"), fullW = popInt("XI"); int w = fullW, h = fullH; for (int i = 0; i < 4; ++i) popNum("XI");
            const Value m = pop("XI");
            if (binascii != int(binary) || m.type != Value::Array || m.arrLen != 6 || w <= 0 || h <= 0 || qint64(w) * h > 64LL * 1024 * 1024 || alpha < 0 || alpha > 1 || (type != 1 && type != 3 && type != 4)) unsupported("XI");
            const QTransform matrix(m.at(0).number(), m.at(1).number(), m.at(2).number(), m.at(3).number(), m.at(4).number(), m.at(5).number());
            const int channels = type == 3 ? 3 : type == 4 ? 4 : 1;
            const bool tinted=mask==2;
            if(tinted && (bits!=8 || channels!=1 || !m_aiRasterTintChannels))unsupported("XI colourized grayscale samples");
            if(tinted) {
                // Illustrator applies the current fill at the raster's F
                // terminator. XC alone does not establish its appearance.
                if(m_gs.aiFillChannels!=m_aiRasterTintChannels || m_gs.fillOverprint)unsupported("XI colourized grayscale fill");
                for(int c=0;c<m_aiRasterTintChannels;++c)
                    if(std::abs(m_gs.aiFillComponents[c]-m_aiRasterTint.components[c])>1e-6)unsupported("XI mismatched grayscale tint and fill");
            }
            if(mask!=0 && mask!=1 && mask!=2)unsupported("XI mask type");
            if(m_aiRasterTintChannels && mask!=2)unsupported("XI unexpected tint");
            const bool nativeGray=bits==8 && channels==1 && (!mask || tinted);
            const int processChannels=nativeGray ? (tinted && !alpha && m_aiRasterTintChannels>1 ? m_aiRasterTintChannels : m_aiCmyk ? 4 : 1) : channels;
            const qint64 rowBytes = bits == 1 ? (w + 7) / 8 : qint64(w) * (channels + alpha);
            if (bits != 1 && bits != 8) unsupported("XI");
            const qint64 count = rowBytes * h;
            ImportBudget::Reservation samples(ImportBudget::Raster,compressed ? count : 0);
            QByteArray raw;
            if (binary) {
                m_scanner.skipOneSpace();
                if (compressed) {
                    const auto packed=m_scanner.readRaw(packedSize);
                    if(packed.size()!=packedSize || qFromBigEndian<quint32>(packed.constData())!=count) fail("rangecheck","compressed raster length");
                    raw.resize(count);uLongf size=count;uLong input=packed.size()-4;
                    if(uncompress2(reinterpret_cast<Bytef *>(raw.data()),&size,reinterpret_cast<const Bytef *>(packed.constData()+4),&input)!=Z_OK || size!=count || input!=uLong(packed.size()-4)) fail("rangecheck","compressed raster data");
                } else raw=m_scanner.readRaw(int(count));
            }
            else { const Value data = pop("XI"); if (data.type != Value::String) unsupported("XI"); raw = data.bytes(); }
            if (raw.size() != count) fail("rangecheck", "XI data length");
            if (binary) m_aiCachedRaster = true;
            const bool retain=bits==8 && (!mask || tinted);
            // An image beyond the retained-pixel bound is kept at every
            // step-th sample, as the PDF reader does: the same picture in
            // its place, at fewer pixels, and the report says so.
            int step=1; while (qint64((w+step-1)/step)*((h+step-1)/step)>ImportBudget::ReducedImagePixels) ++step;
            if (step>1) {
                w=(w+step-1)/step; h=(h+step-1)/step;
                if (m_report) m_report->add("ai.image-reduced","changed",1,"Illustrator raster",
                    QStringLiteral("A %1 × %2 pixel image was read at %3 × %4 pixels to stay within the opening memory limit.").arg(fullW).arg(fullH).arg(w).arg(h));
            }
            ImportBudget::Reservation storage(ImportBudget::Raster,qint64(w)*h*(retain ? 24 : 8));
            ImportBudget::charge(ImportBudget::Output, qint64(w) * h * 4);
            QImage img(w, h, QImage::Format_ARGB32); img.fill(Qt::transparent);
            QImage components=retain ? QImage(w,h,QImage::Format_RGBA64) : QImage();
            QImage shape=retain ? QImage(w,h,QImage::Format_Grayscale8) : QImage();
            QImage gray=nativeGray ? QImage(w,h,QImage::Format_Grayscale8) : QImage();
            if (img.isNull() || (retain && (components.isNull() || shape.isNull())) || (nativeGray && gray.isNull())) unsupported("XI image allocation");
            QHash<quint32,QRgb> palette;
            const QRgb fill = m_gs.color.rgb();
            for (int yy = 0; yy < h; ++yy) {
                QRgb *row = reinterpret_cast<QRgb *>(img.scanLine(yy));
                const qint64 sy = qint64(yy) * step, base = rowBytes * sy;
                for (int xx = 0; xx < w; ++xx) {
                    QRgb px; const qint64 sx = qint64(xx) * step;
                    if (bits == 1) { const qint64 at = base + sx / 8; const int bit = at < raw.size() ? (uchar(raw[qsizetype(at)]) >> (7 - sx % 8)) & 1 : 1; px = mask ? (bit ? 0u : fill) : (bit ? qRgb(255, 255, 255) : qRgb(0, 0, 0)); }
                    else {
                        const qint64 at = binary ? (sy*fullW+sx)*channels : base + sx * (channels + alpha);
                        auto sample = [&](int k) { return at + k < raw.size() ? uchar(raw[qsizetype(at + k)]) : 0; };
                        if(nativeGray) {
                            const auto values=PdfBlend::illustratorGraySample(sample(0)*257,tinted ? m_aiRasterTint.components : PdfBlend::Components{},m_aiRasterTintChannels,alpha,processChannels);
                            reinterpret_cast<QRgba64 *>(components.scanLine(yy))[xx]=values;gray.scanLine(yy)[xx]=sample(0);
                            auto found=palette.constFind(sample(0));
                            if(found!=palette.cend())px=*found;
                            else {
                                px=processChannels==1 ? qRgb(sample(0),sample(0),sample(0)) : (processChannels==4 ? aiCmyk(values.red()/65535.,values.green()/65535.,values.blue()/65535.,values.alpha()/65535.)
                                    : aiRgb(values.red()/65535.,values.green()/65535.,values.blue()/65535.)).rgb();
                                palette.insert(sample(0),px);
                            }
                        } else if (channels==3 || channels==4) {
                            const quint32 key=qRgba(sample(0),sample(1),sample(2),channels==4 ? sample(3) : 0);
                            auto found=palette.constFind(key);
                            if (found!=palette.cend()) px=*found;
                            else {
                                px=(channels==4 ? aiCmyk(sample(0)/255.,sample(1)/255.,sample(2)/255.,sample(3)/255.)
                                                : aiRgb(sample(0)/255.,sample(1)/255.,sample(2)/255.)).rgb();
                                if (palette.size()<65536) palette.insert(key,px);
                            }
                        } else { const int v = sample(0); px = qRgb(v, v, v); }
                        if (retain && !nativeGray) reinterpret_cast<QRgba64 *>(components.scanLine(yy))[xx]=QRgba64::fromRgba64(
                            sample(0)*257,(channels>1 ? sample(1) : 0)*257,(channels>1 ? sample(2) : 0)*257,(channels==4 ? sample(3) : 0)*257);
                        if (alpha > 0) {
                            const int a = binary ? uchar(raw[qint64(fullW)*fullH*channels + sy*fullW + sx]) : sample(channels);
                            px = (px & 0x00FFFFFF) | (quint32(a) << 24);
                        }
                    }
                    row[xx] = px;
                    if (retain) shape.scanLine(yy)[xx]=qAlpha(px);
                }
                if (!(yy%128)) ImportBudget::checkpoint();
            }
            const auto encode=[](const QImage &image) { QByteArray bytes=fastPng(image);
                if (bytes.isEmpty()) throw std::runtime_error("Cannot encode Illustrator raster components."); return bytes; };
            const QByteArray png=encode(img); QString source;
            if (retain) {
                m_aiRetainedRaster=true;
                QJsonObject data{{"v",1},{"pixels",qint64(w)*h},{"space",processChannels==4 ? m_aiCmykSpace : processChannels==3 ? m_aiRgbSpace : QStringLiteral("gray")},
                    {"preview",QString::fromLatin1(QCryptographicHash::hash(png,QCryptographicHash::Sha256).toHex())},
                    {"components",QString::fromLatin1(encode(components).toBase64())},{"shape",QString::fromLatin1(encode(shape).toBase64())},{"intent",1},{"bpc",true}};
                if(nativeGray) {
                    QJsonArray tint;for(double value:tinted ? m_aiRasterTint.components : PdfBlend::Components{})tint.append(value);
                    data["ai-gray"]=QString::fromLatin1(encode(gray).toBase64());data["ai-tint"]=tint;
                    if(alpha || m_aiRasterTintChannels<3)data["ai-gray-source"]=QJsonObject{{"tint-channels",m_aiRasterTintChannels},{"alpha",bool(alpha)}};
                }
                source=QString::fromLatin1(QJsonDocument(data).toJson(QJsonDocument::Compact).toBase64());
            }
            m_aiLastArtwork=out().markArtwork();m_aiLastArtworkLayer=false;m_aiRasterTerminator=true;
            if (binary) {
                m_aiCachedRasterGroup=m_aiGroups.empty() ? -1 : m_aiGroups.back();
                m_aiCachedRasterArtwork=out().markPosition();
            }
            out().image(png, QStringLiteral("image/png"), QTransform(fullW, 0, 0, fullH, 0, -fullH) * matrix, m_aiAlpha, true,source,aiObjectAttributes(),m_aiBlend);
        };
        op("XI", [raster] { raster(false); });
        op("OVaiRaster", [raster] { raster(true); });
        op("OVaiZRaster", [raster] { raster(true,true); });
        op("Xr", [this] {
            // Original raster resolution is metadata; XI's pixel matrix
            // already places the samples in page coordinates. Adobe emits
            // this postfix record before the raster's F/N terminator.
            const double y=popNum("Xr"),x=popNum("Xr");
            if(!m_aiModern || !m_aiRasterTerminator || x<=0 || y<=0 || x>1000000 || y>1000000 || !std::isfinite(x) || !std::isfinite(y))unsupported("Xr raster resolution");
        });
        // text
        op("To", [this] { m_aiCapsTm=false;m_aiCapsTc=false;m_aiCapsShown=false;m_aiCapsLastGroup=-1;m_aiCapsLastRun=-1;
            m_aiText.type = popInt("To"); m_aiText.box = QRectF(); m_aiText.active = true; });
        op("TO", [this] { m_aiText.active = false; m_aiText.type = 0; m_gs.path = QPainterPath(); m_gs.hasCurrent = false; });
        // Revisable Tp concatenates its placement with the graphics state.
        // A later final-form Tm still supplies its own complete text matrix.
        op("Tp", [this] { m_aiCapsTm=false; popNum("Tp"); const double ty = popNum("Tp"), tx = popNum("Tp"), d = popNum("Tp"), c = popNum("Tp"), b = popNum("Tp"), a = popNum("Tp"); m_aiText.cur = m_aiText.lineStart = QTransform(a, b, c, d, tx, ty) * m_gs.ctm; });
        op("TP", [this] { if (m_aiText.type == 1) m_aiText.box = m_gs.path.controlPointRect(); m_gs.path = QPainterPath(); m_gs.hasCurrent = false; });   // the container path is not painted; an area frame is kept
        op("Tm", [this] { const double ty = popNum("Tm"), tx = popNum("Tm"), d = popNum("Tm"), c = popNum("Tm"), b = popNum("Tm"), a = popNum("Tm"); m_aiCapsTm=true; m_aiText.cur = m_aiText.lineStart = QTransform(a, b, c, d, tx, ty); });
        op("Td", [this] { m_aiCapsTm=false; const double ty = popNum("Td"), tx = popNum("Td"); m_aiText.cur = m_aiText.lineStart = QTransform::fromTranslate(tx, ty) * m_aiText.lineStart; });
        op("T*", [this] { m_aiCapsTm=false; m_aiText.cur = m_aiText.lineStart = QTransform::fromTranslate(0, -(m_aiText.leading > 0 ? m_aiText.leading : m_aiText.size * 1.2)) * m_aiText.lineStart; });
        op("TM", [] {}); op("TR", [this] { for (int i = 0; i < 6; ++i) popNum("TR"); });
        op("Tr", [this] { m_aiText.render = popInt("Tr"); }); op("Te", [] {});
        op("Tf", [this] { const auto v = aiNumbers(); const Value name = pop("Tf"); const QByteArray alias = name.keyString();
            m_aiText.fontName = m_aiFontAliases.value(alias, alias.startsWith('_') ? alias.mid(1) : alias);
            m_aiText.size = v.empty() || v[0] <= 0 ? 12 : v[0]; m_aiText.encoding = m_aiFontEncodings.value(alias); });
        op("Tz", [this] { const auto v = aiNumbers(); m_aiCapsVerticalScale=v.size()>1?v[1]:100; if (!v.empty() && v[0] > 0) m_aiText.scale = v[0]; });
        op("Tt", [this] { m_aiText.tracking = popNum("Tt"); });
        op("Tl", [this] { popNum("Tl"); m_aiText.leading = popNum("Tl"); });
        op("Ts", [this] { m_aiText.rise = popNum("Ts"); });
        op("Ta", [this] { m_aiText.align = popInt("Ta"); });
        op("Tc",[this]{m_aiCapsCharSpace=popNum("Tc");m_aiCapsTc=true;});
        op("Tk",[this]{popNum("Tk");const auto automatic=popNum("Tk");
            if(m_aiText.active && m_aiCapsLastGroup>=0 && m_aiCapsLastRun>=0) {
                auto it=m_aiCapsRuns.find(m_aiCapsLastGroup);
                if(it!=m_aiCapsRuns.end() && m_aiCapsLastRun<it->size())(*it)[m_aiCapsLastRun].automatic=automatic==1;
            }
        });
        op("OVaiLegacyStory",[this]{pop("legacy story identity");aiRecoverCaps();m_aiCapsClosedRuns.clear();m_aiCapsClosedGroup=-1;});
        for (const char *n : {"TA", "Tw", "Tq", "TV", "Tv", "Ty", "TY", "Tg", "TG", "XL"}) op(n, [this, n] { pop(n); });
        for (const char *n : {"TC", "TW", "Ti"}) op(n, [this, n] { for (int i = 0; i < 3; ++i) pop(n); });
        for (const char *n : {"TK", "Xb", "TS"}) op(n, [this, n] { pop(n); pop(n); });
        for (const char *n : {"Tu", "Xu", "Xe"}) op(n, [this, n] { for (int i = 0; i < 4; ++i) pop(n); });
        op("Th", [this] { for (int i = 0; i < 5; ++i) pop("Th"); });
        for (const char *n : {"XB", "T+", "T-", "Z", "I"}) op(n, [] {});
        op("OVbody", [this] { m_aiLenient = false; });   // the artwork starts: every operator must be known
        op("annotatepage", [] {});   // Illustrator 3 trailers call it
        op("-", [] {});               // continues a plug-in's pseudo-comment string list
        op("Tx", [this] { aiShowText(pop("Tx").bytes()); }); op("Tj", [this] { aiShowText(pop("Tj").bytes()); });
        op("TX", [this] { pop("TX"); });
        // The platform encoding: a string, or (as Illustrator 8 writes it) the
        // bare code/name pairs; either way it is the standard encoding here.
        op("TE", [this] { while (!m_ops.empty()) { const bool mark = top().type == Value::Mark; pop("TE"); if (mark) break; } });
        op("TZ", [this] {
            aiNumbers(); const Value real = pop("TZ"), alias = pop("TZ");
            std::vector<Value> items; while (!m_ops.empty() && top().type != Value::Mark) items.push_back(pop("TZ")); std::reverse(items.begin(), items.end());
            if (!m_ops.empty() && top().type == Value::Mark) pop("TZ");
            m_aiFontAliases.insert(alias.keyString(), real.keyString());
            if (!items.empty()) {
                // Unset slots inherit the default encoding at use time. Keep
                // explicit /.notdef distinct from an unspecified character.
                std::vector<Value> arr(256);
                int code = 0;
                for (const Value &it : items) { if (it.isNumber()) code = int(it.number()); else if (it.type == Value::Name && code >= 0 && code < 256) arr[size_t(code++)] = it; }
                m_aiFontEncodings.insert(alias.keyString(), Value::array(std::move(arr)));
            } else m_aiFontEncodings.remove(alias.keyString());
        });
    }

    void op(const char *name, std::function<void()> fn) {
        const int idx = int(m_operators.size());
        m_operators.push_back(std::move(fn));
        m_opIndex[name] = idx;
        Value v; v.type = Value::Operator; v.op = idx; v.name = name; v.exec = true;
        m_systemdict->put(name, v);
    }
    void installOperators();
    void num2(double &a, double &b, const char *w) { b = popNum(w); a = popNum(w); }
    static Value matrixValue(const QTransform &t) { return Value::array({Value::real(t.m11()), Value::real(t.m12()), Value::real(t.m21()), Value::real(t.m22()), Value::real(t.dx()), Value::real(t.dy())}); }
    QTransform toMatrix(const Value &v) { if (v.type != Value::Array || v.arrLen < 6) fail("typecheck", "matrix"); return QTransform(v.at(0).number(), v.at(1).number(), v.at(2).number(), v.at(3).number(), v.at(4).number(), v.at(5).number()); }
    static Value fillMatrix(Value m, const QTransform &t) { const Value v = matrixValue(t); for (int i = 0; i < 6 && i < m.arrLen; ++i) m.set(i, v.at(i)); return m; }
};

// The builder used for pattern cells is swapped in through this indirection.
#define BUILDER (out())

QString glyphNameToText(const QByteArray &g) {
    static const QHash<QByteArray, QChar> table = [] {
        QHash<QByteArray, QChar> t;
        struct E { const char *n; ushort u; };
        static const E e[] = {{"space", 32}, {"exclam", 33}, {"quotedbl", 34}, {"numbersign", 35}, {"dollar", 36}, {"percent", 37}, {"ampersand", 38}, {"quotesingle", 39}, {"quoteright", 0x2019}, {"parenleft", 40},
            {"parenright", 41}, {"asterisk", 42}, {"plus", 43}, {"comma", 44}, {"hyphen", 45}, {"minus", 0x2212}, {"period", 46}, {"slash", 47}, {"zero", 48}, {"one", 49}, {"two", 50}, {"three", 51}, {"four", 52}, {"five", 53},
            {"six", 54}, {"seven", 55}, {"eight", 56}, {"nine", 57}, {"colon", 58}, {"semicolon", 59}, {"less", 60}, {"equal", 61}, {"greater", 62}, {"question", 63}, {"at", 64}, {"bracketleft", 91}, {"backslash", 92},
            {"bracketright", 93}, {"asciicircum", 94}, {"underscore", 95}, {"grave", 96}, {"quoteleft", 0x2018}, {"braceleft", 123}, {"bar", 124}, {"braceright", 125}, {"asciitilde", 126}, {"exclamdown", 0xA1}, {"cent", 0xA2},
            {"sterling", 0xA3}, {"currency", 0xA4}, {"yen", 0xA5}, {"brokenbar", 0xA6}, {"section", 0xA7}, {"dieresis", 0xA8}, {"copyright", 0xA9}, {"ordfeminine", 0xAA}, {"guillemotleft", 0xAB}, {"logicalnot", 0xAC},
            {"registered", 0xAE}, {"macron", 0xAF}, {"degree", 0xB0}, {"plusminus", 0xB1}, {"twosuperior", 0xB2}, {"threesuperior", 0xB3}, {"acute", 0xB4}, {"mu", 0xB5}, {"paragraph", 0xB6}, {"periodcentered", 0xB7},
            {"cedilla", 0xB8}, {"onesuperior", 0xB9}, {"ordmasculine", 0xBA}, {"guillemotright", 0xBB}, {"onequarter", 0xBC}, {"onehalf", 0xBD}, {"threequarters", 0xBE}, {"questiondown", 0xBF}, {"multiply", 0xD7}, {"divide", 0xF7},
            {"quotedblleft", 0x201C}, {"quotedblright", 0x201D}, {"quotedblbase", 0x201E}, {"quotesinglbase", 0x201A}, {"endash", 0x2013}, {"emdash", 0x2014}, {"bullet", 0x2022}, {"ellipsis", 0x2026}, {"dagger", 0x2020},
            {"daggerdbl", 0x2021}, {"perthousand", 0x2030}, {"guilsinglleft", 0x2039}, {"guilsinglright", 0x203A}, {"fi", 0xFB01}, {"fl", 0xFB02}, {"Euro", 0x20AC}, {"trademark", 0x2122}, {"OE", 0x152}, {"oe", 0x153},
            {"AE", 0xC6}, {"ae", 0xE6}, {"Oslash", 0xD8}, {"oslash", 0xF8}, {"germandbls", 0xDF}, {"dotlessi", 0x131}, {"Lslash", 0x141}, {"lslash", 0x142}, {"florin", 0x192}, {"fraction", 0x2044}, {"circumflex", 0x2C6},
            {"tilde", 0x2DC}, {"caron", 0x2C7}, {"breve", 0x2D8}, {"dotaccent", 0x2D9}, {"ring", 0x2DA}, {"ogonek", 0x2DB}, {"hungarumlaut", 0x2DD}, {"Scaron", 0x160}, {"scaron", 0x161}, {"Zcaron", 0x17D}, {"zcaron", 0x17E},
            {"Ydieresis", 0x178}, {"Eth", 0xD0}, {"eth", 0xF0}, {"Thorn", 0xDE}, {"thorn", 0xFE}, {"Ntilde", 0xD1}, {"ntilde", 0xF1}, {"Ccedilla", 0xC7}, {"ccedilla", 0xE7}};
        for (const E &x : e) t.insert(x.n, QChar(x.u));
        // Accented letters: base + accent name
        static const std::pair<const char *, ushort> acc[] = {{"grave", 0x300}, {"acute", 0x301}, {"circumflex", 0x302}, {"tilde", 0x303}, {"dieresis", 0x308}, {"ring", 0x30A}, {"cedilla", 0x327}, {"caron", 0x30C}, {"macron", 0x304}, {"breve", 0x306}, {"dotaccent", 0x307}, {"hungarumlaut", 0x30B}, {"ogonek", 0x328}};
        for (int c = 'A'; c <= 'z'; ++c) { if (!isalpha(c)) continue; t.insert(QByteArray(1, char(c)), QChar(c)); for (const auto &a : acc) { const QString comp = QString(QChar(c)) + QChar(a.second); const QString norm = comp.normalized(QString::NormalizationForm_C); if (norm.size() == 1) t.insert(QByteArray(1, char(c)) + a.first, norm[0]); } }
        return t;
    }();
    if (auto it = table.constFind(g); it != table.constEnd()) return QString(*it);
    if (g.startsWith("uni") && g.size() >= 7) { bool ok = false; const uint u = g.mid(3, 4).toUInt(&ok, 16); if (ok) return QString(QChar(u)); }
    return {};
}

void Interp::installOperators() {
    auto arith = [&](const char *name, double (*fn)(double, double), bool intResult) {
        op(name, [this, name, fn, intResult] {
            const Value b = pop(name), a = pop(name);
            if (!a.isNumber() || !b.isNumber()) fail("typecheck", name);
            const double r = fn(a.number(), b.number());
            if (intResult && a.type == Value::Int && b.type == Value::Int && std::isfinite(r) && std::abs(r) < 9e15) push(Value::integer(qint64(r))); else push(Value::real(r));
        });
    };
    arith("add", [](double a, double b) { return a + b; }, true);
    arith("sub", [](double a, double b) { return a - b; }, true);
    arith("mul", [](double a, double b) { return a * b; }, true);
    op("div", [this] { double a, b; num2(a, b, "div"); if (b == 0) fail("undefinedresult", "div"); push(Value::real(a / b)); });
    // 64-bit integer arithmetic; the one overflowing quotient (minimum / -1) becomes a real.
    op("idiv", [this] { const qint64 b = popInt64("idiv"), a = popInt64("idiv"); if (b == 0) fail("undefinedresult", "idiv"); if (b == -1) { if (a == LLONG_MIN) push(Value::real(-double(a))); else push(Value::integer(-a)); return; } push(Value::integer(a / b)); });
    op("mod", [this] { const qint64 b = popInt64("mod"), a = popInt64("mod"); if (b == 0) fail("undefinedresult", "mod"); push(Value::integer(b == -1 ? 0 : a % b)); });
    op("neg", [this] { const Value a = pop("neg"); if (a.type == Value::Int && a.i != LLONG_MIN) push(Value::integer(-a.i)); else push(Value::real(-a.number())); });
    op("abs", [this] { const Value a = pop("abs"); if (a.type == Value::Int && a.i != LLONG_MIN) push(Value::integer(std::abs(a.i))); else push(Value::real(std::abs(a.number()))); });
    op("sqrt", [this] { push(Value::real(std::sqrt(std::max(0.0, popNum("sqrt"))))); });
    op("sin", [this] { push(Value::real(std::sin(popNum("sin") * M_PI / 180))); });
    op("cos", [this] { push(Value::real(std::cos(popNum("cos") * M_PI / 180))); });
    op("atan", [this] { double n, d; num2(n, d, "atan"); double a = std::atan2(n, d) * 180 / M_PI; if (a < 0) a += 360; push(Value::real(a)); });
    op("exp", [this] { double b, e; num2(b, e, "exp"); push(Value::real(std::pow(b, e))); });
    op("ln", [this] { push(Value::real(std::log(std::max(1e-300, popNum("ln"))))); });
    op("log", [this] { push(Value::real(std::log10(std::max(1e-300, popNum("log"))))); });
    op("cvi", [this] { const Value v = pop("cvi"); if (v.type == Value::String) push(Value::integer(int64Of(Value::real(v.bytes().toDouble()), "cvi"))); else push(Value::integer(int64Of(v, "cvi"))); });
    op("cvr", [this] { const Value v = pop("cvr"); if (v.type == Value::String) push(Value::real(v.bytes().toDouble())); else push(Value::real(v.number())); });
    op("round", [this] { const Value v = pop("round"); if (v.type == Value::Int) push(v); else push(Value::real(std::floor(v.number() + 0.5))); });
    op("truncate", [this] { const Value v = pop("truncate"); if (v.type == Value::Int) push(v); else push(Value::real(std::trunc(v.number()))); });
    op("floor", [this] { const Value v = pop("floor"); if (v.type == Value::Int) push(v); else push(Value::real(std::floor(v.number()))); });
    op("ceiling", [this] { const Value v = pop("ceiling"); if (v.type == Value::Int) push(v); else push(Value::real(std::ceil(v.number()))); });
    op("rand", [this] { push(Value::integer(qint64(m_rng() & 0x7FFFFFFF))); });
    op("srand", [this] { m_rng.seed(uint(popInt("srand"))); });
    op("rrand", [this] { push(Value::integer(12345)); });
    // stack
    op("pop", [this] { pop("pop"); });
    op("exch", [this] { Value b = pop("exch"), a = pop("exch"); push(b); push(a); });
    op("dup", [this] { push(top("dup")); });
    op("copy", [this] {
        Value n = pop("copy");
        if (n.type == Value::Int) { const int k = int(n.i); if (k < 0 || k > int(m_ops.size())) fail("rangecheck", "copy"); reserveOperands(k, "copy"); const size_t base = m_ops.size() - size_t(k); for (int i = 0; i < k; ++i) push(m_ops[base + size_t(i)]); return; }
        Value src = pop("copy");
        if (n.type == Value::Array && src.type == Value::Array) { for (int i = 0; i < std::min(n.arrLen, src.arrLen); ++i) n.set(i, src.at(i)); Value sub = n; sub.arrLen = std::min(n.arrLen, src.arrLen); push(sub); }
        else if (n.type == Value::String && src.type == Value::String) { const QByteArray b = src.bytes(); for (int i = 0; i < std::min(n.strLen, int(b.size())); ++i) n.str->bytes[n.strStart + i] = b[i]; Value sub = n; sub.strLen = std::min(n.strLen, int(b.size())); push(sub); }
        else if (n.type == Value::Dict && src.type == Value::Dict) { for (const QByteArray &k : src.dict->order) n.dict->put(k, src.dict->map[k]); push(n); }
        else push(n);
    });
    op("index", [this] { const int k = popInt("index"); if (k < 0 || k >= int(m_ops.size())) fail("rangecheck", "index"); push(m_ops[m_ops.size() - 1 - size_t(k)]); });
    op("roll", [this] { const int j = popInt("roll"), n = popInt("roll"); if (n < 0 || n > int(m_ops.size())) fail("rangecheck", "roll"); if (n == 0) return; const int jj = ((j % n) + n) % n; std::rotate(m_ops.end() - n, m_ops.end() - jj, m_ops.end()); });
    op("clear", [this] { m_ops.clear(); });
    op("count", [this] { push(Value::integer(qint64(m_ops.size()))); });
    op("mark", [this] { push(Value::mark()); });
    op("[", [this] { push(Value::mark()); });
    op("<<", [this] { push(Value::mark()); });
    op("counttomark", [this] { for (size_t i = m_ops.size(); i-- > 0;) if (m_ops[i].type == Value::Mark) { push(Value::integer(qint64(m_ops.size() - 1 - i))); return; } fail("unmatchedmark", "counttomark"); });
    op("cleartomark", [this] { while (!m_ops.empty()) { if (pop().type == Value::Mark) return; } fail("unmatchedmark", "cleartomark"); });
    op("]", [this] { std::vector<Value> items; while (!m_ops.empty()) { Value v = pop(); if (v.type == Value::Mark) { std::reverse(items.begin(), items.end()); push(Value::array(std::move(items))); return; } items.push_back(v); } fail("unmatchedmark", "]"); });
    op(">>", [this] { std::vector<Value> items; while (!m_ops.empty()) { Value v = pop(); if (v.type == Value::Mark) { std::reverse(items.begin(), items.end()); auto d = std::make_shared<DictData>(); for (size_t i = 0; i + 1 < items.size(); i += 2) d->put(items[i].keyString(), items[i + 1]); push(Value::dictionary(d)); return; } items.push_back(v); } fail("unmatchedmark", ">>"); });
    // comparison and logic
    auto cmp = [&](const char *name, bool (*fn)(double, double), bool (*sfn)(const QByteArray &, const QByteArray &)) {
        op(name, [this, name, fn, sfn] {
            const Value b = pop(name), a = pop(name);
            if (a.isNumber() && b.isNumber()) { push(Value::boolean(fn(a.number(), b.number()))); return; }
            if ((a.type == Value::String || a.type == Value::Name) && (b.type == Value::String || b.type == Value::Name)) { push(Value::boolean(sfn(a.keyString(), b.keyString()))); return; }
            if (QByteArray(name) == "eq" || QByteArray(name) == "ne") {
                bool same = a.type == b.type && ((a.type == Value::Bool && a.i == b.i) || (a.type == Value::Array && a.arr == b.arr && a.arrStart == b.arrStart) || (a.type == Value::Dict && a.dict == b.dict) || (a.type == Value::Null) || (a.type == Value::Mark) || (a.type == Value::Operator && a.op == b.op) || (a.type == Value::File && a.file == b.file));
                push(Value::boolean(QByteArray(name) == "eq" ? same : !same)); return;
            }
            fail("typecheck", name);
        });
    };
    cmp("eq", [](double a, double b) { return a == b; }, [](const QByteArray &a, const QByteArray &b) { return a == b; });
    cmp("ne", [](double a, double b) { return a != b; }, [](const QByteArray &a, const QByteArray &b) { return a != b; });
    cmp("gt", [](double a, double b) { return a > b; }, [](const QByteArray &a, const QByteArray &b) { return a > b; });
    cmp("ge", [](double a, double b) { return a >= b; }, [](const QByteArray &a, const QByteArray &b) { return a >= b; });
    cmp("lt", [](double a, double b) { return a < b; }, [](const QByteArray &a, const QByteArray &b) { return a < b; });
    cmp("le", [](double a, double b) { return a <= b; }, [](const QByteArray &a, const QByteArray &b) { return a <= b; });
    op("and", [this] { const Value b = pop("and"), a = pop("and"); if (a.type == Value::Bool) push(Value::boolean(a.i && b.i)); else push(Value::integer(int64Of(a, "and") & int64Of(b, "and"))); });
    op("or", [this] { const Value b = pop("or"), a = pop("or"); if (a.type == Value::Bool) push(Value::boolean(a.i || b.i)); else push(Value::integer(int64Of(a, "or") | int64Of(b, "or"))); });
    op("xor", [this] { const Value b = pop("xor"), a = pop("xor"); if (a.type == Value::Bool) push(Value::boolean((a.i != 0) != (b.i != 0))); else push(Value::integer(int64Of(a, "xor") ^ int64Of(b, "xor"))); });
    op("not", [this] { const Value a = pop("not"); if (a.type == Value::Bool) push(Value::boolean(!a.i)); else push(Value::integer(~int64Of(a, "not"))); });
    op("bitshift", [this] { const int s = popInt("bitshift"); const qint64 a = popTrunc64("bitshift"); push(Value::integer(s >= 64 || s <= -64 ? 0 : s >= 0 ? qint64(quint64(a) << s) : (a >> -s))); });
    // control
    op("exec", [this] { execValue(pop("exec")); });
    op("if", [this] { const Value p = pop("if"), c = pop("if"); if (c.type != Value::Bool) fail("typecheck", "if"); if (c.i) execValue(p); });
    op("ifelse", [this] { const Value p2 = pop("ifelse"), p1 = pop("ifelse"), c = pop("ifelse"); if (c.type != Value::Bool) fail("typecheck", "ifelse"); execValue(c.i ? p1 : p2); });
    op("for", [this] {
        const Value proc = pop("for"); const double limit = popNum("for"), inc = popNum("for"); const Value init = pop("for");
        const bool ints = init.type == Value::Int && std::floor(inc) == inc && std::floor(limit) == limit;
        try { for (double i = init.number(); inc > 0 ? i <= limit : inc < 0 ? i >= limit : false; i += inc) { ImportBudget::charge(ImportBudget::Operations, 1); push(ints ? Value::integer(qint64(i)) : Value::real(i)); execValue(proc); } } catch (const PsExit &) {}
    });
    op("repeat", [this] { const Value proc = pop("repeat"); const int n = popInt("repeat"); try { for (int i = 0; i < n; ++i) { ImportBudget::charge(ImportBudget::Operations, 1); execValue(proc); } } catch (const PsExit &) {} });
    op("loop", [this] { const Value proc = pop("loop"); try { for (int guard = 0; guard < 10000000; ++guard) { ImportBudget::charge(ImportBudget::Operations, 1); execValue(proc); } } catch (const PsExit &) {} });
    op("forall", [this] {
        const Value proc = pop("forall"), c = pop("forall");
        try {
            if (c.type == Value::Array) for (int i = 0; i < c.arrLen; ++i) { ImportBudget::charge(ImportBudget::Operations, 1); push(c.at(i)); execValue(proc); }
            else if (c.type == Value::String) { const QByteArray b = c.bytes(); for (char ch : b) { ImportBudget::charge(ImportBudget::Operations, 1); push(Value::integer(uchar(ch))); execValue(proc); } }
            else if (c.type == Value::Dict) { const auto keys = c.dict->order; for (const QByteArray &k : keys) { ImportBudget::charge(ImportBudget::Operations, 1); if (const Value *v = c.dict->get(k)) { push(Value::lit(k)); push(*v); execValue(proc); } } }
            else fail("typecheck", "forall");
        } catch (const PsExit &) {}
    });
    op("exit", [this] { throw PsExit(); });
    op("stop", [this] { throw PsStop(); });
    op("stopped", [this] { const Value proc = pop("stopped"); const size_t dicts = m_dicts.size(); try { execValue(proc); push(Value::boolean(false)); } catch (const PsStop &) { restoreDicts(dicts); push(Value::boolean(true)); } catch (const PsError &) { restoreDicts(dicts); push(Value::boolean(true)); } });
    op("quit", [this] { m_stopped = true; });
    op("countexecstack", [this] { push(Value::integer(m_execDepth)); });
    op("execstack", [this] { Value a = pop("execstack"); a.arrLen = 0; push(a); });
    // dictionaries
    op("dict", [this] { popInt("dict"); push(Value::dictionary(std::make_shared<DictData>())); });
    op("maxlength", [this] { const Value d = pop("maxlength"); push(Value::integer(d.type == Value::Dict ? qint64(d.dict->map.size()) + 20 : 0)); });
    op("begin", [this] { const Value d = pop("begin"); if (d.type != Value::Dict) fail("typecheck", "begin"); m_dicts.push_back(d.dict); });
    op("end", [this] { if (m_dicts.size() <= 3) fail("dictstackunderflow", "end"); m_dicts.pop_back(); });
    op("def", [this] { const Value v = pop("def"), k = pop("def"); def(k.keyString(), v); });
    op("store", [this] { const Value v = pop("store"), k = pop("store"); if (DictPtr d = where(k.keyString())) d->put(k.keyString(), v); else def(k.keyString(), v); });
    op("load", [this] { const Value k = pop("load"); const Value *v = lookup(k.keyString()); if (!v) fail("undefined", k.keyString().constData()); push(*v); });
    op("known", [this] { const Value k = pop("known"), d = pop("known"); push(Value::boolean(d.type == Value::Dict && d.dict->get(k.keyString()))); });
    op("where", [this] { const Value k = pop("where"); if (DictPtr d = where(k.keyString())) { push(Value::dictionary(d)); push(Value::boolean(true)); } else push(Value::boolean(false)); });
    op("currentdict", [this] { push(Value::dictionary(m_dicts.back())); });
    op("countdictstack", [this] { push(Value::integer(qint64(m_dicts.size()))); });
    op("dictstack", [this] { Value a = pop("dictstack"); for (size_t i = 0; i < m_dicts.size() && int(i) < a.arrLen; ++i) a.set(int(i), Value::dictionary(m_dicts[i])); a.arrLen = std::min(a.arrLen, int(m_dicts.size())); push(a); });
    op("cleardictstack", [this] { restoreDicts(3); });
    op("undef", [this] { const Value k = pop("undef"), d = pop("undef"); if (d.type == Value::Dict) d.dict->map.erase(k.keyString()); });
    op("get", [this] {
        const Value k = pop("get"), c = pop("get");
        if (c.type == Value::Dict) { const Value *v = c.dict->get(k.keyString()); if (!v) fail("undefined", k.keyString().constData()); push(*v); }
        else if (c.type == Value::Array) { const int i = intOf(k, "get"); if (i < 0 || i >= c.arrLen) fail("rangecheck", "get"); push(c.at(i)); }
        else if (c.type == Value::String) { const int i = intOf(k, "get"); if (i < 0 || i >= c.strLen) fail("rangecheck", "get"); push(Value::integer(uchar(c.str->bytes[c.strStart + i]))); }
        else fail("typecheck", "get");
    });
    op("put", [this] {
        const Value v = pop("put"), k = pop("put"), c = pop("put");
        if (c.type == Value::Dict) c.dict->put(k.keyString(), v);
        else if (c.type == Value::Array) { const int i = intOf(k, "put"); if (i < 0 || i >= c.arrLen) fail("rangecheck", "put"); Value cc = c; cc.set(i, v); }
        else if (c.type == Value::String) { const int i = intOf(k, "put"); if (i < 0 || i >= c.strLen) fail("rangecheck", "put"); c.str->bytes[c.strStart + i] = char(intOf(v, "put")); }
        else fail("typecheck", "put");
    });
    op("length", [this] { const Value c = pop("length"); push(Value::integer(c.type == Value::Dict ? qint64(c.dict->map.size()) : c.type == Value::Array ? c.arrLen : c.type == Value::String ? c.strLen : c.type == Value::Name ? c.name.size() : 0)); });
    op("getinterval", [this] { const int n = popInt("getinterval"), i = popInt("getinterval"); Value c = pop("getinterval"); if (c.type == Value::Array) { if (i < 0 || n < 0 || qint64(i) + n > c.arrLen) fail("rangecheck", "getinterval"); c.arrStart += i; c.arrLen = n; } else if (c.type == Value::String) { if (i < 0 || n < 0 || qint64(i) + n > c.strLen) fail("rangecheck", "getinterval"); c.strStart += i; c.strLen = n; } else fail("typecheck", "getinterval"); push(c); });
    op("putinterval", [this] {
        const Value src = pop("putinterval"); const int i = popInt("putinterval"); Value c = pop("putinterval");
        if (c.type == Value::Array && src.type == Value::Array) {
            if (i < 0 || qint64(i) + src.arrLen > c.arrLen) fail("rangecheck", "putinterval");
            // Copy first: the source may be an overlapping interval of the same array.
            std::vector<Value> items; items.reserve(size_t(src.arrLen)); for (int k = 0; k < src.arrLen; ++k) items.push_back(src.at(k));
            for (int k = 0; k < src.arrLen; ++k) c.set(i + k, items[size_t(k)]);
        } else if (c.type == Value::String && src.type == Value::String) {
            const QByteArray b = src.bytes();
            if (i < 0 || qint64(i) + b.size() > c.strLen) fail("rangecheck", "putinterval");
            for (int k = 0; k < b.size(); ++k) c.str->bytes[c.strStart + i + k] = b[k];
        } else fail("typecheck", "putinterval");
    });
    op("array", [this] { const int n = popInt("array"); if(n<0 || n>1048576)fail("limitcheck","array");ImportBudget::charge(ImportBudget::Decoded,qint64(n)*sizeof(Value));push(Value::array(std::vector<Value>(size_t(n)))); });
    op("packedarray", [this] { const int n = popInt("packedarray"); if (n < 0 || n > int(m_ops.size())) fail("rangecheck", "packedarray"); std::vector<Value> items(m_ops.end() - n, m_ops.end()); m_ops.resize(m_ops.size() - size_t(n)); push(Value::array(std::move(items))); });
    op("setpacking", [this] { m_packing = pop("setpacking").i != 0; });
    op("currentpacking", [this] { push(Value::boolean(m_packing)); });
    op("aload", [this] { const Value a = pop("aload"); if (a.type != Value::Array) fail("typecheck", "aload"); reserveOperands(qint64(a.arrLen) + 1, "aload"); for (int i = 0; i < a.arrLen; ++i) push(a.at(i)); push(a); });
    op("astore", [this] { Value a = pop("astore"); if (a.type != Value::Array) fail("typecheck", "astore"); if (int(m_ops.size()) < a.arrLen) fail("stackunderflow", "astore"); for (int i = a.arrLen - 1; i >= 0; --i) a.set(i, pop()); push(a); });
    op("string", [this] { const int n = popInt("string");if(n<0 || n>16*1024*1024)fail("limitcheck","string");ImportBudget::charge(ImportBudget::Decoded,n);push(Value::string(QByteArray(n, '\0'))); });
    op("cvs", [this] {
        Value s = pop("cvs"); const Value v = pop("cvs");
        QByteArray text = v.type == Value::Int ? QByteArray::number(v.i) : v.type == Value::Real ? QByteArray::number(v.r, 'g', 8) : v.type == Value::Bool ? QByteArray(v.i ? "true" : "false") : v.type == Value::Name ? v.name : v.type == Value::String ? v.bytes() : v.type == Value::Operator ? v.name : QByteArray("--nostringval--");
        if (s.type != Value::String) fail("typecheck", "cvs");
        text = text.left(s.strLen);
        for (int i = 0; i < text.size(); ++i) s.str->bytes[s.strStart + i] = text[i];
        s.strLen = text.size(); push(s);
    });
    op("cvn", [this] { const Value v = pop("cvn"); Value n = Value::lit(v.bytes()); n.exec = v.exec; push(n); });
    op("cvx", [this] { Value v = pop("cvx"); v.exec = true; push(v); });
    op("cvlit", [this] { Value v = pop("cvlit"); v.exec = false; push(v); });
    op("xcheck", [this] { push(Value::boolean(pop("xcheck").exec)); });
    op("readonly", [this] { });
    op("executeonly", [this] { });
    op("noaccess", [this] { });
    op("rcheck", [this] { pop("rcheck"); push(Value::boolean(true)); });
    op("wcheck", [this] { pop("wcheck"); push(Value::boolean(true)); });
    op("type", [this] {
        const Value v = pop("type");
        static const char *names[] = {"nulltype", "integertype", "realtype", "booleantype", "nametype", "stringtype", "arraytype", "dicttype", "marktype", "operatortype", "filetype", "savetype"};
        push(Value::execName(names[v.type]));
    });
    op("bind", [this] {
        // Replace operator names inside procedures with the operators themselves.
        QSet<std::pair<quintptr, quint64>> bound;
        std::function<void(Value &, int)> bindProc = [&](Value &p, int depth) {
            if (p.type != Value::Array || depth > 50 || !p.arr) return;
            const std::pair<quintptr, quint64> key{reinterpret_cast<quintptr>(p.arr.get()), (quint64(quint32(p.arrStart)) << 32) | quint32(p.arrLen)};
            if (bound.contains(key)) return;
            bound.insert(key); ImportBudget::charge(ImportBudget::Operations, 1 + p.arrLen / 16);
            for (int i = 0; i < p.arrLen; ++i) {
                Value &item = p.arr->items[size_t(p.arrStart + i)];
                if (item.type == Value::Name && item.exec && item.i == 0) { const Value *v = lookup(item.name); if (v && v->type == Value::Operator) item = *v; }
                else if (item.type == Value::Array && item.exec) bindProc(item, depth + 1);
            }
        };
        Value p = pop("bind"); bindProc(p, 0); push(p);
    });
    op("search", [this] {
        const Value seek = pop("search"), s = pop("search");
        const QByteArray hay = s.bytes(), needle = seek.bytes();
        const int at = hay.indexOf(needle);
        if (at < 0) { push(s); push(Value::boolean(false)); return; }
        Value post = s; post.strStart = s.strStart + at + needle.size(); post.strLen = s.strLen - at - needle.size();
        Value match = s; match.strStart = s.strStart + at; match.strLen = needle.size();
        Value pre = s; pre.strLen = at;
        push(post); push(match); push(pre); push(Value::boolean(true));
    });
    op("anchorsearch", [this] {
        const Value seek = pop("anchorsearch"), s = pop("anchorsearch");
        const QByteArray hay = s.bytes(), needle = seek.bytes();
        if (!hay.startsWith(needle)) { push(s); push(Value::boolean(false)); return; }
        Value post = s; post.strStart += needle.size(); post.strLen -= needle.size();
        Value match = s; match.strLen = needle.size();
        push(post); push(match); push(Value::boolean(true));
    });
    op("token", [this] {
        const Value s = pop("token");
        if (s.type == Value::String) {
            const QByteArray src = s.bytes(); Scanner sc(src); Value t = sc.next();
            if (t.type == Value::Null && sc.atEnd()) { push(Value::boolean(false)); return; }
            Value post = s; post.strStart += sc.pos; post.strLen = std::max(0, s.strLen - sc.pos);
            push(post); push(t); push(Value::boolean(true));
        } else if (s.type == Value::File) { Value t = m_scanner.next(); if (t.type == Value::Null && m_scanner.atEnd()) push(Value::boolean(false)); else { push(t); push(Value::boolean(true)); } }
        else fail("typecheck", "token");
    });
    // graphics state
    op("gsave", [this] { gsave(); });
    op("grestore", [this] { grestore(); });
    op("grestoreall", [this] { while (!m_gstack.empty()) grestore(); });
    op("save", [this] { Value v; v.type = Value::Save; push(v); gsave(); });
    op("restore", [this] { pop("restore"); grestore(); });
    op("initgraphics", [this] { m_gs.ctm = QTransform(); m_gs.color = Qt::black; m_gs.pen = SvgBuilder::Stroke(); m_gs.path = QPainterPath(); m_gs.hasCurrent = false; });
    op("setlinewidth", [this] { m_gs.pen.width = popNum("setlinewidth"); });
    op("currentlinewidth", [this] { push(Value::real(m_gs.pen.width)); });
    op("setlinecap", [this] { m_gs.pen.cap = std::clamp(popInt("setlinecap"), 0, 2); });
    op("currentlinecap", [this] { push(Value::integer(m_gs.pen.cap)); });
    op("setlinejoin", [this] { m_gs.pen.join = std::clamp(popInt("setlinejoin"), 0, 2); });
    op("currentlinejoin", [this] { push(Value::integer(m_gs.pen.join)); });
    op("setmiterlimit", [this] { m_gs.pen.miter = popNum("setmiterlimit"); });
    op("currentmiterlimit", [this] { push(Value::real(m_gs.pen.miter)); });
    op("setdash", [this] { const double off = popNum("setdash"); const Value a = pop("setdash"); m_gs.pen.dash.clear(); for (int i = 0; i < a.arrLen; ++i) m_gs.pen.dash << a.at(i).number(); m_gs.pen.dashOffset = off; });
    op("currentdash", [this] { std::vector<Value> d; for (qreal v : m_gs.pen.dash) d.push_back(Value::real(v)); push(Value::array(std::move(d))); push(Value::real(m_gs.pen.dashOffset)); });
    op("setflat", [this] { m_gs.flat = popNum("setflat"); });
    op("currentflat", [this] { push(Value::real(m_gs.flat)); });
    op("setstrokeadjust", [this] { pop("setstrokeadjust"); });
    op("currentstrokeadjust", [this] { push(Value::boolean(false)); });
    op("setoverprint", [this] { pop("setoverprint"); });
    op("currentoverprint", [this] { push(Value::boolean(false)); });
    op("setgray", [this] { const double g = popNum("setgray"); m_gs.colorSpace = "DeviceGray"; m_gs.colorSpaceValue = Value::lit("DeviceGray"); setRgb(g, g, g); });
    op("currentgray", [this] { push(Value::real(m_gs.color.lightnessF())); });
    op("setrgbcolor", [this] { const double b = popNum("setrgbcolor"), g = popNum("setrgbcolor"), r = popNum("setrgbcolor"); m_gs.colorSpace = "DeviceRGB"; m_gs.colorSpaceValue = Value::lit("DeviceRGB"); setRgb(r, g, b); });
    op("currentrgbcolor", [this] { push(Value::real(m_gs.color.redF())); push(Value::real(m_gs.color.greenF())); push(Value::real(m_gs.color.blueF())); });
    op("sethsbcolor", [this] { const double b = popNum("sethsbcolor"), s = popNum("sethsbcolor"), h = popNum("sethsbcolor"); m_gs.colorSpace = "DeviceRGB"; m_gs.colorSpaceValue = Value::lit("DeviceRGB"); m_gs.color = QColor::fromHsvF(std::clamp(h, 0.0, 1.0), std::clamp(s, 0.0, 1.0), std::clamp(b, 0.0, 1.0)); m_gs.pattern.clear(); });
    op("currenthsbcolor", [this] { push(Value::real(std::max(0.0, double(m_gs.color.hsvHueF())))); push(Value::real(m_gs.color.hsvSaturationF())); push(Value::real(m_gs.color.valueF())); });
    op("setcmykcolor", [this] { const double k = popNum("setcmykcolor"), y = popNum("setcmykcolor"), m = popNum("setcmykcolor"), c = popNum("setcmykcolor"); m_gs.colorSpace = "DeviceCMYK"; m_gs.colorSpaceValue = Value::lit("DeviceCMYK"); setCmyk(c, m, y, k); });
    op("currentcmykcolor", [this] { const auto ink = DeviceCmyk::fromRgb(m_gs.color.redF(), m_gs.color.greenF(), m_gs.color.blueF()); for (double v : ink) push(Value::real(v)); });
    op("setcolorspace", [this] { const Value cs = pop("setcolorspace"); m_gs.colorSpaceValue = cs; m_gs.colorSpace = cs.type == Value::Name ? cs.name : cs.type == Value::Array && cs.arrLen ? cs.at(0).name : QByteArray("DeviceGray"); if (m_gs.colorSpace != "Pattern") m_gs.pattern.clear(); });
    op("currentcolorspace", [this] { push(m_gs.colorSpaceValue.type == Value::Null ? Value::array({Value::lit("DeviceGray")}) : m_gs.colorSpaceValue); });
    op("setcolor", [this] {
        if (m_gs.colorSpace == "Pattern") { const Value p = pop("setcolor"); if (p.type == Value::Dict) setPattern(p.dict); return; }
        const int n = colorSpaceComponents(m_gs.colorSpaceValue);
        std::vector<double> comps; for (int i = 0; i < n; ++i) comps.push_back(popNum("setcolor")); std::reverse(comps.begin(), comps.end());
        setColorFromSpace(comps);
    });
    op("currentcolor", [this] { push(Value::real(m_gs.color.redF())); push(Value::real(m_gs.color.greenF())); push(Value::real(m_gs.color.blueF())); });
    op("makepattern", [this] { const Value m = pop("makepattern"), p = pop("makepattern"); if (p.type != Value::Dict) fail("typecheck", "makepattern"); const QTransform mt = m.type == Value::Array && m.arrLen >= 6 ? QTransform(m.at(0).number(), m.at(1).number(), m.at(2).number(), m.at(3).number(), m.at(4).number(), m.at(5).number()) : QTransform(); makePattern(p.dict, mt * m_gs.ctm); });
    op("setpattern", [this] { const Value p = pop("setpattern"); m_gs.colorSpace = "Pattern"; m_gs.colorSpaceValue = Value::lit("Pattern"); if (p.type == Value::Dict) setPattern(p.dict); });
    op("settransfer", [this] { pop("settransfer"); }); op("currenttransfer", [this] { push(Value::array({}, true)); });
    op("setcolortransfer", [this] { for (int i = 0; i < 4; ++i) pop(); });
    op("setscreen", [this] { for (int i = 0; i < 3; ++i) pop(); }); op("currentscreen", [this] { push(Value::real(60)); push(Value::real(45)); push(Value::array({}, true)); });
    op("setcolorscreen", [this] { for (int i = 0; i < 12; ++i) pop(); });
    op("sethalftone", [this] { pop("sethalftone"); }); op("currenthalftone", [this] { push(Value::dictionary(std::make_shared<DictData>())); });
    op("setblackgeneration", [this] { pop(); }); op("setundercolorremoval", [this] { pop(); });
    op("currentblackgeneration", [this] { push(Value::array({}, true)); }); op("currentundercolorremoval", [this] { push(Value::array({}, true)); });
    op("setglobal", [this] { pop(); }); op("currentglobal", [this] { push(Value::boolean(false)); });
    op("setshared", [this] { pop(); }); op("currentshared", [this] { push(Value::boolean(false)); });
    op("setpagedevice", [this] { pop("setpagedevice"); }); op("currentpagedevice", [this] { push(Value::dictionary(std::make_shared<DictData>())); });
    op("nulldevice", [this] { });
    op("setsmoothness", [this] { pop(); }); op("currentsmoothness", [this] { push(Value::real(0.02)); });
    // matrices
    op("matrix", [this] { push(matrixValue(QTransform())); });
    op("identmatrix", [this] { push(fillMatrix(pop("identmatrix"), QTransform())); });
    op("defaultmatrix", [this] { push(fillMatrix(pop("defaultmatrix"), QTransform())); });
    op("initmatrix", [this] { m_gs.ctm = QTransform(); });
    op("currentmatrix", [this] { push(fillMatrix(pop("currentmatrix"), m_gs.ctm)); });
    op("setmatrix", [this] { m_gs.ctm = toMatrix(pop("setmatrix")); });
    op("concat", [this] { m_gs.ctm = toMatrix(pop("concat")) * m_gs.ctm; });
    op("concatmatrix", [this] { Value out = pop("concatmatrix"); const QTransform b = toMatrix(pop("concatmatrix")), a = toMatrix(pop("concatmatrix")); push(fillMatrix(out, a * b)); });
    op("invertmatrix", [this] { Value out = pop("invertmatrix"); const QTransform a = toMatrix(pop("invertmatrix")); push(fillMatrix(out, a.inverted())); });
    op("translate", [this] { if (!m_ops.empty() && top().type == Value::Array) { Value m = pop(); const double y = popNum("translate"), x = popNum("translate"); push(fillMatrix(m, QTransform::fromTranslate(x, y))); } else { const double y = popNum("translate"), x = popNum("translate"); m_gs.ctm = QTransform::fromTranslate(x, y) * m_gs.ctm; } });
    op("scale", [this] { if (!m_ops.empty() && top().type == Value::Array) { Value m = pop(); const double y = popNum("scale"), x = popNum("scale"); push(fillMatrix(m, QTransform::fromScale(x, y))); } else { const double y = popNum("scale"), x = popNum("scale"); m_gs.ctm = QTransform::fromScale(x, y) * m_gs.ctm; } });
    op("rotate", [this] { if (!m_ops.empty() && top().type == Value::Array) { Value m = pop(); const double a = popNum("rotate"); QTransform t; t.rotate(a); push(fillMatrix(m, t)); } else { const double a = popNum("rotate"); QTransform t; t.rotate(a); m_gs.ctm = t * m_gs.ctm; } });
    auto xform = [&](const char *name, bool delta, bool inverse) {
        op(name, [this, name, delta, inverse] {
            QTransform m = m_gs.ctm;
            if (!m_ops.empty() && top().type == Value::Array) { Value mv = pop(); m = QTransform(mv.at(0).number(), mv.at(1).number(), mv.at(2).number(), mv.at(3).number(), mv.at(4).number(), mv.at(5).number()); }
            const double y = popNum(name), x = popNum(name);
            if (inverse) m = m.inverted();
            QPointF p = delta ? m.map(QPointF(x, y)) - m.map(QPointF(0, 0)) : m.map(QPointF(x, y));
            push(Value::real(p.x())); push(Value::real(p.y()));
        });
    };
    xform("transform", false, false); xform("itransform", false, true); xform("dtransform", true, false); xform("idtransform", true, true);
    // paths
    op("newpath", [this] { m_gs.path = QPainterPath(); m_gs.hasCurrent = false; });
    op("moveto", [this] { const double y = popNum("moveto"), x = popNum("moveto"); moveTo(x, y); });
    op("rmoveto", [this] { const double y = popNum("rmoveto"), x = popNum("rmoveto"); needCurrent("rmoveto"); const QPointF c = user(m_gs.current); moveTo(c.x() + x, c.y() + y); });
    op("lineto", [this] { const double y = popNum("lineto"), x = popNum("lineto"); lineTo(x, y); });
    op("rlineto", [this] { const double y = popNum("rlineto"), x = popNum("rlineto"); needCurrent("rlineto"); const QPointF c = user(m_gs.current); lineTo(c.x() + x, c.y() + y); });
    op("curveto", [this] { const double y3 = popNum("curveto"), x3 = popNum("curveto"), y2 = popNum("curveto"), x2 = popNum("curveto"), y1 = popNum("curveto"), x1 = popNum("curveto"); curveTo(x1, y1, x2, y2, x3, y3); });
    op("rcurveto", [this] { const double y3 = popNum("rcurveto"), x3 = popNum("rcurveto"), y2 = popNum("rcurveto"), x2 = popNum("rcurveto"), y1 = popNum("rcurveto"), x1 = popNum("rcurveto"); needCurrent("rcurveto"); const QPointF c = user(m_gs.current); curveTo(c.x() + x1, c.y() + y1, c.x() + x2, c.y() + y2, c.x() + x3, c.y() + y3); });
    op("closepath", [this] { if (m_gs.path.elementCount()) { m_gs.path.closeSubpath(); /* current point returns to the subpath start */ for (int i = m_gs.path.elementCount() - 1; i >= 0; --i) if (m_gs.path.elementAt(i).type == QPainterPath::MoveToElement) { m_gs.current = QPointF(m_gs.path.elementAt(i).x, m_gs.path.elementAt(i).y); break; } } });
    op("arc", [this] { const double a2 = popNum("arc"), a1 = popNum("arc"), r = popNum("arc"), y = popNum("arc"), x = popNum("arc"); arc(x, y, r, a1, a2, true); });
    op("arcn", [this] { const double a2 = popNum("arcn"), a1 = popNum("arcn"), r = popNum("arcn"), y = popNum("arcn"), x = popNum("arcn"); arc(x, y, r, a1, a2, false); });
    op("arct", [this] { const double r = popNum("arct"), y2 = popNum("arct"), x2 = popNum("arct"), y1 = popNum("arct"), x1 = popNum("arct"); needCurrent("arct"); Q_UNUSED(r); const QPointF c = user(m_gs.current); Q_UNUSED(c); lineTo(x1, y1); lineTo(x2, y2); });
    op("arcto", [this] { const double r = popNum("arcto"), y2 = popNum("arcto"), x2 = popNum("arcto"), y1 = popNum("arcto"), x1 = popNum("arcto"); needCurrent("arcto"); Q_UNUSED(r); lineTo(x1, y1); lineTo(x2, y2); for (int i = 0; i < 4; ++i) push(Value::real(0)); });
    op("currentpoint", [this] { needCurrent("currentpoint"); const QPointF c = user(m_gs.current); push(Value::real(c.x())); push(Value::real(c.y())); });
    op("pathbbox", [this] { const QRectF b = m_gs.ctm.inverted().mapRect(m_gs.path.controlPointRect()); push(Value::real(b.left())); push(Value::real(b.top())); push(Value::real(b.right())); push(Value::real(b.bottom())); });
    op("flattenpath", [this] { });
    op("reversepath", [this] { m_gs.path = m_gs.path.toReversed(); });
    op("strokepath", [this] { });
    op("clippath", [this] { QPainterPath p; if (!m_gs.clips.empty()) p = m_gs.clips.back(); else p.addRect(m_pageBox); m_gs.path = p; });
    op("initclip", [this] { });
    op("rectfill", [this] { if (!m_ops.empty() && top().type == Value::Array) { const Value a = pop(); for (int i = 0; i + 3 < a.arrLen; i += 4) { QPainterPath p; p.addPolygon(m_gs.ctm.map(QRectF(a.at(i).number(), a.at(i + 1).number(), a.at(i + 2).number(), a.at(i + 3).number()))); BUILDER.fillPath(p, QTransform(), paint(), false, 1); } return; } const double h = popNum("rectfill"), w = popNum("rectfill"), y = popNum("rectfill"), x = popNum("rectfill"); QPainterPath p; p.addPolygon(m_gs.ctm.map(QRectF(x, y, w, h))); p.closeSubpath(); BUILDER.fillPath(p, QTransform(), paint(), false, 1); });
    op("rectstroke", [this] { if (!m_ops.empty() && top().type == Value::Array) pop(); const double h = popNum("rectstroke"), w = popNum("rectstroke"), y = popNum("rectstroke"), x = popNum("rectstroke"); QPainterPath p; p.addPolygon(m_gs.ctm.map(QRectF(x, y, w, h))); p.closeSubpath(); BUILDER.strokePath(p, QTransform(), paint(), devicePen(), 1); });
    op("rectclip", [this] { if (!m_ops.empty() && top().type == Value::Array) { const Value a = pop(); QPainterPath p; for (int i = 0; i + 3 < a.arrLen; i += 4) p.addPolygon(m_gs.ctm.map(QRectF(a.at(i).number(), a.at(i + 1).number(), a.at(i + 2).number(), a.at(i + 3).number()))); m_gs.path = p; clipPath(false); m_gs.path = QPainterPath(); return; } const double h = popNum("rectclip"), w = popNum("rectclip"), y = popNum("rectclip"), x = popNum("rectclip"); QPainterPath p; p.addPolygon(m_gs.ctm.map(QRectF(x, y, w, h))); m_gs.path = p; clipPath(false); m_gs.path = QPainterPath(); m_gs.hasCurrent = false; });
    // painting
    op("fill", [this] { BUILDER.fillPath(m_gs.path, QTransform(), paint(), false, 1); m_gs.path = QPainterPath(); m_gs.hasCurrent = false; });
    op("eofill", [this] { BUILDER.fillPath(m_gs.path, QTransform(), paint(), true, 1); m_gs.path = QPainterPath(); m_gs.hasCurrent = false; });
    op("stroke", [this] { BUILDER.strokePath(m_gs.path, QTransform(), paint(), devicePen(), 1); m_gs.path = QPainterPath(); m_gs.hasCurrent = false; });
    op("clip", [this] { clipPath(false); });
    op("eoclip", [this] { clipPath(true); });
    op("image", [this] { imageOperator(false, false); });
    op("imagemask", [this] { imageOperator(true, false); });
    op("colorimage", [this] { imageOperator(false, true); });
    op("shfill", [this] { pop("shfill"); });
    op("showpage", [this] { m_showpage = true; });
    op("copypage", [this] { }); op("erasepage", [this] { });
    op("ucache", [this] { }); op("setucacheparams", [this] { while (!m_ops.empty()) { if (pop().type == Value::Mark) break; } }); op("ucachestatus", [this] { push(Value::mark()); for (int i = 0; i < 5; ++i) push(Value::integer(0)); });
    op("execform", [this] { const Value f = pop("execform"); if (f.type == Value::Dict) { const Value *proc = f.dict->get("PaintProc"); const Value *m = f.dict->get("Matrix"); gsave(); if (m && m->type == Value::Array && m->arrLen >= 6) m_gs.ctm = QTransform(m->at(0).number(), m->at(1).number(), m->at(2).number(), m->at(3).number(), m->at(4).number(), m->at(5).number()) * m_gs.ctm; if (proc) { push(f); execValue(*proc); } grestore(); } });
    // fonts
    op("findfont", [this] {
        const Value n = pop("findfont");
        if (const Value *f = m_fontDirectory->get(n.keyString())) { push(*f); return; }
        FontInfo f = builtinFont(n.keyString(), 1);
        push(Value::dictionary(f.dict));
    });
    op("scalefont", [this] { const double s = popNum("scalefont"); const Value f = pop("scalefont"); if (f.type != Value::Dict) fail("typecheck", "scalefont"); DictPtr d = std::make_shared<DictData>(*f.dict); const Value *fm = d->get("FontMatrix"); QTransform m = fm && fm->type == Value::Array && fm->arrLen >= 6 ? QTransform(fm->at(0).number(), fm->at(1).number(), fm->at(2).number(), fm->at(3).number(), fm->at(4).number(), fm->at(5).number()) : QTransform(0.001, 0, 0, 0.001, 0, 0); m = m * QTransform::fromScale(s, s); d->put("FontMatrix", Value::array({Value::real(m.m11()), Value::real(m.m12()), Value::real(m.m21()), Value::real(m.m22()), Value::real(m.dx()), Value::real(m.dy())})); push(Value::dictionary(d)); });
    op("makefont", [this] { const Value mv = pop("makefont"); const Value f = pop("makefont"); if (f.type != Value::Dict) fail("typecheck", "makefont"); DictPtr d = std::make_shared<DictData>(*f.dict); const Value *fm = d->get("FontMatrix"); QTransform m = fm && fm->type == Value::Array && fm->arrLen >= 6 ? QTransform(fm->at(0).number(), fm->at(1).number(), fm->at(2).number(), fm->at(3).number(), fm->at(4).number(), fm->at(5).number()) : QTransform(0.001, 0, 0, 0.001, 0, 0); const QTransform t = mv.type == Value::Array && mv.arrLen >= 6 ? QTransform(mv.at(0).number(), mv.at(1).number(), mv.at(2).number(), mv.at(3).number(), mv.at(4).number(), mv.at(5).number()) : QTransform(); m = m * t; d->put("FontMatrix", Value::array({Value::real(m.m11()), Value::real(m.m12()), Value::real(m.m21()), Value::real(m.m22()), Value::real(m.dx()), Value::real(m.dy())})); push(Value::dictionary(d)); });
    op("setfont", [this] { const Value f = pop("setfont"); if (f.type != Value::Dict) fail("typecheck", "setfont"); m_gs.font = fontFromDict(f.dict); });
    op("selectfont", [this] { const Value s = pop("selectfont"); const Value n = pop("selectfont"); Value f; if (const Value *ff = m_fontDirectory->get(n.keyString())) f = *ff; else f = Value::dictionary(builtinFont(n.keyString(), 1).dict); push(f); push(s); callNamed(s.type == Value::Array ? "makefont" : "scalefont"); callNamed("setfont"); });
    op("currentfont", [this] { push(Value::dictionary(m_gs.font.dict)); });
    op("rootfont", [this] { push(Value::dictionary(m_gs.font.dict)); });
    op("definefont", [this] { const Value f = pop("definefont"), k = pop("definefont"); if (f.type == Value::Dict) { f.dict->put("FID", Value::integer(qint64(m_fontDirectory->map.size()))); m_fontDirectory->put(k.keyString(), f); } push(f); });
    op("undefinefont", [this] { m_fontDirectory->map.erase(pop("undefinefont").keyString()); });
    op("show", [this] { const Value s = pop("show"); showString(s.bytes()); });
    op("ashow", [this] { const Value s = pop("ashow"); const double ay = popNum("ashow"), ax = popNum("ashow"); showString(s.bytes(), ax, ay); });
    op("widthshow", [this] { const Value s = pop("widthshow"); const int c = popInt("widthshow"); const double cy = popNum("widthshow"), cx = popNum("widthshow"); showString(s.bytes(), 0, 0, c, cx, cy); });
    op("awidthshow", [this] { const Value s = pop("awidthshow"); const double ay = popNum("awidthshow"), ax = popNum("awidthshow"); const int c = popInt("awidthshow"); const double cy = popNum("awidthshow"), cx = popNum("awidthshow"); showString(s.bytes(), ax, ay, c, cx, cy); });
    op("kshow", [this] { const Value s = pop("kshow"); const Value proc = pop("kshow"); const QByteArray b = s.bytes(); for (int i = 0; i < b.size(); ++i) { showString(b.mid(i, 1)); if (i + 1 < b.size()) { push(Value::integer(uchar(b[i]))); push(Value::integer(uchar(b[i + 1]))); execValue(proc); } } });
    op("xshow", [this] { const Value s = pop("xshow"); const Value nums = pop("xshow"); const QByteArray b = s.bytes(); std::vector<QPointF> d; for (int i = 0; i < b.size(); ++i) d.push_back(QPointF(nums.at(i).number(), 0)); showString(b, 0, 0, -1, 0, 0, &d); });
    op("yshow", [this] { const Value s = pop("yshow"); const Value nums = pop("yshow"); const QByteArray b = s.bytes(); std::vector<QPointF> d; for (int i = 0; i < b.size(); ++i) d.push_back(QPointF(0, nums.at(i).number())); showString(b, 0, 0, -1, 0, 0, &d); });
    op("xyshow", [this] { const Value s = pop("xyshow"); const Value nums = pop("xyshow"); const QByteArray b = s.bytes(); std::vector<QPointF> d; for (int i = 0; i < b.size(); ++i) d.push_back(QPointF(nums.at(2 * i).number(), nums.at(2 * i + 1).number())); showString(b, 0, 0, -1, 0, 0, &d); });
    op("cshow", [this] { const Value s = pop("cshow"); const Value proc = pop("cshow"); const QByteArray b = s.bytes(); for (char c : b) { const QPointF w = stringWidth(QByteArray(1, c)); push(Value::integer(uchar(c))); push(Value::real(w.x())); push(Value::real(w.y())); execValue(proc); } });
    op("stringwidth", [this] { const Value s = pop("stringwidth"); const QPointF w = stringWidth(s.bytes()); push(Value::real(w.x())); push(Value::real(w.y())); });
    op("charpath", [this] { pop("charpath"); const Value s = pop("charpath"); charPath(s.bytes()); });
    op("setcharwidth", [this] { const double wy = popNum("setcharwidth"), wx = popNum("setcharwidth"); m_charWidth = QPointF(wx, wy); });
    op("setcachedevice", [this] { for (int i = 0; i < 4; ++i) popNum("setcachedevice"); const double wy = popNum("setcachedevice"), wx = popNum("setcachedevice"); m_charWidth = QPointF(wx, wy); });
    op("setcachedevice2", [this] { for (int i = 0; i < 8; ++i) popNum("setcachedevice2"); const double wy = popNum("setcachedevice2"), wx = popNum("setcachedevice2"); m_charWidth = QPointF(wx, wy); });
    op("cachestatus", [this] { for (int i = 0; i < 7; ++i) push(Value::integer(0)); });
    op("setcachelimit", [this] { pop(); }); op("setcacheparams", [this] { while (!m_ops.empty()) { if (pop().type == Value::Mark) break; } }); op("currentcacheparams", [this] { push(Value::mark()); push(Value::integer(0)); push(Value::integer(0)); });
    // files and filters
    op("currentfile", [this] { Value v; v.type = Value::File; v.file = m_file; push(v); });
    op("closefile", [this] { pop("closefile"); });
    op("flushfile", [this] { pop("flushfile"); }); op("flush", [this] { });
    op("resetfile", [this] { pop("resetfile"); });
    op("status", [this] { const Value v = pop("status"); if (v.type == Value::File) push(Value::boolean(true)); else push(Value::boolean(false)); });
    op("bytesavailable", [this] { pop("bytesavailable"); push(Value::integer(-1)); });
    op("readstring", [this] { Value s = pop("readstring"); const Value f = pop("readstring"); if (f.type != Value::File || s.type != Value::String) fail("typecheck", "readstring"); QByteArray data; if (f.file->isFilter) data = f.file->readAll(s.strLen); else { m_scanner.skipOneSpace(); data = m_scanner.readRaw(s.strLen); } for (int i = 0; i < data.size(); ++i) s.str->bytes[s.strStart + i] = data[i]; Value sub = s; sub.strLen = data.size(); push(sub); push(Value::boolean(data.size() == s.strLen)); });
    op("readhexstring", [this] { Value s = pop("readhexstring"); const Value f = pop("readhexstring"); if (f.type != Value::File || s.type != Value::String) fail("typecheck", "readhexstring"); QByteArray hex; if (f.file->isFilter) { while (hex.size() < s.strLen * 2 && !f.file->eof) { const QByteArray c = f.file->readAll(1); if (c.isEmpty()) break; if (isxdigit(uchar(c[0]))) hex += c; } } else { while (hex.size() < s.strLen * 2 && !m_scanner.atEnd()) { const char c = m_scanner.source()[m_scanner.pos++]; if (isxdigit(uchar(c))) hex += c; else if (c == '>') break; } } const QByteArray data = QByteArray::fromHex(hex); for (int i = 0; i < data.size(); ++i) s.str->bytes[s.strStart + i] = data[i]; Value sub = s; sub.strLen = data.size(); push(sub); push(Value::boolean(data.size() == s.strLen)); });
    op("readline", [this] { Value s = pop("readline"); const Value f = pop("readline"); if (f.type != Value::File) fail("typecheck", "readline"); const QByteArray line = m_scanner.readLine().left(s.strLen); for (int i = 0; i < line.size(); ++i) s.str->bytes[s.strStart + i] = line[i]; Value sub = s; sub.strLen = line.size(); push(sub); push(Value::boolean(!m_scanner.atEnd())); });
    op("read", [this] { const Value f = pop("read"); if (f.type != Value::File) fail("typecheck", "read"); const QByteArray c = f.file->readAll(1); if (c.isEmpty()) push(Value::boolean(false)); else { push(Value::integer(uchar(c[0]))); push(Value::boolean(true)); } });
    op("filter", [this] { const Value name = pop("filter"); std::vector<Value> params; Value src = pop("filter"); while (src.type != Value::File && src.type != Value::String && src.type != Value::Array && !m_ops.empty()) { params.push_back(src); src = pop("filter"); } Value v; v.type = Value::File; v.file = makeFilter(name.keyString().replace("/", ""), src); push(v); });
    op("file", [this] { pop("file"); pop("file"); Value v; v.type = Value::File; v.file = std::make_shared<FileData>(); v.file->isFilter = true; push(v); });
    op("print", [this] { pop("print"); }); op("=", [this] { pop("="); }); op("==", [this] { pop("=="); }); op("stack", [this] { }); op("pstack", [this] { }); op("echo", [this] { pop("echo"); });
    op("eexec", [this] {
        // An encrypted Type 1 font program follows; skip it up to its
        // closing cleartomark and forget the font (system fonts stand in).
        if (m_report) m_report->add("eps.font-program", "changed", 1, QStringLiteral("PostScript byte %1").arg(m_scanner.pos), "An embedded Type 1 font program was skipped; text uses a system font.");
        pop("eexec");
        const int at = m_scanner.source().indexOf("cleartomark", m_scanner.pos);
        m_scanner.pos = at < 0 ? m_scanner.source().size() : at + int(strlen("cleartomark"));
        while (!m_ops.empty()) { if (pop().type == Value::Mark) break; }
    });
    op("internaldict", [this] { pop("internaldict"); push(Value::dictionary(std::make_shared<DictData>())); });
    // resources
    op("findresource", [this] { const Value cat = pop("findresource"), key = pop("findresource"); const QByteArray c = cat.keyString(); if (c == "Font") { push(key); callNamed("findfont"); return; } if (c == "ColorSpace") { push(Value::array({Value::lit(key.keyString())})); return; } if (c == "Encoding") { push(key.keyString() == "ISOLatin1Encoding" ? isoLatin1Encoding() : standardEncoding()); return; } if (c == "ProcSet") { push(Value::dictionary(std::make_shared<DictData>())); return; } if (const Value *v = lookup(key.keyString())) { push(*v); return; } push(Value::dictionary(std::make_shared<DictData>())); });
    op("defineresource", [this] { const Value cat = pop("defineresource"); const Value inst = pop("defineresource"), key = pop("defineresource"); if (cat.keyString() == "Font" && inst.type == Value::Dict) m_fontDirectory->put(key.keyString(), inst); else def(key.keyString(), inst); push(inst); });
    op("undefineresource", [this] { pop(); pop(); });
    op("resourcestatus", [this] { const Value cat = pop("resourcestatus"), key = pop("resourcestatus"); const bool known = cat.keyString() == "Font" || cat.keyString() == "ColorSpace" || cat.keyString() == "Encoding" || cat.keyString() == "ProcSet" || lookup(key.keyString()); if (known) { push(Value::integer(0)); push(Value::integer(0)); push(Value::boolean(true)); } else push(Value::boolean(false)); });
    op("resourceforall", [this] { pop(); pop(); pop(); pop(); });
    // misc
    op("usertime", [this] { push(Value::integer(0)); }); op("realtime", [this] { push(Value::integer(0)); });
    op("vmstatus", [this] { push(Value::integer(0)); push(Value::integer(1000000)); push(Value::integer(100000000)); });
    op("vmreclaim", [this] { pop(); }); op("setvmthreshold", [this] { pop(); });
    op("setsystemparams", [this] { pop(); }); op("setuserparams", [this] { pop(); }); op("currentsystemparams", [this] { push(Value::dictionary(std::make_shared<DictData>())); }); op("currentuserparams", [this] { push(Value::dictionary(std::make_shared<DictData>())); });
    op("setdevparams", [this] { pop(); pop(); }); op("currentdevparams", [this] { pop(); push(Value::dictionary(std::make_shared<DictData>())); });
    op("cvrs", [this] { Value s = pop("cvrs"); if (s.type != Value::String || !s.str) fail("typecheck", "cvrs"); const int radix = popInt("cvrs"); if (radix < 2 || radix > 36) fail("rangecheck", "cvrs"); const qint64 v = popTrunc64("cvrs"); const QByteArray t = QByteArray::number(v, radix).toUpper().left(s.strLen); for (int i = 0; i < t.size(); ++i) s.str->bytes[s.strStart + i] = t[i]; s.strLen = t.size(); push(s); });
    op("languagelevel", [this] { push(Value::integer(2)); });
    op("null", [this] { push(Value()); });
    op("version", [this] { push(Value::string("3010")); });
    op("noop", [this] { });
    op("startjob", [this] { pop(); pop(); push(Value::boolean(false)); });
    op("exitserver", [this] { pop(); });
    op("setjobname", [this] { pop(); });
    op("deletefile", [this] { pop(); }); op("renamefile", [this] { pop(); pop(); });
    op("run", [this] { pop("run"); });
    op("defaultmatrix", [this] { push(fillMatrix(pop("defaultmatrix"), QTransform())); });
    op("setcolorrendering", [this] { pop(); }); op("currentcolorrendering", [this] { push(Value::dictionary(std::make_shared<DictData>())); });
    op("glyphshow", [this] { const Value g = pop("glyphshow"); const QString t = glyphNameToText(g.keyString()); if (!t.isEmpty()) showString(t.toLatin1()); });
    // Reader limitations must escape an enclosing PostScript `stopped` too.
    // Harmless output/cache hints remain separate from appearance, resources
    // and control-flow operations, which would otherwise change silently.
    for (const char *name : {"shfill", "strokepath", "flattenpath", "initclip", "arct", "arcto",
            "settransfer", "setcolortransfer", "setscreen", "setcolorscreen", "sethalftone",
            "setblackgeneration", "setundercolorremoval", "setcolorrendering", "nulldevice",
            "setpagedevice", "erasepage", "copypage", "run", "file", "resourceforall",
            "undefineresource", "setglobal", "setshared", "setsystemparams", "setuserparams",
            "setdevparams", "deletefile", "renamefile", "setcmykcolor"})
        op(name, [this, name] { unsupported(name); });
    op("setoverprint", [this] { if (pop("setoverprint").i) unsupported("setoverprint"); });
    op("setstrokeadjust", [this] { if (pop("setstrokeadjust").i) unsupported("setstrokeadjust"); });
}

struct EpsContainer {
    QByteArray ps;
    QByteArray editingTail;
    QRectF box{0, 0, 612, 792};
    bool bounded = false;
};
EpsContainer readContainer(const QByteArray &bytes) {
    auto invalid = [](const char *why) { throw std::runtime_error(why); };
    EpsContainer out;
    out.ps = bytes;
    if (bytes.startsWith(QByteArray::fromHex("c5d0d3c6"))) {
        if (bytes.size() < 30) invalid("Truncated binary EPS header.");
        struct Region { quint64 offset, length; } regions[3];
        for (int i = 0; i < 3; ++i) {
            const auto *p = reinterpret_cast<const uchar *>(bytes.constData()) + 4 + 8*i;
            regions[i] = {qFromLittleEndian<quint32>(p), qFromLittleEndian<quint32>(p+4)};
            const auto &r = regions[i];
            if ((!r.offset) != (!r.length) || (r.length && (r.offset < 30 || r.offset + r.length > quint64(bytes.size()))))
                invalid("Invalid binary EPS section offset or length.");
            for (int j = 0; j < i; ++j)
                if (r.length && regions[j].length && r.offset < regions[j].offset + regions[j].length && regions[j].offset < r.offset + r.length)
                    invalid("Overlapping binary EPS sections.");
        }
        if (!regions[0].length) invalid("Binary EPS has no PostScript section.");
        out.ps = bytes.mid(qsizetype(regions[0].offset), qsizetype(regions[0].length));
    }
    if (!out.ps.startsWith("%!")) invalid("The EPS container has no PostScript header.");
    struct Bounds { bool declared = false, deferred = false, resolved = false; QRectF rect; } regular, high;
    // Illustrator 5-8 files describe the artboard, not just the artwork:
    // its size, and its centre through the (degenerate) template box.
    QSizeF artSize; QPointF templateCentre; bool artSized = false, templated = false;
    qsizetype pos = 0, firstEnd = 0;
    int nesting = 0, literal = 0;
    bool header = true, trailer = false, eps = false, hex = false, ascii85 = false, escaped = false;
    int adobeAscii85Image = 0; // 1: AGM img; 2: dictionary idximg/sepimg
    auto line = [&]() {
        const qsizetype start = pos;
        while (pos < out.ps.size() && out.ps[pos] != '\n' && out.ps[pos] != '\r') ++pos;
        QByteArray value = out.ps.mid(start, pos-start);
        if (pos < out.ps.size()) {
            const char end = out.ps[pos++];
            if (pos < out.ps.size() && ((end == '\r' && out.ps[pos] == '\n') || (end == '\n' && out.ps[pos] == '\r'))) ++pos;
        }
        return value;
    };
    const auto first = line(); firstEnd = pos; eps = first.contains("EPSF-");
    while (pos < out.ps.size()) {
        ReadBudget::checkpoint();
        const auto raw = line();
        const auto text = raw.trimmed();
        const bool comment = !literal && !hex && raw.startsWith('%');
        if (!literal && !hex && raw.startsWith("Adobe_AGM_Image/AGMIMG_fl "))
            adobeAscii85Image = raw.startsWith("Adobe_AGM_Image/AGMIMG_fl cf /ASCII85Decode fl ");
        if (!literal && !hex && raw=="/DS cf /ASCII85Decode fl /RunLengthDecode filter")
            adobeAscii85Image = 2;
        if (comment && (raw.startsWith("%%BeginBinary:") || raw.startsWith("%%BeginData:"))) {
            const auto fields = raw.mid(raw.indexOf(':')+1).simplified().split(' ');
            bool ok = false; const qint64 count = fields.value(0).toLongLong(&ok);
            if (!ok || count < 0 || count > out.ps.size()) invalid("Invalid EPS binary/data count.");
            // Adobe AGM writes a sentinel count of 1 before an ASCII85 image.
            // Its bytes are consumed by img, not parsed as PostScript strings.
            // Validate the complete encoded block before looking for any DSC
            // boundary, including the EOF preceding native Illustrator data.
            if (adobeAscii85Image && raw.startsWith("%%BeginBinary:") && count == 1) {
                const auto operation=line().trimmed();
                if (adobeAscii85Image==1 ? operation!="img" : operation!="idximg" && operation!="sepimg")
                    invalid("Invalid Adobe EPS image data operator.");
                adobeAscii85Image = 0;
                int digits = 0; quint64 tuple = 0; bool ended = false;
                while (pos < out.ps.size()) {
                    if ((pos & 4095) == 0) ReadBudget::checkpoint();
                    const uchar c = uchar(out.ps[pos++]);
                    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == 0) continue;
                    if (c == '~') {
                        if (pos >= out.ps.size() || out.ps[pos++] != '>' || digits == 1) invalid("Invalid Adobe EPS image data terminator.");
                        if (digits) {
                            while (digits++ < 5) tuple = tuple * 85 + 84;
                            if (tuple > 0xffffffffULL) invalid("Adobe EPS image data tuple overflows.");
                        }
                        ended = true; break;
                    }
                    if (c == 'z' && digits == 0) continue;
                    if (c < '!' || c > 'u') invalid("Invalid Adobe EPS image data encoding.");
                    tuple = tuple * 85 + c - '!';
                    if (++digits == 5) {
                        if (tuple > 0xffffffffULL) invalid("Adobe EPS image data tuple overflows.");
                        digits = 0; tuple = 0;
                    }
                }
                if (!ended || !line().trimmed().isEmpty()) invalid("Truncated Adobe EPS image data.");
                QByteArray end;
                do { end = line(); } while (end.trimmed().isEmpty() && pos < out.ps.size());
                if (end != "%%EndBinary") invalid("Missing Adobe EPS image data boundary.");
                continue;
            }
            adobeAscii85Image = 0;
            if (fields.contains("Lines")) {
                for (qint64 i = 0; i < count; ++i) { if (pos >= out.ps.size()) invalid("Truncated EPS data block."); line(); }
            } else {
                if (count > out.ps.size()-pos) invalid("Truncated EPS binary block.");
                pos += qsizetype(count);
            }
            continue;
        }
        if (comment && raw.startsWith("%%BeginPreview:")) {
            bool ended = false;
            while (pos < out.ps.size()) { ReadBudget::checkpoint(); if (line().startsWith("%%EndPreview")) { ended = true; break; } }
            if (!ended) invalid("Unterminated EPS preview.");
            continue;
        }
        if (comment && (raw.startsWith("%%BeginDocument:") || raw.startsWith("%%BeginFile:"))) {
            if (++nesting > 128) invalid("EPS document nesting exceeds 128 levels.");
            header = false; continue;
        }
        if (comment && (raw.startsWith("%%EndDocument") || raw.startsWith("%%EndFile"))) {
            if (!nesting) invalid("Unmatched EPS document boundary.");
            --nesting; continue;
        }
        if (comment && !nesting) {
            if (raw.startsWith("%%Trailer")) { trailer = true; header = false; continue; }
            if (text == "%%EOF") { out.editingTail=out.ps.mid(pos); break; }
            if (raw.startsWith("%%EndComments")) { header = false; continue; }
            if (header && (raw.startsWith("%AI5_ArtSize:") || raw.startsWith("%AI3_TemplateBox:"))) {
                const auto fields = raw.mid(raw.indexOf(':')+1).simplified().split(' ');
                double v[4] = {0, 0, 0, 0}; bool ok = fields.size() >= (raw.startsWith("%AI5_ArtSize:") ? 2 : 4);
                for (int i = 0; ok && i < std::min(4, int(fields.size())); ++i) { v[i] = fields[i].toDouble(&ok); ok = ok && std::isfinite(v[i]) && std::abs(v[i]) < 1e6; }
                if (ok && raw.startsWith("%AI5_ArtSize:") && v[0] > 0 && v[1] > 0) { artSize = QSizeF(v[0], v[1]); artSized = true; }
                else if (ok && raw.startsWith("%AI3_TemplateBox:")) { templateCentre = QPointF((v[0] + v[2]) / 2, (v[1] + v[3]) / 2); templated = true; }
                continue;
            }
            Bounds *b = raw.startsWith("%%BoundingBox:") ? &regular : raw.startsWith("%%HiResBoundingBox:") ? &high : nullptr;
            if (b && (header || trailer)) {
                const auto value = raw.mid(raw.indexOf(':')+1).simplified();
                if (value == "(atend)" && header) { b->declared = true; b->deferred = !b->resolved; continue; }
                const auto fields = value.split(' ');
                if (fields.size() != 4) invalid("Invalid EPS bounding box.");
                double v[4];
                for (int i = 0; i < 4; ++i) {
                    bool ok = false; v[i] = fields[i].toDouble(&ok);
                    if (!ok || !std::isfinite(v[i]) || std::abs(v[i]) > 1e9) invalid("Invalid EPS bounding-box coordinate.");
                }
                if (v[2] <= v[0] || v[3] <= v[1]) invalid("EPS bounding box has no positive area.");
                const QRectF rect(v[0],v[1],v[2]-v[0],v[3]-v[1]);
                if (b->resolved && b->rect != rect) invalid("Conflicting enclosing EPS bounding boxes.");
                if (header || b->deferred) { b->declared = true; b->resolved = true; b->rect = rect; }
                continue;
            }
        }
        if (!comment && !text.isEmpty()) header = false;
        // DSC-like lines inside multiline PostScript strings are not comments.
        if (!comment) for (qsizetype i = 0; i < raw.size(); ++i) {
            const char c = raw[i];
            if (literal) {
                if (escaped) { escaped = false; continue; }
                if (c == '\\') escaped = true;
                else if (c == '(') ++literal;
                else if (c == ')') --literal;
            } else if (hex) { if (c == '>' && (!ascii85 || (i>0 && raw[i-1]=='~'))) {hex=false;ascii85=false;} }
            else if (c == '%') break;
            else if (c == '(') literal = 1;
            else if (c == '<') { if (i+1 < raw.size() && raw[i+1] == '<') ++i; else {hex=true;ascii85=i+1<raw.size() && raw[i+1]=='~';} }
        }
        escaped = false;
    }
    if (nesting) invalid("Unterminated embedded EPS document.");
    if ((regular.declared && !regular.resolved) || (high.declared && !high.resolved)) invalid("EPS trailer did not resolve its bounding box.");
    if (eps && !regular.resolved) invalid("EPS has no enclosing BoundingBox comment.");
    out.bounded = high.resolved || regular.resolved;
    if (out.bounded) {
        out.box = high.resolved ? high.rect : regular.rect;
        // A legacy Illustrator file opens on its artboard, with the artwork
        // where it was drawn. Illustrator anchors the template centre against
        // the integer bounding box, half a point right of and below the true
        // centre; the page is the artboard rather than the artwork's bounds.
        if (artSized && templated) {
            const QRectF artboard(templateCentre.x() - 0.5 - artSize.width() / 2, templateCentre.y() + 0.5 - artSize.height() / 2, artSize.width(), artSize.height());
            if (artboard.isValid()) { out.box = artboard; regular.resolved = false; high.resolved = true; high.rect = artboard; }
        }
        // Some converters do not crop (atend) correctly. Supply resolved root
        // bounds before the original header; embedded bounds remain untouched.
        const auto b = out.box;
        QByteArray explicitBounds = "%%BoundingBox: " + QByteArray::number(std::floor(b.left()),'f',0) + ' ' + QByteArray::number(std::floor(b.top()),'f',0)
            + ' ' + QByteArray::number(std::ceil(b.right()),'f',0) + ' ' + QByteArray::number(std::ceil(b.bottom()),'f',0) + '\n';
        // Use the declared integer box when present, since HiRes may be smaller.
        if (regular.resolved) explicitBounds = "%%BoundingBox: " + QByteArray::number(regular.rect.left(),'g',17) + ' ' + QByteArray::number(regular.rect.top(),'g',17)
            + ' ' + QByteArray::number(regular.rect.right(),'g',17) + ' ' + QByteArray::number(regular.rect.bottom(),'g',17) + '\n';
        explicitBounds += "%%HiResBoundingBox: " + QByteArray::number(b.left(),'g',17) + ' ' + QByteArray::number(b.top(),'g',17)
            + ' ' + QByteArray::number(b.right(),'g',17) + ' ' + QByteArray::number(b.bottom(),'g',17) + '\n';
        out.ps.insert(firstEnd, explicitBounds);
        // The converter crops to the bounds only when the file calls itself EPS.
        if (!eps) { const auto first = out.ps.left(firstEnd).trimmed(); out.ps.replace(0, firstEnd, first + " EPSF-3.0\n"); }
    }
    return out;
}

}

// The Illustrator dialect program: the prolog (Adobe's procsets), embedded
// fonts, patterns, palettes and placed documents are dropped; pseudo
// comments become the operators they stand for; raster data moves in front
// of its operator as a hex string. Everything else is the artwork.
QByteArray illustratorProgram(const QByteArray &source) {
    QByteArray text = source; text.replace("\r\n", "\n"); text.replace('\r', '\n');
    QByteArray out; out.reserve(text.size());
    QByteArray skipUntil; bool raster = false, bodyMarked = false; QByteArray rasterHex, rasterOps;
    int pos = 0;
    while (pos < text.size()) {
        ReadBudget::checkpoint();
        int end = text.indexOf('\n', pos); if (end < 0) end = text.size();
        QByteArray line = text.mid(pos, end - pos); pos = end + 1;
        if (!skipUntil.isEmpty()) { if (line.startsWith(skipUntil)) skipUntil.clear(); continue; }
        if (raster) {
            if (line.startsWith("%AI5_EndRaster")) { out += '<' + rasterHex + ">\n" + rasterOps; raster = false; rasterHex.clear(); rasterOps.clear(); }
            else if (line.startsWith("%%")) {}
            else if (line.startsWith('%')) rasterHex += line.mid(1).trimmed();
            else rasterOps += line + '\n';
            continue;
        }
        if (line.startsWith("%%EOF")) break;
        if (line.startsWith("%%EndSetup") || line.startsWith("%%Page:") || line.startsWith("%AI5_BeginLayer")) { if (!bodyMarked) { out += "OVbody\n"; bodyMarked = true; } if (!line.startsWith("%AI5_BeginLayer")) continue; }
        if (line.startsWith("%%BeginProlog")) { skipUntil = "%%EndProlog"; continue; }
        if (line.startsWith("%%BeginResource")) { skipUntil = "%%EndResource"; continue; }
        if (line.startsWith("%AI3_BeginRider")) { skipUntil = "%AI3_EndRider"; continue; }
        if (line.startsWith("%%BeginFont")) { skipUntil = "%%EndFont"; continue; }
        // Brush tiles and setup plug-in objects are definitions drawn far off
        // the canvas, not artwork; the brushed paths themselves are in the body.
        if (line.startsWith("%AI8_BeginBrushPattern") || line.startsWith("%AI5_BeginBrushPattern")) { skipUntil = line.startsWith("%AI8") ? "%AI8_EndBrushPattern" : "%AI5_EndBrushPattern"; continue; }
        if (!bodyMarked && line.startsWith("%AI8_BeginPluginObject")) { skipUntil = "%AI8_EndPluginObject"; continue; }
        if (line.startsWith("%AI5_BeginPalette")) { skipUntil = "%AI5_EndPalette"; continue; }
        if (line.startsWith("%%BeginDocument")) { skipUntil = "%%EndDocument"; continue; }
        if (line.startsWith("%%BeginFile")) { skipUntil = "%%EndFile"; continue; }
        if (line.startsWith("%%BeginBinary")) { skipUntil = "%%EndBinary"; continue; }
        if (line.startsWith("%AI5_BeginRaster")) { raster = true; continue; }
        if (line.startsWith("%_")) line = line.mid(2);
        else if (line.startsWith('%')) continue;
        // A trailing pseudo comment is an operator of its own (%_Bs, %_Br).
        for (int at = line.indexOf("%_"); at >= 0; at = line.indexOf("%_", at + 1)) { line[at] = ' '; line[at + 1] = ' '; }
        // Procset initialisation and teardown belong to the dropped prolog.
        if (line.contains(" get exec") && (line.contains("/initialize") || line.contains("/terminate"))) continue;
        if (line.startsWith("Adobe_") || line.startsWith("AGM_")) continue;
        out += line; out += '\n';
    }
    return out;
}

namespace {
QString illustratorArtworkName(const QByteArray &bytes, bool xmlUid) {
    if(bytes.size()>32768)throw std::runtime_error("Illustrator artwork name exceeds 32 KiB.");
    QString encoded=QString::fromUtf8(bytes);
    const bool legacy=encoded.toUtf8()!=bytes;
    if(legacy) {
        // Illustrator reads non-UTF-8 XMLUID strings as literal MacRoman,
        // including underscores, XML-looking escapes and uniqueness suffixes.
        // Do not guess the author's OS code page.
        UErrorCode status=U_ZERO_ERROR;
        std::unique_ptr<UConverter,decltype(&ucnv_close)> codec(ucnv_open("macintosh",&status),ucnv_close);
        if(U_FAILURE(status)||!codec)throw std::runtime_error("Cannot decode legacy Illustrator artwork name.");
        encoded.resize(bytes.size());
        const int length=ucnv_toUChars(codec.get(),reinterpret_cast<UChar *>(encoded.data()),encoded.size(),bytes.constData(),bytes.size(),&status);
        if(U_FAILURE(status))throw std::runtime_error("Invalid legacy Illustrator artwork name.");
        encoded.resize(length);
    }
    // Adobe disambiguates duplicate XML identifiers with a 50-digit suffix.
    // Literal underscores in names are escaped, so decode only after this.
    static const QRegularExpression unique(QStringLiteral("_[0-9]{50}_$"));
    const bool escaped=xmlUid&&!legacy;
    if(escaped)encoded.remove(unique);
    QString name=escaped ? QString() : encoded;
    for(qsizetype i=0;escaped && i<encoded.size();) {
        if(encoded[i]!='_'){name+=encoded[i++];continue;}
        const qsizetype end=encoded.indexOf('_',i+2);
        if(i+2<encoded.size() && encoded[i+1]=='x' && end>=i+4 && end<=i+6) {
            const auto digits=encoded.mid(i+2,end-i-2);bool valid=true;
            for(QChar c:digits)valid &= (c>='0'&&c<='9')||(c>='A'&&c<='F')||(c>='a'&&c<='f');
            bool ok=false;const ushort value=digits.toUShort(&ok,16);
            if(valid&&ok){name+=QChar(value);i=end+1;continue;}
        }
        name+=' ';++i;
    }
    if(name.size()>4096)throw std::runtime_error("Illustrator artwork name exceeds 4096 characters.");
    for(qsizetype i=0;i<name.size();++i) {
        const QChar c=name[i];
        if(c.isHighSurrogate()){if(++i>=name.size()||!name[i].isLowSurrogate())throw std::runtime_error("Invalid Illustrator artwork name surrogate.");}
        else if(c.isLowSurrogate() || c.unicode()==0xfffe || c.unicode()==0xffff || (c.unicode()<32 && c!='\t' && c!='\n' && c!='\r'))
            throw std::runtime_error("Invalid XML character in Illustrator artwork name.");
    }
    return name;
}
}

// Retained setup blocks are data, not a route back into arbitrary prolog
// execution. Only the bounded TZ alias/re-encoding grammar is admitted.
static QByteArray illustratorEncodingProgram(const QByteArray &source) {
    const auto invalid=[] { throw std::runtime_error("Invalid Illustrator font encoding."); };
    // Scanner tolerates stray PostScript delimiters in general artwork.
    // A setup data record cannot silently discard them or parse procedures.
    for (qsizetype i=0;i<source.size();++i) {
        const auto ch=source[i];
        if (ch=='%') {while (i<source.size() && source[i]!='\r' && source[i]!='\n') ++i; continue;}
        if (QByteArray("(){}<>]").contains(ch) || (uchar(ch)<32 && ch!='\t' && ch!='\r' && ch!='\n')) invalid();
    }
    Scanner scanner(source); QList<Value> tokens;
    for (;;) {
        const auto token=scanner.next(); if (token.type==Value::Null) break;
        if (tokens.size()>=520) invalid();
        tokens.append(token);
    }
    if (!tokens.isEmpty() && tokens.first().type==Value::Name && tokens.first().exec && tokens.first().name=="[") tokens.removeFirst();
    const int count=tokens.size();
    const auto literal=[](const Value &value) {return value.type==Value::Name && !value.exec && !value.name.isEmpty() && value.name.size()<=512;};
    if (count<6 || !literal(tokens[count-6]) || !literal(tokens[count-5]) || tokens.last().type!=Value::Name || !tokens.last().exec || tokens.last().name!="TZ") invalid();
    for (int i=count-4;i<count-1;++i)
        if (!tokens[i].isNumber() || !std::isfinite(tokens[i].number()) || std::abs(tokens[i].number())>1e6) invalid();
    QByteArray code="[ "; int position=0;
    for (int i=0;i<count-6;++i) {
        const auto &value=tokens[i];
        if (value.type==Value::Int && value.i>=0 && value.i<256) {position=int(value.i); code+=QByteArray::number(value.i)+' ';}
        else if (literal(value) && position<256) {++position; code+='/'+value.name+' ';}
        else invalid();
    }
    code+='/'+tokens[count-6].name+" /"+tokens[count-5].name+' ';
    for (int i=count-4;i<count-1;++i) code+=QByteArray::number(tokens[i].number(),'g',17)+' ';
    return code+"TZ\n";
}

// Unlike the legacy EPS preprocessor, this must never normalise newlines in
// binary raster samples. The byte count comes from the validated XI header,
// not from searching for an EndRaster marker inside arbitrary pixel data.
QByteArray illustratorPrivateProgram(const QByteArray &source, int depth = 0, bool tolerant = false) {
    if (depth>16) throw std::runtime_error("Illustrator symbol nesting exceeds 16 levels.");
    QByteArray out; qsizetype pos=0, encodingBytes=0; int encodingCount=0; bool body=false, gradient=false;
    auto line = [&]() {
        const qsizetype start=pos;
        while (pos<source.size() && source[pos]!='\r' && source[pos]!='\n') ++pos;
        const QByteArray value=source.mid(start,pos-start);
        if (pos<source.size() && source[pos]=='\r') ++pos;
        if (pos<source.size() && source[pos]=='\n') ++pos;
        if (value.size()>4*1024*1024) throw std::runtime_error("Illustrator program line exceeds 4 MiB.");
        return value;
    };
    // Editing-only binary data ends at its %%EndData row. Illustrator's EPS
    // counts a CR LF after the data's first row where it wrote LF alone, so
    // the declared length can overshoot that row by a byte or two.
    const auto dataEnd=[&](qint64 count) {
        const qsizetype end=pos+count, row=source.indexOf("%_%%EndData",std::max<qsizetype>(pos,end-4));
        return row>=0 && row<=end ? row : end;
    };
    while (pos<source.size()) {
        ImportBudget::checkpoint();
        if (out.size()>512LL*1024*1024) throw std::runtime_error("Illustrator program exceeds 512 MiB.");
        QByteArray row=line().trimmed();
        if (!body && PsRecords::starts(row,"%AI3_EndEncoding")) throw std::runtime_error("Unmatched Illustrator font encoding terminator.");
        if (!body && PsRecords::starts(row,"%AI3_BeginEncoding")) {
            QByteArray encoding; bool ended=false;
            if (++encodingCount>PsRecords::EncodingCountLimit) throw std::runtime_error("Too many Illustrator font encodings.");
            while (pos<source.size()) {
                const auto part=line();
                if (PsRecords::starts(part.trimmed(),"%AI3_EndEncoding")) {ended=true; break;}
                if (PsRecords::starts(part.trimmed(),"%AI3_BeginEncoding") || PsRecords::starts(part.trimmed(),"%%EndSetup"))
                    throw std::runtime_error("Truncated Illustrator font encoding.");
                if (part.size()+1>PsRecords::EncodingBlockLimit-encoding.size()) throw std::runtime_error("Illustrator font encoding exceeds 64 KiB.");
                encoding+=part+'\n';
            }
            if (!ended) throw std::runtime_error("Truncated Illustrator font encoding.");
            if (encoding.size()>PsRecords::EncodingTotalLimit-encodingBytes) throw std::runtime_error("Illustrator font encodings exceed 16 MiB.");
            encodingBytes+=encoding.size(); out+=illustratorEncodingProgram(encoding); continue;
        }
        if (row.startsWith("%%EndSetup")) { body=true; out+="OVbody\n"; continue; }
        if (row.startsWith("%%PageTrailer") || row.startsWith("%%EOF")) break;
        if (row.startsWith("%AI5_BeginGradient")) { gradient=true; continue; }
        if (row.startsWith("%AI5_EndGradient")) { gradient=false; continue; }
        if (body && tolerant && row=="%_u") {
            // Some private streams retain a complete vector group only in
            // editing records, while its paint state and final appearance
            // remain in the ordinary stream. Recover only a bounded group
            // with no ordinary painting and an exact duplicated Xy/XW
            // terminator. Cached effects and arbitrary metadata are not art.
            const qsizetype saved=pos;
            const auto editableGroup=[&]() -> QByteArray {
                QByteArray code="u\n"; int groups=1, dictionary=0; bool painted=false;
                static const QSet<QByteArray> state{"O","R","Xa","XA","k","K","g","G","Xy","Ap","As","Ae","w","j","J","M","d","XR"};
                static const QSet<QByteArray> drawing{"u","U","*u","*U","m","l","L","c","C","v","V","y","Y","h","H","f","F","s","S","b","B","n","N"};
                while (groups && pos<source.size() && pos-saved<=1024*1024) {
                    const auto part=line().trimmed(); if(part.isEmpty()) continue;
                    const bool editing=part.startsWith("%_");
                    const auto entry=editing ? part.mid(2) : part;
                    if (editing && (entry=="/ArtDictionary :" || dictionary)) {
                        // Nested mask/art programs have their own framing and
                        // cannot be treated as a flat group's metadata.
                        if(entry=="/Mask :" || entry=="X=" || entry=="X+") return {};
                        if(entry.endsWith(" :") || entry=="/Dictionary : /NotRecorded ,") ++dictionary;
                        else if(entry.startsWith(';')) --dictionary;
                        if(dictionary>64) return {};
                        code+=part+'\n';continue;
                    }
                    if(entry.isEmpty()) continue;
                    const auto operation=entry.mid(entry.lastIndexOf(' ')+1);
                    if(!state.contains(operation) && !(editing && drawing.contains(operation))) return {};
                    if(editing && entry=="u") { if(++groups>16) return {}; }
                    if(editing && entry=="U") --groups;
                    if(editing && (operation=="f" || operation=="F" || operation=="s" || operation=="S" || operation=="b" || operation=="B")) painted=true;
                    code+=entry+'\n';
                }
                if(groups || dictionary || !painted || pos-saved>1024*1024) return {};
                const auto appearance=line().trimmed();Scanner scanner(appearance);double fields[5];
                for(double &field:fields) { const auto value=scanner.next();if(!value.isNumber() || !std::isfinite(value.number())) return {};field=value.number(); }
                const auto op=scanner.next();
                if(op.type!=Value::Name || !op.exec || op.name!="Xy" || !scanner.atEnd()
                    || fields[0]<0 || fields[0]>15 || std::floor(fields[0])!=fields[0]
                    || fields[1]<0 || fields[1]>1 || (fields[2]!=0 && fields[2]!=1)
                    || (fields[3]!=0 && fields[3]!=1) || fields[4]!=0) return {};
                if(line().trimmed()!="%_"+appearance || line().trimmed()!="%_0 0 Xd" || line().trimmed()!="%_6 () XW") return {};
                return code+appearance+"\n0 0 Xd\n6 () XW\n";
            };
            const auto code=editableGroup();
            if(!code.isEmpty()) {
                out+=illustratorPrivateProgram("%%EndSetup\n"+code+"%%EOF\n",depth+1,tolerant);
                continue;
            }
            pos=saved;
        }
        if (body && tolerant && row.startsWith("%_%%BeginData:")) {
            // Editing-only artwork (an opacity mask's raster, for one) cannot
            // comment out its binary samples: skip exactly the declared bytes.
            bool ok=false; const qint64 count=row.mid(14).trimmed().split(' ').value(0).toLongLong(&ok);
            if (!ok || count<0 || count>source.size()-pos) throw std::runtime_error("Invalid Illustrator editing-only data.");
            pos=dataEnd(count); continue;
        }
        if (body && !row.startsWith("%_") && row.endsWith(" XP")) {
            Scanner header(row);
            const Value plugin=header.next(), version=header.next(), flags=header.next(), length=header.next(), operation=header.next();
            if (plugin.type!=Value::String || version.type!=Value::Int || flags.type!=Value::Int
                || length.type!=Value::Int || length.i<0 || length.i>16*1024*1024
                || operation.type!=Value::Name || !operation.exec || operation.name!="XP" || !header.atEnd())
                throw std::runtime_error("Invalid Illustrator plug-in record.");
            // The record's own data: exactly `length` bytes as %-commented hex.
            const auto data = [&] {
                const auto bad = [] { throw std::runtime_error("Invalid Illustrator plug-in record data."); };
                QByteArray hex;
                while (hex.size()<2*length.i) {
                    if (pos>=source.size()) bad();
                    const auto row=line().trimmed();
                    if (!row.startsWith('%') || row.startsWith("%_") || row.size()<2) bad();
                    for (char c : row.mid(1)) {
                        if (!((c>='0' && c<='9') || (c>='a' && c<='f') || (c>='A' && c<='F'))) bad();
                        hex+=c;
                    }
                    if (hex.size()>2*length.i) bad();
                }
                return QByteArray::fromHex(hex);
            };
            const qsizetype recordEnd=pos, outEnd=out.size();
            if (plugin.bytes()=="Adobe Calligraphic Brush Tool") {
                try {
                    // This host brush record follows an already drawn vector cache.
                    // Consume only its complete framing, never arbitrary XP
                    // operators or an unknown plug-in's artwork/appearance program.
                    const auto bad = [] { throw std::runtime_error("Unsupported Illustrator calligraphic brush record."); };
                    if (!out.endsWith("U\n9 () XW\n")) bad();
                    if (version.i!=1 || flags.i!=0 || (length.i!=58 && length.i!=69)) bad();
                    const QByteArray payload=data();
                    const QByteArray brushName=(length.i==58 ? QByteArray("Redondo 5 pt.") : QByteArray("Touch Calligraphic Brush"))+'\0';
                    if (!payload.startsWith(QByteArray::fromHex("08070605")) || !payload.endsWith(brushName)) bad();
                    const qsizetype metadataStart=pos;
                    auto nextRecord = [&]() {
                        for (;;) {
                            if (pos>=source.size() || pos-metadataStart>65536) bad();
                            const auto part=line().trimmed();
                            if (part.isEmpty()) continue;
                            if (part.startsWith("%_")) {
                                if (part.contains("/XMLUID")) bad();
                                continue;
                            }
                            return part;
                        }
                    };
                    if (nextRecord()!="9 () XW" || nextRecord()!="U") bad();
                    double alpha=1;
                    QByteArray sequentialAppearance;
                    auto appearance=nextRecord();
                    if (appearance.endsWith(" Xy")) {
                        Scanner values(appearance); double fields[5];
                        for (double &field : fields) { const auto v=values.next(); if (!v.isNumber() || !std::isfinite(v.number())) bad(); field=v.number(); }
                        const auto op=values.next();
                        if (op.type!=Value::Name || !op.exec || op.name!="Xy" || !values.atEnd()
                            || fields[0]!=0 || fields[1]<0 || fields[1]>1 || fields[2]!=0 || fields[3]!=0 || fields[4]!=0) bad();
                        alpha=fields[1]; sequentialAppearance=appearance+'\n'; appearance=nextRecord();
                    }
                    if (appearance!="0 0 Xd" || nextRecord()!="6 () XW") bad();
                    const auto target=nextRecord(); Scanner identity(target);
                    const auto kind=identity.next(), name=identity.next(), op=identity.next();
                    if (kind.type!=Value::Int || kind.i!=1 || name.type!=Value::String
                        || !QRegularExpression(QStringLiteral("^Anon [0-9]+$")).match(QString::fromLatin1(name.bytes())).hasMatch()
                        || op.type!=Value::Name || !op.exec || op.name!="XW" || !identity.atEnd()) bad();
                    out+=sequentialAppearance+QByteArray::number(alpha,'g',17)+" OVaiExpandedBrush\n";
                    continue;
                } catch (const std::runtime_error &) {
                    if (!tolerant) throw;
                    pos=recordEnd; out.truncate(outEnd);
                }
            } else if (!tolerant) {
                throw std::runtime_error(QStringLiteral("Unsupported Illustrator plug-in record (%1).")
                    .arg(QString::fromLatin1(plugin.bytes().left(64))).toStdString());
            }
            // A tolerant read keeps the result art Illustrator drew before the
            // record and skips only the record's own data. The caller accepts
            // the drawing only after comparing it with the saved artwork.
            data();
            out+='<'+plugin.bytes().left(256).toHex()+"> OVaiPluginResult\n";
            continue;
        }
        if (row.startsWith("%AI9_BeginArtStyles")) {
            // Exact neutral text stack. No paint, opacity or effect
            // overrides are admitted by this bounded serialization profile.
            static const QByteArray neutral=QByteArray(R"STYLE(/ActiveStyle :
/CompoundFilter :
(Chain Style Filter) 0 0 /Filter ,
1 /Visible ,
/CompoundFilter :
(Stack Style Filter) 0 0 /Filter ,
1 /Visible ,
/CompoundFilter :
(Chain Style Filter) 0 0 /Filter ,
1 /Visible ,
/BasicFilter :
(Stroke Style Filter) 0 0 /Filter ,
1 /Visible ,
2 /FillOrStroke ,
/Dictionary : /NotRecorded ,
/StrokeStyle : 0 1 0 0 0 Xy
0 J 0 j 1 w 10 M []0 d
0 XR
0 0 Xd
/Def ; 
 (StrokeStyle) ,
; /Dict ;
 /Part ,
/BasicFilter :
(Blend Style Filter) 0 0 /Filter ,
1 /Visible ,
/Dictionary : /NotRecorded ,
/BlendStyle : 0 1 0 2 0 Xy
0 J 0 j 1 w 10 M []0 d
0 XR
/Def ; 
 (BlendStyle) ,
; /Dict ;
 /Part ,
;
 /Part ,
/BasicFilter :
(Conduit Filter) 0 0 /Filter ,
1 /Visible ,
;
 /Part ,
/CompoundFilter :
(Chain Style Filter) 0 0 /Filter ,
1 /Visible ,
/BasicFilter :
(Fill Style Filter) 0 0 /Filter ,
1 /Visible ,
/Dictionary : /NotRecorded ,
/FillStyle : 0 1 0 0 0 Xy
0 J 0 j 1 w 10 M []0 d
0 XR
0 0 Xd
/Def ; 
 (FillStyle) ,
0 /Bool (UseEvenOdd) ,
; /Dict ;
 /Part ,
/BasicFilter :
(Blend Style Filter) 0 0 /Filter ,
1 /Visible ,
/Dictionary : /NotRecorded ,
/BlendStyle : 0 1 0 2 0 Xy
0 J 0 j 1 w 10 M []0 d
0 XR
/Def ; 
 (BlendStyle) ,
; /Dict ;
 /Part ,
;
 /Part ,
;
 /Part ,
/BasicFilter :
(Blend Style Filter) 0 0 /Filter ,
1 /Visible ,
/Dictionary : /NotRecorded ,
/BlendStyle : 0 1 0 0 0 Xy
0 J 0 j 1 w 10 M []0 d
0 XR
/Def ; 
 (BlendStyle) ,
; /Dict ;
 /Part ,
;

/Execution ;
 /Def ;)STYLE").simplified();
            QByteArray name, paint, overprint, fullStyle; bool simple=false, valid=true, ended=false;
            const auto finishStyle=[&] {
                if (!name.isEmpty() && fullStyle.simplified()==neutral)
                    out+='<'+name.toHex()+"> OVaiNeutralTextStyle\n";
            };
            while (pos<source.size()) {
                const QByteArray part=line().trimmed();
                if (part.startsWith("%AI9_EndArtStyles")) { finishStyle(); ended=true; break; }
                if (part=="/KnownStyle :") { finishStyle(); fullStyle.clear(); name.clear(); paint.clear(); overprint.clear(); simple=false; valid=true; }
                else if (!part.endsWith("/Name ,")) fullStyle+=part+'\n';
                if (part=="/KnownStyle :") continue;
                else if (part.endsWith("/Name ,")) { Scanner scanner(part); const Value value=scanner.next(); if (value.type==Value::String) name=value.bytes(); }
                else if (part=="/SimpleStyle :") simple=true;
                else if (part=="/Def ;") {
                    if (simple && valid && !name.isEmpty() && !paint.isEmpty()) out+='<'+name.toHex()+"> <"+(overprint+paint).toHex()+"> OVaiPaintStyle\n";
                    simple=false;
                } else if (simple && !part.isEmpty() && part!="/Paint ;") {
                    const QByteArray operation=part.mid(part.lastIndexOf(' ')+1);
                    if (operation=="x" || operation=="Xx" || operation=="k" || operation=="Xa" || operation=="g" || operation=="Xk") {
                        if (!paint.isEmpty()) valid=false; paint=part+'\n';
                    } else if (operation=="O") overprint=part+'\n';
                    else if (operation=="Xy") { if (part!="0 1 0 0 0 Xy") valid=false; }
                    else if (operation!="d" && operation!="XR" && operation!="Xd" && operation!="J" && operation!="j" && operation!="w" && operation!="M") valid=false;
                }
            }
            if (!ended) throw std::runtime_error("Truncated Illustrator text paint styles.");
            continue;
        }
        if (PsRecords::starts(row,"%AI14_BeginSymbol") || PsRecords::starts(row,"%AI10_BeginSymbol")) {
            const QByteArray name=line().trimmed(); const qsizetype end=PsRecords::find(source,"%AI10_EndSymbol",pos);
            if (end<0 || end-pos>16*1024*1024) throw std::runtime_error("Invalid Illustrator symbol definition.");
            const QByteArray code=illustratorPrivateProgram("%%EndSetup\n"+source.mid(pos,end-pos)+"\n%%EOF\n",depth+1,tolerant);
            out+=name+' '+'<'+code.toHex()+"> OVaiSymbol\n"; pos=end+15; continue;
        }
        if (row.startsWith("%AI11_BeginTextDocument")) {
            QByteArray encoded,undoEncoded; QPointF origin; bool started=false, done=false, finished=false, undoStarted=false, undoDone=false;
            while (pos<source.size()) {
                const QByteArray part=line().trimmed();
                if (part.startsWith("%AI11_EndTextDocument")) { finished=true; break; }
                if (part.startsWith("/AI11UndoFreeTextDocument")) { undoStarted=true; continue; }
                if (part.startsWith("/AI11TextDocument")) { started=true; continue; }
                if (undoStarted && !undoDone && part.startsWith('%')) {
                    undoEncoded+=part.mid(1);
                    if (undoEncoded.endsWith("~>")) {undoEncoded.chop(2);undoDone=true;}
                    if (undoEncoded.size()>16*1024*1024) throw std::runtime_error("Illustrator alternate text exceeds 16 MiB.");
                    continue;
                }
                if (started && !done && part.startsWith('%')) {
                    encoded += part.mid(1);
                    if (encoded.endsWith("~>")) { encoded.chop(2); done=true; }
                    if (encoded.size()>16*1024*1024) throw std::runtime_error("Illustrator text exceeds 16 MiB.");
                } else if (done && part.contains("/RulerOrigin")) {
                    Scanner scanner(part); const Value x=scanner.next(), y=scanner.next(); origin=QPointF(x.number(),y.number());
                }
            }
            if (!done || !finished || (undoStarted && !undoDone)) throw std::runtime_error("Truncated Illustrator text document.");
            out += '<'+Scanner::decode85(encoded).toHex()+"> "+QByteArray::number(origin.x(),'g',16)+' '+QByteArray::number(origin.y(),'g',16)+" OVaiTextDocument\n";
            if (undoStarted) out+='<'+Scanner::decode85(undoEncoded).toHex()+"> OVaiUndoTextDocument\n";
            continue;
        }
        if(body && row=="/Mesh X!") {
            QByteArray mesh;bool ended=false;
            while(pos<source.size()) {
                const auto part=line().trimmed();
                if(part=="/End X!"){ended=true;break;}
                if(!part.startsWith("%_")) throw std::runtime_error(QStringLiteral("Unsupported Illustrator mesh record: %1.").arg(QString::fromLatin1(part.left(80))).toStdString());
                if(mesh.size()+part.size()>(tolerant ? 8*1024*1024 : 65536)) throw std::runtime_error("Illustrator mesh records exceed their size limit.");
                mesh+=part.mid(2)+'\n';
            }
            if(!ended)throw std::runtime_error("Truncated Illustrator mesh.");
            out+='<'+mesh.toHex()+"> OVaiRectangularMesh\n";continue;
        }
        if (body && row.startsWith("%AI5_BeginRaster")) {
            QByteArray operators, header, hex; bool ended=false;
            while (pos<source.size()) {
                const QByteArray part=line().trimmed();
                if (part.startsWith("%AI5_EndRaster")) { ended=true; break; }
                if (part.startsWith("%%") || part.isEmpty()) continue;
                if (part.startsWith('%')) { hex+=part.mid(1); continue; }
                if (part.startsWith("OVaiCompressedRaster ")) {
                    bool ok=false;const qint64 count=part.mid(21).toLongLong(&ok);
                    if(!ok || count<4 || count>128LL*1024*1024 || count>source.size()-pos) throw std::runtime_error("Invalid compressed Illustrator raster.");
                    out+=operators+QByteArray::number(count)+" OVaiZRaster\n"+source.mid(pos,count)+'\n';pos+=count;operators.clear();
                } else if (part == "XI") {
                    const qsizetype bracket=header.indexOf(']');
                    if (bracket<0) throw std::runtime_error("Missing Illustrator raster header.");
                    const QByteArray parameters=header.mid(bracket+1); Scanner scanner(parameters); std::vector<double> values;
                    while (!scanner.atEnd()) { const Value v=scanner.next(); if (v.isNumber()) values.push_back(v.number()); }
                    if (values.size()==16 && values[10]==1) {
                        const double w=values[4], h=values[5], bits=values[6], channels=values[7], alpha=values[8];
                        if (w<1 || h<1 || w*h>64.*1024*1024 || std::floor(w)!=w || std::floor(h)!=h || bits!=8 || (channels!=1 && channels!=3 && channels!=4) || (alpha!=0 && alpha!=1))
                            throw std::runtime_error("Unsupported Illustrator raster samples.");
                        const qint64 count=qint64(w)*qint64(h)*qint64(channels+alpha);
                        if (count>source.size()-pos) throw std::runtime_error("Truncated Illustrator raster samples.");
                        out+=operators+"OVaiRaster\n"+source.mid(pos,count)+'\n'; pos+=count;
                        operators.clear();
                    } else if (values.size()==12 && values[10]==0) operators+="XI\n";
                    else throw std::runtime_error("Unsupported Illustrator raster encoding.");
                } else {
                    if (part.startsWith('[') && !part.endsWith("Xh")) {
                        header=part;
                        const auto bracket=header.indexOf(']');
                        const auto fields=header.mid(bracket+1).simplified().split(' ');
                        // Older EPS editing streams omit the last reserved
                        // binary-raster operand. Normalize that header before
                        // either raw or spool-compressed samples are read.
                        // The sample dimensions and channels are unchanged.
                        if (bracket>=0 && fields.size()==15 && fields[10]=="1") header+=" 0";
                        operators+=header+'\n';
                    } else operators+=part+'\n';
                }
            }
            if (!ended) throw std::runtime_error("Truncated Illustrator raster section.");
            if (!hex.isEmpty()) out+='<'+hex+">\n"+operators;
            else out+=operators;
            continue;
        }
        if (body && row=="%_/ArtDictionary :") {
            // A saved point-text effect has separate output and input names.
            // Their exact, fully commented UUID pair identifies the inactive
            // source without interpreting its unsupported paragraph baseline.
            const qsizetype saved=pos;
            QByteArray outputName, completion;
            int story=-1;
            const auto pointInput=[&]() {
                const auto expect=[&](const char *value) { return line().trimmed()==value; };
                const auto uuid=[&](const QByteArray &row) {
                    if (!row.startsWith("%_")) return QByteArray();
                    Scanner scanner(row.mid(2));const auto id=scanner.next(),type=scanner.next(),key=scanner.next(),comma=scanner.next();
                    if (id.type!=Value::String || type.type!=Value::Name || type.exec || type.name!="UnicodeString"
                        || key.type!=Value::String || key.bytes()!="AI24 TextStoryRawDataUUID"
                        || comma.type!=Value::Name || !comma.exec || comma.name!="," || !scanner.atEnd()
                        || !QRegularExpression(QStringLiteral("^[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}$")).match(QString::fromLatin1(id.bytes())).hasMatch()) return QByteArray();
                    return id.bytes();
                };
                const auto name=[&](const QByteArray &row) {
                    if (!row.startsWith("%_/XMLUID :")) return QByteArray();
                    Scanner scanner(row.mid(2));scanner.next();scanner.next();
                    const auto id=scanner.next(),end=scanner.next(),key=scanner.next(),comma=scanner.next();
                    if (id.type!=Value::String || id.bytes().isEmpty() || end.type!=Value::Name || !end.exec || end.name!=";"
                        || key.type!=Value::String || key.bytes()!="AI10_ArtUID" || comma.type!=Value::Name || !comma.exec
                        || comma.name!="," || !scanner.atEnd()) return QByteArray();
                    // Validate the label, but compare source identity before normalization.
                    (void)illustratorArtworkName(id.bytes());
                    return id.bytes();
                };
                const auto outputUuid=uuid(line().trimmed());if(outputUuid.isEmpty())return false;
                QByteArray next=line().trimmed();
                if(next=="%_/Array :") {
                    if(!expect("%_; (AI 3D Art Hit Info) ,") || !expect("%_0 /Int (Shadow Bounds Percent) ,"))return false;
                    next=line().trimmed();
                }
                outputName=name(next);
                if(outputName.isEmpty() || !expect("%_;") || !expect("%_") || !expect("0 1 0 0 0 Xy")
                    || !expect("0 0 Xd") || !expect("6 () XW") || !expect("%_/AI11Text :")
                    || !expect("%_0 /FreeUndo ,") || !expect("%_0 /FrameIndex ,"))return false;
                const auto indexRow=line().trimmed();if(!indexRow.startsWith("%_"))return false;
                Scanner index(indexRow.mid(2));const auto value=index.next(),key=index.next(),comma=index.next();
                if(value.type!=Value::Int || value.i<0 || value.i>=1000 || key.type!=Value::Name || key.exec || key.name!="StoryIndex"
                    || comma.type!=Value::Name || !comma.exec || comma.name!="," || !index.atEnd())return false;
                story=value.i;
                if(!expect("%_2 /TextAntialiasing ,") || !expect("%_;") || !expect("%_")
                    || !expect("%_/ArtDictionary :") || uuid(line().trimmed())!=outputUuid
                    || !expect("%_/Array :") || !expect("%_(AI Auto Rasterize) /String ,")
                    || !expect("%_; (Adobe_AI9_Observed_Key_Strings) ,"))return false;
                const auto inputName=name(line().trimmed());
                if(inputName.isEmpty() || inputName==outputName || !expect("%_;") || !expect("%_"))return false;
                completion=line().trimmed();Scanner finish(completion);
                const auto kind=finish.next(),style=finish.next(),operation=finish.next();
                return kind.type==Value::Int && kind.i==1 && style.type==Value::String && !style.bytes().isEmpty()
                    && operation.type==Value::Name && operation.exec && operation.name=="XW" && finish.atEnd();
            };
            if(pointInput()) {
                out+='<'+illustratorArtworkName(outputName).toUtf8().toHex()+"> OVaiName\n0 1 0 0 0 Xy\n0 0 Xd\n6 () XW\n"
                    +QByteArray::number(story)+" OVaiUnusedPointEffect\n"+completion+'\n';continue;
            }
            pos=saved;
        }
        if (body && row=="%_/AI11Text :") {
            // Saved live effects can retain a fully commented text input
            // after their painted raster/group has already received a name.
            // Its following XMLUID names that input, not the saved artwork.
            // Recognise only the complete nonpainting area record,
            // associated metadata, and named cache-completion postfix.
            const qsizetype saved=pos;
            QByteArray inputName,completion;
            const auto commentedInput=[&]() {
                const auto expect=[&](const char *value) { return line().trimmed()==value; };
                if (!expect("%_0 /FreeUndo ,") || !expect("%_0 /FrameIndex ,") || !expect("%_0 /StoryIndex ,")
                    || !expect("%_/Art :") || !expect("%_X=") || !expect("%_1 Ap") || !expect("%_4 As")) return false;
                std::array<QPointF,5> points;
                for (int i=0;i<5;++i) {
                    const QByteArray path=line().trimmed(); if (!path.startsWith("%_")) return false;
                    Scanner scanner(path.mid(2)); const auto x=scanner.next(),y=scanner.next(),op=scanner.next();
                    if (!x.isNumber() || !y.isNumber() || !std::isfinite(x.number()) || !std::isfinite(y.number())
                        || std::abs(x.number())>1e7 || std::abs(y.number())>1e7
                        || op.type!=Value::Name || !op.exec || op.name!=(i ? "L" : "m") || !scanner.atEnd()) return false;
                    points[i]={x.number(),y.number()};
                }
                if (points[4]!=points[0] || points[0].y()!=points[1].y() || points[1].x()!=points[2].x()
                    || points[2].y()!=points[3].y() || points[3].x()!=points[0].x()
                    || points[0].x()==points[1].x() || points[1].y()==points[2].y()) return false;
                if (!expect("%_n") || !expect("%_X+") || !expect("%_; /ConfiningPath ,")
                    || !expect("%_2 /TextAntialiasing ,") || !expect("%_;") || !expect("%_")
                    || !expect("%_/ArtDictionary :")) return false;
                const QByteArray uuidRow=line().trimmed(); if (!uuidRow.startsWith("%_")) return false;
                Scanner uuidScanner(uuidRow.mid(2));
                const auto uuid=uuidScanner.next(),type=uuidScanner.next(),key=uuidScanner.next(),comma=uuidScanner.next();
                if (uuid.type!=Value::String || type.type!=Value::Name || type.exec || type.name!="UnicodeString"
                    || key.type!=Value::String || key.bytes()!="AI24 TextStoryRawDataUUID"
                    || comma.type!=Value::Name || !comma.exec || comma.name!="," || !uuidScanner.atEnd()
                    || !QRegularExpression(QStringLiteral("^[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}$")).match(QString::fromLatin1(uuid.bytes())).hasMatch()) return false;
                if (!expect("%_/Array :") || !expect("%_(AI Auto Rasterize) /String ,")
                    || !expect("%_; (Adobe_AI9_Observed_Key_Strings) ,")) return false;
                const QByteArray nameRow=line().trimmed(); if (!nameRow.startsWith("%_/XMLUID :")) return false;
                Scanner nameScanner(nameRow.mid(2)); const auto record=nameScanner.next(),separator=nameScanner.next();
                const auto uid=nameScanner.next(),end=nameScanner.next(),nameKey=nameScanner.next(),nameComma=nameScanner.next();
                if (record.type!=Value::Name || record.exec || record.name!="XMLUID"
                    || separator.type!=Value::Name || !separator.exec || separator.name!=":"
                    || uid.type!=Value::String || end.type!=Value::Name || !end.exec || end.name!=";"
                    || nameKey.type!=Value::String || nameKey.bytes()!="AI10_ArtUID"
                    || nameComma.type!=Value::Name || !nameComma.exec || nameComma.name!="," || !nameScanner.atEnd()
                    || !expect("%_;") || !expect("%_")) return false;
                inputName=illustratorArtworkName(uid.bytes()).toUtf8();
                completion=line().trimmed(); Scanner finish(completion);
                const auto kind=finish.next(),name=finish.next(),operation=finish.next();
                return kind.type==Value::Int && kind.i==1 && name.type==Value::String && !name.bytes().isEmpty()
                    && operation.type==Value::Name && operation.exec && operation.name=="XW" && finish.atEnd();
            };
            if (commentedInput()) { out+='<'+inputName.toHex()+"> OVaiUnusedEffectName\n"+completion+'\n'; continue; }
            pos=saved;
            out+="OVaiUnvalidatedEffectInput\n";
        }
        if (body && row=="/ForeignObject :") {
            const auto bad=[] { throw std::runtime_error("Invalid Illustrator foreign artwork record."); };
            const auto record=[&](const char *key,int count) {
                const auto bytes=line().trimmed(); Scanner scanner(bytes); QList<double> values;
                for (int i=0;i<count;++i) {
                    const auto value=scanner.next();
                    if (!value.isNumber() || !std::isfinite(value.number()) || std::abs(value.number())>1e7) bad();
                    values.append(value.number());
                }
                const auto name=scanner.next(),operation=scanner.next();
                if (name.type!=Value::Name || name.exec || name.name!=key || operation.type!=Value::Name
                    || !operation.exec || operation.name!="," || !scanner.atEnd()) bad();
                return values;
            };
            const auto version=record("Version",1),transform=record("RTransform",6),origin=record("Origin",2),bounds=record("Bounds",4);
            // In this saved-PDF profile the origin and inverse-y ruler matrix
            // describe Illustrator's coordinate frame; Bounds places the PDF.
            // A different affine profile needs its own placement semantics.
            if (version[0]!=1 || transform[0]!=1 || transform[1]!=0 || transform[2]!=0 || transform[3]!=-1
                || transform[4]!=-origin[0] || transform[5]!=origin[1] || bounds[2]<=bounds[0] || bounds[3]<=bounds[1])
                throw std::runtime_error("Unsupported Illustrator foreign artwork transform.");
            if (line().simplified()!="/Data ,") bad();
            QByteArray encoded; bool ended=false; qsizetype decoded=0; quint64 tuple=0; int digits=0;
            while (pos<source.size()) {
                auto part=line().trimmed();
                if (part.startsWith('%')) part.remove(0,1);
                else if (part!="~>") bad();
                const auto end=part.indexOf("~>");
                if (end>=0) { if (end!=part.size()-2) bad(); part.chop(2); ended=true; }
                for (char ch:part) {
                    if (isspace(uchar(ch))) continue;
                    if (ch=='z' && digits==0) { decoded+=4; continue; }
                    if (ch<'!' || ch>'u') bad();
                    tuple=tuple*85+quint64(ch-'!');
                    if (++digits==5) { if (tuple>UINT32_MAX) bad(); decoded+=4; digits=0; tuple=0; }
                }
                if (decoded>64*1024*1024 || encoded.size()+part.size()>80*1024*1024)
                    throw std::runtime_error("Embedded Illustrator PDF exceeds 64 MiB.");
                encoded+=part;
                if (ended) break;
            }
            if (!ended || digits==1 || line().trimmed()!=";") bad();
            ImportBudget::charge(ImportBudget::Decoded,decoded+std::max(0,digits-1));
            const auto pdf=Scanner::decode85(encoded);
            if (!PdfImport::looksLikePdf(pdf)) bad();
            out+='<'+pdf.toHex()+"> [";
            for (double value:bounds) out+=QByteArray::number(value,'g',17)+' ';
            out+="] OVaiForeignPdf\n";
            continue;
        }
        if (body && row.startsWith("/AI11Text :")) {
            int story=-1, frame=-1, freeUndo=0; bool finished=false, inPath=false, hasPath=false, resetAppearance=false;QByteArray hostPath;
            while (pos<source.size()) {
                const QByteArray part=line().trimmed();
                if (part==";") { finished=true; break; }
                if(part=="/Art :") {
                    if(inPath || hasPath)throw std::runtime_error("Duplicate Illustrator text path.");
                    inPath=true;continue;
                }
                if(part=="; /ConfiningPath ,") {
                    if(!inPath)throw std::runtime_error("Invalid Illustrator text path.");
                    inPath=false;hasPath=true;continue;
                }
                if(inPath) {
                    // The first nonpainting text path can repeat Illustrator's
                    // canonical graphic-state reset. Xy also resets the
                    // sequential object appearance used by its later XW;
                    // retain that state independently of the unpainted path.
                    if(part=="0 1 0 0 0 Xy") {resetAppearance=true;continue;}
                    if(part=="0 J 0 j 1 w 10 M []0 d" || part=="0 XR" || part=="1 Ap")continue;
                    hostPath+=part+'\n';continue;
                }
                if (part.contains("/FreeUndo")) {
                    bool ok=false; freeUndo=part.left(part.indexOf(' ')).toInt(&ok);
                    if (!ok || freeUndo<0 || freeUndo>1) throw std::runtime_error("Invalid Illustrator text document selector.");
                }
                if (part.contains("/StoryIndex")) story=part.left(part.indexOf(' ')).toInt();
                if (part.contains("/FrameIndex")) frame=part.left(part.indexOf(' ')).toInt();
            }
            if (!finished || inPath || story<0 || frame<0 || (hasPath && hostPath.isEmpty())) throw std::runtime_error("Invalid Illustrator text reference.");
            if(resetAppearance)out+="0 1 0 0 0 Xy\n";
            out+='<'+hostPath.toHex()+"> "+QByteArray::number(story)+' '+QByteArray::number(frame)+' '+QByteArray::number(freeUndo)+" OVaiText\n"; continue;
        }
        if (body && row.startsWith("/SymbolInstance :")) {
            QByteArray name,matrix; bool finished=false;
            while (pos<source.size()) {
                const QByteArray part=line().trimmed(); if (part==";") { finished=true; break; }
                const qsizetype ref=part.indexOf("/SymbolRef"), transform=part.indexOf("/RTransformMatrix");
                if (ref>=0) name=part.left(ref).trimmed();
                if (transform>=0) matrix=part.left(transform).trimmed();
            }
            if (!finished || name.isEmpty() || matrix.isEmpty()) throw std::runtime_error("Incomplete Illustrator symbol instance.");
            out+=name+" [ "+matrix+" ] OVaiInstance\n"; continue;
        }
        if (body && row=="%_/Mask :") {
            // An opacity mask, in the dictionary after the artwork it masks:
            // editing-only mask artwork between X= and X+, then its flags.
            // A raster in it keeps its binary samples outside the %_ rows.
            QByteArray art; QHash<QByteArray,bool> flags; bool inArt=false, ended=false, inMesh=false; int dictionary=0;
            while (pos<source.size()) {
                const QByteArray part=line().trimmed();
                if (part.isEmpty()) continue;
                // Versioned-content markers inside the mask art are ordinary
                // comments, as they are in the drawing stream.
                if (inArt && part.startsWith('%') && !part.startsWith("%_")) { art+=part+'\n'; continue; }
                if (!part.startsWith("%_")) throw std::runtime_error("Unsupported Illustrator opacity mask.");
                const QByteArray entry=part.mid(2);
                if (!inArt && entry=="X=") { if (!art.isEmpty()) throw std::runtime_error("Unsupported Illustrator opacity mask."); inArt=true; continue; }
                // A nested mask's X+ belongs to its marked dictionary. Keep
                // it for the recursive extraction instead of ending this art.
                if (inArt && dictionary==0 && entry=="X+") { inArt=false; continue; }
                if (inArt) {
                    if (art.size()+entry.size()>64*1024*1024) throw std::runtime_error("Illustrator opacity mask exceeds 64 MiB.");
                    // Mesh records inside a mask use the same single %_
                    // marker as other mask art. It is also the mesh data's
                    // own marker and must survive unwrapping this layer.
                    if (inMesh && entry!="/End X!") { art+=part+'\n'; continue; }
                    if (entry=="/Mesh X!") inMesh=true;
                    if (entry=="/End X!") inMesh=false;
                    // Nested masks keep their marked header for the next
                    // extraction, but their raw raster bytes must be copied
                    // now: pixel data is never dictionary or mask syntax.
                    if (entry.startsWith("%%BeginData:")) {
                        art+=(dictionary>0 ? part : entry)+'\n';
                        bool ok=false; const qint64 count=entry.mid(12).trimmed().split(' ').value(0).toLongLong(&ok);
                        if (!ok || count<0 || count>source.size()-pos || art.size()+count>256LL*1024*1024) throw std::runtime_error("Invalid Illustrator opacity mask data.");
                        const qsizetype end=dataEnd(count); art+=source.mid(pos,end-pos); pos=end;
                        continue;
                    }
                    // The mask artwork's own dictionaries are metadata, as in
                    // the drawing stream: keep them marked editing-only.
                    if (entry=="/ArtDictionary :" || dictionary>0) {
                        // Art-style dictionaries can open with an immediate
                        // /NotRecorded field. Their closing semicolon still
                        // belongs to metadata, never to the mask's drawing.
                        if (entry.endsWith(" :") || entry=="/Dictionary : /NotRecorded ,") ++dictionary;
                        else if (entry.startsWith(';')) --dictionary;
                        art+="%_"+entry+'\n'; continue;
                    }
                    if (entry.startsWith("/XMLUID :")) { art+="%_"+entry+'\n'; continue; }
                    art+=entry+'\n';
                    continue;
                }
                if (entry=="; (AI9_Mask) ,") { ended=true; break; }
                if (entry==" (Art) ," || entry=="(Art) ,") continue;
                Scanner scanner(entry); const Value value=scanner.next(), type=scanner.next(), key=scanner.next(), comma=scanner.next();
                if (value.type!=Value::Int || type.name!="Bool" || key.type!=Value::String || comma.name!="," || !scanner.atEnd())
                    throw std::runtime_error("Unsupported Illustrator opacity mask setting.");
                flags.insert(key.bytes(),value.i!=0);
            }
            if (!ended || inArt || inMesh || art.isEmpty()) throw std::runtime_error("Truncated Illustrator opacity mask.");
            const QByteArray code=illustratorPrivateProgram("%%EndSetup\n"+art+"\n%%EOF\n",depth+1,tolerant);
            out+='<'+code.toHex()+"> "+(flags.value("Clipping") ? "true" : "false")+' '+(flags.value("Inverted") ? "true" : "false")
                +' '+(flags.value("Disabled") ? "true" : "false")+" OVaiOpacityMask\n";
            continue;
        }
        if(body && row.startsWith("%_/XMLUID :")) {
            const QByteArray entry=row.mid(2);Scanner scanner(entry);scanner.next();scanner.next();
            const Value uid=scanner.next(),end=scanner.next(),key=scanner.next(),comma=scanner.next();
            if(row.contains("AI10_ArtUID")) {
                if(key.type!=Value::String || key.bytes()!="AI10_ArtUID" || uid.type!=Value::String || end.name!=";" || comma.name!="," || !scanner.atEnd())
                    throw std::runtime_error("Invalid Illustrator artwork name record.");
                const QByteArray name=illustratorArtworkName(uid.bytes()).toUtf8();
                out+='<'+name.toHex()+"> OVaiName\n";
            }
            continue;
        }
        if(body && row=="%_/ArtDictionary :") {
            // Only the complete standalone source story identity can link
            // computed legacy text runs. Other dictionaries remain metadata.
            const qsizetype saved=pos;const QByteArray identity=line().trimmed();
            if(identity.startsWith("%_")) {
                Scanner scanner(identity.mid(2));const auto uuid=scanner.next(),type=scanner.next(),key=scanner.next(),comma=scanner.next();
                if(uuid.type==Value::String && type.type==Value::Name && !type.exec && type.name=="String"
                    && key.type==Value::String && key.bytes()=="AI24 TextStoryRawDataUUID"
                    && comma.type==Value::Name && comma.exec && comma.name=="," && scanner.atEnd()
                    && QRegularExpression(QStringLiteral("^[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}$")).match(QString::fromLatin1(uuid.bytes())).hasMatch()
                    && line().trimmed()=="%_;" && line().trimmed()=="%_") {
                    out+='<'+uuid.bytes().toHex()+"> OVaiLegacyStory\n";continue;
                }
            }
            pos=saved;
        }
        // Pseudo-comment dictionaries describe editing metadata. Visible
        // fallback artwork remains in the ordinary drawing stream.
        if (row.startsWith("%_")) { if (!gradient) continue; row=row.mid(2); }
        else if (row.startsWith('%')) continue;
        if (!body && !gradient) continue;
        for (int at=row.indexOf("%_"); at>=0; at=row.indexOf("%_",at+1)) { row[at]=' '; row[at+1]=' '; }
        out+=row+'\n';
    }
    if (!body) throw std::runtime_error("Missing Illustrator drawing section.");
    if (out.size()>512LL*1024*1024) throw std::runtime_error("Illustrator program exceeds 512 MiB.");
    return out;
}

struct NativeArtboards {
    struct Board { QString name; QRectF rect; QPointF nativeRulerOrigin; bool hasRulerOrigin=false; double rulerPAR=1; quint32 displayMark=0; };
    QList<Board> boards;
    int active = 0;
    QRectF bounds() const { QRectF box; for (const auto &board:boards) box=box.united(board.rect); return box; }
    QString metadata(const QRectF &box, const QPointF &canvasOrigin, double scale = 1) const {
        QString result;
        for (int i=0; i<boards.size(); ++i) {
            const auto &board=boards[i];
            QString ruler;
            if (board.hasRulerOrigin) {
                // Native RealPoint uses the canvas's downward Y axis, while
                // PositionPoint1/2 use upward Y relative to the document zero.
                // Store a local offset so moving/selecting a board cannot
                // leave its ruler behind in the original canvas coordinates.
                const QPointF local=board.nativeRulerOrigin-QPointF(canvasOrigin.x()+board.rect.left(),canvasOrigin.y()-board.rect.bottom());
                if (!std::isfinite(local.x()) || !std::isfinite(local.y()) || std::abs(local.x()*scale)>1e7 || std::abs(local.y()*scale)>1e7)
                    throw std::runtime_error("Invalid Illustrator artboard ruler origin.");
                if (local.x()!=0 || local.y()!=0)
                    ruler=QStringLiteral(" ruler-origin-x=\"%1\" ruler-origin-y=\"%2\"").arg(QString::number(local.x()*scale,'g',17),QString::number(local.y()*scale,'g',17));
            }
            if(board.rulerPAR!=1)ruler+=QStringLiteral(" ruler-par=\"%1\"").arg(QString::number(board.rulerPAR,'g',17));
            if(board.displayMark!=0)ruler+=QStringLiteral(" display-mark=\"%1\"").arg(board.displayMark);
            result+=QStringLiteral("<omavector:artboard id=\"ai-artboard-%1\" name=\"%2\" x=\"%3\" y=\"%4\" width=\"%5\" height=\"%6\" background=\"#FFFFFF\"%7/>")
                .arg(i+1).arg(SvgIo::escapeXml(board.name),QString::number((board.rect.left()-box.left())*scale,'g',17),
                    QString::number((box.bottom()-board.rect.bottom())*scale,'g',17),QString::number(board.rect.width()*scale,'g',17),QString::number(board.rect.height()*scale,'g',17),ruler);
        }
        return result;
    }
};

// Document dictionaries are postfix typed records, not drawing commands.
// Tokenize their complete structure: apparent keys inside strings, profiles,
// style definitions or nested XML dictionaries cannot become artboard fields.
NativeArtboards illustratorArtboards(const QByteArray &source) {
    NativeArtboards result;
    const qsizetype begin=source.indexOf("%AI9_BeginDocumentData");
    if (begin<0) return result;
    const qsizetype end=source.indexOf("%AI9_EndDocumentData",begin);
    if (end<0 || end-begin>24LL*1024*1024 || source.indexOf("%AI9_BeginDocumentData",begin+1)>=0)
        throw std::runtime_error("Invalid Illustrator artboard metadata.");
    QByteArray input; int literal=0; bool escaped=false, binary=false;
    for (qsizetype pos=begin;pos<end;) {
        ImportBudget::checkpoint();
        const qsizetype start=pos;
        while (pos<end && source[pos]!='\r' && source[pos]!='\n') ++pos;
        QByteArray row=source.mid(start,pos-start);
        while(pos<end && (source[pos]=='\r' || source[pos]=='\n')) ++pos;
        if (row.size()>65536) throw std::runtime_error("Illustrator artboard metadata line exceeds 64 KiB.");
        if (binary) { if (row.contains("~>")) binary=false; continue; }
        if (!literal && row.trimmed()=="%_/Binary : /ASCII85Decode ,") {
            // The profile reader validates its bytes separately. Keep only
            // the structural open/close, including the following named ';'.
            input+="/Binary :\n"; binary=true; continue;
        }
        if (!row.startsWith("%_")) {
            if (literal) throw std::runtime_error("Invalid Illustrator metadata string continuation.");
            continue;
        }
        row.remove(0,2); input+=row+'\n';
        for (char c:row) {
            if (escaped) {escaped=false;continue;}
            if (literal && c=='\\') escaped=true;
            else if (c=='(') ++literal;
            else if (c==')') {if (!literal) throw std::runtime_error("Unbalanced Illustrator metadata string."); --literal;}
        }
        escaped=false;
    }
    if (literal || binary) throw std::runtime_error("Truncated Illustrator artboard metadata.");
    using Fields=QMap<QByteArray,QList<Value>>;
    struct Record {
        QByteArray kind,label; Fields fields; QList<Fields> items,boardFields;
        int count=0,boardRecords=0; bool invalidItems=false,invalidBoards=false;
    };
    QList<Record> stack; QList<Value> pending; std::unique_ptr<Record> child;
    bool seenRecorded=false,closed=false;
    Scanner scanner(input);
    const auto fail=[] { throw std::runtime_error("Invalid Illustrator artboard dictionary."); };
    auto point=[&](const Fields &fields,const QByteArray &key,const char *type="RealPointRelToROrigin") {
        const auto value=fields.value(key);
        if(value.size()!=3 || !value[0].isNumber() || !value[1].isNumber() || value[2].type!=Value::Name || value[2].exec || value[2].name!=type) fail();
        const double x=value[0].number(),y=value[1].number();
        if(!std::isfinite(x) || !std::isfinite(y) || std::abs(x)>1e7 || std::abs(y)>1e7) fail();
        return QPointF(x,y);
    };
    auto recorded=[&](const Record &record) {
        if(seenRecorded || record.kind!="Dictionary") fail();
        seenRecorded=true;
        if(record.boardRecords>1 || record.invalidBoards) fail();
        if(record.boardRecords) for(const auto &fields:record.boardFields) {
            const QPointF p1=point(fields,"PositionPoint1"),p2=point(fields,"PositionPoint2");
            const QRectF rect(QPointF(p1.x(),p2.y()),QPointF(p2.x(),p1.y()));
            if(!rect.isValid() || rect.width()>1e7 || rect.height()>1e7) fail();
            const auto name=fields.value("Name");
            if(name.size()!=2 || name[0].type!=Value::String || name[1].type!=Value::Name || name[1].exec || name[1].name!="UnicodeString" || name[0].bytes().size()>32768) fail();
            const auto bytes=name[0].bytes();const QString text=QString::fromUtf8(bytes);
            if(text.toUtf8()!=bytes || text.size()>4096) fail();
            for(QChar c:text) if(c.unicode()==0xfffe || c.unicode()==0xffff || (c.unicode()<32 && c!='\n' && c!='\r' && c!='\t')) fail();
            const bool hasRuler=fields.contains("RulerOrigin");
            double par=1;quint32 displayMark=0;
            if(fields.contains("PAR")) {
                const auto value=fields.value("PAR");
                if(value.size()!=2 || !value[0].isNumber() || value[1].type!=Value::Name || value[1].exec || value[1].name!="Real")fail();
                par=value[0].number();
                if(!std::isfinite(par) || par<.1 || par>10)fail();
            }
            if(fields.contains("DisplayMark")) {
                const auto value=fields.value("DisplayMark");
                if(value.size()!=2 || value[0].type!=Value::Int || value[0].i<0 || value[0].i>2147483647LL || value[1].type!=Value::Name || value[1].exec || value[1].name!="Int")fail();
                displayMark=quint32(value[0].i);
            }
            result.boards.append({text,rect,hasRuler ? point(fields,"RulerOrigin","RealPoint") : QPointF(),hasRuler,par,displayMark});
        }
        if(record.fields.contains("CropAreaActive")) {
            const auto value=record.fields.value("CropAreaActive");
            if(value.size()!=2 || value[0].type!=Value::Int || value[0].i<0 || value[0].i>=result.boards.size() || value[1].type!=Value::Name || value[1].exec || value[1].name!="Int") fail();
            result.active=int(value[0].i);
        }
    };
    while (!scanner.atEnd()) {
        const Value token=scanner.next();
        if (token.type==Value::Null) break;
        if (closed) fail();
        if (token.type==Value::Name && token.exec && token.name==":") {
            if(child || pending.size()!=1 || pending[0].type!=Value::Name || pending[0].exec || stack.size()>=64) fail();
            Record record;record.kind=pending[0].name;pending.clear();stack.append(std::move(record));
        } else if (token.type==Value::Name && token.exec && token.name==";") {
            if (stack.isEmpty() || child) fail();
            // Symbol references inside opaque effect metadata are data, not
            // artboard fields. Validate their complete record while
            // leaving the containing dictionary's field selection unchanged.
            if (stack.last().kind=="GObjRef") {
                if (pending.size()!=2 || pending[0].type!=Value::String
                    || pending[0].bytes().isEmpty() || pending[0].bytes().size()>32768
                    || pending[1].type!=Value::Name || pending[1].exec || pending[1].name!="SymbolArt") fail();
            // Fill/style definitions end with '/Def ;'.
            } else if(!pending.isEmpty() && stack.last().kind!="FillStyle" && stack.last().kind!="StrokeStyle") fail();
            pending.clear();child=std::make_unique<Record>(stack.takeLast());
            if(stack.isEmpty()) {if(child->kind!="Document") fail();child.reset();closed=true;}
        } else if (token.type==Value::Name && token.exec && token.name==",") {
            if(stack.isEmpty()) fail();
            QByteArray key;
            if(!pending.isEmpty()) {
                const auto last=pending.takeLast();
                if(last.type!=Value::String && (last.type!=Value::Name || last.exec)) fail();
                key=last.type==Value::String ? last.bytes() : last.name;
            }
            auto &parent=stack.last();
            const bool documentDictionary=stack.size()==2 && parent.kind=="Dictionary" && stack[0].kind=="Document";
            if(child) {
                if(!pending.isEmpty()) fail();
                if(parent.kind=="Document" && (key=="Recorded" || (key.isEmpty() && child->label=="Recorded"))) recorded(*child);
                if(documentDictionary && key=="ArtboardArray") {
                    ++parent.boardRecords;
                    parent.invalidBoards |= child->kind!="Array" || child->invalidItems || child->count<1 || child->count>256 || child->items.size()!=child->count;
                    parent.boardFields=child->items;
                }
                if(parent.kind=="Array") {
                    ++parent.count;
                    parent.invalidItems |= child->kind!="Dictionary" || !key.isEmpty();
                    if(parent.count<=256) parent.items.append(child->fields);
                }
                child.reset();
            } else if(documentDictionary && pending.isEmpty() && (key=="Recorded" || key=="NotRecorded")) {
                if(!parent.label.isEmpty()) fail();
                parent.label=key;
            } else if(parent.kind=="Dictionary" && (key=="PositionPoint1" || key=="PositionPoint2" || key=="Name" || key=="CropAreaActive" || key=="RulerOrigin" || key=="PAR" || key=="DisplayMark")) {
                // Unrelated dictionaries may reuse these names. A duplicate
                // invalidates only a record that is selected as an artboard.
                if(parent.fields.contains(key)) parent.fields[key].append(Value());
                else parent.fields.insert(key,pending);
            } else if(parent.kind=="Array") {
                ++parent.count;parent.invalidItems=true;
            }
            pending.clear();
        } else {
            if(pending.size()>=256) fail();
            pending.append(token);
        }
    }
    if(!closed || !stack.isEmpty() || child || !pending.isEmpty()) fail();
    return result;
}

// Read only actual DSC header lines. A body string, nested document, or
// dictionary that happens to contain this spelling is not a page setting.
bool illustratorPageOrigin(const QByteArray &source, QPointF *origin) {
    bool found=false;
    for(qsizetype pos=0;pos<source.size();) {
        ImportBudget::checkpoint();
        const qsizetype start=pos;
        while(pos<source.size() && source[pos]!='\r' && source[pos]!='\n')++pos;
        const QByteArray row=source.mid(start,pos-start);
        while(pos<source.size() && (source[pos]=='\r' || source[pos]=='\n'))++pos;
        if(row.trimmed()=="%%EndComments" || row.startsWith("%%BeginDocument") || row.startsWith("%%BeginProlog") || row.startsWith("%%BeginSetup") || row.startsWith("%%Page:")
            || row.startsWith("%%BeginData") || row.startsWith("%%BeginBinary") || row.startsWith("%%BeginResource") || row.startsWith("%AI9_BeginDocumentData") || row.startsWith("%_"))break;
        if(row.trimmed().isEmpty())continue;
        if(!row.startsWith('%'))break;
        if(!row.startsWith("%%PageOrigin"))continue;
        if(row.size()>12 && row[12]!=':' && row[12]!=' ' && row[12]!='\t')continue;
        if(found || !row.startsWith("%%PageOrigin:"))throw std::runtime_error("Invalid Illustrator page origin.");
        const auto fields=QString::fromLatin1(row.mid(13)).split(QRegularExpression(QStringLiteral("\\s+")),Qt::SkipEmptyParts);
        bool xOk=false,yOk=false;
        const double x=fields.value(0).toDouble(&xOk),y=fields.value(1).toDouble(&yOk);
        if(fields.size()!=2 || !xOk || !yOk || !std::isfinite(x) || !std::isfinite(y) || std::abs(x)>1e7 || std::abs(y)>1e7)
            throw std::runtime_error("Invalid Illustrator page origin.");
        *origin={x,y};found=true;
    }
    return found;
}

PsImport::IllustratorLayout PsImport::illustratorLayout(const QByteArray &source, QString *error) {
    if (error) error->clear();
    try {
        QMap<QByteArray,QList<double>> fields;
        const QMap<QByteArray,int> keys={{"%%BoundingBox",4},{"%%HiResBoundingBox",4},{"%AI5_ArtSize",2},
            {"%AI3_TemplateBox",4},{"%%Canvassize",1},{"%AI24_LargeCanvasScale",1},{"%AI5_FileFormat",1}};
        bool ended=false;
        for (qsizetype pos=0;pos<source.size();) {
            ImportBudget::checkpoint();
            const qsizetype start=pos;
            while(pos<source.size() && source[pos]!='\r' && source[pos]!='\n')++pos;
            const QByteArray row=source.mid(start,pos-start);
            while(pos<source.size() && (source[pos]=='\r' || source[pos]=='\n'))++pos;
            if(pos>65536 || row.size()>65536)throw std::runtime_error("Illustrator geometry header exceeds 64 KiB.");
            // Legacy Illustrator puts a counted thumbnail after its geometry
            // comments. Stop before its bytes; never scan payload as metadata.
            if(row.trimmed()=="%%EndComments" || row.startsWith("%%BeginData:") || row.startsWith("%%BeginBinary:")) { ended=true;break; }
            if(row.startsWith("%%Begin") || row.startsWith("%%Page:") || row.startsWith("%AI9_BeginDocumentData") || row.startsWith("%_") || (!row.isEmpty() && !row.startsWith('%')))break;
            for(auto it=keys.cbegin();it!=keys.cend();++it) {
                const auto &key=it.key();
                if(!row.startsWith(key) || (row.size()>key.size() && row[key.size()]!=':' && row[key.size()]!=' ' && row[key.size()]!='\t'))continue;
                if(fields.contains(key))throw std::runtime_error("Duplicate Illustrator geometry header.");
                QByteArray value=row.mid(key.size());
                if(key!="%AI5_FileFormat") {if(!value.startsWith(':'))throw std::runtime_error("Invalid Illustrator geometry header.");value.remove(0,1);}
                const auto words=QString::fromLatin1(value).split(QRegularExpression(QStringLiteral("\\s+")),Qt::SkipEmptyParts);
                if(words.size()!=it.value())throw std::runtime_error("Invalid Illustrator geometry field.");
                QList<double> values;
                for(const auto &word:words) {bool ok=false;const double n=word.toDouble(&ok);if(!ok || !std::isfinite(n) || std::abs(n)>1e7)throw std::runtime_error("Invalid Illustrator geometry number.");values.append(n);}
                fields.insert(key,values);
            }
        }
        if(!ended || !fields.contains("%%HiResBoundingBox"))return {};
        const auto rect=[](const QList<double> &v){return QRectF(QPointF(v[0],v[1]),QPointF(v[2],v[3]));};
        IllustratorLayout result;result.inkBounds=rect(fields.value("%%HiResBoundingBox"));
        if(!result.inkBounds.isValid())throw std::runtime_error("Invalid Illustrator ink bounds.");
        if(fields.contains("%%BoundingBox")) {
            const auto integer=rect(fields.value("%%BoundingBox"));
            if(!integer.isValid() || !integer.adjusted(-0.001,-0.001,0.001,0.001).contains(result.inkBounds))throw std::runtime_error("Contradictory Illustrator ink bounds.");
        }
        if(fields.contains("%AI24_LargeCanvasScale"))result.scale=fields.value("%AI24_LargeCanvasScale")[0];
        if(result.scale!=1 && result.scale!=10)throw std::runtime_error("Unsupported Illustrator geometry scale.");
        auto boards=illustratorArtboards(source);
        const auto size=fields.value("%AI5_ArtSize"),templ=fields.value("%AI3_TemplateBox");
        if(boards.boards.isEmpty()) {
            // Illustrator 10 compatibility uses this legacy header instead of
            // ArtboardArray. The integer box's half-size is truncated *after*
            // ceiling the exact dimension: an odd 101 pt size uses 50, not 51.
            if(fields.value("%AI5_FileFormat")!=QList<double>{6} || size.size()!=2 || templ.size()!=4)return {};
            if(size[0]<=0 || size[1]<=0 || templ[0]!=templ[2] || templ[1]!=templ[3])throw std::runtime_error("Invalid legacy Illustrator artboard.");
            const double left=templ[0]-0.5-std::floor(std::ceil(size[0])/2),top=templ[1]+0.5+std::floor(std::ceil(size[1])/2);
            NativeArtboards::Board board;board.name=QStringLiteral("Artboard 1");board.rect=QRectF(left,top-size[1],size[0],size[1]);boards.boards.append(board);
        }
        result.bounds=boards.bounds();
        if(!result.bounds.isValid() || result.bounds.width()*result.scale>1e7 || result.bounds.height()*result.scale>1e7
            || std::abs(result.bounds.left()*result.scale)>1e7 || std::abs(result.bounds.bottom()*result.scale)>1e7)throw std::runtime_error("Invalid Illustrator artboard geometry.");
        const double canvas=fields.contains("%%Canvassize")?fields.value("%%Canvassize")[0]:16384;
        if(canvas<1)throw std::runtime_error("Invalid Illustrator canvas size.");
        const QPointF centre=templ.size()==4?QPointF(templ[0],templ[1]):result.bounds.center();
        const QPointF origin(canvas/2-centre.x(),canvas/2+centre.y());
        result.artboards=boards.metadata(result.bounds,origin,result.scale);result.boardCount=boards.boards.size();
        const auto num=[](double n){return QString::number(n,'g',17);};
        result.rootAttributes=QStringLiteral(" omavector:ai-document=\"1\" omavector:ai-active-artboard=\"ai-artboard-%1\" omavector:ai-coordinate-origin=\"%2 %3\" omavector:ai-canvas-origin=\"%4 %5\" omavector:ai-canvas-size=\"%6\"")
            .arg(boards.active+1).arg(num(result.bounds.left()),num(result.bounds.bottom()),num(origin.x()),num(origin.y()),num(canvas));
        if(result.scale!=1)result.rootAttributes+=QStringLiteral(" omavector:ai-large-canvas-scale=\"%1\"").arg(num(result.scale));
        QPointF pageOrigin;
        if(illustratorPageOrigin(source,&pageOrigin))result.rootAttributes+=QStringLiteral(" omavector:ai-page-origin=\"%1 %2\"").arg(num(pageOrigin.x()),num(pageOrigin.y()));
        return result;
    } catch(const std::exception &e) {if(error)*error=QString::fromUtf8(e.what());return {};}
}

QString PsImport::toSvgIllustratorPrivate(const QByteArray &source, QString *error, const QString &title, ImportReport *report, const QByteArray &cmykProfile, const QByteArray &rgbProfile, const QString &blendSpace, const QString &blendDefinitions, bool tolerant, const FontProvider &fonts) {
    try {
        // Large Illustrator documents keep editing coordinates at one tenth
        // of their physical point size. Interpret only a real header record;
        // a spelling in artwork, a nested file or a dictionary is not a scale.
        double scale=1;bool hasScale=false;
        const QByteArray scaleKey="%AI24_LargeCanvasScale";
        for(qsizetype pos=0;pos<source.size();) {
            ImportBudget::checkpoint();
            const qsizetype start=pos;
            while(pos<source.size() && source[pos]!='\r' && source[pos]!='\n')++pos;
            const QByteArray row=source.mid(start,pos-start);
            while(pos<source.size() && (source[pos]=='\r' || source[pos]=='\n'))++pos;
            if(row.trimmed()=="%%EndComments" || row.startsWith("%%BeginDocument") || row.startsWith("%%BeginProlog") || row.startsWith("%%BeginSetup") || row.startsWith("%%Page:")
                || row.startsWith("%%BeginData") || row.startsWith("%%BeginBinary") || row.startsWith("%%BeginResource") || row.startsWith("%AI9_BeginDocumentData") || row.startsWith("%_"))break;
            if(row.trimmed().isEmpty())continue;
            if(!row.startsWith('%'))break;
            if(!row.startsWith(scaleKey))continue;
            if(row.size()>scaleKey.size() && row[scaleKey.size()]!=':' && row[scaleKey.size()]!=' ' && row[scaleKey.size()]!='\t')continue;
            if(hasScale || !row.startsWith(scaleKey+':'))throw std::runtime_error("Invalid Illustrator large canvas scale.");
            bool ok=false;scale=QString::fromLatin1(row.mid(scaleKey.size()+1)).trimmed().toDouble(&ok);
            if(!ok || (scale!=1 && scale!=10))throw std::runtime_error("Unsupported Illustrator large canvas scale.");
            hasScale=true;
        }
        QPointF pageOrigin;const bool hasPageOrigin=illustratorPageOrigin(source,&pageOrigin);
        const QString header=QString::fromLatin1(source.left(source.indexOf("%%EndComments")));
        static const QRegularExpression bounds(QStringLiteral("%%(?:HiRes)?BoundingBox:\\s*([-+.\\deE]+)\\s+([-+.\\deE]+)\\s+([-+.\\deE]+)\\s+([-+.\\deE]+)"));
        static const QRegularExpression crop(QStringLiteral("%AI3_Cropmarks:\\s*([-+.\\deE]+)\\s+([-+.\\deE]+)\\s+([-+.\\deE]+)\\s+([-+.\\deE]+)"));
        auto match=crop.match(header); if (!match.hasMatch()) match=bounds.match(header);
        if (!match.hasMatch()) throw std::runtime_error("Missing Illustrator artboard bounds.");
        QRectF box(QPointF(match.captured(1).toDouble(),match.captured(2).toDouble()),QPointF(match.captured(3).toDouble(),match.captured(4).toDouble()));
        const auto artboards=illustratorArtboards(source);
        QString layoutError;const auto layout=illustratorLayout(source,&layoutError);
        if(!layoutError.isEmpty())throw std::runtime_error(layoutError.toStdString());
        if(!artboards.boards.isEmpty()) box=artboards.bounds();
        else if(layout.valid())box=layout.bounds;
        if (!box.isValid() || !std::isfinite(box.width()*scale) || !std::isfinite(box.height()*scale)
            || box.width()*scale>1e7 || box.height()*scale>1e7)
            throw std::runtime_error("Invalid Illustrator artboard bounds.");
        const QByteArray program=illustratorPrivateProgram(source,0,tolerant);
        const bool cmyk=header.contains(QRegularExpression(QStringLiteral("%AI9_ColorModel:\\s*(?:0|2)\\b")));
        SvgBuilder builder; builder.setPathPrecision(12); Interp interpreter(builder,program,report,true); interpreter.setModernIllustrator(cmyk,cmykProfile,rgbProfile); interpreter.setTolerant(tolerant); interpreter.setPageBox(box);
        interpreter.setFontProvider(AiPrivate::fontProvider(source,fonts));
        static const QRegularExpression canvas(QStringLiteral("%%Canvassize:\\s*([-+.\\deE]+)"));
        static const QRegularExpression templateBox(QStringLiteral("%AI3_TemplateBox:\\s*([-+.\\deE]+)\\s+([-+.\\deE]+)"));
        const auto canvasMatch=canvas.match(header), templateMatch=templateBox.match(header);
        const double canvasSize=canvasMatch.hasMatch() ? canvasMatch.captured(1).toDouble() : 16384;
        if (!std::isfinite(canvasSize) || canvasSize<1 || canvasSize>1e7) throw std::runtime_error("Invalid Illustrator canvas size.");
        const QPointF centre=templateMatch.hasMatch() ? QPointF(templateMatch.captured(1).toDouble(),templateMatch.captured(2).toDouble()) : box.center();
        interpreter.setSymbolOrigin({canvasSize/2-centre.x(),canvasSize/2+centre.y()});
        if (!interpreter.run(error) || builder.isEmpty()) return {};
        const QString space=interpreter.nativeBlendSpace(blendSpace);
        builder.addDefinitions(blendDefinitions);
        builder.appendDocumentMetadata(artboards.boards.isEmpty() && layout.valid() ? layout.artboards : artboards.metadata(box,{canvasSize/2-centre.x(),canvasSize/2+centre.y()},scale));
        QString svg=builder.finish(box,title,QStringLiteral(" omavector:pdf-page=\"1\" omavector:pdf-group=\"%1\"").arg(PdfBlend::group(space,true,false)),scale);
        if(scale!=1 && !(artboards.boards.isEmpty() && layout.valid()))svg.insert(svg.indexOf('>'),QStringLiteral(" omavector:ai-large-canvas-scale=\"%1\"").arg(QString::number(scale,'g',17)));
        if(hasPageOrigin && !(artboards.boards.isEmpty() && layout.valid()))svg.insert(svg.indexOf('>'),QStringLiteral(" omavector:ai-page-origin=\"%1 %2\"").arg(QString::number(pageOrigin.x(),'g',17),QString::number(pageOrigin.y(),'g',17)));
        if(!artboards.boards.isEmpty()) {
            svg.insert(svg.indexOf('>'),QStringLiteral(" omavector:ai-document=\"1\" omavector:ai-active-artboard=\"ai-artboard-%1\" omavector:ai-coordinate-origin=\"%2 %3\"").arg(artboards.active+1).arg(QString::number(box.x(),'g',17),QString::number(box.bottom(),'g',17)));
            const QPointF origin(canvasSize/2-centre.x(),canvasSize/2+centre.y());
            svg.insert(svg.indexOf('>'),QStringLiteral(" omavector:ai-canvas-origin=\"%1 %2\" omavector:ai-canvas-size=\"%3\"").arg(QString::number(origin.x(),'g',17),QString::number(origin.y(),'g',17),QString::number(canvasSize,'g',17)));
            if(report) report->pages=artboards.boards.size();
        }
        if(artboards.boards.isEmpty() && layout.valid()) {
            // Legacy single-board metadata must survive native drawing too.
            svg.insert(svg.indexOf('>'),layout.rootAttributes);
            if(report)report->pages=layout.boardCount;
        }
        // A complete native document already carries its authoring blend
        // space on the page group. A second SVG RGB context would override
        // CMYK profile selection during subsequent editable exports.
        svg.insert(svg.indexOf('>'),artboards.boards.isEmpty()
            ? QStringLiteral(" color-interpolation=\"sRGB\" omavector:svg-compositing=\"sRGB\"")
            : QStringLiteral(" color-interpolation=\"sRGB\""));
        return svg;
    } catch (const std::exception &e) { if (error) *error=QString::fromUtf8(e.what()); return {}; }
}

bool PsImport::looksLikeIllustrator(const QByteArray &head) {
    static const QRegularExpression creator(QStringLiteral("%%Creator:[^\\n\\r]*Adobe Illustrator\\\\?\\(?(?:R|TM)?\\\\?\\)?\\s*(\\d+)"));
    static const QRegularExpression format(QStringLiteral("%AI5_FileFormat\\s+(\\d+(?:\\.\\d+)?)"));
    const QString text = QString::fromLatin1(head.left(16384));
    if (const auto m = creator.match(text); m.hasMatch()) return m.captured(1).toInt() <= 8;
    if (const auto m = format.match(text); m.hasMatch()) return m.captured(1).toDouble() < 5;
    return false;
}

QString PsImport::toSvgIllustrator(const QByteArray &bytesIn, QString *error, bool *partial, const QString &title, ImportReport *report) {
    ImportBudget budget;
    if (report) *report = {title.isEmpty() ? QStringLiteral("Illustrator artwork") : title, "Illustrator", 1};
    if (partial) *partial = false;
    QRectF box;
    const QByteArray ps = prepare(bytesIn, &box, error);
    if (ps.isEmpty()) return {};
    SvgBuilder b;
    const QByteArray program = illustratorProgram(ps);
    Interp interp(b, program, report, true);
    interp.setPageBox(box);
    QString err;
    const bool ok = interp.run(&err);
    if (partial) *partial = !ok && interp.drewSomething();
    if (!ok) { if (error) *error = err.isEmpty() ? QStringLiteral("Nothing could be drawn") : err; return {}; }
    try { ImportBudget::checkpoint(); } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return {}; }
    if (b.isEmpty()) { if (error) *error = QStringLiteral("The Illustrator file drew nothing"); return {}; }
    // Marked as an imported page: its layers stay layers under the page group.
    return b.finish(box, title, QStringLiteral(" omavector:pdf-page=\"1\""));
}

bool PsImport::looksLikePostScript(const QByteArray &head) {
    return head.startsWith("%!") || (head.size() > 4 && uchar(head[0]) == 0xC5 && uchar(head[1]) == 0xD0 && uchar(head[2]) == 0xD3 && uchar(head[3]) == 0xC6);
}

QByteArray PsImport::prepare(const QByteArray &bytes, QRectF *bounds, QString *error, QByteArray *editingTail) {
    if (error) error->clear();
    if (editingTail) editingTail->clear();
    try {
        const auto result = readContainer(bytes);
        if (bounds) *bounds = result.box;
        if (editingTail) *editingTail = result.editingTail;
        return result.ps;
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return {}; }
}

QString PsImport::toSvg(const QByteArray &bytesIn, QString *error, bool *partial, const QString &title, ImportReport *report) {
    ImportBudget budget;
    if (error) error->clear();
    if (partial) *partial=false;
    QRectF box; QByteArray editingTail;
    const QByteArray ps=prepare(bytesIn,&box,error,&editingTail);
    if (ps.isEmpty()) return {};
    QString nativeStopped;
    const QString native=AiPrivate::toSvgEps(editingTail,&nativeStopped,title,report);
    if (!native.isEmpty()) return native;
    try { ImportBudget::checkpoint(); } catch (const std::exception &e) { if (error) *error=QString::fromUtf8(e.what()); return {}; }
    // An Illustrator 3–8 file reads natively, with its layers, gradients and text.
    if (nativeStopped.isEmpty() && looksLikeIllustrator(ps.left(16384))) {
        ImportReport attempt; bool incomplete = false; QString reason;
        const QString svg = toSvgIllustrator(bytesIn, &reason, &incomplete, title, report ? &attempt : nullptr);
        if (!svg.isEmpty() && !incomplete) { if (report) *report = attempt; if (partial) *partial = false; if (error) error->clear(); return svg; }
    }
    if (report) *report = {title.isEmpty() ? QStringLiteral("PostScript artwork") : title, "PostScript", 1};
    if (report && !nativeStopped.isEmpty()) report->add("ai.native-stopped","changed",1,"Artwork",
        QStringLiteral("The Illustrator editing section was not read (%1); printable PostScript was used instead.").arg(nativeStopped));
    SvgBuilder b;
    Interp interp(b, ps, report);
    interp.setPageBox(box);
    QString err;
    const bool ok = interp.run(&err);
    if (partial) *partial = !ok && interp.drewSomething();
    if (!ok && !interp.drewSomething()) { if (error) *error = err.isEmpty() ? QStringLiteral("Nothing could be drawn") : err; return {}; }
    if (!ok && error) *error = err;
    try { ImportBudget::checkpoint(); } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return {}; }
    if (!ok && report) report->add("eps.partial", "missing", 1, "PostScript content", "Import stopped before the end of the artwork: " + err);
    if (b.isEmpty()) { if (error) *error = QStringLiteral("The PostScript drew nothing"); return {}; }
    return b.finish(box, title);
}

QString PsImport::toSvg(const QString &path, QString *error, bool *partial, ImportReport *report) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) { if (error) *error = f.errorString(); return {}; }
    return toSvg(f.readAll(), error, partial, QFileInfo(path).fileName(), report);
}
