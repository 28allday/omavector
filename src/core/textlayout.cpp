#include "textlayout.h"
#include "pdffont.h"
#include "hyphenation.h"
#include <QRegularExpression>
#include <QFontMetricsF>
#include <QGlyphRun>
#include <QRawFont>
#include <QPainterPathStroker>
#include <QTextLayout>
#include <QTextBoundaryFinder>
#include <QTextOption>
#include <QtMath>
#include <QLineF>
#include <algorithm>
#include <cmath>
#include <QCache>
#include <QSet>
#include <QHash>
#include <QDataStream>
#include <QGuiApplication>
#include <atomic>
#include <mutex>

Paint TextLayout::runPaint(const Paint &base, const QColor &color, const QString &source) {
    Paint result=base;
    if(color.isValid()) {
        result=Paint::solid(color); result.opacity=base.opacity; result.overprint=base.overprint;
    }
    if(!source.isEmpty()) result.pdfSource=source;
    return result;
}

bool TextLayout::hasNamedFontInstance(const QFont &font) {
    const QByteArray table = QRawFont::fromFont(font).fontTable("fvar");
    if (table.isEmpty()) return true;
    const auto u16 = [&](qsizetype at) { return at >= 0 && at+2 <= table.size() ? int(uchar(table[at])<<8 | uchar(table[at+1])) : 0; };
    const auto fixed = [&](qsizetype at) { return at >= 0 && at+4 <= table.size()
        ? double(qint32(quint32(u16(at))<<16 | quint32(u16(at+2))))/65536 : 0.; };
    const int first=u16(4), axes=u16(8), axisSize=u16(10), count=u16(12), instanceSize=u16(14);
    if (table.size()<16 || axes<1 || axes>64 || axisSize<20 || count>4096 || instanceSize<4+axes*4
        || first+qint64(axes)*axisSize+qint64(count)*instanceSize>table.size()) return false;
    QList<qreal> values;
    for (int i=0;i<axes;++i) {
        const qsizetype a=first+i*axisSize;
        const auto tag=QFont::Tag::fromString(table.mid(a,4));
        if (!tag) return false;
        values << (font.isVariableAxisSet(*tag) ? font.variableAxisValue(*tag) : fixed(a+8));
    }
    for (int j=0;j<count;++j) {
        const qsizetype base=first+axes*axisSize+j*instanceSize;
        bool matches=true;
        for (int i=0;i<axes;++i) matches &= std::abs(values[i]-fixed(base+4+i*4))<1e-4;
        if (matches) return true;
    }
    return false;
}

namespace {

QString transformCase(const QString &s, const QString &mode) {
    if (mode == QLatin1String("uppercase")) return s.toUpper();
    if (mode == QLatin1String("lowercase")) return s.toLower();
    if (mode == QLatin1String("capitalize")) {
        QString o = s;
        bool start = true;
        for (QChar &c : o) { if (start && c.isLetter()) { c = c.toUpper(); start = false; } else if (c.isSpace()) start = true; }
        return o;
    }
    return s;
}

// Underline / strike-through for one line: a rect the font's own thickness.
// The layout being built: the decorations path and glyph runs collect on
// the side of the outline while a text is laid out.
struct RunCollector { QPainterPath *decorations = nullptr; QList<TextGlyphRunPiece> *runs = nullptr; bool *embeddable = nullptr; QList<TextPiece> *decorationPieces = nullptr; };
thread_local RunCollector g_collect;
void collectDecoration(const QPainterPath &path, const QColor &color = {}, const QString &source = {}) {
    if (path.isEmpty()) return;
    if (g_collect.decorations) g_collect.decorations->addPath(path);
    if (g_collect.decorationPieces) *g_collect.decorationPieces << TextPiece{path,color,source};
}
qreal emBoxTop(QRawFont font, qreal size) {
    // Roman cap height is centred in the em box. Read design metrics to
    // avoid screen-size rounding in fractional first baselines and leading.
    const qreal units=font.unitsPerEm();
    if(units>0)font.setPixelSize(units);
    const qreal cap=units>0 ? font.capHeight()*size/units : font.capHeight();
    return (size+cap)/2;
}
qreal firstBaselineFor(const QRawFont &font, int mode, qreal leading) {
    switch (mode) {
    case 0: return 0;
    case 1: {
        // Illustrator uses the design ascender, without screen rounding.
        const auto glyphs=font.glyphIndexesForString(QStringLiteral("d"));
        if(glyphs.isEmpty() || !glyphs.first()) {
            const qreal recovered=PdfFontProgram::recoveredAscender(font);
            return recovered>0 ? recovered*font.pixelSize() : font.ascent();
        }
        return -font.pathForGlyph(glyphs.first()).boundingRect().top();
    }
    case 2: return font.capHeight();
    case 3: return leading;
    case 4: return font.xHeight();
    case 5: return emBoxTop(font,font.pixelSize());
    default: return font.ascent();
    }
}

// A continuous decoration follows the baseline's normals. Glyphs themselves
// stay rigid on their individual tangent frames; bending their underline
// rectangles would leave gaps between characters on a curved path.
QPainterPath pathDecoration(const QPainterPath &baseline, qreal length, qreal from, qreal to, qreal shift, qreal thickness) {
    from=std::clamp(from,0.,length); to=std::clamp(to,0.,length);
    if (to<=from || thickness<=0) return {};
    QPainterPath center;
    const int steps=int(std::clamp(std::ceil((to-from)/2),1.,4096.));
    for (int i=0;i<=steps;++i) {
        const qreal t=baseline.percentAtLength(from+(to-from)*i/steps);
        const qreal angle=qDegreesToRadians(baseline.angleAtPercent(t));
        const QPointF point=baseline.pointAtPercent(t)+QPointF(std::sin(angle),std::cos(angle))*shift;
        if (i==0) center.moveTo(point); else center.lineTo(point);
    }
    QPainterPathStroker stroke; stroke.setWidth(thickness); stroke.setCapStyle(Qt::FlatCap); stroke.setJoinStyle(Qt::RoundJoin);
    QPainterPath result=stroke.createStroke(center);
    constexpr qreal grid=65536;
    for (int i=0;i<result.elementCount();++i) {
        const auto p=result.elementAt(i);
        result.setElementPositionAt(i,std::round(p.x*grid)/grid,std::round(p.y*grid)/grid);
    }
    return result;
}
void giveUpRuns() { if (g_collect.embeddable) *g_collect.embeddable = false; }
// A glyph of a line, known by its font, id and place.
QString glyphKey(const QGlyphRun &gr, qsizetype i) {
    const QRawFont raw = gr.rawFont(); const QPointF at = gr.positions().value(i);
    return QStringLiteral("%1|%2|%3|%4|%5|%6").arg(raw.familyName(), raw.styleName()).arg(raw.pixelSize()).arg(gr.glyphIndexes().value(i)).arg(qRound64(at.x() * 64)).arg(qRound64(at.y() * 64));
}
// The first character each glyph of a line draws. Qt's runs name it
// (stringIndexes), but on a line with right-to-left items they can name
// the wrong one; asking for one character's glyphs at a time gets it right.
QHash<QString, qsizetype> glyphCharacters(const QTextLine &ql) {
    QHash<QString, qsizetype> at;
    for (int c = ql.textStart(), end = ql.textStart() + ql.textLength(); c < end; ++c)
        for (const QGlyphRun &gr : ql.glyphRuns(c, 1, QTextLayout::RetrieveGlyphIndexes | QTextLayout::RetrieveGlyphPositions))
            for (qsizetype i = 0; i < gr.glyphIndexes().size(); ++i) { const QString key = glyphKey(gr, i); if (!at.contains(key)) at.insert(key, c); }
    return at;
}
// The characters behind each glyph of runs[first..] on one line, which drew
// text[..end): a glyph names the first character of its cluster, and a
// cluster reaches to the next cluster of any of those runs. A combining
// mark shaped on its own joins its base's cluster, so readers never see it
// apart from its letter. The cluster's first glyph takes its characters, any
// further ones (marks, pieces) none.
// `lineStarts` adds clusters the line draws in other runs.
void attachRunText(QList<TextGlyphRunPiece> &runs, qsizetype first, const QString &text, qsizetype end, const QList<qsizetype> &lineStarts = {}) {
    const auto mark = [&](qsizetype s) { return s > 0 && s < text.size() && text[s].isMark(); };
    std::vector<qsizetype> starts;
    for (qsizetype s : lineStarts) if (!mark(s)) starts.push_back(s);
    for (qsizetype i = first; i < runs.size(); ++i) for (qsizetype s : runs[i].run.stringIndexes()) if (!mark(s)) starts.push_back(s);
    std::sort(starts.begin(), starts.end()); starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
    const QChar soft(0x00AD);
    QSet<qsizetype> given;
    for (qsizetype i = first; i < runs.size(); ++i) {
        const QList<qsizetype> clusters = runs[i].run.stringIndexes();
        QStringList spelled;
        for (qsizetype s : clusters) {
            if (mark(s)) { const auto base = std::upper_bound(starts.begin(), starts.end(), s); if (base != starts.begin()) s = *(base - 1); }
            if (s < 0 || s >= text.size() || given.contains(s)) { spelled << QString(); continue; }
            given.insert(s);
            const auto next = std::upper_bound(starts.begin(), starts.end(), s);
            const qsizetype stop = std::min(next == starts.end() ? end : *next, end);
            QString chars = text.mid(s, stop - s);
            // A soft hyphen shows only where the line broke at it.
            if (stop == end && chars.endsWith(soft)) chars.back() = QLatin1Char('-');
            spelled << chars.remove(soft);
        }
        runs[i].glyphText = spelled;
    }
}
// The font's own glyph runs for one straight, unjustified line.
void collectRuns(const QFont &f, const QString &text, const QPointF &origin, const QColor &color = QColor()) {
    if (!g_collect.runs || text.isEmpty()) return;
    QTextLayout tl(text, f);
    QTextOption opt; opt.setWrapMode(QTextOption::NoWrap); tl.setTextOption(opt);
    tl.beginLayout(); QTextLine ql = tl.createLine(); if (ql.isValid()) ql.setLineWidth(1e7); tl.endLayout();
    if (!ql.isValid()) { giveUpRuns(); return; }
    const QPointF base = origin - QPointF(ql.x(), ql.y() + ql.ascent());
    const qsizetype first = g_collect.runs->size();
    const QList<QGlyphRun> runs = ql.glyphRuns(-1, -1, QTextLayout::RetrieveGlyphIndexes | QTextLayout::RetrieveGlyphPositions | QTextLayout::RetrieveStringIndexes);
    const bool rtl = std::any_of(runs.cbegin(), runs.cend(), [](const QGlyphRun &gr) { return gr.isRightToLeft(); });
    const QHash<QString, qsizetype> chars = rtl ? glyphCharacters(ql) : QHash<QString, qsizetype>();
    for (QGlyphRun gr : runs) {
        if (rtl) { QList<qsizetype> at = gr.stringIndexes(); for (qsizetype i = 0; i < at.size(); ++i) at[i] = chars.value(glyphKey(gr, i), at[i]); gr.setStringIndexes(at); }
        *g_collect.runs << TextGlyphRunPiece{gr, base, color, {}};
    }
    attachRunText(*g_collect.runs, first, text, text.size());
}

void addDecoration(QPainterPath &out, const QFontMetricsF &fm, const TextData &t, const QPointF &origin, qreal width) {
    if (t.decoration.isEmpty() || width <= 0) return;
    const qreal th = std::max<qreal>(fm.lineWidth(), 0.5);
    QPainterPath d;
    if (t.decoration.contains(QLatin1String("underline"))) d.addRect(QRectF(origin.x(), origin.y() + fm.underlinePos() - th/2, width, th));
    if (t.decoration.contains(QLatin1String("line-through"))) d.addRect(QRectF(origin.x(), origin.y() - fm.xHeight()/2 - th/2, width, th));
    out.addPath(d);
    collectDecoration(d);
}

// A line as glyph outlines. Justified lines spread the slack over the
// gaps between words.
void addLine(QPainterPath &out, const QFont &f, const QFontMetricsF &fm, const TextData &t, const QString &text, const QPointF &origin, qreal targetWidth, bool justify) {
    if (text.isEmpty()) return;
    if (!justify) { out.addText(origin, f, text); collectRuns(f, text, origin); addDecoration(out, fm, t, origin, fm.horizontalAdvance(text)); return; }
    const QStringList words = text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (words.size() < 2) { out.addText(origin, f, text); collectRuns(f, text, origin); addDecoration(out, fm, t, origin, fm.horizontalAdvance(text)); return; }
    giveUpRuns();   // words placed one by one: no single run describes the line
    qreal total = 0;
    for (const QString &w : words) total += fm.horizontalAdvance(w);
    const qreal gap = std::max<qreal>(fm.horizontalAdvance(QLatin1Char(' ')), (targetWidth - total) / (words.size() - 1));
    qreal x = origin.x();
    for (const QString &w : words) { out.addText(QPointF(x, origin.y()), f, w); x += fm.horizontalAdvance(w) + gap; }
    addDecoration(out, fm, t, origin, targetWidth);
}

const QChar kSoftHyphen(0x00AD);

// The characters of a laid-out line as they are drawn: soft hyphens
// vanish, unless the line broke at one, which shows a hyphen.
QString drawn(const QString &para, int start, int len) {
    QString piece = para.mid(start, len);
    const bool brokeAtHyphen = len > 0 && start + len < para.size() && piece.endsWith(kSoftHyphen);
    piece.remove(kSoftHyphen);
    if (piece.endsWith(QChar(0x2028))) piece.chop(1);
    while (piece.endsWith(QLatin1Char(' '))) piece.chop(1);
    if (brokeAtHyphen) piece += QLatin1Char('-');
    return piece;
}

// Runs → QTextLayout format ranges, so line breaking sees every font.
QList<QTextLayout::FormatRange> formatRanges(const TextData &t, int paraStart, int paraLen) {
    QList<QTextLayout::FormatRange> out;
    const QFont base=t.font();
    for (const TextRun &r : t.runs) {
        const int s = std::max(r.start, paraStart), e = std::min(r.start + r.length, paraStart + paraLen);
        if (e <= s) continue;
        const QFont font=t.fontFor(r.props);
        const qreal rise=r.props.value(QStringLiteral("baselineShift"),0).toDouble();
        if(font==base && rise==0)continue;
        QTextLayout::FormatRange fr;
        fr.start = s - paraStart; fr.length = e - s;
        fr.format.setFont(font);
        // Illustrator splits both ligatures and kerning at
        // a baseline change. Keep that shaping boundary without asking Qt
        // to move the glyphs: the exact rise is applied to the outlines below.
        if(rise!=0)fr.format.setProperty(QTextFormat::UserProperty,rise);
        // Paint and decoration do not interrupt a kerning pair or ligature.
        if(!out.isEmpty()&&out.last().start+out.last().length==fr.start&&out.last().format==fr.format)
            out.last().length+=fr.length;
        else out << fr;
    }
    return out;
}

} // namespace

