#include "artworkimport.h"
#include "readbudget.h"
#include <QElapsedTimer>
#include <QScopeGuard>
#include "pdfimport.h"
#include "psimport.h"
#include "aiprivate.h"
#include "importverify.h"
#include "svgio.h"
#include "pdfblend.h"
#include "pdfdevicen.h"
#include <QRegularExpression>
#include <QMap>
#include <QFile>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QXmlStreamReader>
#include <QXmlStreamWriter>
#include <cmath>

namespace {
QString remap(QString value, const QString &prefix, bool href) {
    if (href && value.startsWith('#')) return '#' + prefix + value.mid(1);
    static const QRegularExpression url(QStringLiteral("url\\(#([^)]*)\\)"));
    qsizetype at = 0;
    while (true) {
        const auto m = url.match(value, at); if (!m.hasMatch()) break;
        const QString replacement = "url(#" + prefix + m.captured(1) + ')';
        value.replace(m.capturedStart(), m.capturedLength(), replacement);
        at = m.capturedStart() + replacement.size();
    }
    return value;
}
}

namespace {
// `tolerant` reads only the native Illustrator EPS editing section, with
// approximations, and never converts. `verifiable` reports a converted
// result whose native reader stopped and whose native artboard frame is
// proven, so a tolerant read can be compared with it.
QString readArtwork(const QByteArray &data, const QString &title, QString *error, ImportReport *report, bool tolerant, bool *verifiable) {
    if (verifiable) *verifiable = false;
    auto fail = [&](const QString &why) { if (error) *error = why; return QString(); };
    if (error) error->clear();
    if (data.isEmpty() || data.size() > 2048LL*1024*1024) return fail(QStringLiteral("Artwork opening supports files up to 2 GiB."));
    ImportBudget budget;
    PsImport::IllustratorLayout nativeLayout; QRectF printBox; bool recoverLayout=false;
    QString layoutAttributes;
    QStringList pages; QString nativeStopped;   // the dialect reader's reason, recorded after the converter's report replaces it
    if (PdfImport::looksLikePdf(data.left(1024))) {
        if (tolerant) return fail(QStringLiteral("Only Illustrator EPS is read tolerantly here."));
        pages = PdfImport::allPages(data, error, title, report);
    }
    else if (PsImport::looksLikePostScript(data.left(64))) {
        bool partial = false; QString why;
        QByteArray editingTail;
        ImportTiming::mark("EPS container: start");
        const QByteArray program = PsImport::prepare(data, &printBox, &why, &editingTail);
        ImportTiming::mark("EPS container: prepared");
        if (program.isEmpty()) return fail(why);
        try { ImportBudget::checkpoint(); } catch (const std::exception &e) { return fail(QStringLiteral("%1 (reading the PostScript container)").arg(QString::fromUtf8(e.what()))); }
        ImportReport nativeReport;
        QString native;
        {
            // The editing section is read as a trial: a program that
            // exhausts the budget (very large editing data can) is a
            // native refusal, not the end of the open. The converter below
            // keeps the whole allowance.
            ImportBudget trial{ImportBudget::Trial{}};
            try { native = AiPrivate::toSvgEps(editingTail, &nativeStopped, title, report ? &nativeReport : nullptr, &nativeLayout, tolerant); }
            catch (const std::exception &e) { native.clear(); nativeStopped = QString::fromUtf8(e.what()); }
        }
        ImportTiming::mark(native.isEmpty() ? "EPS strict native read: refused" : "EPS strict native read: done");
        if (!native.isEmpty()) { pages.append(native); if (report) *report = nativeReport; }
        else if (tolerant) return fail(nativeStopped);
        try { ImportBudget::checkpoint(); } catch (const std::exception &e) { return fail(QString::fromUtf8(e.what())); }
        // An Illustrator 3–8 file (or one written in that dialect) is read
        // natively first: its layers, gradients and text stay editable. The
        // converter takes over whatever the dialect reader cannot finish.
        if (pages.isEmpty() && nativeStopped.isEmpty() && PsImport::looksLikeIllustrator(program.left(16384))) {
            ImportReport attempt; bool incomplete = false; QString reason; QString svg;
            {
                ImportBudget trial{ImportBudget::Trial{}};
                try { svg = PsImport::toSvgIllustrator(data, &reason, &incomplete, title, report ? &attempt : nullptr); }
                catch (const std::exception &e) { svg.clear(); reason = QString::fromUtf8(e.what()); }
            }
            if (!svg.isEmpty() && !incomplete) { pages.append(svg); if (report) *report = attempt; }
            else nativeStopped = reason.isEmpty() ? QStringLiteral("nothing drawn") : reason;
        }
        const QString gs = QStandardPaths::findExecutable(QStringLiteral("gs"));
        if (!pages.isEmpty()) {
            // read natively above
        } else if (gs.isEmpty()) {
            // A restricted native subset remains usable without the optional
            // converter. Reader limitations can never publish a partial page.
            const QString svg=PsImport::toSvg(program,&why,&partial,title,report);
            if(svg.isEmpty() || partial)return fail(QStringLiteral("This PostScript artwork could not be fully read: %1. Install Ghostscript to open it with the local converter.").arg(why));
            pages.append(svg);
        } else {
            // EPS is an executable language. Use the complete interpreter by
            // default instead of treating a nonempty native drawing as proof
            // that every procset, colour operation and resource was understood.
            QTemporaryDir work;
            if (!work.isValid()) return fail(QStringLiteral("Could not create a temporary folder for PostScript conversion."));
            const QString input = work.filePath(QStringLiteral("artwork.eps")), output = work.filePath(QStringLiteral("artwork.pdf"));
            QFile source(input);
            if (!source.open(QIODevice::WriteOnly) || source.write(program) != program.size())
                return fail(QStringLiteral("Could not write the temporary PostScript artwork."));
            source.close();
            QProcess process;
            process.start(gs, {QStringLiteral("-q"), QStringLiteral("-dSAFER"), QStringLiteral("-dBATCH"),
                QStringLiteral("-dNOPAUSE"), QStringLiteral("-dEPSCrop"), QStringLiteral("-dAutoRotatePages=/None"),
                QStringLiteral("-sDEVICE=pdfwrite"), QStringLiteral("-dTransferFunctionInfo=/Apply"),
                QStringLiteral("-dPreserveOverprintSettings=true"),
                QStringLiteral("-sOutputFile=") + output, QStringLiteral("-f"), input});
            if (!process.waitForStarted(5000)) return fail(QStringLiteral("Could not start Ghostscript: %1").arg(process.errorString()));
            const auto cleanup=qScopeGuard([&]{if(process.state()!=QProcess::NotRunning){process.kill();process.waitForFinished(5000);}});
            QElapsedTimer elapsed;elapsed.start();QByteArray diagnostics;qint64 messages=0;
            while(process.state()!=QProcess::NotRunning) {
                process.waitForFinished(50);
                const auto chunk=process.readAllStandardError()+process.readAllStandardOutput();messages+=chunk.size();
                diagnostics=(diagnostics+chunk.left(2048)).right(2048);
                if(elapsed.elapsed()>240000)return fail(QStringLiteral("PostScript conversion exceeded 4 minutes. The artwork was not opened."));
                if(messages>4*1024*1024 || QFileInfo(output).size()>512LL*1024*1024)
                    return fail(QStringLiteral("PostScript conversion exceeded its output limit. The artwork was not opened."));
                ReadBudget::checkpoint();
            }
            if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
                return fail(QStringLiteral("This PostScript artwork could not be fully read. Ghostscript: %1")
                    .arg(QString::fromLocal8Bit(diagnostics).trimmed()));
            QFile converted(output);
            if (!converted.open(QIODevice::ReadOnly) || converted.size() <= 0 || converted.size() > 512LL*1024*1024)
                return fail(QStringLiteral("PostScript conversion did not produce a PDF within the 512 MiB opening limit."));
            // allPages replaces the partial native report with findings about
            // the conversion actually used. PDF objects remain editable.
            ImportTiming::mark("EPS Ghostscript: converted");
            pages = PdfImport::allPages(converted.readAll(), error, title, report);
            ImportTiming::mark("EPS converted PDF: read");
            if (pages.isEmpty()) { if (error && !error->isEmpty()) *error += QStringLiteral(" (reading the converted artwork)"); return {}; }
            // Illustrator's printable EPS has its own normalized ink canvas.
            // Reattach a validated single native artboard only when private
            // and printable ink extents prove the same unscaled print frame.
            // Never infer this relationship by fitting artwork to an artboard.
            recoverLayout = nativeLayout.valid() && nativeLayout.boardCount==1 && pages.size()==1
                && printBox.left()==0 && printBox.top()==0
                && std::abs(nativeLayout.inkBounds.width()*nativeLayout.scale-printBox.width())<=0.001
                && std::abs(nativeLayout.inkBounds.height()*nativeLayout.scale-printBox.height())<=0.001;
            if (verifiable) *verifiable = recoverLayout && !nativeStopped.isEmpty();
            if (report) {
                report->format = QStringLiteral("PostScript");
                report->add("eps.converted", "changed", 1, "Artwork",
                    "Ghostscript converted the complete PostScript artwork to editable PDF objects. Some original font and editing information may change.");
            }
        }
    } else return fail(QStringLiteral("This AI file has no supported PDF or PostScript artwork. Adobe-only private editing data is not yet supported by the standalone reader."));
    if (pages.isEmpty()) return {};
    if (report && !nativeStopped.isEmpty())
        report->add("ai.native-stopped", "changed", 1, "Artwork", QStringLiteral("The Illustrator artwork was not read natively (%1); the printable artwork was used instead.").arg(nativeStopped.endsWith('.') ? nativeStopped.chopped(1) : nativeStopped));
    if(pages.size()==1) {
        QXmlStreamReader reader(pages.first());reader.readNextStartElement();
        if(reader.attributes().value("https://omavector.app/ns","ai-document")==QLatin1String("1"))
            return pages.first();
    }
    QString body, boards, definitions; QMap<QString, QString> globals, profiles, deviceN; qsizetype profileBytes=0, deviceNBytes=0; qreal x = 0, height = 0;
    for (qsizetype page = 0; page < pages.size(); ++page) {
        const QString prefix = QStringLiteral("page%1_").arg(page + 1);
        QXmlStreamReader r(pages[page]); QString fragment, text;
        QString pageDefs; QXmlStreamWriter bodyWriter(&fragment), defsWriter(&pageDefs);
        int depth = 0, metadataDepth = 0, defsDepth = 0; qreal width = 0, pageHeight = 0;
        while (!r.atEnd()) {
            r.readNext();
            if (r.isStartElement()) {
                if (++depth == 1) {
                    width = r.attributes().value("width").toDouble(); pageHeight = r.attributes().value("height").toDouble();
                    continue;
                }
                if (depth == 2 && r.name() == QLatin1String("metadata")) metadataDepth = depth;
                if (metadataDepth) {
                    if (r.namespaceUri() == QLatin1String("https://omavector.app/ns") && r.name() == QLatin1String("global-color")) {
                        QString entry; QXmlStreamWriter global(&entry); global.writeStartElement("omavector:global-color");
                        for (const auto &a : r.attributes()) global.writeAttribute(a.qualifiedName().toString(), a.value().toString());
                        global.writeEndElement(); globals.insert(r.attributes().value("name").toString(), entry);
                    }
                    continue;
                }
                // Definitions belong at document scope. Keeping them inside
                // each page group leaves clip/gradient references unresolved.
                if (depth == 2 && r.name() == QLatin1String("defs")) { defsDepth = depth; continue; }
                // ICC profile ids are hashes referenced inside native component
                // metadata. Keep them stable across page merging and deduplicate.
                if(defsDepth && r.namespaceUri()==QLatin1String("https://omavector.app/ns") && r.name()==QLatin1String("pdf-space")) {
                    const QByteArray bytes=QByteArray::fromBase64(r.attributes().value("data").toLatin1());
                    const QString id=PdfBlend::profileId(bytes);
                    if(!profiles.contains(id)) {
                        if(profiles.size()<64 && profileBytes+bytes.size()<=64*1024*1024){profiles.insert(id,PdfBlend::profileDefinition(bytes));profileBytes+=bytes.size();}
                        else if(report)report->add("pdf.document-profiles","changed",page+1,"Page profiles","The document exceeds 64 retained blending profiles or 64 MiB of profile data; additional profiles use RGB preview blending.");
                    }
                    r.skipCurrentElement();--depth;continue;
                }
                // DeviceN resources also use content hashes inside encoded paint
                // metadata. Prefix only ordinary SVG ids; share ink resources
                // between pages and enforce the combined document budget.
                if(defsDepth && r.namespaceUri()==QLatin1String("https://omavector.app/ns") && r.name()==QLatin1String("pdf-devicen")) {
                    const QString data=r.attributes().value("data").toString(),id=PdfDeviceN::id(data);
                    if(!deviceN.contains(id)) {
                        if(deviceN.size()<64 && deviceNBytes+data.size()<=32*1024*1024){deviceN.insert(id,PdfDeviceN::definition(data));deviceNBytes+=data.size();}
                        else if(report)report->add("pdf.document-devicen","changed",page+1,"Page inks","The document exceeds 64 retained DeviceN resources or 32 MiB of encoded ink data; additional resources retain their alternate preview.");
                    }
                    r.skipCurrentElement();--depth;continue;
                }
                auto &w = defsDepth ? defsWriter : bodyWriter;
                w.writeStartElement(r.qualifiedName().toString());
                for (const auto &a : r.attributes()) {
                    QString value = a.value().toString();
                    if (a.name() == QLatin1String("id")) value.prepend(prefix);
                    else value = remap(value, prefix, a.name() == QLatin1String("href"));
                    w.writeAttribute(a.qualifiedName().toString(), value);
                }
            } else if (r.isEndElement()) {
                if (metadataDepth) { if (depth == metadataDepth) metadataDepth = 0; --depth; }
                else if (defsDepth && depth == defsDepth) { defsDepth = 0; --depth; }
                else if (depth-- > 1) (defsDepth ? defsWriter : bodyWriter).writeEndElement();
            }
            else if (r.isCharacters() && depth > 1 && !metadataDepth) {
                (defsDepth ? defsWriter : bodyWriter).writeCharacters(r.text().toString());
                if (!defsDepth) text += r.text();
            }
        }
        if (r.hasError() || !std::isfinite(width) || !std::isfinite(pageHeight) || width <= 0 || pageHeight <= 0) return fail(QStringLiteral("Invalid converted artwork page."));
        // AI notice classification happens against the original PDF structure.
        // Ordinary artwork quoting Illustrator's English warning is valid art.
        const QString name = QStringLiteral("Artboard %1").arg(page + 1);
        definitions += pageDefs;
        qreal dx=x,dy=0;
        // Ghostscript also uses six significant digits for large MediaBoxes:
        // e.g. 12345.6789 becomes 12345.7. Accept that specific serialization,
        // not a larger geometric tolerance. The precise private/print DSC
        // bounds already proved the frame above; no artwork is fitted/scaled.
        const auto convertedDimension=[](qreal actual,qreal expected) {
            return std::abs(actual-expected)<=0.02
                || std::abs(actual-QString::number(expected,'g',6).toDouble())<=0.0005;
        };
        if(recoverLayout && page==0 && convertedDimension(width,printBox.width()) && convertedDimension(pageHeight,printBox.height())) {
            dx+=(nativeLayout.inkBounds.left()-nativeLayout.bounds.left())*nativeLayout.scale;
            dy=(nativeLayout.bounds.bottom()-nativeLayout.inkBounds.bottom())*nativeLayout.scale;
            width=nativeLayout.bounds.width()*nativeLayout.scale;pageHeight=nativeLayout.bounds.height()*nativeLayout.scale;
            boards=nativeLayout.artboards;layoutAttributes=nativeLayout.rootAttributes;
            if(report)report->add("eps.native-artboards","changed",1,"Artboard","Restored the Illustrator artboard around converted printable artwork. Original editing limitations still apply.");
        } else {
            boards += QStringLiteral("<omavector:artboard id=\"artboard%1\" name=\"%2\" x=\"%3\" y=\"0\" width=\"%4\" height=\"%5\" background=\"#FFFFFF\"/>")
                .arg(page+1).arg(name, QString::number(x,'g',17), QString::number(width,'g',17), QString::number(pageHeight,'g',17));
        }
        body += QStringLiteral("<g inkscape:label=\"%1\" transform=\"translate(%2 %3)\">%4</g>")
            .arg(pages.size() == 1 ? QStringLiteral("Layer 1") : name, QString::number(dx,'g',17), QString::number(dy,'g',17), fragment);
        x += width + 32; height = std::max(height, pageHeight);
    }
    return QStringLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:xlink=\"http://www.w3.org/1999/xlink\" xmlns:inkscape=\"http://www.inkscape.org/namespaces/inkscape\" xmlns:omavector=\"https://omavector.app/ns\" xmlns:sodipodi=\"http://sodipodi.sourceforge.net/DTD/sodipodi-0.dtd\" width=\"%1\" height=\"%2\" viewBox=\"0 0 %1 %2\"%7><title>%3</title><defs>%6</defs><metadata><omavector:document version=\"1\">%4</omavector:document></metadata>%5</svg>")
        .arg(QString::number(x-32,'g',17), QString::number(height,'g',17), SvgIo::escapeXml(title), boards + globals.values().join(QString()), body, definitions+profiles.values().join(QString())+deviceN.values().join(QString()), layoutAttributes);
}
}

