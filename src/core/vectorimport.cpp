#include "vectorimport.h"
#include "readbudget.h"
#include "svgio.h"
#include <QLocale>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <algorithm>
#include <cmath>

namespace {
QString esc(const QString &s) {
    QString out; out.reserve(s.size());
    for (const QChar c : s) {
        switch (c.unicode()) {
        case '&': out += QLatin1String("&amp;"); break;
        case '<': out += QLatin1String("&lt;"); break;
        case '>': out += QLatin1String("&gt;"); break;
        case '"': out += QLatin1String("&quot;"); break;
        default: out += c;
        }
    }
    return out;
}
QString alphaAttr(const char *name, qreal alpha) {
    return alpha < 0.999 ? QStringLiteral(" %1=\"%2\"").arg(QLatin1String(name), SvgBuilder::number(alpha)) : QString();
}
QString transformAttr(const QTransform &t) {
    return t.isIdentity() ? QString() : QStringLiteral(" transform=\"%1\"").arg(SvgBuilder::matrix(t));
}
}

QString SvgBuilder::objectAttributes(bool visible, bool locked) {
    return (visible ? QString() : QStringLiteral(" display=\"none\""))
        + (locked ? QStringLiteral(" omavector:locked=\"true\"") : QString());
}

QString SvgBuilder::number(qreal v) {
    if (!std::isfinite(v)) return QStringLiteral("0");
    if (std::abs(v) < 5e-4) return QStringLiteral("0");
    QString s = QString::number(v, 'f', 3);
    if (s.contains(QLatin1Char('.'))) { while (s.endsWith(QLatin1Char('0'))) s.chop(1); if (s.endsWith(QLatin1Char('.'))) s.chop(1); }
    return s;
}
QString SvgBuilder::matrix(const QTransform &t) {
    // Preserve the complete affine transform across the intermediate SVG.
    // Rounding translations to path-coordinate precision shifts imported
    // Illustrator text frames even when the glyph layout itself is exact.
    const auto coefficient=[](qreal v) { return std::isfinite(v) ? QString::number(v,'g',17) : QStringLiteral("0"); };
    return QStringLiteral("matrix(%1 %2 %3 %4 %5 %6)").arg(coefficient(t.m11()), coefficient(t.m12()), coefficient(t.m21()), coefficient(t.m22()), coefficient(t.dx()), coefficient(t.dy()));
}
QString SvgBuilder::colorName(const QColor &c) { return c.name(QColor::HexRgb); }
QString SvgBuilder::pathData(const QPainterPath &p, int precision, const QSet<int> &closedContours) {
    ImportBudget::charge(ImportBudget::Output, qint64(p.elementCount()) * 64);
    const auto coordinate=[precision](qreal value) { return precision==3 ? number(value) : QString::number(value,'g',precision); };
    QString d;
    for (int i = 0; i < p.elementCount(); ++i) {
        const QPainterPath::Element e = p.elementAt(i);
        switch (e.type) {
        case QPainterPath::MoveToElement: d += QStringLiteral("M%1 %2").arg(coordinate(e.x), coordinate(e.y)); break;
        case QPainterPath::LineToElement: d += QStringLiteral("L%1 %2").arg(coordinate(e.x), coordinate(e.y)); break;
        case QPainterPath::CurveToElement: {
            const QPainterPath::Element c1 = p.elementAt(i + 1), c2 = p.elementAt(i + 2);
            d += QStringLiteral("C%1 %2 %3 %4 %5 %6").arg(coordinate(e.x), coordinate(e.y), coordinate(c1.x), coordinate(c1.y), coordinate(c2.x), coordinate(c2.y));
            i += 2; break;
        }
        default: break;
        }
        if (closedContours.contains(i)) d += QLatin1Char('Z');
    }
    return d;
}

QString SvgBuilder::nextId(const QString &prefix) { ImportBudget::charge(ImportBudget::Objects, 1); return m_prefix + prefix + QString::number(++m_ids); }

QString SvgBuilder::addMesh(const MeshGradient &mesh) {
    const QString id = nextId(QStringLiteral("mesh"));
    m_defs += SvgIo::meshDefinition(id, mesh);
    return QStringLiteral("url(#%1)").arg(id);
}

