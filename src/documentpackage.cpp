#include "backend.h"
#include "snapshotjob.h"
#include "exporttask.h"
#include "documentfonts.h"
#include "core/readbudget.h"
#include "color/colorpipeline.h"
#include "core/renderer.h"
#include "core/exporter.h"
#include "core/svgio.h"
#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QXmlStreamReader>
#include <cmath>
#include <atomic>
#include <QThread>
#include <cerrno>
#ifdef Q_OS_UNIX
#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/syscall.h>
#endif

namespace {
constexpr qint64 MaxAsset = 256LL * 1024 * 1024;
constexpr qint64 MaxTotal = 1024LL * 1024 * 1024;
constexpr qint64 MaxSvg = 64LL * 1024 * 1024;
struct Plan {
    QMap<QString, QList<Node *>> images;
    QStringList errors, warnings;
    qint64 bytes = 0;
    bool svgImages = false;
};
QList<Node *> images(Document &doc) {
    QList<Node *> out;
    std::function<void(Node *)> visit = [&](Node *n) {
        if (!n) return;
        if (n->type == NodeType::Image && !n->href.isEmpty()) out << n;
        for (const auto &c : n->children) visit(c.get());
    };
    visit(doc.baseRoot());
    for (const auto &d : doc.symbols) visit(d.content.get());
    for (const auto &d : doc.patterns) visit(d.content.get());
    for (const auto &d : doc.clips) visit(d.content.get());
    return out;
}
QString hashFile(const QString &path, const std::atomic_bool *cancel = nullptr) {
    QFile f(path); if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    while (!f.atEnd()) {
        if (cancel && cancel->load()) return {};
        const auto bytes = f.read(1024 * 1024); if (bytes.isEmpty()) return {};
        hash.addData(bytes);
    }
    return QString::fromLatin1(hash.result().toHex());
}
// Known editable image references are copied below. Other resource-bearing
// references must already be self-contained; hyperlinks can remain hyperlinks.
bool selfContainedSvg(const QByteArray &bytes, const QSet<QString> &allowed, QString &error, int depth = 0) {
    if (depth > 8 || bytes.size() > MaxSvg) { error = QObject::tr("SVG resource nesting or size exceeds the package limit."); return false; }
    if (bytes.startsWith(QByteArray::fromHex("1f8b"))) {
        const auto inflated = Exporter::gunzip(bytes, &error);
        return !inflated.isEmpty() && selfContainedSvg(inflated, allowed, error, depth + 1);
    }
    auto reference = [&](const QString &value) {
        const QString ref = value.trimmed();
        if (ref.isEmpty() || ref.startsWith('#') || allowed.contains(ref)) return true;
        if (ref.startsWith("data:", Qt::CaseInsensitive)) {
            if (ref.startsWith("data:image/svg+xml", Qt::CaseInsensitive)) {
                const int comma = ref.indexOf(','); if (comma < 0) { error = QObject::tr("An embedded SVG image is missing its data separator."); return false; }
                const auto payload = ref.mid(comma + 1).toUtf8();
                const auto data = ref.left(comma).contains(";base64", Qt::CaseInsensitive) ? QByteArray::fromBase64(payload) : QByteArray::fromPercentEncoding(payload);
                return selfContainedSvg(data, {}, error, depth + 1);
            }
            return true;
        }
        error = QObject::tr("An SVG resource is not included: %1. Embed it or remove the external reference before packaging.").arg(ref.left(160));
        return false;
    };
    auto css = [&](const QString &value) {
        // Escaped CSS can conceal a resource token. That syntax is not
        // followed here, and is not reported as covered.
        if (value.contains('\\') || value.contains(QRegularExpression("@import\\b", QRegularExpression::CaseInsensitiveOption))) {
            error = QObject::tr("Imported or escaped CSS needs a resource review before packaging."); return false;
        }
        static const QRegularExpression urls("url\\(\\s*['\"]?([^)'\"]+)['\"]?\\s*\\)", QRegularExpression::CaseInsensitiveOption);
        auto matches = urls.globalMatch(value);
        while (matches.hasNext()) if (!reference(matches.next().captured(1))) return false;
        return true;
    };
    QXmlStreamReader xml(bytes);
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isDTD() || (xml.isProcessingInstruction() && xml.processingInstructionTarget() == QLatin1String("xml-stylesheet"))) {
            error = QObject::tr("SVG document types or external stylesheets need a resource review before packaging."); return false;
        }
        if (!xml.isStartElement()) continue;
        const auto element = xml.name().toString();
        if (element == "script" || element == "foreignObject") {
            error = QObject::tr("Scripts and embedded foreign content need a resource review before packaging."); return false;
        }
        if ((element == "set" || element.startsWith("animate")) && xml.attributes().value("attributeName").toString().endsWith("href")) {
            error = QObject::tr("Animated SVG resource references need a resource review before packaging."); return false;
        }
        for (const auto &a : xml.attributes()) {
            if (a.qualifiedName() == QLatin1String("xml:base")) { error = QObject::tr("SVG xml:base references are not supported by this package writer."); return false; }
            if ((a.name() == QLatin1String("href") || a.name() == QLatin1String("src")) && element != "a" && !reference(a.value().toString())) return false;
            const bool paint = QStringList{"style", "fill", "stroke", "filter", "mask", "clip-path", "cursor"}.contains(a.name().toString());
            if ((paint || a.value().contains(QLatin1String("url("), Qt::CaseInsensitive)) && !css(a.value().toString())) return false;
        }
        if (element == "style" && !css(xml.readElementText(QXmlStreamReader::IncludeChildElements))) return false;
    }
    if (xml.hasError()) { error = QObject::tr("An SVG image cannot be checked: %1").arg(xml.errorString()); return false; }
    return true;
}
Plan inspect(Document &doc) {
    Plan plan; QSet<QString> allowed;
    for (Node *n : images(doc)) {
        ReadBudget::checkpoint();
        if (n->href.startsWith("data:")) { if (n->href.startsWith("data:image/svg+xml", Qt::CaseInsensitive)) plan.svgImages = true; continue; }
        const QString path = doc.imagePath(n->href);
        if (path.isEmpty()) { plan.errors << QObject::tr("Image %1 is not a local file. Embed or relink it before packaging.").arg(n->displayName()); continue; }
        const QFileInfo file(path); const QString key = file.exists() ? file.canonicalFilePath() : path;
        plan.images[key] << n; allowed.insert(n->href);
    }
    for (auto it = plan.images.cbegin(); it != plan.images.cend(); ++it) {
        ReadBudget::checkpoint();
        const QFileInfo file(it.key());
        if (!file.isFile() || !file.isReadable()) { plan.errors << QObject::tr("Linked image is missing or unreadable: %1").arg(file.fileName()); continue; }
        if (file.size() > MaxAsset || plan.bytes > MaxTotal - file.size()) { plan.errors << QObject::tr("Images exceed the package limit (256 MiB per file, 1 GiB total)."); continue; }
        plan.bytes += file.size();
        QImageReader reader(it.key());
        if (reader.format().startsWith("svg")) {
            plan.svgImages = true;
            QFile f(it.key()); QString error;
            if (!f.open(QIODevice::ReadOnly) || !selfContainedSvg(f.read(MaxSvg + 1), {}, error)) {
                plan.errors << QObject::tr("Linked SVG %1: %2").arg(file.fileName(), error.isEmpty() ? QObject::tr("Cannot read this file.") : error); continue;
            }
        }
        if (!reader.canRead()) { plan.errors << QObject::tr("Linked image cannot be decoded: %1").arg(file.fileName()); continue; }
        const QSize size = reader.size();
        if (!size.isValid() || qint64(size.width()) * size.height() > 128LL * 1024 * 1024) { plan.errors << QObject::tr("Linked image dimensions exceed the package preview limit: %1").arg(file.fileName()); continue; }
    }
    QString error;
    // Check references in their source directory. An unsaved private copy
    // otherwise serializes linked images as absolute paths, while `allowed`
    // contains the original hrefs. Final package output is checked again after
    // every known image has been copied and rebased into its assets folder.
    const auto checkedSvg = SvgIo::write(doc, QDir(doc.resourceBaseDir()).filePath("document.svg")).toUtf8();
    if (!selfContainedSvg(checkedSvg, allowed, error)) plan.errors << error;
    const QString colour = OmaColor::validate(doc.colorConfig, doc.colorProfile, doc.colorConfigHash);
    if (!colour.isEmpty()) plan.errors << colour;
    plan.errors.removeDuplicates(); return plan;
}
bool atomicFile(const QString &path, const QByteArray &bytes) {
    QSaveFile f(path); return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size() && f.commit();
}
bool publishDirectory(const QString &source, const QString &destination) {
    const QByteArray from = QFile::encodeName(source), to = QFile::encodeName(destination);
#ifdef Q_OS_LINUX
    // Unlike a plain POSIX rename, this cannot replace a concurrently created
    // destination directory, even when that directory is empty.
    if (::syscall(SYS_renameat2, AT_FDCWD, from.constData(), AT_FDCWD, to.constData(), RENAME_NOREPLACE) == 0) return true;
    if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP) return false;
