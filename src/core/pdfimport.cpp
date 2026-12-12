#include "pdfimport.h"
#include "devicecmyk.h"
#include "readbudget.h"
#include "pngimage.h"
#include "pdfblend.h"
#include "pdfdevicen.h"
#include "pdfcalibrated.h"
#include "pdfimagecodec.h"
#include "pdffont.h"
#include "aiprivate.h"
#include "importverify.h"
#include <QCryptographicHash>
#include <QColorSpace>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QScopedValueRollback>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>
#include "vectorimport.h"
#include "node.h"
#include "pdfmesh.h"
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/Buffer.hh>
#include <qpdf/Pipeline.hh>
#include <QBuffer>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QRawFont>
#include <QHash>
#include <QImage>
#include <QImageReader>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <vector>
#include <zlib.h>
#include <lcms2.h>

namespace {
using OH = QPDFObjectHandle;

class BoundedBytes final : public Pipeline {
public:
    explicit BoundedBytes(qsizetype limit) : Pipeline("bounded PDF data", nullptr), m_limit(limit) {}
    QByteArray bytes;
    bool exceeded = false;
    void write(const unsigned char *data, size_t size) override {
        if (size > size_t(m_limit - bytes.size())) { exceeded = true; throw std::runtime_error("PDF decoded data exceeds its size limit"); }
        ImportBudget::charge(ImportBudget::Decoded, qint64(size));
        bytes.append(reinterpret_cast<const char *>(data), qsizetype(size));
    }
    void finish() override {}
private:
    qsizetype m_limit;
};

// ── small helpers ────────────────────────────────────────────────────────

double num(const OH &o, double fallback = 0) { return o.isNumber() ? o.getNumericValue() : fallback; }
// PDF numbers are unbounded; converting an out-of-range or non-finite double
// to int is undefined behaviour. Saturate to the int range instead.
int toInt(double v) { return std::isfinite(v) ? int(std::clamp(std::trunc(v), double(INT_MIN), double(INT_MAX))) : 0; }
int inum(const OH &o, double fallback = 0) { return toInt(num(o, fallback)); }
QString name(const OH &o) { return o.isName() ? QString::fromStdString(o.getName()) : QString(); }
std::vector<double> numbers(const OH &o) {
    std::vector<double> v;
    if (o.isArray()) for (int i = 0; i < o.getArrayNItems(); ++i) v.push_back(num(o.getArrayItem(i)));
    else if (o.isNumber()) v.push_back(o.getNumericValue());
    return v;
}
QRectF rectOf(const OH &o) {
    const auto v = numbers(o);
    if (v.size() < 4) return {};
    return QRectF(QPointF(std::min(v[0], v[2]), std::min(v[1], v[3])), QPointF(std::max(v[0], v[2]), std::max(v[1], v[3])));
}
QTransform matrixOf(const OH &o, const QTransform &fallback = QTransform()) {
    const auto v = numbers(o);
    if (v.size() < 6) return fallback;
    return QTransform(v[0], v[1], v[2], v[3], v[4], v[5]);
}
bool pipeDecoded(OH stream, Pipeline *sink, qpdf_stream_decode_level_e level) {
    // RunLength is lossless and legal in content/resource streams too.
    if (level == qpdf_dl_generalized) level = qpdf_dl_specialized;
    bool filtered = false;
    const bool ok = stream.pipeStreamData(sink, &filtered, 0, level, true);
    const OH filters = stream.getDict().getKey("/Filter");
    // Overall success may mean raw passthrough for an unknown filter. Only
    // streams without filters, or actually decoded streams, are sample/content data.
    return ok && (filtered || filters.isNull() || (filters.isArray() && filters.getArrayNItems()==0));
}
QByteArray streamBytes(OH stream, qpdf_stream_decode_level_e level = qpdf_dl_generalized, bool required = true) {
    if (!stream.isStream()) return {};
    try {
        BoundedBytes sink(64LL*1024*1024);
        if (required ? pipeDecoded(stream, &sink, level) : stream.pipeStreamData(&sink, nullptr, 0, level, true)) return sink.bytes;
    } catch (const std::exception &) { ImportBudget::checkpoint(); }
    if (required) throw std::runtime_error("The PDF content stream could not be decoded within its limit.");
    return {}; // Encoded bytes must never be interpreted as decoded content.
}
QByteArray inflateAll(const QByteArray &in) {
    QByteArray out;
    z_stream zs{}; if (inflateInit(&zs) != Z_OK) return {};
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.constData())); zs.avail_in = uInt(in.size());
    char chunk[65536];
    int rc;
    do {
        zs.next_out = reinterpret_cast<Bytef *>(chunk); zs.avail_out = sizeof chunk;
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END) break;
        const int count = int(sizeof chunk - zs.avail_out);
        if (count > 64LL*1024*1024-out.size()) { inflateEnd(&zs); throw std::runtime_error("PDF inflated data exceeds 64 MiB."); }
        try { ImportBudget::charge(ImportBudget::Decoded, count); } catch (...) { inflateEnd(&zs); throw; }
        out.append(chunk, count);
    } while (rc != Z_STREAM_END);
    inflateEnd(&zs);
    return out;
}
QColor cmykColor(double c, double m, double y, double k) {
    const auto rgb = DeviceCmyk::toRgb(c, m, y, k);
    return QColor::fromRgbF(rgb[0], rgb[1], rgb[2]);
}
QColor labColor(double L, double a, double b) {
    // CIE L*a*b* (D50) → sRGB, good enough for on-screen editing of print files.
    const double fy = (L + 16) / 116, fx = fy + a / 500, fz = fy - b / 200;
    auto finv = [](double t) { return t > 6.0 / 29 ? t * t * t : 3.0 * (6.0 / 29) * (6.0 / 29) * (t - 4.0 / 29); };
    const double X = 0.9642 * finv(fx), Y = 1.0 * finv(fy), Z = 0.8249 * finv(fz);
    double r = 3.1339 * X - 1.6170 * Y - 0.4906 * Z, g = -0.9785 * X + 1.9160 * Y + 0.0333 * Z, bl = 0.0720 * X - 0.2290 * Y + 1.4057 * Z;
    auto gam = [](double v) { v = std::clamp(v, 0.0, 1.0); return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - 0.055; };
    return QColor::fromRgbF(gam(r), gam(g), gam(bl));
}

// ── PDF functions (types 0, 2, 3, 4) ─────────────────────────────────────

struct PdfFunction {
    int type = -1;
    bool linearApproximation = false, orderedStitching = false;
    QString diagnostic;
    std::vector<double> domain, range;
    // type 2
    std::vector<double> c0, c1; double n = 1;
    // type 3
    std::vector<std::shared_ptr<PdfFunction>> parts; std::vector<double> bounds, encode;
    // type 0
    std::vector<int> size; int bps = 8; std::vector<double> decode; std::vector<double> samples; int outputs = 1;
    // type 4
    std::vector<QByteArray> program;
    // an array of functions, one per output
    std::vector<std::shared_ptr<PdfFunction>> array;

    // Work shared by one load: every node is charged against a budget and
    // indirect objects on the current path are tracked, so a function that
    // refers to itself (or fans out) is rejected instead of expanding.
    struct LoadState { int nodes = 0, limit = 512; std::set<QPDFObjGen> active; QString failure; };
    static constexpr int NodeLimit = 512;
    // PDF 32000-1 limits the Type 4 operand stack to 100 entries.
    static constexpr size_t StackLimit = 100;
    static constexpr qsizetype ProgramLimit = 64 * 1024;
    static constexpr int NestingLimit = 64;

    static std::shared_ptr<PdfFunction> load(OH o, int depth = 0);
    static std::shared_ptr<PdfFunction> load(OH o, int depth, LoadState &state);
    std::vector<double> eval(std::vector<double> in) const;
};

std::vector<QByteArray> tokenizePs(const QByteArray &src) {
    std::vector<QByteArray> out;
    int i = 0;
    while (i < src.size()) {
        const char c = src[i];
        if (isspace(uchar(c))) { ++i; continue; }
        if (c == '%') { while (i < src.size() && src[i] != '\n') ++i; continue; }
        if (c == '{' || c == '}' || c == '[' || c == ']') { out.push_back(QByteArray(1, c)); ++i; continue; }
        if(c=='<' && i+1<src.size() && src[i+1]!='<') {
            QByteArray token("<");++i;
            while(i<src.size() && src[i]!='>') {if(!isspace(uchar(src[i])))token+=src[i];++i;}
            if(i<src.size()){token+='>';++i;}out.push_back(token);continue;
        }
        int j = i;
        while (j < src.size() && !isspace(uchar(src[j])) && src[j] != '{' && src[j] != '}' && src[j] != '[' && src[j] != ']') ++j;
        out.push_back(src.mid(i, j - i));
        i = j;
    }
    return out;
}

std::shared_ptr<PdfFunction> PdfFunction::load(OH o, int depth) {
    LoadState state;
    // Dense, flat colour ramps are bounded linear work, unlike a recursive
    // stitching graph. The editable PDF writer can legitimately emit several
    // thousand of these small Type 2 segments after colour-space sampling.
    const auto d=o.isStream() ? o.getDict() : o;
    if (d.isDictionary() && inum(d.getKey("/FunctionType"),-1)==3) {
        const auto parts=d.getKey("/Functions"), bounds=d.getKey("/Bounds"), encode=d.getKey("/Encode"), domain=d.getKey("/Domain");
        const int count=parts.isArray() ? parts.getArrayNItems() : 0;
        const auto finiteArray=[](OH a,int size) {
            if (!a.isArray() || a.getArrayNItems()!=size) return false;
            for (int i=0; i<size; ++i) if (!a.getArrayItem(i).isNumber() || !std::isfinite(num(a.getArrayItem(i))) || std::abs(num(a.getArrayItem(i)))>1e12) return false;
            return true;
        };
        bool flat=count>=NodeLimit && count<=4096 && finiteArray(domain,2) && num(domain.getArrayItem(0))<num(domain.getArrayItem(1))
            && finiteArray(bounds,count-1) && finiteArray(encode,count*2);
        double previous=flat ? num(domain.getArrayItem(0)) : 0;
        int outputs=-1;
        for (int i=0; flat && i<count; ++i) {
            if (!(i%128)) ImportBudget::checkpoint();
            const auto part=parts.getArrayItem(i);
            const auto leaf=part.isStream() ? part.getDict() : part;
            if (!leaf.isDictionary() || inum(leaf.getKey("/FunctionType"),-1)!=2 || num(leaf.getKey("/N"),-1)!=1) {flat=false;break;}
            const auto a=leaf.getKey("/C0"), b=leaf.getKey("/C1"), range=leaf.getKey("/Range"), leafDomain=leaf.getKey("/Domain");
            const int n=a.isArray() ? a.getArrayNItems() : 0;
            flat=n>=1 && n<=32 && (outputs<0 || outputs==n) && finiteArray(a,n) && finiteArray(b,n)
                && finiteArray(leafDomain,2) && num(leafDomain.getArrayItem(0))<num(leafDomain.getArrayItem(1))
                && (range.isNull() || finiteArray(range,2*n));
            if (flat) for (int j=0; !range.isNull() && j<n; ++j) flat &= num(range.getArrayItem(2*j))<=num(range.getArrayItem(2*j+1));
            outputs=n;
            if (i<count-1) { const double next=num(bounds.getArrayItem(i)); flat &= next>previous && next<num(domain.getArrayItem(1)); previous=next; }
        }
        if (flat) { state.limit=count+1; ImportBudget::charge(ImportBudget::Operations,count); }
    }
    auto f = load(o, depth, state);
    if (state.failure.isEmpty()) return f;
    auto rejected = std::make_shared<PdfFunction>();
    rejected->diagnostic = state.failure;
    return rejected;
}

std::shared_ptr<PdfFunction> PdfFunction::load(OH o, int depth, LoadState &state) {
    auto f = std::make_shared<PdfFunction>();
    if (depth > 8 || !state.failure.isEmpty()) return f;
    if (++state.nodes > state.limit) {
        state.failure = QStringLiteral("The function exceeds %1 parts").arg(state.limit);
        return f;
    }
    const bool indirect = o.isIndirect();
    const QPDFObjGen id = indirect ? o.getObjGen() : QPDFObjGen();
    if (indirect && !state.active.insert(id).second) {
        state.failure = QStringLiteral("The function refers to itself");
        return f;
    }
    struct Leave { LoadState &s; bool on; QPDFObjGen id; ~Leave() { if (on) s.active.erase(id); } } leave{state, indirect, id};
    const auto reject = [&](const QString &why) {
        f->type = -1; f->diagnostic = why; return f;
    };
    if (o.isArray()) {
        for (int i = 0; i < o.getArrayNItems() && state.failure.isEmpty(); ++i) f->array.push_back(load(o.getArrayItem(i), depth + 1, state));
        f->type = -2;
        return f;
    }
    OH d = o.isStream() ? o.getDict() : o;
    if (!d.isDictionary()) return f;
    f->type = inum(d.getKey("/FunctionType"), -1);
    f->domain = numbers(d.getKey("/Domain"));
    f->range = numbers(d.getKey("/Range"));
    if (f->type == 2) {
        f->c0 = numbers(d.getKey("/C0")); f->c1 = numbers(d.getKey("/C1")); f->n = num(d.getKey("/N"), 1);
        if (f->c0.empty()) f->c0 = {0}; if (f->c1.empty()) f->c1 = {1};
    } else if (f->type == 3) {
        OH fs = d.getKey("/Functions");
        if (fs.isArray()) for (int i = 0; i < fs.getArrayNItems() && state.failure.isEmpty(); ++i) f->parts.push_back(load(fs.getArrayItem(i), depth + 1, state));
        f->bounds = numbers(d.getKey("/Bounds")); f->encode = numbers(d.getKey("/Encode"));
        f->orderedStitching=std::is_sorted(f->bounds.cbegin(),f->bounds.cend());
    } else if (f->type == 0) {
        const OH sizes = d.getKey("/Size");
        if (!o.isStream() || !sizes.isArray() || sizes.getArrayNItems() < 1 || sizes.getArrayNItems() > 32)
            return reject("Sampled functions need a stream and 1–32 input dimensions");
        const auto values = [&](const char *key, int count, bool ordered, bool optional, std::vector<double> &out) {
            OH a = d.getKey(key); out.clear();
            if (a.isNull() && optional) return true;
            if (!a.isArray() || a.getArrayNItems() != count) return false;
            for (int i = 0; i < count; ++i) {
                OH item = a.getArrayItem(i); const double v = num(item);
                if (!item.isNumber() || !std::isfinite(v) || std::abs(v) > 1e12) return false;
                out.push_back(v);
                if (ordered && i % 2 && out[size_t(i-1)] > v) return false;
            }
            return true;
        };
        OH ranges = d.getKey("/Range");
        if (!ranges.isArray() || ranges.getArrayNItems() < 2 || ranges.getArrayNItems() > 64 || ranges.getArrayNItems() % 2)
            return reject("Sampled functions need 1–32 output ranges");
        f->outputs = ranges.getArrayNItems() / 2;
        if (!values("/Domain", sizes.getArrayNItems()*2, true, false, f->domain) ||
            !values("/Range", f->outputs*2, true, false, f->range) ||
            !values("/Encode", sizes.getArrayNItems()*2, false, true, f->encode) ||
            !values("/Decode", f->outputs*2, false, true, f->decode))
            return reject("Sampled function Domain, Range, Encode or Decode is invalid");
        OH bits = d.getKey("/BitsPerSample");
        const double bitValue = num(bits, -1);
        if (!bits.isInteger() || (bitValue != 1 && bitValue != 2 && bitValue != 4 && bitValue != 8 &&
                                 bitValue != 12 && bitValue != 16 && bitValue != 24 && bitValue != 32))
            return reject("Sampled function bit depth is unsupported");
        f->bps = int(bitValue);
        const double order = num(d.getKey("/Order"), 1);
        if ((!d.getKey("/Order").isNull() && !d.getKey("/Order").isInteger()) || (order != 1 && order != 3))
            return reject("Sampled function interpolation order is invalid");
        f->linearApproximation = order == 3;
        constexpr size_t sampleLimit = 1024*1024;
        size_t total = size_t(f->outputs); int varying = 0;
        for (int i = 0; i < sizes.getArrayNItems(); ++i) {
            OH item = sizes.getArrayItem(i); const double count = num(item);
            if (!item.isInteger() || count < 1 || count > double(sampleLimit) ||
                total > sampleLimit / size_t(count))
                return reject("Sampled function exceeds 1048576 values or has an invalid Size");
            if (count > 1 && ++varying > 12)
                return reject("Sampled function exceeds 12 varying input dimensions");
            f->size.push_back(int(count)); total *= size_t(count);
        }
        BoundedBytes data(4*1024*1024);
        try {
            if (!pipeDecoded(o, &data, qpdf_dl_generalized))
                return reject("Sampled function data cannot be decoded");
        } catch (const std::exception &) {
            ImportBudget::checkpoint();
            return reject("Sampled function data is damaged or exceeds 4 MiB");
        }
        if (size_t(data.bytes.size()) < (total*size_t(f->bps)+7)/8)
            return reject("Sampled function data is truncated");
        const quint64 mask = (quint64(1) << f->bps) - 1;
        f->samples.reserve(total);
        quint64 acc = 0; int available = 0; qsizetype pos = 0;
        for (size_t k = 0; k < total; ++k) {
            while (available < f->bps) { acc = (acc << 8) | uchar(data.bytes[pos++]); available += 8; }
            available -= f->bps;
            f->samples.push_back(double((acc >> available) & mask) / double(mask));
            acc &= available ? (quint64(1) << available) - 1 : 0;
        }
    } else if (f->type == 4 && o.isStream()) {
        // Calculator programs are tiny; bound the source before tokenising.
        BoundedBytes data(ProgramLimit);
        bool decoded = false;
        try { decoded = pipeDecoded(o, &data, qpdf_dl_generalized); }
        catch (const std::exception &) { ImportBudget::checkpoint(); }
        if (data.exceeded) return reject("Calculator function program exceeds 64 KiB");
        if (!decoded) return reject("Calculator function data is damaged or cannot be decoded");
        f->program = tokenizePs(data.bytes);
        int level = 0;
        for (const auto &token : f->program) {
            if (token == "{" && ++level > NestingLimit) return reject("Calculator function nesting exceeds its limit");
            if (token == "}" && --level < 0) return reject("Calculator function braces are unbalanced");
        }
        if (level) return reject("Calculator function braces are unbalanced");
    }
    return f;
}

double interp(double x, double a, double b, double c, double d) { return std::abs(b - a) < 1e-12 ? c : c + (x - a) * (d - c) / (b - a); }

std::vector<double> PdfFunction::eval(std::vector<double> in) const {
    ImportBudget::charge(ImportBudget::Operations, 1);
    std::vector<double> out;
    if (type == -2) { for (const auto &p : array) { auto r = p->eval(in); out.push_back(r.empty() ? 0 : r[0]); } return out; }
    for (size_t i = 0; i < in.size() && 2 * i + 1 < domain.size(); ++i) in[i] = std::clamp(in[i], domain[2 * i], domain[2 * i + 1]);
    const double x = in.empty() ? 0 : in[0];
    if (type == 2) {
        const size_t n0 = std::max(c0.size(), c1.size());
        for (size_t i = 0; i < n0; ++i) {
            const double a = i < c0.size() ? c0[i] : 0, b = i < c1.size() ? c1[i] : 1;
            out.push_back(a + (n == 1 ? x : std::pow(std::max(x, 0.0), n)) * (b - a));
        }
    } else if (type == 3) {
        const double d0 = domain.size() >= 2 ? domain[0] : 0, d1 = domain.size() >= 2 ? domain[1] : 1;
        size_t k = orderedStitching ? size_t(std::upper_bound(bounds.cbegin(),bounds.cend(),x)-bounds.cbegin()) : 0;
        if (!orderedStitching) while (k < bounds.size() && x >= bounds[k]) ++k;
        if (k >= parts.size()) k = parts.empty() ? 0 : parts.size() - 1;
        if (parts.empty()) return {0};
        const double lo = k == 0 ? d0 : bounds[k - 1], hi = k == bounds.size() ? d1 : bounds[k];
        const double e0 = 2 * k + 1 < encode.size() ? encode[2 * k] : 0, e1 = 2 * k + 1 < encode.size() ? encode[2 * k + 1] : 1;
        out = parts[k]->eval({interp(x, lo, hi, e0, e1)});
    } else if (type == 0) {
        if (size.empty() || outputs < 1) return {0};
        // PDF sample tables vary fastest in the first input dimension.
        // Combine both neighboring samples on every varying axis; rounding
        // later axes causes visible steps in DeviceN tints and sampled images.
        std::vector<std::pair<size_t, double>> corners{{0, 1}};
        size_t stride = 1;
        for (size_t i = 0; i < size.size(); ++i) {
            const double e0 = encode.empty() ? 0 : encode[2*i];
            const double e1 = encode.empty() ? size[i]-1 : encode[2*i+1];
            const double v = i < in.size() && std::isfinite(in[i]) ? in[i] : domain[2*i];
            const double at = std::clamp(interp(v, domain[2*i], domain[2*i+1], e0, e1), 0., double(size[i]-1));
            const size_t low = size_t(std::floor(at)), high = std::min(low+1, size_t(size[i]-1));
            const double t = at-double(low);
            const size_t count = corners.size();
            for (size_t j = 0; j < count; ++j) {
                const auto [offset, weight] = corners[j];
                if (high != low && t > 0) corners.emplace_back(offset+high*stride, weight*t);
                corners[j] = {offset+low*stride, weight*(1-t)};
            }
            stride *= size_t(size[i]);
        }
        out.assign(size_t(outputs), 0);
        for (const auto &[offset, weight] : corners)
            for (int j = 0; j < outputs; ++j) out[size_t(j)] += weight*samples[offset*size_t(outputs)+size_t(j)];
        for (int j = 0; j < outputs; ++j) {
            const double lo = decode.empty() ? range[2*j] : decode[2*j];
            const double hi = decode.empty() ? range[2*j+1] : decode[2*j+1];
            out[size_t(j)] = lo + out[size_t(j)]*(hi-lo);
        }
    } else if (type == 4) {
        // A PostScript calculator: the operand stack starts with the inputs.
        // The stack is capped at the specification's 100 entries; a program
        // that exceeds it fails cleanly with no output.
        if (in.size() > StackLimit) return {};
        std::vector<double> st = in;
        st.reserve(StackLimit);
        bool overflow = false;
        std::function<void(size_t, size_t, int)> run;
        auto pop = [&]() { double v = st.empty() ? 0 : st.back(); if (!st.empty()) st.pop_back(); return v; };
        auto push = [&](double v) { if (st.size() >= StackLimit) overflow = true; else st.push_back(v); };
        // PostScript integers are 32-bit; saturate reals before converting and
        // do integer arithmetic in 64 bits so INT_MIN / -1 cannot trap.
        auto integer = [](double v) { return qint64(toInt(v)); };
        run = [&](size_t from, size_t to, int depth) {
            if (depth > NestingLimit) return;
            for (size_t i = from; i < to && !overflow; ++i) {
                const QByteArray &t = program[i];
                if (t == "{") {
                    // find the matching brace
                    size_t j = i + 1; int lvl = 1;
                    while (j < to && lvl) { if (program[j] == "{") ++lvl; else if (program[j] == "}") --lvl; ++j; }
                    const size_t bodyEnd = j - 1;
                    // a second block for ifelse
                    size_t j2 = j, body2Start = 0, body2End = 0; bool two = false;
                    if (j2 < to && program[j2] == "{") {
                        size_t k = j2 + 1; int l2 = 1;
                        while (k < to && l2) { if (program[k] == "{") ++l2; else if (program[k] == "}") --l2; ++k; }
                        body2Start = j2 + 1; body2End = k - 1; two = true; j2 = k;
                    }
                    const QByteArray op = j2 < to ? program[j2] : QByteArray();
                    if (op == "if") { if (pop() != 0) run(i + 1, bodyEnd, depth + 1); i = j2; continue; }
                    if (op == "ifelse" && two) { if (pop() != 0) run(i + 1, bodyEnd, depth + 1); else run(body2Start, body2End, depth + 1); i = j2; continue; }
                    // a bare block (the outer program): run it
                    run(i + 1, bodyEnd, depth + 1); i = bodyEnd; continue;
                }
                if (t == "}") continue;
                bool ok = false; const double v = t.toDouble(&ok);
                if (ok) { push(v); continue; }
                if (t == "add") { double b = pop(), a = pop(); push(a + b); }
                else if (t == "sub") { double b = pop(), a = pop(); push(a - b); }
                else if (t == "mul") { double b = pop(), a = pop(); push(a * b); }
                else if (t == "div") { double b = pop(), a = pop(); push(b == 0 ? 0 : a / b); }
                else if (t == "idiv") { const qint64 b = integer(pop()), a = integer(pop()); push(b == 0 ? 0 : double(a / b)); }
                else if (t == "mod") { const qint64 b = integer(pop()), a = integer(pop()); push(b == 0 ? 0 : double(a % b)); }
                else if (t == "neg") push(-pop());
                else if (t == "abs") push(std::abs(pop()));
                else if (t == "sqrt") push(std::sqrt(std::max(0.0, pop())));
                else if (t == "sin") push(std::sin(pop() * M_PI / 180));
                else if (t == "cos") push(std::cos(pop() * M_PI / 180));
                else if (t == "atan") { double den = pop(), n0 = pop(); double a = std::atan2(n0, den) * 180 / M_PI; if (a < 0) a += 360; push(a); }
                else if (t == "exp") { double e = pop(), b = pop(); push(std::pow(b, e)); }
                else if (t == "ln") push(std::log(std::max(1e-300, pop())));
                else if (t == "log") push(std::log10(std::max(1e-300, pop())));
                else if (t == "cvi") push(double(integer(pop())));
                else if (t == "cvr") {}
                else if (t == "floor") push(std::floor(pop()));
                else if (t == "ceiling") push(std::ceil(pop()));
                else if (t == "round") push(std::round(pop()));
                else if (t == "truncate") push(std::trunc(pop()));
                else if (t == "dup") { double a = pop(); push(a); push(a); }
                else if (t == "pop") pop();
                else if (t == "exch") { double b = pop(), a = pop(); push(b); push(a); }
                else if (t == "copy") {
                    const qint64 n0 = integer(pop());
                    if (n0 > 0 && n0 <= qint64(st.size())) {
                        if (st.size() + size_t(n0) > StackLimit) overflow = true;
                        else for (qint64 k = 0; k < n0; ++k) st.push_back(st[st.size() - size_t(n0)]);
                    }
                }
                else if (t == "index") { const qint64 n0 = integer(pop()); push(n0 >= 0 && n0 < qint64(st.size()) ? st[st.size() - 1 - size_t(n0)] : 0); }
                else if (t == "roll") { qint64 j0 = integer(pop()); const qint64 n0 = integer(pop()); if (n0 > 0 && n0 <= qint64(st.size())) { j0 = ((j0 % n0) + n0) % n0; std::rotate(st.end() - n0, st.end() - j0, st.end()); } }
                else if (t == "eq") { double b = pop(), a = pop(); push(a == b); }
                else if (t == "ne") { double b = pop(), a = pop(); push(a != b); }
                else if (t == "gt") { double b = pop(), a = pop(); push(a > b); }
                else if (t == "ge") { double b = pop(), a = pop(); push(a >= b); }
                else if (t == "lt") { double b = pop(), a = pop(); push(a < b); }
                else if (t == "le") { double b = pop(), a = pop(); push(a <= b); }
                else if (t == "and") { const qint64 b = integer(pop()), a = integer(pop()); push(double(a & b)); }
                else if (t == "or") { const qint64 b = integer(pop()), a = integer(pop()); push(double(a | b)); }
                else if (t == "xor") { const qint64 b = integer(pop()), a = integer(pop()); push(double(a ^ b)); }
                else if (t == "not") { double a = pop(); push(a == 0 ? 1 : (a == 1 ? 0 : double(~integer(a)))); }
                else if (t == "bitshift") {
                    const qint64 s0 = integer(pop()), a = integer(pop());
                    // 32-bit semantics; shifts of 32 or more bits clear the value.
                    const quint32 bits = quint32(qint32(a));
                    push(s0 >= 32 || s0 <= -32 ? (s0 < 0 && a < 0 ? -1.0 : 0.0)
                         : s0 >= 0 ? double(qint32(bits << s0)) : double(qint32(a) >> -s0));
                }
                else if (t == "true") push(1);
                else if (t == "false") push(0);
            }
        };
        run(0, program.size(), 0);
        if (overflow) return {};
        const size_t nOut = range.size() / 2;
        if (nOut > 0 && st.size() >= nOut) out.assign(st.end() - long(nOut), st.end());
        else out = st;
    }
    for (size_t i = 0; i < out.size() && 2 * i + 1 < range.size(); ++i) out[i] = std::clamp(out[i], range[2 * i], range[2 * i + 1]);
    return out;
}

// ── colour spaces ────────────────────────────────────────────────────────

int renderingIntent(const OH &o, int fallback = INTENT_RELATIVE_COLORIMETRIC) {
    const QString value = name(o);
    if (value == "/Perceptual") return INTENT_PERCEPTUAL;
    if (value == "/RelativeColorimetric") return INTENT_RELATIVE_COLORIMETRIC;
    if (value == "/AbsoluteColorimetric") return INTENT_ABSOLUTE_COLORIMETRIC;
    if (value == "/Saturation") return INTENT_SATURATION;
    return fallback;
}

// Profiles belong to this import, never to a machine-wide print preference.
// Cache transforms by rendering intent and BPC; q/Q can select either again.
struct IccProfile {
    cmsHPROFILE source = nullptr, srgb = nullptr;
    int channels = 0;
    QByteArray bytes;
    QString id;
    std::array<cmsHTRANSFORM, 8> transforms{}, rowTransforms{};
    std::array<bool, 8> attempted{}, rowAttempted{};
    ~IccProfile() {
        for (auto t : transforms) if (t) cmsDeleteTransform(t);
        for (auto t : rowTransforms) if (t) cmsDeleteTransform(t);
        if (srgb) cmsCloseProfile(srgb);
        if (source) cmsCloseProfile(source);
    }
    QColor color(const std::vector<double> &values, int intent, bool bpc) {
        const int key = std::clamp(intent, 0, 3) + (bpc ? 4 : 0);
        if (!attempted[key]) {
            attempted[key] = true;
            const auto format = channels == 4 ? TYPE_CMYK_DBL : channels == 1 ? TYPE_GRAY_DBL : TYPE_RGB_DBL;
            transforms[key] = cmsCreateTransform(source, format, srgb, TYPE_RGB_DBL, intent,
                                                 cmsFLAGS_NOCACHE | (bpc ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0));
        }
        if (!transforms[key]) return {};
        std::array<double, 4> in{};
        for (int i = 0; i < channels; ++i) {
            const double v = size_t(i) < values.size() && std::isfinite(values[i]) ? values[i] : 0;
            in[i] = std::clamp(v, 0.0, 1.0) * (channels == 4 ? 100 : 1);
        }
        std::array<double, 3> out{};
        cmsDoTransform(transforms[key], in.data(), out.data(), 1);
        for (double &v : out) { if (!std::isfinite(v)) return {}; v = std::clamp(v, 0.0, 1.0); }
        return QColor::fromRgbF(out[0], out[1], out[2]);
    }
    // A whole row of pixels (`channels` values each, 0-1) through one
    // transform call: the same colours as color() a pixel at a time, at a
    // fraction of the cost. False when the transform is unavailable.
    // Rows use Little CMS's 16-bit pipeline, which it optimises into a
    // precalculated device link; the floating-point pipeline a pixel at a
    // time evaluates every tone curve per sample, which is slow for a
    // photograph-heavy file.
    bool colorRow(const double *values, int count, QRgb *out, int intent, bool bpc) {
        const int key = std::clamp(intent, 0, 3) + (bpc ? 4 : 0);
        if (!rowAttempted[key]) {
            rowAttempted[key] = true;
            const auto format = channels == 4 ? TYPE_CMYK_16 : channels == 1 ? TYPE_GRAY_16 : TYPE_RGB_16;
            rowTransforms[key] = cmsCreateTransform(source, format, srgb, TYPE_RGB_16, intent,
                                                    cmsFLAGS_HIGHRESPRECALC | (bpc ? cmsFLAGS_BLACKPOINTCOMPENSATION : 0));
        }
        if (!rowTransforms[key] || count <= 0) return false;
        std::vector<quint16> in(size_t(count) * channels), rgb(size_t(count) * 3);
        for (size_t i = 0; i < in.size(); ++i) in[i] = quint16(std::lround(std::clamp(std::isfinite(values[i]) ? values[i] : 0.0, 0.0, 1.0) * 65535));
        cmsDoTransform(rowTransforms[key], in.data(), rgb.data(), cmsUInt32Number(count));
        for (int p = 0; p < count; ++p) {
            const quint16 *c = rgb.data() + size_t(p) * 3;
            out[p] = QColor::fromRgba64(c[0], c[1], c[2], 65535).rgb();
        }
        return true;
    }
};



struct DecodedImage { QByteArray data; QString mime, source; bool ok = false; };
struct PdfColors {
    std::map<QPDFObjGen, OH> contentStreams;
    // Form XObjects the page draws more than once become shared symbols.
    std::map<QPDFObjGen, int> formUses;
    std::map<QPDFObjGen, QString> symbols;
    QHash<QString, DecodedImage> images;
    qsizetype imageCacheBytes = 0;
    quint64 warnings = 0;

    std::map<QPDFObjGen, std::shared_ptr<IccProfile>> profiles;
    std::shared_ptr<IccProfile> output;
    qsizetype decodedBytes = 0;
    int meshCells = 0;
    int softMasks = 0;
    int sourceInkDescriptors = 0;
    qsizetype sourceInkBytes = 0;
    int fontPrograms = 0;
    qsizetype fontBytes = 0;
    // Embedded font programs by stream object: forms, patterns, soft masks
    // and Type 3 glyphs each run their own interpreter, but a program is
    // decoded and charged once per page. Null records a program that failed.
    std::map<QPDFObjGen, std::shared_ptr<PdfFontProgram>> loadedFontPrograms;
    int textClipElements = 0;
    qsizetype maskBytes = 0;
    bool deviceMask = false;
    bool inkPreview = false;
    QMap<QString, QString> deviceNDefinitions;
    QSet<QString> inkCurves;
    ImportReport *report = nullptr;
    int page = 1;
    void warn(const QString &code, const QString &effect, OH object, const QString &message) {
        ++warnings;
        if (report) report->add(code, effect, page, object.isIndirect() ? QStringLiteral("PDF object %1 %2").arg(object.getObjectID()).arg(object.getGeneration()) : QStringLiteral("Page content"), message);
    }

    std::shared_ptr<IccProfile> profile(OH stream, int channels = 0) {
        if (!stream.isStream()) return {};
        const auto key = stream.getObjGen();
        auto it = profiles.find(key);
        if (it == profiles.end()) {
            if (profiles.size() >= 64 || decodedBytes >= 64 * 1024 * 1024) return {};
            it = profiles.emplace(key, nullptr).first;
            try {
                BoundedBytes data(std::min<qsizetype>(16 * 1024 * 1024, 64 * 1024 * 1024 - decodedBytes));
                if (!pipeDecoded(stream, &data, qpdf_dl_generalized)) return {};
                decodedBytes += data.bytes.size();
                if (data.bytes.size() < 128) return {};
                auto p = std::make_shared<IccProfile>();
                p->bytes=data.bytes;p->id=PdfBlend::profileId(p->bytes);
                p->source = cmsOpenProfileFromMem(data.bytes.constData(), cmsUInt32Number(data.bytes.size()));
                if (!p->source) return {};
                const auto kind = cmsGetColorSpace(p->source);
                const auto device = cmsGetDeviceClass(p->source);
                if (device != cmsSigInputClass && device != cmsSigDisplayClass && device != cmsSigOutputClass && device != cmsSigColorSpaceClass) return {};
                p->channels = kind == cmsSigCmykData ? 4 : kind == cmsSigRgbData ? 3 : kind == cmsSigGrayData ? 1 : 0;
                if (!p->channels) return {};
                p->srgb = cmsCreate_sRGBProfile();
                if (!p->srgb) return {};
                it->second = std::move(p);
            } catch (const std::exception &) { return {}; }
        }
        return it->second && (!channels || it->second->channels == channels) ? it->second : nullptr;
    }
    void outputIntent(OH intents) {
        if (!intents.isArray()) return;
        for (int i = 0; i < intents.getArrayNItems() && i < 64; ++i) {
            auto item = intents.getArrayItem(i);
            if (item.isDictionary()) if (auto p = profile(item.getKey("/DestOutputProfile"))) { output = std::move(p); return; }
        }
    }
};