QString SvgBuilder::addGradient(const Gradient &g) {
    const QString id = nextId(QStringLiteral("grad"));
    // Retained gradients may use a unit circle with a large placement matrix.
    // Point precision would visibly quantise their normalised focal position.
    const auto coordinate=[&](qreal v) { return g.source.isEmpty() ? number(v) : QString::number(v,'g',12); };
    QString s = g.radial
        ? QStringLiteral("<radialGradient id=\"%1\" gradientUnits=\"userSpaceOnUse\" cx=\"%2\" cy=\"%3\" r=\"%4\" fx=\"%5\" fy=\"%6\"").arg(id, coordinate(g.p1.x()), coordinate(g.p1.y()), coordinate(g.r1), coordinate(g.p0.x()), coordinate(g.p0.y()))
        : QStringLiteral("<linearGradient id=\"%1\" gradientUnits=\"userSpaceOnUse\" x1=\"%2\" y1=\"%3\" x2=\"%4\" y2=\"%5\"").arg(id, coordinate(g.p0.x()), coordinate(g.p0.y()), coordinate(g.p1.x()), coordinate(g.p1.y()));
    if (!g.source.isEmpty()) s += QStringLiteral(" omavector:pdf-source=\"%1\"").arg(g.source);
    if (g.encoded) s += QStringLiteral(" color-interpolation=\"sRGB\"");
    if (!g.matrix.isIdentity()) s += QStringLiteral(" gradientTransform=\"%1\"").arg(matrix(g.matrix));
    // SVG only pads; a PDF axial gradient that does not extend stops at its
    // ends, which the stops below reproduce with transparent ends.
    s += QStringLiteral(" spreadMethod=\"pad\">");
    QList<QPair<qreal, QColor>> stops = g.stops;
    if (stops.isEmpty()) stops << qMakePair(0.0, QColor(Qt::black)) << qMakePair(1.0, QColor(Qt::black));
    if (stops.size() == 1) stops << qMakePair(1.0, stops.first().second);
    // A source snapshot defines its preview precision. Older resources retain
    // eight-bit RGB; new authored recipes retain all sixteen bits. Raising a
    // legacy preview's precision alone would invalidate its Separation ink.
    QJsonArray snapshots;
    if (!g.source.isEmpty() && g.source.size()<=8*1024*1024)
        snapshots=QJsonDocument::fromJson(QByteArray::fromBase64(g.source.toLatin1())).object().value("samples").toArray();
    int sample=0;
    for (const auto &st : stops) {
        const QColor c = st.second;
        const auto row=sample<snapshots.size() ? snapshots[sample].toArray() : QJsonArray(); ++sample;
        const QColor snapshot(row.isEmpty() ? QString() : row[0].toString());
        const auto rgb=c.rgba64(),saved=snapshot.rgba64();
        const bool precisePreview=snapshot.isValid() && rgb.red()==saved.red() && rgb.green()==saved.green() && rgb.blue()==saved.blue();
        // Source component samples describe positions along the original
        // ramp. Rounding those positions breaks its retained interpolation.
        const qreal offset=std::isfinite(st.first) ? std::clamp<qreal>(st.first,0,1) : 0;
        const QString position=g.source.isEmpty() ? number(offset) : QString::number(offset,'g',17);
        const QString color=!precisePreview ? colorName(c) : QStringLiteral("rgb(%1%,%2%,%3%)")
            .arg(QString::number(c.redF()*100,'f',8),QString::number(c.greenF()*100,'f',8),QString::number(c.blueF()*100,'f',8));
        const bool transparent=g.source.isEmpty() ? c.alphaF()<.999 : c.alphaF()<1;
        const QString alpha=g.source.isEmpty() ? number(c.alphaF()) : QString::number(c.alphaF(),'f',8);
        s += QStringLiteral("<stop offset=\"%1\" stop-color=\"%2\"%3/>").arg(position,color,
            transparent ? QStringLiteral(" stop-opacity=\"%1\"").arg(alpha) : QString());
    }
    s += g.radial ? QStringLiteral("</radialGradient>") : QStringLiteral("</linearGradient>");
    m_defs += s;
    return QStringLiteral("url(#%1)").arg(id);
}

QString SvgBuilder::addClip(const QPainterPath &path, const QTransform &ctm, bool evenOdd) {
    const QString geometry=QStringLiteral("<path d=\"%1\"%2%3/>").arg(pathData(path,m_pathPrecision),transformAttr(ctm),evenOdd?QStringLiteral(" clip-rule=\"evenodd\""):QString());
    if (const auto it=m_clipCache.constFind(geometry);it!=m_clipCache.cend())return *it;
    const QString id = nextId(QStringLiteral("clip"));
    m_defs += QStringLiteral("<clipPath id=\"%1\">%2</clipPath>").arg(id,geometry);
    // Page-sized form clips commonly repeat once per exported object. Share
    // the exact serialized geometry, with a separate bounded lookup table.
    if(m_clipCache.size()<4096 && geometry.size()<=65536 && m_clipCacheChars+geometry.size()<=2*1024*1024) {
        m_clipCache.insert(geometry,id);m_clipCacheChars+=geometry.size();
    }
    return id;
}

QString SvgBuilder::addPattern(const QString &content, const QString &defs, const QRectF &cell, const QTransform &matrix) {
    const QString id = nextId(QStringLiteral("pat"));
    m_defs += defs;
    m_defs += QStringLiteral("<pattern id=\"%1\" patternUnits=\"userSpaceOnUse\" x=\"%2\" y=\"%3\" width=\"%4\" height=\"%5\" viewBox=\"%2 %3 %4 %5\" preserveAspectRatio=\"none\" patternTransform=\"%6\">%7</pattern>")
                  .arg(id, number(cell.x()), number(cell.y()), number(std::max<qreal>(cell.width(), 0.001)), number(std::max<qreal>(cell.height(), 0.001)), this->matrix(matrix), content);
    return QStringLiteral("url(#%1)").arg(id);
}

QString SvgBuilder::addSymbol(const QString &content, const QString &defs, const QString &name) {
    const QString id = nextId(QStringLiteral("symbol"));
    m_defs += defs;
    m_defs += QStringLiteral("<symbol id=\"%1\" overflow=\"visible\"%2>%3</symbol>")
                  .arg(id, name.isEmpty() ? QString() : QStringLiteral(" inkscape:label=\"%1\"").arg(SvgIo::escapeXml(name,true)), content);
    return id;
}
void SvgBuilder::useSymbol(const QString &id, const QTransform &ctm, qreal alpha, const QString &blend, const QString &attributes) {
    flushGroups();
    ImportBudget::charge(ImportBudget::Objects, 1);
    ImportBudget::charge(ImportBudget::Output, 160);
    m_body += QStringLiteral("<use xlink:href=\"#%1\" href=\"#%1\"%2%3%4%5/>")
                  .arg(id, transformAttr(ctm), alphaAttr("opacity", alpha), blend.isEmpty() ? QString() : QStringLiteral(" style=\"mix-blend-mode:%1\"").arg(blend), attributes);
}

QString SvgBuilder::addMask(const SvgBuilder &content, const QRectF &region, bool alpha, qreal backdrop, const QList<qreal> &transfer, const QString &source) {
    const QString id = nextId(QStringLiteral("mask"));
    m_defs += content.defs();
    mergeColors(content);
    m_defs += QStringLiteral("<mask id=\"%1\" color-interpolation=\"sRGB\" maskUnits=\"userSpaceOnUse\" x=\"%2\" y=\"%3\" width=\"%4\" height=\"%5\" mask-type=\"%6\"")
        .arg(id, number(region.x()), number(region.y()), number(region.width()), number(region.height()), alpha ? "alpha" : "luminance");
    if (!source.isEmpty()) m_defs += QStringLiteral(" omavector:pdf-mask=\"%1\"").arg(source);
    if (!alpha) m_defs += QStringLiteral(" omavector:pdf-luminosity=\"1\" omavector:mask-backdrop=\"%1\"").arg(QString::number(backdrop,'f',6));
    if (!transfer.isEmpty()) {
        QStringList values; for (qreal v : transfer) values.append(QString::number(v,'f',6));
        m_defs += QStringLiteral(" omavector:mask-transfer=\"%1\"").arg(values.join(' '));
    }
    m_defs += QLatin1Char('>') + content.fragment() + QStringLiteral("</mask>");
    return id;
}