bool TextLayout::hasTouch(const QVariantMap &props) {
    return props.contains(QStringLiteral("dx")) || props.contains(QStringLiteral("dy")) || props.contains(QStringLiteral("glyphScale")) || props.contains(QStringLiteral("glyphRotate"));
}

QTransform TextLayout::touchTransform(const QVariantMap &props, const QPointF &o) {
    QTransform t;
    if (!hasTouch(props)) return t;
    const qreal s = std::max<qreal>(0.01, props.value(QStringLiteral("glyphScale"), 1).toDouble());
    t.translate(o.x() + props.value(QStringLiteral("dx"), 0).toDouble(), o.y() + props.value(QStringLiteral("dy"), 0).toDouble());
    t.rotate(props.value(QStringLiteral("glyphRotate"), 0).toDouble());
    t.scale(s, s);
    t.translate(-o.x(), -o.y());
    return t;
}

namespace {
// Per-character boxes for a plain (run-less) line, mirroring addLine's
// placement, so Touch Type can pick a character before it has a run.
void addPlainGlyphs(TextLayoutResult &r, const QFont &f, const QFontMetricsF &fm, const QString &text, const QPointF &origin, qreal width, bool justify, int lineStart) {
    auto emitRun = [&](const QString &s, qreal x0, int idx0) {
        // One box per grapheme cluster: a surrogate pair or a combining
        // sequence is one character, never split into halves.
        QTextBoundaryFinder clusters(QTextBoundaryFinder::Grapheme, s);
        for (int i = 0, end = clusters.toNextBoundary(); end >= 0; i = end, end = clusters.toNextBoundary()) {
            const QString ch = s.mid(i, end - i);
            const qreal x = x0 + fm.horizontalAdvance(s.left(i));
            // The outline's own box, the same measure the run path uses.
            QPainterPath g; g.addText(QPointF(x, origin.y()), f, ch);
            const QRectF br = g.isEmpty() ? QRectF(QPointF(x, origin.y()), QSizeF(fm.horizontalAdvance(ch), 0)) : g.controlPointRect();
            r.glyphs << TextGlyph{idx0 + i, br, QPointF(x, origin.y())};
        }
    };
    const QStringList words = text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (!justify || words.size() < 2) { emitRun(text, origin.x(), lineStart); return; }
    qreal total = 0;
    for (const QString &w : words) total += fm.horizontalAdvance(w);
    const qreal gap = (width - total) / (words.size() - 1);
    qreal x = origin.x();
    int idx = 0;
    for (const QString &w : words) {
        while (idx < text.size() && text.at(idx) == QLatin1Char(' ')) ++idx;
        emitRun(w, x, lineStart + idx);
        idx += w.size();
        x += fm.horizontalAdvance(w) + gap;
    }
}

TextData mappedText(const TextData &t, const QList<int> &source, int base) {
    TextData mapped = t;
    mapped.runs.clear();
    if (!t.hasRuns()) return mapped;
    for (int i = 0; i < source.size(); ++i) {
        const QVariantMap props = t.propsAt(base + source[i]);
        if (props.isEmpty()) continue;
        if (!mapped.runs.isEmpty() && mapped.runs.last().start + mapped.runs.last().length == i && mapped.runs.last().props == props) ++mapped.runs.last().length;
        else mapped.runs << TextRun{i, 1, props};
    }
    return mapped;
}

struct DecorationBand {
    qreal left, right, baseline, underlineOffset, strikeOffset, thickness;
    bool underline, strike;
    QColor color;
    QString source;
};

// The glyph outlines of [from, len) on a laid-out line, as pieces per run.
void addGlyphPieces(TextLayoutResult &r, QPainterPath &all, const QTextLine &ql, const QTextLayout &tl, const TextData &t, int paraStart, const QPointF &origin, QList<DecorationBand> *deferredDecorations = nullptr, bool trimTerminalTracking = false) {
    const int lineStart = ql.textStart(), lineEnd = ql.textStart() + ql.textLength();
    const auto wholeRuns=ql.glyphRuns(-1,-1,QTextLayout::RetrieveGlyphIndexes|QTextLayout::RetrieveGlyphPositions|QTextLayout::RetrieveStringIndexes);
    const bool indexed=std::any_of(wholeRuns.cbegin(),wholeRuns.cend(),[](const QGlyphRun &gr){return gr.isRightToLeft();});
    const auto lineIndex=indexed?glyphCharacters(ql):QHash<QString,qsizetype>();
    QList<qsizetype> lineStarts{lineStart,lineEnd};
    for(const auto &gr:wholeRuns) {
        const auto indexes=gr.stringIndexes();
        for(qsizetype i=0;i<indexes.size();++i) {
            const qsizetype at=indexed?lineIndex.value(glyphKey(gr,i),indexes[i]):indexes[i];
            // A combining mark shaped apart from its base stays in its cluster.
            if(at>=lineStart && at<lineEnd && !(at>lineStart && tl.text()[at].isMark()))lineStarts << at;
        }
    }
    std::sort(lineStarts.begin(),lineStarts.end());
    lineStarts.erase(std::unique(lineStarts.begin(),lineStarts.end()),lineStarts.end());
    QHash<int,QPointF> offsets; QHash<int,qreal> rotations;
    if(!t.svgPositions.isEmpty()) {
        giveUpRuns();
        const auto xs=t.svgPositions.value("x"),ys=t.svgPositions.value("y"),dx=t.svgPositions.value("dx"),dy=t.svgPositions.value("dy"),turns=t.svgPositions.value("rotate");
        QPointF shift; int address=0;
        for(int c=0;c<t.text.size();++c) {
            if(c>0 && t.text[c].isLowSurrogate() && t.text[c-1].isHighSurrogate())continue;
            const int local=c-paraStart;
            if(local>=lineStart && local<lineEnd) {
                const QPointF natural(origin.x()+ql.cursorToX(local),origin.y()+ql.y()+ql.ascent());
                if(address<xs.size())shift.setX(xs[address]-natural.x());
                if(address<ys.size())shift.setY(ys[address]-t.baselineShift-natural.y());
                shift+=QPointF(dx.value(address),dy.value(address));
                offsets.insert(c,shift);
                if(!turns.isEmpty())rotations.insert(c,turns[std::min(address,int(turns.size()-1))]);
            }
            ++address;
        }
    }
    // Illustrator paints a ligature once using its final character's colour
    // and decoration; trailing combining marks follow their base instead.
    const auto clusterProps=[&](qsizetype end) {
        qsizetype last=end-1;
        while(last>lineStart && tl.text()[last].isMark())--last;
        return t.propsAt(paraStart+last);
    };
    for(qsizetype cluster=0;cluster+1<lineStarts.size();) {
        const int pos=lineStarts[cluster];
        // Query complete shaped clusters, since a partial QGlyphRun still
        // contains the entire shared glyph outline.
        const QVariantMap props=clusterProps(lineStarts[cluster+1]);
        ++cluster;
        while(cluster+1<lineStarts.size() && clusterProps(lineStarts[cluster+1])==props)++cluster;
        const int segEnd=lineStarts[cluster];
        const qreal lift = props.value(QStringLiteral("baselineShift"), 0).toDouble();
        QPainterPath piece;
        const bool touch = TextLayout::hasTouch(props) || !t.svgPositions.isEmpty();
        if (touch) giveUpRuns();
        const qsizetype firstRun = g_collect.runs ? g_collect.runs->size() : 0;
        for (QGlyphRun gr : ql.glyphRuns(pos, segEnd - pos, QTextLayout::RetrieveGlyphIndexes | QTextLayout::RetrieveGlyphPositions | QTextLayout::RetrieveStringIndexes)) {
            if(indexed) {
                auto chars=gr.stringIndexes();
                for(qsizetype i=0;i<chars.size();++i)chars[i]=lineIndex.value(glyphKey(gr,i),chars[i]);
                gr.setStringIndexes(chars);
            }
            if (g_collect.runs && !touch) *g_collect.runs << TextGlyphRunPiece{gr, origin - QPointF(0, lift), props.contains(QStringLiteral("fill")) ? QColor(props.value(QStringLiteral("fill")).toString()) : QColor(), {}, props.value(QStringLiteral("fillSource")).toString()};
            const QRawFont raw = gr.rawFont();
            const QList<quint32> idx = gr.glyphIndexes();
            const QList<QPointF> pts = gr.positions();
            const QList<qsizetype> chars = gr.stringIndexes();
            for (int i = 0; i < idx.size() && i < pts.size(); ++i) {
                QPainterPath g = raw.pathForGlyph(idx[i]);
                const int storyIndex = paraStart + (i < chars.size() ? int(chars[i]) : pos + i);
                const QPointF o = origin + pts[i] - QPointF(0, lift) + offsets.value(storyIndex);
                if (g.isEmpty()) { r.glyphs << TextGlyph{storyIndex, QRectF(o, QSizeF(0, 0)), o}; continue; }
                g.translate(o);
                if (touch) g = TextLayout::touchTransform(props, o).map(g);
                if(rotations.value(storyIndex)!=0) { QTransform turn;turn.translate(o.x(),o.y());turn.rotate(rotations.value(storyIndex));turn.translate(-o.x(),-o.y());g=turn.map(g); }
                r.glyphs << TextGlyph{storyIndex, g.controlPointRect(), o};
                piece.addPath(g);
            }
            const QString decoration = props.value(QStringLiteral("decoration"),t.decoration).toString();
            if ((deferredDecorations || decoration.contains(QLatin1String("underline")) || decoration.contains(QLatin1String("line-through"))) && !gr.boundingRect().isNull() && !pts.isEmpty()) {
                // Glyph positions carry the line's baseline; the run's origin is the layout corner.
                const QRectF br = gr.boundingRect();
                const qreal baseline = origin.y() + pts.first().y() - lift, thickness = std::max<qreal>(raw.lineThickness(), 0.5);
                if (deferredDecorations) {
                    qreal left=origin.x()+br.left(), right=origin.x()+br.right();
                    // Adobe includes inter-character tracking across paint and
                    // decoration boundaries, but omits it at the line's end.
                    // Match the terminal cluster, including a final ligature
                    // or fallback font, rather than assuming glyph-run order.
                    if (trimTerminalTracking && segEnd==lineEnd) {
                        bool terminal=false;
                        for (const auto &last : ql.glyphRuns(lineEnd-1,1,QTextLayout::RetrieveGlyphIndexes|QTextLayout::RetrieveGlyphPositions)) {
                            if (last.rawFont()!=raw) continue;
                            const auto lastIndexes=last.glyphIndexes();const auto lastPositions=last.positions();
                            for (int i=0;i<idx.size()&&i<pts.size();++i)
                                for (int j=0;j<lastIndexes.size()&&j<lastPositions.size();++j)
                                    terminal|=idx[i]==lastIndexes[j]&&pts[i]==lastPositions[j];
                        }
                        if (terminal) {
                            const qreal tracking=t.propsAt(paraStart+lineEnd-1).value(QStringLiteral("tracking"),t.letterSpacing).toDouble();
                            if (gr.isRightToLeft()) left+=tracking; else right-=tracking;
                        }
                    }
                    deferredDecorations->append({left, right, baseline,
                        raw.underlinePosition(), raw.xHeight()/2, thickness,
                        decoration.contains(QLatin1String("underline")), decoration.contains(QLatin1String("line-through")),
                        props.contains(QStringLiteral("fill")) ? QColor(props.value(QStringLiteral("fill")).toString()) : QColor(),
                        props.value(QStringLiteral("fillSource")).toString()});
                    continue;
                }
                QPainterPath decorations;
                if (decoration.contains(QLatin1String("underline"))) {
                    const QRectF under(origin.x() + br.left(), baseline + raw.underlinePosition() - thickness/2, br.width(), thickness);
                    piece.addRect(under);
                    decorations.addRect(under);
                }
                if (decoration.contains(QLatin1String("line-through"))) {
                    // Illustrator centers the stroke halfway up the x-height.
                    const QRectF strike(origin.x() + br.left(), baseline - raw.xHeight()/2 - thickness/2, br.width(), thickness);
                    piece.addRect(strike);
                    decorations.addRect(strike);
                }
                collectDecoration(decorations,props.contains(QStringLiteral("fill")) ? QColor(props.value(QStringLiteral("fill")).toString()) : QColor(),props.value(QStringLiteral("fillSource")).toString());
            }
        }
        if (g_collect.runs && !touch) {
            attachRunText(*g_collect.runs, firstRun, tl.text(), segEnd, lineStarts);
        }
        if (!piece.isEmpty()) {
            // Glyph outlines assume the nonzero rule: a variable font's contours
            // overlap and may run either way, and even-odd would punch holes.
            piece.setFillRule(Qt::WindingFill);
            TextPiece tp; tp.path = piece;
            if (props.contains(QStringLiteral("fill"))) tp.color = QColor(props.value(QStringLiteral("fill")).toString());
            tp.pdfSource=props.value(QStringLiteral("fillSource")).toString();
            r.pieces << tp;
            all.addPath(piece);
        }
    }
}

// ── tab stops ────────────────────────────────────────────────────────────
// A line with tabs is a row of segments: each '\t' sends the next segment
// to the next stop past the current pen (aligned left / centred / right /
// on its decimal point there), and a stop's leader fills the gap before it.
struct TabSeg { QString text; int start = 0; qreal x = 0; qreal width = 0; qreal leaderX = -1; qreal leaderWidth = 0; QString leader; };

QList<TabSeg> tabSegments(const QString &line, const TextData &t, const std::function<qreal(const QString &, int)> &measure, qreal *lineWidth) {
    QList<TabSeg> segs;
    const qreal em = std::max<qreal>(1, t.size);
    qreal pen = 0;
    int pos = 0;
    while (true) {
        const int tab = line.indexOf(QLatin1Char('\t'), pos);
        const QString text = line.mid(pos, tab < 0 ? -1 : tab - pos);
        TabSeg seg; seg.text = text; seg.start = pos; seg.width = measure(text, pos);
        if (pos == 0) { seg.x = 0; }
        else {
            // The stop this segment lands on: the first past the pen, or the four-em grid.
            TabStop stop;
            bool found = false;
            for (const TabStop &ts : t.tabs) if (ts.pos > pen + 0.01 && (!found || ts.pos < stop.pos)) { stop = ts; found = true; }
            if (!found) { const qreal grid = em * 4; stop = TabStop(); stop.pos = (std::floor(pen / grid + 1e-6) + 1) * grid; }
            qreal x = stop.pos;
            if (stop.align == QLatin1String("center")) x = stop.pos - seg.width / 2;
            else if (stop.align == QLatin1String("right")) x = stop.pos - seg.width;
            else if (stop.align == QLatin1String("decimal")) {
                int dot = text.indexOf(QLatin1Char('.')); if (dot < 0) dot = text.indexOf(QLatin1Char(','));
                x = stop.pos - measure(dot < 0 ? text : text.left(dot), pos);
            }
            x = std::max(x, pen);
            seg.x = x;
            if (!stop.leader.isEmpty()) {
                const qreal lw = measure(stop.leader, -1);
                const int count = lw > 0 ? int(std::floor((x - pen) / lw)) : 0;
                if (count > 0) { seg.leader = stop.leader.repeated(count); seg.leaderWidth = count * lw; seg.leaderX = x - seg.leaderWidth; }
            }
        }
        segs << seg;
        pen = seg.x + seg.width;
        if (tab < 0) break;
        pos = tab + 1;
    }
    if (lineWidth) *lineWidth = pen;
    return segs;
}

QList<TabSeg> measuredTabs(const QString &text, const TextData &t, const QFont &f, const QFontMetricsF &fm, int start, qreal *width = nullptr) {
    return tabSegments(text, t, [&](const QString &s, int at) -> qreal {
        if (!t.hasRuns() || at < 0) return fm.horizontalAdvance(s);
        QTextLayout m(s, f); QTextOption o; o.setWrapMode(QTextOption::NoWrap); m.setTextOption(o);
        m.setFormats(formatRanges(t, start + at, s.size()));
        m.beginLayout(); QTextLine ml = m.createLine(); qreal w = 0;
        if (ml.isValid()) { ml.setLineWidth(1e7); w = ml.naturalTextWidth(); }
        m.endLayout(); return w;
    }, width);
}

void recordTabSpan(TextLayoutResult &r, QPainterPath &out, const QFont &f, const TabSeg &seg, const QPointF &origin, bool mixed) {
    if (seg.leaderX >= 0) {
        const QPointF at = origin + QPointF(seg.leaderX, 0);
        QPainterPath leader; leader.addText(at, f, seg.leader); out.addPath(leader);
        // Formatted stories render their pieces instead of the combined outline.
        if (mixed) r.pieces << TextPiece{leader, QColor()};
        r.lines.last().tabSpans << TextTabSpan{seg.leader, at, -1};
    }
    r.lines.last().tabSpans << TextTabSpan{seg.text, origin + QPointF(seg.x, 0), seg.start};
}

// The plain (single-format) path: every segment drawn and measured on its own.
void addPlainTabbedLine(TextLayoutResult &r, QPainterPath &out, const QFont &f, const QFontMetricsF &fm, const TextData &t, const QString &text, const QPointF &origin, int lineStart) {
    const QList<TabSeg> segs = measuredTabs(text, t, f, fm, lineStart);
    for (const TabSeg &seg : segs) {
        recordTabSpan(r, out, f, seg, origin, false);
        const QPointF o(origin.x() + seg.x, origin.y());
        giveUpRuns();   // a tabbed line is placed segment by segment
        addLine(out, f, fm, t, seg.text, o, seg.width, false);
        addPlainGlyphs(r, f, fm, seg.text, o, seg.width, false, lineStart + seg.start);
        // The tab character itself: a zero-width glyph so the caret can sit after it.
        if (seg.start > 0) r.glyphs << TextGlyph{lineStart + seg.start - 1, QRectF(QPointF(origin.x() + seg.x, origin.y()), QSizeF(0, 0)), QPointF(origin.x() + seg.x, origin.y())};
    }
}

// The formatted path: each segment is its own single-line QTextLayout.
void addRunTabbedLine(TextLayoutResult &r, QPainterPath &out, const QFont &f, const QFontMetricsF &fm, const TextData &t, const QString &text, const QPointF &origin, int paraStart, int lineStart) {
    const QList<TabSeg> segs = measuredTabs(text, t, f, fm, paraStart + lineStart);
    for (const TabSeg &seg : segs) {
        recordTabSpan(r, out, f, seg, origin, true);
        QTextLayout sl(seg.text, f);
        QTextOption o; o.setWrapMode(QTextOption::NoWrap); sl.setTextOption(o);
        sl.setFormats(formatRanges(t, paraStart + lineStart + seg.start, seg.text.size()));
        sl.beginLayout();
        QTextLine ql = sl.createLine();
        if (ql.isValid()) {
            ql.setLineWidth(1e7);
            addGlyphPieces(r, out, ql, sl, t, paraStart + lineStart + seg.start, QPointF(origin.x() + seg.x, origin.y()) - QPointF(ql.x(), ql.y() + ql.ascent()));
        }
        sl.endLayout();
        if (seg.start > 0) r.glyphs << TextGlyph{paraStart + lineStart + seg.start - 1, QRectF(QPointF(origin.x() + seg.x, origin.y()), QSizeF(0, 0)), QPointF(origin.x() + seg.x, origin.y())};
    }
}

QList<QTextOption::Tab> qtTabs(const TextData &t) {
    QList<QTextOption::Tab> out;
    for (const TabStop &ts : t.tabs) {
        QTextOption::Tab tab;
        tab.position = ts.pos;
        tab.type = ts.align == QLatin1String("center") ? QTextOption::CenterTab : ts.align == QLatin1String("right") ? QTextOption::RightTab : ts.align == QLatin1String("decimal") ? QTextOption::DelimiterTab : QTextOption::LeftTab;
        if (tab.type == QTextOption::DelimiterTab) tab.delimiter = QLatin1Char('.');
        out << tab;
    }
    return out;
}

} // namespace