struct ColorSpace {
    enum Kind { Gray, RGB, CMYK, Lab, Indexed, Separation, Pattern, Unknown } kind = Gray;
    int n = 1;
    bool device = false;
    QString spotName;
    QStringList colorants;
    QList<std::shared_ptr<ColorSpace>> colorantSpaces;
    QString deviceN;
    bool noPaint=false;
    QString calibrated;
    std::shared_ptr<ColorSpace> base;          // Indexed / Separation alternate / Pattern underlying
    QByteArray lookup; int hival = 0;          // Indexed
    std::shared_ptr<PdfFunction> tint;          // Separation / DeviceN
    std::vector<double> labRange;
    std::vector<double> range;
    std::shared_ptr<IccProfile> icc;
    std::shared_ptr<ColorSpace> alternate;

    bool usesProfile() const { return !calibrated.isEmpty() || icc || (base && base->usesProfile()) || (alternate && alternate->usesProfile()); }
    QColor color(const std::vector<double> &input, int intent = INTENT_RELATIVE_COLORIMETRIC, bool bpc = true) const {
        if(noPaint)return Qt::transparent;
        std::vector<double> clipped;
        if (!range.empty()) {
            clipped = input;
            for (size_t i = 0; i < clipped.size() && 2*i+1 < range.size(); ++i)
                clipped[i] = std::clamp(clipped[i], range[2*i], range[2*i+1]);
        }
        const auto &v = range.empty() ? input : clipped;
        if (!calibrated.isEmpty()) {
            thread_local PdfBlend::Colors converter;
            PdfBlend::Components samples{};for(size_t i=0;i<v.size()&&i<4;++i)samples[i]=v[i];
            const auto c=converter.convert(samples,calibrated,"rgb",intent,bpc);
            return QColor::fromRgbF(c[0],c[1],c[2]);
        }
        if (icc) {
            const QColor result = kind == Gray && icc->channels == 4
                ? icc->color({0, 0, 0, 1 - (v.empty() ? 0 : v[0])}, intent, bpc)
                : icc->color(v, intent, bpc);
            if (result.isValid()) return result;
        }
        if (alternate) return alternate->color(v, intent, bpc);
        auto at = [&](size_t i, double d = 0) { return i < v.size() ? v[i] : d; };
        switch (kind) {
        case Gray: return QColor::fromRgbF(std::clamp(at(0), 0.0, 1.0), std::clamp(at(0), 0.0, 1.0), std::clamp(at(0), 0.0, 1.0));
        case RGB: return QColor::fromRgbF(std::clamp(at(0), 0.0, 1.0), std::clamp(at(1), 0.0, 1.0), std::clamp(at(2), 0.0, 1.0));
        case CMYK: return cmykColor(at(0), at(1), at(2), at(3, 0));
        case Lab: return labColor(at(0), at(1), at(2));
        case Indexed: {
            if (!base) return Qt::black;
            const int idx = std::clamp(toInt(std::round(at(0))), 0, std::max(0, hival));
            std::vector<double> comps;
            for (int i = 0; i < base->n; ++i) {
                const int p = idx * base->n + i;
                double c = p < lookup.size() ? uchar(lookup[p]) / 255.0 : 0;
                if (base->kind == Lab) { c = i == 0 ? c * 100 : (c * 255 - 128); }
                comps.push_back(c);
            }
            return base->color(comps, intent, bpc);
        }
        case Separation: {
            if (tint && base) { auto r = tint->eval(v); if (!r.empty()) return base->color(r, intent, bpc); }
            const double t = 1 - std::clamp(at(0), 0.0, 1.0);
            return QColor::fromRgbF(t, t, t);
        }
        default: return Qt::black;
        }
    }
    std::vector<double> initial() const {
        switch (kind) { case RGB: return {0, 0, 0}; case CMYK: return {0, 0, 0, 1}; case Lab: return {0, 0, 0}; case Separation: { std::vector<double> v(size_t(std::max(1, n)), 1.0); return v; } default: return {0}; }
    }
};

std::shared_ptr<ColorSpace> loadColorSpace(OH cs, OH resources, PdfColors &colors, int depth = 0, bool defaults = true);

// Retain source components alongside the RGB preview. Indexed and spot paints
// resolve to their alternate process space before entering a transparency group.
std::pair<QString,PdfBlend::Components> sourceColor(const std::shared_ptr<ColorSpace> &cs,const std::vector<double> &input,int depth=0) {
    if(!cs || depth>8)return {"rgb",{0,0,0,0}};
    std::vector<double> v=input;
    for(size_t i=0;i<v.size()&&2*i+1<cs->range.size();++i)v[i]=std::clamp(v[i],cs->range[2*i],cs->range[2*i+1]);
    if(cs->kind==ColorSpace::Indexed && cs->base) {
        const int index=std::clamp(toInt(std::round(v.empty()?0:v[0])),0,cs->hival);v.clear();
        for(int i=0;i<cs->base->n;++i){const int p=index*cs->base->n+i;v.push_back(p<cs->lookup.size()?uchar(cs->lookup[p])/255.:0);}
        return sourceColor(cs->base,v,depth+1);
    }
    if(cs->kind==ColorSpace::Separation && cs->base && cs->tint)return sourceColor(cs->base,cs->tint->eval(v),depth+1);
    PdfBlend::Components out{};for(size_t i=0;i<std::min(size_t(4),v.size());++i)out[i]=std::isfinite(v[i])?std::clamp(v[i],0.,1.):0;
    if(!cs->calibrated.isEmpty())return {cs->calibrated,out};
    if(cs->icc) {
        if(cs->kind==ColorSpace::Gray&&cs->icc->channels==4)out={0,0,0,1-out[0]};
        return {cs->icc->id,out};
    }
    if(cs->alternate)return sourceColor(cs->alternate,v,depth+1);
    if(cs->kind==ColorSpace::CMYK)return {"cmyk",out};
    if(cs->kind==ColorSpace::Gray)return {"gray",out};
    if(cs->kind==ColorSpace::RGB)return {"rgb",out};
    const QColor c=cs->color(input);return {"rgb",{c.redF(),c.greenF(),c.blueF(),0}};
}
std::shared_ptr<ColorSpace> deviceNSpace(std::shared_ptr<ColorSpace> cs) {
    for(int depth=0;cs&&cs->kind==ColorSpace::Indexed&&depth<8;++depth)cs=cs->base;
    return cs&&!cs->deviceN.isEmpty()?cs:nullptr;
}
std::vector<double> deviceNValues(std::shared_ptr<ColorSpace> cs,std::vector<double> values) {
    for(int depth=0;cs&&cs->kind==ColorSpace::Indexed&&cs->base&&depth<8;++depth) {
        const int index=std::clamp(toInt(std::round(values.empty()?0:values[0])),0,cs->hival);values.clear();
        for(int i=0;i<cs->base->n;++i){const int p=index*cs->base->n+i;values.push_back(p<cs->lookup.size()?uchar(cs->lookup[p])/255.:0);}
        cs=cs->base;
    }
    return values;
}
QString retainDeviceN(const std::shared_ptr<ColorSpace> &cs,const QList<std::vector<double>> &values,const QString &source) {
    const auto ink=deviceNSpace(cs);if(!ink)return source;
    QList<QList<double>> samples;
    for(const auto &value:values){const auto v=deviceNValues(cs,value);QList<double> row;for(int i=0;i<ink->colorants.size();++i)row.append(i<int(v.size())?v[size_t(i)]:0);samples.append(row);}
    return PdfDeviceN::attach(source,ink->deviceN,ink->colorants,samples);
}
QString blendSpace(OH object,OH resources,PdfColors &colors) {
    if(object.isNull())return {};
    auto cs=loadColorSpace(object,resources,colors);
    if(cs->icc && !cmsIsIntentSupported(cs->icc->source,INTENT_RELATIVE_COLORIMETRIC,LCMS_USED_AS_OUTPUT))
        colors.warn("pdf.group-profile-direction","changed",object,"The blending profile has no reverse conversion. Its own source components are retained; mixed-space colours and later RGB edits use a device fallback when reverse conversion is needed.");
    if(cs->kind!=ColorSpace::RGB && cs->kind!=ColorSpace::Gray && cs->kind!=ColorSpace::CMYK)
        colors.warn("pdf.group-colour","changed",object,"This blending colour space is approximated in RGB; device Gray/RGB/CMYK and compatible ICC profiles are supported.");
    return sourceColor(cs,cs->initial()).first;
}

// ── fonts ────────────────────────────────────────────────────────────────

const QHash<QString, QChar> &glyphList() {
    static const QHash<QString, QChar> table = [] {
        QHash<QString, QChar> t;
        struct E { const char *n; ushort u; };
        static const E entries[] = {
            {"space", 32}, {"exclam", 33}, {"quotedbl", 34}, {"numbersign", 35}, {"dollar", 36}, {"percent", 37}, {"ampersand", 38}, {"quotesingle", 39}, {"quoteright", 0x2019},
            {"parenleft", 40}, {"parenright", 41}, {"asterisk", 42}, {"plus", 43}, {"comma", 44}, {"hyphen", 45}, {"minus", 0x2212}, {"period", 46}, {"slash", 47},
            {"zero", 48}, {"one", 49}, {"two", 50}, {"three", 51}, {"four", 52}, {"five", 53}, {"six", 54}, {"seven", 55}, {"eight", 56}, {"nine", 57},
            {"colon", 58}, {"semicolon", 59}, {"less", 60}, {"equal", 61}, {"greater", 62}, {"question", 63}, {"at", 64},
            {"bracketleft", 91}, {"backslash", 92}, {"bracketright", 93}, {"asciicircum", 94}, {"underscore", 95}, {"grave", 96}, {"quoteleft", 0x2018},
            {"braceleft", 123}, {"bar", 124}, {"braceright", 125}, {"asciitilde", 126},
            {"exclamdown", 0xA1}, {"cent", 0xA2}, {"sterling", 0xA3}, {"currency", 0xA4}, {"yen", 0xA5}, {"brokenbar", 0xA6}, {"section", 0xA7}, {"dieresis", 0xA8}, {"copyright", 0xA9},
            {"ordfeminine", 0xAA}, {"guillemotleft", 0xAB}, {"logicalnot", 0xAC}, {"registered", 0xAE}, {"macron", 0xAF}, {"degree", 0xB0}, {"plusminus", 0xB1}, {"twosuperior", 0xB2},
            {"threesuperior", 0xB3}, {"acute", 0xB4}, {"mu", 0xB5}, {"paragraph", 0xB6}, {"periodcentered", 0xB7}, {"cedilla", 0xB8}, {"onesuperior", 0xB9}, {"ordmasculine", 0xBA},
            {"guillemotright", 0xBB}, {"onequarter", 0xBC}, {"onehalf", 0xBD}, {"threequarters", 0xBE}, {"questiondown", 0xBF},
            {"Agrave", 0xC0}, {"Aacute", 0xC1}, {"Acircumflex", 0xC2}, {"Atilde", 0xC3}, {"Adieresis", 0xC4}, {"Aring", 0xC5}, {"AE", 0xC6}, {"Ccedilla", 0xC7}, {"Egrave", 0xC8}, {"Eacute", 0xC9},
            {"Ecircumflex", 0xCA}, {"Edieresis", 0xCB}, {"Igrave", 0xCC}, {"Iacute", 0xCD}, {"Icircumflex", 0xCE}, {"Idieresis", 0xCF}, {"Eth", 0xD0}, {"Ntilde", 0xD1}, {"Ograve", 0xD2}, {"Oacute", 0xD3},
            {"Ocircumflex", 0xD4}, {"Otilde", 0xD5}, {"Odieresis", 0xD6}, {"multiply", 0xD7}, {"Oslash", 0xD8}, {"Ugrave", 0xD9}, {"Uacute", 0xDA}, {"Ucircumflex", 0xDB}, {"Udieresis", 0xDC}, {"Yacute", 0xDD},
            {"Thorn", 0xDE}, {"germandbls", 0xDF}, {"agrave", 0xE0}, {"aacute", 0xE1}, {"acircumflex", 0xE2}, {"atilde", 0xE3}, {"adieresis", 0xE4}, {"aring", 0xE5}, {"ae", 0xE6}, {"ccedilla", 0xE7},
            {"egrave", 0xE8}, {"eacute", 0xE9}, {"ecircumflex", 0xEA}, {"edieresis", 0xEB}, {"igrave", 0xEC}, {"iacute", 0xED}, {"icircumflex", 0xEE}, {"idieresis", 0xEF}, {"eth", 0xF0}, {"ntilde", 0xF1},
            {"ograve", 0xF2}, {"oacute", 0xF3}, {"ocircumflex", 0xF4}, {"otilde", 0xF5}, {"odieresis", 0xF6}, {"divide", 0xF7}, {"oslash", 0xF8}, {"ugrave", 0xF9}, {"uacute", 0xFA}, {"ucircumflex", 0xFB},
            {"udieresis", 0xFC}, {"yacute", 0xFD}, {"thorn", 0xFE}, {"ydieresis", 0xFF},
            {"quotedblleft", 0x201C}, {"quotedblright", 0x201D}, {"quotedblbase", 0x201E}, {"quotesinglbase", 0x201A}, {"endash", 0x2013}, {"emdash", 0x2014}, {"bullet", 0x2022}, {"ellipsis", 0x2026},
            {"dagger", 0x2020}, {"daggerdbl", 0x2021}, {"perthousand", 0x2030}, {"guilsinglleft", 0x2039}, {"guilsinglright", 0x203A}, {"fi", 0xFB01}, {"fl", 0xFB02}, {"ff", 0xFB00}, {"ffi", 0xFB03}, {"ffl", 0xFB04},
            {"Euro", 0x20AC}, {"trademark", 0x2122}, {"OE", 0x152}, {"oe", 0x153}, {"Scaron", 0x160}, {"scaron", 0x161}, {"Ydieresis", 0x178}, {"Zcaron", 0x17D}, {"zcaron", 0x17E}, {"florin", 0x192},
            {"circumflex", 0x2C6}, {"tilde", 0x2DC}, {"caron", 0x2C7}, {"breve", 0x2D8}, {"dotaccent", 0x2D9}, {"ring", 0x2DA}, {"ogonek", 0x2DB}, {"hungarumlaut", 0x2DD}, {"fraction", 0x2044},
            {"dotlessi", 0x131}, {"Lslash", 0x141}, {"lslash", 0x142}, {"apple", 0xF8FF}, {"nbspace", 0xA0}, {"sfthyphen", 0xAD}, {"middot", 0xB7}, {"Delta", 0x394}, {"Omega", 0x3A9}, {"pi", 0x3C0},
            {"lozenge", 0x25CA}, {"radical", 0x221A}, {"infinity", 0x221E}, {"notequal", 0x2260}, {"lessequal", 0x2264}, {"greaterequal", 0x2265}, {"partialdiff", 0x2202}, {"summation", 0x2211},
            {"product", 0x220F}, {"integral", 0x222B}, {"approxequal", 0x2248}, {"checkmark", 0x2713}, {"arrowright", 0x2192}, {"arrowleft", 0x2190}, {"arrowup", 0x2191}, {"arrowdown", 0x2193},
        };
        for (const E &e : entries) t.insert(QString::fromLatin1(e.n), QChar(e.u));
        for (int c = 'A'; c <= 'Z'; ++c) t.insert(QString(QChar(c)), QChar(c));
        for (int c = 'a'; c <= 'z'; ++c) t.insert(QString(QChar(c)), QChar(c));
        return t;
    }();
    return table;
}
QString glyphToUnicode(const QString &g) {
    if (g.isEmpty()) return {};
    if (auto it = glyphList().constFind(g); it != glyphList().constEnd()) return QString(*it);
    static const QRegularExpression uni(QStringLiteral("^uni([0-9A-Fa-f]{4})"));
    static const QRegularExpression u(QStringLiteral("^u([0-9A-Fa-f]{4,6})$"));
    static const QRegularExpression gnum(QStringLiteral("^(?:g|cid|c|G)(\\d+)$"));
    if (auto m = uni.match(g); m.hasMatch()) return QString(QChar(m.captured(1).toUInt(nullptr, 16)));
    if (auto m = u.match(g); m.hasMatch()) return QString::fromUcs4(reinterpret_cast<const char32_t *>(std::vector<char32_t>{char32_t(m.captured(1).toUInt(nullptr, 16))}.data()), 1);
    if (gnum.match(g).hasMatch()) return {};
    // "a.sc", "one.oldstyle": the base glyph
    const int dot = g.indexOf(QLatin1Char('.'));
    if (dot > 0) return glyphToUnicode(g.left(dot));
    return g.size() == 1 ? g : QString();
}
const char *const kMacRomanHigh[128] = {
    "Adieresis", "Aring", "Ccedilla", "Eacute", "Ntilde", "Odieresis", "Udieresis", "aacute", "agrave", "acircumflex", "adieresis", "atilde", "aring", "ccedilla", "eacute", "egrave",
    "ecircumflex", "edieresis", "iacute", "igrave", "icircumflex", "idieresis", "ntilde", "oacute", "ograve", "ocircumflex", "odieresis", "otilde", "uacute", "ugrave", "ucircumflex", "udieresis",
    "dagger", "degree", "cent", "sterling", "section", "bullet", "paragraph", "germandbls", "registered", "copyright", "trademark", "acute", "dieresis", "notequal", "AE", "Oslash",
    "infinity", "plusminus", "lessequal", "greaterequal", "yen", "mu", "partialdiff", "summation", "product", "pi", "integral", "ordfeminine", "ordmasculine", "Omega", "ae", "oslash",
    "questiondown", "exclamdown", "logicalnot", "radical", "florin", "approxequal", "Delta", "guillemotleft", "guillemotright", "ellipsis", "space", "Agrave", "Atilde", "Otilde", "OE", "oe",
    "endash", "emdash", "quotedblleft", "quotedblright", "quoteleft", "quoteright", "divide", "lozenge", "ydieresis", "Ydieresis", "fraction", "currency", "guilsinglleft", "guilsinglright", "fi", "fl",
    "daggerdbl", "periodcentered", "quotesinglbase", "quotedblbase", "perthousand", "Acircumflex", "Ecircumflex", "Aacute", "Edieresis", "Egrave", "Iacute", "Icircumflex", "Idieresis", "Igrave", "Oacute", "Ocircumflex",
    "apple", "Ograve", "Uacute", "Ucircumflex", "Ugrave", "dotlessi", "circumflex", "tilde", "macron", "breve", "dotaccent", "ring", "cedilla", "hungarumlaut", "ogonek", "caron"};
QString standardEncodingChar(int code) {
    // StandardEncoding differs from ASCII in a few places and has its own upper half.
    if (code == 39) return QString(QChar(0x2019));
    if (code == 96) return QString(QChar(0x2018));
    if (code >= 32 && code < 127) return QString(QChar(code));
    static const std::map<int, ushort> high = {{161, 0xA1}, {162, 0xA2}, {163, 0xA3}, {164, 0x2044}, {165, 0xA5}, {166, 0x192}, {167, 0xA7}, {168, 0xA4}, {169, 0x27}, {170, 0x201C}, {171, 0xAB},
        {172, 0x2039}, {173, 0x203A}, {174, 0xFB01}, {175, 0xFB02}, {177, 0x2013}, {178, 0x2020}, {179, 0x2021}, {180, 0xB7}, {182, 0xB6}, {183, 0x2022}, {184, 0x201A}, {185, 0x201E}, {186, 0x201D},
        {187, 0xBB}, {188, 0x2026}, {189, 0x2030}, {191, 0xBF}, {193, 0x60}, {194, 0xB4}, {195, 0x2C6}, {196, 0x2DC}, {197, 0xAF}, {198, 0x2D8}, {199, 0x2D9}, {200, 0xA8}, {202, 0x2DA}, {203, 0xB8},
        {205, 0x2DD}, {206, 0x2DB}, {207, 0x2C7}, {208, 0x2014}, {225, 0xC6}, {227, 0xAA}, {232, 0x141}, {233, 0xD8}, {234, 0x152}, {235, 0xBA}, {241, 0xE6}, {245, 0x131}, {248, 0x142}, {249, 0xF8},
        {250, 0x153}, {251, 0xDF}};
    if (auto it = high.find(code); it != high.end()) return QString(QChar(it->second));
    return {};
}
QString winAnsiChar(int code) {
    static const ushort high[32] = {0x20AC, 0x2022, 0x201A, 0x192, 0x201E, 0x2026, 0x2020, 0x2021, 0x2C6, 0x2030, 0x160, 0x2039, 0x152, 0x2022, 0x17D, 0x2022,
                                    0x2022, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x2DC, 0x2122, 0x161, 0x203A, 0x153, 0x2022, 0x17E, 0x178};
    if (code >= 0x80 && code <= 0x9F) return QString(QChar(high[code - 0x80]));
    if (code == 0xA0) return QStringLiteral(" ");
    if (code == 0xAD) return QStringLiteral("-");
    return code >= 32 ? QString(QChar(code)) : QString();
}

struct CMap {
    struct Range {quint32 first=0,last=0;int bytes=2;};
    QList<Range> spaces;
    std::map<quint32,int> cids;
    bool identity=false,vertical=false,incomplete=false;
    int cid(quint32 code)const {auto it=cids.find(code);return it!=cids.end()?it->second:identity&&code<=65535?int(code):0;}
    quint32 next(const QByteArray &bytes,int &offset)const {
        quint32 value=0;
        for(int count=1;count<=4&&offset+count<=bytes.size();++count){value=(value<<8)|uchar(bytes[offset+count-1]);for(const auto &r:spaces)if(r.bytes==count&&value>=r.first&&value<=r.last){offset+=count;return value;}}
        ++offset;return 0xffffffffu;
    }
};
CMap readCMap(OH object,int depth=0,int *remaining=nullptr) {
    int budget=262144;
    if(!remaining)remaining=&budget;
    CMap result;
    if(depth>8 || *remaining<=0){result.incomplete=true;return result;}
    const QString key=name(object).mid(1);
    if(key=="Identity-H"||key=="Identity-V"){result.spaces.append({0,65535,2});result.identity=true;result.vertical=key.endsWith('V');return result;}
    QByteArray data;
    if(object.isStream()) {
        try{BoundedBytes out(4*1024*1024);if(!pipeDecoded(object,&out,qpdf_dl_generalized))return result;data=out.bytes;}catch(const std::exception&){return result;}
        OH parent=object.getDict().getKey("/UseCMap");if(!parent.isNull())result=readCMap(parent,depth+1,remaining);
    } else if(object.isName()&&key.size()<=128&&QRegularExpression("^[A-Za-z0-9_.-]+$").match(key).hasMatch()) {
        QFile file("/usr/share/poppler/cMap/"+key);if(!file.open(QIODevice::ReadOnly)||file.size()>4*1024*1024)return result;data=file.readAll();
    } else return result;
    if (data.size()>qsizetype(*remaining)*32){result.incomplete=true;return result;}
    const auto tokens=tokenizePs(data);
    *remaining-=int(std::min<size_t>(tokens.size(),*remaining));
    for(size_t i=1;i<tokens.size();++i)if(tokens[i]=="usecmap"&&tokens[i-1].startsWith('/'))result=readCMap(OH::newName(tokens[i-1].toStdString()),depth+1,remaining);
    const auto hex=[](const QByteArray &t,quint32 &value,int &bytes){if(t.size()<4||t.size()>10||t.front()!='<'||t.back()!='>'||t.size()%2)return false;bool ok=false;value=t.mid(1,t.size()-2).toUInt(&ok,16);bytes=(t.size()-2)/2;return ok;};
    for(size_t i=0;i<tokens.size();++i) {
        if(tokens[i]=="/WMode"&&i+1<tokens.size())result.vertical=tokens[i+1]=="1";
        const bool ranges=tokens[i]=="begincidrange",chars=tokens[i]=="begincidchar",spaces=tokens[i]=="begincodespacerange";
        if(!ranges&&!chars&&!spaces)continue;
        const size_t step=ranges?3:2;
        for(size_t j=i+1;j+step-1<tokens.size();j+=step){
            quint32 first=0,last=0;int bytes=0,lastBytes=0;if(!hex(tokens[j],first,bytes))break;
            if(spaces||ranges){if(!hex(tokens[j+1],last,lastBytes)||last<first||lastBytes!=bytes)break;}else last=first;
            if(spaces){if(result.spaces.size()<64)result.spaces.append({first,last,bytes});continue;}
            bool ok=false;const int cid=tokens[j+(ranges?2:1)].toInt(&ok);if(!ok||cid<0||cid>65535||quint64(last)-first>65535||quint64(cid)+last-first>65535)break;
            for(quint64 code=first;code<=last;++code) {
                if (--*remaining<0 || result.cids.size()>=131072) {result.incomplete=true;return result;}
                result.cids[quint32(code)]=cid+int(code-first);
            }
        }
    }
    if(object.isStream() && object.getDict().getKey("/WMode").isInteger())result.vertical=num(object.getDict().getKey("/WMode"))==1;
    return result;
}
std::map<int,QString> collectionUnicode(OH cidFont) {
    const auto info=cidFont.getKey("/CIDSystemInfo");if(!info.isDictionary())return {};
    auto registry=info.getKey("/Registry"),ordering=info.getKey("/Ordering");if(!registry.isString()||!ordering.isString()||registry.getStringValue()!="Adobe")return {};
    const QString name=QString::fromStdString(ordering.getStringValue());
    if(name!="Japan1"&&name!="GB1"&&name!="CNS1"&&name!="Korea1")return {};
    QFile file("/usr/share/poppler/cidToUnicode/Adobe-"+name);if(!file.open(QIODevice::ReadOnly)||file.size()>4*1024*1024)return {};
    std::map<int,QString> result;int cid=0;
    while(!file.atEnd()&&cid<65536){const auto line=file.readLine(128).trimmed();bool ok=false;const uint value=line.toUInt(&ok,16);if(ok&&value>=32&&value<=0x10ffff&&!(value>=0xd800&&value<=0xdfff)){const char32_t scalar=value;result[cid]=QString::fromUcs4(&scalar,1);}++cid;}
    return result;
}

struct Font {
    bool type0 = false, type3 = false, identity = true;
    CMap encoding;
    std::shared_ptr<PdfFontProgram> program;
    OH fontObject, embeddedFont;
    bool programTried = false, builtinEncoding = true;
    std::optional<bool> missingSimpleFace;
    std::map<int, QString> encodingUnicode;
    QRawFont substitute;
    QByteArray cidToGid;
    std::map<int,QString> collection;
    int cid(int code)const{return type0?encoding.cid(quint32(code)):code;}
    int glyph(int code)const {const int c=cid(code);if(!cidToGid.isEmpty())return c>=0&&2*c+1<cidToGid.size()?(uchar(cidToGid[2*c])<<8)|uchar(cidToGid[2*c+1]):0;return program?program->glyphForCid(c):0;}
    SvgBuilder::Font face;
    std::map<int, double> widths;      // code (or CID) → width in text space units (÷1000 done)
    double defaultWidth = 0.5;
    struct Vertical { double advance=-1, x=0, y=.88; };
    std::map<int,Vertical> verticalWidths;
    double defaultVerticalAdvance=-1, defaultVerticalY=.88;
    Vertical vertical(int cid)const {auto it=verticalWidths.find(cid);return it==verticalWidths.end()?Vertical{defaultVerticalAdvance,width(cid)/2,defaultVerticalY}:it->second;}
    std::map<int, QString> unicode;    // code → text
    std::map<int, QString> glyphNames; // simple fonts: code → glyph name (type 3 char procs)
    QTransform fontMatrix;             // type 3
    OH charProcs, t3Resources;
    int baseEncoding = 0;              // 0 standard/builtin, 1 WinAnsi, 2 MacRoman
    bool symbolic = false;
    QString location;
    QString encodedText(int code) const {
        if (auto it = encodingUnicode.find(code); it != encodingUnicode.end()) return it->second;
        if (baseEncoding == 1) return winAnsiChar(code);
        if (baseEncoding == 2) return code >= 128 ? glyphToUnicode(QString::fromLatin1(kMacRomanHigh[code - 128])) : (code >= 32 ? QString(QChar(code)) : QString());
        return standardEncodingChar(code);
    }
    QString glyphFor(int code) const {
        if (auto it = unicode.find(code); it != unicode.end()) return it->second;
        if (type0) {
            if(auto it=collection.find(cid(code));it!=collection.end())return it->second;
            if(program){const int gid=glyph(code);QString text=program->unicode(gid);if(text.isEmpty())text=glyphToUnicode(program->glyphName(gid));return text;}
            return {};
        }
        if (baseEncoding == 1) return winAnsiChar(code);
        if (baseEncoding == 2) return code >= 128 ? glyphToUnicode(QString::fromLatin1(kMacRomanHigh[code - 128])) : (code >= 32 ? QString(QChar(code)) : QString());
        return standardEncodingChar(code);
    }
    double width(int code) const {
        if (auto it = widths.find(code); it != widths.end()) return it->second;
        return defaultWidth;
    }
};

// A ToUnicode CMap: bfchar and bfrange entries.
void parseToUnicode(const QByteArray &cmap, std::map<int, QString> &out) {
    auto tokens = tokenizePs(cmap);
    int remaining = 131072;
    auto add = [&](quint32 code, const QString &value) {
        if (--remaining < 0) throw std::runtime_error("ToUnicode map exceeds its entry-work limit");
        out[int(code)] = value;
    };
    auto hexOf = [](const QByteArray &t) -> std::optional<QByteArray> {
        if (t.size() < 2 || t.size() > 258 || t[0] != '<' || t[t.size() - 1] != '>') return std::nullopt;
        auto hex=t.mid(1,t.size()-2);
        if(std::any_of(hex.cbegin(),hex.cend(),[](char c){return !((c>='0' && c<='9') || (c>='a' && c<='f') || (c>='A' && c<='F'));}))return std::nullopt;
        if(hex.size()%2)hex+='0';
        return QByteArray::fromHex(hex);
    };
    auto codeOf = [](const QByteArray &b) { quint32 c = 0; for (char ch : b) c = (c << 8) | uchar(ch); return c; };
    auto textOf = [](const QByteArray &b) {
        QString s;
        for (int i = 0; i + 1 < b.size(); i += 2) {
            const ushort u = ushort((uchar(b[i]) << 8) | uchar(b[i + 1]));
            s += QChar(u);
        }
        if (b.size() == 1) s = QString(QChar(uchar(b[0])));
        return s;
    };
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (tokens[i] == "beginbfchar") {
            for (size_t j = i + 1; j + 1 < tokens.size() && tokens[j] != "endbfchar"; j += 2) {
                auto src = hexOf(tokens[j]), dst = hexOf(tokens[j + 1]);
                if (src && dst && !src->isEmpty() && src->size()<=4) add(codeOf(*src),textOf(*dst));
            }
        } else if (tokens[i] == "beginbfrange") {
            size_t j = i + 1;
            while (j + 2 < tokens.size() && tokens[j] != "endbfrange") {
                auto lo = hexOf(tokens[j]), hi = hexOf(tokens[j + 1]);
                if (!lo || !hi || lo->isEmpty() || lo->size()>4 || hi->size()!=lo->size()) { ++j; continue; }
                const quint64 a = codeOf(*lo), b = codeOf(*hi);
                if (tokens[j + 2] == "[") {
                    size_t k = j + 3; quint64 c = a;
                    while (k < tokens.size() && tokens[k] != "]") { if (auto d = hexOf(tokens[k])) { if (c <= b && c - a < 65536) add(quint32(c),textOf(*d)); } ++c; ++k; }
                    j = k + 1;
                } else {
                    auto dst = hexOf(tokens[j + 2]);
                    if (dst && b >= a && b - a < 65536) {
                        QByteArray d = *dst;
                        for (quint64 c = a; c <= b; ++c) {
                            add(quint32(c),textOf(d));
                            // increment the last byte(s)
                            for (int p = d.size() - 1; p >= 0; --p) { if (uchar(d[p]) != 0xFF) { d[p] = char(uchar(d[p]) + 1); break; } d[p] = 0; }
                        }
                    }
                    j += 3;
                }
            }
        }
    }
}

SvgBuilder::Font faceFromName(const QString &baseFont, int flags, double stemV, double weightHint) {
    SvgBuilder::Font f;
    QString n = baseFont;
    if (n.size() > 7 && n[6] == QLatin1Char('+')) n = n.mid(7);   // subset tag ABCDEF+
    const QString lower = n.toLower();
    f.italic = lower.contains(QLatin1String("italic")) || lower.contains(QLatin1String("oblique")) || (flags & (1 << 6));
    if (lower.contains(QLatin1String("black")) || lower.contains(QLatin1String("heavy"))) f.weight = 900;
    else if (lower.contains(QLatin1String("extrabold")) || lower.contains(QLatin1String("ultrabold"))) f.weight = 800;
    else if (lower.contains(QLatin1String("semibold")) || lower.contains(QLatin1String("demibold"))) f.weight = 600;
    else if (lower.contains(QLatin1String("bold"))) f.weight = 700;
    else if (lower.contains(QLatin1String("medium"))) f.weight = 500;
    else if (lower.contains(QLatin1String("light"))) f.weight = 300;
    else if (lower.contains(QLatin1String("thin"))) f.weight = 100;
    else if (weightHint >= 100) f.weight = int(weightHint);
    else if ((flags & (1 << 18)) || stemV >= 120) f.weight = 700;
    // The family: up to the first '-' or ',' and without style words.
    QString family = n;
    const int cut = std::min(family.indexOf(QLatin1Char('-')) < 0 ? family.size() : family.indexOf(QLatin1Char('-')), family.indexOf(QLatin1Char(',')) < 0 ? family.size() : family.indexOf(QLatin1Char(',')));
    family = family.left(cut);
    for (const char *w : {"Bold", "Italic", "Oblique", "Regular", "Roman", "Light", "Medium", "Black", "Heavy", "Semibold", "SemiBold", "Demibold", "Thin", "MT", "PS", "PSMT"})
        if (family.endsWith(QLatin1String(w)) && family.size() > int(strlen(w))) family.chop(int(strlen(w)));
    // CamelCase names from embedded fonts: "TimesNewRoman" → "Times New Roman".
    QString spaced;
    for (int i = 0; i < family.size(); ++i) {
        if (i > 0 && family[i].isUpper() && family[i - 1].isLower()) spaced += QLatin1Char(' ');
        spaced += family[i];
    }
    static const QHash<QString, QString> aliases = {{QStringLiteral("Helvetica"), QStringLiteral("Helvetica")}, {QStringLiteral("Arial"), QStringLiteral("Arial")},
        {QStringLiteral("Times"), QStringLiteral("Times New Roman")}, {QStringLiteral("Courier"), QStringLiteral("Courier New")}, {QStringLiteral("Symbol"), QStringLiteral("Symbol")},
        {QStringLiteral("Zapf Dingbats"), QStringLiteral("Zapf Dingbats")}, {QStringLiteral("Arial Narrow"), QStringLiteral("Arial Narrow")}};
    f.family = aliases.value(spaced.trimmed(), spaced.trimmed());
    if (f.family.isEmpty()) f.family = QStringLiteral("sans-serif");
    return f;
}

// ── images ───────────────────────────────────────────────────────────────


struct SourceRaster { QImage components, tints;QList<QImage> inkTints;QString space; };

QByteArray pngBytes(const QImage &img) { return fastPng(img); }
QStringList filtersOf(OH dict) {
    QStringList out;
    OH f = dict.getKey("/Filter");
    if (f.isNull()) f = dict.getKey("/F");
    if (f.isName()) out << name(f);
    else if (f.isArray()) for (int i = 0; i < f.getArrayNItems(); ++i) out << name(f.getArrayItem(i));
    return out;
}
QString expandFilter(const QString &f) {
    static const QHash<QString, QString> abbr = {{"/AHx", "/ASCIIHexDecode"}, {"/A85", "/ASCII85Decode"}, {"/LZW", "/LZWDecode"}, {"/Fl", "/FlateDecode"}, {"/RL", "/RunLengthDecode"}, {"/CCF", "/CCITTFaxDecode"}, {"/DCT", "/DCTDecode"}};
    return abbr.value(f, f);
}



