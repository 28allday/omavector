#include "aiprivate.h"
#include "psimport.h"
#include "pdfimport.h"
#include "pdffont.h"
#include "document.h"
#include "printpdf.h"
#include <QRawFont>
#include <QXmlStreamReader>
#include <QJsonDocument>
#include <QJsonObject>
#include "psrecords.h"
#include "readbudget.h"
#include <QTemporaryFile>
#include <QSet>
#include <QRegularExpression>
#include <QtEndian>
#include <lcms2.h>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/Pipeline.hh>
#include <zstd.h>
#include <zlib.h>
#include <array>
#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <stdexcept>

namespace {
constexpr qint64 ArchiveLimit = 512LL * 1024 * 1024;
constexpr qint64 ExpandedLimit = 1024LL * 1024 * 1024;
constexpr qint64 ProfileLimit = 16LL * 1024 * 1024;
QByteArray documentProfile(const QByteArray &setup);
void spoolBytes(QFile &file, const char *data, qint64 size, qint64 limit) {
    ImportBudget::checkpoint();
    if (size < 0 || size > limit - file.pos()) throw std::runtime_error("Illustrator editing data exceeds its decoding limit.");
    if (file.write(data, size) != size) throw std::runtime_error("Cannot spool Illustrator editing data.");
}
class Spool final : public Pipeline {
public:
    explicit Spool(QFile &file, qint64 limit = ArchiveLimit) : Pipeline("Illustrator editing data", nullptr), file(file), limit(limit) {}
    void write(const unsigned char *data, size_t n) override { spoolBytes(file, reinterpret_cast<const char *>(data), qint64(n), limit); }
    void finish() override {}
    QFile &file;
    qint64 limit;
};
// Decode only fonts referenced by native stories, not every font resource.
// Distinct subsets with the same source identity must not silently replace
// one another: subsets are not merged.
PsImport::FontProvider nativeFonts(QPDF &pdf, QPDFObjectHandle privateData) {
    using OH=QPDFObjectHandle;
    struct Fonts { QMap<QByteArray,QList<OH>> streams;QSet<QByteArray> originals;QList<std::pair<OH,OH>> owners;QMap<QByteArray,QByteArray> decoded;qint64 total=0;
        QPDF *pdf=nullptr;std::optional<QMap<QByteArray,QHash<quint64,qreal>>> kerning; };
    auto fonts=std::make_shared<Fonts>();int count=0;fonts->pdf=&pdf;
    const auto originals=privateData.getKey("/OmaVectorFontPrograms");
    if(!originals.isNull()) {
        if(!originals.isDictionary() || originals.getKeys().size()>512)throw std::runtime_error("Invalid original Illustrator font resources.");
        for(const auto &name:originals.getKeys()) {
            const auto key=QByteArray::fromStdString(name).mid(1);const auto stream=originals.getKey(name);
            if(key.isEmpty() || key.size()>512 || !stream.isStream())throw std::runtime_error("Invalid original Illustrator font resource.");
            fonts->originals.insert(key);fonts->streams[key].append(stream);++count;
        }
    }
    for(auto object:pdf.getAllObjects()) {
        ImportBudget::checkpoint();
        if(object.isDictionary() && object.getKey("/Subtype").isNameAndEquals("/Type0")) {
            const auto children=object.getKey("/DescendantFonts");
            if(children.isArray() && children.getArrayNItems()==1) {
                const auto child=children.getArrayItem(0);
                const auto descriptor=child.isDictionary()?child.getKey("/FontDescriptor"):OH::newNull();
                if(descriptor.isDictionary()) {
                    auto stream=descriptor.getKey("/FontFile2");if(!stream.isStream())stream=descriptor.getKey("/FontFile3");
                    if(stream.isStream())fonts->owners.append({stream,object});
                    if(fonts->owners.size()>4096)throw std::runtime_error("Too many embedded Illustrator font mappings.");
                }
            }
        }
        if(!object.isDictionary() || !object.getKey("/Type").isNameAndEquals("/FontDescriptor"))continue;
        auto name=object.getKey("/FontName");if(!name.isName())continue;
        QByteArray key=QByteArray::fromStdString(name.getName()).mid(1);
        while(key.size()>7 && key[6]=='+' && std::all_of(key.cbegin(),key.cbegin()+6,[](char c){return c>='A' && c<='Z';}))key.remove(0,7);
        if(key.isEmpty() || key.size()>512)continue;
        if(fonts->originals.contains(key))continue;
        OH stream=object.getKey("/FontFile2");if(!stream.isStream())stream=object.getKey("/FontFile3");if(!stream.isStream())stream=object.getKey("/FontFile");
        if(!stream.isStream())continue;
        auto &streams=fonts->streams[key];
        if(std::any_of(streams.cbegin(),streams.cend(),[&](auto existing){return existing.isSameObjectAs(stream);}))continue;
        if(++count>512)throw std::runtime_error("Too many embedded Illustrator font resources.");
        streams.append(stream);
    }
    return [fonts](const QByteArray &name) {
        QByteArray key=name;if(!fonts->streams.contains(key) && key.startsWith('_'))key.remove(0,1);
        if(!fonts->streams.contains(key))return QByteArray();
        if(fonts->decoded.contains(key))return fonts->decoded.value(key);
        QByteArray result;
        for(auto stream:fonts->streams.value(key)) {
            QTemporaryFile file;if(!file.open())throw std::runtime_error("Cannot spool an embedded Illustrator font.");
            Spool sink(file,std::min<qint64>(16*1024*1024,64*1024*1024-fonts->total));bool filtered=false;
            if(!stream.pipeStreamData(&sink,&filtered,0,qpdf_dl_specialized,true))throw std::runtime_error("Cannot decode an embedded Illustrator font.");
            file.seek(0);auto bytes=file.readAll();
            if(bytes.isEmpty())throw std::runtime_error("Empty embedded Illustrator font.");
            PdfFontProgram program(bytes);QMap<quint32,quint32> mapping;
            if(fonts->originals.contains(key)) {
                auto identity=program.postScriptName();
                while(identity.size()>7 && identity[6]=='+' && std::all_of(identity.cbegin(),identity.cbegin()+6,[](char c){return c>='A' && c<='Z';}))identity.remove(0,7);
                if(identity!=key)throw std::runtime_error("Original Illustrator font identity does not match its resource.");
            }
            for(const auto &[source,owner]:fonts->owners)if(source.isSameObjectAs(stream)) {
                const auto recovered=PdfImport::unicodeGlyphs(owner,program);
                for(auto it=recovered.cbegin();it!=recovered.cend();++it) {
                    if(mapping.contains(it.key()) && mapping.value(it.key())!=it.value())throw std::runtime_error("Conflicting embedded Illustrator character mappings.");
                    mapping.insert(it.key(),it.value());
                }
            }
            if(!mapping.isEmpty()) {
                bytes=program.isolatedOpenType(QStringLiteral("OmaVector PDF Font"),mapping);
                if(bytes.isEmpty())throw std::runtime_error("Invalid embedded Illustrator character map.");
            }
            if(bytes.size()>16*1024*1024 || bytes.size()>64*1024*1024-fonts->total)throw std::runtime_error("Embedded Illustrator fonts exceed their size limit.");
            if(!result.isEmpty() && result!=bytes)throw std::runtime_error("Conflicting embedded Illustrator font subsets.");
            fonts->total+=bytes.size();ImportBudget::charge(ImportBudget::Decoded,bytes.size());result=bytes;
        }
        // A subset program has usually lost its kerning; the PDF copy's own
        // text still shows it (Illustrator writes pairs as TJ adjustments).
        // Teach a program with no kerning or variation tables the pairs shown
        // in its font, between characters it maps. Without this, text whose
        // font is not installed lays out wider than it was designed.
        if(!result.isEmpty()) {
            const QRawFont raw(result,1000,QFont::PreferNoHinting);
            if(raw.isValid() && raw.fontTable("fvar").isEmpty() && raw.fontTable("GPOS").isEmpty()
               && raw.fontTable("kern").isEmpty() && raw.fontTable("kerx").isEmpty()) {
                if(!fonts->kerning)fonts->kerning=PdfImport::textKerning(*fonts->pdf);
                const auto shown=fonts->kerning->value(key);const qreal units=raw.unitsPerEm();
                QMap<quint32,qreal> pairs;
                if(units>=16 && units<=16384)for(auto it=shown.cbegin();it!=shown.cend();++it) {
                    const qreal amount=std::round(it.value()*units);if(amount==0 || std::abs(amount)>2*units)continue;
                    const char32_t chars[2]={char32_t(it.key()>>32),char32_t(it.key()&0xffffffffu)};
                    const auto glyphs=raw.glyphIndexesForString(QString::fromUcs4(chars,2));
                    if(glyphs.size()!=2 || !glyphs[0] || !glyphs[1])continue;
                    pairs.insert((glyphs[0]<<16)|glyphs[1],amount/units);
                }
                if(!pairs.isEmpty()) {
                    const auto kerned=PdfFontProgram(result).withLayoutMetrics(pairs);
                    if(!kerned.isEmpty() && kerned.size()<=16*1024*1024){fonts->total+=kerned.size()-result.size();result=kerned;}
                }
            }
        }
        fonts->decoded.insert(key,result);return result;
    };
}
// ATE text refers to simple paint styles by an anonymous name. Keep only
// those small definitions and bounded active-style candidates. The interpreter
// admits only supported complete styles; large unused effect libraries are dropped.
class SimpleStyles {
public:
    void append(const char *data, qsizetype size) {
        pending.append(data,size);
        while (true) {
            qsizetype end=-1;
            for (qsizetype i=0; i<pending.size(); ++i) if (pending[i]=='\r' || pending[i]=='\n') {end=i;break;}
            if (end<0) { if (pending.size()>65536) { pending.clear(); discardLine=true; block.clear(); capturing=false; } break; }
            const QByteArray row=pending.left(end).trimmed(); pending.remove(0,end+1);
            if (discardLine) { discardLine=false; continue; }
            if (row=="/KnownStyle :") { block=row+'\n'; capturing=true; simple=false; active=false; execution=false; continue; }
            if (!capturing) continue;
            if (block.size()+row.size()>65536) { block.clear(); capturing=false; continue; }
            block+=row+'\n';
            if (row=="/SimpleStyle :") simple=true;
            if (row=="/ActiveStyle :") active=true;
            if (row=="/Execution ;") execution=true;
            if (row=="/Def ;" && (!active || execution)) {
                if ((simple || active) && total+block.size()<16*1024*1024) {
                    output+="%AI9_BeginArtStyles\n"+block+"%AI9_EndArtStyles\n"; total+=block.size();
                }
                block.clear(); capturing=false;
            }
        }
    }
    QByteArray take() { QByteArray result; result.swap(output); return result; }
private:
    QByteArray pending,block,output; qsizetype total=0; bool capturing=false,simple=false,active=false,execution=false,discardLine=false;
};
// Discard unused setup libraries as they decompress. The complete expanded
// stream is bounded, but never becomes one giant allocation or temporary file.
class DrawingSpool {
public:
    explicit DrawingSpool(QFile &file, const QSet<QByteArray> &symbols) : file(file), symbols(symbols) {}
    void append(const char *data, qsizetype size) {
        ImportBudget::checkpoint();
        if (size > ExpandedLimit-total) throw std::runtime_error("Illustrator expansion exceeds 1 GiB.");
        total+=size; pending.append(data,size);
        while (!pending.isEmpty()) {
            if (state==Body) { flushBytes(pending.size()); break; }
            if (state==Search) {
                qsizetype at=-1; State next=Search; QByteArray marker;
                for (const auto &candidate : {QByteArray("%%EndSetup"),QByteArray("%AI5_BeginGradient"),QByteArray("%AI11_BeginTextDocument"),QByteArray("%AI14_BeginSymbol"),QByteArray("%AI10_BeginSymbol"),QByteArray("%AI9_BeginArtStyles"),QByteArray("%AI9_BeginDocumentData"),QByteArray("%AI3_BeginEncoding"),QByteArray("%AI3_EndEncoding")}) {
                    const qsizetype found=PsRecords::find(pending,candidate,0,true);
                    if (found>=0 && (at<0 || found<at)) { at=found; marker=candidate; }
                }
                if (at<0) { pending=pending.right(32); break; }
                if (marker=="%AI3_EndEncoding") throw std::runtime_error("Unmatched Illustrator font encoding terminator.");
                next=marker=="%%EndSetup" ? Body : marker=="%AI5_BeginGradient" ? Gradient : marker=="%AI11_BeginTextDocument" ? Text : marker=="%AI9_BeginArtStyles" ? Styles : marker=="%AI9_BeginDocumentData" ? DocumentData : marker=="%AI3_BeginEncoding" ? Encoding : SymbolName;
                documentBytes=0; encodingBlockBytes=0;
                if (next==Encoding && ++encodingCount>PsRecords::EncodingCountLimit) throw std::runtime_error("Too many Illustrator font encodings.");
                pending.remove(0,at); state=next; continue;
            }
            if (state==SymbolName) {
                const qsizetype nameStart=pending.indexOf('(');
                qsizetype nameEnd=nameStart;
                if (nameStart>=0) while (nameEnd<pending.size() && pending[nameEnd]!='\r' && pending[nameEnd]!='\n') ++nameEnd;
                if (nameStart<0 || nameEnd==pending.size()) {
                    if (pending.size()>65536) throw std::runtime_error("Invalid Illustrator symbol name.");
                    break;
                }
                state=symbols.contains(pending.mid(nameStart,nameEnd-nameStart).trimmed()) ? Symbol : SkipSymbol;
            }
            const QByteArray end=state==Header ? "%%EndComments" : state==Gradient ? "%AI5_EndGradient" : state==Text ? "%AI11_EndTextDocument" : state==Styles ? "%AI9_EndArtStyles" : state==DocumentData ? "%AI9_EndDocumentData" : state==Encoding ? "%AI3_EndEncoding" : "%AI10_EndSymbol";
            const qsizetype at=PsRecords::find(pending,end,0,true);
            if (at<0) {
                if (pending.size()>end.size()) {
                    if (state==SkipSymbol) pending=pending.right(end.size());
                    else flushBytes(pending.size()-end.size());
                }
                break;
            }
            if (state==SkipSymbol) pending.remove(0,at+end.size());
            else { flushBytes(at+end.size()); if (state==Styles) { styles.append("\n",1); writeStyles(); } spoolBytes(file,"\n",1,128LL*1024*1024); }
            state=Search;
        }
    }
    void finish() {
        if (state==Encoding) throw std::runtime_error("Truncated Illustrator font encoding.");
        if (state!=Body) throw std::runtime_error("Truncated Illustrator setup.");
    }
private:
    enum State { Header, Search, Gradient, Text, Styles, DocumentData, Encoding, SymbolName, Symbol, SkipSymbol, Body } state=Header;
    QFile &file; QByteArray pending; qint64 total=0, documentBytes=0, encodingBytes=0, encodingBlockBytes=0; int encodingCount=0;
    SimpleStyles styles;
    const QSet<QByteArray> &symbols;
    void writeStyles() { const auto output=styles.take(); spoolBytes(file,output.constData(),output.size(),128LL*1024*1024); }
    void flushBytes(qsizetype n) {
        if (state==Encoding && ((encodingBlockBytes+=n)>PsRecords::EncodingBlockLimit || (encodingBytes+=n)>PsRecords::EncodingTotalLimit))
            throw std::runtime_error("Illustrator font encodings exceed their decoding limit.");
        if (state==DocumentData && (documentBytes+=n)>24LL*1024*1024)
            throw std::runtime_error("Illustrator document metadata exceeds 24 MiB.");
        if (state==Styles) { styles.append(pending.constData(),n); writeStyles(); }
        else spoolBytes(file,pending.constData(),n,state==Body ? ExpandedLimit : 128LL*1024*1024);
        pending.remove(0,n);
    }
};
void decompress(QFile &input, QFile &output, bool zstandard, const QSet<QByteArray> &symbols = {}, const QByteArray &prefix = {}) {
    std::array<char, 65536> decoded;
    DrawingSpool retained(output,symbols);
    retained.append(prefix.constData(),prefix.size());
    bool ended = false;
    if (zstandard) {
        std::unique_ptr<ZSTD_DStream, decltype(&ZSTD_freeDStream)> stream(ZSTD_createDStream(), ZSTD_freeDStream);
        if (!stream || ZSTD_isError(ZSTD_DCtx_setParameter(stream.get(), ZSTD_d_windowLogMax, 27)))
            throw std::runtime_error("Cannot initialise Illustrator decompression.");
        while (!input.atEnd()) {
            const QByteArray block = input.read(65536); ZSTD_inBuffer in{block.constData(), size_t(block.size()), 0};
            while (in.pos < in.size) {
                ZSTD_outBuffer out{decoded.data(), decoded.size(), 0};
                const size_t status = ZSTD_decompressStream(stream.get(), &out, &in);
                if (ZSTD_isError(status)) throw std::runtime_error("Invalid compressed Illustrator editing data.");
                retained.append(decoded.data(), qsizetype(out.pos));
                ended = status == 0;
                if (ended && (in.pos != in.size || !input.atEnd())) throw std::runtime_error("Unexpected data after Illustrator compression frame.");
            }
        }
    } else {
        z_stream stream{};
        if (inflateInit(&stream) != Z_OK) throw std::runtime_error("Cannot initialise Illustrator decompression.");
        struct End { z_stream &s; ~End() { inflateEnd(&s); } } end{stream};
        while (!input.atEnd()) {
            QByteArray block = input.read(65536); stream.next_in = reinterpret_cast<Bytef *>(block.data()); stream.avail_in = uInt(block.size());
            do {
                stream.next_out = reinterpret_cast<Bytef *>(decoded.data()); stream.avail_out = decoded.size();
                const int status = inflate(&stream, Z_NO_FLUSH);
                if (status != Z_OK && status != Z_STREAM_END) throw std::runtime_error("Invalid compressed Illustrator editing data.");
                retained.append(decoded.data(), decoded.size() - stream.avail_out);
                ended = status == Z_STREAM_END;
                if (ended) {
                    if (stream.avail_in || !input.atEnd()) throw std::runtime_error("Unexpected data after Illustrator compression frame.");
                    break;
                }
            } while (stream.avail_in || !stream.avail_out);
        }
    }
    if (!ended) throw std::runtime_error("Truncated Illustrator editing data.");
    retained.finish();
}
// Keep the program bounded independently of large saved raster appearances.
// Samples stay in the mapped spool and are compressed one image at a time;
// the interpreter expands only the current image after validating its header.
QByteArray compactRasters(const QByteArray &body, qsizetype allowance) {
    QByteArray result, header; qsizetype pos=0; bool raster=false;
    auto append=[&](const QByteArray &part) {
        if (part.size()>allowance-result.size()) throw std::runtime_error("Illustrator drawing exceeds 512 MiB.");
        result+=part;
    };
    while (pos<body.size()) {
        ImportBudget::checkpoint();
        const qsizetype start=pos;
        while (pos<body.size() && body[pos]!='\r' && body[pos]!='\n') {
            if (pos-start>=4*1024*1024) throw std::runtime_error("Illustrator program line exceeds 4 MiB.");
            ++pos;
        }
        const auto row=QByteArray::fromRawData(body.constData()+start,pos-start).trimmed();
        if (pos<body.size() && body[pos]=='\r') ++pos;
        if (pos<body.size() && body[pos]=='\n') ++pos;
        if (row.startsWith("%AI5_BeginRaster")) {raster=true;header.clear();}
        if (row.startsWith("%AI5_EndRaster")) raster=false;
        if (raster && row.startsWith('[') && !row.endsWith("Xh")) header=row;
        if (raster && row=="XI") {
            const auto bracket=header.indexOf(']');
            const auto words=header.mid(bracket+1).simplified().split(' ');
            if (bracket<0) throw std::runtime_error("Missing Illustrator raster header.");
            if ((words.size()==15 || words.size()==16) && words[10]=="1") {
                // Legacy EPS omits one reserved trailing operand. Both
                // layouts store dimensions, channels and alpha identically.
                std::array<double,16> values{};
                for (int i=0;i<words.size();++i) {bool ok=false;values[i]=words[i].toDouble(&ok);if(!ok || !std::isfinite(values[i]))throw std::runtime_error("Invalid Illustrator raster header.");}
                const double w=values[4],h=values[5],channels=values[7],alpha=values[8];
                if (w<1 || h<1 || w*h>64.*1024*1024 || std::floor(w)!=w || std::floor(h)!=h || values[6]!=8 || (channels!=1 && channels!=3 && channels!=4) || (alpha!=0 && alpha!=1))
                    throw std::runtime_error("Unsupported Illustrator raster samples.");
                const qint64 count=qint64(w)*qint64(h)*qint64(channels+alpha);
                if (count>body.size()-pos) throw std::runtime_error("Truncated Illustrator raster samples.");
                const auto packed=qCompress(reinterpret_cast<const uchar *>(body.constData()+pos),count,1);
                ImportBudget::checkpoint();
                if (packed.isEmpty()) throw std::runtime_error("Cannot compress Illustrator raster samples.");
                append("OVaiCompressedRaster "+QByteArray::number(packed.size())+'\n');append(packed);append("\n");pos+=count;continue;
            }
        }
        append(QByteArray::fromRawData(body.constData()+start,pos-start));
    }
    return result;
}
// Setup can contain hundreds of megabytes of unused brush/effect libraries.
// Keep the bounded header, referenced-definition categories, and the drawing;
// unsupported operators in that drawing still fail the import atomically.
QByteArray drawing(QFile &file, QByteArray *profile) {
    file.flush();
    const auto size = file.size();
    if (size < 20 || size > ExpandedLimit) throw std::runtime_error("Invalid Illustrator editing data size.");
    uchar *map = file.map(0, size);
    if (!map) throw std::runtime_error("Cannot read Illustrator editing data.");
    struct Unmap { QFile &f; uchar *p; ~Unmap() { f.unmap(p); } } unmap{file, map};
    const QByteArray bytes = QByteArray::fromRawData(reinterpret_cast<const char *>(map), size);
    const qsizetype start = bytes.indexOf("%!PS-Adobe-3.0"), headerEnd = bytes.indexOf("%%EndComments", start), setupEnd = bytes.indexOf("%%EndSetup", headerEnd);
    if (start < 0 || headerEnd < 0 || headerEnd-start > 65536 || setupEnd < 0 || !bytes.right(32).trimmed().endsWith("%%EOF"))
        throw std::runtime_error("Incomplete Illustrator editing program.");
    *profile=documentProfile(QByteArray::fromRawData(bytes.constData()+headerEnd,setupEnd-headerEnd));
    QByteArray result = bytes.mid(start, headerEnd-start+13) + '\n';
    auto retain = [&](const char *begin, const char *end, qsizetype limit=16*1024*1024) {
        qsizetype pos = headerEnd;
        while ((pos = PsRecords::find(bytes, begin, pos)) >= 0 && pos < setupEnd) {
            ImportBudget::checkpoint();
            const qsizetype stop = PsRecords::find(bytes, end, pos);
            if (stop < 0 || stop > setupEnd || stop-pos > limit || result.size()+stop-pos > 32*1024*1024)
                throw std::runtime_error("Illustrator definitions exceed their decoding limit.");
            result += bytes.mid(pos, stop-pos+qsizetype(strlen(end))) + '\n'; pos = stop+strlen(end);
        }
    };
    qsizetype encodingPos=headerEnd,encodingBytes=0; int encodingCount=0;
    while (encodingPos<setupEnd) {
        const auto begin=PsRecords::find(bytes,"%AI3_BeginEncoding",encodingPos),end=PsRecords::find(bytes,"%AI3_EndEncoding",encodingPos);
        if (end>=0 && end<setupEnd && (begin<0 || end<begin)) throw std::runtime_error("Unmatched Illustrator font encoding terminator.");
        if (begin<0 || begin>=setupEnd) break;
        if (end<0 || end>=setupEnd) throw std::runtime_error("Truncated Illustrator font encoding.");
        const qsizetype length=end-begin+qsizetype(strlen("%AI3_EndEncoding"));
        if (++encodingCount>PsRecords::EncodingCountLimit || length>PsRecords::EncodingBlockLimit || length>PsRecords::EncodingTotalLimit-encodingBytes)
            throw std::runtime_error("Illustrator font encodings exceed their decoding limit.");
        encodingBytes+=length; result+=bytes.mid(begin,length)+'\n'; encodingPos=end+strlen("%AI3_EndEncoding");
    }
    retain("%AI5_BeginGradient", "%AI5_EndGradient");
    retain("%AI11_BeginTextDocument", "%AI11_EndTextDocument");
    retain("%AI14_BeginSymbol", "%AI10_EndSymbol");
    retain("%AI10_BeginSymbol", "%AI10_EndSymbol");
    retain("%AI9_BeginDocumentData", "%AI9_EndDocumentData",24*1024*1024);
    SimpleStyles styles;
    qsizetype styleStart=headerEnd;
    while ((styleStart=bytes.indexOf("%AI9_BeginArtStyles",styleStart))>=0 && styleStart<setupEnd) {
        const qsizetype end=bytes.indexOf("%AI9_EndArtStyles",styleStart);
        if (end<0 || end>setupEnd) throw std::runtime_error("Truncated Illustrator paint styles.");
        for (qsizetype pos=styleStart; pos<end; pos+=65536) { styles.append(bytes.constData()+pos,std::min<qsizetype>(65536,end-pos)); ImportBudget::checkpoint(); }
        styles.append("\n",1); result+=styles.take(); styleStart=end+16;
    }
    result += compactRasters(QByteArray::fromRawData(bytes.constData()+setupEnd,size-setupEnd),ArchiveLimit-result.size());
    ImportBudget::charge(ImportBudget::Decoded, result.size());
    return result;
}
QByteArray compressedDrawing(QFile &archive, qint64 offset, bool zstandard, QByteArray *profile, const QByteArray &prefix = {}) {
    QTemporaryFile expanded;
    if (!expanded.open()) throw std::runtime_error("Cannot create Illustrator reader temporary files.");
    archive.seek(offset); decompress(archive,expanded,zstandard,{},prefix);
    // The first pass discovers which symbol definitions the drawing
    // actually needs, without retaining the default symbol library.
    QSet<QByteArray> symbols;
    for (int depth=0;;++depth) {
        expanded.flush(); auto *mapped=expanded.map(0,expanded.size());
        if (!mapped) throw std::runtime_error("Cannot map Illustrator drawing data.");
        struct Unmap {QFile &file; uchar *data; ~Unmap(){if(data)file.unmap(data);}} unmap{expanded,mapped};
        const auto retained=QByteArray::fromRawData(reinterpret_cast<const char *>(mapped),expanded.size());
        const auto before=symbols.size(); qsizetype at=0;
        while ((at=retained.indexOf("/SymbolInstance :",at))>=0) {
            const qsizetype ref=retained.indexOf("/SymbolRef",at);
            if (ref<0 || ref-at>4096) throw std::runtime_error("Invalid Illustrator symbol reference.");
            symbols.insert(retained.mid(at+17,ref-at-17).trimmed()); at=ref+10;
            if (symbols.size()>1000) throw std::runtime_error("Illustrator symbol count exceeds 1000.");
        }
        if (symbols.size()==before) break;
        if (depth>=16) throw std::runtime_error("Illustrator symbol dependencies exceed 16 levels.");
        // Definitions can reference other definitions, including ones
        // earlier in the stream. Retain the transitive closure, not
        // just the symbols placed directly on the page.
        expanded.unmap(mapped); unmap.data=nullptr;
        expanded.resize(0); expanded.seek(0); archive.seek(offset);
        decompress(archive,expanded,zstandard,symbols,prefix);
    }
    return drawing(expanded,profile);
}

class EpsLines {
public:
    explicit EpsLines(const QByteArray &bytes) : bytes(bytes) {}
    QByteArray next() {
        ImportBudget::checkpoint();
        const qsizetype start=pos;
        while (pos<bytes.size() && bytes[pos]!='\r' && bytes[pos]!='\n') ++pos;
        const auto row=QByteArray::fromRawData(bytes.constData()+start,pos-start);
        if (pos<bytes.size()) {
            const char end=bytes[pos++];
            if (pos<bytes.size() && ((end=='\r' && bytes[pos]=='\n') || (end=='\n' && bytes[pos]=='\r'))) ++pos;
        }
        return row;
    }
    const QByteArray &bytes;
    qsizetype pos=0;
};

// New Illustrator saves can carry an AI10-compatible editing stream whose
// legacy text has already lost display semantics (for example all-caps).
// Keep it available to the tolerant verifier, but do not treat parsing alone
// as proof that this text reproduces the file's printable artwork.
bool legacyEpsTextNeedsVerification(const QByteArray &program, const QString &svg) {
    EpsLines lines(program);
    bool modernCreator=false, legacyFormat=false;
    const QRegularExpression version(QStringLiteral("^([0-9]+)(?:\\.[0-9]+)*$"));
    while(lines.pos<program.size()) {
        ImportBudget::checkpoint();
        const auto row=lines.next().trimmed();
        if(row=="%%EndComments")break;
        const auto value=[&](const QByteArray &key) {
            auto result=row.mid(key.size()).trimmed();
            if(result.startsWith(':'))result=result.mid(1).trimmed();
            return result;
        };
        if(PsRecords::starts(row,"%%AI8_CreatorVersion")) {
            const auto match=version.match(QString::fromLatin1(value("%%AI8_CreatorVersion")));
            bool ok=false;const uint major=match.hasMatch()?match.captured(1).toUInt(&ok):0;
            modernCreator |= ok && major>10;
        } else if(PsRecords::starts(row,"%AI5_FileFormat")) {
            bool ok=false;const double format=value("%AI5_FileFormat").toDouble(&ok);
            legacyFormat |= ok && format==6;
        }
    }
    if(!modernCreator || !legacyFormat)return false;
    QXmlStreamReader xml(svg);
    while(!xml.atEnd()) {
        ImportBudget::checkpoint();
        xml.readNext();
        if(xml.isStartElement() && xml.namespaceUri()==QLatin1String("http://www.w3.org/2000/svg")
            && xml.name()==QLatin1String("text"))return true;
    }
    if(xml.hasError())throw std::runtime_error("Invalid native Illustrator SVG while checking legacy text.");
    return false;
}

// Only real enclosing comments can delimit the editing section. In particular,
// preview/data blocks and multiline PostScript strings are not metadata.
QByteArray epsPrivateBlock(const QByteArray &tail) {
    EpsLines lines(tail);
    qsizetype begin=-1, end=-1;
    int literal=0, nesting=0;
    bool hex=false, ascii85=false, escaped=false;
    while (lines.pos<tail.size()) {
        const qsizetype start=lines.pos;
        const auto row=lines.next();
        const bool comment=!literal && !hex && row.startsWith('%');
        if (comment) {
            const auto text=row.trimmed();
            if (row.startsWith("%%BeginBinary:") || row.startsWith("%%BeginData:")) {
                const auto fields=row.mid(row.indexOf(':')+1).simplified().split(' ');
                bool ok=false; const qint64 count=fields.value(0).toLongLong(&ok);
                if (!ok || count<0 || count>tail.size()) throw std::runtime_error("Invalid EPS editing-section data count.");
                if (fields.contains("Lines")) {
                    for (qint64 i=0;i<count;++i) { if (lines.pos>=tail.size()) throw std::runtime_error("Truncated EPS data block."); lines.next(); }
                } else {
                    if (count>tail.size()-lines.pos) throw std::runtime_error("Truncated EPS data block.");
                    lines.pos+=count;
                }
                continue;
            }
            if (row.startsWith("%%BeginPreview:")) {
                bool ended=false;
                while (lines.pos<tail.size()) if (lines.next().startsWith("%%EndPreview")) { ended=true; break; }
                if (!ended) throw std::runtime_error("Truncated EPS preview.");
                continue;
            }
            if (row.startsWith("%%BeginDocument:") || row.startsWith("%%BeginFile:")) {
                if (++nesting>128) throw std::runtime_error("EPS document nesting exceeds 128 levels.");
                continue;
            }
            if (row.startsWith("%%EndDocument") || row.startsWith("%%EndFile")) {
                if (!nesting) throw std::runtime_error("Unmatched EPS document boundary.");
                --nesting; continue;
            }
            if (!nesting && text=="%AI9_PrivateDataBegin") {
                if (begin>=0) throw std::runtime_error("Duplicate EPS editing sections.");
                begin=lines.pos;
            }
            if (!nesting && text=="%AI9_PrivateDataEnd") {
                if (begin<0 || end>=0) throw std::runtime_error("Unmatched EPS editing-section boundary.");
                end=start;
            }
        } else for (qsizetype i=0;i<row.size();++i) {
            const char c=row[i];
            if (literal) {
                if (escaped) { escaped=false; continue; }
                if (c=='\\') escaped=true;
                else if (c=='(') ++literal;
                else if (c==')') --literal;
            } else if (hex) { if (c=='>' && (!ascii85 || (i>0 && row[i-1]=='~'))) { hex=false; ascii85=false; } }
            else if (c=='%') break;
            else if (c=='(') literal=1;
            else if (c=='<') { if (i+1<row.size() && row[i+1]=='<') ++i; else { hex=true; ascii85=i+1<row.size() && row[i+1]=='~'; } }
        }
        escaped=false;
    }
    if (begin<0) return {};
    if (end<=begin || nesting || literal || hex) throw std::runtime_error("Empty or truncated EPS editing section.");
    return tail.mid(begin,end-begin);
}

void decodeEpsArmor(EpsLines &lines, QFile &archive, qint64 limit=ArchiveLimit) {
    QByteArray buffer; buffer.reserve(65536);
    quint64 value=0; int digits=0; bool ended=false;
    auto word=[&](int count) {
        if (value>0xffffffffULL) throw std::runtime_error("Overflow in EPS editing-data ASCII85.");
        for (int i=0;i<count;++i) buffer+=char((value>>(24-8*i))&255);
        value=0; digits=0;
        if (buffer.size()>=65536) { spoolBytes(archive,buffer.constData(),buffer.size(),limit); buffer.clear(); }
    };
    while (lines.pos<lines.bytes.size()) {
        const auto row=lines.next();
        if (row.size()>65536) throw std::runtime_error("EPS editing-data armor line exceeds 64 KiB.");
        if (row.trimmed().isEmpty()) continue;
        if (!row.startsWith('%')) throw std::runtime_error("EPS editing data is not comment-armored.");
        for (qsizetype i=1;i<row.size();++i) {
            const uchar c=row[i];
            if (c==' ' || c=='\t' || c=='\f') continue;
            if (ended) throw std::runtime_error("Unexpected data after EPS ASCII85 terminator.");
            if (c=='~') {
                if (++i>=row.size() || row[i]!='>' || digits==1) throw std::runtime_error("Invalid EPS ASCII85 terminator.");
                const int count=digits;
                if (count) { while (digits<5) {value=value*85+84;++digits;} word(count-1); }
                ended=true;
            } else if (c=='z') {
                if (digits) throw std::runtime_error("Invalid zero group in EPS ASCII85.");
                word(4);
            } else {
                if (c<'!' || c>'u') throw std::runtime_error("Invalid EPS ASCII85 character.");
                value=value*85+c-'!';
                if (++digits==5) word(4);
            }
        }
    }
    if (!ended) throw std::runtime_error("Truncated EPS ASCII85 editing data.");
    spoolBytes(archive,buffer.constData(),buffer.size(),limit);
}

// The document's ICC bytes are an ASCII85 Binary value in the recorded
// dictionary. Other binary values and multiline strings must not supply keys.
// Keep only the profile after setup extraction; unused libraries stay discarded.
QByteArray documentProfile(const QByteArray &setup) {
    const qsizetype begin=setup.indexOf("%AI9_BeginDocumentData");
    if (begin<0) return {};
    const qsizetype end=setup.indexOf("%AI9_EndDocumentData",begin);
    if (end<0 || end-begin>24LL*1024*1024 || setup.indexOf("%AI9_BeginDocumentData",begin+1)>=0)
        throw std::runtime_error("Invalid Illustrator document metadata.");
    const QByteArray block=QByteArray::fromRawData(setup.constData()+begin,end-begin);
    EpsLines lines(block); QByteArray profile;
    qsizetype binary=-1; qint64 declared=-1; int literal=0; bool escaped=false, seen=false, binaryEnded=false;
    while (lines.pos<block.size()) {
        const qsizetype start=lines.pos;
        const auto row=lines.next().trimmed();
        if (row.size()>65536) throw std::runtime_error("Illustrator document metadata line exceeds 64 KiB.");
        if (binary>=0) {
            if (!binaryEnded) { if (row.contains("~>")) binaryEnded=true; continue; }
            if (row.isEmpty()) continue;
            if (!row.startsWith("%_; ")) throw std::runtime_error("Invalid Illustrator document binary value.");
            if (row=="%_; (AI12 Document Profile Data) ,") {
                if (seen) throw std::runtime_error("Duplicate Illustrator document profiles.");
                seen=true;
                const QByteArray armor=QByteArray::fromRawData(block.constData()+binary,start-binary);
                EpsLines encoded(armor); QTemporaryFile decoded;
                if (!decoded.open()) throw std::runtime_error("Cannot spool Illustrator document profile.");
                decodeEpsArmor(encoded,decoded,ProfileLimit);
                decoded.seek(0); profile=decoded.readAll();
            }
            binary=-1; continue;
        }
        if (!literal && row=="%_/Binary : /ASCII85Decode ,") { binary=lines.pos; binaryEnded=false; continue; }
        if (!literal && row.contains("(AI12 Document Profile Size)")) {
            static const QRegularExpression size(QStringLiteral("^%_([0-9]+) /Int \\(AI12 Document Profile Size\\) ,$"));
            const auto match=size.match(QString::fromLatin1(row)); bool ok=false;
            const qint64 value=match.captured(1).toLongLong(&ok);
            if (declared>=0 || !match.hasMatch() || !ok || value<128 || value>ProfileLimit)
                throw std::runtime_error("Invalid Illustrator document profile size.");
            declared=value; continue;
        }
        if (!literal && row.contains("(AI12 Document Profile Data)"))
            throw std::runtime_error("Unsupported Illustrator document profile encoding.");
        // Document dictionary strings use the PostScript escape/nesting rules.
        const auto text=row.startsWith("%_") ? row.mid(2) : row;
        for (const char c:text) {
            if (escaped) { escaped=false; continue; }
            if (literal && c=='\\') escaped=true;
            else if (c=='(') ++literal;
            else if (c==')' && literal) --literal;
        }
        escaped=false;
    }
    if (binary>=0 || literal) throw std::runtime_error("Truncated Illustrator document metadata.");
    if (!seen && declared<0) return {};
    if (!seen || declared!=profile.size() || profile.size()<128 ||
        qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(profile.constData()))!=quint32(profile.size()) || profile.mid(36,4)!="acsp")
        throw std::runtime_error("Incomplete Illustrator document profile.");
    std::unique_ptr<void,decltype(&cmsCloseProfile)> handle(cmsOpenProfileFromMem(profile.constData(),profile.size()),cmsCloseProfile);
    if (!handle) throw std::runtime_error("Invalid Illustrator document ICC profile.");
    const auto space=cmsGetColorSpace(handle.get());
    const auto kind=cmsGetDeviceClass(handle.get());
    if ((space!=cmsSigRgbData && space!=cmsSigCmykData) ||
        (kind!=cmsSigInputClass && kind!=cmsSigDisplayClass && kind!=cmsSigOutputClass && kind!=cmsSigColorSpaceClass))
        throw std::runtime_error("Unsupported Illustrator document ICC profile.");
    std::unique_ptr<void,decltype(&cmsCloseProfile)> rgb(cmsCreate_sRGBProfile(),cmsCloseProfile);
    std::unique_ptr<void,decltype(&cmsDeleteTransform)> transform(cmsCreateTransform(handle.get(),space==cmsSigCmykData ? TYPE_CMYK_DBL : TYPE_RGB_DBL,rgb.get(),TYPE_RGB_DBL,INTENT_RELATIVE_COLORIMETRIC,0),cmsDeleteTransform);
    if (!transform) throw std::runtime_error("Unusable Illustrator document ICC profile.");
    ImportBudget::charge(ImportBudget::Decoded,profile.size());
    return profile;
}