int SvgBuilder::beginGroup(const QString &name, const QString &clip, qreal opacity, const QString &blend, bool layer, bool visible, bool locked, const QString &mask, bool isolated, const QString &attributes) {
    QString open = QStringLiteral("<g")+attributes;
    if (!name.isEmpty()) open += QStringLiteral(" inkscape:label=\"%1\"").arg(SvgIo::escapeXml(name,true));
    if (!clip.isEmpty()) open += QStringLiteral(" clip-path=\"url(#%1)\"").arg(clip);
    if (!mask.isEmpty()) open += QStringLiteral(" mask=\"url(#%1)\"").arg(mask);
    if (isolated) open += QStringLiteral(" isolation=\"isolate\"");
    if (layer) open += QStringLiteral(" inkscape:groupmode=\"layer\"");
    open += objectAttributes(visible,locked);
    open += alphaAttr("opacity", opacity);
    if (!blend.isEmpty()) open += QStringLiteral(" style=\"mix-blend-mode:%1\"").arg(blend);
    open += QLatin1Char('>');
    const int id = ++m_groupId; m_groups.push_back({open, false, id}); return id;
}
void SvgBuilder::endGroup(int id) { endGroup(id, false); }
void SvgBuilder::endGroup(int id, bool preserveEmpty) {
    if (m_groups.empty()) return;
    size_t index = m_groups.size()-1;
    if (id >= 0) {
        auto found = std::find_if(m_groups.begin(), m_groups.end(), [id](const Group &g) { return g.id == id; });
        if (found == m_groups.end()) return;
        index = size_t(found-m_groups.begin());
    }
    if (!m_groups[index].emitted && (preserveEmpty || m_groups[index].open.contains(QStringLiteral("inkscape:groupmode=\"layer\"")))) flushGroups();
    // PDF marked-content and graphics-state scopes can overlap instead of
    // nesting. Close/reopen surviving scopes to keep the SVG well nested.
    for (size_t i = m_groups.size(); i-- > index;) if (m_groups[i].emitted) {
        m_body += QStringLiteral("</g>"); m_groups[i].emitted = false;
    }
    m_groups.erase(m_groups.begin()+index);
}
void SvgBuilder::renameGroup(int id, const QString &name) {
    for (Group &g : m_groups) if (g.id == id && !g.emitted) {
        const QString label = QStringLiteral(" inkscape:label=\"%1\"").arg(SvgIo::escapeXml(name,true));
        static const QRegularExpression existing(QStringLiteral(" inkscape:label=\"[^\"]*\""));
        if (g.open.contains(existing)) g.open.replace(existing, label); else g.open.insert(2, label);
        return;
    }
}
void SvgBuilder::addProcessColor(const QString &name, const QColor &color) {
    m_processColors.insert(name, color);
}
void SvgBuilder::mergeColors(const SvgBuilder &child) {
    for (auto it = child.m_spots.cbegin(); it != child.m_spots.cend(); ++it)
        m_spots.insert(it.key(), it.value());
    for (auto it = child.m_processColors.cbegin(); it != child.m_processColors.cend(); ++it)
        m_processColors.insert(it.key(), it.value());
    // Nested interpreters also carry document-wide paragraph style tables.
    // Only their colour resources belong in the enclosing builder's merge.
}
void SvgBuilder::flushGroups() {
    ImportBudget::charge(ImportBudget::Objects, 1);
    ImportBudget::charge(ImportBudget::Output, 512);
    for (Group &g : m_groups) if (!g.emitted) { m_groupPositions.insert(g.id, m_body.size()); m_body += g.open; g.emitted = true; }
}

