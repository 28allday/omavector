#include "atecodec.h"
#include <QSet>
#include <cmath>
#include <utility>

namespace AteCodec {
namespace {
bool space(char c) { return c=='\0' || c=='\t' || c=='\n' || c=='\f' || c=='\r' || c==' '; }
bool delimiter(char c) { return c=='(' || c==')' || c=='<' || c=='>' || c=='[' || c==']' || c=='{' || c=='}' || c=='/' || c=='%'; }
bool digit(char c) { return c>='0' && c<='9'; }
bool validName(const QByteArray &name) {
    if (name.isEmpty()) return false;
    for (char c:name) if (space(c) || delimiter(c)) return false;
    return true;
}
bool limitsValid(const Limits &limits) {
    const Limits maximum;
    return limits.bytes>=0 && limits.bytes<=maximum.bytes && limits.nodes>0 && limits.nodes<=maximum.nodes && limits.depth>=0 && limits.depth<=maximum.depth;
}
bool fail(QString *error, const QString &message) { if (error) *error=message; return false; }
int hex(char c) {
    if (c>='0' && c<='9') return c-'0';
    if (c>='a' && c<='f') return c-'a'+10;
    if (c>='A' && c<='F') return c-'A'+10;
    return -1;
}
// Preserve numeric spelling without requiring arbitrary precision arithmetic.
// Conversion to native qint64/double remains optional and checked separately.
bool numeric(const QByteArray &raw, bool &integer) {
    qsizetype p=0;
    if (p<raw.size() && (raw[p]=='+' || raw[p]=='-')) ++p;
    qsizetype before=0, after=0, firstNonzero=-1, count=0;
    while (p<raw.size() && digit(raw[p])) { if (raw[p]!='0' && firstNonzero<0) firstNonzero=count; ++p; ++before; ++count; }
    integer=true;
    if (p<raw.size() && raw[p]=='.') {
        integer=false; ++p;
        while (p<raw.size() && digit(raw[p])) { if (raw[p]!='0' && firstNonzero<0) firstNonzero=count; ++p; ++after; ++count; }
    }
    if (!count) return false;
    qint64 exponent=0;
    if (p<raw.size() && (raw[p]=='e' || raw[p]=='E')) {
        integer=false; ++p; bool negative=false;
        if (p<raw.size() && (raw[p]=='+' || raw[p]=='-')) negative=raw[p++]=='-';
        const qsizetype start=p;
        while (p<raw.size() && digit(raw[p])) {
            // An exponent larger than the entire bounded token cannot bring
            // its significant decimal position back into our allowed range.
            if (exponent>raw.size()+1001) return false;
            exponent=exponent*10+(raw[p++]-'0');
        }
        if (p==start) return false;
        if (negative) exponent=-exponent;
    }
    const qint64 adjusted=firstNonzero<0 ? exponent-after : exponent+before-firstNonzero-1;
    return p==raw.size() && adjusted>=-1000 && adjusted<=1000;
}
} // namespace

qsizetype Node::size() const { return m_kind==Kind::Dictionary ? m_children.size()/2 : m_kind==Kind::Array ? m_children.size() : 0; }
const Node *Node::get(const QByteArray &name) const {
    if (m_kind==Kind::Dictionary) for (qsizetype i=0;i<m_children.size();i+=2) if (m_children[i].m_value==name) return &m_children[i+1];
    return nullptr;
}
Node *Node::get(const QByteArray &name) {
    if (m_kind==Kind::Dictionary) for (qsizetype i=0;i<m_children.size();i+=2) if (std::as_const(m_children)[i].m_value==name) return &m_children[i+1];
    return nullptr;
}
const Node *Node::at(qsizetype i) const { return m_kind==Kind::Array && i>=0 && i<m_children.size() ? &m_children[i] : nullptr; }
Node *Node::at(qsizetype i) { return m_kind==Kind::Array && i>=0 && i<m_children.size() ? &m_children[i] : nullptr; }
QByteArray Node::key(qsizetype i) const { return m_kind==Kind::Dictionary && i>=0 && i<size() ? m_children[i*2].m_value : QByteArray(); }
const Node *Node::value(qsizetype i) const { return m_kind==Kind::Dictionary && i>=0 && i<size() ? &m_children[i*2+1] : nullptr; }
Node *Node::value(qsizetype i) { return m_kind==Kind::Dictionary && i>=0 && i<size() ? &m_children[i*2+1] : nullptr; }
QByteArray Node::bytes() const { return m_kind==Kind::String || m_kind==Kind::Name ? m_value : QByteArray(); }
QByteArray Node::numberSpelling() const { return m_kind==Kind::Integer || m_kind==Kind::Real ? m_value : QByteArray(); }
qint64 Node::toInteger(bool *ok) const { bool good=false; const qint64 n=m_kind==Kind::Integer ? m_value.toLongLong(&good) : 0; if(ok)*ok=good;return n; }
double Node::toReal(bool *ok) const { bool good=false; const double n=m_kind==Kind::Integer || m_kind==Kind::Real ? m_value.toDouble(&good) : 0; good&=std::isfinite(n);if(ok)*ok=good;return good?n:0; }
bool Node::toBoolean(bool *ok) const { if(ok)*ok=m_kind==Kind::Boolean;return m_kind==Kind::Boolean && m_value=="true"; }
Node Node::dictionary(bool implicit) { Node n;n.m_kind=Kind::Dictionary;n.m_closing=implicit?QByteArray():QByteArray(">>");n.m_gaps={implicit?QByteArray():QByteArray("<< >>")};return n; }
Node Node::array() { Node n;n.m_kind=Kind::Array;n.m_closing="]";n.m_gaps={"[ ]"};return n; }
Node Node::string(QByteArray bytes) { Node n;n.m_kind=Kind::String;n.m_value=std::move(bytes);return n; }
Node Node::integer(qint64 value) { Node n;n.m_kind=Kind::Integer;n.m_value=QByteArray::number(value);return n; }
std::optional<Node> Node::real(double value) { if(!std::isfinite(value))return {};Node n;n.m_kind=Kind::Real;n.m_value=QByteArray::number(value,'g',17);if(!n.m_value.contains('.') && !n.m_value.contains('e'))n.m_value+=".0";return n; }
std::optional<Node> Node::name(QByteArray bytes) { if(!validName(bytes))return {};Node n;n.m_kind=Kind::Name;n.m_value=std::move(bytes);return n; }
Node Node::boolean(bool value) { Node n;n.m_kind=Kind::Boolean;n.m_value=value?"true":"false";return n; }
Node Node::null() { return {}; }
void Node::appendChild(Node value) {
    if (m_children.isEmpty()) {
        QByteArray tail=m_gaps.takeLast();
        // An empty implicit root may end in an unterminated comment. The
        // new value must begin on a fresh line without deleting that trivia.
        m_gaps.append(tail.left(tail.size()-m_closing.size())+'\n');
        m_gaps.append(m_closing);
    } else m_gaps.insert(m_gaps.size()-1," ");
    m_children.append(std::move(value));
}
bool Node::set(const QByteArray &key,Node value,QString *error) {
    if(m_kind!=Kind::Dictionary)return fail(error,QStringLiteral("ATE value is not a dictionary"));
    const auto name=Node::name(key);if(!name)return fail(error,QStringLiteral("Invalid ATE dictionary key"));
    if(auto *existing=get(key))*existing=std::move(value);else {appendChild(*name);appendChild(std::move(value));}
    if(error)error->clear();
    return true;
}
bool Node::append(Node value,QString *error) {
    if(m_kind!=Kind::Array)return fail(error,QStringLiteral("ATE value is not an array"));
    appendChild(std::move(value));if(error)error->clear();return true;
}
bool Node::replace(qsizetype index,Node replacement,QString *error) {
    Node *target=m_kind==Kind::Dictionary?value(index):at(index);
    if(!target)return fail(error,QStringLiteral("ATE child index is out of range"));
    *target=std::move(replacement);if(error)error->clear();return true;
}

class Parser {
public:
    Parser(const QByteArray &bytes,const Limits &limits):m_bytes(bytes),m_limits(limits){}
    Document parse() {
        skip();Document result;
        if(starts("<<")) {
            const qsizetype start=m_pos;result.m_root=node(0);const qsizetype end=m_pos;skip();
            if(m_pos!=m_bytes.size())error("Trailing data after ATE dictionary");
            result.m_before=m_bytes.left(start);result.m_after=m_bytes.mid(end);
        } else {m_pos=0;charge(0);result.m_root=container(0,{},Node::Kind::Dictionary,0);}
        return result;
    }
private:
    const QByteArray &m_bytes;Limits m_limits;qsizetype m_pos=0,m_nodes=0;
    [[noreturn]] void error(const char *message) const {throw QStringLiteral("%1 at byte %2").arg(QString::fromLatin1(message)).arg(m_pos);}
    bool starts(const char *text) const {return m_bytes.mid(m_pos,qsizetype(qstrlen(text)))==text;}
    void charge(int depth) {if(depth>m_limits.depth)error("ATE nesting limit exceeded");if(++m_nodes>m_limits.nodes)error("ATE node limit exceeded");}
    void skip() {
        while(m_pos<m_bytes.size()) {
            if(space(m_bytes[m_pos]))++m_pos;
            else if(m_bytes[m_pos]=='%')while(m_pos<m_bytes.size() && m_bytes[m_pos]!='\r' && m_bytes[m_pos]!='\n')++m_pos;
            else break;
        }
    }
    Node container(qsizetype start,const QByteArray &closing,Node::Kind kind,int depth) {
        Node result;result.m_kind=kind;result.m_closing=closing;qsizetype cursor=start;
        while(true) {
            skip();
            if(!closing.isEmpty() && m_bytes.mid(m_pos,closing.size())==closing) {m_pos+=closing.size();break;}
            if(m_pos==m_bytes.size()) {if(!closing.isEmpty())error("Unclosed ATE container");break;}
            const qsizetype childStart=m_pos;Node child=node(depth+1);
            result.m_gaps.append(m_bytes.mid(cursor,childStart-cursor));result.m_children.append(std::move(child));cursor=m_pos;
        }
        result.m_gaps.append(m_bytes.mid(cursor,m_pos-cursor));
        if(kind==Node::Kind::Dictionary) {
            if(result.m_children.size()%2)error("Unpaired ATE dictionary key");
            QSet<QByteArray> names;
            for(qsizetype i=0;i<result.m_children.size();i+=2) {
                const Node &key=result.m_children[i];if(key.m_kind!=Node::Kind::Name)error("Non-name ATE dictionary key");
                if(names.contains(key.m_value))error("Duplicate ATE dictionary key");
                names.insert(key.m_value);
            }
        }
        return result;
    }
    Node node(int depth) {
        charge(depth);skip();const qsizetype start=m_pos;
        if(m_pos==m_bytes.size())error("Unexpected end of ATE data");
        if(starts("<<")) {m_pos+=2;return container(start,">>",Node::Kind::Dictionary,depth);}
        const char first=m_bytes[m_pos++];
        if(first=='[')return container(start,"]",Node::Kind::Array,depth);
        Node result;
        if(first=='(') {
            result.m_kind=Node::Kind::String;int nesting=1;
            while(m_pos<m_bytes.size()) {
                char c=m_bytes[m_pos++];
                if(c=='\\') {
                    if(m_pos==m_bytes.size())break;
                    c=m_bytes[m_pos++];
                    if(c=='n')c='\n';else if(c=='r')c='\r';else if(c=='t')c='\t';else if(c=='b')c='\b';else if(c=='f')c='\f';
                    else if(c=='\r' || c=='\n') {if(c=='\r' && m_pos<m_bytes.size() && m_bytes[m_pos]=='\n')++m_pos;continue;}
                    else if(c>='0' && c<='7') {int value=c-'0';for(int i=0;i<2 && m_pos<m_bytes.size() && m_bytes[m_pos]>='0' && m_bytes[m_pos]<='7';++i)value=value*8+(m_bytes[m_pos++]-'0');c=char(value&255);}
                    result.m_value+=c;
                } else if(c=='(') {if(++nesting>m_limits.depth)error("ATE string nesting limit exceeded");result.m_value+=c;}
                else if(c==')') {if(--nesting==0) {result.m_spelling=m_bytes.mid(start,m_pos-start);return result;}result.m_value+=c;}
                else result.m_value+=c;
            }
            error("Unclosed ATE literal string");
        }
        if(first=='<') {
            result.m_kind=Node::Kind::String;int high=-1;
            while(m_pos<m_bytes.size()) {
                const char c=m_bytes[m_pos++];if(c=='>') {if(high>=0)result.m_value+=char(high<<4);result.m_spelling=m_bytes.mid(start,m_pos-start);return result;}
                if(space(c))continue;
                const int nibble=hex(c);if(nibble<0)error("Invalid ATE hexadecimal string");
                if(high<0)high=nibble;else {result.m_value+=char((high<<4)|nibble);high=-1;}
            }
            error("Unclosed ATE hexadecimal string");
        }
        if(first==')' || first=='>' || first==']' || first=='{' || first=='}')error("Unexpected ATE delimiter");
        while(m_pos<m_bytes.size() && !space(m_bytes[m_pos]) && !delimiter(m_bytes[m_pos]))++m_pos;
        const QByteArray raw=m_bytes.mid(start,m_pos-start);result.m_spelling=raw;
        if(first=='/') {if(raw.size()<2)error("Empty ATE name");result.m_kind=Node::Kind::Name;result.m_value=raw.mid(1);return result;}
        if(raw=="true" || raw=="false") {result.m_kind=Node::Kind::Boolean;result.m_value=raw;return result;}
        if(raw=="null")return result;
        bool integer=false;if(!numeric(raw,integer))error("Unsupported ATE token or numeric range");
        result.m_kind=integer?Node::Kind::Integer:Node::Kind::Real;result.m_value=raw;return result;
    }
};

struct Encoder {
    Limits limits;qsizetype nodes=0;QByteArray bytes;
    explicit Encoder(const Limits &value):limits(value){}
    void append(const QByteArray &data) {if(data.size()>limits.bytes-bytes.size())throw QStringLiteral("ATE output exceeds byte limit");bytes+=data;}
    void append(char byte) {if(bytes.size()==limits.bytes)throw QStringLiteral("ATE output exceeds byte limit");bytes+=byte;}
    void separate(char first) {
        // Replacing a delimited value in /key(value) with a number must not
        // join it to the preceding name. Original valid spellings never
        // require this extra separator, so untouched bytes stay identical.
        if(!bytes.isEmpty() && !space(bytes.back()) && !delimiter(bytes.back()) && !space(first) && !delimiter(first))append(' ');
    }
    void node(const Node &n,int depth) {
        if(depth>limits.depth)throw QStringLiteral("ATE nesting limit exceeded");
        if(++nodes>limits.nodes)throw QStringLiteral("ATE node limit exceeded");
        if(n.m_kind==Node::Kind::Dictionary || n.m_kind==Node::Kind::Array) {
            if(depth>0 && n.m_kind==Node::Kind::Dictionary && n.m_closing.isEmpty())throw QStringLiteral("Implicit ATE dictionaries are only valid at the root");
            if(n.m_gaps.size()!=n.m_children.size()+1)throw QStringLiteral("Invalid ATE container layout");
            if(!n.m_gaps.first().isEmpty())separate(n.m_gaps.first().front());
            for(qsizetype i=0;i<n.m_children.size();++i) {append(n.m_gaps[i]);node(n.m_children[i],depth+1);}
            append(n.m_gaps.last());return;
        }
        if(!n.m_spelling.isEmpty()) {separate(n.m_spelling.front());append(n.m_spelling);return;}
        if(n.m_kind==Node::Kind::Integer || n.m_kind==Node::Kind::Real || n.m_kind==Node::Kind::Boolean)separate(n.m_value.front());
        else if(n.m_kind==Node::Kind::Null)separate('n');
        switch(n.m_kind) {
        case Node::Kind::String:
            append("(");
            for(unsigned char c:n.m_value) {
                if(c=='(' || c==')' || c=='\\')append(QByteArray("\\")+char(c));
                else if(c<32 || c>=127) {QByteArray escaped(4,'\\');escaped[1]=char('0'+(c>>6));escaped[2]=char('0'+((c>>3)&7));escaped[3]=char('0'+(c&7));append(escaped);}
                else append(char(c));
            }
            append(")");break;
        case Node::Kind::Name:append("/"+n.m_value);break;
        case Node::Kind::Integer:case Node::Kind::Real:case Node::Kind::Boolean:append(n.m_value);break;
        case Node::Kind::Null:append("null");break;
        default:break;
        }
    }
};

bool parse(const QByteArray &bytes,Document *out,QString *error,const Limits &limits) {
    if(!out)return fail(error,QStringLiteral("Missing ATE output document"));
    if(!limitsValid(limits))return fail(error,QStringLiteral("Invalid ATE limits"));
    if(bytes.size()>limits.bytes)return fail(error,QStringLiteral("ATE input exceeds byte limit"));
    try {Document parsed=Parser(bytes,limits).parse();*out=std::move(parsed);if(error)error->clear();return true;}
    catch(const QString &message) {return fail(error,message);}
}
bool serialize(const Document &document,QByteArray *out,QString *error,const Limits &limits) {
    if(!out)return fail(error,QStringLiteral("Missing ATE output bytes"));
    if(!limitsValid(limits))return fail(error,QStringLiteral("Invalid ATE limits"));
    if(document.m_root.kind()!=Node::Kind::Dictionary)return fail(error,QStringLiteral("ATE root must be a dictionary"));
    try {Encoder encoder{limits};encoder.append(document.m_before);encoder.node(document.m_root,0);encoder.append(document.m_after);*out=std::move(encoder.bytes);if(error)error->clear();return true;}
    catch(const QString &message) {return fail(error,message);}
}
} // namespace AteCodec