void applyDocumentProfile(const QByteArray &program, const QByteArray &profile, QByteArray &cmyk, QByteArray &rgb) {
    if (profile.isEmpty()) return;
    const QString header=QString::fromLatin1(program.left(program.indexOf("%%EndComments")));
    static const QRegularExpression model(QStringLiteral("%AI9_ColorModel:\\s*(?:0|2)\\b"));
    const bool isCmyk=profile.mid(16,4)=="CMYK";
    if (isCmyk!=header.contains(model)) throw std::runtime_error("Illustrator document profile does not match its colour model.");
    // Explicit PDF defaults and page/output profiles retain their precedence.
    auto &target=isCmyk ? cmyk : rgb;
    if (target.isEmpty()) target=profile;
}

}

QMap<QByteArray,QByteArray> AiPrivate::fontPrograms(const Document &doc) {
    QMap<QByteArray,QByteArray> programs;qint64 fontBytes=0;
    std::vector<const Node*> nodes{doc.root()};QSet<const Node*> visited;
    for(const auto &def:doc.symbols)if(def.content)nodes.push_back(def.content.get());
    for(const auto &def:doc.patterns)if(def.content)nodes.push_back(def.content.get());
    for(const auto &def:doc.clips)if(def.content)nodes.push_back(def.content.get());
    for(size_t i=0;i<nodes.size();++i) {
        ReadBudget::checkpoint();const auto *node=nodes[i];if(visited.contains(node))continue;visited.insert(node);
        for(const auto &child:node->children)nodes.push_back(child.get());
    }
    for(const auto *node:nodes)if(node->type==NodeType::Text)for(const auto &font:node->text.embeddedFonts)if(font) {
        ReadBudget::checkpoint();auto name=PdfFontProgram(font->source()).postScriptName();
        while(name.size()>7 && name[6]=='+' && std::all_of(name.cbegin(),name.cbegin()+6,[](char c){return c>='A' && c<='Z';}))name.remove(0,7);
        if(name.isEmpty() || name.size()>512)throw std::runtime_error("Cannot identify an original embedded font.");
        if(programs.contains(name)) {
            if(programs.value(name)!=font->source())throw std::runtime_error("Different original font programs share one Illustrator font identity.");
            continue;
        }
        if(programs.size()>=512 || (fontBytes+=font->source().size())>64*1024*1024)throw std::runtime_error("Original Illustrator font resources exceed their size limit.");
        programs.insert(name,font->source());
    }
    QSet<QByteArray> localFaces;
    for(const auto *node:nodes)if(node->type==NodeType::Text) {
        QList<QVariantMap> selections{{}};for(const auto &run:node->text.runs)selections.append(run.props);
        if(node->text.terminalProps)selections.append(*node->text.terminalProps);
        for(const auto &selection:selections) {
            ReadBudget::checkpoint();const auto raw=QRawFont::fromFont(node->text.fontFor(selection));
            if(raw.familyName().startsWith(QLatin1String(".OmaVectorEmbedded-")))continue;
            const auto name=PrintPdf::fontPostScriptName(raw);if(name.isEmpty() || localFaces.contains(name))continue;localFaces.insert(name);
            const auto bytes=PdfFontProgram::installedSource(raw);if(bytes.isEmpty())continue;
            if(programs.contains(name)) {
                if(programs.value(name)!=bytes)throw std::runtime_error("Different original font programs share one Illustrator font identity.");
                continue;
            }
            if(programs.size()>=512 || (fontBytes+=bytes.size())>64*1024*1024)throw std::runtime_error("Original Illustrator font resources exceed their size limit.");
            programs.insert(name,bytes);
        }
    }
    return programs;
}