QString TextLayout::softHyphenated(const QString &word, const QString &language) {
    QString out = word;
    const QList<int> points = Hyphenation::breaks(word, language);
    for (auto it = points.crbegin(); it != points.crend(); ++it) out.insert(*it, kSoftHyphen);
    return out;
}

QString TextLayout::displayText(const TextData &t) { return transformCase(t.text, t.transformCase); }

qreal TextLayout::lineHeightFor(const TextData &t) {
    return t.autoLeading.value_or(t.lineHeight <= 0) ? std::max<qreal>(1, t.size) * t.autoLeadingPercent / 100 : t.lineHeight;
}

struct LineLeadingMetrics { qreal leading = 0, emTop = 0; };
static LineLeadingMetrics lineLeadingMetrics(const TextData &t, int start, int length, bool measureTop) {
    // A nonempty incoming line uses its largest active character leading,
    // including spaces. Its outgoing break is excluded. Empty lines use
    // that break's style, or the separate final insertion style.
    QList<int> positions{start};
    const int end = start + length;
    if (length > 0) for (const auto &run : t.runs) {
        if (run.start >= end) break;
        if (run.start > start) positions << run.start;
        const int runEnd = run.start + run.length;
        if (runEnd > start && runEnd < end) positions << runEnd;
    }
    LineLeadingMetrics result;
    for (int at : positions) {
        result.leading = std::max(result.leading, t.effectiveLeadingAt(at));
        if (measureTop) {
            const auto props = at >= t.text.size() ? t.terminalCharacterProps() : t.propsAt(at);
            const qreal size = props.value(QStringLiteral("size"), t.size).toDouble();
            // Character rise and glyph scale do not change this metric.
            result.emTop = std::max(result.emTop, emBoxTop(QRawFont::fromFont(t.fontFor(props)),size));
        }
    }
    if (!std::isfinite(result.leading) || result.leading <= 0) result.leading = TextLayout::lineHeightFor(t);
    return result;
}