// Samples → QImage for the raw (post-filter) sample formats.
QImage samplesToImage(const QByteArray &data, int w, int h, int bpc, const std::shared_ptr<ColorSpace> &cs, const std::vector<double> &decode, bool imageMask, const QColor &maskColor, int intent, bool blackPointCompensation, const QImage &alpha, const std::vector<double> &matte, const std::vector<double> &colorKey, SourceRaster *source=nullptr) {
    if (w <= 0 || h <= 0 || w > 20000 || h > 20000 || qint64(w)*h > 64*1024*1024 || (bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16)) return {};
    const int comps = imageMask ? 1 : (cs ? std::max(1, cs->n) : 1);
    const int rowBits = w * comps * bpc;
    const int rowBytes = (rowBits + 7) / 8;
    if (qint64(rowBytes) * h > data.size() + rowBytes) { /* truncated data is tolerated row by row */ }
    QImage img(w, h, QImage::Format_ARGB32);
    if (img.isNull()) return {};
    const auto multi=deviceNSpace(cs);
    const auto isIdentityDecode = [&](int n) {
        if (decode.empty()) return true;
        if (int(decode.size()) < 2 * n) return false;
        for (int c = 0; c < n; ++c)
            if (decode[size_t(2 * c)] != 0.0 || decode[size_t(2 * c + 1)] != 1.0) return false;
        return true;
    };
    const bool plain8Device = !imageMask && bpc == 8 && cs && cs->device && !cs->icc && cs->calibrated.isEmpty()
        && !cs->noPaint && cs->range.empty() && !cs->alternate && cs->spotName.isEmpty() && !multi
        && matte.empty() && colorKey.empty()
        && ((cs->kind == ColorSpace::RGB && comps == 3) || (cs->kind == ColorSpace::Gray && comps == 1))
        && isIdentityDecode(comps);
    if (plain8Device) {
        if (source) {
            source->space = cs->kind == ColorSpace::RGB ? QStringLiteral("rgb") : QStringLiteral("gray");
            source->components = QImage(w, h, QImage::Format_RGBA8888);
            if (source->components.isNull()) throw std::runtime_error("Cannot allocate retained image components.");
        }
        const bool isRgb = cs->kind == ColorSpace::RGB;
        for (int y = 0; y < h; ++y) {
            ImportBudget::checkpoint();
            const bool rowOk = qint64(y + 1) * rowBytes <= data.size();
            QRgb *out = reinterpret_cast<QRgb *>(img.scanLine(y));
            uchar *retRow = (source && !source->components.isNull()) ? source->components.scanLine(y) : nullptr;
            if (!rowOk) {
                std::fill(out, out + w, qRgba(0, 0, 0, 0));
                if (retRow) std::memset(retRow, 0, size_t(w) * 4);
                continue;
            }
            const uchar *row = reinterpret_cast<const uchar *>(data.constData()) + qint64(y) * rowBytes;
            if (isRgb) {
                for (int x = 0; x < w; ++x) {
                    const uchar r = row[3 * x], g = row[3 * x + 1], b = row[3 * x + 2];
                    out[x] = qRgba(r, g, b, 255);
                    if (retRow) { retRow[4 * x] = r; retRow[4 * x + 1] = g; retRow[4 * x + 2] = b; retRow[4 * x + 3] = 0; }
                }
            } else {
                for (int x = 0; x < w; ++x) {
                    const uchar g = row[x];
                    out[x] = qRgba(g, g, g, 255);
                    if (retRow) { retRow[4 * x] = g; retRow[4 * x + 1] = 0; retRow[4 * x + 2] = 0; retRow[4 * x + 3] = 0; }
                }
            }
        }
        return img;
    }
    const bool fast8Indexed = !imageMask && bpc == 8 && comps == 1 && cs && cs->kind == ColorSpace::Indexed
        && cs->base && !cs->noPaint && cs->spotName.isEmpty() && !multi && decode.empty()
        && matte.empty() && colorKey.empty();
    if (fast8Indexed) {
        std::array<QRgb, 256> rgbLut{};
        std::array<QRgba64, 256> compLut{};
        if (source) {
            source->components = QImage(w, h, QImage::Format_RGBA64);
            if (source->components.isNull()) throw std::runtime_error("Cannot allocate retained image components.");
        }
        std::vector<double> one(1);
        for (int v = 0; v < 256; ++v) {
            one[0] = v;
            rgbLut[size_t(v)] = cs->color(one, intent, blackPointCompensation).rgb() | 0xFF000000;
            if (source) {
                const auto values = sourceColor(cs, one);
                source->space = values.first;
                const auto &c = values.second;
                compLut[size_t(v)] = QColor::fromRgbF(c[0], c[1], c[2], c[3]).rgba64();
            }
        }
        for (int y = 0; y < h; ++y) {
            ImportBudget::checkpoint();
            const bool rowOk = qint64(y + 1) * rowBytes <= data.size();
            QRgb *out = reinterpret_cast<QRgb *>(img.scanLine(y));
            QRgba64 *retRow = (source && !source->components.isNull()) ? reinterpret_cast<QRgba64 *>(source->components.scanLine(y)) : nullptr;
            if (!rowOk) {
                std::fill(out, out + w, qRgba(0, 0, 0, 0));
                if (retRow) std::fill(retRow, retRow + w, QRgba64::fromRgba(0, 0, 0, 0));
                continue;
            }
            const uchar *row = reinterpret_cast<const uchar *>(data.constData()) + qint64(y) * rowBytes;
            for (int x = 0; x < w; ++x) {
                const uchar idx = row[x];
                out[x] = rgbLut[idx];
                if (retRow) retRow[x] = compLut[idx];
            }
        }
        return img;
    }
    const bool fast8IccBatch = !imageMask && bpc == 8 && cs && cs->icc && cs->calibrated.isEmpty() && !cs->noPaint
        && cs->range.empty() && !cs->alternate && cs->spotName.isEmpty() && !multi && matte.empty() && colorKey.empty()
        && (cs->kind == ColorSpace::RGB || cs->kind == ColorSpace::CMYK) && comps == cs->icc->channels && comps >= 3
        && isIdentityDecode(comps);
    if (fast8IccBatch) {
        if (source) {
            source->space = cs->icc->id;
            source->components = QImage(w, h, QImage::Format_RGBA8888);
            if (source->components.isNull()) throw std::runtime_error("Cannot allocate retained image components.");
        }
        std::vector<double> rowIn(static_cast<size_t>(w) * static_cast<size_t>(comps));
        std::vector<QRgb> rowOut(static_cast<size_t>(w));
        for (int y = 0; y < h; ++y) {
            ImportBudget::checkpoint();
            const bool rowOk = qint64(y + 1) * rowBytes <= data.size();
            QRgb *out = reinterpret_cast<QRgb *>(img.scanLine(y));
            uchar *retRow = (source && !source->components.isNull()) ? source->components.scanLine(y) : nullptr;
            if (!rowOk) {
                std::fill(out, out + w, qRgba(0, 0, 0, 0));
                if (retRow) std::memset(retRow, 0, size_t(w) * 4);
                continue;
            }
            const uchar *row = reinterpret_cast<const uchar *>(data.constData()) + qint64(y) * rowBytes;
            for (int i = 0; i < w * comps; ++i) rowIn[size_t(i)] = row[i] * (1.0 / 255.0);
            if (retRow) {
                if (comps == 3) {
                    for (int x = 0; x < w; ++x) { retRow[4*x] = row[3*x]; retRow[4*x+1] = row[3*x+1]; retRow[4*x+2] = row[3*x+2]; retRow[4*x+3] = 0; }
                } else {
                    std::memcpy(retRow, row, size_t(w) * 4);
                }
            }
            if (cs->icc->colorRow(rowIn.data(), w, rowOut.data(), intent, blackPointCompensation)) {
                for (int x = 0; x < w; ++x) out[x] = rowOut[size_t(x)] | 0xFF000000;
            } else {
                std::vector<double> comp(static_cast<size_t>(comps));
                for (int x = 0; x < w; ++x) {
                    for (int c = 0; c < comps; ++c) comp[size_t(c)] = rowIn[size_t(x) * comps + c];
                    out[x] = cs->color(comp, intent, blackPointCompensation).rgb() | 0xFF000000;
                }
            }
        }
        return img;
    }
    if(source && !imageMask){source->components=QImage(w,h,QImage::Format_RGBA64);if(source->components.isNull())throw std::runtime_error("Cannot allocate retained image components.");source->components.fill(Qt::transparent);if(cs && !cs->spotName.isEmpty()){source->tints=QImage(w,h,QImage::Format_Grayscale16);source->tints.fill(Qt::black);}}
    if(source&&!imageMask&&multi) {
        for(int i=0;i<multi->n;++i){QImage plane(w,h,QImage::Format_Grayscale16);if(plane.isNull())throw std::runtime_error("Cannot allocate retained image ink components.");plane.fill(Qt::black);source->inkTints.append(plane);}
    }
    const double maxv = std::pow(2.0, bpc) - 1;
    std::vector<double> comp; comp.resize(size_t(comps));
    const bool inverted = decode.size() >= 2 && decode[0] > decode[1];
    // Indexed lookups are cached, everything else is computed per pixel,
    // except plain ICC RGB and CMYK images, whose rows go through the
    // profile transform in one call each (the same colours, far faster).
    QHash<int, QRgb> cache;
    const bool batch = !imageMask && cs && cs->icc && cs->calibrated.isEmpty() && !cs->noPaint && cs->range.empty()
        && (cs->kind == ColorSpace::RGB || cs->kind == ColorSpace::CMYK) && comps == cs->icc->channels && comps >= 3 && matte.empty();
    std::vector<double> rowIn(batch ? size_t(w) * comps : 0); std::vector<QRgb> rowOut(batch ? size_t(w) : 0); std::vector<uchar> pending(batch ? size_t(w) : 0);
    // Colours already converted in this image are reused: a direct-mapped
    // memo keyed on the raw samples (pictures repeat colours far more often
    // than not), so the profile transform runs once per distinct colour.
    struct Memo { quint64 key = 0; QRgb rgb = 0; QRgba64 retained; bool used = false; };
    const bool memoised = !imageMask && matte.empty() && (!source || (source->inkTints.isEmpty() && source->tints.isNull()));
    // Flattened EPS pages can have tens of thousands of tiny image fragments.
    // Their memo cannot contain more distinct colours than pixels: avoid
    // clearing a photograph-sized table for every small fragment.
    int memoBits = 1;
    while (memoBits < 16 && (quint64(1) << memoBits) < quint64(w)*h) ++memoBits;
    std::vector<Memo> memo(memoised ? size_t(1) << memoBits : 0);
    const auto slot = [&](quint64 key) -> Memo & { return memo[size_t((key * 0x9E3779B97F4A7C15ull) >> (64-memoBits))]; };
    std::vector<quint64> rowKey(batch ? size_t(w) : 0);
    for (int y = 0; y < h; ++y) {
        ImportBudget::checkpoint();
        const bool rowOk = qint64(y + 1) * rowBytes <= data.size();
        const uchar *row = rowOk ? reinterpret_cast<const uchar *>(data.constData()) + qint64(y) * rowBytes : nullptr;
        QRgb *out = reinterpret_cast<QRgb *>(img.scanLine(y));
        if (batch) std::fill(pending.begin(), pending.end(), 0);
        QRgba64 *retainedRow = source && !source->components.isNull() ? reinterpret_cast<QRgba64 *>(source->components.scanLine(y)) : nullptr;
        for (int x = 0; x < w; ++x) {
            if (!rowOk) { out[x] = qRgba(0, 0, 0, 0); continue; }
            if (imageMask) {
                const int bit = (row[x >> 3] >> (7 - (x & 7))) & 1;
                const bool paint = inverted ? bit == 1 : bit == 0;   // sample 0 paints by default
                out[x] = paint ? maskColor.rgba() : qRgba(0, 0, 0, 0);
                continue;
            }
            quint32 key = 0; quint64 key64 = 0;
            bool keyed = colorKey.size() == size_t(2*comps);
            for (int c = 0; c < comps; ++c) {
                const int sampleIndex = x * comps + c;
                int v = 0;
                if (bpc == 8) v = row[sampleIndex];
                else if (bpc == 16) v = (row[sampleIndex * 2] << 8) | row[sampleIndex * 2 + 1];
                else { const int bitPos = sampleIndex * bpc; v = (row[bitPos >> 3] >> (8 - bpc - (bitPos & 7))) & int(maxv); }
                if (keyed && (v < colorKey[2*c] || v > colorKey[2*c+1])) keyed = false;
                key = key * 65537 + v; key64 = (key64 << 16) | quint64(v);
                double f = v / maxv;
                if (decode.size() >= size_t(2 * comps)) f = decode[2 * c] + f * (decode[2 * c + 1] - decode[2 * c]);
                else if (cs && cs->range.size() == size_t(2 * comps)) f = cs->range[2*c] + f * (cs->range[2*c+1] - cs->range[2*c]);
                if (cs && cs->kind == ColorSpace::Indexed) f = decode.size() >= 2 ? f : v;
                else if (cs && cs->kind == ColorSpace::Lab) { if (decode.size() < size_t(2 * comps)) f = c == 0 ? f * 100 : f * 255 - 128; }
                comp[size_t(c)] = f;
            }
            if (keyed) { out[x] = qRgba(0,0,0,0); continue; }
            if (memoised) { const Memo &m = slot(key64); if (m.used && m.key == key64) { out[x] = m.rgb; if (retainedRow) retainedRow[x] = m.retained; continue; } }
            if (!matte.empty() && !alpha.isNull()) {
                const QColor sample=alpha.pixelColor(x,y); const double a=sample.redF()*sample.alphaF();
                if (a<=0) { out[x]=qRgba(0,0,0,0); continue; }
                for (int c=0;c<comps;++c) comp[c]=matte[c]+(comp[c]-matte[c])/a;
            }
            if(retainedRow) {
                const auto values=sourceColor(cs,comp);source->space=values.first;const auto &v=values.second;
                retainedRow[x]=QColor::fromRgbF(v[0],v[1],v[2],v[3]).rgba64();
                if(!source->tints.isNull()){const double t=std::clamp(comp[0],0.,1.);source->tints.setPixelColor(x,y,QColor::fromRgbF(t,t,t));}
            }
            if(source&&!source->inkTints.isEmpty()) {
                const auto values=deviceNValues(cs,comp);
                for(int i=0;i<source->inkTints.size();++i)reinterpret_cast<quint16 *>(source->inkTints[i].scanLine(y))[x]=quint16(std::lround(std::clamp(i<int(values.size())?values[i]:0.,0.,1.)*65535));
            }
            if (matte.empty() && (comps <= 2 || (cs && cs->kind == ColorSpace::Indexed))) {
                if (auto it = cache.constFind(key); it != cache.constEnd()) { out[x] = *it; continue; }
                const QRgb rgb = (cs ? cs->color(comp, intent, blackPointCompensation) : QColor::fromRgbF(comp[0], comp[0], comp[0])).rgb() | 0xFF000000;
                if (cache.size() < (1 << 20)) cache.insert(key, rgb);
                out[x] = rgb;
            } else if (batch) { std::copy(comp.begin(), comp.begin() + comps, rowIn.begin() + size_t(x) * comps); pending[size_t(x)] = 1; }
            else out[x] = (cs ? cs->color(comp, intent, blackPointCompensation) : Qt::black).rgb() | 0xFF000000;
            if (batch && pending[size_t(x)]) rowKey[size_t(x)] = key64;
            else if (memoised) { Memo &m = slot(key64); m.key = key64; m.rgb = out[x]; if (retainedRow) m.retained = retainedRow[x]; m.used = true; }
        }
        if (batch && rowOk) {
            if (cs->icc->colorRow(rowIn.data(), w, rowOut.data(), intent, blackPointCompensation)) {
                for (int x = 0; x < w; ++x) if (pending[size_t(x)]) out[x] = rowOut[size_t(x)] | 0xFF000000;
            } else for (int x = 0; x < w; ++x) if (pending[size_t(x)]) {
                for (int c = 0; c < comps; ++c) comp[size_t(c)] = rowIn[size_t(x) * comps + c];
                out[x] = cs->color(comp, intent, blackPointCompensation).rgb() | 0xFF000000;
            }
            if (memoised) for (int x = 0; x < w; ++x) if (pending[size_t(x)]) { Memo &m = slot(rowKey[size_t(x)]); m.key = rowKey[size_t(x)]; m.rgb = out[x]; if (retainedRow) m.retained = retainedRow[x]; m.used = true; }
        }
    }
    return img;
}

DecodedImage decodeImage(OH xobj, OH resources, const QColor &fillColor, PdfColors &colors, int intent, bool blackPointCompensation, int depth = 0, bool coverage = false, QImage *rawOut = nullptr) {
    DecodedImage out;
    if (!xobj.isStream() || depth > 4) return out;
    OH d = xobj.getDict();
    int w = inum(d.getKey("/Width"), num(d.getKey("/W"))), h = inum(d.getKey("/Height"), num(d.getKey("/H")));
    if (w <= 0 || h <= 0 || w > 20000 || h > 20000 || qint64(w)*h > 64*1024*1024) return out;
    int bpc = inum(d.getKey("/BitsPerComponent"), num(d.getKey("/BPC"), 8));
    OH maskFlag = d.getKey("/ImageMask"); if (maskFlag.isNull()) maskFlag = d.getKey("/IM");
    const bool imageMask = maskFlag.isBool() && maskFlag.getBoolValue();
    if (imageMask) bpc = 1;
    QStringList filters; for (const QString &f : filtersOf(d)) filters << expandFilter(f);
    // Codec filters carry their own sample depth; raw samples are unpacked at the stated one.
    const bool codecDepth = filters.contains(QStringLiteral("/DCTDecode")) || filters.contains(QStringLiteral("/JPXDecode")) || filters.contains(QStringLiteral("/CCITTFaxDecode")) || filters.contains(QStringLiteral("/JBIG2Decode"));
    if (!codecDepth && bpc != 1 && bpc != 2 && bpc != 4 && bpc != 8 && bpc != 16) { colors.warn("pdf.image-omitted", "missing", xobj, "The image could not be decoded and was omitted."); return out; }
    const std::vector<double> decode = numbers(d.getKey("/Decode").isNull() ? d.getKey("/D") : d.getKey("/Decode"));
    OH csObj = d.getKey("/ColorSpace"); if (csObj.isNull()) csObj = d.getKey("/CS");
    std::shared_ptr<ColorSpace> cs = imageMask ? nullptr : coverage ? std::make_shared<ColorSpace>() : loadColorSpace(csObj, resources, colors);
    // An image beyond this many pixels is read at a reduced size rather than
    // refused: the same picture in its place, at every step-th sample, and
    // the report says so. Its full-size samples still decode within their
    // own bounds; only the retained pixels shrink.
    int step = 1;
    while (qint64((w + step - 1) / step) * ((h + step - 1) / step) > ImportBudget::ReducedImagePixels) ++step;
    const int fullW = w, fullH = h;
    if (step > 1) {
        w = (w + step - 1) / step; h = (h + step - 1) / step;
        if (!coverage) colors.warn("pdf.image-reduced", "changed", xobj, QStringLiteral("A %1 × %2 pixel image was read at %3 × %4 pixels to stay within the opening memory limit.").arg(fullW).arg(fullH).arg(w).arg(h));
    }
    // Every step-th sample of every step-th row, repacked at the same depth.
    // Rows missing from the source stay missing (transparent).
    const auto reduce = [&](const QByteArray &samples, int comps, int depth) -> QByteArray {
        if (step == 1) return samples;
        if (comps < 1 || comps > 32 || (depth != 1 && depth != 2 && depth != 4 && depth != 8 && depth != 16)) return {};
        const qint64 inRow = (qint64(fullW) * comps * depth + 7) / 8, outRow = (qint64(w) * comps * depth + 7) / 8;
        // Only the rows the source holds are allocated: the result never outgrows the charged input.
        const qint64 rows = std::min<qint64>(h, (samples.size() / inRow + step - 1) / step);
        QByteArray out(outRow * rows, '\0'); int produced = 0;
        for (int y = 0; y < h; ++y) {
            ImportBudget::checkpoint();
            const qint64 sy = qint64(y) * step; if ((sy + 1) * inRow > samples.size()) break;
            const uchar *in = reinterpret_cast<const uchar *>(samples.constData()) + sy * inRow;
            uchar *o = reinterpret_cast<uchar *>(out.data()) + qint64(y) * outRow;
            for (int x = 0; x < w; ++x) for (int c = 0; c < comps; ++c) {
                const qint64 si = (qint64(x) * step * comps + c) * depth, di = (qint64(x) * comps + c) * depth;
                if (depth == 8) o[di / 8] = in[si / 8];
                else if (depth == 16) { o[di / 8] = in[si / 8]; o[di / 8 + 1] = in[si / 8 + 1]; }
                else { const int v = (in[si / 8] >> (8 - depth - (si % 8))) & ((1 << depth) - 1); o[di / 8] |= uchar(v << (8 - depth - (di % 8))); }
            }
            produced = y + 1;
        }
        out.truncate(outRow * produced);
        return out;
    };
    // Peak live preview, source samples, ink planes and encoding temporaries.
    // Sequential images release their working buffers before the next image.
    const auto inks = coverage ? nullptr : deviceNSpace(cs);
    ImportBudget::Reservation raster(ImportBudget::Raster, qint64(w)*h*((coverage ? 8 : 24)+(inks ? inks->n*2 : 0)));
    if (!coverage) intent = renderingIntent(d.getKey("/Intent"), intent);
    OH smask=d.getKey("/SMask"), mask=d.getKey("/Mask");
    QImage alpha;
    std::vector<double> matte, colorKey;
    if (smask.isStream() || mask.isStream()) {
        OH m=smask.isStream()?smask:mask;
        QImage rawAlpha;
        const auto decoded=decodeImage(m,resources,Qt::black,colors,intent,blackPointCompensation,depth+1,true,&rawAlpha);
        if (decoded.ok) {
            alpha = !rawAlpha.isNull()
                ? (rawAlpha.format() == QImage::Format_ARGB32 ? rawAlpha : rawAlpha.convertToFormat(QImage::Format_ARGB32))
                : QImage::fromData(decoded.data).convertToFormat(QImage::Format_ARGB32);
        }
        if (alpha.isNull()) colors.warn("pdf.image-mask", "changed", m, "An image mask could not be decoded; the image may appear opaque.");
        if (smask.isStream() && !m.getDict().getKey("/Matte").isNull()) {
            matte=numbers(m.getDict().getKey("/Matte"));
            bool valid=cs && matte.size()==size_t(cs->n) && alpha.size()==QSize(w,h);
            for (double v:matte) valid=valid && std::isfinite(v);
            if (!valid) { matte.clear(); colors.warn("pdf.image-matte", "changed", m, "Invalid matte data or mismatched mask dimensions prevented background-colour removal."); }
        }
        if (!alpha.isNull() && alpha.size()!=QSize(w,h)) {
            const bool interpolate=m.getDict().getKey("/Interpolate").isBool() && m.getDict().getKey("/Interpolate").getBoolValue();
            alpha=alpha.scaled(w,h,Qt::IgnoreAspectRatio,interpolate?Qt::SmoothTransformation:Qt::FastTransformation);
        }
    } else if (mask.isArray() && cs) {
        colorKey=numbers(mask); bool valid=colorKey.size()==size_t(2*cs->n);
        for (int i=0;i<int(colorKey.size());++i) valid=valid && std::isfinite(colorKey[i]) && colorKey[i]>=0 && colorKey[i]<=std::pow(2.,bpc)-1 && colorKey[i]==std::floor(colorKey[i]) && (i%2==0 || colorKey[i]>=colorKey[i-1]);
        if (!valid) { colorKey.clear();colors.warn("pdf.image-mask", "changed", xobj, "An invalid colour-key mask was ignored."); }
    }
    QImage img;SourceRaster retained;bool placeholder=false;
    const bool lossy = filters.contains(QStringLiteral("/DCTDecode")), jpx = filters.contains(QStringLiteral("/JPXDecode"));
    if (filters.contains(QStringLiteral("/CCITTFaxDecode")) || filters.contains(QStringLiteral("/JBIG2Decode"))) {
        QString failure;const QByteArray samples=reduce(PdfImageCodec::monochrome(xobj,fullW,fullH,&failure),1,1);
        if(!samples.isEmpty())img=samplesToImage(samples,w,h,1,cs,decode,imageMask,fillColor,intent,blackPointCompensation,alpha,matte,colorKey,coverage?nullptr:&retained);
        else {colors.warn("pdf.image-placeholder","missing",xobj,"Fax/JBIG2 image data could not be decoded; a grey placeholder was retained: "+failure+'.');placeholder=true;img=QImage(w,h,QImage::Format_ARGB32);img.fill(QColor(200,200,200));}
    } else if (lossy || jpx) {
        // Decode JPEG into source samples, including its PDF ColorTransform.
        // Applying a CMYK profile after Qt has converted these to RGB loses ink data.
        int channels = cs ? cs->n : 3;
        qsizetype sampleBytes = qsizetype(fullW) * fullH * channels;
        if (sampleBytes > 256 * 1024 * 1024) return out;
        QByteArray samples;
        if (lossy) {
            try {
                BoundedBytes data(sampleBytes);
                if (pipeDecoded(xobj, &data, qpdf_dl_all) && data.bytes.size() == sampleBytes) samples = reduce(data.bytes, channels, 8);
            } catch (const std::exception &) {}
        }
        if (!samples.isEmpty()) {
            img = samplesToImage(samples, w, h, 8, cs, decode, imageMask, fillColor, intent, blackPointCompensation, alpha, matte, colorKey, coverage?nullptr:&retained);
        } else {
            QByteArray bytes = streamBytes(xobj, qpdf_dl_generalized, false);
            QBuffer buffer(&bytes); buffer.open(QIODevice::ReadOnly);
            QImageReader reader(&buffer);
            QImage raw = reader.read();
            // JPX may omit /ColorSpace: the codestream's own channels decide.
            if (jpx && csObj.isNull() && !imageMask && !coverage && !raw.isNull()) {
                channels = raw.format() == QImage::Format_CMYK8888 ? 4 : raw.isGrayscale() ? 1 : 3;
                cs = loadColorSpace(OH::newName(channels == 4 ? "/DeviceCMYK" : channels == 1 ? "/DeviceGray" : "/DeviceRGB"), resources, colors, 0, false);
                sampleBytes = qsizetype(fullW) * fullH * channels;
            }
            if (!raw.isNull() && raw.width() == fullW && raw.height() == fullH && step > 1)
                raw = raw.scaled(w, h, Qt::IgnoreAspectRatio, Qt::FastTransformation);
            if (!raw.isNull() && raw.width() == w && raw.height() == h &&
                ((channels == 4 && raw.format() == QImage::Format_CMYK8888) || channels == 1 || channels == 3)) {
                samples.resize(qsizetype(w) * h * channels);
                for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
                    uchar *pixel = reinterpret_cast<uchar *>(samples.data()) + (qsizetype(y)*w+x)*channels;
                    if (channels == 4) {
                        // Undo Qt's automatic CMYK JPEG inversion so the PDF
                        // Decode array below is applied to the actual samples.
                        const uchar *source = raw.constScanLine(y)+4*x;
                        for (int i = 0; i < 4; ++i) pixel[i] = lossy ? 255-source[i] : source[i];
                    }
                    else {
                        const QColor c = raw.pixelColor(x,y);
                        pixel[0] = uchar(c.red());
                        if (channels == 3) { pixel[1] = uchar(c.green()); pixel[2] = uchar(c.blue()); }
                    }
                }
                img = samplesToImage(samples, w, h, 8, cs, decode, imageMask, fillColor, intent, blackPointCompensation, alpha, matte, colorKey, coverage?nullptr:&retained);
            } else { colors.warn("pdf.image-placeholder", "missing", xobj, "The image could not be decoded and was replaced with a grey placeholder."); placeholder=true;img = QImage(w, h, QImage::Format_ARGB32); img.fill(QColor(200, 200, 200)); }
        }
    } else {
        bool decoded = false; BoundedBytes data(256LL*1024*1024);
        try { decoded = pipeDecoded(xobj, &data, qpdf_dl_all); } catch (const std::exception &) {}
        if (decoded) {
            const qint64 expected = ((qint64(fullW) * (imageMask ? 1 : cs->n) * bpc + 7) / 8) * fullH;
            if (data.bytes.size() < expected) colors.warn("pdf.image-truncated", "missing", xobj, "The image data is incomplete; missing rows are transparent.");
            img = samplesToImage(reduce(data.bytes, imageMask ? 1 : cs->n, bpc), w, h, bpc, cs, decode, imageMask, fillColor, intent, blackPointCompensation, alpha, matte, colorKey, coverage?nullptr:&retained);
        } else {
            colors.warn("pdf.image-placeholder", "missing", xobj, QStringLiteral("The image filter (%1) is unsupported or damaged; the image was replaced with a grey placeholder.").arg(filtersOf(d).join(", ")));
            placeholder=true;img = QImage(w, h, QImage::Format_ARGB32); img.fill(QColor(200, 200, 200));
        }
    }
    if (img.isNull()) { colors.warn("pdf.image-omitted", "missing", xobj, "The image could not be decoded and was omitted."); return out; }
    if(cs&&cs->noPaint)img.fill(Qt::transparent);
    QImage shape(w,h,QImage::Format_Grayscale8);
    if(img.format()!=QImage::Format_ARGB32)img=img.convertToFormat(QImage::Format_ARGB32);
    for(int y=0;y<h;++y){const QRgb *px=reinterpret_cast<const QRgb *>(img.constScanLine(y));uchar *row=shape.scanLine(y);for(int x=0;x<w;++x)row[x]=uchar(qAlpha(px[x]));}
    if (!alpha.isNull()) {
        img=img.convertToFormat(QImage::Format_ARGB32);
        for (int y=0;y<h;++y) {
            auto *row=reinterpret_cast<QRgb *>(img.scanLine(y));
            const auto *samples=reinterpret_cast<const QRgb *>(alpha.constScanLine(y));
            for (int x=0;x<w;++x) {
                const int coverage=smask.isStream() ? (qRed(samples[x])*qAlpha(samples[x])+127)/255 : qAlpha(samples[x]);
                // Missing source rows stay transparent after masking.
                const int a=(qAlpha(row[x])*coverage+127)/255;
                row[x]=(row[x]&0x00ffffff)|(uint(a)<<24);
                if(!smask.isStream())shape.scanLine(y)[x]=a;
            }
        }
    }
    if (coverage && rawOut) {
        *rawOut = img;
        out.ok = !img.isNull();
        return out;
    }
    if (!coverage && !placeholder && qint64(w) * h >= 65536 && !retained.components.isNull()) {
        auto shapeFut = std::async(std::launch::async, [&] { return pngBytes(shape); });
        auto compFut = std::async(std::launch::async, [&] { return pngBytes(retained.components); });
        out.data = pngBytes(img);
        out.mime = QStringLiteral("image/png");
        out.ok = !out.data.isEmpty();
        const QByteArray shapePng = shapeFut.get();
        const QByteArray compPng = compFut.get();
        QJsonObject source{{"v",1},{"pixels",qint64(w)*h},{"space",retained.space},{"preview",QString::fromLatin1(QCryptographicHash::hash(out.data,QCryptographicHash::Sha256).toHex())},{"shape",QString::fromLatin1(shapePng.toBase64())},{"intent",intent},{"bpc",blackPointCompensation}};
        if(!retained.tints.isNull() && cs){source["spot"]=cs->spotName;source["tints"]=QString::fromLatin1(pngBytes(retained.tints).toBase64());}
        if(const auto multi=deviceNSpace(cs)) {
            if(retained.inkTints.size()==multi->colorants.size()) {
                QJsonArray names,planes;for(const auto &name:multi->colorants)names.append(name);
                for(const auto &plane:retained.inkTints)planes.append(QString::fromLatin1(pngBytes(plane).toBase64()));
                source["deviceN"]=multi->deviceN;source["colorants"]=names;source["inkPlanes"]=planes;
            } else colors.warn("pdf.devicen-image","changed",xobj,"DeviceN image inks could not be retained; the RGB preview remains.");
        }
        if(imageMask)source["stencil"]=true;
        source["components"]=QString::fromLatin1(compPng.toBase64());
        out.source=QString::fromLatin1(QJsonDocument(source).toJson(QJsonDocument::Compact).toBase64());
        return out;
    }
    out.data = pngBytes(img); out.mime = QStringLiteral("image/png"); out.ok = !out.data.isEmpty();
    if(!coverage && !placeholder) {
        QJsonObject source{{"v",1},{"pixels",qint64(w)*h},{"space",retained.space},{"preview",QString::fromLatin1(QCryptographicHash::hash(out.data,QCryptographicHash::Sha256).toHex())},{"shape",QString::fromLatin1(pngBytes(shape).toBase64())},{"intent",intent},{"bpc",blackPointCompensation}};
        if(!retained.tints.isNull() && cs){source["spot"]=cs->spotName;source["tints"]=QString::fromLatin1(pngBytes(retained.tints).toBase64());}
        if(const auto multi=deviceNSpace(cs)) {
            if(retained.inkTints.size()==multi->colorants.size()) {
                QJsonArray names,planes;for(const auto &name:multi->colorants)names.append(name);
                for(const auto &plane:retained.inkTints)planes.append(QString::fromLatin1(pngBytes(plane).toBase64()));
                source["deviceN"]=multi->deviceN;source["colorants"]=names;source["inkPlanes"]=planes;
            } else colors.warn("pdf.devicen-image","changed",xobj,"DeviceN image inks could not be retained; the RGB preview remains.");
        }
        if(imageMask)source["stencil"]=true;
        if(!retained.components.isNull())source["components"]=QString::fromLatin1(pngBytes(retained.components).toBase64());
        else if(!imageMask)throw std::runtime_error("The image's original colour components could not be retained.");
        out.source=QString::fromLatin1(QJsonDocument(source).toJson(QJsonDocument::Compact).toBase64());
    }
    return out;
}