QByteArray AiPrivate::fontSection(const Document &doc) {
    const auto programs=fontPrograms(doc);if(programs.isEmpty())return {};
    QJsonObject object;for(auto it=programs.cbegin();it!=programs.cend();++it)object[QString::fromLatin1(it.key())]=QString::fromLatin1(it.value().toBase64());
    const auto data=QJsonDocument(object).toJson(QJsonDocument::Compact).toBase64();
    QByteArray result="%OmaVector_BeginFontPrograms\n";
    for(qsizetype at=0;at<data.size();at+=128){ReadBudget::checkpoint();result+='%'+data.mid(at,128)+'\n';}
    return result+"%OmaVector_EndFontPrograms\n";
}
PsImport::FontProvider AiPrivate::fontProvider(const QByteArray &program, const PsImport::FontProvider &fallback) {
    const QByteArray setup="\n%%EndSetup\n",begin="%OmaVector_BeginFontPrograms\n",end="%OmaVector_EndFontPrograms";
    const auto setupAt=program.indexOf(setup);if(setupAt<0)return fallback;
    qsizetype at=setupAt+setup.size();if(program.mid(at,begin.size())!=begin)return fallback;at+=begin.size();
    QByteArray encoded;bool complete=false;
    while(at<program.size()) {
        ReadBudget::checkpoint();const auto stop=program.indexOf('\n',at);if(stop<0 || stop-at>129)break;
        const auto line=program.mid(at,stop-at);at=stop+1;
        if(line==end){complete=true;break;}
        if(!line.startsWith('%') || encoded.size()+line.size()-1>120*1024*1024)break;
        encoded+=line.mid(1);
    }
    if(!complete)throw std::runtime_error("Invalid retained Illustrator font section.");
    const auto data=QByteArray::fromBase64Encoding(encoded,QByteArray::AbortOnBase64DecodingErrors);
    if(!data)throw std::runtime_error("Invalid retained Illustrator font encoding.");
    const auto json=QJsonDocument::fromJson(data.decoded);
    if(!json.isObject() || json.object().size()>512)throw std::runtime_error("Invalid retained Illustrator font table.");
    QMap<QByteArray,QByteArray> programs;qint64 total=0;const auto object=json.object();
    for(auto it=object.begin();it!=object.end();++it) {
        ReadBudget::checkpoint();if(it.key().isEmpty() || it.key().size()>512 || !it->isString())throw std::runtime_error("Invalid retained Illustrator font entry.");
        const auto bytes=QByteArray::fromBase64Encoding(it->toString().toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
        if(!bytes || bytes.decoded.isEmpty() || bytes.decoded.size()>16*1024*1024 || (total+=bytes.decoded.size())>64*1024*1024)throw std::runtime_error("Retained Illustrator fonts exceed their size limit.");
        auto name=PdfFontProgram(bytes.decoded).postScriptName();
        while(name.size()>7 && name[6]=='+' && std::all_of(name.cbegin(),name.cbegin()+6,[](char c){return c>='A' && c<='Z';}))name.remove(0,7);
        if(name.isEmpty() || QString::fromLatin1(name)!=it.key())throw std::runtime_error("Retained Illustrator font identity does not match its resource.");
        ImportBudget::charge(ImportBudget::Decoded,bytes.decoded.size());programs.insert(name,bytes.decoded);
    }
    return [programs,fallback](const QByteArray &name) {
        QByteArray key=name;if(!programs.contains(key) && key.startsWith('_'))key.remove(0,1);
        return programs.contains(key)?programs.value(key):fallback?fallback(name):QByteArray();
    };
}

QString AiPrivate::toSvgEps(const QByteArray &tail, QString *error, const QString &title, ImportReport *report, PsImport::IllustratorLayout *layout, bool tolerant) {
    if (layout) *layout = {};
    ImportBudget budget;
    if (error) error->clear();
    try {
        if (tail.size()>ArchiveLimit) throw std::runtime_error("EPS editing section exceeds 512 MiB.");
        const QByteArray block=epsPrivateBlock(tail);
        if (block.isEmpty()) return {};
        QTemporaryFile archive;
        if (!archive.open()) throw std::runtime_error("Cannot create Illustrator reader temporary files.");
        EpsLines lines(block);
        QByteArray prefix;
        bool compressed=false, zstandard=false;
        while (lines.pos<block.size()) {
            const auto row=lines.next();
            // Illustrator's original DataStream is comment-armored zlib;
            // newer files use the separately named Zstandard stream.
            // Both omit the DSC header already retained in prefix.
            if (row=="%AI9_DataStream" || row=="%AI24_DataStream") {
                compressed=true; zstandard=row=="%AI24_DataStream"; break;
            }
            if (row.startsWith("%AI") && row.contains("DataStream")) throw std::runtime_error("Unsupported EPS editing-data compression.");
            if (prefix.isEmpty() && !row.startsWith("%!PS-Adobe-3.0")) throw std::runtime_error("Missing EPS editing-program header.");
            if (prefix.size()+row.size()>65536) throw std::runtime_error("EPS editing-program header exceeds 64 KiB.");
            prefix+=row+'\n';
            if (row=="%%EndComments") break;
            if (!row.startsWith('%')) throw std::runtime_error("Invalid EPS editing-program header.");
        }
        QByteArray program,profile,cmyk,rgb;
        if (compressed) {
            decodeEpsArmor(lines,archive);
            program=compressedDrawing(archive,0,zstandard,&profile,prefix);
        } else {
            spoolBytes(archive,block.constData(),block.size(),ArchiveLimit);
            program=drawing(archive,&profile);
        }
        // Retain independently validated geometry even when drawing operators
        // require printable fallback. A failed metadata read publishes nothing.
        if (layout) { QString why; auto parsed=PsImport::illustratorLayout(program,&why); if (why.isEmpty()) *layout=std::move(parsed); }
        applyDocumentProfile(program,profile,cmyk,rgb);
        ImportReport attempt{title.isEmpty() ? QStringLiteral("Illustrator artwork") : title,"Illustrator",1};
        const QString svg=PsImport::toSvgIllustratorPrivate(program,error,title,report ? &attempt : nullptr,cmyk,rgb,{},{},tolerant);
        ImportBudget::checkpoint();
        if (!tolerant && !svg.isEmpty() && legacyEpsTextNeedsVerification(program,svg))
            throw std::runtime_error("Modern Illustrator legacy EPS text requires printable artwork verification.");
        if (svg.isEmpty()) {
            if (error && error->isEmpty()) *error=QStringLiteral("The Illustrator editing section drew nothing.");
        } else if (report) *report=attempt;
        return svg;
    } catch (const std::exception &e) { if (error) *error=QString::fromUtf8(e.what()); return {}; }
}

QByteArray AiPrivate::epsSection(const QByteArray &program) {
    if (program.size()>ArchiveLimit || !program.startsWith("%!PS-Adobe-3.0")) throw std::runtime_error("Invalid EPS editing program.");
    EpsLines lines(program);
    QByteArray prefix=lines.next()+'\n', body;
    bool headerEnded=false;
    while (lines.pos<program.size()) {
        const auto row=lines.next();
        if (lines.pos>65536) throw std::runtime_error("EPS editing-program header exceeds 64 KiB.");
        if (row.startsWith("%%Creator:") || row.startsWith("%%Title:") || row.startsWith("%%CreationDate:") || row.startsWith("%%Canvassize:") || row.startsWith("%AI5_FileFormat")) prefix+=row+'\n';
        else body+=row+'\n';
        if (row=="%%EndComments") { headerEnded=true; break; }
    }
    if (!headerEnded) throw std::runtime_error("Incomplete EPS editing-program header.");
    body+=program.mid(lines.pos);
    prefix+="%%AI8_CreatorVersion: 24.0.0\n%AI24_DataStream\n";
    QByteArray result="%AI9_PrintingDataEnd\n"
        "userdict /AI9_read_buffer 256 string put\n"
        "/ai9_skip_data { { currentfile AI9_read_buffer readline { (%AI9_PrivateDataEnd) eq {exit} if } {pop exit} ifelse } loop } bind def\n"
        "ai9_skip_data\n%AI9_PrivateDataBegin\n"+prefix;
    QByteArray row, pending;
    auto armor=[&](const char *data, qsizetype size, bool final) {
        pending.append(data,size);
        qsizetype at=0;
        auto appendChar=[&](char c) { row+=c; if (row.size()==100) {result+='%'+row+'\n';row.clear();} };
        while (pending.size()-at>=4 || (final && at<pending.size())) {
            const int count=int(std::min<qsizetype>(4,pending.size()-at));
            quint32 value=0;
            for (int i=0;i<4;++i) value=(value<<8)|(i<count ? uchar(pending[at+i]) : 0);
            if (!value && count==4) appendChar('z');
            else {
                char encoded[5]; for (int i=4;i>=0;--i) {encoded[i]=char('!'+value%85);value/=85;}
                for (int i=0;i<count+1;++i) appendChar(encoded[i]);
            }
            at+=count;
        }
        pending.remove(0,at);
        if (result.size()>ArchiveLimit*5/4+65536) throw std::runtime_error("Compressed EPS editing data exceeds its size limit.");
    };
    std::unique_ptr<ZSTD_CCtx,decltype(&ZSTD_freeCCtx)> compressor(ZSTD_createCCtx(),ZSTD_freeCCtx);
    if (!compressor || ZSTD_isError(ZSTD_CCtx_setParameter(compressor.get(),ZSTD_c_compressionLevel,3))) throw std::runtime_error("Cannot initialise EPS compression.");
    std::array<char,65536> output;
    ZSTD_inBuffer input{body.constData(),size_t(body.size()),0};
    size_t remaining;
    do {
        ReadBudget::checkpoint();
        ZSTD_outBuffer out{output.data(),output.size(),0};
        remaining=ZSTD_compressStream2(compressor.get(),&out,&input,ZSTD_e_end);
        if (ZSTD_isError(remaining)) throw std::runtime_error("Cannot compress EPS editing data.");
        armor(output.data(),qsizetype(out.pos),remaining==0);
    } while (remaining);
    if (!row.isEmpty()) result+='%'+row+'\n';
    result+="%~>\n%AI9_PrivateDataEnd\n";
    return result;
}

QString AiPrivate::toSvg(QPDF &pdf, QPDFObjectHandle page, QString *error, const QString &title, ImportReport *report, const QByteArray &cmykProfile, const QByteArray &rgbProfile, const QString &blendSpace, const QString &blendDefinitions, bool tolerant) {
    try {
        const auto pieces = page.getKey("/PieceInfo");
        if (!pieces.isDictionary()) return {};
        const auto ai = pieces.getKey("/Illustrator");
        if (!ai.isDictionary()) return {};
        const auto data = ai.getKey("/Private");
        if (!data.isDictionary() || !data.getKey("/AIPrivateData1").isStream()) return {};
        const auto count = data.getKey("/NumBlock");
        qint64 blocks = count.isInteger() ? count.getIntValue() : 0;
        // Illustrator omits NumBlock for some native saves, including its
        // ordinary single-stream output. Infer contiguous numbered streams;
        // the loop below still rejects missing parts instead of dropping them.
        if (count.isNull()) for (const auto &key:data.getKeys()) {
            const QString name=QString::fromStdString(key);
            if (!name.startsWith(QLatin1String("/AIPrivateData"))) continue;
            bool valid=false; const int number=name.mid(14).toInt(&valid);
            if (!valid || number<1 || number>4096) throw std::runtime_error("Invalid Illustrator private block number.");
            blocks=std::max<qint64>(blocks,number);
        }
        if (blocks < 1 || blocks > 4096) throw std::runtime_error("Invalid Illustrator private block count.");
        QTemporaryFile archive;
        if (!archive.open()) throw std::runtime_error("Cannot create Illustrator reader temporary files.");
        Spool sink(archive);
        for (int i=1; i<=blocks; ++i) {
            auto part = data.getKey("/AIPrivateData"+std::to_string(i));
            if (!part.isStream()) throw std::runtime_error("Missing Illustrator private block.");
            bool filtered = false;
            const auto filter = part.getDict().getKey("/Filter");
            if (!part.pipeStreamData(&sink, &filtered, 0, qpdf_dl_specialized, true) ||
                (!filtered && !filter.isNull() && !(filter.isArray() && filter.getArrayNItems()==0)))
                throw std::runtime_error("Unsupported Illustrator private stream filter.");
        }
        archive.seek(0); const QByteArray prefix = archive.read(65536);
        const qsizetype zs = prefix.indexOf("%AI24_ZStandard_Data"), zl = prefix.indexOf("%AI12_CompressedData");
        QByteArray profile,cmyk=cmykProfile,rgb=rgbProfile;
        const QByteArray program = zs>=0 || zl>=0
            ? compressedDrawing(archive,(zs>=0 ? zs : zl)+20,zs>=0,&profile) : drawing(archive,&profile);
        applyDocumentProfile(program,profile,cmyk,rgb);
        return PsImport::toSvgIllustratorPrivate(program, error, title, report, cmyk, rgb, blendSpace, blendDefinitions, tolerant, nativeFonts(pdf,data));
    } catch (const std::exception &e) { if (error) *error = QString::fromUtf8(e.what()); return {}; }
}
