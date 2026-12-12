#include "pdffont.h"
#include "readbudget.h"
#include <QMap>
#include <QRawFont>
#include <QFile>
#include <QPainterPathStroker>
#if defined(Q_OS_LINUX)
#include <fontconfig/fontconfig.h>
#endif
#include <QtEndian>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_CID_H
#include FT_TRUETYPE_TABLES_H
#include FT_FONT_FORMATS_H
#include FT_TYPE1_TABLES_H
#include <cstring>
#include <limits>
#include <algorithm>
#include <cmath>

struct PdfFontProgram::Data {
    QByteArray bytes;
    FT_Library library = nullptr;
    FT_Face face = nullptr;
    bool selectedCollectionFace = false;
    QMap<int, QString> unicode;
    QMap<int, int> cids;
    ~Data() {
        if (face)
            FT_Done_Face(face);
        if (library)
            FT_Done_FreeType(library);
    }
};
PdfFontProgram::PdfFontProgram(const QByteArray &bytes) : d(std::make_unique<Data>()) {
    if (bytes.isEmpty() || bytes.size() > 16 * 1024 * 1024)
        return;
    d->bytes = bytes;
    if (FT_Init_FreeType(&d->library) ||
        FT_New_Memory_Face(d->library, reinterpret_cast<const FT_Byte *>(d->bytes.constData()), d->bytes.size(), 0,
                           &d->face))
        return;
    if (d->face->num_glyphs > 131072 || !FT_IS_SCALABLE(d->face)) {
        FT_Done_Face(d->face);
        d->face = nullptr;
        return;
    }
    if (!FT_Select_Charmap(d->face, FT_ENCODING_UNICODE)) {
        FT_UInt glyph = 0;
        FT_ULong cp = FT_Get_First_Char(d->face, &glyph);
        int count = 0;
        while (glyph && ++count <= 131072) {
            if (cp >= 32 && cp <= 0x10ffff && !(cp >= 0xd800 && cp <= 0xdfff) && !d->unicode.contains(glyph)) {
                const char32_t scalar = cp;
                d->unicode.insert(glyph, QString::fromUcs4(&scalar, 1));
            }
            cp = FT_Get_Next_Char(d->face, cp, &glyph);
        }
    }
    FT_Bool keyed = false;
    if (!FT_Get_CID_Is_Internally_CID_Keyed(d->face, &keyed) && keyed)
        for (FT_UInt glyph = 0; glyph < FT_UInt(d->face->num_glyphs); ++glyph) {
            FT_UInt cid = 0;
            if (!FT_Get_CID_From_Glyph_Index(d->face, glyph, &cid) && cid <= 65535)
                d->cids.insert(cid, glyph);
        }
}
PdfFontProgram::~PdfFontProgram() = default;
bool PdfFontProgram::valid() const {
    return d->face;
}
QString PdfFontProgram::familyName() const {
    return d->face && d->face->family_name ? QString::fromUtf8(d->face->family_name) : QString();
}
QByteArray PdfFontProgram::postScriptName() const {
    const char *name=d->face?FT_Get_Postscript_Name(d->face):nullptr;
    return name?QByteArray(name):QByteArray();
}
int PdfFontProgram::glyphForCid(int cid) const {
    return !d->cids.isEmpty() ? d->cids.value(cid, 0) : d->face && cid >= 0 && cid < d->face->num_glyphs ? cid : 0;
}
QString PdfFontProgram::unicode(int glyph) const {
    return d->unicode.value(glyph);
}
QString PdfFontProgram::glyphName(int glyph) const {
    char name[256]{};
    return d->face && glyph > 0 && !FT_Get_Glyph_Name(d->face, glyph, name, sizeof(name)) ? QString::fromLatin1(name)
                                                                                          : QString();
}
int PdfFontProgram::glyphForSimple(int code, const QString &name, const QString &text, bool symbolic, bool builtin) const {
    if (!d->face)
        return -1;
    if (name == QLatin1String(".notdef"))
        return 0;
    if (!name.isEmpty()) {
        const auto bytes = name.toLatin1();
        const auto glyph = FT_Get_Name_Index(d->face, bytes.constData());
        if (glyph)
            return int(glyph);
    }
    const auto original = d->face->charmap;
    int result = -1;
    const auto lookup = [&](FT_Encoding encoding, FT_ULong value) {
        if (result < 0 && !FT_Select_Charmap(d->face, encoding)) {
            const auto glyph = FT_Get_Char_Index(d->face, value);
            if (glyph)
                result = int(glyph);
        }
    };
    if (symbolic) {
        for (int prefix : {0, 0xf000, 0xf100, 0xf200})
            lookup(FT_ENCODING_MS_SYMBOL, code + prefix);
        lookup(FT_ENCODING_APPLE_ROMAN, code);
    }
    if (builtin) {
        lookup(FT_ENCODING_ADOBE_CUSTOM, code);
        lookup(FT_ENCODING_ADOBE_STANDARD, code);
        lookup(FT_ENCODING_ADOBE_EXPERT, code);
    }
    const auto scalars = text.toUcs4();
    if (scalars.size() == 1)
        lookup(FT_ENCODING_UNICODE, scalars[0]);
    if (symbolic)
        lookup(FT_ENCODING_UNICODE, code);
    if (original)
        FT_Set_Charmap(d->face, original);
    return result;
}
QPainterPath PdfFontProgram::outline(int glyph, bool includeNotdef) const {
    QPainterPath path;
    if (!d->face || glyph < 0 || (glyph == 0 && !includeNotdef) || glyph >= d->face->num_glyphs ||
        FT_Load_Glyph(d->face, glyph, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) ||
        d->face->glyph->format != FT_GLYPH_FORMAT_OUTLINE)
        return path;
    struct Pen {
        QPainterPath path;
        double units;
        QPointF point(const FT_Vector *p) const { return QPointF(p->x / units, p->y / units); }
    } pen{{}, double(std::max<FT_UShort>(1, d->face->units_per_EM))};
    FT_Outline_Funcs callbacks{};
    callbacks.move_to = [](const FT_Vector *v, void *data) {
        auto &p = *static_cast<Pen *>(data);
        if (!p.path.isEmpty())
            p.path.closeSubpath();
        p.path.moveTo(p.point(v));
        return 0;
    };
    callbacks.line_to = [](const FT_Vector *v, void *data) {
        auto &p = *static_cast<Pen *>(data);
        p.path.lineTo(p.point(v));
        return 0;
    };
    callbacks.conic_to = [](const FT_Vector *c, const FT_Vector *v, void *data) {
        auto &p = *static_cast<Pen *>(data);
        p.path.quadTo(p.point(c), p.point(v));
        return 0;
    };
    callbacks.cubic_to = [](const FT_Vector *a, const FT_Vector *b, const FT_Vector *v, void *data) {
        auto &p = *static_cast<Pen *>(data);
        p.path.cubicTo(p.point(a), p.point(b), p.point(v));
        return 0;
    };
    if (FT_Outline_Decompose(&d->face->glyph->outline, &callbacks, &pen))
        return {};
    pen.path.closeSubpath();
    pen.path.setFillRule(Qt::WindingFill);
    return pen.path;
}