std::shared_ptr<ColorSpace> loadColorSpace(OH cs, OH resources, PdfColors &colors, int depth, bool defaults) {
    auto out = std::make_shared<ColorSpace>();
    if (depth > 8) return out;
    if (cs.isName()) {
        const QString n = name(cs);
        const bool rgb = n == "/DeviceRGB" || n == "/RGB", cmyk = n == "/DeviceCMYK" || n == "/CMYK";
        const bool gray = n == "/DeviceGray" || n == "/G";
        if (rgb || cmyk || gray) {
            out->device = true;
            out->kind = rgb ? ColorSpace::RGB : cmyk ? ColorSpace::CMYK : ColorSpace::Gray;
            out->n = rgb ? 3 : cmyk ? 4 : 1;
            if (defaults && resources.isDictionary()) {
                OH table = resources.getKey("/ColorSpace");
                const char *key = rgb ? "/DefaultRGB" : cmyk ? "/DefaultCMYK" : "/DefaultGray";
                if (table.isDictionary() && !table.getKey(key).isNull()) {
                    auto replacement = loadColorSpace(table.getKey(key), resources, colors, depth + 1, false);
                    if (replacement->n == out->n) return replacement;
                }
            }
            if (!colors.deviceMask && colors.output && (colors.output->channels == out->n || (gray && colors.output->channels == 4))) out->icc = colors.output;
            return out;
        }
        if (n == "/Pattern") { out->kind = ColorSpace::Pattern; return out; }
        if (resources.isDictionary()) {
            OH table = resources.getKey("/ColorSpace");
            if (table.isDictionary() && table.hasKey(n.toStdString())) return loadColorSpace(table.getKey(n.toStdString()), resources, colors, depth + 1, defaults);
        }
        return out;
    }
    if (!cs.isArray() || cs.getArrayNItems() < 1) return out;
    const QString fam = name(cs.getArrayItem(0));
    if (fam == "/ICCBased" && cs.getArrayNItems() >= 2) {
        OH stream = cs.getArrayItem(1);
        if (!stream.isStream()) return out;
        const auto dict = stream.getDict();
        const int n = inum(dict.getKey("/N"), 0);
        if (n != 1 && n != 3 && n != 4) return out;
        out->n = n; out->kind = n == 4 ? ColorSpace::CMYK : n == 1 ? ColorSpace::Gray : ColorSpace::RGB;
        out->icc = colors.profile(stream, n);
        if (!out->icc) colors.warn("pdf.icc-fallback", "changed", stream, "An embedded colour profile is invalid, unsupported or exceeds the import limit; alternate colours were used.");
        out->range = numbers(dict.getKey("/Range"));
        if (out->range.size() != size_t(n * 2)) out->range.clear();
        for (int i = 0; i < int(out->range.size()); i += 2) {
            if (!std::isfinite(out->range[i]) || !std::isfinite(out->range[i+1]) || out->range[i] > out->range[i+1]) { out->range.clear(); break; }
        }
        OH alternate = dict.getKey("/Alternate");
        if (alternate.isNull()) alternate = OH::newName(n == 4 ? "/DeviceCMYK" : n == 3 ? "/DeviceRGB" : "/DeviceGray");
        auto fallback = loadColorSpace(alternate, resources, colors, depth + 1, false);
        if (fallback->n == n) out->alternate = fallback;
        return out;
    }
    if (fam == "/CalRGB" || fam == "/CalGray") {
        out->kind=fam=="/CalRGB"?ColorSpace::RGB:ColorSpace::Gray;out->n=fam=="/CalRGB"?3:1;
        OH d=cs.getArrayNItems()>1?cs.getArrayItem(1):OH::newNull();
        QJsonObject meta{{"v",1},{"n",out->n}};
        const auto values=[&](const char *key,const QJsonArray &fallback){const auto o=d.isDictionary()?d.getKey(key):OH::newNull();if(o.isNull())return fallback;QJsonArray a;if(o.isNumber())a.append(num(o));else if(o.isArray())for(double x:numbers(o))a.append(x);return a;};
        meta["white"]=values("/WhitePoint",{});meta["black"]=values("/BlackPoint",{0,0,0});
        meta["gamma"]=values("/Gamma",out->n==1?QJsonArray{1}:QJsonArray{1,1,1});meta["matrix"]=values("/Matrix",{1,0,0,0,1,0,0,0,1});
        const QString encoded="cal:"+QString::fromLatin1(QJsonDocument(meta).toJson(QJsonDocument::Compact).toBase64());
        if(PdfBlend::Calibrated(encoded).channels)out->calibrated=encoded;
        else colors.warn("pdf.calibrated-colour","changed",cs,"An invalid or out-of-range calibrated colour definition uses a device-colour fallback.");
        return out;
    }
    if (fam == "/Lab") {
        out->kind = ColorSpace::Lab; out->n = 3;
        if (cs.getArrayNItems() >= 2 && cs.getArrayItem(1).isDictionary()) out->labRange = numbers(cs.getArrayItem(1).getKey("/Range"));
        return out;
    }
    if ((fam == "/Indexed" || fam == "/I") && cs.getArrayNItems() >= 4) {
        out->kind = ColorSpace::Indexed;
        out->base = loadColorSpace(cs.getArrayItem(1), resources, colors, depth + 1, defaults);
        out->noPaint=out->base->noPaint;
        out->hival = std::clamp(inum(cs.getArrayItem(2)), 0, 255);
        OH lookup = cs.getArrayItem(3);
        if (lookup.isString()) out->lookup = QByteArray::fromStdString(lookup.getStringValue());
        else if (lookup.isStream()) {
            // A damaged table affects this colour space only, not the page.
            try { out->lookup = streamBytes(lookup); }
            catch (const std::exception &) {
                ImportBudget::checkpoint();
                colors.warn("pdf.indexed-lookup", "changed", lookup, "An indexed colour table is damaged or exceeds its decoding limit; its colours are shown as black.");
            }
        }
        return out;
    }
    if ((fam == "/Separation" || fam == "/DeviceN") && cs.getArrayNItems() >= 4) {
        out->kind = ColorSpace::Separation;
        OH names = cs.getArrayItem(1);
        out->noPaint=fam=="/Separation"?names.isNameAndEquals("/None"):names.isArray()&&names.getArrayNItems()>0;
        if(fam=="/DeviceN"&&names.isArray())for(int i=0;i<names.getArrayNItems();++i)out->noPaint=out->noPaint&&names.getArrayItem(i).isNameAndEquals("/None");
        if (fam == "/Separation" && names.isName() && name(names) != "/None" && name(names) != "/All") out->spotName = name(names).mid(1);
        out->n = fam == "/DeviceN" && names.isArray() ? std::clamp(names.getArrayNItems(), 1, 32) : 1;
        out->base = loadColorSpace(cs.getArrayItem(2), resources, colors, depth + 1, defaults);
        out->tint = PdfFunction::load(cs.getArrayItem(3));
        if (out->tint->type == 0 && (out->tint->size.size() != size_t(out->n) ||
                                     out->tint->outputs != out->base->n)) {
            out->tint->type = -1;
            out->tint->diagnostic = "Sampled tint function dimensions do not match the colour space";
        }
        if (out->tint->type == -1) {
            colors.warn("pdf.tint-function", "changed", cs.getArrayItem(3),
                        "An invalid, unsupported or oversized tint function uses a grayscale approximation. " + out->tint->diagnostic);
            out->tint.reset();
        } else if (out->tint->linearApproximation) {
            colors.warn("pdf.tint-interpolation", "changed", cs.getArrayItem(3),
                        "A cubic sampled tint function uses linear interpolation on every input dimension.");
        }
        if (fam == "/DeviceN" && out->tint) {
            QString error; const QString encoded=PdfDeviceN::capture(cs,resources,&error);
            const QString id=PdfDeviceN::id(encoded);
            qsizetype retained=0;for(const auto &value:colors.deviceNDefinitions)retained+=value.size();
            if(!encoded.isEmpty()&&(colors.deviceNDefinitions.contains(id)||(colors.deviceNDefinitions.size()<64&&retained+encoded.size()<=32*1024*1024))) {
                out->deviceN=id;
                for(int i=0;i<names.getArrayNItems();++i)out->colorants.append(name(names.getArrayItem(i)).mid(1));
                OH attributes=cs.getArrayNItems()==5?cs.getArrayItem(4):OH::newNull();
                OH colorants=attributes.isDictionary()?attributes.getKey("/Colorants"):OH::newNull();
                for(const auto &ink:out->colorants) {
                    ImportBudget::checkpoint();
                    OH definition=colorants.isDictionary()?colorants.getKey('/'+ink.toStdString()):OH::newNull();
                    auto individual=definition.isNull()?std::shared_ptr<ColorSpace>():loadColorSpace(definition,resources,colors,depth+1,defaults);
                    out->colorantSpaces.append(individual&&individual->spotName==ink?individual:std::shared_ptr<ColorSpace>());
                }
                colors.deviceNDefinitions.insert(id,encoded);
            } else colors.warn("pdf.devicen-retention","changed",cs,"DeviceN ink channels could not be retained; the alternate-colour preview remains. "+error);
        }
        if (fam == "/Separation" && name(names) == "/None") { out->tint = nullptr; out->base = nullptr; }
        return out;
    }
    if (fam == "/Pattern") {
        out->kind = ColorSpace::Pattern;
        if (cs.getArrayNItems() >= 2) out->base = loadColorSpace(cs.getArrayItem(1), resources, colors, depth + 1, defaults);
        return out;
    }
    if (fam == "/DeviceRGB" || fam == "/DeviceCMYK" || fam == "/DeviceGray") return loadColorSpace(cs.getArrayItem(0), resources, colors, depth + 1, defaults);
    return out;
}

// ── shadings ─────────────────────────────────────────────────────────────

QList<QPair<qreal, QColor>> shadingStops(OH sh, const std::shared_ptr<ColorSpace> &cs, double t0, double t1, int intent, bool bpc, QString *source) {
    QList<QPair<qreal, QColor>> stops;
    QList<PdfBlend::Components> originals;QList<QColor> previews;QList<double> tints;QString space;QList<std::vector<double>> inkValues;
    auto fn = PdfFunction::load(sh.getKey("/Function"));
    if (!cs || fn->type == -1) return stops;
    // Stitching functions give exact stops at their bounds; others are sampled.
    std::vector<double> ts = {0, 1}, hard;
    if (fn->type == 3) {
        const double d0=fn->domain.size()>=2 ? fn->domain[0] : 0, d1=fn->domain.size()>=2 ? fn->domain[1] : 1;
        for (size_t i=0; i<fn->bounds.size(); ++i) {
            const double t=std::abs(d1-d0)<1e-12 ? 0 : (fn->bounds[i]-d0)/(d1-d0);
            if (!std::isfinite(t) || t<=0 || t>=1) continue;
            ts.push_back(t);
            // Only real discontinuities need samples on both sides. Splitting
            // every continuous bound multiplies dense ramps on each roundtrip.
            if (i+1<fn->parts.size()) {
                const auto left=fn->parts[i]->eval({2*i+1<fn->encode.size() ? fn->encode[2*i+1] : 1});
                const auto right=fn->parts[i+1]->eval({2*i+2<fn->encode.size() ? fn->encode[2*i+2] : 0});
                bool jump=left.size()!=right.size();
                for (size_t j=0; !jump && j<left.size(); ++j) jump=std::abs(left[j]-right[j])>1e-9;
                if (jump) hard.push_back(t);
            }
        }
        std::sort(ts.begin(),ts.end()); ts.erase(std::unique(ts.begin(),ts.end()),ts.end());
        std::sort(hard.begin(),hard.end());
    }
    else { ts.clear(); for (int i = 0; i <= 16; ++i) ts.push_back(i / 16.0); }
    // ICC conversion is nonlinear, even when the PDF function is stitched
    // from linear segments. Keep interior colour samples as editable SVG stops.
    if (fn->type == 3 && cs->usesProfile()) {
        const auto boundaries = ts;
        for (size_t i = 1; i < boundaries.size(); ++i) {
            const int pieces=std::clamp(int(std::ceil((boundaries[i]-boundaries[i-1])*256)),1,16);
            for (int j=1; j<pieces; ++j) ts.push_back(boundaries[i-1]+(boundaries[i]-boundaries[i-1])*j/pieces);
        }
        std::sort(ts.begin(), ts.end());
    }
    // Each stop, plus a hair either side of a bound so hard edges survive.
    for (size_t i=0; i<ts.size(); ++i) {
        if (!(i%128)) ImportBudget::checkpoint();
        const double t=ts[i];
        const double hair=std::min({1e-4,i ? (t-ts[i-1])/4 : 1.,i+1<ts.size() ? (ts[i+1]-t)/4 : 1.});
        for (double e : std::binary_search(hard.cbegin(),hard.cend(),t) ? std::vector<double>{t-hair,t+hair} : std::vector<double>{t}) {
            const double u = t0 + std::clamp(e, 0.0, 1.0) * (t1 - t0);
            const auto values=fn->eval({u});inkValues.append(values);if(!cs->spotName.isEmpty())tints.append(values.empty()?0:values[0]);
            const auto components=sourceColor(cs,values);space=components.first;originals.append(components.second);
            const QColor c = cs->color(values, intent, bpc);previews.append(c);
            stops << qMakePair(std::clamp(e, 0.0, 1.0), c);
        }
    }
    if(source)*source=retainDeviceN(cs,inkValues,PdfBlend::source(space,originals,previews,intent,bpc,cs->spotName,tints));
    return stops;
}

// Only our versioned descriptor may recover source editing coordinates from
// a press DeviceN. Generic DeviceN resources keep their original semantics.
bool recoverSourceInk(OH shading, OH resources, const std::shared_ptr<ColorSpace> &cs,
                      PdfColors &colors, SvgBuilder::Gradient &gradient, int activeIntent, bool activeBpc) {
    const auto descriptor=shading.getKey("/OmaVectorSourceInk");
    if(descriptor.isNull())return false;
    const auto require=[](bool ok){if(!ok)throw std::runtime_error("The descriptor does not match the saved PDF artwork.");};
    try {
        require(descriptor.isStream() && ++colors.sourceInkDescriptors<=256);
        BoundedBytes buffer(2*1024*1024);
        require(pipeDecoded(descriptor,&buffer,qpdf_dl_generalized));
        colors.sourceInkBytes+=buffer.bytes.size();require(colors.sourceInkBytes<=8*1024*1024);
        ImportBudget::charge(ImportBudget::Decoded,buffer.bytes.size());
        QJsonParseError jsonError;const auto json=QJsonDocument::fromJson(buffer.bytes,&jsonError);
        require(jsonError.error==QJsonParseError::NoError && json.isObject());const auto data=json.object();
        require(data.value("v").toDouble(-1)==1 && data.value("parameterScale").toDouble()==2 && data.value("alpha").toString()=="external"
            && data.value("intent").isDouble() && data.value("bpc").isBool());
        PdfBlend::InkGradient recipe;recipe.space=data.value("space").toString();recipe.intent=data.value("intent").toInt(-1);recipe.bpc=data.value("bpc").toBool();
        require(data.value("intent").toDouble()==recipe.intent && recipe.intent>=0 && recipe.intent<=3
            && recipe.intent==activeIntent && activeBpc
            && recipe.space.size()<=512 && cs && cs->base && cs->base->icc && cs->base->icc->channels==3
            && colors.output && colors.output->channels==4);
        const auto source=cs->base->icc;const auto sha=[](const QByteArray &bytes){return QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());};
        require(data.value("sourceProfileSHA256").toString()==sha(source->bytes)
            && data.value("pressProfileSHA256").toString()==sha(colors.output->bytes));
        require(recipe.space==source->id || (recipe.space=="rgb" && source->bytes==QColorSpace(QColorSpace::SRgb).iccProfile()));
        const auto unit=[](double v){return std::isfinite(v)&&v>=0&&v<=1;};
        const auto array4=[&](const QJsonValue &value) {
            require(value.isArray() && value.toArray().size()==4);PdfBlend::Components result{};const auto a=value.toArray();
            for(int i=0;i<4;++i){require(a[i].isDouble());result[i]=a[i].toDouble();require(unit(result[i]));}return result;
        };
        const auto inkDefinitions=data.value("inkDefinitions").toArray(),inkStops=data.value("inkStops").toArray();
        require(data.value("inkDefinitions").isArray() && inkDefinitions.size()>=1 && inkDefinitions.size()<=25
            && data.value("inkStops").isArray() && inkStops.size()>=2 && inkStops.size()<=4096);
        for(const auto &entry:inkDefinitions){require(entry.isObject());const auto ink=entry.toObject();require(ink.value("name").isString());recipe.inks.append({ink.value("name").toString(),array4(ink.value("base"))});}
        QList<PdfBlend::SourceInkStop> canonical;
        for(const auto &entry:inkStops) {
            require(entry.isObject());const auto stop=entry.toObject();PdfBlend::SourceInkStop s;
            require(stop.value("offset").isDouble() && stop.value("name").isString() && stop.value("tint").isDouble() && stop.value("spot").isBool());
            s.offset=stop.value("offset").toDouble();s.name=stop.value("name").toString();s.tint=stop.value("tint").toDouble();s.spot=stop.value("spot").toBool();
            s.process=array4(stop.value("process"));s.base=array4(stop.value("base"));const auto color=array4(stop.value("color"));require(color[3]==1);
            s.color=QColor::fromRgbF(color[0],color[1],color[2],1);require(stop.value("inks").isArray() && stop.value("inks").toArray().size()==recipe.inks.size());
            for(const auto &v:stop.value("inks").toArray()){require(v.isDouble() && unit(v.toDouble()));s.inks.append(v.toDouble());}canonical.append(s);
        }
        if(data.contains("aiStopOrder")) {
            require(data.value("aiStopOrder").isArray());const auto order=data.value("aiStopOrder").toArray();QSet<int> seen;require(order.size()==canonical.size());
            for(const auto &v:order){const int i=v.toInt(-1);require(v.isDouble()&&v.toDouble()==i&&i>=0&&i<canonical.size()&&!seen.contains(i));seen.insert(i);recipe.stops.append(canonical[i]);}
        } else recipe.stops=canonical;
        const PdfBlend::Colors converter(PdfBlend::profileDefinition(source->bytes));
        Paint paint=Paint::linear(Qt::black,Qt::white);paint.interpolation="sRGB";
        require(PdfBlend::setInkGradient(paint,recipe,converter));
        const auto sourcePaint=PdfBlend::gradientInkData(paint,converter);require(sourcePaint.valid() && sourcePaint.process);
        auto space=shading.getKey("/ColorSpace");if(space.isName())space=resources.getKey("/ColorSpace").getKey(space.getName());
        const int count=7+recipe.inks.size(),inputs=3+recipe.inks.size();
        require(space.isArray() && space.getArrayNItems()==5 && space.getArrayItem(0).isNameAndEquals("/DeviceN"));
        const auto names=space.getArrayItem(1);require(names.isArray() && names.getArrayNItems()==count);
        QStringList expected{"Cyan","Magenta","Yellow","Black"};for(const auto &ink:recipe.inks)expected.append(ink.name);expected.append({"None","None","None"});
        for(int i=0;i<count;++i)require(names.getArrayItem(i).isName() && name(names.getArrayItem(i)).mid(1)==expected[i]);
        const auto attrs=space.getArrayItem(4);require(attrs.isDictionary() && attrs.getKeys()==std::set<std::string>{"/Colorants"});
        const auto colorants=attrs.getKey("/Colorants");require(colorants.isDictionary() && colorants.getKeys().size()==size_t(recipe.inks.size()));
        for(int i=0;i<recipe.inks.size();++i) {
            const auto ink=loadColorSpace(colorants.getKey('/'+recipe.inks[i].name.toStdString()),resources,colors);
            require(ink && ink->spotName==recipe.inks[i].name && ink->base && ink->base->icc && ink->base->icc->bytes==source->bytes && ink->tint);
            const auto fn=ink->tint;require(fn->type==2 && fn->n==1 && fn->domain==std::vector<double>{0,1}
                && fn->c0==std::vector<double>{1,1,1} && fn->c1.size()==3);
            for(int c=0;c<3;++c)require(fn->c1[c]==recipe.inks[i].base[c]);
        }
        QPDF canonicalPdf;canonicalPdf.emptyPDF();const auto original=PdfDeviceN::sourceSpace(canonicalPdf,sourcePaint);
        const auto originalBytes=original.getArrayItem(3).getStreamData();const QByteArray body(reinterpret_cast<const char*>(originalBytes->getBuffer()),originalBytes->getSize());
        const QByteArray expectedProgram="{ "+QByteArray::number(count)+' '+QByteArray::number(inputs)+" roll pop pop pop pop "+QByteArray::number(inputs)+" 3 roll "+body.mid(1,body.size()-2)+" }";
        const auto actualTint=space.getArrayItem(3);require(actualTint.isStream());BoundedBytes tintBytes(64*1024);require(pipeDecoded(actualTint,&tintBytes,qpdf_dl_generalized));
        require(tokenizePs(tintBytes.bytes)==tokenizePs(expectedProgram));
        const auto tint=PdfFunction::load(actualTint);require(tint->type==4);
        require(tint->domain.size()==size_t(count)*2 && tint->range==std::vector<double>{0,1,0,1,0,1});
        for(int i=0;i<count;++i)require(tint->domain[size_t(i)*2]==0 && tint->domain[size_t(i)*2+1]==1);
        const auto fn=PdfFunction::load(shading.getKey("/Function"));
        const auto unitRange=[&](const std::vector<double>&r){if(r.empty())return true;if(r.size()!=size_t(count)*2)return false;for(int i=0;i<count;++i)if(r[2*i]!=0||r[2*i+1]!=1)return false;return true;};
        require(fn->type==3 && fn->domain==std::vector<double>{0,1} && fn->parts.size()>=1 && fn->parts.size()<=4096
            && fn->bounds.size()+1==fn->parts.size() && fn->encode.size()==2*fn->parts.size() && unitRange(fn->range));
        using Transform=std::unique_ptr<void,decltype(&cmsDeleteTransform)>;
        Transform transform(cmsCreateTransform(source->source,TYPE_RGB_DBL,colors.output->source,TYPE_CMYK_DBL,recipe.intent,
            cmsFLAGS_NOCACHE|(recipe.bpc?cmsFLAGS_BLACKPOINTCOMPENSATION:0)),cmsDeleteTransform);require(bool(transform));
        auto sorted=recipe.stops;std::stable_sort(sorted.begin(),sorted.end(),[](const auto&a,const auto&b){return a.offset<b.offset;});
        // Match the writer's complete source sampling topology. Merely
        // checking authored knots would accept a coarsened CMYK interpolation
        // which changes when the source recipe is exported again.
        QList<double> positions;const int extra=std::max(0,192-int(sorted.size()));
        for(int i=0;i+1<sorted.size();++i) {
            ImportBudget::checkpoint();const auto &a=sorted[i],&b=sorted[i+1];
            const int steps=1+int(std::floor(b.offset*extra))-int(std::floor(a.offset*extra));
            for(int j=0;j<steps;++j)positions.append((a.offset+(b.offset-a.offset)*double(j)/steps)/2);
        }
        positions.append(sorted.last().offset/2);
        if(positions.first()>0)positions.prepend(0);
        if(positions.last()<.5)positions.append(.5);
        positions.append(1);
        positions.erase(std::unique(positions.begin(),positions.end()),positions.end());
        require(positions.size()==qsizetype(fn->parts.size())+1);
        for(int i=1;i+1<positions.size();++i)require(std::abs(positions[i]-fn->bounds[size_t(i-1)])<=5e-9);
        const auto at=[&](double t,double middle) {
            int before=0;while(before+1<sorted.size() && sorted[before+1].offset<=middle)++before;
            const auto &a=sorted[before],&b=sorted[std::min(before+1,int(sorted.size())-1)];
            const double w=b.offset>a.offset?std::clamp((t-a.offset)/(b.offset-a.offset),0.,1.):0;
            QList<double> result;for(int c=0;c<3;++c)result.append(a.process[c]*(1-w)+b.process[c]*w);
            for(int c=0;c<recipe.inks.size();++c)result.append(a.inks[c]*(1-w)+b.inks[c]*w);return result;
        };
        const auto validate=[&](const std::vector<double> &values,const QList<double> &wanted) {
            require(values.size()==size_t(count) && std::all_of(values.cbegin(),values.cend(),unit));
            for(int c=0;c<3;++c)require(std::abs(values[count-3+c]-wanted[c])<=1e-6);
            for(int c=0;c<recipe.inks.size();++c)require(std::abs(values[4+c]-wanted[3+c])<=1e-6);
            // The recipe BPC controls source-to-press conversion; the PDF
            // graphics state separately controls its alternate-space preview.
            // Recover only when those previews also agree at every sample.
            PdfBlend::Components composite{values[count-3],values[count-2],values[count-1],0};
            for(int i=0;i<recipe.inks.size();++i)for(int c=0;c<3;++c)composite[c]*=1-values[4+i]*(1-recipe.inks[i].base[c]);
            const auto preview=converter.convert(composite,source->id,"rgb",recipe.intent,recipe.bpc);
            const auto actual=cs->color(values,activeIntent,activeBpc);require(actual.isValid());
            require(std::abs(actual.redF()-preview[0])<=2./65535 && std::abs(actual.greenF()-preview[1])<=2./65535 && std::abs(actual.blueF()-preview[2])<=2./65535);
            double rgb[3]={values[count-3],values[count-2],values[count-1]},cmyk[4];cmsDoTransform(transform.get(),rgb,cmyk,1);
            for(int c=0;c<4;++c)require(std::isfinite(cmyk[c]) && std::abs(values[c]-std::clamp(cmyk[c]/100.,0.,1.))<=5e-6);
        };
        for(size_t i=0;i<fn->parts.size();++i) {
            ImportBudget::checkpoint();const double left=i?fn->bounds[i-1]:0,right=i<fn->bounds.size()?fn->bounds[i]:1;
            require(unit(left)&&unit(right)&&right>left && fn->encode[2*i]==0 && fn->encode[2*i+1]==1);
            const auto &part=fn->parts[i];require(part && part->type==2 && part->n==1 && part->domain==std::vector<double>{0,1} && unitRange(part->range));
            validate(part->c0,at(2*left,left+right));validate(part->c1,at(2*right,left+right));
        }
        // Logical RGB also becomes the exact embedded sRGB ICC: its finite
        // tone curves are the saved PDF appearance, not an untagged identity.
        recipe.space=source->id;
        // Metadata cannot override the saved appearance. Recompute opaque
        // previews from validated process/spot components; coverage stays in
        // the original PDF mask or graphics state and is never applied twice.
        for(auto &stop:recipe.stops) {
            auto composite=stop.process;for(int i=0;i<recipe.inks.size();++i)for(int c=0;c<3;++c)composite[c]*=1-stop.inks[i]*(1-recipe.inks[i].base[c]);
            const auto rgb=converter.convert(composite,recipe.space,"rgb",recipe.intent,recipe.bpc);stop.color=QColor::fromRgbF(rgb[0],rgb[1],rgb[2],1);
        }
        require(PdfBlend::setInkGradient(paint,recipe,converter));gradient.source=paint.pdfSource;gradient.stops.clear();
        for(const auto &stop:paint.stops)gradient.stops.append({stop.offset,stop.color});return true;
    } catch(const std::exception &e) {
        // Budget failures and cancellation are sticky: never downgrade them
        // to an optional metadata warning.
        ImportBudget::checkpoint();
        colors.warn("pdf.source-ink-descriptor","changed",shading,QStringLiteral("Source RGB editing metadata was not used; original DeviceN inks remain. ")+QString::fromUtf8(e.what()));
        return false;
    }
}

bool shadingGradient(OH sh, OH resources, const QTransform &matrix, SvgBuilder::Gradient &g, QColor *average, PdfColors &colors, int intent, bool bpc) {
    OH d = sh.isStream() ? sh.getDict() : sh;
    if (!d.isDictionary()) return false;
    const int type = inum(d.getKey("/ShadingType"));
    auto cs = loadColorSpace(d.getKey("/ColorSpace"), resources, colors);
    const auto coords = numbers(d.getKey("/Coords"));
    const auto dom = numbers(d.getKey("/Domain"));
    const double t0 = dom.size() >= 2 ? dom[0] : 0, t1 = dom.size() >= 2 ? dom[1] : 1;
    OH ext = d.getKey("/Extend");
    g.extendStart = ext.isArray() && ext.getArrayNItems() >= 1 && ext.getArrayItem(0).isBool() && ext.getArrayItem(0).getBoolValue();
    g.extendEnd = ext.isArray() && ext.getArrayNItems() >= 2 && ext.getArrayItem(1).isBool() && ext.getArrayItem(1).getBoolValue();
    g.matrix = matrix;
    g.stops = shadingStops(d, cs, t0, t1, intent, bpc, &g.source);
    const bool recovered=t0==0 && t1==1 && g.extendStart && g.extendEnd
        && (type==2 || (type==3 && coords.size()>=6 && coords[2]<=coords[5]))
        && recoverSourceInk(d,resources,cs,colors,g,intent,bpc);
    if (average) {
        double r = 0, gg = 0, b = 0; int n = 0;
        for (const auto &s : g.stops) { r += s.second.redF(); gg += s.second.greenF(); b += s.second.blueF(); ++n; }
        *average = n ? QColor::fromRgbF(r / n, gg / n, b / n) : QColor(Qt::gray);
    }
    if (type == 2 && coords.size() >= 4) { g.radial = false; g.p0 = QPointF(coords[0], coords[1]); g.p1 = QPointF(coords[2], coords[3]); if(recovered)g.p1=(g.p0+g.p1)/2; return !g.stops.isEmpty(); }
    if (type == 3 && coords.size() >= 6) {
        g.radial = true; g.p0 = QPointF(coords[0], coords[1]); g.r0 = coords[2]; g.p1 = QPointF(coords[3], coords[4]); g.r1 = coords[5];
        if(recovered){g.p1=(g.p0+g.p1)/2;g.r1=(g.r0+g.r1)/2;}
        // SVG has one radius: the larger circle carries it, the smaller centre becomes the focus.
        if (g.r0 > g.r1) { std::swap(g.p0, g.p1); std::swap(g.r0, g.r1); std::reverse(g.stops.begin(), g.stops.end()); for (auto &s : g.stops) s.first = 1 - s.first; }
        return !g.stops.isEmpty();
    }
    return false;   // function-based and mesh shadings are not gradients
}

PdfMesh::Result readMesh(OH sh, OH resources, PdfColors &colors, const QTransform &toPage, int intent, bool bpc) {
    PdfMesh::Result result;
    if (!sh.isStream()) { result.error = "Mesh shading has no data stream"; return result; }
    OH d = sh.getDict();
    auto cs = loadColorSpace(d.getKey("/ColorSpace"), resources, colors);
    const bool hasFunction = !d.getKey("/Function").isNull();
    auto fn = hasFunction ? PdfFunction::load(d.getKey("/Function")) : nullptr;
    if (fn && fn->type == -1) { result.error = "Mesh colour function is unsupported"; return result; }
    PdfMesh::Parameters p;
    p.type = inum(d.getKey("/ShadingType")); p.coordinateBits = inum(d.getKey("/BitsPerCoordinate"));
    p.componentBits = inum(d.getKey("/BitsPerComponent")); p.flagBits = inum(d.getKey("/BitsPerFlag"));
    p.verticesPerRow = inum(d.getKey("/VerticesPerRow")); p.components = hasFunction ? 1 : cs->n;
    p.decode = numbers(d.getKey("/Decode")); p.toPage = toPage;
    try {
        BoundedBytes data(16LL*1024*1024);
        if (!pipeDecoded(sh, &data, qpdf_dl_generalized)) { result.error = "Mesh stream could not be decoded"; return result; }
        result = PdfMesh::decode(data.bytes, p, [&](const std::vector<double> &values) { return cs->color(fn ? fn->eval(values) : values, intent, bpc); });
        if (colors.meshCells + result.cells > 262144) { result.meshes.clear(); result.sourceComponents.clear(); result.cells = 0; result.error = "Page meshes exceed 262144 editable cells"; }
        colors.meshCells += result.cells;
    } catch (const std::exception &) { result.error = "Mesh stream is damaged or exceeds the 16 MiB decoding limit"; }
    return result;
}

// ── the content interpreter ──────────────────────────────────────────────

struct GState {
    QTransform ctm;
    std::shared_ptr<ColorSpace> fillCs, strokeCs;
    QColor fill = Qt::black, stroke = Qt::black;
    std::vector<double> fillValues{0}, strokeValues{0};
    int intent = INTENT_RELATIVE_COLORIMETRIC;
    bool blackPointCompensation = true;
    QString fillPattern, strokePattern;     // url(#…) when the colour space is Pattern
    // Pattern space is the page's, not the object's: a pattern set before a
    // later cm is resolved again against the transform in force when painted.
    QString fillPatternName, strokePatternName; QTransform fillPatternCtm, strokePatternCtm;
    qreal fillAlpha = 1, strokeAlpha = 1;
    QString blend;
    QString softMask;                        // frozen in drawing space at gs
    SvgBuilder::Stroke pen;
    std::vector<int> openGroups;              // clip/group tokens owned by this q-level
    std::optional<QRectF> clipBounds;         // conservative bounds in page space
    qreal fillTint = 1, strokeTint = 1;
    int overprintMode = 0;
    bool fillOverprint = false, strokeOverprint = false;
    bool alphaIsShape = false;
    // text state
    std::shared_ptr<Font> font;
    qreal fontSize = 0, charSpacing = 0, wordSpacing = 0, hscale = 1, leading = 0, rise = 0;
    int renderMode = 0;
};

class Interp final : public OH::ParserCallbacks {
public:
    Interp(SvgBuilder &b, QPDF &pdf, OH resources, const QTransform &base, const QRectF &pageBox, int depth, PdfColors &colors)
        : m_b(b), m_pdf(pdf), m_pageBox(pageBox), m_depth(depth), m_colors(colors) {
        m_res.push_back(resources);
        m_gs.ctm = base; m_patternBase = base;
        m_gs.fillCs = loadColorSpace(OH::newName("/DeviceGray"), resources, m_colors); m_gs.strokeCs = m_gs.fillCs;
        m_gs.fill = m_gs.stroke = m_gs.fillCs->color({0});
    }
    void setInitialColors(const QColor &fill, const QColor &stroke) {
        m_gs.fill=fill;m_gs.stroke=stroke;
        m_gs.fillCs=std::make_shared<ColorSpace>();m_gs.fillCs->kind=ColorSpace::RGB;m_gs.fillCs->n=3;m_gs.strokeCs=m_gs.fillCs;
        m_gs.fillValues={fill.redF(),fill.greenF(),fill.blueF()};m_gs.strokeValues={stroke.redF(),stroke.greenF(),stroke.blueF()};
    }
    void run(OH contents) {
        try {
            if (contents.isArray()) {
                // Concatenate bounded page segments, preserving operands split
                // across streams as required by the PDF content-stream model.
                QByteArray data;
                for (int i = 0; i < contents.getArrayNItems(); ++i) {
                    const auto part = streamBytes(contents.getArrayItem(i), qpdf_dl_generalized, true);
                    if (part.size() > 64LL*1024*1024-data.size()) throw std::runtime_error("PDF page content exceeds 64 MiB.");
                    data += part; data += '\n';
                }
                OH::parseContentStream(m_pdf.newStream(data.toStdString()), this);
            } else if (contents.isStream()) {
                OH decoded;
                const auto key = contents.getObjGen();
                const auto found = m_colors.contentStreams.find(key);
                if (contents.isIndirect() && found != m_colors.contentStreams.end()) decoded = found->second;
                else {
                    decoded = m_pdf.newStream(streamBytes(contents, qpdf_dl_generalized, true).toStdString());
                    if (contents.isIndirect()) m_colors.contentStreams.emplace(key, decoded);
                }
                OH::parseContentStream(decoded, this);
            }
        } catch (const std::exception &) { ImportBudget::checkpoint(); m_colors.warn("pdf.content-interrupted", "missing", contents, "A damaged or oversized content stream stopped interpretation; later artwork in this stream may be missing."); }
        ImportBudget::checkpoint();
        closeAll();
    }
    void runData(const QByteArray &data) {
        OH stream = m_pdf.newStream(data.toStdString());
        run(stream);
    }
    void handleObject(OH obj) override {
        ImportBudget::charge(ImportBudget::Operations, 1);
        if (m_ops.size() >= 65536) throw std::runtime_error("PDF operand stack exceeds its limit.");
        if (obj.isOperator()) {
            const QString op = QString::fromStdString(obj.getOperatorValue());
            if (op == "BI") m_inlineDictionary = OH::newDictionary();
            else if (op == "ID") {
                // QPDF delivers BI, key/value operands, ID, image bytes, EI.
                // Save the dictionary before clearing ID's operand stack.
                m_inlineDictionary = OH::newDictionary();
                for (size_t i = 0; i + 1 < m_ops.size(); i += 2)
                    if (m_ops[i].isName()) m_inlineDictionary.replaceKey(m_ops[i].getName(), m_ops[i + 1]);
            } else if (op == "EI") m_inlineDictionary = OH::newDictionary();
            else execute(op);
            m_ops.clear();
        }
        else if (obj.isInlineImage()) { inlineImage(obj); m_ops.clear(); }
        else m_ops.push_back(obj);
    }
    void handleEOF() override {}

private:
    SvgBuilder &m_b; QPDF &m_pdf; QRectF m_pageBox; int m_depth;
    PdfColors &m_colors;
    std::vector<OH> m_res, m_ops;
    OH m_inlineDictionary = OH::newDictionary();
    GState m_gs; std::vector<GState> m_stack;
    QTransform m_patternBase;
    QPainterPath m_path; QSet<int> m_closedContours; QPointF m_cur, m_start; bool m_pendingClip = false, m_pendingClipEvenOdd = false;
    QTransform m_tm, m_tlm; bool m_inText = false;
    QPainterPath m_textClip;
    bool m_textClipShown = false, m_textClipFailed = false;
    std::vector<int> m_markedGroups;   // ActualSpan: a span of ActualText, no group of its own
    static constexpr int ActualSpan = -2;
    // Inside a span of ActualText (PDF 32000-1 §14.9.4) its text replaces what
    // the glyphs would spell: the first show takes it, the rest only advance.
    QString m_actual; bool m_inActual = false, m_actualShown = false;
    QHash<QString, std::shared_ptr<Font>> m_fontCache;
    int m_type3Depth = 0;

