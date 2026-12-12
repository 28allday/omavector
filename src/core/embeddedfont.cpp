#include "embeddedfont.h"
#include "pdffont.h"
#include "readbudget.h"
#include <QCryptographicHash>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QRawFont>
#include <QTemporaryFile>
#include <QDir>
#include <atomic>

namespace {
constexpr qint64 ProgramLimit=16*1024*1024, ActiveLimit=128*1024*1024;
std::atomic<qint64> activeBytes{0};
// The containers a document's font can arrive in: an sfnt (TrueType, OpenType,
// collection, WOFF), a bare CFF program, or a Type 1 program (text or binary).
// Anything else is refused before a font parser sees it.
bool sfntProgram(const QByteArray &bytes) {
    return bytes.size()>=12 && (bytes.startsWith(QByteArrayView("\0\1\0\0",4)) || bytes.startsWith("OTTO") || bytes.startsWith("true"));
}
bool knownProgram(const QByteArray &bytes) {
    if(bytes.size()<4)return false;
    if(sfntProgram(bytes) || bytes.startsWith("typ1") || bytes.startsWith("ttcf") || bytes.startsWith("wOFF") || bytes.startsWith("wOF2"))return true;
    const uchar first=uchar(bytes[0]),second=uchar(bytes[1]);
    return (first=='%' && second=='!') || (first==0x80 && second==1) || (first==1 && second==0);
}
}
EmbeddedFont::~EmbeddedFont() {
    if(m_id>=0 && qGuiApp && !QCoreApplication::closingDown())QFontDatabase::removeApplicationFont(m_id);
    activeBytes.fetch_sub(m_cost);
}
EmbeddedFont::Ptr EmbeddedFont::load(const QByteArray &bytes, QString *error) {
    const auto fail=[&](const QString &message)->Ptr{if(error)*error=message;return {};};
    if(!qGuiApp || bytes.isEmpty() || bytes.size()>ProgramLimit)return fail(QStringLiteral("Invalid embedded font size or application context."));
    if(!knownProgram(bytes))return fail(QStringLiteral("Unsupported or invalid embedded font program."));
    ReadBudget::checkpoint();
    const auto hash=QCryptographicHash::hash(bytes,QCryptographicHash::Sha256);
    static QMutex mutex;static QMap<QByteArray,std::weak_ptr<const EmbeddedFont>> cache;
    QMutexLocker lock(&mutex);
    if(auto found=cache.value(hash).lock())return found;
    for(auto it=cache.begin();it!=cache.end();)if(it->expired())it=cache.erase(it);else ++it;
    if(cache.size()>=512)return fail(QStringLiteral("Too many live embedded fonts."));
    auto font=std::shared_ptr<EmbeddedFont>(new EmbeddedFont);
    font->m_family=QStringLiteral(".OmaVectorEmbedded-")+QString::fromLatin1(hash.toHex());
    PdfFontProgram original(bytes);const auto program=original.isolatedOpenType(font->m_family);
    if(!sfntProgram(program))return fail(QStringLiteral("Unsupported or invalid embedded font program."));
    const qint64 cost=bytes.size()+program.size();
    if(cost>ActiveLimit-activeBytes.load())return fail(QStringLiteral("Embedded fonts exceed their memory limit."));
    ImportBudget::charge(ImportBudget::Decoded,cost);
    font->m_cost=cost;activeBytes.fetch_add(cost);
    // A unique filename keeps Qt/FreeType's face cache distinct when an
    // application-font slot is removed and reused for another program.
    // The file is private to this font's lifetime, never installed globally.
    font->m_programFile=std::make_unique<QTemporaryFile>(QDir::tempPath()+QStringLiteral("/omavector-font-XXXXXX"));
    if(!font->m_programFile->open() || font->m_programFile->write(program)!=program.size()
        || !font->m_programFile->flush())return fail(QStringLiteral("Cannot prepare the isolated embedded font."));
    font->m_programFile->close();
    font->m_id=QFontDatabase::addApplicationFont(font->m_programFile->fileName());
    if(font->m_id<0 || QFontDatabase::applicationFontFamilies(font->m_id)!=QStringList{font->m_family})
        return fail(QStringLiteral("Cannot load the isolated embedded font."));
    font->m_source=bytes;font->m_fingerprint=hash;cache.insert(hash,font);return font;
}
QString EmbeddedFont::key(const QString &family, int weight, bool italic) {
    return QString::fromUtf8(QJsonDocument(QJsonArray{family.trimmed().toCaseFolded(),weight,italic}).toJson(QJsonDocument::Compact));
}
QString EmbeddedFont::encode(const Map &fonts, Programs *programs) {
    if(fonts.isEmpty())return {};
    QJsonObject result;
    for(auto it=fonts.cbegin();it!=fonts.cend();++it)if(*it) {
        if (programs) {
            const QString hash=QString::fromLatin1((*it)->fingerprint().toHex());
            programs->insert(hash,*it);result[it.key()]=hash;
        } else result[it.key()]=QString::fromLatin1((*it)->source().toBase64());
    }
    if (programs) result=QJsonObject{{"v",2},{"fonts",result}};
    return QString::fromLatin1(QJsonDocument(result).toJson(QJsonDocument::Compact).toBase64());
}
std::optional<EmbeddedFont::Map> EmbeddedFont::decode(const QString &encoded, QString *error, const Programs *programs) {
    const auto fail=[&]()->std::optional<Map>{if(error && error->isEmpty())*error=QStringLiteral("Invalid or excessive embedded font references.");return {};};
    if(encoded.size()>64*1024*1024)return fail();
    const auto json=QByteArray::fromBase64Encoding(encoded.toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
    if(!json)return fail();const auto document=QJsonDocument::fromJson(json.decoded);
    if(!document.isObject())return fail();
    auto object=document.object();
    const bool references=object.contains("v");
    if (references) {
        if (!programs || object.size()!=2 || object.value("v").toDouble(-1)!=2 || !object.value("fonts").isObject())return fail();
        object=object.value("fonts").toObject();
    }
    if(object.size()>32)return fail();
    Map result;qint64 total=0;
    for(auto it=object.begin();it!=object.end();++it) {
        ReadBudget::checkpoint();const auto identity=QJsonDocument::fromJson(it.key().toUtf8()).array();
        if(identity.size()!=3 || !identity[0].isString() || identity[0].toString().isEmpty() || identity[0].toString().size()>512
           || !identity[1].isDouble() || identity[1].toDouble()!=identity[1].toInt() || identity[1].toInt()<1 || identity[1].toInt()>1000
           || !identity[2].isBool() || key(identity[0].toString(),identity[1].toInt(),identity[2].toBool())!=it.key() || !it->isString())return fail();
        if (references) {
            const auto font=programs->value(it->toString());
            if (!font || (total+=font->source().size())>32*1024*1024)return fail();
            result.insert(it.key(),font);continue;
        }
        const auto data=QByteArray::fromBase64Encoding(it->toString().toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
        if(!data || data.decoded.isEmpty() || data.decoded.size()>ProgramLimit || (total+=data.decoded.size())>32*1024*1024)return fail();
        auto font=load(data.decoded,error);if(!font)return {};result.insert(it.key(),font);
    }
    return result;
}

QString EmbeddedFont::encodePrograms(const Programs &programs) {
    QJsonObject object;
    for (auto it=programs.cbegin();it!=programs.cend();++it)
        if (*it)object[it.key()]=QString::fromLatin1((*it)->source().toBase64());
    return QString::fromLatin1(QJsonDocument(object).toJson(QJsonDocument::Compact).toBase64());
}

std::optional<EmbeddedFont::Programs> EmbeddedFont::decodePrograms(const QString &encoded, QString *error) {
    const auto fail=[&]()->std::optional<Programs>{if(error)*error=QStringLiteral("Invalid or excessive shared font programs.");return {};};
    if(encoded.size()>128*1024*1024)return fail();
    const auto decoded=QByteArray::fromBase64Encoding(encoded.toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
    if(!decoded)return fail();
    const auto json=QJsonDocument::fromJson(decoded.decoded);
    if(!json.isObject() || json.object().size()>512)return fail();
    Programs result;qint64 total=0;
    const auto object=json.object();
    for(auto it=object.begin();it!=object.end();++it) {
        ReadBudget::checkpoint();
        if(it.key().size()!=64 || !it->isString())return fail();
        const auto data=QByteArray::fromBase64Encoding(it->toString().toLatin1(),QByteArray::AbortOnBase64DecodingErrors);
        if(!data || data.decoded.isEmpty() || data.decoded.size()>ProgramLimit || (total+=data.decoded.size())>64*1024*1024)return fail();
        if(QString::fromLatin1(QCryptographicHash::hash(data.decoded,QCryptographicHash::Sha256).toHex())!=it.key())return fail();
        auto font=load(data.decoded,error);if(!font)return {};
        result.insert(it.key(),std::move(font));
    }
    return result;
}