namespace {
void put16(QByteArray &b, qsizetype at, qint64 value) { qToBigEndian<quint16>(quint16(value),b.data()+at); }
void put32(QByteArray &b, qsizetype at, quint32 value) { qToBigEndian<quint32>(value,b.data()+at); }
QByteArray utf16(const QString &s) {
    QByteArray b(s.size()*2,0);for(qsizetype i=0;i<s.size();++i)put16(b,2*i,s[i].unicode());return b;
}
QByteArray privateNames(const QByteArray &source, const QString &family, const QString &style,
                        const QString &postscript, const QString &notice) {
    struct Record { quint16 platform,encoding,language,id; QByteArray data; };
    QList<Record> records;QList<QByteArray> languages;
    const auto u16=[&](qsizetype at){return qFromBigEndian<quint16>(source.constData()+at);};
    if(!source.isEmpty()) {
        if(source.size()<6 || u16(0)>1)return {};
        const int count=u16(2),strings=u16(4);
        if(count>4096 || 6+qint64(count)*12>source.size() || strings>source.size())return {};
        const auto string=[&](int length,int offset)->QByteArray {
            return qint64(strings)+offset+length<=source.size()?source.mid(strings+offset,length):QByteArray();
        };
        for(int i=0;i<count;++i) {
            const qsizetype at=6+i*12;Record r{u16(at),u16(at+2),u16(at+4),u16(at+6),string(u16(at+8),u16(at+10))};
            if(r.data.size()!=u16(at+8))return {};
            if(r.id==1 || r.id==3 || r.id==4 || r.id==16 || r.id==21)
                r.data=(r.platform==0 || r.platform==3)?utf16(family):family.toLatin1();
            records.append(r);
        }
        if(u16(0)==1) {
            const qsizetype at=6+count*12;
            if(at+2>source.size())return {};
            const int count=u16(at);if(count>256 || at+2+count*4>source.size())return {};
            for(int i=0;i<count;++i) {
                auto value=string(u16(at+2+i*4),u16(at+4+i*4));
                if(value.size()!=u16(at+2+i*4))return {};languages.append(value);
            }
        }
    } else {
        for(const auto &entry:QList<QPair<int,QString>>{{0,notice},{1,family},{2,style},{3,family},{4,family},{5,"Version 1.0"},{6,postscript},{16,family},{17,style}})
            records.append({3,1,0x409,quint16(entry.first),utf16(entry.second)});
    }
    const int header=6+records.size()*12+(languages.isEmpty()?0:2+languages.size()*4);
    if(header>65535)return {};
    QByteArray out(header,0),strings;put16(out,0,languages.isEmpty()?0:1);put16(out,2,records.size());put16(out,4,header);
    for(int i=0;i<records.size();++i) {
        const auto &r=records[i];const int at=6+i*12;
        if(r.data.size()>65535 || strings.size()+r.data.size()>65535)return {};
        put16(out,at,r.platform);put16(out,at+2,r.encoding);put16(out,at+4,r.language);put16(out,at+6,r.id);
        put16(out,at+8,r.data.size());put16(out,at+10,strings.size());strings+=r.data;
    }
    if(!languages.isEmpty()) {
        const int at=6+records.size()*12;put16(out,at,languages.size());
        for(int i=0;i<languages.size();++i) {
            if(strings.size()+languages[i].size()>65535)return {};
            put16(out,at+2+i*4,languages[i].size());put16(out,at+4+i*4,strings.size());strings+=languages[i];
        }
    }
    return out+strings;
}
quint32 checksum(QByteArray bytes) {
    while(bytes.size()%4)bytes+='\0';quint32 result=0;
    for(qsizetype i=0;i<bytes.size();i+=4)result+=qFromBigEndian<quint32>(bytes.constData()+i);return result;
}
QByteArray sfnt(QMap<QByteArray,QByteArray> tables, bool cff) {
    if(tables.size()>256 || tables.value("head").size()<54 || tables.value("name").isEmpty())return {};
    put32(tables["head"],8,0);
    const int count=tables.size();QByteArray result(12+count*16,0);
    put32(result,0,cff?0x4f54544f:0x00010000);put16(result,4,count);
    int power=1,selector=0;while(power*2<=count){power*=2;++selector;}
    put16(result,6,power*16);put16(result,8,selector);put16(result,10,count*16-power*16);
    int record=12,head=0;
    for(auto it=tables.cbegin();it!=tables.cend();++it,record+=16) {
        ReadBudget::checkpoint();
        if(it.key().size()!=4 || result.size()+it->size()>32*1024*1024)return {};
        std::memcpy(result.data()+record,it.key().constData(),4);put32(result,record+4,checksum(*it));
        put32(result,record+8,result.size());put32(result,record+12,it->size());
        if(it.key()=="head")head=result.size();result+=*it;while(result.size()%4)result+='\0';
    }
    put32(result,head+8,0xb1b0afba-checksum(result));return result;
}
}