QString ArtworkImport::toSvg(const QByteArray &data, const QString &title, QString *error, ImportReport *report) {
    ImportBudget budget;
    bool verifiable = false;
    const QString saved = readArtwork(data, title, error, report, false, &verifiable);
    if (saved.isEmpty() || !verifiable) return saved;
    // The native reader stopped and the printable artwork was converted.
    // A tolerant native read replaces it only if both draw the same thing.
    QString verdict;
    try {
        ImportBudget trial{ImportBudget::Trial{.fallbackReady = true}};
        ImportReport attempt; QString why;
        const QString candidate = readArtwork(data, title, &why, &attempt, true, nullptr);
        if (!candidate.isEmpty()) {
            const auto check = ImportVerify::compare(candidate, saved);
            if (check.matched) {
                if (report) {
                    *report = attempt;
                    report->add("ai.verified", "changed", 1, "Illustrator editing data",
                        QStringLiteral("Parts of the Illustrator editing data were approximated; the result was checked against the file's printable artwork."));
                }
                if (error) error->clear();
                return candidate;
            }
            verdict = check.detail;
        } else verdict = why;
    } catch (const std::exception &e) { verdict = QString::fromUtf8(e.what()); }
    while (verdict.endsWith('.')) verdict.chop(1);
    if (report && !verdict.isEmpty())
        report->add("ai.tolerant-rejected", "changed", 1, "Illustrator editing data",
            QStringLiteral("An approximate native read was not used: %1.").arg(verdict));
    return saved;
}