void SvgBuilder::groupAppearance(int id, qreal opacity, const QString &blend, const QString &pdfGroup) {
    // Postfix appearance replaces sequential state, including an earlier
    // postfix. Never multiply opacities or emit duplicate XML attributes.
    const auto replace=[&](QString open) {
        const bool path=open.startsWith(QLatin1String("<path "));
        const QString alpha=path ? QStringLiteral("fill-opacity") : QStringLiteral("opacity");
        open.remove(QRegularExpression(QStringLiteral(" %1=\"[^\"]*\"").arg(alpha)));
        static const QRegularExpression style(QStringLiteral(" style=\"([^\"]*)\""));
        const auto old=style.match(open);QStringList declarations;
        if (old.hasMatch()) {
            for (const auto &part:old.captured(1).split(';',Qt::SkipEmptyParts))
                if (part.section(':',0,0).trimmed()!=QLatin1String("mix-blend-mode")) declarations<<part;
            open.remove(old.capturedStart(),old.capturedLength());
        }
        if (!blend.isEmpty()) declarations<<QStringLiteral("mix-blend-mode:%1").arg(esc(blend));
        QString attributes=alphaAttr(path ? "fill-opacity" : "opacity",opacity);
        // A null argument leaves the group's composition contract alone;
        // an explicit empty value resets a previous Illustrator postfix.
        if (!path && !pdfGroup.isNull()) {
            open.remove(QRegularExpression(QStringLiteral(" omavector:pdf-group=\"[^\"]*\"")));
            if (!pdfGroup.isEmpty()) attributes+=QStringLiteral(" omavector:pdf-group=\"%1\"").arg(esc(pdfGroup));
        }
        if (!declarations.isEmpty()) attributes+=QStringLiteral(" style=\"%1\"").arg(declarations.join(';'));
        qsizetype at=1;while(at<open.size() && open[at].isLetterOrNumber())++at;
        open.insert(at,attributes);return open;
    };
    for (Group &group:m_groups) if (group.id==id && !group.emitted) {group.open=replace(group.open);return;}
    const auto found=m_groupPositions.constFind(id);
    if (found==m_groupPositions.cend()) return;
    const qsizetype start=found.value(),end=m_body.indexOf('>',start);
    if (end<0) return;
    const QString old=m_body.mid(start,end-start),updated=replace(old);
    m_body.replace(start,old.size(),updated);
    for (auto it=m_groupPositions.begin();it!=m_groupPositions.end();++it)
        if (it.value()>start) it.value()+=updated.size()-old.size();
}
void SvgBuilder::groupClip(int id, const QString &clip) {
    groupAttributes(id, QStringLiteral(" clip-path=\"url(#%1)\"").arg(esc(clip)));
}
void SvgBuilder::groupMask(int id, const QString &mask) {
    groupAttributes(id, QStringLiteral(" mask=\"url(#%1)\"").arg(esc(mask)));
}
int SvgBuilder::markArtwork() {
    flushGroups();
    // Only the most recent standalone artwork can receive a postfix name.
    // Reuse its bookmark instead of retaining one entry per imported path.
    m_groupPositions.insert(0,m_body.size());
    return 0;
}
int SvgBuilder::markPosition() {
    flushGroups();
    const int id=++m_groupId;
    m_groupPositions.insert(id,m_body.size());
    return id;
}
int SvgBuilder::markTextArtwork() {
    const auto found=m_groupPositions.constFind(0);
    if(found==m_groupPositions.cend() || m_body.mid(found.value(),6)!=QLatin1String("<text "))return -1;
    const int id=++m_groupId;
    m_groupPositions.insert(id,found.value());
    return id;
}
bool SvgBuilder::legacyTextUppercase(int group, int expectedRuns) {
    const auto found=m_groupPositions.constFind(group);
    if(found==m_groupPositions.cend() || expectedRuns<3 || expectedRuns>128)return false;
    qsizetype at=found.value();
    if(m_body.mid(at,2)!=QLatin1String("<g"))return false;
    const auto openEnd=m_body.indexOf('>',at);if(openEnd<0)return false;
    if(m_body.mid(at,openEnd-at).contains(QLatin1String("text-transform")))return false;
    at=openEnd+1;
    for(int i=0;i<expectedRuns;++i) {
        if(m_body.mid(at,6)!=QLatin1String("<text "))return false;
        const auto end=m_body.indexOf(QLatin1String("</text>"),at);if(end<0)return false;
        const auto textStart=m_body.indexOf('>',at);
        if(textStart<0 || textStart>end || m_body.mid(textStart+1,end-textStart-1).contains('<'))return false;
        at=end+7;
    }
    if(m_body.mid(at)!=QLatin1String("</g>"))return false;
    ImportBudget::charge(ImportBudget::Output,64);
    groupAttributes(group,QStringLiteral(" text-transform=\"uppercase\""));return true;
}
void SvgBuilder::textAppearance(int id, qreal opacity, const QString &blend, const QString &pdfGroup) {
    int group=m_textAppearanceGroups.value(id,-1);
    if(group<0) {
        // Neutral appearance needs no extra editable container. A later
        // nonneutral postfix can still create one at this stable bookmark.
        if(opacity==1 && blend.isEmpty() && pdfGroup.isEmpty())return;
        const auto found=m_groupPositions.constFind(id);
        if(found==m_groupPositions.cend())return;
        const qsizetype start=found.value(),end=m_body.indexOf(QLatin1String("</text>"),start);
        if(m_body.mid(start,6)!=QLatin1String("<text ") || end<0)return;
        m_body.insert(end+7,QLatin1String("</g>"));
        for(auto it=m_groupPositions.begin();it!=m_groupPositions.end();++it)
            if(it.value()>=end+7)it.value()+=4;
        m_body.insert(start,QLatin1String("<g>"));
        for(auto it=m_groupPositions.begin();it!=m_groupPositions.end();++it)
            if(it.value()>=start)it.value()+=3;
        group=++m_groupId;m_groupPositions.insert(group,start);m_textAppearanceGroups.insert(id,group);
    }
    groupAppearance(group,opacity,blend,pdfGroup);
}
bool SvgBuilder::linkClipArtwork(int group, int start, int end, bool evenOdd, bool paintBelow, bool splitPaint) {
    if(m_groups.empty() || m_groups.back().id!=group || !m_groupPositions.contains(group)
        || !m_groupPositions.contains(start) || !m_groupPositions.contains(end))return false;
    const qsizetype contentStart=m_body.indexOf('>',m_groupPositions.value(group))+1;
    const qsizetype maskStart=m_groupPositions.value(start),maskEnd=m_groupPositions.value(end);
    if(contentStart<=0 || maskStart<contentStart || maskEnd<=maskStart || maskEnd>m_body.size())return false;
    QString mask=m_body.mid(maskStart,maskEnd-maskStart);
    if(!mask.startsWith(QLatin1String("<path ")) || !mask.endsWith(QLatin1String("/>")))return false;
    const QString pathId=nextId(QStringLiteral("clipArtwork")),clipId=nextId(QStringLiteral("clip"));
    mask.insert(5,QStringLiteral(" id=\"%1\"").arg(pathId));
    m_defs+=QStringLiteral("<clipPath id=\"%1\"><use href=\"#%2\" xlink:href=\"#%2\" clip-rule=\"%3\"/></clipPath>")
        .arg(clipId,pathId,evenOdd ? QStringLiteral("evenodd") : QStringLiteral("nonzero"));
    const QString contents=m_body.mid(contentStart,maskStart-contentStart)+m_body.mid(maskEnd);
    m_body.truncate(contentStart);
    if(splitPaint)m_body.insert(contentStart-1,QStringLiteral(" omavector:ai-clip-order=\"fill-content-stroke\""));
    const QString clipped=QStringLiteral("<g clip-path=\"url(#%1)\">%2</g>").arg(clipId,contents);
    m_body+=paintBelow ? mask+clipped : clipped+mask;
    // Only enclosing scopes can still receive postfix records after Q.
    // Their bookmarks precede this rewrite; discard the consumed children.
    for(auto it=m_groupPositions.begin();it!=m_groupPositions.end();)
        if(it.value()>=contentStart)it=m_groupPositions.erase(it);else ++it;
    return true;
}
bool SvgBuilder::pathTabletData(int id, int channel, const QByteArray &hex) {
    const auto found=m_groupPositions.constFind(id);
    if(found==m_groupPositions.cend() || channel<0 || channel>=5)return false;
    const qsizetype start=found.value();
    if(m_body.mid(start,6)!=QLatin1String("<path "))return false;
    const qsizetype end=m_body.indexOf('>',start);
    const QString key=QStringLiteral(" omavector:ai-tablet-%1=").arg(channel);
    if(end<0 || m_body.mid(start,end-start).contains(key))return false;
    // The interpreter supplies validated hexadecimal bytes, not XML text.
    const QString attribute=key+'"'+QString::fromLatin1(hex.toLower())+'"';
    m_body.insert(start+5,attribute);
    for(auto it=m_groupPositions.begin();it!=m_groupPositions.end();++it)
        if(it.value()>=start+5)it.value()+=attribute.size();
    return true;
}
bool SvgBuilder::nameArtwork(int id, const QString &name) {
    const QString attribute=QStringLiteral(" inkscape:label=\"%1\"").arg(SvgIo::escapeXml(name,true));
    static const QRegularExpression label(QStringLiteral(" inkscape:label=\"[^\"]*\""));
    for(Group &group:m_groups)if(group.id==id && !group.emitted) {
        if(group.open.contains(label))group.open.replace(label,attribute);else group.open.insert(2,attribute);
        return true;
    }
    const auto found=m_groupPositions.constFind(id);
    if(found==m_groupPositions.cend())return false;
    const qsizetype start=found.value();
    if(start>=m_body.size() || m_body[start]!='<')return false;
    qsizetype at=start+1;
    while(at<m_body.size() && m_body[at].isLetterOrNumber())++at;
    if(at==start+1 || at>=m_body.size())return false;
    const qsizetype end=m_body.indexOf('>',at);
    if(end<0)return false;
    const auto old=label.match(m_body,at);
    const bool replace=old.hasMatch() && old.capturedStart()<end;
    const qsizetype position=replace ? old.capturedStart() : at;
    const qsizetype length=replace ? old.capturedLength() : 0;
    m_body.replace(position,length,attribute);
    for(auto it=m_groupPositions.begin();it!=m_groupPositions.end();++it)
        if(it.value()>=position)it.value()+=attribute.size()-length;
    return true;
}
void SvgBuilder::groupAttributes(int id, const QString &attributes) {
    if (attributes.isEmpty()) return;
    for (Group &group : m_groups) if (group.id==id && !group.emitted) { group.open.insert(2,attributes); return; }
    const auto found = m_groupPositions.constFind(id);
    if (found == m_groupPositions.cend()) return;
    qsizetype at = found.value() + 1;
    // A symbol's postfix appearance belongs on its <use>, not a synthetic
    // group. Bookmarks can therefore point at more than a one-letter tag.
    while(at<m_body.size() && m_body[at].isLetterOrNumber())++at;
    m_body.insert(at, attributes);
    for (auto it = m_groupPositions.begin(); it != m_groupPositions.end(); ++it) if (it.value() >= at) it.value() += attributes.size();
}