QByteArray PdfFontProgram::isolatedOpenType(const QString &family, const QMap<quint32,quint32> &unicode) const {
    if(!d->face || (d->face->num_faces!=1 && !d->selectedCollectionFace) || d->face->num_glyphs<1 || d->face->num_glyphs>65535
       || family.isEmpty() || family.size()>128 || family.trimmed()!=family)return {};
    for(QChar c:family)if(c.unicode()<32 || c.unicode()>126)return {};
    ReadBudget::checkpoint();QMap<QByteArray,QByteArray> tables;
    const auto characterMap=[&]() -> QByteArray {
        QMap<quint32,quint32> mapping;
        if(!FT_Select_Charmap(d->face,FT_ENCODING_UNICODE)) {
            FT_UInt glyph=0;FT_ULong cp=FT_Get_First_Char(d->face,&glyph);
            while(glyph) {
                if(mapping.size()%256==0)ReadBudget::checkpoint();
                if(mapping.size()>=131072)return {};
                if(cp<=0x10ffff && !(cp>=0xd800 && cp<=0xdfff))mapping.insert(cp,glyph);
                cp=FT_Get_Next_Char(d->face,cp,&glyph);
            }
        }
        if(unicode.size()>131072)return {};
        for(auto it=unicode.cbegin();it!=unicode.cend();++it) {
            if(it.key()>0x10ffff || (it.key()>=0xd800 && it.key()<=0xdfff) || !it.value() || it.value()>=quint32(d->face->num_glyphs))return {};
            // Existing Unicode mappings identify the font's default glyphs;
            // a PDF can also contain an alternate of the same character.
            if(!mapping.contains(it.key()))mapping.insert(it.key(),it.value());
        }
        if(mapping.isEmpty() || mapping.size()>131072)return {};
        QByteArray cmap(28+mapping.size()*12,0);put16(cmap,2,1);put16(cmap,4,3);put16(cmap,6,10);put32(cmap,8,12);
        put16(cmap,12,12);put32(cmap,16,16+mapping.size()*12);put32(cmap,24,mapping.size());int at=28;
        for(auto it=mapping.cbegin();it!=mapping.cend();++it,at+=12){put32(cmap,at,it.key());put32(cmap,at+4,it.key());put32(cmap,at+8,it.value());}
        return cmap;
    };
    if(FT_IS_SFNT(d->face)) {
        FT_ULong count=0;if(FT_Sfnt_Table_Info(d->face,0,nullptr,&count) || count>256)return {};
        qint64 total=0;
        for(FT_UInt i=0;i<count;++i) {
            ReadBudget::checkpoint();FT_ULong tag=0,length=0;
            if(FT_Sfnt_Table_Info(d->face,i,&tag,&length) || length>16*1024*1024 || (total+=length)>32*1024*1024)return {};
            QByteArray name(4,0);put32(name,0,tag);if(name=="DSIG")continue; // Renaming invalidates the original signature.
            QByteArray bytes(length,0);if(FT_Load_Sfnt_Table(d->face,tag,0,reinterpret_cast<FT_Byte*>(bytes.data()),&length))return {};
            if(tables.contains(name))return {};tables.insert(name,bytes);
        }
        if(tables.value("name").isEmpty())return {};
        tables["name"]=privateNames(tables.value("name"),family,{},{},{});
        if(!unicode.isEmpty()){tables["cmap"]=characterMap();if(tables["cmap"].isEmpty())return {};}
        return sfnt(tables,tables.contains("CFF ") || tables.contains("CFF2"));
    }
    const char *format=FT_Get_Font_Format(d->face);
    if(!format || std::strcmp(format,"CFF") || d->bytes.isEmpty() || uchar(d->bytes[0])!=1)return {};
    const auto face=d->face;const int units=face->units_per_EM,n=face->num_glyphs;
    if(units<16 || units>16384)return {};
    const auto cmap=characterMap();if(cmap.isEmpty())return {};
    tables["cmap"]=cmap;tables["CFF "]=d->bytes;
    QByteArray hmtx(n*4,0);int maxAdvance=0,minLsb=32767,minRsb=32767,maxExtent=-32768; qint64 advanceSum=0;
    const auto signed16=[](qint64 x){return x>=-32768 && x<=32767;};
    for(int i=0;i<n;++i) {
        if(i%256==0)ReadBudget::checkpoint();
        if(FT_Load_Glyph(face,i,FT_LOAD_NO_SCALE|FT_LOAD_NO_HINTING|FT_LOAD_NO_BITMAP))return {};
        const auto &m=face->glyph->metrics;const qint64 advance=m.horiAdvance,lsb=m.horiBearingX,rsb=advance-lsb-m.width,extent=lsb+m.width;
        if(advance<0 || advance>65535 || !signed16(lsb) || !signed16(rsb) || !signed16(extent))return {};
        put16(hmtx,i*4,advance);put16(hmtx,i*4+2,lsb);advanceSum+=advance;
        maxAdvance=std::max(maxAdvance,int(advance));minLsb=std::min(minLsb,int(lsb));minRsb=std::min(minRsb,int(rsb));maxExtent=std::max(maxExtent,int(extent));
    }
    const QRawFont raw(d->bytes,units,QFont::PreferNoHinting);if(!raw.isValid())return {};
    const bool bold=face->style_flags&FT_STYLE_FLAG_BOLD,italic=face->style_flags&FT_STYLE_FLAG_ITALIC;
    for(qint64 value:{face->bbox.xMin,face->bbox.yMin,face->bbox.xMax,face->bbox.yMax,FT_Pos(face->ascender),FT_Pos(face->descender),FT_Pos(face->height-face->ascender+face->descender)})if(!signed16(value))return {};
    QByteArray head(54,0);put32(head,0,0x10000);put32(head,4,0x10000);put32(head,12,0x5f0f3cf5);put16(head,18,units);
    put16(head,36,face->bbox.xMin);put16(head,38,face->bbox.yMin);put16(head,40,face->bbox.xMax);put16(head,42,face->bbox.yMax);
    put16(head,44,(bold?1:0)|(italic?2:0));put16(head,46,8);put16(head,48,2);tables["head"]=head;
    QByteArray hhea(36,0);put32(hhea,0,0x10000);put16(hhea,4,face->ascender);put16(hhea,6,face->descender);put16(hhea,8,face->height-face->ascender+face->descender);
    put16(hhea,10,maxAdvance);put16(hhea,12,minLsb);put16(hhea,14,minRsb);put16(hhea,16,maxExtent);put16(hhea,18,1);put16(hhea,34,n);tables["hhea"]=hhea;tables["hmtx"]=hmtx;
    QByteArray maxp(6,0);put32(maxp,0,0x5000);put16(maxp,4,n);tables["maxp"]=maxp;
    PS_FontInfoRec info{};FT_Get_PS_Font_Info(face,&info);
    QString weight=QString::fromLatin1(info.weight?info.weight:"").toLower();weight.remove(' ');weight.remove('-');
    const int fontWeight=weight.contains("black") || weight.contains("heavy")?900:
        weight.contains("extrabold") || weight.contains("ultrabold")?800:
        weight.contains("semibold") || weight.contains("demi")?600:weight.contains("bold")?700:
        weight.contains("medium")?500:weight.contains("extralight") || weight.contains("ultralight")?200:
        weight.contains("light")?300:weight.contains("thin")?100:bold?700:400;
    QByteArray os2(96,0);put16(os2,0,4);put16(os2,2,std::min<qint64>(32767,advanceSum/n));put16(os2,4,fontWeight);put16(os2,6,5);
    // Use typographic metrics consistently. These come from the original CFF.
    put16(os2,62,(italic?1:0)|(bold?32:0)|(!bold&&!italic?64:0)|128);put16(os2,64,std::min(qFromBigEndian<quint32>(cmap.constData()+28),quint32(65535)));put16(os2,66,std::min(qFromBigEndian<quint32>(cmap.constData()+cmap.size()-8),quint32(65535)));
    put16(os2,68,face->ascender);put16(os2,70,face->descender);put16(os2,72,face->height-face->ascender+face->descender);
    put16(os2,74,std::max<FT_Pos>(0,face->bbox.yMax));put16(os2,76,std::max<FT_Pos>(0,-face->bbox.yMin));put16(os2,86,qRound(raw.xHeight()));put16(os2,88,qRound(raw.capHeight()));put16(os2,90,0);put16(os2,92,32);put16(os2,94,2);tables["OS/2"]=os2;
    QByteArray post(32,0);put32(post,0,0x30000);put32(post,4,quint32(qint32(info.italic_angle*65536)));put16(post,8,face->underline_position);put16(post,10,face->underline_thickness);put32(post,12,FT_IS_FIXED_WIDTH(face)?1:0);tables["post"]=post;
    const char *ps=FT_Get_Postscript_Name(face);if(!ps)return {};
    tables["name"]=privateNames({},family,QString::fromLatin1(face->style_name?face->style_name:"Regular"),QString::fromLatin1(ps),QString::fromLatin1(info.notice?info.notice:""));
    return sfnt(tables,true);
}