    // Consecutive Tj runs on one baseline merge into one text object. A run in
    // another font, size, colour or tracking becomes a piece of it (a styled
    // run once read back); font, size, paint and spacing are the last piece's.
    struct Piece { int start; std::shared_ptr<Font> font; qreal size; QString paint; qreal spacing; QString print; bool plain = false; };
    // A right-to-left stretch inside a left-to-right line arrives a word (a
    // shaped item) at a time, left to right, each word's letters in reading
    // order; `left`/`right` bound it in the line's text space.
    struct Item { QString text; qreal left, right; QList<Piece> pieces; };
    struct Pending { bool active = false; QTransform start; QString text; std::shared_ptr<Font> font; qreal size = 0; QString paint; qreal alpha = 1, spacing = 0, advance = 0; QString print, mask, blend; struct Join { int at; qreal gap; }; QList<Join> joins; QList<Piece> pieces; int mode = 0; QList<Item> rtl; bool plain = false; qreal wordSpacing = 0; } m_pending;
    static bool sameStyle(const Piece &a, const Piece &b) { return a.font == b.font && std::abs(a.size - b.size) < 1e-6 && a.paint == b.paint && a.print == b.print; }
    Piece currentStyle() const { const auto &p = m_pending; return p.pieces.isEmpty() ? Piece{0, p.font, p.size, p.paint, p.spacing, p.print, p.plain} : p.pieces.last(); }
    // The pending text goes on in `style`: a new piece when that differs.
    void restyle(const Piece &style) {
        auto &p = m_pending;
        if (sameStyle(currentStyle(), style)) return;
        if (p.pieces.isEmpty()) p.pieces.append(currentStyle());
        p.pieces.append(style); p.pieces.last().start = int(p.text.size());
        p.font = style.font; p.size = style.size; p.paint = style.paint; p.spacing = style.spacing;
    }
    // A word space's width in a piece's style, as the text will lay it out.
    static qreal spaceAdvance(const Piece &p) {
        static thread_local QHash<QString, qreal> cache;
        const QString key = p.font->face.family + QLatin1Char('|') + QString::number(p.font->face.weight) + (p.font->face.italic ? QLatin1Char('i') : QLatin1Char('r'));
        auto it = cache.find(key);
        if (it == cache.end()) {
            TextData t; t.family = p.font->face.family; t.weight = p.font->face.weight; t.italic = p.font->face.italic; t.size = 1000;
            it = cache.insert(key, QFontMetricsF(t.font()).horizontalAdvance(QLatin1Char(' ')) / 1000);
        }
        return *it * p.size + p.spacing;
    }
    // Which of the styles around a word space its measured gap fits: a space
    // next to a fallback font is often the text's own font's.
    static int spaceStyle(const QList<Piece> &candidates, qreal gap) {
        int best = 0;
        for (int i = 1; i < candidates.size(); ++i) if (std::abs(spaceAdvance(candidates[i]) - gap) < std::abs(spaceAdvance(candidates[best]) - gap) - 0.01) best = i;
        return best;
    }
    static void appendStyled(Item &item, const QString &run, const Piece &style) {
        if (!sameStyle(item.pieces.last(), style)) { item.pieces.append(style); item.pieces.last().start = int(item.text.size()); }
        item.text += run;
    }
    // Joins the right-to-left stretch to the line in reading order (its
    // rightmost word first) when it sits where the line goes on and its words
    // sit a word space apart; otherwise the line and each word stand alone.
    bool settleRtl() {
        auto &p = m_pending;
        if (p.rtl.isEmpty()) return true;
        QList<Item> items = std::move(p.rtl); p.rtl.clear();
        std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return a.right > b.right; });
        const qreal em = std::max<qreal>(items.first().pieces.first().size, 0.01);
        qreal left = items.last().left, right = items.first().right;
        bool fits = true;
        for (qsizetype i = 0; i < items.size(); ++i) {
            left = std::min(left, items[i].left);
            const qreal gap = i ? items[i - 1].left - items[i].right : 0;
            fits &= gap > -0.35 * em && gap < 1.5 * em;
        }
        const qreal gap = left - p.advance;
        if (!fits || gap < -0.35 * em || gap > 1.5 * em) {
            const Pending line = p;
            flushText();
            for (const Item &item : std::as_const(items)) {
                const Piece &first = item.pieces.first();
                m_pending = Pending{true, QTransform::fromTranslate(item.left, 0) * line.start, item.text, first.font, first.size, first.paint, line.alpha, first.spacing, item.right - item.left, first.print, line.mask, line.blend, {}, {}, line.mode, {}, first.plain, line.wordSpacing};
                if (item.pieces.size() > 1) { const Piece &last = item.pieces.last(); m_pending.pieces = item.pieces; m_pending.font = last.font; m_pending.size = last.size; m_pending.paint = last.paint; m_pending.spacing = last.spacing; }
                flushText();
            }
            return false;
        }
        // A word space goes with the style its gap fits: the words' or the line's own.
        const auto space = [&](qreal g, const Piece &next) {
            if (g <= 0.25 * em || p.text.endsWith(QLatin1Char(' '))) return;
            const QList<Piece> options{currentStyle(), next, p.pieces.isEmpty() ? currentStyle() : p.pieces.first()};
            restyle(options[spaceStyle(options, g)]);
            p.text += QLatin1Char(' ');
        };
        for (qsizetype i = 0; i < items.size(); ++i) {
            if (!items[i].text.startsWith(QLatin1Char(' '))) space(i ? items[i - 1].left - items[i].right : gap, items[i].pieces.first());
            for (qsizetype k = 0; k < items[i].pieces.size(); ++k) {
                const int from = items[i].pieces[k].start, to = k + 1 < items[i].pieces.size() ? items[i].pieces[k + 1].start : int(items[i].text.size());
                restyle(items[i].pieces[k]);
                p.text += items[i].text.mid(from, to - from);
            }
        }
        p.advance = right;
        return true;
    }
    // Writers that position every glyph themselves leave out the space glyphs, so a
    // tracked line shows a gap at every letter. The usual gap is the tracking; only a
    // gap clearly wider than that is a word space.
    void resolveJoins() {
        auto &p = m_pending;
        const qreal em = std::max<qreal>(p.size, 0.01);
        int letters = 0; for (const QChar ch : std::as_const(p.text)) if (!ch.isSpace()) ++letters;
        qreal tracking = 0;
        if (letters >= 4 && p.joins.size() >= 0.8 * (letters - 1)) {
            QList<qreal> gaps; for (const auto &j : std::as_const(p.joins)) gaps.append(j.gap);
            std::sort(gaps.begin(), gaps.end());
            const qreal usual = gaps[gaps.size() / 2];
            // Evenly spread single letters with a word-space-sized gap may be real words.
            if (usual > 0.02 * em && (gaps.last() - usual > 0.16 * em || usual < 0.22 * em)) tracking = usual;
        }
        for (int i = p.joins.size() - 1; i >= 0; --i)
            if (p.joins[i].gap - tracking > 0.16 * em) {
                p.text.insert(p.joins[i].at, QLatin1Char(' '));
                // A word space at a change of style goes with the style its gap fits:
                // the piece before, the one after, or the text's own.
                const int at = p.joins[i].at;
                for (qsizetype k = p.pieces.size() - 1; k >= 1; --k) {
                    if (p.pieces[k].start > at) { ++p.pieces[k].start; continue; }
                    if (p.pieces[k].start < at) break;
                    const int fit = spaceStyle({p.pieces[k - 1], p.pieces[k], p.pieces[0]}, p.joins[i].gap - tracking);
                    if (fit == 2 && !sameStyle(p.pieces[0], p.pieces[k - 1])) { Piece own = p.pieces[0]; own.start = at; ++p.pieces[k].start; p.pieces.insert(k, own); }
                    else if (fit != 1) ++p.pieces[k].start;
                    break;
                }
            }
        p.spacing += tracking;
        for (Piece &piece : p.pieces) piece.spacing += tracking;
        p.joins.clear();
    }
    // Whether text reads right to left: its first strong letter (for
    // `last`, its last one) is Hebrew, Arabic or another right-to-left script.
    static QChar::Direction strong(const QString &text, bool last = false) {
        const QList<uint> points = text.toUcs4();
        for (qsizetype i = 0; i < points.size(); ++i) {
            const auto d = QChar::direction(points[last ? points.size() - 1 - i : i]);
            if (d == QChar::DirL || d == QChar::DirR) return d;
            if (d == QChar::DirAL) return QChar::DirR;
        }
        return QChar::DirON;
    }
    static bool rightToLeft(const QString &text, bool last = false) { return strong(text, last) == QChar::DirR; }
    static bool leftToRight(const QString &text) { return strong(text) == QChar::DirL; }
    // OmaVector's own PDFs set a right-to-left letter's marks before it, as
    // Poppler reads them (glyphRunActualText); in reading order again here.
    QString actualText(const QString &text) {
        const QList<uint> points = text.toUcs4();
        const auto rtl = [](uint u) { const auto d = QChar::direction(u); return d == QChar::DirR || d == QChar::DirAL; };
        if (points.size() < 2 || std::none_of(points.cbegin(), points.cend(), rtl) || std::all_of(points.cbegin(), points.cend(), rtl)
            || m_pdf.getTrailer().getKey("/Info").getKey("/Creator").getUTF8Value() != "OmaVector") return text;
        const QList<uint> reversed(points.crbegin(), points.crend());
        return QString::fromUcs4(reversed.constData(), reversed.size());
    }
    void flushText() {
        if (!m_pending.active || !settleRtl()) return;
        m_pending.active = false;
        resolveJoins();
        if (!m_pending.text.trimmed().isEmpty()) {
            const int group = m_pending.mask.isEmpty() && m_pending.blend.isEmpty() ? 0 : m_b.beginGroup({}, {}, 1, m_pending.blend, false, true, false, m_pending.mask);
            // Illustrator commonly writes Tf 1 and puts the actual point size
            // in Tm. Qt positions glyphs at 1/64 pixel precision, so laying out
            // that tiny font accumulates a visible error after the matrix scale.
            // Move an integer scale into the font and spacing instead. Restrict
            // this to size-one solid text: fractional font sizes and pattern
            // coordinate systems must not change as a side effect.
            qreal textScale = 1;
            if (m_pending.size == 1 && m_pending.paint.startsWith(QLatin1Char('#')) &&
                std::all_of(m_pending.pieces.cbegin(), m_pending.pieces.cend(), [](const Piece &p) { return p.size == 1 && p.paint.startsWith(QLatin1Char('#')); })) {
                const qreal scale = std::round(std::hypot(m_pending.start.m21(), m_pending.start.m22()));
                if (scale >= 2 && scale <= 100000) textScale = scale;
            }
            const QTransform matrix = QTransform::fromScale(1 / textScale, 1 / textScale) * m_pending.start;
            QString attributes = m_pending.print;
            if (m_pending.wordSpacing != 0) attributes += QStringLiteral(" word-spacing=\"%1\"").arg(SvgBuilder::number(m_pending.wordSpacing * textScale));
            if (m_pending.pieces.size() < 2) m_b.text(m_pending.text, matrix, m_pending.size * textScale, m_pending.font->face, m_pending.paint, m_pending.alpha, m_pending.spacing * textScale, attributes);
            else {
                QList<SvgBuilder::TextPiece> pieces;
                for (const Piece &piece : std::as_const(m_pending.pieces)) pieces.append({piece.start, piece.size * textScale, piece.font->face, piece.paint, piece.spacing * textScale});
                m_b.text(m_pending.text, matrix, pieces, m_pending.alpha, attributes);
            }
            m_b.endGroup(group);
        }
    }

    OH resource(const char *kind, const QString &n) {
        for (auto it = m_res.rbegin(); it != m_res.rend(); ++it) {
            if (!it->isDictionary()) continue;
            OH table = it->getKey(kind);
            if (table.isDictionary() && table.hasKey(n.toStdString())) return table.getKey(n.toStdString());
        }
        return OH::newNull();
    }
    OH resources() const { return m_res.empty() ? OH::newNull() : m_res.back(); }
    double n(size_t i) const { return i < m_ops.size() && m_ops[i].isNumber() ? m_ops[i].getNumericValue() : 0; }
    void registerSpot(std::shared_ptr<ColorSpace> cs) {
        if(!cs || m_colors.deviceMask)return;
        if(cs->kind==ColorSpace::Indexed) {registerSpot(cs->base);return;}
        if(!cs->deviceN.isEmpty()) {
            for(int channel=0;channel<cs->colorants.size();++channel) {
                const QString ink=cs->colorants[channel];
                if(ink=="None"||ink=="Cyan"||ink=="Magenta"||ink=="Yellow"||ink=="Black")continue;
                std::vector<double> values(size_t(cs->n),0);values[size_t(channel)]=1;
                const auto individual=cs->colorantSpaces.value(channel);
                const auto inkColor=[&](double tint){values[size_t(channel)]=tint;return individual?individual->color({tint},m_gs.intent,m_gs.blackPointCompensation):cs->color(values,m_gs.intent,m_gs.blackPointCompensation);};
                const QColor base(SvgBuilder::colorName(inkColor(1)));
                m_b.addSpot(ink,base);
                if(!m_colors.inkCurves.contains(ink)&&m_colors.inkCurves.size()<60) {
                    QList<QColor> samples;for(int i=0;i<=256;++i)samples.append(inkColor(i/256.));
                    m_b.addDefinitions(PdfBlend::inkDefinition(ink,base,samples));m_colors.inkCurves.insert(ink);
                }
            }
        }
        if(cs->spotName.isEmpty())return;
        const QColor base(SvgBuilder::colorName(cs->color({1},m_gs.intent,m_gs.blackPointCompensation)));
        m_b.addSpot(cs->spotName,base);m_colors.inkPreview=true;
        if(!m_colors.inkCurves.contains(cs->spotName) && m_colors.inkCurves.size()<60){
            QList<QColor> samples;for(int i=0;i<=256;++i)samples.append(cs->color({i/256.},m_gs.intent,m_gs.blackPointCompensation));
            const auto alternate = sourceColor(cs, {1});
            m_b.addDefinitions(PdfBlend::inkDefinition(cs->spotName,base,samples,
                PdfBlend::source(alternate.first, {alternate.second}, {base}, m_gs.intent, m_gs.blackPointCompensation)));
            m_colors.inkCurves.insert(cs->spotName);
        }
    }
    QString printFor(bool fill, bool sourcePaint=true) {
        const auto cs = fill ? m_gs.fillCs : m_gs.strokeCs;
        if(sourcePaint)registerSpot(cs);
        Paint p = Paint::solid(QColor(SvgBuilder::colorName(fill ? m_gs.fill : m_gs.stroke)));
        p.overprintMode = m_gs.overprintMode;
        p.overprint = fill ? m_gs.fillOverprint : m_gs.strokeOverprint;
        if(!m_colors.deviceMask && (p.overprint || (cs && !cs->spotName.isEmpty())))m_colors.inkPreview=true;
        if (cs && !cs->spotName.isEmpty()) {
            p.global = cs->spotName;
            // Match the document swatch's SVG precision so clipboard/global
            // colour reconciliation does not invalidate the source tint preview.
            p.color = QColor(SvgBuilder::colorName(cs->color({1}, m_gs.intent, m_gs.blackPointCompensation)));
            p.inkTint = fill ? m_gs.fillTint : m_gs.strokeTint;
            p.setInkPreview(fill ? m_gs.fill : m_gs.stroke);
            registerSpot(cs);
        }
        const QString data = p.printData();
        QString result=data.isEmpty()?QString():QStringLiteral(" omavector:%1-print=\"%2\"").arg(fill?"fill":"stroke",data);
        if(sourcePaint&&(fill?m_gs.fillPattern:m_gs.strokePattern).isEmpty()) {
            const auto src=sourceColor(cs,fill?m_gs.fillValues:m_gs.strokeValues);
            result+=QStringLiteral(" omavector:%1-source=\"%2\"").arg(fill?"fill":"stroke",retainDeviceN(cs,{fill?m_gs.fillValues:m_gs.strokeValues},PdfBlend::source(src.first,{src.second},{fill?m_gs.fill:m_gs.stroke},m_gs.intent,m_gs.blackPointCompensation)));
        }
        if(m_gs.alphaIsShape)result+=QStringLiteral(" omavector:pdf-alpha-shape=\"1\"");
        return result;
    }
    // A Pattern colour space whose pattern is missing or unsupported paints
    // nothing, as viewers do; its placeholder colour is not artwork.
    bool missingPattern(bool fill) const {
        const auto cs=fill?m_gs.fillCs:m_gs.strokeCs;
        return cs && cs->kind==ColorSpace::Pattern && (fill?m_gs.fillPattern:m_gs.strokePattern).isEmpty();
    }
    QString paintFor(bool fill) {
        const auto cs=fill?m_gs.fillCs:m_gs.strokeCs;if((cs&&cs->noPaint)||missingPattern(fill))return "none";
        if (!(fill ? m_gs.fillPatternName : m_gs.strokePatternName).isEmpty() && m_gs.ctm != (fill ? m_gs.fillPatternCtm : m_gs.strokePatternCtm)) resolvePattern(fill);
        if (fill && !m_gs.fillPattern.isEmpty()) return m_gs.fillPattern;
        if (!fill && !m_gs.strokePattern.isEmpty()) return m_gs.strokePattern;
        return SvgBuilder::colorName(fill ? m_gs.fill : m_gs.stroke);
    }
    void closeAll() {
        flushText();
        while (!m_stack.empty()) restore();
        for (auto it = m_gs.openGroups.rbegin(); it != m_gs.openGroups.rend(); ++it) m_b.endGroup(*it);
        m_gs.openGroups.clear();
        for (auto it = m_markedGroups.rbegin(); it != m_markedGroups.rend(); ++it) if (*it != ActualSpan) m_b.endGroup(*it);
        m_markedGroups.clear(); m_inActual = false;
    }
    void save() { m_stack.push_back(m_gs); m_gs.openGroups.clear(); }
    void restore() {
        if (m_stack.empty()) return;
        if (!m_gs.openGroups.empty()) flushText();
        for (auto it = m_gs.openGroups.rbegin(); it != m_gs.openGroups.rend(); ++it) m_b.endGroup(*it);
        m_gs = m_stack.back(); m_stack.pop_back();
    }
    QPainterPath takePath() { QPainterPath p = m_path; m_path = QPainterPath(); m_closedContours.clear(); return p; }
    void closePath() { if(m_path.elementCount()) { m_path.closeSubpath(); m_closedContours.insert(m_path.elementCount()-1); m_cur=m_start; } }

    void applyPendingClip(const QPainterPath &p) {
        if (!m_pendingClip) return;
        m_pendingClip = false;
        const QPainterPath pagePath=m_gs.ctm.map(p);
        const QRectF bounds=pagePath.controlPointRect();
        // A form often repeats the page rectangle as its BBox. If that
        // rectangle already contains the active clip, another wrapper has no
        // effect. Keep nonrectangular clips, even when their bounds coincide.
        bool rectangle=pagePath.elementCount()==5 && pagePath.elementAt(0).x==pagePath.elementAt(4).x
            && pagePath.elementAt(0).y==pagePath.elementAt(4).y;
        if(rectangle) {
            const auto a=pagePath.elementAt(0),b=pagePath.elementAt(1),c=pagePath.elementAt(2),d=pagePath.elementAt(3);
            rectangle=(a.x!=c.x || a.y!=c.y) && (b.x!=d.x || b.y!=d.y);
        }
        for(int i=0;i<4 && rectangle;++i) {
            const auto a=pagePath.elementAt(i),b=pagePath.elementAt(i+1);
            rectangle=(i==0 || a.type==QPainterPath::LineToElement) && b.type==QPainterPath::LineToElement
                && (a.x==bounds.left() || a.x==bounds.right()) && (a.y==bounds.top() || a.y==bounds.bottom())
                && ((a.x==b.x && a.y!=b.y) || (a.y==b.y && a.x!=b.x));
        }
        if(rectangle && m_gs.clipBounds && bounds.contains(*m_gs.clipBounds))return;
        m_gs.clipBounds=m_gs.clipBounds ? m_gs.clipBounds->intersected(bounds) : bounds;
        const QString id = m_b.addClip(p, m_gs.ctm, m_pendingClipEvenOdd);
        m_gs.openGroups.push_back(m_b.beginGroup(QString(), id));
    }
    void paint(bool fill, bool stroke, bool evenOdd) {
        const auto closed=m_closedContours;
        const QPainterPath p = takePath();
        paintPath(p, fill, stroke, evenOdd, closed);
        applyPendingClip(p);
    }
    void paintPath(const QPainterPath &p, bool fill, bool stroke, bool evenOdd, const QSet<int> &closed = {}) {
        fill=fill&&!missingPattern(true);stroke=stroke&&!missingPattern(false);
        // An ordinary opaque fill/stroke is one editable path. Splitting it
        // into a knockout group and two copies needlessly triples large
        // drawings and can exhaust the expanded-object budget on our own PDF.
        // Transparency, overprint and patterns still need the PDF compositor.
        const bool mergeable = m_gs.fillAlpha==1 && m_gs.strokeAlpha==1
            && m_gs.softMask.isEmpty() && m_gs.blend.isEmpty() && !m_gs.alphaIsShape
            && !m_gs.fillOverprint && !m_gs.strokeOverprint
            && m_gs.fillPattern.isEmpty() && m_gs.strokePattern.isEmpty()
            && (!m_gs.fillCs || (!m_gs.fillCs->noPaint && m_gs.fillCs->spotName.isEmpty()))
            && (!m_gs.strokeCs || (!m_gs.strokeCs->noPaint && m_gs.strokeCs->spotName.isEmpty()));
        if (fill && stroke && !p.isEmpty() && mergeable) {
            m_b.fillStrokePath(p,m_gs.ctm,paintFor(true),evenOdd,paintFor(false),m_gs.pen,1,{},printFor(true)+printFor(false),closed);
            return;
        }
        const auto saved=m_gs;
        int combined=0;
        if(fill && stroke && !p.isEmpty()){
            const bool compatible=m_gs.strokeOverprint && m_gs.fillAlpha==m_gs.strokeAlpha;
            combined=m_b.beginGroup({}, {}, compatible?m_gs.fillAlpha:1, compatible?m_gs.blend:QString(), false,true,false,m_gs.softMask,false,
                QStringLiteral(" omavector:pdf-group=\"%1\"").arg(PdfBlend::group({},false,!compatible)));
            m_gs.softMask.clear();
            if(compatible){m_gs.fillAlpha=m_gs.strokeAlpha=1;m_gs.blend.clear();}
        }
        if (fill && !p.isEmpty()) {
            const int group = maskedObject();
            m_b.fillPath(p, m_gs.ctm, paintFor(true), evenOdd, m_gs.fillAlpha, {}, printFor(true), closed, mergeable);
            m_b.endGroup(group);
        }
        if (stroke && !p.isEmpty()) {
            const int group = maskedObject();
            m_b.strokePath(p, m_gs.ctm, paintFor(false), m_gs.pen, m_gs.strokeAlpha, {}, printFor(false), closed, mergeable);
            m_b.endGroup(group);
        }
        m_b.endGroup(combined);m_gs=saved;
    }
    int maskedObject() { return m_gs.softMask.isEmpty() && m_gs.blend.isEmpty() ? 0 : m_b.beginGroup({}, {}, 1, m_gs.blend, false, true, false, m_gs.softMask); }

    void setColor(bool fill, const std::vector<double> &v) {
        auto &cs = fill ? m_gs.fillCs : m_gs.strokeCs;
        auto &pattern = fill ? m_gs.fillPattern : m_gs.strokePattern;
        pattern.clear();
        (fill ? m_gs.fillTint : m_gs.strokeTint) = v.empty() ? 1 : std::clamp(v[0], 0.0, 1.0);
        (fill ? m_gs.fillValues : m_gs.strokeValues) = v;
        (fill ? m_gs.fill : m_gs.stroke) = cs ? cs->color(v, m_gs.intent, m_gs.blackPointCompensation) : Qt::black;
    }
    void setColorSpace(bool fill, OH csObj) {
        auto cs = loadColorSpace(csObj, resources(), m_colors);
        (fill ? m_gs.fillCs : m_gs.strokeCs) = cs;
        (fill ? m_gs.fillPattern : m_gs.strokePattern).clear();
        (fill ? m_gs.fillPatternName : m_gs.strokePatternName).clear();
        setColor(fill, cs->initial());
    }
    void setPattern(bool fill) {
        // scn/SCN with a name: the last operand names a pattern resource.
        if (m_ops.empty() || !m_ops.back().isName()) return;
        (fill ? m_gs.fillPatternName : m_gs.strokePatternName) = name(m_ops.back());
        resolvePattern(fill);
    }
    void resolvePattern(bool fill) {
        (fill ? m_gs.fillPatternCtm : m_gs.strokePatternCtm) = m_gs.ctm;
        OH pat = resource("/Pattern", fill ? m_gs.fillPatternName : m_gs.strokePatternName);
        OH d = pat.isStream() ? pat.getDict() : pat;
        auto &target = fill ? m_gs.fillPattern : m_gs.strokePattern;
        target.clear();
        if (!d.isDictionary()) { m_colors.warn("pdf.pattern-missing", "missing", pat, "A missing pattern was not painted."); return; }
        const QTransform matrix = matrixOf(d.getKey("/Matrix")) * m_patternBase;
        const int ptype = inum(d.getKey("/PatternType"));
        if (ptype == 2) {
            OH shading = d.getKey("/Shading"), sd = shading.isStream() ? shading.getDict() : shading;
            const int type = sd.isDictionary() ? inum(sd.getKey("/ShadingType")) : 0;
            if (type >= 4 && type <= 7) {
                SvgBuilder cell = m_b.child();
                bool invertible = false; const QTransform inverse = matrix.inverted(&invertible);
                if (!invertible) { m_colors.warn("pdf.mesh-omitted", "missing", shading, "A mesh pattern with a singular transform was omitted."); target = "none"; return; }
                const QRectF area = inverse.mapRect(m_pageBox).adjusted(-1,-1,1,1);
                OH background = sd.getKey("/Background");
                if (background.isArray()) { auto cs = loadColorSpace(sd.getKey("/ColorSpace"), resources(), m_colors); QPainterPath p; p.addRect(area); cell.fillPath(p, {}, SvgBuilder::colorName(cs->color(numbers(background), m_gs.intent, m_gs.blackPointCompensation)), false, 1); }
                if (meshShading(shading, cell, {}, matrix, 1, {})) {
                    // addPattern maps the cell's source coordinates through
                    // its viewBox; a second origin shift displaces the mesh.
                    target = m_b.addPattern(cell.fragment(), cell.defs(), area, matrix * m_gs.ctm.inverted());
                }
                else target = "none";
                return;
            }
            SvgBuilder::Gradient g; QColor avg;
            // PDF shadings interpolate in their (encoded) colour space; saying so keeps
            // the writers from resampling them as linear-light ramps.
            if (shadingGradient(d.getKey("/Shading"), resources(), matrix * m_gs.ctm.inverted(), g, &avg, m_colors, m_gs.intent, m_gs.blackPointCompensation)) { g.encoded = true; target = m_b.addGradient(g); }
            else { (fill ? m_gs.fill : m_gs.stroke) = avg; target = SvgBuilder::colorName(avg); m_colors.warn("pdf.pattern-shading", "changed", pat, "An unsupported shading pattern was replaced with a flat colour."); }
        } else if (ptype == 1 && pat.isStream() && m_depth < 6) {
            // A tiling pattern: its cell drawn by a nested interpreter into a pattern element.
            const QRectF bbox = rectOf(d.getKey("/BBox"));
            const double xs = num(d.getKey("/XStep"), bbox.width()), ys = num(d.getKey("/YStep"), bbox.height());
            SvgBuilder cell = m_b.child();
            Interp inner(cell, m_pdf, d.getKey("/Resources").isDictionary() ? d.getKey("/Resources") : resources(), QTransform(), bbox, m_depth + 1, m_colors);
            inner.m_gs.intent = m_gs.intent; inner.m_gs.blackPointCompensation = m_gs.blackPointCompensation;
            // An uncoloured pattern (PaintType 2) takes the colour given with the operands.
            if (inum(d.getKey("/PaintType"), 1) == 2) {
                std::vector<double> comps; for (size_t i = 0; i + 1 < m_ops.size(); ++i) comps.push_back(n(i));
                auto &cs = fill ? m_gs.fillCs : m_gs.strokeCs;
                const QColor c = cs && cs->base ? cs->base->color(comps, m_gs.intent, m_gs.blackPointCompensation) : QColor(Qt::black);
                inner.setInitialColors(c, c);
            }
            inner.run(pat);
            target = m_b.addPattern(cell.fragment(), cell.defs(), QRectF(bbox.x(), bbox.y(), xs > 0 ? xs : bbox.width(), ys > 0 ? ys : bbox.height()), matrix * m_gs.ctm.inverted());
        } else m_colors.warn("pdf.pattern-missing", "missing", pat, "An unsupported or too deeply nested pattern was not painted.");
    }

    void loadProgram(Font &font) {
        if (font.programTried) return;
        font.programTried = true;
        OH stream = font.embeddedFont;
        if (!stream.isStream()) return;
        const bool shared = stream.isIndirect();
        if (shared) {
            const auto found = m_colors.loadedFontPrograms.find(stream.getObjGen());
            if (found != m_colors.loadedFontPrograms.end()) { font.program = found->second; return; }
        }
        if (m_colors.fontPrograms >= 64 || m_colors.fontBytes >= 64*1024*1024) {
            m_colors.warn("pdf.font-limit", "changed", font.fontObject, "Embedded font recovery exceeded its page limit.");
            return;
        }
        try {
            ++m_colors.fontPrograms;
            BoundedBytes bytes(std::min<qsizetype>(16*1024*1024, 64*1024*1024-m_colors.fontBytes));
            if (!pipeDecoded(stream, &bytes, qpdf_dl_generalized))
                throw std::runtime_error("Undecodable font");
            m_colors.fontBytes += bytes.bytes.size();
            auto program = std::make_shared<PdfFontProgram>(bytes.bytes);
            if (program->valid()) font.program = program;
            else m_colors.warn("pdf.font-program", "changed", font.fontObject, "The embedded font program could not be read for character or outline recovery.");
        } catch (const std::exception &) {
            m_colors.warn("pdf.font-limit", "changed", font.fontObject, "The embedded font program is damaged or exceeds its decoding limit.");
        }
        if (shared) m_colors.loadedFontPrograms[stream.getObjGen()] = font.program;
    }
    std::shared_ptr<Font> loadFont(OH fd, const QString &key) {
        if (auto it = m_fontCache.constFind(key); it != m_fontCache.constEnd()) return *it;
        auto f = std::make_shared<Font>();
        f->fontObject = fd;
        f->embeddedFont = OH::newNull();
        f->location = key.section(QLatin1Char('@'), 0, 0).left(128) + (fd.isIndirect() ? QStringLiteral(" (PDF object %1)").arg(fd.getObjectID()) : QString());
        m_fontCache.insert(key, f);
        if (!fd.isDictionary()) { f->face.family = QStringLiteral("sans-serif"); return f; }
        const QString subtype = name(fd.getKey("/Subtype"));
        OH desc = fd.getKey("/FontDescriptor");
        OH cidFont;
        if (subtype == QLatin1String("/Type0")) {
            f->type0 = true;
            OH descendants = fd.getKey("/DescendantFonts");
            if (descendants.isArray() && descendants.getArrayNItems() > 0) cidFont = descendants.getArrayItem(0);
            if (cidFont.isDictionary()) desc = cidFont.getKey("/FontDescriptor");
            const QString enc = name(fd.getKey("/Encoding"));
            f->identity = enc.isEmpty() || enc.startsWith(QLatin1String("/Identity"));
            f->encoding=readCMap(fd.getKey("/Encoding"));
            if(f->encoding.incomplete)m_colors.warn("pdf.text-encoding","changed",fd,"The CID encoding exceeded its bounded parsing work; only the recovered mappings are retained.");
            if(f->encoding.spaces.isEmpty()){f->encoding.spaces.append({0,65535,2});f->encoding.identity=f->identity;m_colors.warn("pdf.text-encoding","changed",fd,"The CID font encoding could not be fully read; unmapped codes are reported.");}
            if(cidFont.isDictionary())f->collection=collectionUnicode(cidFont);
            if(cidFont.isDictionary()&&cidFont.getKey("/CIDToGIDMap").isStream())try{BoundedBytes bytes(131072);if(pipeDecoded(cidFont.getKey("/CIDToGIDMap"), &bytes, qpdf_dl_generalized))f->cidToGid=bytes.bytes;}catch(const std::exception&){m_colors.warn("pdf.font-map","changed",fd,"The CID-to-glyph map is damaged or exceeds 65,536 entries.");}
        }
        if (desc.isDictionary()) {
            f->embeddedFont = desc.getKey("/FontFile2");
            if (!f->embeddedFont.isStream()) f->embeddedFont = desc.getKey("/FontFile3");
            if (!f->embeddedFont.isStream()) f->embeddedFont = desc.getKey("/FontFile");
        }
        if (f->type0) loadProgram(*f);
        const int flags = desc.isDictionary() ? inum(desc.getKey("/Flags")) : 0;
        f->symbolic = (flags & 4) && !(flags & 32);
        f->face = faceFromName(name(fd.getKey("/BaseFont")).mid(1), flags, desc.isDictionary() ? num(desc.getKey("/StemV")) : 0, desc.isDictionary() ? num(desc.getKey("/FontWeight")) : 0);
        if(f->program&&!f->program->familyName().isEmpty())f->face.family=f->program->familyName();
        if (desc.isDictionary() && desc.getKey("/MissingWidth").isNumber()) f->defaultWidth = num(desc.getKey("/MissingWidth")) / 1000.0;
        // Widths
        if (f->type0 && cidFont.isDictionary()) {
            f->defaultWidth = num(cidFont.getKey("/DW"), 1000) / 1000.0;
            OH w = cidFont.getKey("/W");
            if (w.isArray()) {
                int i = 0, widthWork=131072;
                while (i < w.getArrayNItems() && widthWork>0) {
                    const int c = inum(w.getArrayItem(i));
                    if (i + 1 < w.getArrayNItems() && w.getArrayItem(i + 1).isArray()) {
                        OH arr = w.getArrayItem(i + 1);
                        for (int k = 0; k < arr.getArrayNItems() && --widthWork>=0 && c>=0 && qint64(c)+k<=65535; ++k) f->widths[c + k] = num(arr.getArrayItem(k)) / 1000.0;
                        i += 2;
                    } else if (i + 2 < w.getArrayNItems()) {
                        const int c2 = inum(w.getArrayItem(i + 1)); const double wd = num(w.getArrayItem(i + 2)) / 1000.0;
                        if (c>=0 && c2>=c && c2<=65535) for (int k=c; k<=c2 && --widthWork>=0; ++k) f->widths[k]=wd;
                        i += 3;
                    } else break;
                }
                if(widthWork<=0)m_colors.warn("pdf.font-widths","changed",fd,"The CID width map exceeded its work limit; remaining glyphs use the default advance.");
            }
        } else {
            const int first = std::clamp(inum(fd.getKey("/FirstChar")), 0, 65535);
            OH widths = fd.getKey("/Widths");
            if (widths.isArray()) {
                for (int i = 0; i < widths.getArrayNItems(); ++i) if (widths.getArrayItem(i).isNumber()) f->widths[first + i] = num(widths.getArrayItem(i)) / 1000.0;
            } else {
                // Standard 14 fonts carry no widths; an average serves the layout.
                f->defaultWidth = f->face.family.contains(QLatin1String("Courier")) ? 0.6 : 0.5;
                f->widths[32] = f->face.family.contains(QLatin1String("Courier")) ? 0.6 : 0.278;
            }
        }
        if(f->type0 && f->encoding.vertical && cidFont.isDictionary()) {
            bool invalid=false;int work=131072;
            const auto metric=[&](OH o,double &out){if(!o.isNumber())return false;const double v=num(o);if(!std::isfinite(v)||std::abs(v)>1000000)return false;out=v/1000;return true;};
            OH defaults=cidFont.getKey("/DW2");
            if(!defaults.isNull()){
                double y=.88,w=-1;
                if(defaults.isArray() && defaults.getArrayNItems()==2 && metric(defaults.getArrayItem(0),y) && metric(defaults.getArrayItem(1),w)){f->defaultVerticalY=y;f->defaultVerticalAdvance=w;}else invalid=true;
            }
            OH widths=cidFont.getKey("/W2");
            const auto cidValue=[](OH o){return o.isInteger()&&num(o)>=0&&num(o)<=65535?inum(o):-1;};
            if(widths.isArray())for(int i=0;i<widths.getArrayNItems() && work>0;){
                --work;const int first=cidValue(widths.getArrayItem(i++));
                if(first<0 || i>=widths.getArrayNItems()){invalid=true;break;}
                OH next=widths.getArrayItem(i++);
                if(next.isArray()){
                    if(next.getArrayNItems()%3)invalid=true;
                    for(int j=0;j+2<next.getArrayNItems() && work>0;j+=3){
                        --work;Font::Vertical v;const qint64 cid=qint64(first)+j/3;
                        if(cid<=65535 && metric(next.getArrayItem(j),v.advance) && metric(next.getArrayItem(j+1),v.x) && metric(next.getArrayItem(j+2),v.y))f->verticalWidths[int(cid)]=v;else invalid=true;
                    }
                } else {
                    const int last=cidValue(next);Font::Vertical v;
                    if(last<first || i+2>=widths.getArrayNItems() || !metric(widths.getArrayItem(i),v.advance) || !metric(widths.getArrayItem(i+1),v.x) || !metric(widths.getArrayItem(i+2),v.y)){invalid=true;break;}
                    i+=3;for(int cid=first;cid<=last && work>0;++cid,--work)f->verticalWidths[cid]=v;
                }
            }else if(!widths.isNull())invalid=true;
            if(invalid || work<=0)m_colors.warn("pdf.text-vertical-metrics","changed",fd,"Damaged or over-limit vertical CID metrics use the valid DW2/W2 values and default advances for remaining glyphs.");
        }
        // Encoding for simple fonts
        if (!f->type0) {
            OH enc = fd.getKey("/Encoding");
            OH baseEnc = enc.isName() ? enc : (enc.isDictionary() ? enc.getKey("/BaseEncoding") : OH::newNull());
            const QString be = name(baseEnc);
            f->builtinEncoding = be.isEmpty();
            if (be == QLatin1String("/WinAnsiEncoding")) f->baseEncoding = 1;
            else if (be == QLatin1String("/MacRomanEncoding")) f->baseEncoding = 2;
            else if (!f->symbolic && be.isEmpty()) f->baseEncoding = 0;
            if (enc.isDictionary()) {
                OH diff = enc.getKey("/Differences");
                if (diff.isArray()) {
                    int code = 0;
                    for (int i = 0; i < diff.getArrayNItems(); ++i) {
                        OH item = diff.getArrayItem(i);
                        if (item.isNumber()) code = toInt(item.getNumericValue());
                        else if (item.isName()) { const QString g = name(item).mid(1); f->glyphNames[code] = g; const QString u = glyphToUnicode(g); if (!u.isEmpty()) f->unicode[code] = u; if (code < INT_MAX) ++code; }
                    }
                }
            }
            if (subtype == QLatin1String("/Type3")) {
                f->type3 = true;
                f->fontMatrix = matrixOf(fd.getKey("/FontMatrix"), QTransform(0.001, 0, 0, 0.001, 0, 0));
                f->charProcs = fd.getKey("/CharProcs");
                f->t3Resources = fd.getKey("/Resources");
                // Type 3 widths are in glyph space. An advance is a vector:
                // the FontMatrix translation must not be added to it.
                const int first = std::clamp(inum(fd.getKey("/FirstChar")), 0, 65535);
                OH widths = fd.getKey("/Widths");
                f->widths.clear();
                if (widths.isArray()) for (int i = 0; i < widths.getArrayNItems(); ++i) f->widths[first + i] = num(widths.getArrayItem(i)) * f->fontMatrix.m11();
                f->defaultWidth = 0;
            }
        }
        f->encodingUnicode = f->unicode;
        // ToUnicode wins for text extraction; glyph selection uses the font encoding.
        OH tu = fd.getKey("/ToUnicode");
        if (tu.isStream()) {try{BoundedBytes data(4*1024*1024);if(pipeDecoded(tu, &data, qpdf_dl_generalized)){std::map<int,QString> map;parseToUnicode(data.bytes,map);for(auto &kv:map)f->unicode[kv.first]=kv.second;}}catch(const std::exception&){m_colors.warn("pdf.font-map","changed",fd,"The ToUnicode map is damaged or exceeds its decoding limit.");}}
        return f;
    }

    QPainterPath clippingGlyph(Font &font, int code) {
        loadProgram(font);
        if (font.program) {
            QString glyphName;
            if (auto it = font.glyphNames.find(code); it != font.glyphNames.end()) glyphName = it->second;
            const int glyph = font.type0 ? font.glyph(code) : font.program->glyphForSimple(
                code, glyphName, font.encodedText(code), font.symbolic, font.builtinEncoding);
            if (glyph >= 0) return font.program->outline(glyph, true);
        }
        // Freeze a local substitute's shape into the clip so later font changes
        // cannot silently change what artwork is visible after saving/reopening.
        m_colors.warn("pdf.text-clip-font", "changed", font.fontObject,
                      "A text clipping glyph used an installed substitute because its embedded outline could not be recovered.");
        if (!font.substitute.isValid()) {
            QFont face(font.face.family);
            face.setPixelSize(1000);
            face.setWeight(QFont::Weight(std::clamp(font.face.weight, 1, 1000)));
            face.setItalic(font.face.italic);
            face.setHintingPreference(QFont::PreferNoHinting);
            font.substitute = QRawFont::fromFont(face);
        }
        const QString text = font.type0 ? font.glyphFor(code) : font.encodedText(code);
        const auto glyphs = font.substitute.glyphIndexesForString(text);
        if (text.isEmpty() || glyphs.isEmpty() || std::any_of(glyphs.cbegin(), glyphs.cend(), [](quint32 g) { return g == 0; })) {
            m_colors.warn("pdf.text-clip-missing", "missing", font.fontObject,
                          "A text clipping glyph had no recoverable outline; artwork restricted to that glyph is missing.");
            return {};
        }
        QPainterPath path;
        const auto advances = font.substitute.advancesForGlyphIndexes(glyphs);
        QPointF origin;
        for (qsizetype i = 0; i < glyphs.size(); ++i) {
            path.addPath(QTransform::fromTranslate(origin.x(), origin.y()).map(font.substitute.pathForGlyph(glyphs[i])));
            origin += advances.value(i);
        }
        return QTransform::fromScale(.001, -.001).map(path);
    }
    void finishTextClip() {
        if (m_textClipShown) {
            flushText();
            // Glyphs are collected in page space, across all showing operators.
            // ET intersects their combined nonzero fill with the existing clip.
            const auto id = m_b.addClip(m_textClipFailed ? QPainterPath() : m_textClip, {}, false);
            m_gs.openGroups.push_back(m_b.beginGroup({}, id));
        }
        m_textClip = QPainterPath();
        m_textClipShown = m_textClipFailed = false;
    }
    void showClippingText(const QByteArray &bytes) {
        flushText();
        Font &font = *m_gs.font;
        const bool vertical = font.type0 && font.encoding.vertical;
        for (int offset = 0; offset < bytes.size();) {
            const int begin = offset;
            const int code = font.type0 ? int(font.encoding.next(bytes, offset)) : uchar(bytes[offset++]);
            const auto metric = font.vertical(font.cid(code));
            const double x = vertical ? -metric.x*m_gs.fontSize*m_gs.hscale : 0;
            const double y = m_gs.rise - (vertical ? metric.y*m_gs.fontSize : 0);
            const QTransform glyphTransform(m_gs.fontSize*m_gs.hscale, 0, 0, m_gs.fontSize, x, y);
            const auto outline = m_textClipFailed ? QPainterPath() : clippingGlyph(font, code);
            const auto path = (glyphTransform*m_tm).map(outline);
            if (m_inText) {
                m_textClipShown = true;
                const auto pagePath = m_gs.ctm.map(path);
                const auto bounds = pagePath.boundingRect();
                if (!m_textClipFailed && (pagePath.elementCount() > 262144-m_textClip.elementCount()
                    || pagePath.elementCount() > 1048576-m_colors.textClipElements
                    || !std::isfinite(bounds.x()) || !std::isfinite(bounds.y())
                    || !std::isfinite(bounds.width()) || !std::isfinite(bounds.height()))) {
                    m_textClipFailed = true;
                    m_textClip = QPainterPath();
                    m_colors.warn("pdf.text-clip-limit", "missing", font.fontObject,
                                  "A text clipping object exceeded its geometry limit or had an invalid transform; its clipped artwork was omitted.");
                }
                if (!m_textClipFailed) {
                    m_textClip.addPath(pagePath);
                    m_colors.textClipElements += pagePath.elementCount();
                }
            }
            if (!m_textClipFailed && m_gs.renderMode != 7)
                paintPath(path, m_gs.renderMode != 5, m_gs.renderMode == 5 || m_gs.renderMode == 6, false);
            const double word = offset-begin == 1 && code == 32 ? m_gs.wordSpacing : 0;
            const double advance = (vertical ? metric.advance : font.width(font.cid(code)))*m_gs.fontSize + m_gs.charSpacing + word;
            m_tm = QTransform::fromTranslate(vertical ? 0 : advance*m_gs.hscale, vertical ? advance : 0)*m_tm;
        }
        if (!bytes.isEmpty()) m_colors.warn("pdf.text-clip-outlined", "changed", font.fontObject,
                                          "Text used for clipping was retained as editable glyph outlines.");
    }
    void showVerticalText(const QByteArray &bytes) {
        flushText();const Font &font=*m_gs.font;
        for(int offset=0;offset<bytes.size();){
            const int begin=offset;const int code=int(font.encoding.next(bytes,offset));
            const auto metric=font.vertical(font.cid(code));
            const double x=-metric.x*m_gs.fontSize*m_gs.hscale,y=-metric.y*m_gs.fontSize+m_gs.rise;
            const QTransform local(m_gs.hscale,0,0,1,x,y);
            QString text=font.glyphFor(code);
            const auto outline=font.program?font.program->outline(font.glyph(code)):QPainterPath();
            const bool paths=!outline.isEmpty() && (text.isEmpty() || m_gs.renderMode==1 || m_gs.renderMode==2 || m_gs.renderMode==5 || m_gs.renderMode==6);
            if(m_gs.renderMode!=3 && m_gs.renderMode!=7){
                const int group=maskedObject();
                if(paths){
                    const auto path=(QTransform::fromScale(m_gs.fontSize,m_gs.fontSize)*local*m_tm).map(outline);
                    if(m_gs.renderMode!=1 && m_gs.renderMode!=5)m_b.fillPath(path,m_gs.ctm,paintFor(true),false,m_gs.fillAlpha,{},printFor(true));
                    if(m_gs.renderMode==1 || m_gs.renderMode==2 || m_gs.renderMode==5 || m_gs.renderMode==6)m_b.strokePath(path,m_gs.ctm,paintFor(false),m_gs.pen,m_gs.strokeAlpha,{},printFor(false));
                    m_colors.warn("pdf.text-outlined","changed",OH::newNull(),"Vertical CID glyphs were retained as editable outlines to preserve embedded geometry.");
                }else{
                    if(text.isEmpty()){text=QString(QChar(0xfffd));m_colors.warn("pdf.text-unmapped","changed",OH::newNull(),"A vertical CID character without a Unicode mapping was replaced with �.");}
                    else m_colors.warn("pdf.text-font","changed",OH::newNull(),"Vertical CID text keeps its PDF glyph positions and uses installed fonts; font substitution can change its appearance.");
                    QString attributes=printFor(true);
                    if(m_gs.renderMode==1 || m_gs.renderMode==2 || m_gs.renderMode==5 || m_gs.renderMode==6){
                        QString strokePrint=printFor(false);strokePrint.remove(QStringLiteral(" omavector:pdf-alpha-shape=\"1\""));
                        attributes+=QStringLiteral(" stroke=\"%1\" stroke-width=\"%2\" stroke-opacity=\"%3\"").arg(paintFor(false),SvgBuilder::number(m_gs.pen.width),SvgBuilder::number(m_gs.strokeAlpha))+strokePrint;
                    }
                    m_b.text(text,local*m_tm*m_gs.ctm,m_gs.fontSize,font.face,(m_gs.renderMode==1||m_gs.renderMode==5)?QString("none"):paintFor(true),m_gs.fillAlpha,0,attributes);
                }
                m_b.endGroup(group);
            }
            const double word=offset-begin==1 && code==32?m_gs.wordSpacing:0;
            const double advance=metric.advance*m_gs.fontSize+m_gs.charSpacing+word;
            m_tm=QTransform::fromTranslate(0,advance)*m_tm;
        }
    }
    void showText(const QByteArray &bytes) {
        if (!m_gs.font) { OH any = OH::newNull(); m_gs.font = loadFont(any, QStringLiteral("?")); m_gs.fontSize = std::max<qreal>(m_gs.fontSize, 1); }
        Font &f = *m_gs.font;
        if (!f.type3 && m_gs.renderMode >= 4 && m_gs.renderMode <= 7) { showClippingText(bytes); return; }
        if(f.type0 && f.encoding.vertical){showVerticalText(bytes);return;}
        const bool twoByte = f.type0;
        QString run;
        // The run's origin and advance in text space.
        const QTransform start = QTransform(m_gs.hscale, 0, 0, 1, 0, m_gs.rise) * m_tm * m_gs.ctm;
        double advance = 0;
        QList<int> codes;for(int i=0;i<bytes.size();){codes.append(twoByte?int(f.encoding.next(bytes,i)):uchar(bytes[i++]));}
        const bool actual = m_inActual && !f.type3;
        // A recoverable Unicode string does not make a missing local face safe
        // to substitute. Preserve the embedded geometry, without installing the
        // document's font or depending on it after save/reopen.
        if (!twoByte && !f.type3 && !f.missingSimpleFace.has_value()) {
            f.missingSimpleFace = !QFontDatabase::hasFamily(f.face.family);
            if (*f.missingSimpleFace && f.embeddedFont.isStream()) {
                loadProgram(f);
                if (f.program && QFontDatabase::hasFamily(f.program->familyName())) {
                    f.face.family = f.program->familyName();
                    f.missingSimpleFace = false;
                }
            }
        }
        const auto simpleGlyph = [&](int code) {
            const auto named = f.glyphNames.find(code);
            return f.program->glyphForSimple(code, named == f.glyphNames.end() ? QString() : named->second,
                                            f.encodedText(code), f.symbolic, f.builtinEncoding);
        };
        const bool missingSimple = !twoByte && !f.type3 && !actual && f.missingSimpleFace.value_or(false);
        const bool simpleOutlines = missingSimple && f.program
            && std::all_of(codes.cbegin(), codes.cend(), [&](int code) { return simpleGlyph(code) >= 0; });
        bool outlined=false;
        if(twoByte&&f.program&&!actual)for(int code:codes)if(f.glyphFor(code).isEmpty()&&!f.program->outline(f.glyph(code)).isEmpty()){outlined=true;break;}
        if(outlined){flushText();m_colors.warn("pdf.text-outlined","changed",OH::newNull(),"CID text without a reliable Unicode mapping was retained as editable glyph outlines.");}
        if (simpleOutlines) {
            flushText(); outlined = true;
            m_colors.warn("pdf.text-outlined", "changed", f.fontObject,
                          "The required local font is unavailable. Embedded glyph outlines preserve the lettering's appearance; this lettering is editable as paths rather than text.");
        } else if (missingSimple && f.embeddedFont.isStream() && m_gs.renderMode != 3) {
            m_colors.warn("pdf.text-font", "changed", f.fontObject,
                          "The required local font is unavailable and complete embedded glyph outlines could not be recovered. Font substitution can change the lettering's appearance.");
        }
        if(twoByte&&!outlined&&!actual&&m_gs.renderMode!=3&&m_gs.renderMode!=7&&std::any_of(codes.cbegin(),codes.cend(),[&](int code){return !f.glyphFor(code).isEmpty();}))
            m_colors.warn("pdf.text-font","changed",OH::newNull(),"Recovered CID text is editable and uses installed fonts; embedded fonts are used for mapping and outline recovery, so font substitution can change its appearance.");
        for (int code : codes) {
            if(outlined) {
                const QTransform glyphTransform=QTransform(m_gs.fontSize*m_gs.hscale,0,0,m_gs.fontSize,advance,m_gs.rise)*m_tm;
                const auto path=glyphTransform.map(f.program->outline(simpleOutlines ? simpleGlyph(code) : f.glyph(code), simpleOutlines));
                const QTransform matrix=m_gs.ctm;
                if(!simpleOutlines && path.isEmpty() && f.glyphFor(code).trimmed().isEmpty() && f.glyph(code)==0)
                    m_colors.warn("pdf.text-unmapped","missing",OH::newNull(),"A CID character had neither a recoverable glyph outline nor a Unicode mapping.");
                if(m_gs.renderMode!=3&&m_gs.renderMode!=7){const int group=maskedObject();if(m_gs.renderMode!=1&&m_gs.renderMode!=5)m_b.fillPath(path,matrix,paintFor(true),false,m_gs.fillAlpha,{},printFor(true));if(m_gs.renderMode==1||m_gs.renderMode==2||m_gs.renderMode==5||m_gs.renderMode==6)m_b.strokePath(path,matrix,paintFor(false),m_gs.pen,m_gs.strokeAlpha,{},printFor(false));m_b.endGroup(group);}
                advance+=(f.width(f.cid(code))*m_gs.fontSize+m_gs.charSpacing+(!twoByte && code==32 ? m_gs.wordSpacing : 0))*m_gs.hscale;
                continue;
            }
            if (f.type3) {
                flushText();
                if (m_gs.renderMode != 3) drawType3Glyph(code, advance);
            } else if (!actual) {
                QString g = f.glyphFor(code);
                if (g.isEmpty() && !twoByte && code >= 32) g = QString(QChar(code));
                if (g.isEmpty() && twoByte) { g = QString(QChar(0xFFFD)); if (m_colors.report && m_gs.renderMode != 3) m_colors.report->add("pdf.text-unmapped", "changed", m_colors.page, f.location, "Characters without a Unicode mapping were replaced with �."); }
                for (QChar &ch : g) if (ch.unicode() < 32) ch = QLatin1Char(' ');
                run += g;
            }
            double w = f.width(f.cid(code)) * m_gs.fontSize + m_gs.charSpacing;
            if (!twoByte && code == 32) w += m_gs.wordSpacing;
            advance += w * m_gs.hscale;
        }
        if (actual && !m_actualShown) { run = m_actual; m_actualShown = true; }
        const bool strokeOnly = m_gs.renderMode == 1 || m_gs.renderMode == 5;
        const QString paint = paintFor(!strokeOnly), print = printFor(!strokeOnly); const qreal alpha = strokeOnly ? m_gs.strokeAlpha : m_gs.fillAlpha;
        const qreal spacing = m_gs.charSpacing * m_gs.hscale;
        // Tw is measured in unscaled text space; `start` already carries Tz.
        // Keep it on the whole line, including styled spans. A change starts
        // another object because per-span word spacing is not representable.
        const qreal wordSpacing = twoByte ? 0 : m_gs.wordSpacing;
        // The same line: same direction and scale, drawn the same way. A change
        // of font, size or colour only starts a new piece of it. Only plain
        // colours become runs: a run keeps its colour but not a spot ink,
        // overprint or a pattern.
        const auto paintCs = strokeOnly ? m_gs.strokeCs : m_gs.fillCs;
        const bool plain = paint.startsWith(QLatin1Char('#')) && (!paintCs || (paintCs->spotName.isEmpty() && paintCs->deviceN.isEmpty())) && !(strokeOnly ? m_gs.strokeOverprint : m_gs.fillOverprint) && !m_gs.alphaIsShape;
        const Piece style{0, m_gs.font, m_gs.fontSize, paint, spacing, print, plain}, current = currentStyle();
        const bool sameLook = sameStyle(current, style);
        const bool restyled = !sameLook && plain && current.plain && m_gs.fontSize > 0;
        const bool sameLine = m_pending.active && (sameLook || restyled) && std::abs(m_pending.alpha - alpha) < 1e-6 && std::abs(m_pending.wordSpacing - wordSpacing) < 1e-6 && m_pending.mask == m_gs.softMask && m_pending.blend == m_gs.blend && m_pending.mode == m_gs.renderMode
            && std::abs(m_pending.start.m11() - start.m11()) < 1e-6 && std::abs(m_pending.start.m12() - start.m12()) < 1e-6
            && std::abs(m_pending.start.m21() - start.m21()) < 1e-6 && std::abs(m_pending.start.m22() - start.m22()) < 1e-6;
        const bool continues = sameLine && sameLook;
        // The rest of a span's glyphs (a cluster's pieces) widen the text they belong to.
        if (actual && run.isEmpty() && continues && m_pending.rtl.isEmpty()) m_pending.advance = std::max(m_pending.advance, m_pending.start.inverted().map(start.map(QPointF(0, 0))).x() + advance / std::max<qreal>(m_gs.hscale, 1e-6));
        if (!f.type3 && m_gs.renderMode != 3 && m_gs.renderMode != 7 && !run.isEmpty()) {
            bool merged = false;
            const bool rtl = rightToLeft(run), ltr = leftToRight(run);
            // A left-to-right letter ends a right-to-left stretch within the line.
            if (sameLine && ltr && !m_pending.rtl.isEmpty()) settleRtl();
            if (sameLine && m_pending.active) {
                // Where the run would continue, in text space, against where this piece starts.
                const QPointF here = m_pending.start.inverted().map(start.map(QPointF(0, 0)));
                const qreal gap = here.x() - m_pending.advance, off = here.y();
                const qreal em = std::max<qreal>(m_gs.fontSize, 0.01);
                const qreal width = advance / std::max<qreal>(m_gs.hscale, 1e-6), before = -(here.x() + width);
                const bool baseline = std::abs(off) < 0.15 * em;
                if (!m_pending.rtl.isEmpty() && !ltr && baseline) {
                    // Within a right-to-left stretch: the next letter of this word
                    // (to its left), or the word that reads before it (to the right).
                    Item &item = m_pending.rtl.last();
                    qreal stretch = item.right; for (const Item &i : std::as_const(m_pending.rtl)) stretch = std::max(stretch, i.right);
                    const qreal step = item.left - (here.x() + width);
                    if (step > -0.35 * em && step < 1.5 * em) {
                        if (step > 0.25 * em && !item.text.endsWith(QLatin1Char(' ')) && !run.startsWith(QLatin1Char(' '))) item.text += QLatin1Char(' ');
                        appendStyled(item, run, style);
                        item.left = std::min(item.left, here.x());
                        merged = true;
                    } else if (here.x() > stretch - 0.35 * em) {   // how far, settleRtl checks
                        m_pending.rtl.append({run, here.x(), here.x() + width, {style}});
                        merged = true;
                    }
                } else if (rtl && m_pending.rtl.isEmpty() && !rightToLeft(m_pending.text, true) && leftToRight(m_pending.text) && baseline && gap > -0.35 * em) {
                    // A right-to-left word after left-to-right text: its first
                    // letter is at its right end, so where it starts is known
                    // only once the stretch ends (settleRtl).
                    m_pending.rtl.append({run, here.x(), here.x() + width, {style}});
                    merged = true;
                } else if (m_pending.rtl.isEmpty() && !ltr && rightToLeft(m_pending.text, true) && baseline && before > -0.35 * em && before < 1.5 * em) {
                    // Right-to-left letters are shown in reading order, each to the
                    // left of the one before: the text grows at its start instead.
                    if (before > 0.25 * em && !m_pending.text.endsWith(QLatin1Char(' ')) && !run.startsWith(QLatin1Char(' '))) m_pending.text += QLatin1Char(' ');
                    restyle(style);
                    m_pending.text += run;
                    m_pending.advance -= here.x();
                    m_pending.start = start;
                    m_pending.joins.clear();
                    merged = true;
                } else if (m_pending.rtl.isEmpty() && !rtl && baseline && gap > -0.35 * em && gap < 1.5 * em) {
                    if (!m_pending.text.endsWith(QLatin1Char(' ')) && !run.startsWith(QLatin1Char(' '))) m_pending.joins.append({int(m_pending.text.size()), gap});
                    restyle(style);
                    m_pending.text += run;
                    m_pending.advance = here.x() + advance / std::max<qreal>(m_gs.hscale, 1e-6);
                    merged = true;
                }
            }
            if (!merged) {
                flushText();
                m_pending = Pending{true, start, run, m_gs.font, m_gs.fontSize, paint, alpha, spacing, advance / std::max<qreal>(m_gs.hscale, 1e-6), print, m_gs.softMask, m_gs.blend, {}, {}, m_gs.renderMode, {}, plain, wordSpacing};
            }
        }
        m_tm = QTransform::fromTranslate(advance, 0) * m_tm;
    }
    void drawType3Glyph(int code, double advanceSoFar) {
        const Font &f = *m_gs.font;
        if (m_type3Depth > 4 || !f.charProcs.isDictionary()) return;
        auto it = f.glyphNames.find(code);
        if (it == f.glyphNames.end()) return;
        OH proc = f.charProcs.getKey("/" + it->second.toStdString());
        if (!proc.isStream()) return;
        const QTransform glyphCtm = f.fontMatrix * QTransform(m_gs.fontSize * m_gs.hscale, 0, 0, m_gs.fontSize, advanceSoFar, m_gs.rise) * m_tm * m_gs.ctm;
        Interp inner(m_b, m_pdf, f.t3Resources.isDictionary() ? f.t3Resources : resources(), glyphCtm, m_pageBox, m_depth + 1, m_colors);
        inner.m_type3Depth = m_type3Depth + 1;
        inner.m_gs.intent = m_gs.intent; inner.m_gs.blackPointCompensation = m_gs.blackPointCompensation;
        inner.setInitialColors(m_gs.fill, m_gs.stroke);
        inner.m_gs.fillAlpha = m_gs.fillAlpha; inner.m_gs.strokeAlpha = m_gs.strokeAlpha;
        inner.m_gs.softMask = m_gs.softMask; inner.m_gs.blend = m_gs.blend;
        inner.run(proc);
    }

    void drawForm(OH form) {
        if (m_depth > 12) { m_colors.warn("pdf.form-depth", "missing", form, "Nested artwork exceeded the import depth limit and was omitted."); return; }
        OH d = form.getDict();
        // A form the page places several times is a symbol with instances
        // (how Illustrator writes its symbols). Its content is drawn once in
        // its own space from a fresh graphics state; a transparency group
        // instance drawn with its own alpha, blend or mask stays inline.
        if (form.isIndirect() && m_depth < 12) {
            const auto uses = m_colors.formUses.find(form.getObjGen());
            const OH group = d.getKey("/Group");
            const bool transparency = group.isDictionary() && name(group.getKey("/S")) == "/Transparency";
            const bool plain = m_gs.fillAlpha >= 1 && m_gs.strokeAlpha >= 1 && m_gs.softMask.isEmpty() && m_gs.blend.isEmpty();
            if (uses != m_colors.formUses.end() && uses->second >= 2 && (plain || !transparency)) {
                auto it = m_colors.symbols.find(form.getObjGen());
                if (it == m_colors.symbols.end()) {
                    OH res = d.getKey("/Resources");
                    SvgBuilder sub = m_b.child();
                    // Shadings paint the clip, which inside the symbol is its own box.
                    const QRectF bbox = rectOf(d.getKey("/BBox"));
                    const QTransform matrix = matrixOf(d.getKey("/Matrix"));
                    Interp inner(sub, m_pdf, res.isDictionary() ? res : resources(), matrix, bbox.isValid() ? matrix.mapRect(bbox) : QRectF(-1e5, -1e5, 2e5, 2e5), m_depth + 1, m_colors);
                    inner.m_fontCache = m_fontCache;
                    if (bbox.isValid()) { QPainterPath p; p.addRect(bbox); inner.m_pendingClip = true; inner.m_pendingClipEvenOdd = false; inner.applyPendingClip(p); }
                    inner.run(form);
                    it = m_colors.symbols.emplace(form.getObjGen(), m_b.addSymbol(sub.fragment(), sub.defs(), QStringLiteral("Symbol %1").arg(m_colors.symbols.size() + 1))).first;
                }
                m_b.useSymbol(it->second, m_gs.ctm, plain ? 1 : m_gs.fillAlpha, plain ? QString() : m_gs.blend);
                return;
            }
        }
        save();
        const QTransform saved = m_patternBase;
        m_gs.ctm = matrixOf(d.getKey("/Matrix")) * m_gs.ctm;
        m_patternBase = m_gs.ctm;
        const QRectF bbox = rectOf(d.getKey("/BBox"));
        if (bbox.isValid()) { QPainterPath p; p.addRect(bbox); m_pendingClip = true; m_pendingClipEvenOdd = false; applyPendingClip(p); }
        OH res = d.getKey("/Resources");
        m_res.push_back(res.isDictionary() ? res : resources());
        // Only transparency group XObjects reset these parameters and apply
        // the caller's nonstroking alpha/blend/mask to the composed form.
        OH group = d.getKey("/Group");
        if (group.isDictionary() && name(group.getKey("/S")) == "/Transparency") {
            const bool isolated = group.getKey("/I").isBool() && group.getKey("/I").getBoolValue();
            const QString space=blendSpace(group.getKey("/CS"),m_res.back(),m_colors);
            const bool knockout=group.getKey("/K").isBool()&&group.getKey("/K").getBoolValue();
            m_gs.openGroups.push_back(m_b.beginGroup("Transparency group", {}, m_gs.fillAlpha, m_gs.blend, false, true, false, m_gs.softMask, isolated, QStringLiteral(" omavector:pdf-group=\"%1\"%2").arg(PdfBlend::group(space,isolated,knockout,m_gs.intent,m_gs.blackPointCompensation),m_gs.alphaIsShape?QStringLiteral(" omavector:pdf-alpha-shape=\"1\""):QString())));
            m_gs.fillAlpha = m_gs.strokeAlpha = 1; m_gs.blend.clear(); m_gs.softMask.clear();
        }
        Interp inner(m_b, m_pdf, m_res.back(), m_gs.ctm, m_pageBox, m_depth + 1, m_colors);
        inner.m_gs = m_gs; inner.m_gs.openGroups.clear(); inner.m_patternBase = m_patternBase; inner.m_fontCache = m_fontCache;
        inner.run(form);
        m_res.pop_back();
        m_patternBase = saved;
        restore();
    }
    void drawImage(OH img, bool reusable = true) {
        reusable = reusable && img.isIndirect();
        QString key;
        // Inline images are never shared by object identity. In particular,
        // do not serialize and hash the complete resource dictionary for
        // every fragment of a flattened EPS when no lookup can use that key.
        if (reusable) {
            const QString context = QString::fromStdString(resources().unparse());
            key = QString::number(img.getObjectID()) + ':' + QString::number(img.getGeneration()) + ':'
                + QString::fromLatin1(QCryptographicHash::hash(context.toUtf8(), QCryptographicHash::Sha256).toHex())
                + ':' + m_gs.fill.name(QColor::HexArgb) + ':' + QString::number(m_gs.intent) + ':' + QString::number(m_gs.blackPointCompensation)
                // Inside a soft mask device colours skip the output profile.
                + ':' + QString::number(m_colors.deviceMask);
        }
        DecodedImage di;
        const auto found = m_colors.images.constFind(key);
        if (reusable && found != m_colors.images.cend()) di = *found;
        else {
            const auto warnings = m_colors.warnings;
            di = decodeImage(img, resources(), m_gs.fill, m_colors, m_gs.intent, m_gs.blackPointCompensation);
            const qsizetype bytes = di.data.size() + di.source.size()*2;
            if (reusable && di.ok && warnings == m_colors.warnings && bytes <= 128LL*1024*1024-m_colors.imageCacheBytes && m_colors.images.size() < 4096) {
                m_colors.imageCacheBytes += bytes; m_colors.images.insert(key, di);
            }
        }
        ImportBudget::checkpoint();
        if (di.ok) {
            // An explicit image mask/SMask overrides the graphics-state mask.
            const auto d = img.getDict();
            const bool ownMask = d.getKey("/SMask").isStream() || d.getKey("/Mask").isStream() || d.getKey("/Mask").isArray();
            const QString mask = ownMask ? QString() : m_gs.softMask;
            const int group = mask.isEmpty() && m_gs.blend.isEmpty() ? 0 : m_b.beginGroup({}, {}, 1, m_gs.blend, false, true, false, mask);
            const bool interpolate = d.getKey("/Interpolate").isBool() && d.getKey("/Interpolate").getBoolValue();
            const bool stencil=d.getKey("/ImageMask").isBool()&&d.getKey("/ImageMask").getBoolValue();
            const auto imageCs=stencil?m_gs.fillCs:loadColorSpace(d.getKey("/ColorSpace"),resources(),m_colors);registerSpot(imageCs);
            if(stencil && imageCs){
                auto meta=QJsonDocument::fromJson(QByteArray::fromBase64(di.source.toLatin1())).object();const auto solid=sourceColor(imageCs,m_gs.fillValues);QJsonArray components;for(double v:solid.second)components.append(v);meta["space"]=solid.first;meta["color"]=components;
                if(!imageCs->spotName.isEmpty()){meta["spot"]=imageCs->spotName;meta["tint"]=m_gs.fillTint;}
                di.source=QString::fromLatin1(QJsonDocument(meta).toJson(QJsonDocument::Compact).toBase64());
            }
            if(stencil)di.source=retainDeviceN(imageCs,{m_gs.fillValues},di.source);
            Paint print=Paint::solid(Qt::black);print.overprint=m_gs.fillOverprint;print.overprintMode=m_gs.overprintMode;
            if(print.overprint&&!m_colors.deviceMask)m_colors.inkPreview=true;
            const QString attributes=QStringLiteral(" omavector:fill-print=\"%1\"%2").arg(print.printData(),m_gs.alphaIsShape?QStringLiteral(" omavector:pdf-alpha-shape=\"1\""):QString());
            m_b.image(di.data, di.mime, m_gs.ctm, m_gs.fillAlpha, interpolate,di.source,attributes); m_b.endGroup(group);
        }
        else m_colors.warn("pdf.image-omitted", "missing", img, "The image was omitted because it could not be decoded or exceeds the import size limit.");
    }
    void inlineImage(OH obj) {
        const OH dict = m_inlineDictionary;
        QByteArray data = QByteArray::fromStdString(obj.getInlineImageValue());
        // Abbreviated keys → full keys the decoder reads.
        OH full = OH::newDictionary();
        static const std::map<std::string, std::string> keys = {{"/W", "/Width"}, {"/H", "/Height"}, {"/BPC", "/BitsPerComponent"}, {"/CS", "/ColorSpace"}, {"/F", "/Filter"}, {"/IM", "/ImageMask"}, {"/D", "/Decode"}, {"/I", "/Interpolate"}, {"/DP", "/DecodeParms"}};
        for (const std::string &k : dict.getKeys()) { auto it = keys.find(k); full.replaceKey(it == keys.end() ? k : it->second, dict.getKey(k)); }
        // Named colour spaces in inline images refer to the resources by name.
        OH cs = full.getKey("/ColorSpace");
        if (cs.isName()) { OH named = resource("/ColorSpace", name(cs)); if (!named.isNull()) full.replaceKey("/ColorSpace", named); }
        // Expand filter abbreviations so the decoder recognises them.
        OH filt = full.getKey("/Filter");
        if (filt.isName()) full.replaceKey("/Filter", OH::newName(expandFilter(name(filt)).toStdString()));
        else if (filt.isArray()) { OH arr = OH::newArray(); for (int i = 0; i < filt.getArrayNItems(); ++i) arr.appendItem(OH::newName(expandFilter(name(filt.getArrayItem(i))).toStdString())); full.replaceKey("/Filter", arr); }
        OH stream = m_pdf.newStream(data.toStdString());
        for (const std::string &k : full.getKeys()) stream.getDict().replaceKey(k, full.getKey(k));
        drawImage(stream, false);
    }
    bool meshShading(OH sh, SvgBuilder &builder, const QTransform &ctm, const QTransform &toPage, qreal alpha, const QString &blend) {
        auto result = readMesh(sh, resources(), m_colors, toPage, m_gs.intent, m_gs.blackPointCompensation);
        if (!result.error.isEmpty()) { m_colors.warn("pdf.mesh-omitted", "missing", sh, "The mesh gradient was omitted: " + result.error + '.'); return false; }
        if (result.resampled) m_colors.warn("pdf.mesh-resampled", "changed", sh, "Mesh source colours were sampled into editable mesh controls.");
        if (result.samplingLimit) m_colors.warn("pdf.mesh-sampling-limit", "changed", sh, "Fine mesh detail reached the sampling limit and may differ from the source.");
        const OH d = sh.getDict(); const QRectF bbox = rectOf(d.getKey("/BBox"));
        QString clip; if (bbox.isValid()) { QPainterPath p; p.addRect(bbox); clip = builder.addClip(p, ctm); }
        const int group = builder.beginGroup("Mesh gradient", clip, alpha, blend);
        const auto cs=loadColorSpace(d.getKey("/ColorSpace"),resources(),m_colors);registerSpot(cs);
        const bool hasFunction=!d.getKey("/Function").isNull();const auto fn=hasFunction?PdfFunction::load(d.getKey("/Function")):nullptr;
        for (qsizetype index=0;index<result.meshes.size();++index) {
            const auto &mesh=result.meshes[index];QList<PdfBlend::Components> components;QList<QColor> previews;QList<double> tints;QString space;QList<std::vector<double>> inkValues;
            for(qsizetype corner=0;corner<mesh.corners.size();++corner){const auto v=result.sourceComponents[index][corner];const auto values=fn?fn->eval(v):v;inkValues.append(values);const auto c=sourceColor(cs,values);if(!cs->spotName.isEmpty())tints.append(values.empty()?0:values[0]);space=c.first;components.append(c.second);previews.append(mesh.corners[corner].color);}
            const QString source=QStringLiteral(" omavector:fill-source=\"%1\"").arg(retainDeviceN(cs,inkValues,PdfBlend::source(space,components,previews,m_gs.intent,m_gs.blackPointCompensation,cs->spotName,tints)))+printFor(true,false);
            // The mesh supplies its own boundary. Clipping each patch to its
            // curved outline would antialias shared edges twice and leave seams.
            QPainterPath p; p.addRect(mesh.bounds().adjusted(-1,-1,1,1));
            builder.fillPath(p, ctm, builder.addMesh(mesh), false, 1, {}, source);
        }
        builder.endGroup(group); return true;
    }
    void shade(OH sh) {
        SvgBuilder::Gradient g; QColor avg;
        OH d = sh.isStream() ? sh.getDict() : sh;
        if (!d.isDictionary()) { m_colors.warn("pdf.shading-omitted", "missing", sh, "A shading resource is missing or damaged."); return; }
        registerSpot(loadColorSpace(d.getKey("/ColorSpace"),resources(),m_colors));
        const int type = inum(d.getKey("/ShadingType"));
        if (type >= 4 && type <= 7) { const int group=maskedObject(); meshShading(sh, m_b, m_gs.ctm, m_gs.ctm, m_gs.fillAlpha, {}); m_b.endGroup(group); return; }
        QRectF area = rectOf(d.getKey("/BBox"));
        if (!area.isValid()) area = m_gs.ctm.inverted().mapRect(m_pageBox);
        QPainterPath p; p.addRect(area);
        if (shadingGradient(sh, resources(), QTransform(), g, &avg, m_colors, m_gs.intent, m_gs.blackPointCompensation)) {
            g.encoded = true; const int group=maskedObject(); m_b.fillPath(p, m_gs.ctm, m_b.addGradient(g), false, m_gs.fillAlpha, {}, printFor(true,false)); m_b.endGroup(group);
        }
        else m_colors.warn("pdf.shading-omitted", "missing", sh, "An unsupported or damaged shading was omitted.");
    }
    void refreshColors() {
        if (!m_gs.fillValues.empty() && m_gs.fillPattern.isEmpty()) m_gs.fill = m_gs.fillCs->color(m_gs.fillValues, m_gs.intent, m_gs.blackPointCompensation);
        if (!m_gs.strokeValues.empty() && m_gs.strokePattern.isEmpty()) m_gs.stroke = m_gs.strokeCs->color(m_gs.strokeValues, m_gs.intent, m_gs.blackPointCompensation);
    }

    // Validate before using the shared PDF-function reader: its general
    // sampled/calculator support is deliberately narrower here, where a
    // malformed transfer table must not allocate from unchecked /Size values.
    bool validMaskFunction(OH object, int depth, int &count) {
        if (depth>8 || ++count>64) return false;
        OH d=object.isStream()?object.getDict():object;
        if (!d.isDictionary()) return false;
        const auto domain=numbers(d.getKey("/Domain")), range=numbers(d.getKey("/Range"));
        if (domain.size()!=2 || domain[0]!=0 || domain[1]!=1 || (!range.empty() && (range.size()!=2 || range[0]>range[1]))) return false;
        for (double v:range) if (!std::isfinite(v)) return false;
        const int type=inum(d.getKey("/FunctionType"),-1);
        if (type==2) {
            for (const char *key:{"/C0","/C1"}) { auto v=numbers(d.getKey(key)); if (!d.getKey(key).isNull() && (v.size()!=1 || !std::isfinite(v[0]))) return false; }
            const double n=num(d.getKey("/N"),-1); return std::isfinite(n) && n>=0 && n<=1024;
        }
        if (type==3) {
            OH fs=d.getKey("/Functions"); const auto bounds=numbers(d.getKey("/Bounds")), encode=numbers(d.getKey("/Encode"));
            if (!fs.isArray() || fs.getArrayNItems()<1 || fs.getArrayNItems()>32 || bounds.size()!=size_t(fs.getArrayNItems()-1) || encode.size()!=size_t(2*fs.getArrayNItems())) return false;
            double prior=0; for (double v:bounds) { if (!std::isfinite(v) || v<=prior || v>=1) return false; prior=v; }
            for (double v:encode) if (!std::isfinite(v) || v<0 || v>1) return false;
            for (int i=0;i<fs.getArrayNItems();++i) if (!validMaskFunction(fs.getArrayItem(i),depth+1,count)) return false;
            return true;
        }
        if (!object.isStream() || (type!=0 && type!=4) || range.size()!=2) return false;
        BoundedBytes bytes(65536);
        try { if (!pipeDecoded(object, &bytes, qpdf_dl_all)) return false; } catch (const std::exception &) { return false; }
        if (type==0) {
            const auto size=numbers(d.getKey("/Size")), encode=numbers(d.getKey("/Encode")), decode=numbers(d.getKey("/Decode"));
            const int bits=inum(d.getKey("/BitsPerSample"));
            if (size.size()!=1 || size[0]<1 || size[0]>16384 || size[0]!=std::floor(size[0]) || (bits!=1 && bits!=2 && bits!=4 && bits!=8 && bits!=12 && bits!=16 && bits!=24 && bits!=32)) return false;
            if (num(d.getKey("/Order"),1)!=1 || (!encode.empty() && encode.size()!=2) || (!decode.empty() && decode.size()!=2)) return false;
            for (double v:encode) if (!std::isfinite(v)) return false;
            for (double v:decode) if (!std::isfinite(v)) return false;
            return bytes.bytes.size()>=(qint64(size[0])*bits+7)/8;
        }
        static const QSet<QByteArray> ops={"{","}","add","sub","mul","div","neg","abs","sqrt","sin","cos","atan","exp","ln","log","floor","ceiling","round","truncate","dup","pop","exch","eq","ne","gt","ge","lt","le","true","false","if","ifelse"};
        const auto program=tokenizePs(bytes.bytes); if (program.size()>512) return false;
        int braces=0;
        for (const auto &op:program) {
            if (op=="{" && ++braces>16) return false;
            if (op=="}" && --braces<0) return false;
            bool ok=false; const double v=op.toDouble(&ok);
            if (ok ? (!std::isfinite(v) || std::abs(v)>1e6) : !ops.contains(op)) return false;
        }
        return braces==0;
    }

    QString softMask(OH mask) {
        OH form=mask.getKey("/G"); const QString subtype=name(mask.getKey("/S"));
        const auto fail=[&](const QString &why) { m_colors.warn("pdf.soft-mask", "changed", form.isNull()?mask:form, "An artwork soft mask was ignored: "+why+". The artwork may appear opaque."); return QString(); };
        if (!form.isStream() || (subtype!="/Alpha" && subtype!="/Luminosity")) return fail("invalid group or subtype");
        if (m_depth>=12 || ++m_colors.softMasks>128) return fail("the nesting or 128-mask page limit was exceeded");
        OH d=form.getDict(), group=d.getKey("/Group"); const QRectF bbox=rectOf(d.getKey("/BBox"));
        if (!bbox.isValid() || !group.isDictionary() || name(group.getKey("/S"))!="/Transparency") return fail("invalid transparency group or bounding box");
        const QTransform transform=matrixOf(d.getKey("/Matrix"))*m_gs.ctm;
        if (!transform.isInvertible()) return fail("singular mask transform");
        BoundedBytes bytes(std::min<qsizetype>(4*1024*1024,16*1024*1024-m_colors.maskBytes));
        try { if (!pipeDecoded(form, &bytes, qpdf_dl_all)) return fail("the mask stream cannot be decoded"); } catch (const std::exception &) { return fail("the mask stream is damaged or exceeds its decoding limit"); }
        m_colors.maskBytes+=bytes.bytes.size();
        QList<qreal> transfer;
        OH tr=mask.getKey("/TR");
        if (!tr.isNull() && name(tr)!="/Identity") {
            int count=0;
            if (validMaskFunction(tr,0,count)) {
                const auto fn=PdfFunction::load(tr);
                // Refine to a measured error, rather than always using 1025
                // samples. Simple affine functions (including Illustrator's
                // inversion mask) need only their exact endpoints.
                int intervals=1;
                bool valid=true, accurate=false;
                const auto value=[&](double x) {
                    const auto v=fn->eval({x});
                    if(v.size()!=1 || !std::isfinite(v[0])) {valid=false;return 0.;}
                    return std::clamp(v[0],0.,1.);
                };
                while(valid) {
                    transfer.clear();
                    for(int i=0;i<=intervals;++i)transfer.append(value(double(i)/intervals));
                    accurate=true;
                    for(int i=0;i<intervals && accurate;++i) for(double at:{.25,.5,.75}) {
                        if(std::abs(value((i+at)/intervals)-(transfer[i]*(1-at)+transfer[i+1]*at))>1./4096) {accurate=false;break;}
                    }
                    // Piecewise functions may hide a narrow transition between
                    // regular probes. Check each declared boundary as well.
                    for(double x:fn->bounds) if(x>=0 && x<=1) for(double side:{-1e-9,0.,1e-9}) {
                        const double at=std::clamp(x+side,0.,1.)*intervals;
                        const int i=std::min(int(at),intervals-1);
                        if(std::abs(value(std::clamp(x+side,0.,1.))-(transfer[i]*(1-(at-i))+transfer[i+1]*(at-i)))>1./4096)accurate=false;
                    }
                    if(fn->type==0 && !fn->size.empty() && intervals<fn->size[0]-1)accurate=false;
                    if(accurate || intervals==4096)break;
                    intervals*=2;
                }
                if(!valid)transfer.clear();
                else if(!accurate)m_colors.warn("pdf.mask-transfer-limit","changed",form,"The mask curve exceeds the 4097-sample preview accuracy limit; sharp transitions may differ.");
            }
            if (transfer.isEmpty()) m_colors.warn("pdf.mask-transfer", "changed", form, "An invalid, unsupported or oversized soft-mask transfer function was replaced with Identity.");
            else if(transfer.size()>2 || (num(tr.isStream()?tr.getDict().getKey("/FunctionType"):tr.getKey("/FunctionType"))==4
                    && [&] { const auto fn=PdfFunction::load(tr);const auto &p=fn->program;
                        bool ok=false;const double first=p.size()>1?p[1].toDouble(&ok):0;
                        return !(p.size()==2 && p[0]=="{" && p[1]=="}")
                            && !(p.size()==5 && p[0]=="{" && ok && first==1 && p[2]=="exch" && p[3]=="sub" && p[4]=="}"); }())) {
                // Sampling checks are numerical, not proof of equivalence for
                // arbitrary calculator programs. Keep that limitation visible.
                const QString code="pdf.mask-transfer-sampled";
                m_colors.warn(code,"changed",form,QStringLiteral("The mask transfer curve is retained with %1 samples, checked to 1/4096 at interior probes; features between probes may differ.").arg(transfer.size()));
            }
        }
        const bool alpha=subtype=="/Alpha";
        OH res=d.getKey("/Resources"); if (!res.isDictionary()) res=resources();
        if (!alpha && group.getKey("/CS").isNull()) return fail("a luminosity mask has no blending colour space");
        QScopedValueRollback<bool> coverage(m_colors.deviceMask,true);
        qreal backdrop=0;
        auto maskCs=loadColorSpace(group.getKey("/CS"),res,m_colors);
        const auto values=mask.getKey("/BC").isNull()?maskCs->initial():numbers(mask.getKey("/BC"));
        if (!alpha && values.size()!=size_t(maskCs->n)) return fail("invalid backdrop colour");
        const auto original=sourceColor(maskCs,values);
        QJsonArray background;for(double x:original.second)background.append(x);
        const QString maskGroup=PdfBlend::group(blendSpace(group.getKey("/CS"),res,m_colors),group.getKey("/I").isBool()&&group.getKey("/I").getBoolValue(),group.getKey("/K").isBool()&&group.getKey("/K").getBoolValue());
        const QJsonObject formSource{{"v",1},{"group",maskGroup},{"bbox",QJsonArray{bbox.left(),bbox.top(),bbox.right(),bbox.bottom()}},
            {"matrix",QJsonArray{transform.m11(),transform.m12(),transform.m21(),transform.m22(),transform.dx(),transform.dy()}}};
        const QString maskSource=QString::fromLatin1(QJsonDocument(QJsonObject{{"v",1},{"space",original.first},{"backdrop",background},{"form",formSource}}).toJson(QJsonDocument::Compact).toBase64());
        if(!alpha){const QColor c=maskCs->color(values,m_gs.intent,m_gs.blackPointCompensation);backdrop=.30*c.redF()+.59*c.greenF()+.11*c.blueF();}
        SvgBuilder content=m_b.child();content.setPathPrecision(17);
        QPainterPath path; path.addRect(bbox);
        const int clip=content.beginGroup({},content.addClip(path,transform),1,{},false,true,false,{},true,QStringLiteral(" omavector:pdf-mask-boundary=\"1\" omavector:pdf-group=\"%1\"").arg(maskGroup));
        Interp inner(content,m_pdf,res,transform,m_pageBox,m_depth+1,m_colors);
        inner.m_gs=m_gs; inner.m_gs.ctm=transform; inner.m_gs.openGroups.clear();
        inner.m_gs.softMask.clear(); inner.m_gs.blend.clear(); inner.m_gs.fillAlpha=inner.m_gs.strokeAlpha=1;
        // Device values used for luminosity must not acquire the page's press
        // output intent. Explicit ICC paints still use their own conversion.
        const auto maskSpace=[](const std::shared_ptr<ColorSpace> &cs) {
            if (cs && cs->device && (cs->kind==ColorSpace::Gray || cs->kind==ColorSpace::RGB)) {
                auto data=std::make_shared<ColorSpace>(*cs); data->icc.reset();return data;
            }
            return cs;
        };
        inner.m_gs.fillCs=maskSpace(m_gs.fillCs); inner.m_gs.strokeCs=maskSpace(m_gs.strokeCs);
        inner.refreshColors(); inner.m_patternBase=transform;
        inner.runData(bytes.bytes); content.endGroup(clip,true);
        return m_b.addMask(content,m_pageBox,alpha,backdrop,transfer,maskSource);
    }
    void extGState(OH gs) {
        if (!gs.isDictionary()) return;
        m_gs.intent = renderingIntent(gs.getKey("/RI"), m_gs.intent);
        const QString bpc = name(gs.getKey("/UseBlackPtComp"));
        if (bpc == "/ON" || bpc == "/OFF" || bpc == "/Default") m_gs.blackPointCompensation = bpc != "/OFF";
        refreshColors();
        if (gs.getKey("/OP").isBool()) m_gs.fillOverprint = m_gs.strokeOverprint = gs.getKey("/OP").getBoolValue();
        if (gs.getKey("/OPM").isInteger()) m_gs.overprintMode = gs.getKey("/OPM").getIntValue() == 1 ? 1 : 0;
        if (gs.getKey("/op").isBool()) m_gs.fillOverprint = gs.getKey("/op").getBoolValue();
        if (gs.getKey("/AIS").isBool())m_gs.alphaIsShape=gs.getKey("/AIS").getBoolValue();
        if (gs.getKey("/CA").isNumber()) m_gs.strokeAlpha = std::clamp(num(gs.getKey("/CA")), 0.0, 1.0);
        if (gs.getKey("/ca").isNumber()) m_gs.fillAlpha = std::clamp(num(gs.getKey("/ca")), 0.0, 1.0);
        if (gs.getKey("/LW").isNumber()) m_gs.pen.width = num(gs.getKey("/LW"));
        if (gs.getKey("/LC").isNumber()) m_gs.pen.cap = inum(gs.getKey("/LC"));
        if (gs.getKey("/LJ").isNumber()) m_gs.pen.join = inum(gs.getKey("/LJ"));
        if (gs.getKey("/ML").isNumber()) m_gs.pen.miter = num(gs.getKey("/ML"));
        OH d = gs.getKey("/D");
        if (d.isArray() && d.getArrayNItems() >= 1) { m_gs.pen.dash.clear(); for (double v : numbers(d.getArrayItem(0))) m_gs.pen.dash << v; m_gs.pen.dashOffset = d.getArrayNItems() > 1 ? num(d.getArrayItem(1)) : 0; }
        OH bm = gs.getKey("/BM");
        if (bm.isArray() && bm.getArrayNItems()) bm = bm.getArrayItem(0);
        if (bm.isName()) {
            static const QHash<QString, QString> modes = {{"/Multiply", "multiply"}, {"/Screen", "screen"}, {"/Overlay", "overlay"}, {"/Darken", "darken"}, {"/Lighten", "lighten"}, {"/ColorDodge", "color-dodge"},
                {"/ColorBurn", "color-burn"}, {"/HardLight", "hard-light"}, {"/SoftLight", "soft-light"}, {"/Difference", "difference"}, {"/Exclusion", "exclusion"}, {"/Hue", "hue"}, {"/Saturation", "saturation"}, {"/Color", "color"}, {"/Luminosity", "luminosity"}};
            m_gs.blend = modes.value(name(bm));
            if(m_gs.blend.isEmpty() && name(bm)!="/Normal" && name(bm)!="/Compatible")
                m_colors.warn("pdf.blend-mode", "changed", gs, "An unknown PDF blend mode was replaced with Normal.");
        }
        OH mask = gs.getKey("/SMask");
        if (mask.isDictionary()) m_gs.softMask = softMask(mask);
        else if (name(mask) == "/None") m_gs.softMask.clear();
        else if (!mask.isNull()) { m_gs.softMask.clear(); m_colors.warn("pdf.soft-mask", "changed", gs, "An invalid soft mask was ignored."); }
        OH font = gs.getKey("/Font");
        if (font.isArray() && font.getArrayNItems() == 2) { m_gs.font = loadFont(font.getArrayItem(0), QString::fromStdString(font.getArrayItem(0).unparse())); m_gs.fontSize = num(font.getArrayItem(1)); }
    }

    void execute(const QString &op) {
        const size_t k = m_ops.size();
        // Anything that draws, clips or groups ends the pending text run. Text
        // showing and positioning, and state that is only a text property (font,
        // colour) or no change at all (q/Q, a new BT, a stroke setting for filled
        // text), do not: the next Tj decides whether it continues the same line.
        // Q flushes itself when it closes a clip.
        static const QSet<QString> textOps = {QStringLiteral("Tj"), QStringLiteral("TJ"), QStringLiteral("'"), QStringLiteral("\""), QStringLiteral("Td"), QStringLiteral("TD"), QStringLiteral("Tm"), QStringLiteral("T*"),
                                              QStringLiteral("Tc"), QStringLiteral("Tw"), QStringLiteral("Tz"), QStringLiteral("TL"), QStringLiteral("Ts"), QStringLiteral("Tf"), QStringLiteral("Tr"),
                                              QStringLiteral("BT"), QStringLiteral("ET"), QStringLiteral("q"), QStringLiteral("Q"), QStringLiteral("cm"), QStringLiteral("gs"), QStringLiteral("ri"), QStringLiteral("i"),
                                              QStringLiteral("w"), QStringLiteral("J"), QStringLiteral("j"), QStringLiteral("M"), QStringLiteral("d"),
                                              QStringLiteral("cs"), QStringLiteral("CS"), QStringLiteral("sc"), QStringLiteral("SC"), QStringLiteral("scn"), QStringLiteral("SCN"),
                                              QStringLiteral("g"), QStringLiteral("G"), QStringLiteral("rg"), QStringLiteral("RG"), QStringLiteral("k"), QStringLiteral("K")};
        // Spans of ActualText sit between the glyphs of one line.
        const bool actualMarker = (op == QLatin1String("EMC") && !m_markedGroups.empty() && m_markedGroups.back() == ActualSpan)
            || (op == QLatin1String("BDC") && k >= 2 && [&] { OH props = m_ops[1]; if (props.isName()) props = resource("/Properties", name(props)); return props.isDictionary() && props.getKey("/ActualText").isString() && name(props.getKey("/Type")) != "/OCG"; }());
        if (!textOps.contains(op) && !actualMarker) flushText();
        // ── graphics state
        if (op == QLatin1String("q")) save();
        else if (op == QLatin1String("Q")) restore();
        else if (op == QLatin1String("cm") && k >= 6) m_gs.ctm = QTransform(n(0), n(1), n(2), n(3), n(4), n(5)) * m_gs.ctm;
        else if (op == QLatin1String("ri") && k >= 1) { m_gs.intent = renderingIntent(m_ops[0], m_gs.intent); refreshColors(); }
        else if (op == QLatin1String("w")) m_gs.pen.width = n(0);
        else if (op == QLatin1String("J")) m_gs.pen.cap = toInt(n(0));
        else if (op == QLatin1String("j")) m_gs.pen.join = toInt(n(0));
        else if (op == QLatin1String("M")) m_gs.pen.miter = n(0);
        else if (op == QLatin1String("d") && k >= 2) { m_gs.pen.dash.clear(); for (double v : numbers(m_ops[0])) m_gs.pen.dash << v; m_gs.pen.dashOffset = n(1); }
        else if (op == QLatin1String("gs") && k >= 1 && m_ops[0].isName()) extGState(resource("/ExtGState", name(m_ops[0])));
        // ── path construction (user space; the CTM rides on the element)
        else if (op == QLatin1String("m") && k >= 2) { m_cur = m_start = QPointF(n(0), n(1)); m_path.moveTo(m_cur); }
        else if (op == QLatin1String("l") && k >= 2) { m_cur = QPointF(n(0), n(1)); if (m_path.elementCount() == 0) m_path.moveTo(m_cur); else m_path.lineTo(m_cur); }
        else if (op == QLatin1String("c") && k >= 6) { const QPointF p(n(4), n(5)); if (m_path.elementCount() == 0) m_path.moveTo(m_cur); m_path.cubicTo(QPointF(n(0), n(1)), QPointF(n(2), n(3)), p); m_cur = p; }
        else if (op == QLatin1String("v") && k >= 4) { const QPointF p(n(2), n(3)); if (m_path.elementCount() == 0) m_path.moveTo(m_cur); m_path.cubicTo(m_cur, QPointF(n(0), n(1)), p); m_cur = p; }
        else if (op == QLatin1String("y") && k >= 4) { const QPointF p(n(2), n(3)); if (m_path.elementCount() == 0) m_path.moveTo(m_cur); m_path.cubicTo(QPointF(n(0), n(1)), p, p); m_cur = p; }
        else if (op == QLatin1String("h")) closePath();
        else if (op == QLatin1String("re") && k >= 4) { m_path.addRect(QRectF(n(0), n(1), n(2), n(3))); m_cur = m_start = QPointF(n(0), n(1)); m_closedContours.insert(m_path.elementCount()-1); }
        // ── path painting
        else if (op == QLatin1String("S")) paint(false, true, false);
        else if (op == QLatin1String("s")) { closePath(); paint(false, true, false); }
        else if (op == QLatin1String("f") || op == QLatin1String("F")) paint(true, false, false);
        else if (op == QLatin1String("f*")) paint(true, false, true);
        else if (op == QLatin1String("B")) paint(true, true, false);
        else if (op == QLatin1String("B*")) paint(true, true, true);
        else if (op == QLatin1String("b")) { closePath(); paint(true, true, false); }
        else if (op == QLatin1String("b*")) { closePath(); paint(true, true, true); }
        else if (op == QLatin1String("n")) { const QPainterPath p = takePath(); applyPendingClip(p); }
        else if (op == QLatin1String("W")) { m_pendingClip = true; m_pendingClipEvenOdd = false; }
        else if (op == QLatin1String("W*")) { m_pendingClip = true; m_pendingClipEvenOdd = true; }
        // ── colour
        else if (op == QLatin1String("g") && k >= 1) { setColorSpace(true, OH::newName("/DeviceGray")); setColor(true, {n(0)}); }
        else if (op == QLatin1String("G") && k >= 1) { setColorSpace(false, OH::newName("/DeviceGray")); setColor(false, {n(0)}); }
        else if (op == QLatin1String("rg") && k >= 3) { setColorSpace(true, OH::newName("/DeviceRGB")); setColor(true, {n(0), n(1), n(2)}); }
        else if (op == QLatin1String("RG") && k >= 3) { setColorSpace(false, OH::newName("/DeviceRGB")); setColor(false, {n(0), n(1), n(2)}); }
        else if (op == QLatin1String("k") && k >= 4) { setColorSpace(true, OH::newName("/DeviceCMYK")); setColor(true, {n(0), n(1), n(2), n(3)}); }
        else if (op == QLatin1String("K") && k >= 4) { setColorSpace(false, OH::newName("/DeviceCMYK")); setColor(false, {n(0), n(1), n(2), n(3)}); }
        else if (op == QLatin1String("cs") && k >= 1) setColorSpace(true, m_ops[0]);
        else if (op == QLatin1String("CS") && k >= 1) setColorSpace(false, m_ops[0]);
        else if (op == QLatin1String("sc") || op == QLatin1String("scn") || op == QLatin1String("SC") || op == QLatin1String("SCN")) {
            const bool fill = op[0] == QLatin1Char('s');
            auto &cs = fill ? m_gs.fillCs : m_gs.strokeCs;
            if (cs && cs->kind == ColorSpace::Pattern) setPattern(fill);
            else { std::vector<double> v; for (size_t i = 0; i < k; ++i) v.push_back(n(i)); if (!v.empty()) setColor(fill, v); }
        }
        // ── text
        else if (op == QLatin1String("BT")) { m_tm = m_tlm = QTransform(); m_inText = true; m_textClip = QPainterPath(); m_textClipShown = m_textClipFailed = false; }
        else if (op == QLatin1String("ET")) { finishTextClip(); m_inText = false; }
        else if (op == QLatin1String("Tc")) m_gs.charSpacing = n(0);
        else if (op == QLatin1String("Tw")) m_gs.wordSpacing = n(0);
        else if (op == QLatin1String("Tz")) m_gs.hscale = n(0) / 100.0;
        else if (op == QLatin1String("TL")) m_gs.leading = n(0);
        else if (op == QLatin1String("Ts")) m_gs.rise = n(0);
        else if (op == QLatin1String("Tr")) m_gs.renderMode = toInt(n(0));
        else if (op == QLatin1String("Tf") && k >= 2) { OH fd = resource("/Font", name(m_ops[0])); m_gs.font = loadFont(fd, name(m_ops[0]) + QLatin1Char('@') + QString::fromStdString(fd.unparse()).left(240)); m_gs.fontSize = n(1); }
        else if (op == QLatin1String("Td") && k >= 2) { m_tlm = QTransform::fromTranslate(n(0), n(1)) * m_tlm; m_tm = m_tlm; }
        else if (op == QLatin1String("TD") && k >= 2) { m_gs.leading = -n(1); m_tlm = QTransform::fromTranslate(n(0), n(1)) * m_tlm; m_tm = m_tlm; }
        else if (op == QLatin1String("Tm") && k >= 6) { m_tlm = QTransform(n(0), n(1), n(2), n(3), n(4), n(5)); m_tm = m_tlm; }
        else if (op == QLatin1String("T*")) { m_tlm = QTransform::fromTranslate(0, -m_gs.leading) * m_tlm; m_tm = m_tlm; }
        else if (op == QLatin1String("Tj") && k >= 1 && m_ops[0].isString()) showText(QByteArray::fromStdString(m_ops[0].getStringValue()));
        else if (op == QLatin1String("'") && k >= 1) { m_tlm = QTransform::fromTranslate(0, -m_gs.leading) * m_tlm; m_tm = m_tlm; if (m_ops[k - 1].isString()) showText(QByteArray::fromStdString(m_ops[k - 1].getStringValue())); }
        else if (op == QLatin1String("\"") && k >= 3) { m_gs.wordSpacing = n(0); m_gs.charSpacing = n(1); m_tlm = QTransform::fromTranslate(0, -m_gs.leading) * m_tlm; m_tm = m_tlm; if (m_ops[2].isString()) showText(QByteArray::fromStdString(m_ops[2].getStringValue())); }
        else if (op == QLatin1String("TJ") && k >= 1 && m_ops[0].isArray()) {
            OH arr = m_ops[0];
            for (int i = 0; i < arr.getArrayNItems(); ++i) {
                OH item = arr.getArrayItem(i);
                if (item.isString()) showText(QByteArray::fromStdString(item.getStringValue()));
                else if (item.isNumber()) { const double shift=-item.getNumericValue()/1000.0*m_gs.fontSize; const bool vertical=m_gs.font&&m_gs.font->type0&&m_gs.font->encoding.vertical; m_tm=QTransform::fromTranslate(vertical?0:shift*m_gs.hscale,vertical?shift:0)*m_tm; }
            }
        }
        // ── XObjects, shadings, inline images
        else if (op == QLatin1String("Do") && k >= 1 && m_ops[0].isName()) {
            OH x = resource("/XObject", name(m_ops[0]));
            if (x.isStream()) {
                const QString st = name(x.getDict().getKey("/Subtype"));
                if (st == QLatin1String("/Image")) drawImage(x);
                else if (st == QLatin1String("/Form")) drawForm(x);
            }
        }
        else if (op == QLatin1String("sh") && k >= 1 && m_ops[0].isName()) shade(resource("/Shading", name(m_ops[0])));
        // ── marked content: optional-content layers become named groups
        else if (op == QLatin1String("BDC")) {
            QString label; bool layer = false, visible = true, locked = false;
            if (k >= 2) {
                OH props = m_ops[1];
                if (props.isName()) props = resource("/Properties", name(props));
                if (props.isDictionary() && props.getKey("/ActualText").isString() && name(props.getKey("/Type")) != "/OCG") {
                    if (!m_inActual) { m_inActual = true; m_actualShown = false; m_actual = actualText(QString::fromStdString(props.getKey("/ActualText").getUTF8Value())); }
                    m_markedGroups.push_back(ActualSpan);
                    return;
                }
                if (props.isDictionary()) {
                    layer = name(props.getKey("/Type")) == "/OCG";
                    if (layer) {
                        OH properties = m_pdf.getRoot().getKey("/OCProperties");
                        OH config = properties.isDictionary() ? properties.getKey("/D") : OH::newDictionary();
                        if (!config.isDictionary()) config = OH::newDictionary();
                        auto listed = [&](const char *key) { OH list = config.getKey(key); if (!list.isArray()) return false; for (int i = 0; i < list.getArrayNItems(); ++i) if (props.isIndirect() && list.getArrayItem(i).getObjGen() == props.getObjGen()) return true; return false; };
                        visible = name(config.getKey("/BaseState")) != "/OFF";
                        if (listed("/ON")) visible = true;
                        if (listed("/OFF")) visible = false;
                        locked = listed("/Locked");
                    }
                    OH nm = props.getKey("/Name"); if (nm.isNull()) nm = props.getKey("/Title");
                    if (nm.isString()) label = QString::fromStdString(nm.getUTF8Value());
                }
            }
            m_markedGroups.push_back(m_b.beginGroup(label, {}, 1, {}, layer, visible, locked));
        }
        else if (op == QLatin1String("BMC")) { m_markedGroups.push_back(m_b.beginGroup()); }
        else if (op == QLatin1String("EMC")) {
            if (!m_markedGroups.empty()) {
                if (m_markedGroups.back() != ActualSpan) m_b.endGroup(m_markedGroups.back());
                m_markedGroups.pop_back();
                if (std::find(m_markedGroups.cbegin(), m_markedGroups.cend(), ActualSpan) == m_markedGroups.cend()) m_inActual = false;
            }
        }
        // d0/d1 (type 3 glyph metrics), BX/EX, i, MP/DP: nothing to draw.
    }
};