void SvgBuilder::fillPath(const QPainterPath &path, const QTransform &ctm, const QString &paint, bool evenOdd, qreal alpha, const QString &blend, const QString &print, const QSet<int> &closedContours, bool mergeStroke) {
    if (path.isEmpty()) return;
    flushGroups();
    m_lastFillStart=m_body.size();
    m_body += QStringLiteral("<path d=\"%1\"%2 fill=\"%3\"%4%5%6 stroke=\"none\"/>")
                  .arg(pathData(path,m_pathPrecision,closedContours), transformAttr(ctm), paint, evenOdd ? QStringLiteral(" fill-rule=\"evenodd\"") : QString(), alphaAttr("fill-opacity", alpha) + print,
                       blend.isEmpty() ? QString() : QStringLiteral(" style=\"mix-blend-mode:%1\"").arg(blend));
    m_lastFillEnd = -1;
    if (mergeStroke && alpha==1 && blend.isEmpty()) {
        m_lastFillPath=path; m_lastFillTransform=ctm; m_lastFillEnd=m_body.size();
        m_lastFillGroup=m_groups.empty()?0:m_groups.back().id;
    }
}

void SvgBuilder::strokePath(const QPainterPath &path, const QTransform &ctm, const QString &paint, const Stroke &st, qreal alpha, const QString &blend, const QString &print, const QSet<int> &closedContours, bool mergeFill) {
    if (path.isEmpty()) return;
    // PDF producers often write an opaque fill and its stroke separately.
    // Merge only consecutive identical geometry in the exact same group;
    // the interpreter additionally excludes masks, patterns and overprint.
    const bool merge=mergeFill && alpha==1 && blend.isEmpty()
        && m_lastFillEnd==m_body.size() && m_lastFillGroup==(m_groups.empty()?0:m_groups.back().id)
        && m_lastFillTransform==ctm && m_lastFillPath==path;
    m_lastFillEnd=-1;
    if (!merge) flushGroups();
    static const char *caps[] = {"butt", "round", "square"};
    static const char *joins[] = {"miter", "round", "bevel"};
    QString s = QStringLiteral(" stroke=\"%1\" stroke-width=\"%2\"").arg(paint, number(std::max<qreal>(st.width, 0)));
    if (st.cap) s += QStringLiteral(" stroke-linecap=\"%1\"").arg(QLatin1String(caps[std::clamp(st.cap, 0, 2)]));
    if (st.join) s += QStringLiteral(" stroke-linejoin=\"%1\"").arg(QLatin1String(joins[std::clamp(st.join, 0, 2)]));
    if (std::abs(st.miter - 4) > 1e-6 && st.join == 0) s += QStringLiteral(" stroke-miterlimit=\"%1\"").arg(number(st.miter));
    bool dashed = false;
    for (qreal d : st.dash) if (d > 0) dashed = true;
    if (dashed) {
        QStringList parts; for (qreal d : st.dash) parts << number(std::max<qreal>(d, 0));
        s += QStringLiteral(" stroke-dasharray=\"%1\"").arg(parts.join(QLatin1Char(' ')));
        if (st.dashOffset) s += QStringLiteral(" stroke-dashoffset=\"%1\"").arg(number(st.dashOffset));
    }
    s += alphaAttr("stroke-opacity", alpha) + print;
    if (!blend.isEmpty()) s += QStringLiteral(" style=\"mix-blend-mode:%1\"").arg(blend);
    s += QStringLiteral("/>");
    if (merge) {
        m_body.chop(qsizetype(sizeof(" stroke=\"none\"/>")-1));
        // Closing a contour changes its stroke join but not its fill area.
        // Use the stroke's explicit close operators for the combined path.
        const qsizetype start=m_lastFillStart+qsizetype(sizeof("<path d=\"")-1);
        const qsizetype end=m_body.indexOf('"',start);
        m_body.replace(start,end-start,pathData(path,m_pathPrecision,closedContours));
    }
    else m_body+=QStringLiteral("<path d=\"%1\"%2 fill=\"none\"").arg(pathData(path,m_pathPrecision,closedContours),transformAttr(ctm));
    m_body += s;
}