QByteArray PdfFontProgram::withLayoutMetrics(const QMap<quint32,qreal> &pairs, qreal ascender) const {
    if(!std::isfinite(ascender) || ascender<0 || ascender>4 || pairs.size()>4096)return {};
    const auto program=isolatedOpenType(QStringLiteral("OmaVector Recovered Font"));
    if(program.isEmpty())return {};
    QMap<QByteArray,QByteArray> tables;
    const int count=qFromBigEndian<quint16>(program.constData()+4);
    for(int i=0;i<count;++i) {
        ReadBudget::checkpoint();const char *entry=program.constData()+12+i*16;
        const auto offset=qFromBigEndian<quint32>(entry+8),length=qFromBigEndian<quint32>(entry+12);
        tables.insert(QByteArray(entry,4),program.mid(offset,length));
    }
    if(ascender>0) {
        // OVAM v1: uint32 version, signed 16.16 design ascender in em units.
        // This is not hhea/OS2 ascent: those retain the font's global metrics.
        QByteArray metric(8,0);put32(metric,0,0x10000);put32(metric,4,qRound64(ascender*65536));
        tables["OVAM"]=metric;
    }
    if(!pairs.isEmpty()) {
        if(tables.contains("GPOS") || tables.contains("kern") || tables.contains("kerx"))return {};
        const int units=d->face->units_per_EM,n=d->face->num_glyphs;
        QMap<quint16,QList<QPair<quint16,qint16>>> groups;
        for(auto it=pairs.cbegin();it!=pairs.cend();++it) {
            const auto left=quint16(it.key()>>16),right=quint16(it.key());
            if(!left || !right || left>=n || right>=n || !std::isfinite(it.value()) || std::abs(it.value())>2)return {};
            const qint64 amount=qRound64(it.value()*units);if(amount<-32768 || amount>32767)return {};
            groups[left].append({right,qint16(amount)});
        }
        // GPOS PairPos format1, xAdvance on the first glyph. The bounded pair
        // count keeps every Offset16 representable even with unique lefts.
        QByteArray positioning(10+2*groups.size(),0);put16(positioning,0,1);put16(positioning,4,4);put16(positioning,8,groups.size());
        int index=0;
        for(auto it=groups.cbegin();it!=groups.cend();++it,++index) {
            put16(positioning,10+2*index,positioning.size());
            QByteArray set(2+4*it->size(),0);put16(set,0,it->size());int at=2;
            for(const auto &pair:*it) {put16(set,at,pair.first);put16(set,at+2,pair.second);at+=4;}
            positioning+=set;
        }
        put16(positioning,2,positioning.size());
        QByteArray coverage(4+2*groups.size(),0);put16(coverage,0,1);put16(coverage,2,groups.size());index=0;
        for(auto it=groups.cbegin();it!=groups.cend();++it)put16(coverage,4+2*index++,it.key());
        positioning+=coverage;
        // DFLT default language exposes a single optional 'kern' feature.
        QByteArray gpos(56,0);put32(gpos,0,0x10000);put16(gpos,4,10);put16(gpos,6,30);put16(gpos,8,44);
        put16(gpos,10,1);std::memcpy(gpos.data()+12,"DFLT",4);put16(gpos,16,8);
        put16(gpos,18,4);put16(gpos,24,0xffff);put16(gpos,26,1);
        put16(gpos,30,1);std::memcpy(gpos.data()+32,"kern",4);put16(gpos,36,8);put16(gpos,40,1);
        put16(gpos,44,1);put16(gpos,46,4);put16(gpos,48,2);put16(gpos,52,1);put16(gpos,54,8);
        tables["GPOS"]=gpos+positioning;
    }
    return sfnt(tables,tables.contains("CFF ") || tables.contains("CFF2"));
}

