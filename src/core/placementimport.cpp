#include "artworkimport.h"
#include "pdfimport.h"
#include "psimport.h"
#include "dxf.h"
#include "rasterlayers.h"
#include "exporter.h"
#include "readbudget.h"
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>

namespace {
bool convert(const QString &program, const QStringList &arguments, const QString &output, QByteArray *text, QString *error) {
    QProcess process; process.start(program, arguments);
    if (!process.waitForStarted(5000)) { *error = process.errorString(); return false; }
    const auto cleanup = qScopeGuard([&] { if (process.state() != QProcess::NotRunning) { process.kill(); process.waitForFinished(5000); } });
    QElapsedTimer timer; timer.start(); QByteArray diagnostics; qint64 received = 0;
    while (process.state() != QProcess::NotRunning) {
        process.waitForFinished(50); ReadBudget::checkpoint();
        auto chunk = process.readAllStandardOutput(); received += chunk.size(); if (text) text->append(chunk.left(65536));
        chunk = process.readAllStandardError(); received += chunk.size(); diagnostics = (diagnostics + chunk).right(2048);
        if (timer.elapsed() > 240000 || received > 4*1024*1024 || (!output.isEmpty() && QFileInfo(output).size() > 512LL*1024*1024)) {
            *error = QObject::tr("Artwork conversion exceeded its time or output limit."); return false;
        }
    }
    if (process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0) return true;
    *error = QObject::tr("%1 could not convert this artwork: %2").arg(QFileInfo(program).fileName(), QString::fromLocal8Bit(diagnostics).trimmed()); return false;
}
}
int ArtworkImport::pageCount(const QString &path, QString *error) {
    const auto suffix = QFileInfo(path).suffix().toLower();
    if (suffix != "pdf" && suffix != "ai") return 1;
    if (QFileInfo(path).size() > 2048LL*1024*1024) { *error = QObject::tr("Artwork opening supports files up to 2 GiB."); return 0; }
    if (const int count = PdfImport::pageCount(path)) return count;
    if (QStandardPaths::findExecutable("pdfinfo").isEmpty()) return 1;
    QByteArray text; QString ignored;
    // An absolute path cannot be read as a command-line switch.
    if (!convert("pdfinfo", {QFileInfo(path).absoluteFilePath()}, {}, &text, &ignored)) return 1;
    const auto match = QRegularExpression("^Pages:\\s+(\\d+)", QRegularExpression::MultilineOption).match(QString::fromUtf8(text));
    return match.hasMatch() ? std::max(1, match.captured(1).toInt()) : 1;
}
QString ArtworkImport::placementSvg(const QString &path, int page, QString *error, ImportReport *report) {
    ImportReport local; if (!report) report = &local;
    const QFileInfo info(path); const auto suffix = info.suffix().toLower();
    auto fail = [&](const QString &message) { if (error) *error = message; return QString(); };
    QFile input(path);
    if (!input.open(QIODevice::ReadOnly)) return fail(input.errorString());
    if (input.size() > 2048LL*1024*1024) return fail(QObject::tr("Artwork opening supports files up to 2 GiB."));
    const auto bytes = input.readAll();
    if (report) *report = {info.fileName(), suffix.toUpper(), 1};
    if (suffix == "svg" || suffix == "svgz") {
        if (suffix == "svgz" || bytes.startsWith("\x1f\x8b")) return QString::fromUtf8(Exporter::gunzip(bytes, error));
        return QString::fromUtf8(bytes);
    }
    if (suffix == "dxf") return DxfIO::toSvg(bytes, error, info.fileName(), report);
    if (suffix == "psd") return RasterLayers::psdToSvg(bytes, error, info.fileName());
    if (suffix == "ora") return RasterLayers::oraToSvg(bytes, error, info.fileName());
    if (suffix != "pdf" && suffix != "ai" && suffix != "eps")
        return fail(QObject::tr("%1 is not artwork OmaVector can place: use SVG, PDF, AI, EPS, DXF, OpenRaster or PSD").arg(info.fileName()));
    const bool postscript = PsImport::looksLikePostScript(bytes.left(64));
    // Readers show their last page for a larger number; refuse it instead.
    if (page > 1) {
        QString countError; const int pages = pageCount(path, &countError);
        if (!countError.isEmpty()) return fail(countError);
        if (page > pages) return fail(QObject::tr("%1 has %n page(s); choose a page from 1 to %n.", "", pages).arg(info.fileName()));
    }
    QString svg, nativeError; bool partial = false;
    if (PdfImport::looksLikePdf(bytes.left(1024))) svg = PdfImport::toSvg(bytes, std::max(1, page), &nativeError, info.fileName(), report);
    else if (postscript) svg = PsImport::toSvg(bytes, &nativeError, &partial, info.fileName(), report);
    if (!svg.isEmpty() && !partial) return svg;
    for (const auto &issue : report->issues) if (issue.code == "ai.private-only") return fail(nativeError);
    if (QStandardPaths::findExecutable("pdftocairo").isEmpty()) return fail(nativeError.isEmpty() ? QObject::tr("The local pdftocairo converter is unavailable.") : nativeError);
    QTemporaryDir work; if (!work.isValid()) return fail(QObject::tr("Cannot create an artwork conversion workspace."));
    // Converters get an absolute path so a name starting with '-' or '@' is never an option.
    const QString absolute = info.absoluteFilePath();
    QString source = absolute, problem;
    if (postscript) {
        if (QStandardPaths::findExecutable("gs").isEmpty()) return fail(QObject::tr("This PostScript artwork needs the local Ghostscript converter. Incomplete artwork was not placed."));
        source = work.filePath("page.pdf");
        if (!convert("gs", {"-q", "-dNOPAUSE", "-dBATCH", "-dSAFER", "-dEPSCrop", "-sDEVICE=pdfwrite", "-sOutputFile=" + source, "-f", absolute}, source, nullptr, &problem)) return fail(problem);
    }
    const QString output = work.filePath("page.svg"), pg = QString::number(std::max(1, page));
    if (!convert("pdftocairo", {"-svg", "-f", pg, "-l", pg, source, output}, output, nullptr, &problem)) return fail(problem);
    QFile converted(output); if (!converted.open(QIODevice::ReadOnly) || converted.size() < 1 || converted.size() > 512LL*1024*1024) return fail(QObject::tr("The converter produced no usable artwork."));
    if (report) {
        *report = {info.fileName(), suffix.toUpper(), 1};
        report->add("import.external-converter", "changed", std::max(1, page), "Artwork", "An external converter supplied the artwork. Text may be outlined and source editing features may be flattened; native import findings do not describe this converted result.");
    }
    return QString::fromUtf8(converted.readAll());
}