#endif
    // Without RENAME_NOREPLACE (older kernels, some network filesystems):
    // claim the name with mkdir, which fails if anything is there, then
    // rename onto that empty placeholder. Should anything enter it
    // meanwhile the rename fails, so nothing is ever replaced.
#ifdef Q_OS_UNIX
    if (::mkdir(to.constData(), 0700) != 0) return false;
    if (::rename(from.constData(), to.constData()) == 0) return true;
    ::rmdir(to.constData());
    return false;
#else
    return !QFileInfo::exists(destination) && QDir().rename(source, destination);
#endif
}
}


// Synchronous package generation owns its detached copy. The interactive path
// delegates inspection, decoding and preview rendering to a supervised process.
struct DocumentPackageWork {
    struct Output { QString path, role; QByteArray bytes; };
    std::unique_ptr<Document> document;
    std::unique_ptr<QTemporaryDir> stage;
    Plan plan;
    QString destination, failure, sourceId, applicationVersion;
    QVariantMap report;
    QByteArray fonts;
    QJsonArray files, resources;
    QJsonObject manifest;
    QSet<QString> written, allowed;
    QMap<QString, QString> originals, replacements;
    QList<Output> outputs;
    std::atomic_bool cancel{false};
    ExportTask *task = nullptr;
    QString result;
    bool reportOnly = false;
};
namespace {
using Progress = std::function<void(int, const QString &)>;
QVariantMap reportFor(Plan plan, const QVariantList &fonts, const QString &documentId) {
    if (!fonts.isEmpty()) plan.warnings << QObject::tr("Fonts are listed in the report and are not copied. The receiving machine needs the matching fonts.");
    if (plan.svgImages) plan.warnings << QObject::tr("SVG images may require additional fonts. Their internal text is outside the editable-text font report; check those images on the receiving machine.");
    for (const auto &row : fonts) if (row.toMap().value("missing").toBool() || row.toMap().value("faceProblems").toInt() || row.toMap().value("missingOccurrences").toInt()) {
        plan.warnings << QObject::tr("Some text uses missing or substituted fonts. Review Document Fonts before sharing."); break;
    }
    return {{"ready", plan.errors.isEmpty()}, {"errors", plan.errors}, {"warnings", plan.warnings}, {"images", plan.images.size()}, {"bytes", plan.bytes}, {"fonts", fonts}, {"documentId", documentId}};
}

void record(DocumentPackageWork &w, const QString &path, const QString &role, const QString &digest) {
    if (w.written.contains(path)) return;
    w.written.insert(path);
    w.files << QJsonObject{{"path", path}, {"role", role}, {"bytes", QFileInfo(QDir(w.stage->path()).filePath(path)).size()}, {"sha256", digest}};
}
bool copyAssets(DocumentPackageWork &w, const Progress &progress) {
    auto fail = [&](const QString &message) { w.failure = message; return false; };
    auto tr = [](const char *text) { return QObject::tr(text); };
    QDir dir(w.stage->path()); auto &plan = w.plan; auto &written = w.written;
    QString error;
    qint64 total = 0;
    for (auto it = plan.images.cbegin(); it != plan.images.cend(); ++it) {
        if (w.cancel.load()) return false;
        QFile input(it.key()), output(dir.filePath("asset.tmp"));
        if (!input.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly)) return fail(tr("Could not copy linked image %1.").arg(QFileInfo(it.key()).fileName()));
        QCryptographicHash hash(QCryptographicHash::Sha256); qint64 bytes = 0;
        while (!input.atEnd()) {
            if (w.cancel.load()) return false;
            const auto chunk = input.read(1024 * 1024);
            if (chunk.isEmpty() || output.write(chunk) != chunk.size()) return fail(tr("An image could not be read or the package disk is full."));
            bytes += chunk.size(); total += chunk.size();
            if (bytes > MaxAsset || total > MaxTotal) return fail(tr("Images changed size and exceed the package limit. Check the source files and retry."));
            hash.addData(chunk);
            if (progress) progress(int(std::min<qint64>(60, 60 * total / std::max<qint64>(1, plan.bytes))), tr("Copying linked images…"));
        }
        if (!output.flush()) return fail(tr("Could not finish writing the package image."));
        output.close(); input.close(); const QString digest = QString::fromLatin1(hash.result().toHex());
        QImageReader reader(output.fileName()); if (!reader.canRead()) return fail(tr("An image changed during packaging and is no longer readable."));
        const QString suffix = QString::fromLatin1(reader.format()).toLower();
        if (!QRegularExpression("^[a-z0-9]{1,12}$").match(suffix).hasMatch()) return fail(tr("The image format cannot be packaged."));
        if (suffix.startsWith("svg")) { QFile f(output.fileName()); if (!f.open(QIODevice::ReadOnly) || !selfContainedSvg(f.read(MaxSvg + 1), {}, error)) return fail(error.isEmpty() ? tr("Cannot check the copied SVG image.") : error); }
        const QSize size = reader.size();
        if (!size.isValid() || qint64(size.width()) * size.height() > 128LL * 1024 * 1024) return fail(tr("An image changed dimensions and exceeds the package limit."));
        reader.setScaledSize(size.scaled(1024, 1024, Qt::KeepAspectRatio));
        if (reader.read().isNull()) return fail(tr("A linked image is damaged and cannot be included in the package."));
        const QString relative = "assets/" + digest + '.' + suffix;
        if (written.contains(relative)) { if (!output.remove()) return fail(tr("Cannot finish the package image copy.")); }
        else { if (!output.rename(dir.filePath(relative))) return fail(tr("Cannot finish the package image copy.")); record(w, relative, "image", digest); }
        w.replacements.insert(it.key(), relative);
        w.allowed.insert(relative); w.originals.insert(it.key(), digest);
        w.resources << QJsonObject{{"sourceName", QFileInfo(it.key()).fileName()}, {"path", relative}, {"uses", it.value().size()}};
    }
    return !w.cancel.load();
}
bool prepareOutputs(DocumentPackageWork &w) {
    if (w.cancel.load()) return false;
    auto fail = [&](const QString &message) { w.failure = message; return false; };
    auto tr = [](const char *text) { return QObject::tr(text); };
    auto &copy = *w.document; QDir dir(w.stage->path()); const auto &allowed = w.allowed; QString error;
    for (auto it = w.plan.images.cbegin(); it != w.plan.images.cend(); ++it)
        for (Node *node : it.value()) node->href = w.replacements.value(it.key());
    auto add = [&](const QString &path, const QByteArray &bytes, const QString &role) { w.outputs << DocumentPackageWork::Output{path, role, bytes}; };
    copy.filePath = dir.filePath("document.svg"); copy.assetBaseDir = w.stage->path();
    const auto packagedSvg = SvgIo::write(copy, copy.filePath).toUtf8();
    if (!selfContainedSvg(packagedSvg, allowed, error)) return fail(error);
    QFile config(":/color/oma-design-v2.ocio"); if (!config.open(QIODevice::ReadOnly)) return fail(tr("The colour configuration is unavailable."));
    const auto &fonts = w.fonts;
    add("document.svg", packagedSvg, "document"); add("fonts.json", fonts, "font-report"); add("profiles/oma-design-v2.ocio", config.readAll(), "colour-config");
    try {
        add("profiles/authoring.icc", OmaColor::iccSpace(copy.colorProfile).iccProfile(), "icc-profile");
        add("profiles/linear-working.icc", OmaColor::iccSpace(OmaColor::linearSpace(copy.colorProfile)).iccProfile(), "icc-profile");
        const auto bounds = copy.artboardsBounds(); const qreal scale = 1024. / std::max(bounds.width(), bounds.height());
        if (!std::isfinite(scale) || scale <= 0) return fail(tr("The document has invalid artboard bounds."));
        QImage preview(QSize(std::max(1, int(std::ceil(bounds.width() * scale))), std::max(1, int(std::ceil(bounds.height() * scale)))), OmaColor::PaintFormat); preview.fill(Qt::transparent);
        RenderOptions opt; opt.checkerboard = false; opt.baseDir = w.stage->path(); opt.view = QTransform(scale, 0, 0, scale, -bounds.x() * scale, -bounds.y() * scale);
        SceneRenderer::renderImage(preview, copy, opt, SceneRenderer::Engine::Qt);
        preview = OmaColor::output(preview, OmaColor::linearSpace(copy.colorProfile), "sRGB");
        QByteArray png; QBuffer buffer(&png); buffer.open(QIODevice::WriteOnly);
        if (!preview.save(&buffer, "PNG")) return fail(tr("Could not write the package preview."));
        add("preview.png", png, "preview");
    } catch (const std::exception &e) { return fail(tr("Package colour processing failed: %1").arg(QString::fromUtf8(e.what()))); }
    const QByteArray readme = "Open document.svg in OmaVector or another SVG editor. Keep the assets folder beside it.\n\nThis is a copy of the current artwork, including unsaved edits. The original document was not saved or moved.\nFonts are not copied. See fonts.json for the required families and this machine's substitutions. Install matching fonts on the receiving machine.\nThe preview is sRGB and uses this machine's available fonts. SVG viewers can differ in linear colour blending and supported effects.\nprofiles/ contains the document colour configuration and ICC profiles. These are descriptive assets; OmaVector does not install or automatically activate external profiles.\nmanifest.json records SHA-256 checksums for every other package file. Recovery files and undo histories are not included.\n";
    add("README.txt", readme, "instructions");
    QJsonArray artboards;
    for (const auto &a : copy.artboards) artboards << QJsonObject{{"id", a.id}, {"name", a.name}, {"rect", QJsonArray{a.rect.x(), a.rect.y(), a.rect.width(), a.rect.height()}}};
    w.manifest = QJsonObject{{"format", "omavector-folder"}, {"version", 1}, {"application", "OmaVector"}, {"applicationVersion", w.applicationVersion}, {"createdAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)}, {"document", "document.svg"}, {"resources", w.resources}, {"artboards", artboards}, {"colour", QJsonObject{{"config", copy.colorConfig}, {"hash", OmaColor::fingerprint()}, {"authoringSpace", copy.colorProfile}}}, {"warnings", QJsonArray::fromStringList(w.report.value("warnings").toStringList())}};
    return !w.cancel.load();
}
bool writeOutputs(DocumentPackageWork &w, const Progress &progress) {
    QDir dir(w.stage->path());
    for (const auto &out : w.outputs) {
        if (w.cancel.load()) return false;
        QSaveFile file(dir.filePath(out.path));
        if (!file.open(QIODevice::WriteOnly)) { w.failure = QObject::tr("Could not write the package. The original document is intact."); return false; }
        QCryptographicHash hash(QCryptographicHash::Sha256);
        for (qsizetype offset = 0; offset < out.bytes.size(); offset += 1024 * 1024) {
            if (w.cancel.load()) return false;
            const auto chunk = QByteArrayView(out.bytes).sliced(offset, std::min<qsizetype>(1024 * 1024, out.bytes.size() - offset));
            if (file.write(chunk.data(), chunk.size()) != chunk.size()) { w.failure = QObject::tr("Could not write the package. Storage may be full."); return false; }
            hash.addData(chunk);
        }
        if (!file.commit()) { w.failure = QObject::tr("Could not finish writing the package."); return false; }
        record(w, out.path, out.role, QString::fromLatin1(hash.result().toHex()));
    }
    int checked = 0;
    for (auto it = w.originals.cbegin(); it != w.originals.cend(); ++it) {
        if (w.cancel.load()) return false;
        if (progress) progress(80 + 18 * checked++ / std::max(1, int(w.originals.size())), QObject::tr("Checking source images…"));
        if (hashFile(it.key(), &w.cancel) != it.value()) {
            if (!w.cancel.load()) w.failure = QObject::tr("A linked image changed while the package was being created. Check the image and try again.");
            return false;
        }
    }
    if (w.cancel.load()) return false;
    w.manifest.insert("files", w.files);
    if (!atomicFile(dir.filePath("manifest.json"), QJsonDocument(w.manifest).toJson())) {
        w.failure = QObject::tr("Could not write the package manifest."); return false;
    }
    return true;
}
bool publishPackage(DocumentPackageWork &w) {
    if (w.cancel.load()) return false;
    if (!publishDirectory(w.stage->path(), w.destination)) {
        w.failure = QObject::tr("Could not finish the package. The destination may already exist or storage may be unavailable."); return false;
    }
    w.stage->setAutoRemove(false); return true;
}
}

QVariantMap Backend::packageReport() {
    Document copy; copy.filePath = m_doc->filePath; copy.assetBaseDir = m_doc->resourceBaseDir(); QString error;
    const auto svg = snapshotSvg(m_doc).toUtf8();
    if (svg.size() > MaxSvg || !copy.fromSvg(svg, &error)) return {{"ready", false}, {"errors", QStringList{error.isEmpty() ? tr("The document exceeds the 64 MiB package limit.") : error}}};
    return reportFor(inspect(copy), documentFonts(true), activeDocumentId());
}
std::shared_ptr<DocumentPackageWork> Backend::preparePackage(const QUrl &parentFolder, const QString &name, bool synchronous) {
    auto fail = [this](const QString &message) -> std::shared_ptr<DocumentPackageWork> { emit error(message); return {}; };
    if (!parentFolder.isLocalFile() || !QFileInfo(parentFolder.toLocalFile()).isDir()) return fail(tr("Choose an existing local folder for the package."));
    static const QRegularExpression invalid("[<>:\"/\\\\|?*\\x{0000}-\\x{001f}]");
    const QString leaf = name.trimmed();
    if (leaf.isEmpty() || leaf == "." || leaf == ".." || leaf.size() > 100 || leaf.endsWith('.') || leaf.contains(invalid)) return fail(tr("Choose a package name of up to 100 characters without path separators or reserved filename characters."));
    const QString parent = QFileInfo(parentFolder.toLocalFile()).canonicalFilePath(), destination = QDir(parent).filePath(leaf);
    if (QFileInfo::exists(destination) || QFileInfo(destination).isSymLink()) return fail(tr("A file or folder with this package name already exists. Choose another name."));
    auto w = std::make_shared<DocumentPackageWork>(); w->destination = destination;
    w->sourceId = activeDocumentId(); w->applicationVersion = version();
    if (synchronous) {
    w->document = std::make_unique<Document>(); auto &copy = *w->document;
    copy.filePath = m_doc->filePath; copy.assetBaseDir = m_doc->resourceBaseDir(); QString problem;
    const auto svg = snapshotSvg(m_doc).toUtf8();
    if (svg.size() > MaxSvg || !copy.fromSvg(svg, &problem)) return fail(problem.isEmpty() ? tr("The document exceeds the 64 MiB package limit.") : problem);
    w->plan = inspect(copy); if (!w->plan.errors.isEmpty()) return fail(w->plan.errors.join('\n'));
    w->report = reportFor(w->plan, documentFonts(true), w->sourceId);
    w->fonts = QJsonDocument(QJsonObject{{"families", QJsonArray::fromVariantList(w->report.value("fonts").toList())}, {"diagnostics", QJsonObject::fromVariantMap(documentFontDiagnostics())}, {"fontsCopied", false}}).toJson();
    }
    if (!synchronous) return w;
    w->stage = std::make_unique<QTemporaryDir>(QDir(parent).filePath(".omavector-package-XXXXXX"));
    if (!w->stage->isValid()) return fail(tr("Cannot create the package here. Check folder permissions and free space."));
    QDir dir(w->stage->path()); if (!dir.mkpath("assets") || !dir.mkpath("profiles")) return fail(tr("Cannot create the package folders."));
    return w;
}
QString Backend::packageDocument(const QUrl &parentFolder, const QString &name) {
    return packageDocumentForWorker(parentFolder, name, {});
}
QString Backend::packageDocumentForWorker(const QUrl &parentFolder, const QString &name, const Progress &progress) {
    if (!documentOperationAllowed(tr("Package document"))) return {};
    if (progress) progress(1, tr("Checking linked images and fonts…"));
    auto w = preparePackage(parentFolder, name); if (!w) return {};
    if (!copyAssets(*w, progress)) { emit error(w->failure); return {}; }
    if (progress) progress(65, tr("Rendering package preview…"));
    if (!prepareOutputs(*w)) { emit error(w->failure); return {}; }
    if (progress) progress(80, tr("Writing package files…"));
    if (!writeOutputs(*w, progress) || !publishPackage(*w)) { emit error(w->failure); return {}; }
    setStatus(tr("Package created: %1").arg(w->destination)); return w->destination;
}

bool Backend::startPackageDocument(const QUrl &parentFolder, const QString &name) {
    if (!documentOperationAllowed(tr("Package document"))) return false;
    auto w = preparePackage(parentFolder, name, false); if (!w) return false;
    capturePackage(w); return true;
}
bool Backend::requestPackageReport() {
    if (!documentOperationAllowed(tr("Check package"))) return false;
    auto w = std::make_shared<DocumentPackageWork>(); w->reportOnly = true; w->sourceId = activeDocumentId();
    capturePackage(w); return true;
}
void Backend::capturePackage(const std::shared_ptr<DocumentPackageWork> &w) {
    m_packageWork = w; m_packageProgress = 0; m_packageMessage = tr("Preparing package copy…");
    if (w->reportOnly) {
        w->stage = std::make_unique<QTemporaryDir>();
        if (!w->stage->isValid()) { w->failure = tr("Cannot create temporary package storage."); finishPackage(w); return; }
    }
    auto *task = new ExportTask(this); w->task = task;
    connect(task, &ExportTask::progress, this, [this, w](const QVariantMap &state) {
        if (m_packageWork != w || w->cancel) return;
        const bool publishing = state.value("phase").toString() == "publishing";
        m_packageProgress = publishing ? 99 : std::clamp(state.value("completed").toInt(), 0, 98);
        m_packageMessage = state.value("message").toString(); emit packageChanged();
    });
    connect(task, &ExportTask::finished, this, [this, w, task](const QStringList &files, const QStringList &, const QString &failure, bool cancelled) {
        if (m_packageWork != w) return;
        w->task = nullptr; task->deleteLater(); w->failure = failure; w->cancel.store(cancelled);
        if (!cancelled && failure.isEmpty()) {
            if (w->reportOnly) {
                QFile report(files.value(0));
                if (!report.open(QIODevice::ReadOnly) || report.size() > 1024 * 1024) w->failure = tr("Cannot read the package report.");
                else {
                    const auto json = QJsonDocument::fromJson(report.readAll());
                    if (!json.isObject()) w->failure = tr("Invalid package report.");
                    else w->report = json.toVariant().toMap();
                }
            } else if (files == QStringList{w->destination}) w->result = w->destination;
            else w->failure = tr("Invalid package output.");
        }
        finishPackage(w);
    });
    const QString folder = w->reportOnly ? w->stage->path() : QFileInfo(w->destination).absolutePath();
    task->startSnapshot(snapshotJob(m_doc, task), {{"job", QVariantMap{{"folder", folder}}},
        {"package", QVariantMap{{"reportOnly", w->reportOnly}, {"name", QFileInfo(w->destination).fileName()}, {"documentId", w->sourceId}}},
        {"filePath", m_doc->filePath}, {"baseDir", m_doc->resourceBaseDir()}});
    emit packageChanged();
}
void Backend::cancelPackage() {
    const auto work = m_packageWork;
    if (!work) return;
    work->cancel.store(true); m_packageMessage = tr("Cancelling package…"); emit packageChanged();
    if (work->task) work->task->cancel();
}
void Backend::stopPackage() {
    if (m_packageWork && m_packageWork->task) {
        auto *task = m_packageWork->task; m_packageWork->task = nullptr;
        task->disconnect(this); delete task;
    }
    m_packageWork.reset();
}
void Backend::finishPackage(const std::shared_ptr<DocumentPackageWork> &w) {
    const QString result = w->result;
    const bool cancelled = w->cancel.load();
    m_packageWork.reset(); m_packageProgress = result.isEmpty() ? 0 : 100;
    m_packageMessage = cancelled ? tr("Package cancelled. No output folder was created.") : result.isEmpty() ? tr("Package failed. The original document is intact.") : tr("Package complete.");
    if (result.isEmpty()) w->stage.reset();
    if (w->reportOnly) {
        if (cancelled || !w->failure.isEmpty()) { w->report["ready"] = false; w->report["errors"] = QStringList{cancelled ? tr("Package check cancelled.") : w->failure}; }
        m_packageMessage = cancelled ? tr("Package check cancelled.") : tr("Package check complete.");
        emit packageChanged(); emit packageReportReady(w->report); return;
    }
    if (!cancelled && !w->failure.isEmpty()) emit error(w->failure);
    if (!result.isEmpty()) setStatus(tr("Package created: %1").arg(result));
    else if (cancelled) setStatus(m_packageMessage);
    emit packageChanged(); emit packageFinished(result, cancelled);
}