qreal PdfFontProgram::recoveredAscender(const QRawFont &font) {
    const auto data=font.fontTable("OVAM");
    if(data.size()!=8 || qFromBigEndian<quint32>(data.constData())!=0x10000)return 0;
    const qreal value=qFromBigEndian<qint32>(data.constData()+4)/65536.;
    return value>0 && value<=4 ? value : 0;
}

QByteArray PdfFontProgram::installedSource(const QRawFont &raw) {
#if defined(Q_OS_LINUX)
    if(!raw.isValid() || !raw.fontTable("fvar").isEmpty())return {};
    std::unique_ptr<FcPattern,decltype(&FcPatternDestroy)> pattern(FcPatternCreate(),FcPatternDestroy);
    std::unique_ptr<FcObjectSet,decltype(&FcObjectSetDestroy)> objects(FcObjectSetBuild(FC_FILE,FC_INDEX,nullptr),FcObjectSetDestroy);
    if(!pattern || !objects)return {};
    const auto family=raw.familyName().toUtf8(),style=raw.styleName().toUtf8();
    FcPatternAddString(pattern.get(),FC_FAMILY,reinterpret_cast<const FcChar8*>(family.constData()));
    FcPatternAddString(pattern.get(),FC_STYLE,reinterpret_cast<const FcChar8*>(style.constData()));
    std::unique_ptr<FcFontSet,decltype(&FcFontSetDestroy)> fonts(FcFontList(nullptr,pattern.get(),objects.get()),FcFontSetDestroy);
    if(!fonts || fonts->nfont>512)return {};
    for(int i=0;i<fonts->nfont;++i) {
        ReadBudget::checkpoint();FcChar8 *path=nullptr;int index=0;
        if(FcPatternGetString(fonts->fonts[i],FC_FILE,0,&path)!=FcResultMatch || FcPatternGetInteger(fonts->fonts[i],FC_INDEX,0,&index)!=FcResultMatch || index<0 || index>65535)continue;
        QFile file(QString::fromUtf8(reinterpret_cast<const char*>(path)));
        if(!file.open(QIODevice::ReadOnly) || file.size()>16*1024*1024)continue;
        PdfFontProgram source(file.readAll());if(!source.valid())continue;
        FT_Done_Face(source.d->face);source.d->face=nullptr;
        if(FT_New_Memory_Face(source.d->library,reinterpret_cast<const FT_Byte*>(source.d->bytes.constData()),source.d->bytes.size(),index,&source.d->face))continue;
        if(!FT_IS_SFNT(source.d->face))continue;
        bool exact=true;
        for(const char *tag:{"head","maxp","cmap","name","OS/2","hhea","hmtx","glyf","loca","CFF ","GSUB","GPOS","fvar"}) {
            const auto expected=raw.fontTable(tag);FT_ULong size=0;const auto code=qFromBigEndian<quint32>(tag);
            const bool missing=FT_Load_Sfnt_Table(source.d->face,code,0,nullptr,&size)!=0;
            if(missing){if(!expected.isEmpty()){exact=false;break;}continue;}
            if(size!=FT_ULong(expected.size())){exact=false;break;}
            QByteArray actual(size,0);
            if(FT_Load_Sfnt_Table(source.d->face,code,0,reinterpret_cast<FT_Byte*>(actual.data()),&size) || actual!=expected){exact=false;break;}
        }
        if(!exact)continue;
        source.d->selectedCollectionFace=true;
        return source.isolatedOpenType(QStringLiteral("OmaVector Original Font"));
    }
#else
    Q_UNUSED(raw);
#endif
    return {};
}