QRectF pageBox(QPDFPageObjectHelper &page) {
    QRectF box = rectOf(page.getCropBox(false));
    const QRectF media = rectOf(page.getMediaBox(false));
    if (!box.isValid() || box.isEmpty()) box = media;
    else if (media.isValid() && !media.isEmpty()) box = box.intersected(media);
    if (!box.isValid() || box.isEmpty()) box = QRectF(0, 0, 612, 792);
    return box;
}

// The Illustrator notice is a repeated form over an otherwise empty page.
// Its reversed vertical BBox survives localization and outlining. Private
// streams alone are normal in compatible AI and must never imply rejection.
bool illustratorNoticePage(QPDF &pdf, QPDFPageObjectHelper &page) {
    const auto piece = page.getObjectHandle().getKey("/PieceInfo");
    if (!piece.isDictionary()) return false;
    const auto ai = piece.getKey("/Illustrator");
    if (!ai.isDictionary()) return false;
    const auto privateData = ai.getKey("/Private");
    if (!privateData.isDictionary() || !privateData.getKey("/AIPrivateData1").isStream()) return false;
    struct PageProgram final : OH::ParserCallbacks {
        bool compatible = true;
        int invocations = 0;
        std::string form;
        std::vector<OH> args;
        void handleObject(OH value) override {
            ImportBudget::charge(ImportBudget::Operations, 1);
            if (!value.isOperator()) {
                if (args.size() > 64) { compatible = false; args.clear(); }
                args.push_back(value); return;
            }
            const auto op = value.getOperatorValue();
            if (op == "Do" && args.size() == 1 && args[0].isName()) {
                const auto name = args[0].getName();
                if (!form.empty() && form != name) compatible = false;
                form = name; ++invocations;
            } else if (op != "q" && op != "Q" && op != "cm" && op != "re" && op != "W" && op != "W*" && op != "n" && op != "TL") compatible = false;
            args.clear();
        }
        void handleEOF() override {}
    } program;
    const auto contents = page.getObjectHandle().getKey("/Contents");
    QByteArray bytes;
    const int count = contents.isArray() ? contents.getArrayNItems() : 1;
    if (count > 32) return false;
    for (int i = 0; i < count; ++i) {
        auto stream = contents.isArray() ? contents.getArrayItem(i) : contents;
        if (!stream.isStream()) return false;
        BoundedBytes data(64*1024);
        try { if (!pipeDecoded(stream, &data, qpdf_dl_generalized)) return false; }
        catch (const std::exception &) { ImportBudget::checkpoint(); return false; }
        bytes += data.bytes; bytes += '\n';
    }
    try { OH::parseContentStream(pdf.newStream(bytes.toStdString()), &program); }
    catch (const std::exception &) { ImportBudget::checkpoint(); return false; }
    if (!program.compatible || program.invocations < 2 || program.form.empty()) return false;
    const auto resources = page.getAttribute("/Resources",true);
    if (!resources.isDictionary()) return false;
    const auto forms = resources.getKey("/XObject");
    if (!forms.isDictionary()) return false;
    const auto form = forms.getKey(program.form);
    if (!form.isStream() || name(form.getDict().getKey("/Subtype")) != "/Form") return false;
    const auto box = numbers(form.getDict().getKey("/BBox"));
    return box.size() == 4 && box[2] > box[0] && box[1] > box[3];
}