void SvgBuilder::fillStrokePath(const QPainterPath &path, const QTransform &ctm, const QString &fill, bool evenOdd, const QString &strokePaint, const Stroke &st, qreal alpha, const QString &blend, const QString &attributes, const QSet<int> &closedContours) {
    if(path.isEmpty())return;
    flushGroups();
    QString s=QStringLiteral("<path d=\"%1\"%2 fill=\"%3\" stroke=\"%4\" stroke-width=\"%5\"")
        .arg(pathData(path,m_pathPrecision,closedContours),transformAttr(ctm),fill,strokePaint,number(std::max<qreal>(st.width,0)));
    if(evenOdd)s+=QStringLiteral(" fill-rule=\"evenodd\"");
    static const char *caps[]={"butt","round","square"},*joins[]={"miter","round","bevel"};
    if(st.cap)s+=QStringLiteral(" stroke-linecap=\"%1\"").arg(QLatin1String(caps[std::clamp(st.cap,0,2)]));
    if(st.join)s+=QStringLiteral(" stroke-linejoin=\"%1\"").arg(QLatin1String(joins[std::clamp(st.join,0,2)]));
    if(st.join==0 && std::abs(st.miter-4)>1e-6)s+=QStringLiteral(" stroke-miterlimit=\"%1\"").arg(number(st.miter));
    if(std::any_of(st.dash.cbegin(),st.dash.cend(),[](qreal v){return v>0;})) {
        QStringList parts;for(qreal v:st.dash)parts<<number(std::max<qreal>(v,0));
        s+=QStringLiteral(" stroke-dasharray=\"%1\"").arg(parts.join(' '));
        if(st.dashOffset)s+=QStringLiteral(" stroke-dashoffset=\"%1\"").arg(number(st.dashOffset));
    }
    // Illustrator's object opacity covers the combined fill and stroke once.
    s+=alphaAttr("opacity",alpha)+attributes;
    if(!blend.isEmpty())s+=QStringLiteral(" style=\"mix-blend-mode:%1\"").arg(esc(blend));
    m_body+=s+QStringLiteral("/>");
}

void SvgBuilder::image(const QByteArray &data, const QString &mime, const QTransform &unitToSpace, qreal alpha, bool interpolate, const QString &source, const QString &print, const QString &blend) {
    if (data.isEmpty()) return;
    ImportBudget::charge(ImportBudget::Output, qint64(data.size()) * 3 + qint64(source.size()) * 2 + print.size() * 2);
    flushGroups();
    // Image space runs top-down over the unit square; flip it into the y-up unit square first.
    const QTransform t = QTransform(1, 0, 0, -1, 0, 1) * unitToSpace;
    // Fractional placement controls raster interpolation at every edge. Keep
    // translations as precise as the image axes across repeated round trips.
    const auto precise=[](qreal value){return QString::number(value,'g',12);};
    const QString placement=QStringLiteral("matrix(%1 %2 %3 %4 %5 %6)").arg(precise(t.m11()),precise(t.m12()),precise(t.m21()),precise(t.m22()),precise(t.dx()),precise(t.dy()));
    m_body += QStringLiteral("<image x=\"0\" y=\"0\" width=\"1\" height=\"1\" preserveAspectRatio=\"none\" transform=\"%1\"%2 xlink:href=\"data:%3;base64,%4\"/>")
                  .arg(placement, alphaAttr("opacity", alpha) + print + (source.isEmpty()?QString():QStringLiteral(" omavector:pdf-image-source=\"%1\"").arg(source)) + (interpolate ? QString() : QStringLiteral(" image-rendering=\"pixelated\""))
                           + (blend.isEmpty() ? QString() : QStringLiteral(" style=\"mix-blend-mode:%1\"").arg(esc(blend))), mime, QString::fromLatin1(data.toBase64()));
}

void SvgBuilder::text(const QString &s, const QTransform &m, qreal size, const Font &font, const QString &paint, qreal alpha, qreal letterSpacing, const QString &print) {
    if (s.isEmpty() || size <= 0) return;
    ImportBudget::charge(ImportBudget::Output, qint64(s.size()) * 12 + print.size() * 2);
    flushGroups();
    // Text space is y-up like the page; SVG draws glyphs y-down, so the run
    // is flipped in place and the page flip in finish() turns it upright.
    const QTransform t = QTransform(1, 0, 0, -1, 0, 0) * m;
    QString e = QStringLiteral("<text transform=\"%1\" font-size=\"%2\" font-family=\"%3\"").arg(matrix(t), QString::number(size,'g',12), esc(font.family));
    if (font.weight != 400) e += QStringLiteral(" font-weight=\"%1\"").arg(font.weight);
    if (font.italic) e += QStringLiteral(" font-style=\"italic\"");
    if (std::abs(letterSpacing) > 1e-6) e += QStringLiteral(" letter-spacing=\"%1\"").arg(QString::number(letterSpacing,'g',12));
    const QString body=esc(s).replace('\n',QStringLiteral("<tspan omavector:br=\"1\"/>")).replace(QChar(0x2028),QStringLiteral("<tspan omavector:br=\"2\"/>"));
    e += QStringLiteral(" fill=\"%1\"%2 xml:space=\"preserve\">%3</text>").arg(paint, alphaAttr("fill-opacity", alpha) + print, body);
    m_body += e;
}