bool PdfFontProgram::compatibleFullFont(const QByteArray &bytes) const {
    PdfFontProgram full(bytes);
    if(!valid() || !full.valid() || !d->face->units_per_EM || !full.d->face->units_per_EM || full.d->face->num_glyphs<d->face->num_glyphs)return false;
    const auto identity=[](QByteArray name) {
        while(name.size()>7 && name[6]=='+' && std::all_of(name.cbegin(),name.cbegin()+6,[](char c){return c>='A' && c<='Z';}))name.remove(0,7);
        return name;
    };
    if(identity(postScriptName()).isEmpty() || identity(postScriptName())!=identity(full.postScriptName()))return false;
    // Illustrator's CFF subset and a local quadratic conversion can describe
    // the same face with different curve segmentation. Require every retained
    // glyph and advance to agree. The boundary allowance is the standard
    // cu2qu 1/1000-em conversion error plus rounding each quadratic control
    // coordinate to a design unit (sqrt(.5), scaled to the comparison em).
    // https://fonttools.readthedocs.io/en/latest/_modules/fontTools/cu2qu/ufo.html
    // It does not admit arbitrary same-name replacements or change import's
    // independent saved-artwork verification thresholds.
    const double curveError=2048*.001+0.7071067811865476*2048/full.d->face->units_per_EM;
    QPainterPathStroker stroke;stroke.setWidth(2*curveError);stroke.setCurveThreshold(.01);stroke.setJoinStyle(Qt::RoundJoin);stroke.setCapStyle(Qt::RoundCap);
    const auto design=QTransform::fromScale(2048,2048);
    for(int glyph=1;glyph<d->face->num_glyphs;++glyph) {
        ReadBudget::checkpoint();const auto name=glyphName(glyph).toLatin1();
        int target=name.isEmpty()?0:int(FT_Get_Name_Index(full.d->face,name.constData()));
        if(!target) {
            const auto text=unicode(glyph).toUcs4();
            if(text.size()==1 && !FT_Select_Charmap(full.d->face,FT_ENCODING_UNICODE))target=FT_Get_Char_Index(full.d->face,text.first());
        }
        if(!target)return false;
        if(FT_Load_Glyph(d->face,glyph,FT_LOAD_NO_SCALE|FT_LOAD_NO_HINTING|FT_LOAD_NO_BITMAP)
           || FT_Load_Glyph(full.d->face,target,FT_LOAD_NO_SCALE|FT_LOAD_NO_HINTING|FT_LOAD_NO_BITMAP))return false;
        const double advance=double(d->face->glyph->metrics.horiAdvance)/d->face->units_per_EM;
        const double other=double(full.d->face->glyph->metrics.horiAdvance)/full.d->face->units_per_EM;
        if(std::abs(advance-other)>1./2048)return false;
        const auto a=design.map(outline(glyph)),b=design.map(full.outline(target));
        if(a==b)continue;if(a.isEmpty()!=b.isEmpty())return false;
        const auto x=a.boundingRect(),y=b.boundingRect();
        if(std::max({std::abs(x.left()-y.left()),std::abs(x.right()-y.right()),std::abs(x.top()-y.top()),std::abs(x.bottom()-y.bottom())})>2)return false;
        if(!a.subtracted(b.united(stroke.createStroke(b))).isEmpty() || !b.subtracted(a.united(stroke.createStroke(a))).isEmpty())return false;
    }
    return d->face->num_glyphs>1;
}