QString nativeLayerStates(QPDF &pdf, const QString &svg) {
    const OH properties=pdf.getRoot().getKey("/OCProperties");
    if (!properties.isDictionary()) return svg;
    const OH groups=properties.getKey("/OCGs"), config=properties.getKey("/D");
    if (!groups.isArray() || !config.isDictionary() || groups.getArrayNItems()>10000) return svg;
    QMap<QString,QPair<int,bool>> states; QSet<QString> duplicates;
    for (int i=0;i<groups.getArrayNItems();++i) {
        const OH g=groups.getArrayItem(i);
        if (!g.isDictionary() || !g.getKey("/Name").isString()) continue;
        const QString label=QString::fromStdString(g.getKey("/Name").getUTF8Value());
        if (states.contains(label)) { duplicates.insert(label); continue; }
        auto listed=[&](const char *key) {
            const OH list=config.getKey(key);
            if (!g.isIndirect() || !list.isArray() || list.getArrayNItems()>10000) return false;
            for (int j=0;j<list.getArrayNItems();++j) if (list.getArrayItem(j).getObjGen()==g.getObjGen()) return true;
            return false;
        };
        // Only explicit PDF overrides replace the editing stream's state;
        // an absent PDF lock list must not unlock a native Illustrator layer.
        int visible=config.getKey("/BaseState").isNameAndEquals("/OFF") ? -1 : 0;
        if (listed("/ON")) visible=1;
        if (listed("/OFF")) visible=-1;
        states.insert(label,{visible,listed("/Locked")});
    }
    for (const auto &label:duplicates) states.remove(label);
    // A public PDF may omit hidden layers entirely. A unique PDF name can
    // therefore still refer to several native layers; applying it to each
    // would reveal hidden artwork that happens to share a visible layer's name.
    QSet<QString> nativeNames;
    QXmlStreamReader layers(svg);
    while (!layers.atEnd()) {
        layers.readNext(); ImportBudget::checkpoint();
        if (!layers.isStartElement() || layers.name()!=QLatin1String("g")) continue;
        const auto attrs=layers.attributes();
        if (attrs.value("http://www.inkscape.org/namespaces/inkscape","groupmode")!=QLatin1String("layer")) continue;
        const QString label=attrs.value("http://www.inkscape.org/namespaces/inkscape","label").toString();
        if (nativeNames.contains(label)) states.remove(label);
        nativeNames.insert(label);
    }
    if (layers.hasError()) return svg;
    if (states.isEmpty()) return svg;
    QString result; QXmlStreamReader reader(svg); QXmlStreamWriter writer(&result);
    while (!reader.atEnd()) {
        reader.readNext(); ImportBudget::checkpoint();
        const auto attrs=reader.attributes();
        const QString label=attrs.value("http://www.inkscape.org/namespaces/inkscape","label").toString();
        if (!reader.isStartElement() || reader.name()!=QLatin1String("g") || !states.contains(label)
            || attrs.value("http://www.inkscape.org/namespaces/inkscape","groupmode")!=QLatin1String("layer")) {
            writer.writeCurrentToken(reader); continue;
        }
        auto state=states.value(label);
        // Illustrator also switches nonprinting layers off in its PDF view.
        // Keep their native editing visibility and retain the print flag.
        if (attrs.value("https://omavector.app/ns","nonprinting")==QLatin1String("true")) state.first=0;
        writer.writeStartElement(reader.qualifiedName().toString());
        for (const auto &ns:reader.namespaceDeclarations()) writer.writeNamespace(ns.namespaceUri().toString(),ns.prefix().toString());
        for (const auto &a:attrs) {
            if ((state.first && a.qualifiedName()==QLatin1String("display")) || (state.second && a.qualifiedName()==QLatin1String("omavector:locked"))) continue;
            writer.writeAttribute(a.qualifiedName().toString(),a.value().toString());
        }
        if (state.first<0) writer.writeAttribute("display","none");
        if (state.second) writer.writeAttribute("omavector:locked","true");
    }
    return reader.hasError() ? svg : result;
}

QString nativeIllustrator(QPDF &pdf, QPDFPageObjectHelper page, QString *error, const QString &title, ImportReport *report, bool tolerant = false) {
    ImportReport attempt{title, "Illustrator", 1};
    PdfColors nativeColors; nativeColors.report=&attempt;
    nativeColors.outputIntent(pdf.getRoot().getKey("/OutputIntents"));
    nativeColors.outputIntent(page.getObjectHandle().getKey("/OutputIntents"));
    const auto resources=page.getAttribute("/Resources",true);
    const auto cmyk=loadColorSpace(OH::newName("/DeviceCMYK"),resources,nativeColors,0,true);
    const auto rgb=loadColorSpace(OH::newName("/DeviceRGB"),resources,nativeColors,0,true);
    const auto group=page.getObjectHandle().getKey("/Group");
    const QString nativeBlend=group.isDictionary() && !group.getKey("/CS").isNull()
        ? blendSpace(group.getKey("/CS"),resources,nativeColors) : QString();
    // Illustrator's embedded document profile is also stored in the page
    // blending space, including private-only files with a notice page.
    // An explicit Default colour space wins; otherwise this source profile
    // takes precedence over an OutputIntent describing the destination press.
    auto groupSpace=group.isDictionary() ? group.getKey("/CS") : OH::newNull();
    const auto table=resources.isDictionary() ? resources.getKey("/ColorSpace") : OH::newNull();
    for (int depth=0; depth<8 && groupSpace.isName() && table.isDictionary(); ++depth) {
        const auto replacement=table.getKey(groupSpace.getName());
        if (replacement.isNull()) break;
        groupSpace=replacement;
    }
    std::shared_ptr<IccProfile> groupProfile;
    if (groupSpace.isArray() && groupSpace.getArrayNItems()>=2 && groupSpace.getArrayItem(0).isNameAndEquals("/ICCBased")) {
        const auto stream=groupSpace.getArrayItem(1);
        const int channels=stream.isStream() ? inum(stream.getDict().getKey("/N"),0) : 0;
        if (channels==3 || channels==4) groupProfile=nativeColors.profile(stream,channels);
    }
    const auto nativeProfile=[&](const std::shared_ptr<ColorSpace> &space,const char *key,int channels) {
        const auto explicitDefault=table.isDictionary() ? table.getKey(key) : OH::newNull();
        const bool hasDefault=!explicitDefault.isNull() && loadColorSpace(explicitDefault,resources,nativeColors,0,false)->n==channels;
        if (!hasDefault && groupProfile && groupProfile->channels==channels) return groupProfile->bytes;
        return space->icc ? space->icc->bytes : QByteArray();
    };
    QString blendDefinitions;
    for (const auto &profile:nativeColors.profiles) if (profile.second && profile.second->id==nativeBlend)
        blendDefinitions+=PdfBlend::profileDefinition(profile.second->bytes);
    const QString native=AiPrivate::toSvg(pdf,page.getObjectHandle(),error,title,&attempt,
        nativeProfile(cmyk,"/DefaultCMYK",4),nativeProfile(rgb,"/DefaultRGB",3),nativeBlend,blendDefinitions,tolerant);
    if (!native.isEmpty()) { if (report) *report=attempt; if (error) error->clear(); return nativeLayerStates(pdf,native); }
    return {};
}