namespace {
constexpr int characterScaleReferenceEm = 4096;

qreal characterFontSize(const TextData &t, int index) {
    const auto props = index >= t.text.size() ? t.terminalCharacterProps() : t.propsAt(index);
    return props.value(QStringLiteral("size"), t.size).toDouble();
}

QString characterScaleBasicProblem(const TextData &t) {
    if (t.pointLayoutVersion != 0 && t.pointLayoutVersion != 1)
        return QStringLiteral("Unsupported point text layout version.");
    if (!t.usesReferencePointLayout()) return {};
    if (!t.hasValidCharacterScales()) return QStringLiteral("Character scale must be finite, positive and at most 10000 percent.");
    if (t.kind != TextData::Point || t.vertical || !t.linkNext.isEmpty() || !t.linkPrev.isEmpty())
        return QStringLiteral("Character scaling currently requires horizontal, unthreaded point text.");
    if (!t.svgPositions.isEmpty() || t.text.contains(QLatin1Char('\t')))
        return QStringLiteral("Character scaling with positioned characters or tabs is not supported.");
    const auto checkProps = [&](const QVariantMap &props) -> QString {
        const qreal size = props.value(QStringLiteral("size"), t.size).toDouble();
        if (!std::isfinite(size) || size <= 0)
            return QStringLiteral("Character scaling requires a finite positive font size.");
        if (TextLayout::hasTouch(props))
            return QStringLiteral("Character scaling with Touch Type is not supported.");
        const qreal tracking = props.value(QStringLiteral("tracking"), t.letterSpacing).toDouble();
        const qreal rise = props.value(QStringLiteral("baselineShift"), 0).toDouble();
        const qreal sx = props.value(QStringLiteral("characterScaleX"), t.characterScaleX).toDouble() / 100.;
        const qreal sy = props.value(QStringLiteral("characterScaleY"), t.characterScaleY).toDouble() / 100.;
        const qreal referenceRise = rise * characterScaleReferenceEm / size / sy;
        if (!std::isfinite(tracking) || !std::isfinite(rise)
            || !std::isfinite(referenceRise) || std::abs(referenceRise) > 1e9
            || std::abs(tracking * characterScaleReferenceEm / size) > 1e9
            || std::abs(t.wordSpacing * characterScaleReferenceEm / size) > 1e9
            || !std::isfinite(size / characterScaleReferenceEm * sx) || size / characterScaleReferenceEm * sx <= 0
            || !std::isfinite(size / characterScaleReferenceEm * sy) || size / characterScaleReferenceEm * sy <= 0)
            return QStringLiteral("Character scaling has invalid or excessive character spacing.");
        return {};
    };
    if (const auto problem = checkProps({}); !problem.isEmpty()) return problem;
    for (const auto &run : t.runs)
        if (const auto problem = checkProps(run.props); !problem.isEmpty()) return problem;
    if (t.terminalProps)
        if (const auto problem = checkProps(*t.terminalProps); !problem.isEmpty()) return problem;
    if (!std::isfinite(t.wordSpacing) || !std::isfinite(t.baselineShift))
        return QStringLiteral("Character scaling has invalid text spacing or baseline rise.");
    return {};
}

// Character scale changes are shaping boundaries in native Roman
// text, including Y-only changes. Reference-em shaping keeps fractional
// font size and tracking independent of QFont's integer pixel size.
TextData referenceCharacterData(const TextData &t, int start, const QString &text, qreal size, qreal verticalFactor) {
    TextData reference = t;
    reference.text = text;
    reference.size = characterScaleReferenceEm;
    const qreal toReference = characterScaleReferenceEm / size;
    reference.letterSpacing *= toReference;
    reference.wordSpacing *= toReference;
    reference.baselineShift = 0;
    reference.runs.clear();
    for (int i = 0; i < text.size(); ++i) {
        auto props = t.propsAt(start + i);
        // These values are already represented by the item transform. Do
        // not create a paint/ligature boundary for an explicit identity
        // override that resolves to the same appearance as its neighbor.
        props.remove(QStringLiteral("characterScaleX"));
        props.remove(QStringLiteral("characterScaleY"));
        props.remove(QStringLiteral("size"));
        if (props.contains(QStringLiteral("tracking"))) props[QStringLiteral("tracking")] = props.value(QStringLiteral("tracking")).toDouble() * toReference;
        if (props.contains(QStringLiteral("baselineShift")))
            props[QStringLiteral("baselineShift")] = props.value(QStringLiteral("baselineShift")).toDouble() * toReference / verticalFactor;
        if (props.isEmpty()) continue;
        if (!reference.runs.isEmpty() && reference.runs.last().start + reference.runs.last().length == i && reference.runs.last().props == props)
            ++reference.runs.last().length;
        else reference.runs << TextRun{i, 1, props};
    }
    return reference;
}

void referenceTextOptions(QTextLayout &layout, const TextData &t) {
    QTextOption option;
    option.setWrapMode(QTextOption::NoWrap);
    option.setTextDirection(t.direction == QLatin1String("rtl") ? Qt::RightToLeft
        : t.direction == QLatin1String("ltr") ? Qt::LeftToRight : Qt::LayoutDirectionAuto);
    option.setFlags(QTextOption::IncludeTrailingSpaces);
    layout.setTextOption(option);
    layout.setFormats(formatRanges(t, 0, t.text.size()));
}

struct CharacterScaleLine {
    TextLayoutResult geometry;
    QList<TextGlyphRunPiece> runs;
    qreal width = 0;
};

CharacterScaleLine characterScaleLine(const TextData &t, const QString &text, int start) {
    CharacterScaleLine result;
    QList<DecorationBand> decorationBands;
    QList<int> boundaries{0};
    for (int i = 1; i < text.size(); ++i)
        if (t.characterScaleAt(start + i) != t.characterScaleAt(start + i - 1)
            || characterFontSize(t, start + i) != characterFontSize(t, start + i - 1)) boundaries << i;
    boundaries << int(text.size());
    if (boundaries.size() > 2) {
        // Bidi item ordering and contextual reshaping across a scale change
        // are not handled here. Uniform text retains Qt's complete
        // line shaping and its RTL source-index correction.
        bool contextual = t.direction == QLatin1String("rtl");
        for (QChar c : text) {
            const auto script = c.script();
            contextual |= script != QChar::Script_Latin && script != QChar::Script_Common && script != QChar::Script_Inherited;
            const auto direction = c.direction();
            contextual |= direction == QChar::DirR || direction == QChar::DirAL || direction == QChar::DirAN
                || direction == QChar::DirRLE || direction == QChar::DirRLO || direction == QChar::DirLRE
                || direction == QChar::DirLRO || direction == QChar::DirPDF || direction == QChar::DirRLI
                || direction == QChar::DirLRI || direction == QChar::DirFSI || direction == QChar::DirPDI;
        }
        if (contextual) {
            result.geometry.unsupportedReason = QStringLiteral("Mixed character scaling across bidirectional or contextual shaping is not supported.");
            return result;
        }
        QTextBoundaryFinder graphemes(QTextBoundaryFinder::Grapheme, text);
        for (int i = 1; i + 1 < boundaries.size(); ++i) {
            graphemes.setPosition(boundaries[i]);
            if (!graphemes.isAtBoundary()) {
                result.geometry.unsupportedReason = QStringLiteral("A character-scale boundary splits a combining or surrogate cluster.");
                return result;
            }
        }
        // Native Roman scale changes reshape the adjacent items, even
        // when an unscaled line would combine them into a font ligature.
    }
    for (int item = 0; item + 1 < boundaries.size(); ++item) {
        const int first = boundaries[item], count = boundaries[item + 1] - first;
        if (!count) continue;
        const qreal size = characterFontSize(t, start + first);
        const QPointF scale = t.characterScaleAt(start + first) / 100.;
        const qreal fontFactor = size / characterScaleReferenceEm;
        const QString part = text.mid(first, count);
        const auto reference = referenceCharacterData(t, start + first, part, size, scale.y());
        QTextLayout shaped(part, reference.font()); referenceTextOptions(shaped, reference);
        shaped.beginLayout(); auto line = shaped.createLine();
        if (!line.isValid()) {
            shaped.endLayout();
            result.geometry.unsupportedReason = QStringLiteral("The character-scale item could not be shaped.");
            return result;
        }
        line.setLineWidth(1e7);
        TextLayoutResult piece;
        QPainterPath outlines, decorations;
        QList<TextPiece> decorationPieces;
        QList<TextGlyphRunPiece> runs;
        QList<DecorationBand> bands;
        bool embeddable = true;
        const auto previous = g_collect;
        g_collect = RunCollector{&decorations, &runs, &embeddable, &decorationPieces};
        addGlyphPieces(piece, outlines, line, shaped, reference, 0, -QPointF(line.x(), line.y() + line.ascent()), &bands, item+2==boundaries.size());
        g_collect = previous;
        QTransform placement;
        placement.translate(result.width, 0);
        placement.scale(fontFactor * scale.x(), fontFactor * scale.y());
        for (auto band : bands) {
            band.left = placement.map(QPointF(band.left, 0)).x();
            band.right = placement.map(QPointF(band.right, 0)).x();
            band.baseline *= fontFactor * scale.y();
            band.underlineOffset *= fontFactor * scale.y();
            band.strikeOffset *= fontFactor * scale.y();
            band.thickness *= fontFactor * scale.y();
            decorationBands << band;
        }
        for (auto glyph : piece.glyphs) {
            glyph.index += start + first;
            glyph.box = placement.mapRect(glyph.box); glyph.origin = placement.map(glyph.origin);
            result.geometry.glyphs << glyph;
        }
        for (auto pathPiece : piece.pieces) {
            pathPiece.path = placement.map(pathPiece.path);
            result.geometry.pieces << pathPiece;
        }
        result.geometry.outline.addPath(placement.map(outlines));
        for (auto run : runs) {
            run.transform = placement;
            auto indexes = run.run.stringIndexes();
            for (auto &index : indexes) index += start + first;
            run.run.setStringIndexes(indexes);
            result.runs << run;
        }
        result.width += line.horizontalAdvance() * fontFactor * scale.x();
        if (item + 2 == boundaries.size() && count > 0) {
            // Inter-character tracking applies between glyphs, not after the
            // terminal character of a line; omitting it matches Adobe's centre
            // and right point-text alignment.
            const qreal terminalTracking = t.propsAt(start + first + count - 1).value(QStringLiteral("tracking"), t.letterSpacing).toDouble();
            if (terminalTracking != 0) result.width = std::max<qreal>(0, result.width - terminalTracking * scale.x());
        }
        shaped.endLayout();
        if (!std::isfinite(result.width)) {
            result.geometry.unsupportedReason = QStringLiteral("The scaled text advance is not finite.");
            return result;
        }
    }
    const auto decoration = [&](const DecorationBand &band, qreal offset, qreal thickness) {
        QPainterPath path;
        path.addRect(QRectF(band.left, band.baseline+offset-thickness/2, band.right-band.left, thickness));
        result.geometry.outline.addPath(path);
        result.geometry.pieces << TextPiece{path,band.color,band.source};
        result.geometry.decorations.addPath(path);
        result.geometry.decorationPieces << TextPiece{path,band.color,band.source};
    };
    // Adobe's continuous underline uses the deepest font offset and the
    // mean thickness of its style runs. Rise and paint remain per run.
    // A non-underlined run separates spans, including intervening spaces.
    for (int first=0; first<decorationBands.size();) {
        if (!decorationBands[first].underline) { ++first; continue; }
        int end=first; qreal offset=0, thickness=0;
        while (end<decorationBands.size() && decorationBands[end].underline) {
            offset=std::max(offset,decorationBands[end].underlineOffset);
            thickness+=decorationBands[end].thickness; ++end;
        }
        thickness/=end-first;
        for (int i=first;i<end;++i) decoration(decorationBands[i],offset,thickness);
        first=end;
    }
    for (const auto &band:decorationBands)
        if (band.strike) decoration(band,-band.strikeOffset,band.thickness);
    result.geometry.outline.setFillRule(Qt::WindingFill);
    return result;
}

void placeCharacterScaleLine(TextLayoutResult &result, QPainterPath &outline, CharacterScaleLine &line, const QPointF &origin) {
    const QTransform placement = QTransform::fromTranslate(origin.x(), origin.y());
    outline.addPath(placement.map(line.geometry.outline));
    for (auto piece : line.geometry.pieces) { piece.path = placement.map(piece.path); result.pieces << piece; }
    for (const auto &piece : line.geometry.decorationPieces)
        collectDecoration(placement.map(piece.path),piece.color,piece.pdfSource);
    for (auto glyph : line.geometry.glyphs) {
        glyph.box.translate(origin); glyph.origin += origin; result.glyphs << glyph;
    }
    if (g_collect.runs) for (auto run : line.runs) {
        run.transform *= placement;
        *g_collect.runs << run;
    }
}
} // namespace