void SvgBuilder::areaText(const QString &s, const QRectF &pageBox, qreal size, const Font &font, const QString &paint, const QString &align, qreal alpha, const QString &print) {
    if (s.trimmed().isEmpty() || size <= 0 || pageBox.isEmpty()) return;
    ImportBudget::charge(ImportBudget::Output, qint64(s.size()) * 12);
    flushGroups();
    // The frame's top-left in page space; the frame itself is local, y down.
    const QTransform t = QTransform(1, 0, 0, -1, pageBox.left(), pageBox.top() + pageBox.height());
    QString e = QStringLiteral("<text transform=\"%1\" font-size=\"%2\" font-family=\"%3\" omavector:kind=\"area\" omavector:area=\"0 0 %4 %5\"").arg(matrix(t), QString::number(size,'g',12), esc(font.family), number(pageBox.width()), number(pageBox.height()));
    if (font.weight != 400) e += QStringLiteral(" font-weight=\"%1\"").arg(font.weight);
    if (font.italic) e += QStringLiteral(" font-style=\"italic\"");
    if (!align.isEmpty() && align != QLatin1String("left")) e += QStringLiteral(" omavector:align=\"%1\"").arg(align);
    // Paragraphs after the first start as hard breaks, which the reader keeps.
    QString body; const QStringList paragraphs = s.split(QLatin1Char('\n'));
    for (int i = 0; i < paragraphs.size(); ++i) body += i == 0 ? esc(paragraphs[i]) : QStringLiteral("<tspan omavector:br=\"1\">%1</tspan>").arg(esc(paragraphs[i]));
    e += QStringLiteral(" fill=\"%1\"%2%3 xml:space=\"preserve\">%4</text>").arg(paint, alphaAttr("fill-opacity", alpha), print, body);
    m_body += e;
}

void SvgBuilder::text(const QString &s, const QTransform &m, const QList<TextPiece> &pieces, qreal alpha, const QString &print) {
    auto extras=[](const TextPiece &p) {
        QString result;
        if (p.baselineShift!=0) result+=QStringLiteral(" baseline-shift=\"%1\"").arg(QString::number(p.baselineShift,'g',12));
        if (!p.decoration.isEmpty()) result+=QStringLiteral(" text-decoration=\"%1\"").arg(esc(p.decoration));
        if(!p.features.isEmpty()) {
            ImportBudget::charge(ImportBudget::Output,qint64(p.features.size())*64);
            QStringList values;
            for(auto it=p.features.cbegin();it!=p.features.cend();++it)
                values<<QStringLiteral("'%1' %2").arg(it.key()).arg(it.value());
            result+=QStringLiteral(" font-feature-settings=\"%1\"").arg(esc(values.join(QLatin1String(", "))));
        }
        return result;
    };
    if(pieces.isEmpty()) return;
    // Keep feature settings on a tspan even for a singleton: sparse editable
    // runs and terminal properties inherit from a feature-free text root.
    if(pieces.size()==1 && pieces[0].features.isEmpty()) {
        text(s,m,pieces[0].size,pieces[0].font,pieces[0].paint,alpha,pieces[0].letterSpacing,print+extras(pieces[0])); return;
    }
    const TextPiece &base = pieces[0];
    if (s.isEmpty() || base.size <= 0) return;
    ImportBudget::charge(ImportBudget::Output, qint64(s.size()) * 12 + qint64(pieces.size()) * 96 + print.size() * 2);
    flushGroups();
    const QTransform t = QTransform(1, 0, 0, -1, 0, 0) * m;
    QString e = QStringLiteral("<text transform=\"%1\" font-size=\"%2\" font-family=\"%3\"").arg(matrix(t), QString::number(base.size,'g',12), esc(base.font.family));
    if (base.font.weight != 400) e += QStringLiteral(" font-weight=\"%1\"").arg(base.font.weight);
    if (base.font.italic) e += QStringLiteral(" font-style=\"italic\"");
    if (std::abs(base.letterSpacing) > 1e-6) e += QStringLiteral(" letter-spacing=\"%1\"").arg(QString::number(base.letterSpacing,'g',12));
    e += QStringLiteral(" fill=\"%1\"%2 xml:space=\"preserve\">").arg(base.paint, alphaAttr("fill-opacity", alpha) + print);
    for (qsizetype i = 0; i < pieces.size(); ++i) {
        const TextPiece &p = pieces[i];
        const int from = std::clamp<int>(p.start, 0, int(s.size())), to = i + 1 < pieces.size() ? std::clamp<int>(pieces[i + 1].start, from, int(s.size())) : int(s.size());
        if (to <= from) continue;
        // Only what differs from the text's own style goes on the tspan.
        QString a=extras(p);
        if (std::abs(p.size - base.size) > 1e-6) a += QStringLiteral(" font-size=\"%1\"").arg(QString::number(p.size,'g',12));
        if (p.font.family != base.font.family) a += QStringLiteral(" font-family=\"%1\"").arg(esc(p.font.family));
        if (p.font.weight != base.font.weight) a += QStringLiteral(" font-weight=\"%1\"").arg(p.font.weight);
        if (p.font.italic != base.font.italic) a += p.font.italic ? QStringLiteral(" font-style=\"italic\"") : QStringLiteral(" font-style=\"normal\"");
        if (std::abs(p.letterSpacing - base.letterSpacing) > 1e-6) a += QStringLiteral(" letter-spacing=\"%1\"").arg(QString::number(p.letterSpacing,'g',12));
        if (p.paint != base.paint) a += QStringLiteral(" fill=\"%1\"").arg(p.paint);
        if (!p.pdfSource.isEmpty()) a += QStringLiteral(" omavector:fill-source=\"%1\"").arg(esc(p.pdfSource));
        const QString part = esc(s.mid(from, to - from)).replace('\n',QStringLiteral("<tspan omavector:br=\"1\"/>")).replace(QChar(0x2028),QStringLiteral("<tspan omavector:br=\"2\"/>"));
        e += a.isEmpty() ? part : QStringLiteral("<tspan%1>%2</tspan>").arg(a, part);
    }
    m_body += e + QStringLiteral("</text>");
}