QString convert(QPDF &pdf, int pageIndex, QString *error, const QString &title, bool allowEmpty = false, ImportReport *report = nullptr, const QString &documentNativeError = {}, bool readNative = true, SvgBuilder *symbolOwner = nullptr, QSizeF *symbolSize = nullptr) {
    QPDFPageDocumentHelper pages(pdf);
    auto all = pages.getAllPages();
    if (all.empty()) { if (error) *error = QStringLiteral("The PDF has no pages"); return {}; }
    pageIndex = std::clamp(pageIndex, 0, int(all.size()) - 1);
    QPDFPageObjectHelper page = all[size_t(pageIndex)];
    QString nativeError=documentNativeError;
    if (all.size()==1 && readNative) {
        ImportTiming::mark("strict native read: start");
        const QString native=nativeIllustrator(pdf,page,&nativeError,title,report);
        ImportTiming::mark(native.isEmpty() ? "strict native read: refused" : "strict native read: done");
        if(!native.isEmpty()) return native;
        ImportBudget::checkpoint();
        if (!nativeError.isEmpty() && !illustratorNoticePage(pdf, page)) {
            // The strict reader refused part of the editing data, so the saved
            // PDF artwork is the answer unless a tolerant native read draws
            // the same thing. The saved artwork is converted first: a tolerant
            // read can never cost the import its fallback.
            const QString saved=convert(pdf,pageIndex,error,title,allowEmpty,report,nativeError,false);
            ImportTiming::mark("saved PDF artwork converted");
            if (saved.isEmpty()) return saved;
            QString verdict;
            try {
                ImportBudget trial{ImportBudget::Trial{.fallbackReady = true}};
                ImportReport attempt; QString why;
                const QString candidate=nativeIllustrator(pdf,page,&why,title,&attempt,true);
                ImportTiming::mark(candidate.isEmpty() ? "tolerant native read: refused" : "tolerant native read: done");
                if (!candidate.isEmpty()) {
                    const auto check=ImportVerify::compare(candidate,saved);
                    ImportTiming::mark(check.matched ? "verification: matched" : "verification: rejected");
                    if (check.matched) {
                        if (report) {
                            *report=attempt;
                            report->add("ai.verified","changed",pageIndex+1,"Illustrator editing data",
                                QStringLiteral("Parts of the Illustrator editing data were approximated; the result was checked against the file's saved PDF artwork."));
                        }
                        if (error) error->clear();
                        return candidate;
                    }
                    verdict=check.detail;
                } else verdict=why;
            } catch (const std::exception &e) { verdict=QString::fromUtf8(e.what()); }
            while (verdict.endsWith('.')) verdict.chop(1);
            if (report && !verdict.isEmpty())
                report->add("ai.tolerant-rejected","changed",pageIndex+1,"Illustrator editing data",
                    QStringLiteral("An approximate native read was not used: %1.").arg(verdict));
            return saved;
        }
    }
    if (illustratorNoticePage(pdf, page)) {
        const QString message = nativeError.isEmpty() ? QStringLiteral("This AI contains private Illustrator data and a notice-style PDF page. Readable artwork could not be verified. Save it with Create PDF Compatible File enabled, or export a PDF/EPS.") : QStringLiteral("The private Illustrator artwork could not be read completely: %1").arg(nativeError);
        if (error) *error = message;
        if (report) report->add("ai.private-only", "unsupported", pageIndex+1, "Page", message);
        return {};
    }
    if (!nativeError.isEmpty() && report) {
        QString reason=nativeError; while (reason.endsWith('.')) reason.chop(1);
        report->add("ai.public-artwork", "changed", pageIndex+1, "Illustrator editing data",
                    QStringLiteral("The saved PDF artwork was imported because the Illustrator editing data uses an unsupported feature: %1. Some native editing structure may be expanded.").arg(reason));
    }
    else if (all.size()>1 && report && std::any_of(all.cbegin(),all.cend(),[](const QPDFPageObjectHelper &candidate) {
        const auto pieces=candidate.getObjectHandle().getKey("/PieceInfo");
        const auto illustrator=pieces.isDictionary() ? pieces.getKey("/Illustrator") : OH::newNull();
        const auto editing=illustrator.isDictionary() ? illustrator.getKey("/Private") : OH::newNull();
        return editing.isDictionary() && editing.getKey("/AIPrivateData1").isStream();
    }))
        report->add("ai.public-artwork", "changed", pageIndex+1, "Illustrator editing data",
                    QStringLiteral("The saved PDF artwork was imported because the native artboard organization could not be verified for this multipage file. Layers and shared-symbol organization may be expanded."));
    QRectF box = pageBox(page);
    // UserUnit belongs to the page itself (it is not inheritable). The
    // interpreter retains user-space geometry; the final wrapper converts
    // the whole page, including text, strokes and definitions, into points.
    const OH unit=page.getObjectHandle().getKey("/UserUnit");
    double pageScale=1;
    if(!unit.isNull()) {
        if(!unit.isNumber())throw std::runtime_error("Invalid PDF page user unit.");
        pageScale=unit.getNumericValue();
        if(!std::isfinite(pageScale) || pageScale<=0 || pageScale>75000)
            throw std::runtime_error("Unsupported PDF page user unit.");
    }
    if(pageScale!=1 && (!std::isfinite(box.width()*pageScale) || !std::isfinite(box.height()*pageScale)
        || box.width()*pageScale>1e7 || box.height()*pageScale>1e7))
        throw std::runtime_error("Scaled PDF page exceeds its dimension limit.");
    QTransform base;
    // /Rotate turns the page for viewing; the artwork comes in upright.
    const int rotate = ((toInt(std::fmod(num(page.getAttribute("/Rotate", true)), 360.0)) % 360) + 360) % 360;
    if (rotate == 90) { base = QTransform(0, -1, 1, 0, -box.y(), box.x() + box.width()); box = QRectF(0, 0, box.height(), box.width()); }
    else if (rotate == 180) { base = QTransform(-1, 0, 0, -1, box.x() * 2 + box.width(), box.y() * 2 + box.height()); }
    else if (rotate == 270) { base = QTransform(0, 1, -1, 0, box.y() + box.height(), -box.x()); box = QRectF(0, 0, box.height(), box.width()); }
    PdfColors colors; colors.report = report; colors.page = pageIndex + 1;
    colors.outputIntent(pdf.getRoot().getKey("/OutputIntents"));
    colors.outputIntent(page.getObjectHandle().getKey("/OutputIntents"));
    SvgBuilder b = symbolOwner ? symbolOwner->child() : SvgBuilder();
    // Which forms the page draws more than once: those become symbols.
    {
        struct Census final : OH::ParserCallbacks {
            OH xobjects; std::map<QPDFObjGen, int> *uses; std::vector<OH> args;
            void handleObject(OH value) override {
                ImportBudget::charge(ImportBudget::Operations, 1);
                if (!value.isOperator()) { if (args.size() < 8) args.push_back(value); return; }
                if (value.getOperatorValue() == "Do" && args.size() == 1 && args[0].isName() && xobjects.isDictionary()) {
                    const OH x = xobjects.getKey(args[0].getName());
                    if (x.isStream() && x.isIndirect() && x.getDict().getKey("/Subtype").isNameAndEquals("/Form")) ++(*uses)[x.getObjGen()];
                }
                args.clear();
            }
            void handleEOF() override {}
        } census;
        const OH resources = page.getAttribute("/Resources", true);
        census.xobjects = resources.isDictionary() ? resources.getKey("/XObject") : OH::newNull(); census.uses = &colors.formUses;
        try {
            const OH contents = page.getObjectHandle().getKey("/Contents");
            if (contents.isStream() || contents.isArray()) {
                QByteArray data;
                const int count = contents.isArray() ? contents.getArrayNItems() : 1;
                for (int i = 0; i < count && data.size() < 64LL*1024*1024; ++i) {
                    const OH part = contents.isArray() ? contents.getArrayItem(i) : contents;
                    if (part.isStream()) { data += streamBytes(part, qpdf_dl_generalized, true); data += '\n'; }
                }
                OH::parseContentStream(pdf.newStream(data.toStdString()), &census);
            }
        } catch (const std::exception &) { ImportBudget::checkpoint(); colors.formUses.clear(); }
    }
    Interp interp(b, pdf, page.getAttribute("/Resources", true), base, box, 0, colors);
    interp.run(page.getObjectHandle().getKey("/Contents"));
    if (b.isEmpty() && !allowEmpty) { if (error) *error = QStringLiteral("Page %1 has nothing OmaVector can draw").arg(pageIndex + 1); return {}; }
    OH pageGroup=page.getObjectHandle().getKey("/Group");
    QString space=pageGroup.isDictionary()?blendSpace(pageGroup.getKey("/CS"),page.getAttribute("/Resources",true),colors):QString();
    if(space.isEmpty())space=colors.inkPreview?"cmyk":"rgb";
    QSet<QString> added;
    for(const auto &encoded:colors.deviceNDefinitions)b.addDefinitions(PdfDeviceN::definition(encoded));
    for(const auto &entry:colors.profiles)if(entry.second&&!added.contains(PdfBlend::profileId(entry.second->bytes))){added.insert(PdfBlend::profileId(entry.second->bytes));b.addDefinitions(PdfBlend::profileDefinition(entry.second->bytes));}
    const bool knockout=pageGroup.isDictionary()&&pageGroup.getKey("/K").isBool()&&pageGroup.getKey("/K").getBoolValue();
    if (symbolOwner) {
        QPainterPath bounds; bounds.addRect(box);
        const auto clip=b.addClip(bounds,{});
        const auto placement=QTransform::fromTranslate(-box.x(),-box.y())*QTransform::fromScale(pageScale,pageScale);
        const auto content=QStringLiteral("<g transform=\"%1\" omavector:pdf-group=\"%2\"><g clip-path=\"url(#%3)\">%4</g></g>")
            .arg(SvgBuilder::matrix(placement),PdfBlend::group(space,true,knockout),clip,b.fragment());
        if (symbolSize) *symbolSize=box.size()*pageScale;
        symbolOwner->mergeColors(b);
        return symbolOwner->addSymbol(content,b.defs(),title);
    }
    return b.finish(box,title,QStringLiteral(" omavector:pdf-page=\"1\" omavector:pdf-group=\"%1\"").arg(PdfBlend::group(space,true,knockout)),pageScale);
}
}

// Retained ink edits share the importer’s function and colour-space evaluation.
// Rebuild only the bounded colour resource; no temporary PDF or external reader.
bool PdfDeviceN::setTint(Paint &p, const QString &defs, int sample, const QString &ink,
                         double tint, QString *error) {
    Paint prepared=p;
    if(!PdfBlend::rebuildMeshSource(prepared,defs,error))return false;
    const auto data = paint(prepared);
    const int channel = data.names.indexOf(ink);
    if (!data.valid() || sample < 0 || sample >= data.samples.size() || channel < 0 ||
        ink == "None" || !std::isfinite(tint) || tint < 0 || tint > 1)
        return false;
    if (data.samples[sample][channel] == tint)
        return true;
    try {
        // The retained function is document data: evaluate it under the same
        // node, program-size, stack and work bounds as the isolated importer.
        ImportBudget budget;
        const auto encoded = definitions(defs).value(data.definition);
        if (encoded.isEmpty())
            throw std::runtime_error("The original ink mixture is missing from this document.");
        QPDF pdf;
        pdf.emptyPDF();
        auto space = restore(pdf, encoded, data.names);
        auto meta = QJsonDocument::fromJson(QByteArray::fromBase64(prepared.pdfSource.toLatin1())).object();
        const QString savedSpace = meta.value("space").toString();
        PdfColors colors;
        // Device colour alternates may have inherited an output profile from
        // the original PDF. Its saved source space still identifies that profile.
        const QString profile = PdfBlend::profileDefinitions(defs).value(savedSpace);
        if (!profile.isEmpty()) {
            QXmlStreamReader reader("<defs xmlns:omavector=\"https://omavector.app/ns\">" + profile + "</defs>");
            if (reader.readNextStartElement() && reader.readNextStartElement()) {
                const auto bytes = QByteArray::fromBase64(reader.attributes().value("data").toLatin1());
                colors.output = colors.profile(pdf.newStream(bytes.toStdString()));
            }
        }
        auto alternate = loadColorSpace(space.getArrayItem(2), OH::newDictionary(), colors);
        auto function = PdfFunction::load(space.getArrayItem(3));
        if (!function || function->type == -1)
            throw std::runtime_error("The original ink mixture cannot be evaluated.");
        auto tints = data.samples[sample];
        tints[channel] = tint;
        const auto values = function->eval(std::vector<double>(tints.begin(), tints.end()));
        if (values.size() != size_t(alternate->n) ||
            !std::all_of(values.begin(), values.end(), [](double v) { return std::isfinite(v); }))
            throw std::runtime_error("The ink mixture returned invalid colour values.");
        const auto source = sourceColor(alternate, values);
        if (source.first != savedSpace)
            throw std::runtime_error("The original colour profile is unavailable for this ink mixture.");
        const QColor evaluated = alternate->color(values, meta.value("intent").toInt(1),
                                                  meta.value("bpc").toBool(true));
        if (!evaluated.isValid())
            throw std::runtime_error("The ink mixture could not produce a preview colour.");
        // SVG previews are eight-bit RGB, as are the snapshots used to validate
        // retained inks. Preserve transparency independently of ink coverage.
        QColor preview(evaluated.name());
        Paint next = prepared;
        QColor *color = next.kind == Paint::Color ? &next.color
                       : next.isGradient() ? &next.stops[sample].color
                       : &next.mesh.corners[sample].color;
        preview.setAlphaF(color->alphaF());
        *color = preview;
        QJsonArray row{preview.name()};
        for (double value : source.second)
            row.append(value);
        auto snapshots = meta.value("samples").toArray();
        snapshots[sample] = row;
        meta["samples"] = snapshots;
        QJsonArray inkRow;
        for (double value : tints)
            inkRow.append(value);
        auto rows = meta.value("inkSamples").toArray();
        rows[sample] = inkRow;
        meta["inkSamples"] = rows;
        next.pdfSource = QString::fromLatin1(QJsonDocument(meta).toJson(QJsonDocument::Compact).toBase64());
        if (!paint(next).valid())
            throw std::runtime_error("This paint no longer matches its retained ink mixture.");
        p = std::move(next);
        return true;
    } catch (const std::exception &e) {
        if (error)
            *error = QString::fromUtf8(e.what());
        return false;
    }
}

namespace {
// The single character a PDF font shows for each code of a string, or an
// empty string where it is unknown (several characters, unmapped codes).
struct KerningFont {
    bool usable = false, type0 = false;
    CMap encoding;
    std::map<int, QString> unicode;   // ToUnicode, else Differences
    int baseEncoding = 0;             // 0 standard, 1 WinAnsi, 2 MacRoman
    QByteArray identity;
    QList<std::pair<quint32, QString>> decode(const QByteArray &bytes) const {
        QList<std::pair<quint32, QString>> out;
        for (int offset = 0; offset < bytes.size();) {
            quint32 code = 0;
            if (type0) { code = encoding.next(bytes, offset); if (code == 0xffffffffu) { out.append(std::make_pair(code, QString())); continue; } }
            else code = uchar(bytes[offset++]);
            QString text;
            if (auto it = unicode.find(int(code)); it != unicode.end()) text = it->second;
            else if (!type0) text = baseEncoding == 1 ? winAnsiChar(int(code))
                : baseEncoding == 2 ? (code >= 128 ? glyphToUnicode(QString::fromLatin1(kMacRomanHigh[code - 128])) : code >= 32 ? QString(QChar(code)) : QString())
                : standardEncodingChar(int(code));
            out.append(std::make_pair(code, text));
        }
        return out;
    }
};
KerningFont kerningFont(OH font) {
    KerningFont f;
    if (!font.isDictionary()) return f;
    const QString subtype = name(font.getKey("/Subtype"));
    if (subtype == QLatin1String("/Type3")) return f;
    OH descriptor = font.getKey("/FontDescriptor");
    if (subtype == QLatin1String("/Type0")) {
        f.type0 = true;
        const OH children = font.getKey("/DescendantFonts");
        if (!children.isArray() || children.getArrayNItems() != 1 || !font.getKey("/ToUnicode").isStream()) return f;
        const OH child = children.getArrayItem(0);
        descriptor = child.isDictionary() ? child.getKey("/FontDescriptor") : OH::newNull();
        f.encoding = readCMap(font.getKey("/Encoding"));
        if (f.encoding.spaces.isEmpty() || f.encoding.incomplete || f.encoding.vertical) return f;
    } else {
        const OH enc = font.getKey("/Encoding");
        const OH base = enc.isName() ? enc : enc.isDictionary() ? enc.getKey("/BaseEncoding") : OH::newNull();
        const QString be = name(base);
        f.baseEncoding = be == QLatin1String("/WinAnsiEncoding") ? 1 : be == QLatin1String("/MacRomanEncoding") ? 2 : 0;
        if (enc.isDictionary() && enc.getKey("/Differences").isArray()) {
            const OH diff = enc.getKey("/Differences"); int code = 0;
            for (int i = 0; i < diff.getArrayNItems() && i < 4096; ++i) {
                const OH item = diff.getArrayItem(i);
                if (item.isNumber()) code = toInt(item.getNumericValue());
                else if (item.isName()) { const QString u = glyphToUnicode(name(item).mid(1)); if (!u.isEmpty()) f.unicode[code] = u; ++code; }
            }
        }
    }
    if (!descriptor.isDictionary() || !descriptor.getKey("/FontName").isName()) return f;
    QByteArray key = QByteArray::fromStdString(descriptor.getKey("/FontName").getName()).mid(1);
    while (key.size() > 7 && key[6] == '+' && std::all_of(key.cbegin(), key.cbegin() + 6, [](char c) { return c >= 'A' && c <= 'Z'; })) key.remove(0, 7);
    if (key.isEmpty() || key.size() > 512) return f;
    const OH toUnicode = font.getKey("/ToUnicode");
    if (toUnicode.isStream()) {
        try { BoundedBytes data(4*1024*1024); if (pipeDecoded(toUnicode, &data, qpdf_dl_generalized)) { std::map<int,QString> map; parseToUnicode(data.bytes, map); for (auto &kv : map) f.unicode[kv.first] = kv.second; } }
        catch (const std::exception &) { return f; }
    }
    f.identity = key; f.usable = true;
    return f;
}
class KerningScan final : public OH::ParserCallbacks {
public:
    struct Learned { QHash<quint64, qreal> pairs; QSet<quint64> ambiguous; QSet<quint64> fromFactored; };
    KerningScan(QMap<QByteArray, Learned> &learned, QMap<QPair<int,int>, KerningFont> &fonts, QSet<QPair<int,int>> &visited, OH resources, int depth)
        : m_learned(learned), m_fonts(fonts), m_visited(visited), m_resources(resources), m_depth(depth) {}
    void handleObject(OH value) override {
        ImportBudget::charge(ImportBudget::Operations, 1);
        if (!value.isOperator()) { if (m_operands.size() < 64) m_operands.push_back(value); return; }
        const std::string op = value.getOperatorValue();
        const auto operands = std::move(m_operands); m_operands.clear();
        const auto number = [&](size_t i) { return i < operands.size() && operands[i].isNumber() ? operands[i].getNumericValue() : 0.; };
        if (op == "q") { if (m_saved.size() < 64) m_saved.push_back(m_state); }
        else if (op == "Q") { if (!m_saved.empty()) { m_state = m_saved.back(); m_saved.pop_back(); } }
        else if (op == "Tc" && operands.size() == 1) m_state.charSpacing = number(0);
        else if (op == "Tw" && operands.size() == 1) m_state.wordSpacing = number(0);
        else if (op == "Tz" && operands.size() == 1) m_state.scale = number(0);
        else if (op == "\"" && operands.size() == 3) { m_state.wordSpacing = number(0); m_state.charSpacing = number(1); if (operands[2].isString()) show({operands[2]}); }
        else if (op == "Tf" && operands.size() == 2 && operands[0].isName()) { m_state.font = font(operands[0].getName()); m_state.fontSize = number(1); }
        else if ((op == "Tj" || op == "'") && operands.size() == 1 && operands[0].isString()) show({operands[0]});
        else if (op == "TJ" && operands.size() == 1 && operands[0].isArray()) show(operands[0].getArrayAsVector());
        else if (op == "Do" && operands.size() == 1 && operands[0].isName() && m_depth < 12) {
            const OH xobjects = m_resources.isDictionary() ? m_resources.getKey("/XObject") : OH::newNull();
            const OH form = xobjects.isDictionary() ? xobjects.getKey(operands[0].getName()) : OH::newNull();
            if (!form.isStream() || !form.getDict().getKey("/Subtype").isNameAndEquals("/Form") || !form.isIndirect()) return;
            const QPair<int,int> id(form.getObjectID(), form.getGeneration());
            if (m_visited.contains(id)) return;
            m_visited.insert(id);
            const OH own = form.getDict().getKey("/Resources");
            KerningScan inner(m_learned, m_fonts, m_visited, own.isDictionary() ? own : m_resources, m_depth + 1);
            inner.m_state = m_state;
            OH::parseContentStream(form, &inner);
        }
    }
    void handleEOF() override {}
private:
    struct State { const KerningFont *font = nullptr; double charSpacing = 0, wordSpacing = 0, fontSize = 0, scale = 100; };
    const KerningFont *font(const std::string &resource) {
        const OH fonts = m_resources.isDictionary() ? m_resources.getKey("/Font") : OH::newNull();
        const OH object = fonts.isDictionary() ? fonts.getKey(resource) : OH::newNull();
        if (!object.isDictionary() || !object.isIndirect()) return nullptr;
        const QPair<int,int> id(object.getObjectID(), object.getGeneration());
        if (!m_fonts.contains(id)) { if (m_fonts.size() >= 4096) return nullptr; m_fonts.insert(id, kerningFont(object)); }
        const auto &found = m_fonts[id];
        return found.usable ? &found : nullptr;
    }
    void show(const std::vector<OH> &items) {
        // Horizontal scaling (Tz) changes glyph advance space. Plain uniform
        // tracking (Tc != 0 with Tw == 0) leaves TJ numbers as exact pair
        // kerning in thousandths of an em. Illustrator also factors a negative
        // kerning value k into `-k Tc +k Tw` (so spaces keep width), emitting
        // compensating TJ adjustments ≈ -k*1000 on unkerned pairs to cancel Tc
        // back to ~0; recover `kern = Tc/Tfs - TJ/1000` only when the run shows
        // such a cancelling TJ pair, skipping authored tracking runs (`t Tc -t Tw`
        // without cancellation) and all other non-zero Tw runs.
        if (!m_state.font || m_state.scale != 100) return;
        double factored = 0;
        if (m_state.wordSpacing != 0) {
            if (!(m_state.fontSize > 0) || !(m_state.charSpacing < 0)
                || std::abs(m_state.charSpacing + m_state.wordSpacing) > 1e-4 * m_state.fontSize) return;
            factored = m_state.charSpacing / m_state.fontSize;
            bool cancelled = false;
            for (const auto &item : items) {
                if (item.isNumber()) {
                    const double g = -item.getNumericValue() / 1000.;
                    if (g > 0 && std::abs(g + factored) <= .0012) { cancelled = true; break; }
                }
            }
            if (!cancelled) return;
        }
        auto &learned = m_learned[m_state.font->identity];
        QString previous; double gap = 0; bool havePrevious = false;
        for (const auto &item : items) {
            if (item.isNumber()) { gap += -item.getNumericValue() / 1000.; continue; }
            if (!item.isString()) { havePrevious = false; continue; }
            for (const auto &[code, text] : m_state.font->decode(QByteArray::fromStdString(item.getStringValue()))) {
                const auto ucs = text.toUcs4();
                const bool single = ucs.size() == 1 && !QChar::isSpace(ucs[0]) && ucs[0] >= 32;
                if (havePrevious && single && learned.pairs.size() < 65536) {
                    const auto first = previous.toUcs4();
                    const quint64 key = (quint64(first[0]) << 32) | ucs[0];
                    const double pairGap = gap + factored;
                    // Illustrator formats Tc to 3 decimal places (0.001 em) and
                    // TJ to 0.1/1000 em (0.0001 em), so a factored Tc+TJ pair
                    // can differ from a plain TJ pair by up to ~0.0006 em, and
                    // two plain TJ instances can differ by 0.5/1000 em.
                    if (auto it = learned.pairs.find(key); it == learned.pairs.end()) {
                        learned.pairs.insert(key, pairGap);
                        if (factored != 0) learned.fromFactored.insert(key);
                    } else {
                        const double tol = (factored != 0 || learned.fromFactored.contains(key)) ? .0012 : .0006;
                        if (std::abs(*it - pairGap) > tol) learned.ambiguous.insert(key);
                        else if (factored == 0) { *it = pairGap; learned.fromFactored.remove(key); }
                    }
                }
                havePrevious = single; previous = single ? text : QString(); gap = 0;
            }
        }
    }
    QMap<QByteArray, Learned> &m_learned;
    QMap<QPair<int,int>, KerningFont> &m_fonts;
    QSet<QPair<int,int>> &m_visited;
    OH m_resources;
    int m_depth;
    State m_state;
    std::vector<State> m_saved;
    std::vector<OH> m_operands;
};
}

QMap<QByteArray, QHash<quint64, qreal>> PdfImport::textKerning(QPDF &pdf) {
    QMap<QByteArray, KerningScan::Learned> learned;
    QMap<QPair<int,int>, KerningFont> fonts;
    QSet<QPair<int,int>> visited;
    QPDFPageDocumentHelper pages(pdf);
    for (auto &page : pages.getAllPages()) {
        ImportBudget::checkpoint();
        KerningScan scan(learned, fonts, visited, page.getAttribute("/Resources", false), 0);
        try { page.parseContents(&scan); }
        catch (const std::exception &) { ImportBudget::checkpoint(); }   // a damaged stream teaches what it showed so far
    }
    QMap<QByteArray, QHash<quint64, qreal>> result;
    for (auto it = learned.begin(); it != learned.end(); ++it) {
        for (const auto key : it->ambiguous) it->pairs.remove(key);
        if (!it->pairs.isEmpty()) result.insert(it.key(), it->pairs);
    }
    return result;
}

QMap<quint32,quint32> PdfImport::unicodeGlyphs(QPDFObjectHandle font, const PdfFontProgram &program) {
    if(!font.isDictionary() || !font.getKey("/Subtype").isNameAndEquals("/Type0"))return {};
    const auto children=font.getKey("/DescendantFonts"),toUnicode=font.getKey("/ToUnicode");
    if(!children.isArray() || children.getArrayNItems()!=1 || !toUnicode.isStream())return {};
    const auto child=children.getArrayItem(0);if(!child.isDictionary())return {};
    const auto encoding=readCMap(font.getKey("/Encoding"));if(encoding.incomplete || encoding.vertical)return {};
    BoundedBytes unicode(4*1024*1024);if(!pipeDecoded(toUnicode,&unicode,qpdf_dl_generalized))return {};
    std::map<int,QString> characters;parseToUnicode(unicode.bytes,characters);
    const bool truetype=child.getKey("/Subtype").isNameAndEquals("/CIDFontType2");
    const auto map=child.getKey("/CIDToGIDMap");BoundedBytes glyphMap(131072);
    if(truetype && map.isStream()) {if(!pipeDecoded(map,&glyphMap,qpdf_dl_generalized) || glyphMap.bytes.size()%2)return {};}
    else if(truetype && !map.isNull() && !map.isNameAndEquals("/Identity"))return {};
    QMap<quint32,quint32> result;QSet<quint32> ambiguous;
    for(const auto &[code,text]:characters) {
        ReadBudget::checkpoint();const auto scalars=text.toUcs4();if(scalars.size()!=1 || !scalars[0] || QChar::isSurrogate(scalars[0]))continue;
        const int cid=encoding.cid(quint32(code));if(cid<=0 || cid>65535)continue;
        const int glyph=truetype?(map.isStream()?(cid*2+2<=glyphMap.bytes.size()?qFromBigEndian<quint16>(glyphMap.bytes.constData()+cid*2):0):cid):program.glyphForCid(cid);
        if(glyph<=0)continue;const quint32 scalar=scalars[0];
        if(ambiguous.contains(scalar))continue;
        if(result.contains(scalar) && result.value(scalar)!=quint32(glyph)){result.remove(scalar);ambiguous.insert(scalar);}
        else result.insert(scalar,glyph);
    }
    return result;
}

bool PdfImport::looksLikePdf(const QByteArray &head) { return head.left(1024).contains("%PDF-"); }

int PdfImport::pageCount(const QString &path, QString *error) {
    try {
        QPDF pdf; pdf.processFile(path.toStdString().c_str());
        return int(QPDFPageDocumentHelper(pdf).getAllPages().size());
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return 0; }
}

QString PdfImport::toSvg(const QString &path, int page, QString *error, ImportReport *report) {
    ImportBudget budget;
    if (report) *report = {QFileInfo(path).fileName(), "PDF", 1};
    try {
        QPDF pdf; pdf.setSuppressWarnings(true); pdf.processFile(path.toStdString().c_str());
        return convert(pdf, page - 1, error, QFileInfo(path).fileName(), false, report);
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return {}; }
}

QString PdfImport::toSvg(const QByteArray &bytes, int page, QString *error, const QString &title, ImportReport *report) {
    ImportBudget budget;
    if (report) *report = {title.isEmpty() ? QStringLiteral("PDF artwork") : title, "PDF", 1};
    try {
        QPDF pdf; pdf.setSuppressWarnings(true); pdf.processMemoryFile("pdf", bytes.constData(), size_t(bytes.size()));
        return convert(pdf, page - 1, error, title, false, report);
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return {}; }
}

QString PdfImport::toSymbol(const QByteArray &bytes, SvgBuilder &owner, QSizeF *size, QString *error, ImportReport *report) {
    ImportBudget budget;
    ReadBudget::NodeScope depth;
    try {
        QPDF pdf; pdf.setSuppressWarnings(true); pdf.processMemoryFile("embedded-pdf",bytes.constData(),size_t(bytes.size()));
        if (QPDFPageDocumentHelper(pdf).getAllPages().size()!=1)
            throw std::runtime_error("Embedded Illustrator PDF artwork must contain one page.");
        return convert(pdf,0,error,QStringLiteral("Embedded PDF artwork"),true,report,{},false,&owner,size);
    } catch (const std::exception &e) { if (error) *error=QString::fromUtf8(e.what()); return {}; }
}

QStringList PdfImport::allPages(const QByteArray &bytes, QString *error, const QString &title, ImportReport *report) {
    ImportBudget budget;
    if (report) *report = {title.isEmpty() ? QStringLiteral("PDF artwork") : title, "PDF", 0};
    try {
        QPDF pdf; pdf.setSuppressWarnings(true); pdf.processMemoryFile("artwork", bytes.constData(), size_t(bytes.size()));
        const auto pages = QPDFPageDocumentHelper(pdf).getAllPages();
        if (pages.empty() || pages.size() > 256) { if (error) *error = QStringLiteral("Document opening supports 1–256 pages."); return {}; }
        if (report) report->pages = int(pages.size());
        QString documentNativeError;
        std::optional<QPDFPageObjectHelper> programPage;
        // One editing program describes the whole Illustrator document. It
        // can be shared by every public page, or accompany a single notice
        // page for a private-only file. Never expand it once per artboard.
        if(pages.size()>1) {
            for(auto page:pages) {
                const auto pieces=page.getObjectHandle().getKey("/PieceInfo");
                const auto illustrator=pieces.isDictionary() ? pieces.getKey("/Illustrator") : OH::newNull();
                const auto editing=illustrator.isDictionary() ? illustrator.getKey("/Private") : OH::newNull();
                if(!editing.isDictionary() || !editing.getKey("/AIPrivateData1").isStream()) continue;
                bool shared=true;
                const auto keys=editing.getKeys();
                for(auto other:pages) {
                    const auto info=other.getObjectHandle().getKey("/PieceInfo");
                    const auto ai=info.isDictionary() ? info.getKey("/Illustrator") : OH::newNull();
                    const auto data=ai.isDictionary() ? ai.getKey("/Private") : OH::newNull();
                    if(!data.isDictionary() || data.getKeys()!=keys) {shared=false;break;}
                    for(const auto &key:keys) if(key.starts_with("/AIPrivateData") && !data.getKey(key).isSameObjectAs(editing.getKey(key))) {shared=false;break;}
                    if(!shared) break;
                }
                if(!shared) {documentNativeError=QStringLiteral("the PDF pages do not share one native editing program");break;}
                ImportReport attempt; programPage=page;
                const QString native=nativeIllustrator(pdf,page,&documentNativeError,title,&attempt);
                if(!native.isEmpty()) {
                    QXmlStreamReader reader(native);reader.readNextStartElement();
                    if(attempt.pages==int(pages.size()) && reader.attributes().value("https://omavector.app/ns","ai-document")==QLatin1String("1")) {
                        if(report) *report=attempt;
                        if(error) error->clear();
                        return {native};
                    }
                    documentNativeError=QStringLiteral("the native artboards do not match the public page count");
                }
                // Failed native decoding falls back to complete public pages;
                // the notice-page check prevents importing a warning.
                break;
            }
        }
        for (auto page : pages) if (pages.size()>1 && illustratorNoticePage(pdf, page)) {
            if (error) *error = QStringLiteral("This AI contains private Illustrator data and a notice-style PDF page. Readable artwork could not be verified. Save it with Create PDF Compatible File enabled, or export a PDF/EPS.");
            return {};
        }
        QStringList result; qsizetype size = 0;
        for (size_t i = 0; i < pages.size(); ++i) {
            QString svg = convert(pdf, int(i), error, title, true, report,documentNativeError);
            ImportBudget::checkpoint();
            if (svg.isEmpty()) return {};
            size += svg.size();
            if (size > 512LL*1024*1024) { if (error) *error = QStringLiteral("The converted artwork exceeds the document size limit."); return {}; }
            result.append(std::move(svg));
        }
        if (programPage && !documentNativeError.isEmpty()) {
            // The strict reader refused the shared editing program, so the
            // saved pages are the answer unless a tolerant native read draws
            // every artboard the way its page is drawn. The pages were
            // converted first: a tolerant read can never cost the import its
            // fallback.
            QString verdict;
            try {
                ImportBudget trial{ImportBudget::Trial{.fallbackReady = true}};
                ImportReport attempt; QString why;
                const QString candidate=nativeIllustrator(pdf,*programPage,&why,title,&attempt,true);
                if (candidate.isEmpty()) verdict=why;
                else {
                    QXmlStreamReader reader(candidate); reader.readNextStartElement();
                    if (attempt.pages!=int(pages.size()) || reader.attributes().value("https://omavector.app/ns","ai-document")!=QLatin1String("1"))
                        verdict=QStringLiteral("the native artboards do not match the public page count");
                    else {
                        const auto check=ImportVerify::compareArtboards(candidate,result);
                        if (check.matched) {
                            if (report) {
                                *report=attempt;
                                report->add("ai.verified","changed",1,"Illustrator editing data",
                                    QStringLiteral("Parts of the Illustrator editing data were approximated; the result was checked against the file's saved PDF artwork."));
                            }
                            if (error) error->clear();
                            return {candidate};
                        }
                        verdict=check.detail;
                    }
                }
            } catch (const std::exception &e) { verdict=QString::fromUtf8(e.what()); }
            while (verdict.endsWith('.')) verdict.chop(1);
            if (report && !verdict.isEmpty())
                report->add("ai.tolerant-rejected","changed",1,"Illustrator editing data",
                    QStringLiteral("An approximate native read was not used: %1.").arg(verdict));
        }
        return result;
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return {}; }
}