static TextLayoutResult layoutUncachedInner(const TextData &t, const QPainterPath *path, int storyStart, const QList<QPainterPath> &wrapObstacles);
namespace {
qreal fractionalLayoutScale(const TextData &t) {
    if (t.kind!=TextData::Area && t.kind!=TextData::OnPath) return 1;
    bool fractional=false,uniform=true;qreal largest=1;
    const auto size=[&](qreal value) {
        if (!std::isfinite(value) || value<=0) return;
        fractional|=value!=std::round(value);largest=std::max(largest,value);
        uniform&=value==t.size;
    };
    size(t.size);
    for (const auto &run:t.runs) if (run.props.contains("size")) size(run.props.value("size").toDouble());
    if (t.terminalProps && t.terminalProps->contains("size")) size(t.terminalProps->value("size").toDouble());
    // The uniform path case already shapes at a reference em.
    if (!fractional || (t.kind==TextData::OnPath && uniform)) return 1;
    qreal factor=256;
    while (factor>1 && largest*factor>32768) factor/=2;
    return factor;
}

TextData precisionText(const TextData &original,qreal factor) {
    TextData t=original;
    const QTransform scale=QTransform::fromScale(factor,factor);
    t.pos=scale.map(t.pos);t.box=scale.mapRect(t.box);
    t.size=std::round(t.size*factor);
    for (qreal *value:{&t.letterSpacing,&t.wordSpacing,&t.baselineShift,&t.pathSpacing,&t.lineHeight,
                      &t.firstBaselineMin,&t.indentLeft,&t.indentRight,&t.indentFirst,&t.spaceBefore,&t.spaceAfter,&t.columnGutter}) *value*=factor;
    const auto props=[&](QVariantMap &p) {
        if (p.contains("size")) p["size"]=std::round(p.value("size").toDouble()*factor);
        for (const QString key:{"tracking","baselineShift","leading","dx","dy"})
            if (p.contains(key)) p[key]=p.value(key).toDouble()*factor;
    };
    for (auto &run:t.runs) props(run.props);
    if (t.terminalProps) props(*t.terminalProps);
    for (auto it=t.svgPositions.begin();it!=t.svgPositions.end();++it)
        if (it.key()!="rotate") for (auto &value:it.value()) value*=factor;
    for (auto &tab:t.tabs) tab.pos*=factor;
    for (auto &tabs:t.paragraphTabs) for (auto &tab:tabs) tab.pos*=factor;
    const auto paragraph=[&](auto &p) {
        for (auto *value:{&p.indentLeft,&p.indentRight,&p.indentFirst,&p.spaceBefore,&p.spaceAfter})
            if (*value) **value*=factor;
    };
    for (auto &p:t.paragraphStyles) paragraph(p);
    for (auto &binding:t.paragraphStyleBindings) {
        auto &p=binding.inherited.layout;
        for (qreal *value:{&p.indentLeft,&p.indentRight,&p.indentFirst,&p.spaceBefore,&p.spaceAfter}) *value*=factor;
        if (binding.local) paragraph(binding.local->layout);
    }
    return t;
}

void restorePrecisionUnits(TextLayoutResult &r,qreal factor) {
    const QTransform scale=QTransform::fromScale(1/factor,1/factor);
    r.outline=scale.map(r.outline);r.bounds=scale.mapRect(r.bounds);
    r.decorations=scale.map(r.decorations);
    for (auto &piece:r.pieces) piece.path=scale.map(piece.path);
    for (auto &piece:r.decorationPieces) piece.path=scale.map(piece.path);
    for (auto &line:r.lines) {
        line.origin=scale.map(line.origin);line.width/=factor;
        for (auto &span:line.tabSpans) span.origin=scale.map(span.origin);
    }
    for (auto &glyph:r.glyphs) {
        glyph.origin=scale.map(glyph.origin);glyph.box=scale.mapRect(glyph.box);
        // Frames express a baseline position and rotation in document units.
        glyph.frame=QTransform::fromScale(factor,factor)*glyph.frame*scale;
    }
    // Keep the high-resolution font and positions together for embedded PDF
    // text. The shared transform restores their original document units.
    r.glyphTransform*=scale;
    r.ascent/=factor;r.descent/=factor;r.lineHeight/=factor;
}
}
static TextLayoutResult layoutUncached(const TextData &t, const QPainterPath *path, int storyStart, const QList<QPainterPath> &wrapObstacles) {
    if (const auto problem = characterScaleBasicProblem(t); !problem.isEmpty()) {
        TextLayoutResult refused; refused.unsupportedReason = problem; return refused;
    }
    if (const qreal factor=fractionalLayoutScale(t);factor>1) {
        // Qt's layout fonts use whole pixel sizes. Scale the complete layout
        // coordinate system so mixed runs, wrapping, tabs and baseline metrics
        // all retain the same fractional sizes, then restore document units.
        const auto precise=precisionText(t,factor);
        const auto baseline=path ? QTransform::fromScale(factor,factor).map(*path) : QPainterPath();
        QList<QPainterPath> scaledObs;
        if (!wrapObstacles.isEmpty()) {
            const QTransform sc = QTransform::fromScale(factor, factor);
            for (const QPainterPath &o : wrapObstacles) scaledObs << sc.map(o);
        }
        auto result=layoutUncached(precise,path ? &baseline : nullptr,storyStart,scaledObs);
        restorePrecisionUnits(result,factor);return result;
    }
    const QString displayed = TextLayout::displayText(t);
    if (displayed.size() != t.text.size()) {
        // Case conversion can expand one source scalar (ß -> SS). Lay out
        // a projected value copy so every run and paragraph uses display
        // offsets together, then return indices in the editable story.
        QList<int> source, boundary(t.text.size() + 1);
        for (int at = 0; at < t.text.size();) {
            const int length = t.text[at].isHighSurrogate() && at + 1 < t.text.size() && t.text[at + 1].isLowSurrogate() ? 2 : 1;
            const int count = transformCase(t.text.mid(at, length), t.transformCase).size();
            const int offset = source.size();
            for (int i = 0; i < length; ++i) boundary[at + i] = offset + (count == length ? i : 0);
            for (int i = 0; i < count; ++i) source << at + (count == length ? i : 0);
            at += length; boundary[at] = source.size();
        }
        Q_ASSERT(source.size() == displayed.size());
        TextData projected = t; projected.text = displayed; projected.transformCase.clear();
        projected.runs.clear();
        for (const auto &run : t.runs) {
            const int start = boundary[std::clamp(run.start, 0, int(t.text.size()))];
            const int end = boundary[std::clamp(run.start + run.length, 0, int(t.text.size()))];
            if (end > start) projected.runs << TextRun{start, end - start, run.props};
        }
        projected.paragraphStyles.clear(); projected.paragraphTabs.clear();
        projected.paragraphStyleBindings.clear();
        for (auto it = t.paragraphStyles.cbegin(); it != t.paragraphStyles.cend(); ++it)
            projected.paragraphStyles.insert(boundary[std::clamp(it.key(), 0, int(t.text.size()))], it.value());
        for (auto it = t.paragraphStyleBindings.cbegin(); it != t.paragraphStyleBindings.cend(); ++it)
            projected.paragraphStyleBindings.insert(boundary[std::clamp(it.key(), 0, int(t.text.size()))], it.value());
        for (auto it = t.paragraphTabs.cbegin(); it != t.paragraphTabs.cend(); ++it)
            projected.paragraphTabs.insert(boundary[std::clamp(it.key(), 0, int(t.text.size()))], it.value());
        const int projectedStart = boundary[std::clamp(storyStart, 0, int(t.text.size()))];
        auto result = layoutUncached(projected, path, projectedStart, wrapObstacles);
        if (result.overflow && result.consumed > projectedStart && result.consumed < source.size()) {
            const int cut = boundary[source[result.consumed]];
            if (cut < result.consumed) {
                // A continuation frame cannot resume halfway through an
                // expanded scalar. Leave that entire scalar for the next
                // frame instead of dropping or repeating a displayed half.
                projected.text.truncate(cut);
                for (int i = projected.runs.size() - 1; i >= 0; --i) {
                    auto &run = projected.runs[i];
                    if (run.start >= cut) projected.runs.removeAt(i);
                    else run.length = std::min(run.length, cut - run.start);
                }
                result = layoutUncached(projected, path, std::min(projectedStart, cut), wrapObstacles);
                result.overflow = true; result.consumed = cut;
            }
        }
        const auto startAt = [&](int index) { return source.value(index, int(t.text.size())); };
        const auto endAt = [&](int index) {
            return int(std::lower_bound(boundary.cbegin(), boundary.cend(), index) - boundary.cbegin());
        };
        for (auto &line : result.lines) {
            if (line.sourceIndices.isEmpty())
                for (int i = 0; i < line.text.size(); ++i) line.sourceIndices << line.start + i;
            for (int &index : line.sourceIndices) index = startAt(index);
            const int end = line.end < 0 ? line.start + line.text.size() : line.end;
            line.start = startAt(line.start); line.end = endAt(end);
        }
        for (auto &glyph : result.glyphs) if (glyph.index >= 0) glyph.index = startAt(glyph.index);
        result.consumed = endAt(result.consumed);
        return result;
    }
    // Collect the font's glyph runs and the decorations beside the outline;
    // text on a path and vertical text are placed glyph by glyph and stay
    // outlines only.
    QPainterPath decorations; QList<TextPiece> decorationPieces; QList<TextGlyphRunPiece> runs; bool embeddable = t.kind != TextData::OnPath && !t.vertical;
    const RunCollector previous = g_collect;
    g_collect = RunCollector{&decorations, embeddable ? &runs : nullptr, &embeddable, &decorationPieces};
    TextLayoutResult r = layoutUncachedInner(t, path, storyStart, wrapObstacles);
    g_collect = previous;
    if (!r.unsupportedReason.isEmpty()) return r;
    r.decorations = decorations;
    r.decorationPieces = decorationPieces;
    if (t.kind!=TextData::OnPath && !t.vertical && (t.scaleX!=100 || t.scaleY!=100)) {
        const QPointF origin=t.kind==TextData::Area ? t.box.topLeft() : t.pos;
        QTransform scale; scale.translate(origin.x(),origin.y()); scale.scale(t.scaleX/100.,t.scaleY/100.); scale.translate(-origin.x(),-origin.y());
        // The combined outline was scaled during layout. Formatted stories
        // paint their individual pieces and PDF exports draw font runs;
        // both must receive exactly that same transform.
        for (auto &piece:r.pieces) piece.path=scale.map(piece.path);
        for (auto &glyph:r.glyphs) { glyph.box=scale.mapRect(glyph.box); glyph.origin=scale.map(glyph.origin); }
        r.decorations=scale.map(r.decorations);
        for (auto &piece:r.decorationPieces) piece.path=scale.map(piece.path);
        r.glyphTransform=scale;
    }
    r.embeddable = embeddable && !runs.isEmpty();
    if (r.embeddable) r.glyphRuns = runs;
    return r;
}
static TextLayoutResult layoutUncachedInner(const TextData &t, const QPainterPath *path, int storyStart, const QList<QPainterPath> &wrapObstacles) {
    using namespace TextLayout;
    TextLayoutResult r;
    const QFont f = t.font();
    const QFontMetricsF fm(f);
    r.ascent = fm.ascent();
    r.descent = fm.descent();
    r.lineHeight = lineHeightFor(t);
    if (t.usesReferencePointLayout()) {
        auto reference = t.font(); reference.setPixelSize(characterScaleReferenceEm);
        const QFontMetricsF metrics(reference);
        r.ascent = metrics.ascent() * t.size / characterScaleReferenceEm;
        r.descent = metrics.descent() * t.size / characterScaleReferenceEm;
    }
    const QString whole = displayText(t);
    storyStart = std::clamp(storyStart, 0, int(whole.size()));
    const QString story = whole.mid(storyStart);
    r.consumed = whole.size();
    QPainterPath out;

    if (t.kind == TextData::OnPath) {
        // Shape the complete line before bending its clusters. Isolated
        // character shaping loses kerning, ligatures and contextual forms;
        // spacing already belongs to the shaped positions and is applied once.
        const qreal len = path ? path->length() : 0;
        if (path && len > 0 && !story.isEmpty()) {
            const QString flat = QString(story).replace(QLatin1Char('\n'), QLatin1Char(' ')).replace(QLatin1Char('\t'), QLatin1Char(' '));
            // QFont sizes are whole pixels. A fractional size of one story
            // is shaped at the reference em and scaled back down.
            bool fractional = t.size != std::round(t.size) && std::isfinite(t.size) && t.size > 0;
            for (int i=0;i<flat.size() && fractional;++i) fractional=characterFontSize(t,storyStart+i)==t.size;
            const qreal unit = fractional ? t.size/characterScaleReferenceEm : 1;
            const TextData reference = fractional ? referenceCharacterData(t,storyStart,flat,t.size,1) : TextData();
            QTextLayout shaped(flat, fractional ? reference.font() : f);
            QTextOption option; option.setWrapMode(QTextOption::NoWrap);
            option.setTextDirection(t.direction == QLatin1String("rtl") ? Qt::RightToLeft : t.direction == QLatin1String("ltr") ? Qt::LeftToRight : Qt::LayoutDirectionAuto);
            shaped.setTextOption(option); shaped.setFormats(fractional ? formatRanges(reference,0,flat.size()) : formatRanges(t,storyStart,flat.size()));
            shaped.beginLayout(); QTextLine ql = shaped.createLine(); if (ql.isValid()) ql.setLineWidth(1e7); shaped.endLayout();
            if (!ql.isValid()) return r;
            const auto runs = ql.glyphRuns(-1,-1,QTextLayout::RetrieveGlyphIndexes | QTextLayout::RetrieveGlyphPositions | QTextLayout::RetrieveStringIndexes);
            const bool rtl = std::any_of(runs.cbegin(),runs.cend(),[](const auto &gr){return gr.isRightToLeft();});
            const auto characters = rtl ? glyphCharacters(ql) : QHash<QString,qsizetype>();
            QList<int> grapheme(flat.size(),0);
            QTextBoundaryFinder boundaries(QTextBoundaryFinder::Grapheme,flat);
            for (int i=0,end=boundaries.toNextBoundary();end>=0;i=end,end=boundaries.toNextBoundary())
                for (int j=i;j<end;++j) grapheme[j]=i;
            struct Cluster { QPainterPath outline; qreal left=1e30, right=-1e30; };
            QMap<int,Cluster> clusters;
            for (const auto &gr:runs) {
                const auto ids=gr.glyphIndexes(); const auto positions=gr.positions(); const auto indexes=gr.stringIndexes();
                const QRawFont raw=gr.rawFont(); const auto advances=raw.advancesForGlyphIndexes(ids);
                for (qsizetype i=0;i<ids.size() && i<positions.size() && i<indexes.size();++i) {
                    const qsizetype index=rtl ? characters.value(glyphKey(gr,i),indexes[i]) : indexes[i];
                    if (index<0 || index>=flat.size()) continue;
                    auto &cluster=clusters[grapheme[index]];
                    const QPointF at=positions[i]-QPointF(0,ql.y()+ql.ascent());
                    QPainterPath glyph=raw.pathForGlyph(ids[i]); glyph.translate(at);
                    cluster.outline.addPath(unit!=1 ? QTransform::fromScale(unit,unit).map(glyph) : glyph);
                    cluster.left=std::min(cluster.left,at.x()*unit);
                    cluster.right=std::max(cluster.right,(at.x()+advances.value(i).x())*unit);
                }
            }
            const qreal horizontal=t.scaleX/100., vertical=t.scaleY/100.;
            const qreal total=(t.hasRuns() ? ql.naturalTextWidth() : ql.horizontalAdvance())*unit*horizontal;
            // Path spacing measures the text along a line raised above the
            // baseline: distance u = s + d (θ(s) − θ(0)) for path length s
            // and tangent angle θ. Without it, u is the path length itself.
            const qreal raise=t.pathSpacing*vertical;
            QList<qreal> lengths, distances;
            if (raise!=0) {
                const int count=std::clamp(int(std::ceil(len)),64,4096);
                QPointF previous=path->pointAtPercent(0); qreal previousAngle=0, distance=0;
                lengths << 0; distances << 0;
                for (int k=1;k<=count;++k) {
                    const qreal s=len*k/count;
                    const QPointF point=path->pointAtPercent(path->percentAtLength(s));
                    const qreal angle=std::atan2(point.y()-previous.y(),point.x()-previous.x());
                    qreal turn=k>1 ? angle-previousAngle : 0;
                    while (turn>M_PI) turn-=2*M_PI;
                    while (turn<-M_PI) turn+=2*M_PI;
                    // The raised line folds back where the path turns tighter
                    // than the raise; there the text keeps a small advance.
                    const qreal step=QLineF(previous,point).length();
                    distance+=std::max(step+raise*turn,step*.05);
                    lengths << s; distances << distance;
                    previous=point; previousAngle=angle;
                }
            }
            const auto interpolate=[](const QList<qreal> &from,const QList<qreal> &to,qreal value) {
                const auto at=std::lower_bound(from.cbegin(),from.cend(),value);
                if (at==from.cbegin()) return to.first();
                if (at==from.cend()) return to.last();
                const qsizetype i=at-from.cbegin();
                const qreal span=from[i]-from[i-1];
                return span>0 ? to[i-1]+(to[i]-to[i-1])*(value-from[i-1])/span : to[i];
            };
            const auto pathLength=[&](qreal distance) {
                if (lengths.isEmpty()) return distance;
                if (distance<0 || distance>distances.last()) return distance<0 ? distance : len+distance-distances.last();
                return interpolate(distances,lengths,distance);
            };
            qreal offset=std::clamp<qreal>(t.startOffset,0,1)*len;
            if (!lengths.isEmpty()) offset=interpolate(lengths,distances,offset);
            if (t.anchor==QLatin1String("middle")) offset-=total/2;
            else if (t.anchor==QLatin1String("end")) offset-=total;
            TextLine line; line.start=storyStart; line.origin=t.pos; line.text=flat; line.width=total; line.end=whole.size();
            for (auto it=clusters.cbegin();it!=clusters.cend();++it) {
                const int index=it.key(), end=std::next(it)==clusters.cend() ? flat.size() : std::next(it).key();
                const auto &cluster=it.value(); const qreal center=(cluster.left+cluster.right)/2;
                const qreal mid=pathLength(offset+center*horizontal);
                if (mid<0 || mid>len) { r.overflow=true; continue; }
                const QPointF pt=path->pointAtPercent(path->percentAtLength(mid));
                const QPointF a=path->pointAtPercent(path->percentAtLength(std::max<qreal>(mid-.5,0)));
                const QPointF b=path->pointAtPercent(path->percentAtLength(std::min<qreal>(mid+.5,len)));
                const qreal angle=qRadiansToDegrees(std::atan2(b.y()-a.y(),b.x()-a.x()));
                const auto props=t.propsAt(storyStart+index);
                QPainterPath glyph=cluster.outline;
                glyph.translate(-center,-t.baselineShift-props.value(QStringLiteral("baselineShift"),0).toDouble());
                QTransform frame; frame.translate(pt.x(),pt.y()); frame.rotate(angle);
                QTransform m; m.scale(horizontal,vertical); m*=frame;
                if (hasTouch(props)) m=touchTransform(props,QPointF())*m;
                glyph=m.map(glyph);
                // Keep floating-point noise from changing Skia's curve AA
                // when the same outline moves between compositing tiles.
                // This is far below the font's design coordinate precision;
                // the editable baseline and shaped positions remain exact.
                constexpr qreal outlineGrid=65536;
                for (int i=0;i<glyph.elementCount();++i) {
                    const auto point=glyph.elementAt(i);
                    glyph.setElementPositionAt(i,std::round(point.x*outlineGrid)/outlineGrid,std::round(point.y*outlineGrid)/outlineGrid);
                }
                r.glyphs << TextGlyph{storyStart+index,glyph.controlPointRect(),pt,frame,flat.mid(index,end-index)};
                out.addPath(glyph);
                if (t.hasRuns()) {
                    TextPiece piece; piece.path=glyph;
                    if (props.contains(QStringLiteral("fill"))) piece.color=QColor(props.value(QStringLiteral("fill")).toString());
                    piece.pdfSource=props.value(QStringLiteral("fillSource")).toString();
                    r.pieces << piece;
                }
            }
            struct Band { qreal left, right, shift, thickness; QColor color; QString source; };
            QList<Band> bands;
            for (int pos=0;pos<flat.size();) {
                const auto props=t.propsAt(storyStart+pos);
                int end=pos+1; while (end<flat.size() && t.propsAt(storyStart+end)==props) ++end;
                const QString decoration=props.value(QStringLiteral("decoration"),t.decoration).toString();
                const qreal lift=t.baselineShift+props.value(QStringLiteral("baselineShift"),0).toDouble();
                const QColor color=props.contains(QStringLiteral("fill")) ? QColor(props.value(QStringLiteral("fill")).toString()) : QColor();
                const QString source=props.value(QStringLiteral("fillSource")).toString();
                if (decoration.contains(QLatin1String("underline")) || decoration.contains(QLatin1String("line-through")))
                    for (const auto &gr:ql.glyphRuns(pos,end-pos)) {
                        const QRawFont raw=gr.rawFont(); const QRectF bounds=gr.boundingRect();
                        const qreal thickness=std::max<qreal>(raw.lineThickness()*unit,.5)*std::abs(vertical);
                        if (decoration.contains(QLatin1String("underline"))) bands << Band{bounds.left()*unit,bounds.right()*unit,(raw.underlinePosition()*unit-lift)*vertical,thickness,color,source};
                        if (decoration.contains(QLatin1String("line-through"))) bands << Band{bounds.left()*unit,bounds.right()*unit,(-raw.xHeight()*unit/2-lift)*vertical,thickness,color,source};
                    }
                pos=end;
            }
            // Script shaping can split one visual span into several glyph
            // runs. Join touching bands with identical ink and metrics.
            std::sort(bands.begin(),bands.end(),[](const Band &a,const Band &b) {
                if (a.shift!=b.shift) return a.shift<b.shift;
                if (a.thickness!=b.thickness) return a.thickness<b.thickness;
                if (a.color.isValid()!=b.color.isValid()) return a.color.isValid()<b.color.isValid();
                if (a.color.rgba64()!=b.color.rgba64()) return quint64(a.color.rgba64())<quint64(b.color.rgba64());
                if (a.source!=b.source) return a.source<b.source;
                return a.left<b.left;
            });
            QList<Band> merged;
            for (const Band &band:bands) {
                const bool adjacent=!merged.isEmpty() && std::abs(merged.last().right-band.left)<.001
                    && merged.last().shift==band.shift && merged.last().thickness==band.thickness
                    && merged.last().color==band.color && merged.last().source==band.source;
                if (adjacent) merged.last().right=band.right; else merged << band;
            }
            for (const Band &band:merged) {
                const QPainterPath decoration=pathDecoration(*path,len,pathLength(offset+band.left*horizontal),pathLength(offset+band.right*horizontal),band.shift,band.thickness);
                out.addPath(decoration); collectDecoration(decoration,band.color,band.source);
                if (t.hasRuns() && !decoration.isEmpty()) r.pieces << TextPiece{decoration,band.color,band.source};
            }
            r.lines << line;
        }
        r.outline = out;
        r.bounds = out.controlPointRect();
        return r;
    }

    const bool rtl = t.direction == QLatin1String("rtl");
    const auto baseDirection = [&](QTextOption &opt) { opt.setTextDirection(t.direction == QLatin1String("rtl") ? Qt::RightToLeft : t.direction == QLatin1String("ltr") ? Qt::LeftToRight : Qt::LayoutDirectionAuto); };
    // Under an explicit right-to-left direction, "left" means the start
    // edge, which is the right; "right" the end edge, which is the left.
    if (t.kind == TextData::Area && t.vertical) {
        // Vertical writing in a frame: characters stacked top to bottom,
        // columns from the right edge leftwards, a paragraph starting a new
        // column; the frame is full when the next column would leave it.
        const QRectF box = t.box;
        const qreal step = r.ascent + r.descent + t.letterSpacing;
        const qreal colTop = box.top() + t.indentLeft, colBottom = box.bottom() - t.indentRight;
        qreal x = box.right() - r.lineHeight / 2;
        int storyIndex = 0;
        bool full = false;
        const QStringList paragraphs = whole.split(QLatin1Char('\n'));
        for (int pi = 0; pi < paragraphs.size() && !full; ++pi) {
            const QString para = paragraphs[pi];
            if (storyIndex + para.size() < storyStart) { storyIndex += para.size() + 1; continue; }
            const int offset = std::max(0, storyStart - storyIndex);
            if (x - r.lineHeight / 2 < box.left() - 0.01) { full = true; r.overflow = true; r.consumed = storyIndex + offset; break; }
            int k = 0; int lineStart = offset;
            TextLine line; line.origin = QPointF(x, colTop + r.ascent - t.baselineShift); line.start = storyIndex + offset; line.hardBreak = true;
            QTextBoundaryFinder clusters(QTextBoundaryFinder::Grapheme, para); clusters.setPosition(offset);
            for (int i = offset, end = clusters.toNextBoundary(); end >= 0; i = end, end = clusters.toNextBoundary()) {
                if (colTop + (k + 1) * step > colBottom + 0.01 && k > 0) {
                    // The column is full: close it and start the next to the left.
                    line.text = para.mid(lineStart, i - lineStart); line.width = k * step; line.end = storyIndex + i; r.lines << line;
                    x -= r.lineHeight; k = 0; lineStart = i;
                    if (x - r.lineHeight / 2 < box.left() - 0.01) { full = true; r.overflow = true; r.consumed = storyIndex + i; break; }
                    line = TextLine(); line.origin = QPointF(x, colTop + r.ascent - t.baselineShift); line.start = storyIndex + i; line.hardBreak = false;
                }
                const QString ch = para.mid(i, end - i);
                const auto props = t.propsAt(storyIndex + i); const QFont cf = props.isEmpty() ? f : t.fontFor(props);
                const qreal cw = QFontMetricsF(cf).horizontalAdvance(ch);
                const QPointF origin(x - cw / 2, colTop + r.ascent + k * step);
                QPainterPath glyph; glyph.addText(origin - QPointF(0, t.baselineShift + props.value("baselineShift").toDouble()), cf, ch);
                glyph = TextLayout::touchTransform(props, origin).map(glyph); out.addPath(glyph);
                if (t.hasRuns()) r.pieces << TextPiece{glyph, props.contains("fill") ? QColor(props.value("fill").toString()) : QColor(), props.value("fillSource").toString()};
                r.glyphs << TextGlyph{storyIndex + i, glyph.controlPointRect().united(QRectF(x - cw / 2, colTop + k * step, cw, step)), origin};
                ++k;
            }
            if (full) break;
            line.text = para.mid(lineStart); line.width = k * step; line.end = storyIndex + para.size(); r.lines << line;
            x -= r.lineHeight;
            storyIndex += para.size() + 1;
        }
        if (!full) r.consumed = whole.size();
        r.outline = out;
        r.bounds = out.controlPointRect().united(box);
        return r;
    }
    if (t.kind == TextData::Area) {
        // Multi-column Area Type: subdivide the frame horizontally into `cols`
        // columns separated by `columnGutter`, flowing the story from column to column.
        const int cols = std::clamp(t.columns, 1, 12);
        if (cols > 1) {
            const QRectF box = t.box;
            const qreal gutter = std::max<qreal>(0.0, t.columnGutter);
            const qreal colW = std::max<qreal>(1.0, (box.width() - gutter * (cols - 1)) / cols);
            int curStart = storyStart;
            bool overflow = false;
            for (int c = 0; c < cols && curStart <= whole.size(); ++c) {
                TextData colT = t;
                colT.columns = 1;
                colT.scaleX = 100;
                colT.scaleY = 100;
                colT.autoSize = t.autoSize && (c == cols - 1);
                colT.box = QRectF(box.left() + c * (colW + gutter), box.top(), colW, box.height());
                const TextLayoutResult colRes = layoutUncachedInner(colT, path, curStart, wrapObstacles);
                if (!colRes.unsupportedReason.isEmpty()) return colRes;
                out.addPath(colRes.outline);
                r.lines.append(colRes.lines);
                r.glyphs.append(colRes.glyphs);
                r.pieces.append(colRes.pieces);
                curStart = colRes.consumed;
                overflow = colRes.overflow;
                if (!overflow) break;
            }
            if (t.scaleX != 100 || t.scaleY != 100) {
                QTransform scale;
                scale.translate(box.left(), box.top());
                scale.scale(t.scaleX / 100.0, t.scaleY / 100.0);
                scale.translate(-box.left(), -box.top());
                out = scale.map(out);
            }
            r.outline = out;
            r.bounds = out.controlPointRect().united(box);
            r.consumed = curStart;
            r.overflow = overflow;
            return r;
        }
        // Each paragraph wraps into the frame's width; lines stack from the
        // top until the frame is full.
        const QRectF box = t.box;
        const qreal firstBaseline=firstBaselineFor(QRawFont::fromFont(f),t.firstBaselineMode,r.lineHeight);
        const qreal baselineOffset=std::max(firstBaseline,t.firstBaselineMin);
        qreal y = box.top() + baselineOffset, previousAfter = 0;
        const bool measureTop = t.leadingType == 0 || std::any_of(t.paragraphStyles.cbegin(), t.paragraphStyles.cend(),
            [](const auto &style) { return style.leadingType == 0; })
            || std::any_of(t.paragraphStyleBindings.cbegin(), t.paragraphStyleBindings.cend(), [](const auto &binding) { return binding.effective().layout.leadingType == 0; });
        LineLeadingMetrics previousMetrics;
        int storyIndex = 0;
        bool full = false;
        const QStringList paragraphs = whole.split(QLatin1Char('\n'));
        for (int pi = 0; pi < paragraphs.size() && !full; ++pi) {
            const QString rawPara = paragraphs[pi];
            if (storyIndex + rawPara.size() < storyStart) { storyIndex += rawPara.size() + 1; continue; }
            const int offset = std::max(0, storyStart - storyIndex);
            TextData paragraphData = t; paragraphData.tabs = t.tabsAt(storyIndex);
            const auto paragraphStyle = t.paragraphStyleAt(storyIndex);
            const QString paragraphAlign = rtl && paragraphStyle.align == QLatin1String("left") ? QStringLiteral("right")
                : rtl && paragraphStyle.align == QLatin1String("right") ? QStringLiteral("left") : paragraphStyle.align;
            const qreal inner = std::max<qreal>(box.width() - paragraphStyle.indentLeft - paragraphStyle.indentRight, 1);
            QSet<int> breaks;
            if (t.hyphenate) {
                static const QRegularExpression words(QStringLiteral("[\\p{L}\\p{M}\\p{N}\\x{00ad}'’−–-]+"));
                auto matches = words.globalMatch(rawPara);
                while (matches.hasNext()) {
                    const auto match = matches.next();
                    for (int at : Hyphenation::breaks(match.captured(), t.language)) breaks.insert(match.capturedStart() + at);
                }
            }
            QString para;
            QList<int> source, boundary{offset};
            for (int i = offset; i < rawPara.size(); ++i) {
                if (i > offset && breaks.contains(i)) { para += kSoftHyphen; source << i - 1; boundary << i; }
                para += rawPara[i]; source << i; boundary << i + 1;
            }
            auto rawIndex = [&](int idx) { return boundary[std::clamp(idx, 0, int(para.size()))]; };
            const qreal paragraphY = y;
            const auto precedingMetrics = previousMetrics;
            const int firstLine = r.lines.size(), firstGlyph = r.glyphs.size(), firstPiece = r.pieces.size();
            const QPainterPath preceding = para.contains(kSoftHyphen) ? out : QPainterPath();
            bool retry;
            do {
                retry = false;
                TextData prepared = mappedText(paragraphData, source, storyIndex);
                QTextLayout tl(para, f);
                QTextOption opt; opt.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
                baseDirection(opt);
                if (t.hasRuns() && paragraphStyle.align == QLatin1String("justify")) opt.setAlignment(Qt::AlignJustify);
                opt.setTabStopDistance(std::max<qreal>(1, t.size) * 4);
                if (!paragraphData.tabs.isEmpty()) opt.setTabs(qtTabs(paragraphData));
                tl.setTextOption(opt);
                if (t.hasRuns()) tl.setFormats(formatRanges(prepared, 0, para.size()));
                tl.beginLayout();
                bool firstOfPara = offset == 0;
                while (true) {
                    QTextLine ql = tl.createLine();
                    if (!ql.isValid()) break;
                    const qreal firstExtra = firstOfPara ? paragraphStyle.indentFirst : 0;
                    qreal lineLeft = box.left() + paragraphStyle.indentLeft + firstExtra;
                    qreal width = std::max<qreal>(inner - firstExtra, 1);

                    // Text Wrap: find the widest obstacle-free horizontal segment for this line's vertical band.
                    if (!wrapObstacles.isEmpty()) {
                        const qreal bandStep = std::max<qreal>(r.lineHeight, 4.0);
                        const qreal minSpan = std::min(width, std::max<qreal>(t.size * 1.4, 14.0));
                        qreal probeY = y;
                        if (!r.lines.isEmpty()) {
                            probeY += r.lineHeight;
                            if (firstOfPara) probeY += previousAfter + paragraphStyle.spaceBefore;
                        }
                        bool foundSpan = false;
                        int guardBands = 0;
                        while ((t.autoSize || probeY <= box.bottom() + 0.01) && guardBands++ < 256) {
                            const QRectF band(lineLeft, probeY - r.ascent, width, r.ascent + r.descent);
                            QPainterPath bandPath;
                            bandPath.addRect(band);
                            QList<QPair<qreal, qreal>> blocked;
                            for (const QPainterPath &obs : wrapObstacles) {
                                if (!obs.controlPointRect().intersects(band)) continue;
                                const QPainterPath hit = bandPath.intersected(obs);
                                if (hit.isEmpty()) continue;
                                const QRectF hr = hit.boundingRect();
                                if (hr.width() > 0.5) blocked << QPair<qreal, qreal>(hr.left(), hr.right());
                            }
                            if (blocked.isEmpty()) {
                                foundSpan = true;
                                break;
                            }
                            std::sort(blocked.begin(), blocked.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
                            QList<QPair<qreal, qreal>> merged;
                            for (const auto &iv : blocked) {
                                if (merged.isEmpty() || iv.first > merged.last().second) merged << iv;
                                else merged.last().second = std::max(merged.last().second, iv.second);
                            }
                            qreal bestL = lineLeft, bestW = 0;
                            qreal curX = lineLeft;
                            const qreal maxX = lineLeft + width;
                            for (const auto &iv : merged) {
                                const qreal segR = std::min(maxX, iv.first);
                                if (segR - curX > bestW) { bestL = curX; bestW = segR - curX; }
                                curX = std::max(curX, iv.second);
                            }
                            if (maxX - curX > bestW) { bestL = curX; bestW = maxX - curX; }
                            if (bestW >= minSpan) {
                                lineLeft = bestL;
                                width = bestW;
                                foundSpan = true;
                                break;
                            }
                            probeY += bandStep;
                            if (r.lines.isEmpty()) y = probeY;
                            else y += bandStep;
                        }
                        if (!foundSpan) {
                            full = true; r.overflow = true; r.consumed = storyIndex + rawIndex(ql.textStart());
                            break;
                        }
                    }

                    ql.setLineWidth(width);
                    // Emergency wrapping can put a discretionary marker alone on
                    // the next line when even the preceding syllable + '-' is too
                    // wide. Remove that display-only opportunity and lay out the
                    // paragraph again; never paint an orphan hyphen or blank line.
                    if (ql.textStart() < para.size() && para[ql.textStart()] == kSoftHyphen) {
                        const int at = ql.textStart();
                        para.remove(at, 1); source.removeAt(at); boundary.removeAt(at);
                        retry = true; break;
                    }
                    const int lineStart = storyIndex + rawIndex(ql.textStart());
                    int lineEnd = storyIndex + rawIndex(ql.textStart() + ql.textLength());
                    if (lineEnd > lineStart && whole.at(lineEnd - 1) == QChar(0x2028)) --lineEnd;
                    const auto metrics = lineLeadingMetrics(t, lineStart, lineEnd - lineStart, measureTop);
                    const qreal incoming = metrics.leading;
                    const auto lineStyle = t.paragraphStyleAt(lineStart);
                    if (!r.lines.isEmpty()) {
                        y += lineStyle.leadingType == 0 ? previousMetrics.leading + metrics.emTop - previousMetrics.emTop : incoming;
                        if (firstOfPara) y += previousAfter + paragraphStyle.spaceBefore;
                    }
                    else if (t.hasRuns()) {
                        const auto fonts = ql.glyphRuns();
                        qreal first = fonts.isEmpty() ? firstBaseline : 0;
                        for (const auto &run : fonts) first = std::max(first, firstBaselineFor(run.rawFont(), t.firstBaselineMode, incoming));
                        y = paragraphY + std::max(first, t.firstBaselineMin) - baselineOffset;
                    }
                    // Area frames admit a line by its baseline, not the font's
                    // global descent. A short frame keeps both
                    // capitals and descenders even when ink extends below it.
                    if (!t.autoSize && y > box.bottom() + 0.01) { full = true; r.overflow = true; r.consumed = storyIndex + rawIndex(ql.textStart()); break; }
                    const QString text = drawn(para, ql.textStart(), ql.textLength());
                    const bool tabbed = text.contains(QLatin1Char('\t'));
                    const bool last = ql.textStart() + ql.textLength() >= para.size();
                    const bool justify = paragraphStyle.align == QLatin1String("justify") && !last && !tabbed;
                    TextLine line; line.text = text;
                    line.start = storyIndex + rawIndex(ql.textStart()); line.hardBreak = firstOfPara;
                    line.end = storyIndex + rawIndex(ql.textStart() + ql.textLength());
                    for (int i = ql.textStart(); i < ql.textStart() + ql.textLength(); ++i)
                        if (para[i] != kSoftHyphen && para[i] != QChar(0x2028)) line.sourceIndices << storyIndex + source[i];
                    line.discretionaryHyphen = ql.textLength() > 0 && !last && para[ql.textStart() + ql.textLength() - 1] == kSoftHyphen;
                    while (line.sourceIndices.size() > text.size() - (line.discretionaryHyphen ? 1 : 0)) line.sourceIndices.removeLast();
                    if (line.discretionaryHyphen) line.sourceIndices << storyIndex + source[ql.textStart() + ql.textLength() - 1];
                    const TextData drawnData = mappedText(paragraphData, line.sourceIndices, 0);
                    qreal tabbedWidth = 0;
                    if (tabbed) measuredTabs(text, drawnData, f, fm, 0, &tabbedWidth);
                    const qreal w = tabbed ? tabbedWidth : t.hasRuns() ? ql.naturalTextWidth() : fm.horizontalAdvance(text);
                    const qreal left = lineLeft;
                    qreal x = left;
                    if (paragraphAlign == QLatin1String("center")) x = left + (width - w) / 2;
                    else if (paragraphAlign == QLatin1String("right")) x = left + width - w;
                    line.origin = QPointF(x, y - t.baselineShift); line.width = justify ? width : w;
                    r.lines << line;
                    const int glyphStart = r.glyphs.size();
                    if (tabbed) {
                        if (t.hasRuns()) {
                            addRunTabbedLine(r, out, f, fm, drawnData, text, line.origin, 0, 0);
                        } else addPlainTabbedLine(r, out, f, fm, drawnData, text, line.origin, 0);
                    }
                    else if (t.hasRuns()) addGlyphPieces(r, out, ql, tl, prepared, 0, QPointF(justify ? left : x, y - t.baselineShift) - QPointF(ql.x(), ql.y() + ql.ascent()));
                    else { addLine(out, f, fm, t, text, line.origin, width, justify); addPlainGlyphs(r, f, fm, text, line.origin, width, justify, 0); }
                    for (int i = glyphStart; i < r.glyphs.size(); ++i) {
                        const int index = r.glyphs[i].index;
                        r.glyphs[i].index = !tabbed && t.hasRuns() ? storyIndex + source.value(index, rawPara.size()) : line.sourceIndices.value(index, line.start);
                    }
                    previousMetrics = metrics;
                    firstOfPara = false;
                }
                tl.endLayout();
                if (retry) {
                    r.lines.resize(firstLine); r.glyphs.resize(firstGlyph); r.pieces.resize(firstPiece);
                    out = preceding; y = paragraphY; previousMetrics = precedingMetrics;
                }
            } while (retry);
            if (!full && para.isEmpty() && r.lines.size() == firstLine) {
                const auto metrics = lineLeadingMetrics(t, storyIndex + offset, 0, measureTop);
                if (!r.lines.isEmpty()) {
                    y += paragraphStyle.leadingType == 0 ? previousMetrics.leading + metrics.emTop - previousMetrics.emTop : metrics.leading;
                    y += previousAfter + paragraphStyle.spaceBefore;
                }
                if (!t.autoSize && y > box.bottom() + 0.01) { full = true; r.overflow = true; r.consumed = storyIndex + offset; }
                else {
                    TextLine line;
                    line.start = line.end = storyIndex + offset; line.hardBreak = offset == 0;
                    line.origin = QPointF(box.left() + paragraphStyle.indentLeft + (line.hardBreak ? paragraphStyle.indentFirst : 0), y - t.baselineShift);
                    r.lines << line; previousMetrics = metrics;
                }
            }
            previousAfter = paragraphStyle.spaceAfter;
            storyIndex += rawPara.size() + 1;
        }
        QTransform scale;
        if (t.scaleX != 100 || t.scaleY != 100) { scale.translate(box.left(), box.top()); scale.scale(t.scaleX / 100.0, t.scaleY / 100.0); scale.translate(-box.left(), -box.top()); out = scale.map(out); }
        r.outline = out;
        r.bounds = out.controlPointRect().united(box);
        return r;
    }

    // Hard and soft breaks both start lines; only a hard break starts a paragraph.
    const QStringList lines = QString(story).replace(QChar(0x2028), QLatin1Char('\n')).split(QLatin1Char('\n'));
    int storyIndex = 0;
    if (t.vertical) {
        // Columns right to left, glyphs stacked top to bottom, upright.
        const qreal step = r.ascent + r.descent + t.letterSpacing;
        for (int i = 0; i < lines.size(); ++i) {
            const QString &text = lines[i];
            const qreal x = t.pos.x() - i * r.lineHeight;
            QList<int> boundaries{0}; QTextBoundaryFinder clusters(QTextBoundaryFinder::Grapheme, text);
            for (int end = clusters.toNextBoundary(); end >= 0; end = clusters.toNextBoundary()) boundaries << end;
            const qreal colHeight = (boundaries.size() - 1) * step;
            qreal y0 = t.pos.y();
            if (t.anchor == QLatin1String("middle")) y0 -= colHeight / 2;
            else if (t.anchor == QLatin1String("end")) y0 -= colHeight;
            TextLine line; line.text = text; line.origin = QPointF(x, y0 + r.ascent - t.baselineShift); line.width = colHeight; line.start = storyIndex; line.hardBreak = true;
            r.lines << line;
            for (int k = 0; k + 1 < boundaries.size(); ++k) {
                const int index = storyStart + storyIndex + boundaries[k];
                const QString ch = text.mid(boundaries[k], boundaries[k + 1] - boundaries[k]);
                const auto props = t.propsAt(index); const QFont cf = props.isEmpty() ? f : t.fontFor(props);
                const qreal cw = QFontMetricsF(cf).horizontalAdvance(ch);
                const QPointF origin(x - cw / 2, y0 + r.ascent + k * step);
                QPainterPath glyph; glyph.addText(origin - QPointF(0, t.baselineShift + props.value("baselineShift").toDouble()), cf, ch);
                glyph = TextLayout::touchTransform(props, origin).map(glyph); out.addPath(glyph);
                if (t.hasRuns()) r.pieces << TextPiece{glyph, props.contains("fill") ? QColor(props.value("fill").toString()) : QColor(), props.value("fillSource").toString()};
                r.glyphs << TextGlyph{index, glyph.controlPointRect().united(QRectF(x - cw / 2, y0 + k * step, cw, step)), origin};
            }
            storyIndex += text.size() + 1;
        }
        r.outline = out;
        r.bounds = out.controlPointRect();
        return r;
    }
    qreal baseline = t.pos.y();
    const bool measureTop = t.leadingType == 0 || std::any_of(t.paragraphStyles.cbegin(), t.paragraphStyles.cend(),
        [](const auto &style) { return style.leadingType == 0; })
        || std::any_of(t.paragraphStyleBindings.cbegin(), t.paragraphStyleBindings.cend(), [](const auto &binding) { return binding.effective().layout.leadingType == 0; });
    LineLeadingMetrics previousMetrics;
    TextParagraphStyle previousParagraph = t.paragraphStyleAt(storyStart);
    for (int i = 0; i < lines.size(); ++i) {
        const QString &text = lines[i];
        const int start = storyStart + storyIndex;
        const bool hard = start == 0 || t.text.at(start - 1) == QLatin1Char('\n');
        const auto paragraph = t.paragraphStyleAt(start);
        const auto metrics = lineLeadingMetrics(t, start, text.size(), measureTop);
        if (i > 0) {
            baseline += paragraph.leadingType == 0 ? previousMetrics.leading + metrics.emTop - previousMetrics.emTop : metrics.leading;
            if (hard) baseline += previousParagraph.spaceAfter + paragraph.spaceBefore;
        }
        const qreal firstIndent = hard ? paragraph.indentFirst : 0;
        auto lineX = [&](qreal width) {
            // Point paragraphs have an anchor, rather than a finite frame.
            // First-line indent shifts each anchor in full. Left/right
            // indents affect only their corresponding anchored alignment.
            if (paragraph.align == QLatin1String("center")) return t.pos.x() + firstIndent - width / 2;
            if (paragraph.align == QLatin1String("right")) return t.pos.x() + firstIndent - paragraph.indentRight - width;
            return t.pos.x() + firstIndent + paragraph.indentLeft;
        };
        auto appendLine = [&](qreal width) {
            TextLine line;
            line.text = text; line.origin = QPointF(lineX(width), baseline - t.baselineShift);
            line.width = width; line.start = start; line.end = start + text.size(); line.hardBreak = hard;
            r.lines << line;
            return line;
        };
        if (text.isEmpty()) appendLine(0);
        else if (t.usesReferencePointLayout()) {
            auto scaled = characterScaleLine(t, text, start);
            if (!scaled.geometry.unsupportedReason.isEmpty()) {
                TextLayoutResult refused; refused.unsupportedReason = scaled.geometry.unsupportedReason; return refused;
            }
            const auto line = appendLine(scaled.width);
            placeCharacterScaleLine(r, out, scaled, line.origin);
        }
        else if (text.contains(QLatin1Char('\t'))) {
            qreal width = 0;
            TextData paragraphData = t; paragraphData.tabs = t.tabsAt(start);
            measuredTabs(text, paragraphData, f, fm, start, &width);
            const auto line = appendLine(width);
            if (t.hasRuns()) addRunTabbedLine(r, out, f, fm, paragraphData, text, line.origin, start, 0);
            else addPlainTabbedLine(r, out, f, fm, paragraphData, text, line.origin, start);
        } else if (t.hasRuns() || !t.svgPositions.isEmpty()) {
            QTextLayout tl(text, f);
            QTextOption opt; opt.setWrapMode(QTextOption::NoWrap);
            baseDirection(opt);
            tl.setTextOption(opt); tl.setFormats(formatRanges(t, start, text.size()));
            tl.beginLayout();
            QTextLine ql = tl.createLine();
            if (ql.isValid()) {
                ql.setLineWidth(1e7);
                const auto line = appendLine(ql.naturalTextWidth());
                addGlyphPieces(r, out, ql, tl, t, start, line.origin - QPointF(ql.x(), ql.y() + ql.ascent()));
            }
            tl.endLayout();
        } else {
            const qreal width = fm.horizontalAdvance(text);
            const auto line = appendLine(width);
            addLine(out, f, fm, t, text, line.origin, width, false);
            addPlainGlyphs(r, f, fm, text, line.origin, width, false, start);
        }
        previousParagraph = paragraph; previousMetrics = metrics;
        storyIndex += text.size() + 1;
    }
    if (t.scaleX != 100 || t.scaleY != 100) {
        QTransform scale; scale.translate(t.pos.x(), t.pos.y()); scale.scale(t.scaleX / 100.0, t.scaleY / 100.0); scale.translate(-t.pos.x(), -t.pos.y());
        out = scale.map(out);
    }
    r.outline = out;
    r.bounds = out.controlPointRect();
    return r;
}

namespace {
std::atomic<quint64> fontEpoch{0};
QByteArray layoutKey(const TextData &t, const QPainterPath *path, int start, const QList<QPainterPath> &wrapObstacles) {
    // Binary, length-delimited values preserve every qreal bit and cannot
    // collide when a story or family contains a separator character.
    QByteArray key;
    QDataStream out(&key, QIODevice::WriteOnly);
    out << t.embeddedFonts.size();
    for(auto it=t.embeddedFonts.cbegin();it!=t.embeddedFonts.cend();++it)out << it.key() << (*it ? (*it)->fingerprint() : QByteArray());
    out << start << int(t.kind) << t.text << t.family << t.size << t.weight << t.italic
        << t.anchor << t.pos << t.svgPositions << t.letterSpacing << t.box << t.pathRef << t.startOffset << t.pathSpacing
        << t.lineHeight << t.wordSpacing << t.baselineShift << t.scaleX << t.scaleY
        << t.characterScaleX << t.characterScaleY << t.pointLayoutVersion
        << t.firstBaselineMode << t.firstBaselineMin
        << t.align << t.decoration << t.transformCase << t.language << t.features << t.axes
        << t.indentLeft << t.indentRight << t.indentFirst << t.spaceBefore << t.spaceAfter
        << t.hyphenate << t.vertical << t.columns << t.columnGutter << t.autoSize << t.linkNext << t.linkPrev << t.direction;
    auto tabs = [&](const QList<TabStop> &values) {
        out << values.size();
        for (const auto &tab : values) out << tab.pos << tab.align << tab.leader;
    };
    tabs(t.tabs); out << t.paragraphTabs.size();
    for (auto it=t.paragraphTabs.cbegin(); it!=t.paragraphTabs.cend(); ++it) { out << it.key(); tabs(it.value()); }
    out << t.autoLeading.has_value(); if (t.autoLeading) out << *t.autoLeading;
    out << t.autoLeadingPercent << t.leadingType << t.terminalProps.has_value();
    if (t.terminalProps) out << *t.terminalProps;
    out << t.paragraphStyles.size();
    for (auto it = t.paragraphStyles.cbegin(); it != t.paragraphStyles.cend(); ++it) out << it.key() << it.value().toMap();
    // Geometry follows effective values, so aliases and equal-to-base local
    // overrides do not evict the layout cache.
    out << t.paragraphStyleBindings.size();
    for (auto it = t.paragraphStyleBindings.cbegin(); it != t.paragraphStyleBindings.cend(); ++it)
        out << it.key() << ParagraphStyles::complete(it->effective()).toMap();
    out << t.runs.size();
    for (const auto &run : t.runs) out << run.start << run.length << run.props;
    out << bool(path); if (path) out << *path;
    out << wrapObstacles.size();
    for (const QPainterPath &obs : wrapObstacles) out << obs;
    return key;
}
}
void TextLayout::clearCache() { ++fontEpoch; }
TextLayoutResult TextLayout::layout(const TextData &t, const QPainterPath *path, int storyStart, const QList<QPainterPath> &wrapObstacles) {
    static std::once_flag connected;
    if (qGuiApp) std::call_once(connected, [] {
        QObject::connect(qGuiApp, &QGuiApplication::fontDatabaseChanged, qGuiApp, [] { clearCache(); }, Qt::DirectConnection);
        QObject::connect(qGuiApp, &QGuiApplication::fontChanged, qGuiApp, [](const QFont &) { clearCache(); }, Qt::DirectConnection);
    });
    // Export workers and the render thread each own their cache; font changes
    // invalidate them all without sharing mutable Qt font/layout objects.
    static thread_local QCache<QByteArray, TextLayoutResult> cache(32 * 1024);
    static thread_local quint64 epoch = 0;
    const auto current = fontEpoch.load();
    if (current != epoch) { cache.clear(); epoch = current; }
    const auto key = layoutKey(t, path, storyStart, wrapObstacles);
    if (auto *hit = cache.object(key)) return *hit;
    auto result = layoutUncached(t, path, storyStart, wrapObstacles);
    qsizetype bytes = key.size() + result.outline.elementCount()*sizeof(QPainterPath::Element)
        + result.glyphs.size()*sizeof(TextGlyph) + result.lines.size()*sizeof(TextLine);
    for (const auto &piece : result.pieces) bytes += piece.path.elementCount()*sizeof(QPainterPath::Element);
    for (const auto &line : result.lines) bytes += line.text.size()*2 + line.sourceIndices.size()*sizeof(int);
    if (bytes < 32*1024*1024) cache.insert(key, new TextLayoutResult(result), int(std::max<qsizetype>(1, bytes/1024)));
    return result;
}

QString TextLayout::characterScaleProblem(const TextData &text) {
    if (const auto problem = characterScaleBasicProblem(text); !problem.isEmpty()) return problem;
    if (!text.usesReferencePointLayout()) return {};
    return layout(text).unsupportedReason;
}