void SvgBuilder::areaText(const QString &s, const QRectF &box, const QList<TextPiece> &pieces, const QString &align, qreal alpha, const QString &attributes) {
    if(pieces.isEmpty() || box.isEmpty()) return;
    if(pieces.size()==1 && pieces.first().features.isEmpty()) {
        const auto &p=pieces.first();
        // The compact singleton route must retain tracking too: dropping
        // negative spacing can wrap a complete line into frame overflow.
        QString extra=attributes;
        if(p.letterSpacing!=0) extra+=QStringLiteral(" letter-spacing=\"%1\"").arg(QString::number(p.letterSpacing,'g',12));
        areaText(s,box,p.size,p.font,p.paint,align,alpha,extra); return;
    }
    QString extra=QStringLiteral(" omavector:kind=\"area\" omavector:area=\"0 0 %1 %2\"").arg(number(box.width()),number(box.height()));
    if(!align.isEmpty()) extra+=QStringLiteral(" omavector:align=\"%1\"").arg(esc(align));
    text(s,QTransform(1,0,0,1,box.left(),box.bottom()),pieces,alpha,attributes+extra);
}

QString SvgBuilder::fragment() const { return m_body; }

void SvgBuilder::pathText(const QString &s, const QPainterPath &path, const QList<TextPiece> &pieces, qreal offset, const QString &attributes) {
    const QString id=nextId(QStringLiteral("textpath"));
    const QPainterPath flipped=QTransform::fromScale(1,-1).map(path);
    // Keep the baseline in the text's page/layer scope. Definitions are in
    // document coordinates; putting page-local geometry there loses the page
    // transform when the imported artboard is assembled or moved.
    flushGroups();
    // Baseline handles control every glyph's placement and orientation; the
    // compact three-decimal artwork spelling visibly changes curved stories.
    m_body+=QStringLiteral("<path id=\"%1\" transform=\"scale(1 -1)\" d=\"%2\" fill=\"none\" stroke=\"none\"/>").arg(id,pathData(flipped,15));
    // A postfix Illustrator name belongs to the editable text, while this
    // hidden baseline remains an implementation detail of the same artwork.
    markArtwork();
    text(s,QTransform(),pieces,1,attributes);
    const qsizetype start=m_body.lastIndexOf(QStringLiteral("<text "));
    if (start<0) return;
    const qsizetype open=m_body.indexOf('>',start)+1;
    m_body.insert(open,QStringLiteral("<textPath xlink:href=\"#%1\" startOffset=\"%2\">").arg(id,number(offset)));
    m_body.insert(m_body.lastIndexOf(QStringLiteral("</text>")),QStringLiteral("</textPath>"));
}

QString SvgBuilder::finish(const QRectF &box, const QString &title, const QString &attributes, qreal outputScale) const {
    const qreal w = outputScale==1 ? std::max<qreal>(box.width(),1) : box.width()*outputScale;
    const qreal h = outputScale==1 ? std::max<qreal>(box.height(),1) : box.height()*outputScale;
    // A PDF UserUnit may be fractional or very small. Preserve the same
    // factor in the page dimensions and transform without point rounding.
    const auto pageNumber=[outputScale](qreal value) {
        return outputScale==1 ? number(value) : QString::number(value,'g',17);
    };
    QString svg = QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" xmlns:inkscape=\"http://www.inkscape.org/namespaces/inkscape\" xmlns:sodipodi=\"http://sodipodi.sourceforge.net/DTD/sodipodi-0.dtd\" xmlns:omavector=\"https://omavector.app/ns\" width=\"%1\" height=\"%2\" viewBox=\"0 0 %1 %2\">")
                      .arg(pageNumber(w), pageNumber(h));
    if (!title.isEmpty()) svg += QStringLiteral("<title>%1</title>").arg(esc(title));
    if (!m_spots.isEmpty() || !m_processColors.isEmpty() || !m_documentMetadata.isEmpty()) {
        svg += QStringLiteral("<metadata><omavector:document version=\"1\">");
        svg += m_documentMetadata;
        for (auto it = m_processColors.cbegin(); it != m_processColors.cend(); ++it)
            svg += QStringLiteral("<omavector:global-color name=\"%1\" color=\"%2\"/>").arg(SvgIo::escapeXml(it.key(), true), colorName(it.value()));
        for (auto it = m_spots.cbegin(); it != m_spots.cend(); ++it)
            svg += QStringLiteral("<omavector:global-color name=\"%1\" color=\"%2\" spot=\"1\"/>").arg(esc(it.key()), colorName(it.value()));
        svg += QStringLiteral("</omavector:document></metadata>");
    }
    if (!m_defs.isEmpty()) svg += QStringLiteral("<defs>%1</defs>").arg(m_defs);
    // Page space (y up, origin at the box corner) → SVG space (y down).
    svg += QStringLiteral("<g transform=\"matrix(%4 0 0 -%4 %1 %2)\"%3>").arg(pageNumber(-box.x()*outputScale), pageNumber((box.y() + box.height())*outputScale),attributes,pageNumber(outputScale));
    svg += m_body;
    for (size_t i = 0; i < m_groups.size(); ++i) if (m_groups[i].emitted) svg += QStringLiteral("</g>");
    svg += QStringLiteral("</g></svg>");
    return svg;
}
