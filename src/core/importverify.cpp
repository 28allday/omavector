#include "importverify.h"
#include <QElapsedTimer>
#include "document.h"
#include "exporter.h"
#include "readbudget.h"
#include "pngimage.h"
#include "printcolor.h"
#include "renderer.h"
#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>
#include <QSaveFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include "color/colorpipeline.h"
#include <QBuffer>
#include <QCache>
#include <QColorSpace>
#include <QFile>
#include <QHash>
#include <QImageReader>
#include <QSemaphore>
#include <QThread>
#include <QThreadPool>
#include <algorithm>
#include <atomic>
#include <functional>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <vector>

namespace {
constexpr int LongSide = 768;          // render size; enough to see a wrong object, cheap to draw twice
// A matching read stays well under these limits, even where an EPS
// converter's CMYK preview shifts every ink pixel a little; a lost mask
// or opacity goes well past them.
constexpr double MeanLimit = 2.0;      // average difference per pixel
constexpr int Visible = 16;            // a per-pixel difference anyone would see
constexpr double VisibleLimit = 0.002; // share of pixels allowed to differ visibly (edges, antialiasing)

bool near(const QRectF &a, const QRectF &b) {
    const qreal slack = std::max<qreal>(0.5, std::max(a.width(), a.height()) * 1e-4);
    return std::abs(a.left() - b.left()) <= slack && std::abs(a.top() - b.top()) <= slack
        && std::abs(a.right() - b.right()) <= slack && std::abs(a.bottom() - b.bottom()) <= slack;
}

// Sampling hints are presentation, not artwork: an Illustrator PDF copy
// marks its images nearest-neighbour while the native read keeps them
// smooth. Both drawings are compared with their images sampled alike.
void smoothImages(Node *node) {
    if (!node) return;
    node->extraAttrs.remove(QStringLiteral("image-rendering"));
    for (const auto &child : node->children) smoothImages(child.get());
}
void smoothImages(Document &doc) {
    smoothImages(doc.root());
    for (auto &clip : doc.clips) smoothImages(clip.content.get());
    for (auto &symbol : doc.symbols) smoothImages(symbol.content.get());
    for (auto &pattern : doc.patterns) smoothImages(pattern.content.get());
}

// The comparison is drawn at LongSide pixels, so an embedded picture needs
// no more than about a megapixel: a larger one is scaled down for the
// comparison copy, and its retained print components (full-size planes the
// compositor would decode) are dropped, on both sides alike.
constexpr qint64 ComparePixels = 1024 * 1024;
using ShrunkImages = QCache<QString, QString>;
QString shrinkOneDataUrl(const QString &href) {
    const int comma = href.indexOf(QLatin1Char(','));
    if (comma <= 0) return {};
    const auto payload = QByteArray::fromBase64Encoding(href.mid(comma + 1).toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (!payload) return {};
    QBuffer buffer; buffer.setData(payload.decoded); buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    const QSize size = reader.size();
    if (!size.isValid() || qint64(size.width()) * size.height() <= ComparePixels) return {};
    const qreal scale = std::sqrt(double(ComparePixels) / (double(size.width()) * size.height()));
    reader.setScaledSize(QSize(std::max(1, int(size.width() * scale)), std::max(1, int(size.height() * scale))));
    const QImage small = reader.read();
    // These are temporary comparison images, not exported files.
    // Use the fast lossless encoder, retaining the source profile
    // so changing compression cannot change the verification.
    QByteArray png = fastPng(small, small.colorSpace().iccProfile());
    if (png.isEmpty() && !small.isNull()) {
        QBuffer out(&png); out.open(QIODevice::WriteOnly); small.save(&out, "PNG");
    }
    if (png.isEmpty()) return {};
    return QStringLiteral("data:image/png;base64,") + QString::fromLatin1(png.toBase64());
}

void shrinkImages(Document &doc, ShrunkImages &cache) {
    std::vector<Node *> imageNodes;
    std::function<void(Node *)> collect = [&](Node *node) {
        if (!node) return;
        if (node->type == NodeType::Image && node->href.startsWith(QLatin1String("data:")))
            imageNodes.push_back(node);
        for (const auto &child : node->children) collect(child.get());
    };
    collect(doc.root());
    for (auto &clip : doc.clips) collect(clip.content.get());
    for (auto &symbol : doc.symbols) collect(symbol.content.get());
    for (auto &pattern : doc.patterns) collect(pattern.content.get());
    if (imageNodes.empty()) return;

    QHash<QString, int> uniqueIndex;
    QStringList uniqueSources;
    for (Node *node : imageNodes) {
        if (const auto *cached = cache.object(node->href)) {
            node->href = *cached;
            node->extraAttrs.remove(QStringLiteral("omavector:pdf-image-source"));
        } else if (!uniqueIndex.contains(node->href)) {
            uniqueIndex.insert(node->href, uniqueSources.size());
            uniqueSources.append(node->href);
        }
    }
    if (uniqueSources.isEmpty()) return;

    std::vector<QString> results(size_t(uniqueSources.size()));
    const int workers = QThread::idealThreadCount() < 2 || uniqueSources.size() < 4
        ? 1 : std::min({int(uniqueSources.size()), std::clamp(QThread::idealThreadCount() - 1, 1, 16)});
    if (workers < 2) {
        for (int i = 0; i < uniqueSources.size(); ++i) {
            ImportBudget::checkpoint();
            results[size_t(i)] = shrinkOneDataUrl(uniqueSources[i]);
        }
    } else {
        QThreadPool pool;
        pool.setMaxThreadCount(workers);
        std::atomic<int> cursor{0};
        for (int w = 0; w < workers; ++w) {
            pool.start([&] {
                for (;;) {
                    const int i = cursor.fetch_add(1);
                    if (i >= uniqueSources.size()) return;
                    results[size_t(i)] = shrinkOneDataUrl(uniqueSources[i]);
                }
            });
        }
        while (!pool.waitForDone(25)) ImportBudget::checkpoint();
    }

    for (int i = 0; i < uniqueSources.size(); ++i) {
        const QString &shrunk = results[size_t(i)];
        if (shrunk.isEmpty()) continue;
        const qint64 cost = (qint64(uniqueSources[i].size()) + shrunk.size()) * sizeof(QChar);
        if (cost / 1024 < cache.maxCost())
            cache.insert(uniqueSources[i], new QString(shrunk), int((cost + 1023) / 1024));
    }
    for (Node *node : imageNodes) {
        auto it = uniqueIndex.constFind(node->href);
        if (it != uniqueIndex.cend() && !results[size_t(it.value())].isEmpty()) {
            node->href = results[size_t(it.value())];
            node->extraAttrs.remove(QStringLiteral("omavector:pdf-image-source"));
        }
    }
}

QImage pixels(const Document &doc, const QRectF &area, qreal scale, bool supersample) {
    if (!supersample) {
        const QImage working = Exporter::renderArea(doc, area, scale, Qt::white, true);
        if (working.isNull()) return {};
        return OmaColor::output(working, OmaColor::linearSpace(doc.colorProfile), QStringLiteral("sRGB"))
            .convertToFormat(QImage::Format_RGBA8888);
    }
    // Draw at twice the size and average each 2x2 block in linear light. A
    // single antialiased pass places thin, bright edges differently for two
    // equivalent drawings (say native strokes against the saved copy's
    // outlines), and screen or dodge blending magnifies that into visible
    // differences. Averaged coverage keeps what a wrong object looks like.
    QImage working = OmaColor::toPaintFormat(Exporter::renderArea(doc, area, 2 * scale, Qt::white, true));
    if (working.isNull()) return {};
    const int w = std::max(1, working.width() / 2), h = std::max(1, working.height() / 2);
    QImage half(w, h, OmaColor::PaintFormat);
    if (half.isNull()) return {};
    const uchar *const srcBase = working.constBits();
    const qsizetype srcStride = working.bytesPerLine();
    uchar *const dstBase = half.bits();
    const qsizetype dstStride = half.bytesPerLine();
    const int srcW = working.width(), srcH = working.height();
    const auto downsample = [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const auto *r0 = reinterpret_cast<const float *>(srcBase + qsizetype(std::min(2 * y, srcH - 1)) * srcStride);
            const auto *r1 = reinterpret_cast<const float *>(srcBase + qsizetype(std::min(2 * y + 1, srcH - 1)) * srcStride);
            auto *out = reinterpret_cast<float *>(dstBase + qsizetype(y) * dstStride);
            for (int x = 0; x < w; ++x) {
                const int x0 = std::min(2 * x, srcW - 1) * 4, x1 = std::min(2 * x + 1, srcW - 1) * 4;
                for (int c = 0; c < 4; ++c) out[4 * x + c] = .25f * (r0[x0 + c] + r0[x1 + c] + r1[x0 + c] + r1[x1 + c]);
            }
        }
    };
    const int workers = QThread::idealThreadCount() < 2 || qint64(w) * h < 64 * 1024
        ? 1 : std::min({std::clamp(QThread::idealThreadCount(), 1, 16), h});
    if (workers < 2) {
        downsample(0, h);
    } else {
        QThreadPool pool; pool.setMaxThreadCount(workers - 1);
        QSemaphore done;
        for (int b = 1; b < workers; ++b)
            pool.start([&, b] { downsample(h * b / workers, h * (b + 1) / workers); done.release(); });
        downsample(0, h / workers);
        done.acquire(workers - 1);
    }
    return OmaColor::output(half, OmaColor::linearSpace(doc.colorProfile), QStringLiteral("sRGB"))
        .convertToFormat(QImage::Format_RGBA8888);
}
}

namespace {
struct Tally { double total = 0; qint64 visible = 0; double count = 0; };

// Render both drawings over their frames (the same size) and add up the
// differences. False with `detail` when they cannot be rendered.
bool tally(const QImage &a, const QImage &b, Tally &sum, QString *detail) {
    if (a.isNull() || b.isNull() || a.size() != b.size()) {
        *detail = QStringLiteral("the drawings could not be rendered for comparison");
        return false;
    }
    // OMAVECTOR_VERIFY_DUMP=<directory> keeps both renders of every
    // comparison (native-N.png, saved-N.png) for looking at a rejection;
    // dumpSources keeps the drawings themselves.
    if (const QByteArray dump = qgetenv("OMAVECTOR_VERIFY_DUMP"); !dump.isEmpty()) {
        static int index = 0; ++index;
        const QString dir = QString::fromLocal8Bit(dump);
        a.save(QStringLiteral("%1/native-%2.png").arg(dir).arg(index));
        b.save(QStringLiteral("%1/saved-%2.png").arg(dir).arg(index));
    }
    // The outermost pixels are partly covered by the page edge, which each
    // document clips its own way. They say nothing about the artwork.
    const int edge = a.width() > 8 && a.height() > 8 ? 1 : 0;
    const int w = a.width(), h = a.height();
    std::vector<uchar> seen(size_t(w) * h, 0);
    for (int y = edge; y < h - edge; ++y) {
        const uchar *p = a.constScanLine(y) + 4 * edge, *q = b.constScanLine(y) + 4 * edge;
        for (int x = edge; x < w - edge; ++x, p += 4, q += 4) {
            int d = 0;
            for (int c = 0; c < 4; ++c) d = std::max(d, std::abs(int(p[c]) - int(q[c])));
            sum.total += d; if (d > Visible) seen[size_t(y) * w + x] = 1;
        }
    }
    // A lone differing pixel is sampling noise: a PDF copy's palette images
    // and lossy masks, amplified by colour dodge or burn. Wrong artwork
    // differs over an area or along a line, so its pixels have neighbours.
    for (int y = edge; y < h - edge; ++y)
        for (int x = edge; x < w - edge; ++x) {
            if (!seen[size_t(y) * w + x]) continue;
            bool joined = false;
            for (int dy = -1; dy <= 1 && !joined; ++dy)
                for (int dx = -1; dx <= 1 && !joined; ++dx)
                    joined = (dx || dy) && y + dy >= 0 && y + dy < h && x + dx >= 0 && x + dx < w && seen[size_t(y + dy) * w + x + dx];
            if (joined) ++sum.visible;
        }
    sum.count += double(a.width() - 2 * edge) * (a.height() - 2 * edge);
    return true;
}

ImportVerify::Result verdict(const Tally &sum) {
    ImportVerify::Result result;
    result.mean = sum.total / sum.count; result.visible = sum.visible / sum.count;
    result.matched = result.mean <= MeanLimit && result.visible <= VisibleLimit;
    if (!result.matched)
        result.detail = QStringLiteral("it differs from the saved artwork (%1% of the page visibly)")
            .arg(QString::number(result.visible * 100, 'f', 2));
    return result;
}
}

namespace {
// A near miss of a plain comparison is drawn again supersampled. Only those
// pay for the larger renders. The
// second look runs in its own share of the time, which must leave enough
// for the import to hand over and open whichever result is kept; if the
// second look runs out, the plain verdict stands.
constexpr qint64 SecondLookReserve = 12000;
bool nearMiss(const ImportVerify::Result &r) {
    return !r.matched && r.mean <= MeanLimit && r.visible > 0 && r.visible <= 5 * VisibleLimit;
}
template <class Compare> ImportVerify::Result secondLook(const ImportVerify::Result &plain, qint64 reserve, Compare compare) {
    try {
        ImportBudget share{ImportBudget::Trial{.fallbackReady = true, .reserve = reserve}};
        return compare();
    } catch (const std::exception &) {
        ReadBudget::checkpoint();   // cancellation still ends the import
        return plain;
    }
}
// What a plain single-page comparison keeps for a second look: the saved
// drawing it parsed last, so the second look need not parse it again (for
// a large PDF copy that is most of the plain look), and its measurements.
struct Kept {
    std::unique_ptr<Document> saved;
    QRectF area;
    qint64 savedParseMs = 0, drawMs = 0;
    qint64 nativeParseMs = 0, nativeDrawMs = 0, savedDrawMs = 0;
    bool vectorNative = false;
};
ImportVerify::Result compareOnce(const QString &candidate, const QString &reference, bool supersample, Kept *kept = nullptr);
ImportVerify::Result compareKept(const QString &candidate, Kept &kept);
ImportVerify::Result compareArtboardsOnce(const QString &candidate, const QStringList &references, bool supersample);
}

namespace {
// With OMAVECTOR_VERIFY_DUMP set, the drawings compared are kept beside
// their renders (native.svg, saved-N.svg) for reading a rejection.
void dumpSources(const QString &candidate, const QStringList &references) {
    const QByteArray dump = qgetenv("OMAVECTOR_VERIFY_DUMP");
    if (dump.isEmpty()) return;
    const QString dir = QString::fromLocal8Bit(dump);
    const auto save = [](const QString &path, const QString &text) {
        QFile out(path); if (out.open(QIODevice::WriteOnly)) out.write(text.toUtf8());
    };
    save(dir + QStringLiteral("/native.svg"), candidate);
    for (int i = 0; i < references.size(); ++i) save(QStringLiteral("%1/saved-%2.svg").arg(dir).arg(i + 1), references[i]);
}
}

QImage ImportVerify::snapshot(const QByteArray &svg, const QRectF &areaIn, QString *error, bool supersample, QRectF *resolvedArea, qint64 *parseMs, qint64 *drawMs) {
    QElapsedTimer clock; clock.start();
    Document native;
    if (!native.fromSvg(svg, error)) return {};
    if (parseMs) *parseMs = clock.elapsed();
    const QRectF bounds = native.artboardsBounds();
    const QRectF area = areaIn.isValid() ? areaIn : bounds;
    if (!area.isValid() || (areaIn.isValid() && !near(areaIn, bounds))) {
        if (error) *error = QStringLiteral("The comparison artboard changed.");
        return {};
    }
    if (resolvedArea) *resolvedArea = area;
    ImportBudget::checkpoint();
    ShrunkImages images(32*1024);
    smoothImages(native); shrinkImages(native, images);
    clock.start();
    QImage out = pixels(native, area, LongSide / std::max(area.width(), area.height()), supersample);
    if (drawMs) *drawMs = clock.elapsed();
    return out;
}

namespace {
// Keep the extra process small and independent of the importer's temporary
// font/image registries. The parent's existing watchdog counts descendants
// against the same 2 GiB limit and kills the entire process group on cancel.
bool smallVectorDocument(const Document &doc) {
    int remaining = 65536;
    const auto tree = [&](const auto &self, const Node *n) -> bool {
        if (!n || --remaining < 0) return false;
        if (n->type == NodeType::Text || n->type == NodeType::Image || n->type == NodeType::Unknown) return false;
        if (n->type == NodeType::Use && n->symbolRef.isEmpty() && !n->href.startsWith(QLatin1Char('#'))) return false;
        for (const auto &child : n->children) if (!self(self, child.get())) return false;
        return true;
    };
    if (!tree(tree, doc.root())) return false;
    for (const auto &clip : doc.clips) if (clip.content && !tree(tree, clip.content.get())) return false;
    for (const auto &pattern : doc.patterns) if (pattern.content && !tree(tree, pattern.content.get())) return false;
    for (const auto &symbol : doc.symbols) if (symbol.content && !tree(tree, symbol.content.get())) return false;
    return true;
}

class NativeSnapshot {
    QTemporaryDir workspace;
    QProcess process;
    bool started = false;
public:
    NativeSnapshot(const QString &candidate, const QRectF &area, bool supersample = true)
        : workspace(qEnvironmentVariable("OMAVECTOR_IMPORT_STAGE") + QStringLiteral("/comparison-XXXXXX")) {
        if (!workspace.isValid()) return;
        const QByteArray svg = candidate.toUtf8();
        if (svg.size() > 64LL*1024*1024) return;
        const QString path = workspace.filePath(QStringLiteral("native.svg"));
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(svg) != svg.size() || !file.commit()) return;
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("OMAVECTOR_EXPORT_PARENT_PID"), QString::number(QCoreApplication::applicationPid()));
        process.setProcessEnvironment(env);
        process.setStandardErrorFile(QProcess::nullDevice());
        // Inherit the import worker's process group, priority and font context.
        // prepareImportWorker also installs a parent-death signal in the child.
        process.setProgram(QCoreApplication::applicationFilePath());
        process.setArguments({QStringLiteral("--import-worker")});
        process.start();
        if (!process.waitForStarted(1000)) return;
        ImportBudget::checkpoint();
        QJsonObject request{{"path",path},{"stage",workspace.path()},{"verifySnapshot",true},
            {"supersample",supersample},
            {"milliseconds",double(std::clamp<qint64>(ImportBudget::remaining(),1,55000))},
            {"printProfile",PrintColor::profilePath()},{"printIntent",PrintColor::renderingIntent()}};
        if (area.isValid()) request.insert(QStringLiteral("area"), QJsonArray{area.x(),area.y(),area.width(),area.height()});
        process.write(QJsonDocument(request).toJson(QJsonDocument::Compact)+'\n');
        process.closeWriteChannel();
        while (process.bytesToWrite() > 0) {
            ImportBudget::checkpoint();
            if (!process.waitForBytesWritten(20) && process.state() == QProcess::NotRunning) return;
        }
        started = true;
    }
    ~NativeSnapshot() {
        if (process.state() != QProcess::NotRunning) { process.kill(); process.waitForFinished(3000); }
    }
    QImage take(QRectF *resolvedArea = nullptr, qint64 *parseMs = nullptr, qint64 *drawMs = nullptr) {
        if (!started) return {};
        while (process.state() != QProcess::NotRunning) {
            ImportBudget::checkpoint(); process.waitForFinished(20);
        }
        if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) return {};
        const auto reply = QJsonDocument::fromJson(process.readAllStandardOutput().trimmed()).object();
        if (!reply.value("snapshot").toBool()) return {};
        if (resolvedArea) {
            const auto frame = reply.value("area").toArray();
            if (frame.size() == 4) *resolvedArea = QRectF(frame[0].toDouble(), frame[1].toDouble(), frame[2].toDouble(), frame[3].toDouble());
        }
        if (parseMs) *parseMs = qint64(reply.value("parseMs").toDouble());
        if (drawMs) *drawMs = qint64(reply.value("drawMs").toDouble());
        const QString path = workspace.filePath(QStringLiteral("snapshot.png"));
        const QFileInfo info(path);
        if (info.isSymLink() || info.size() < 1 || info.size() > 4LL*1024*1024) return {};
        QImageReader reader(path, "PNG");
        const QSize size = reader.size();
        if (size.width() < 1 || size.height() < 1 || size.width() > LongSide || size.height() > LongSide) return {};
        return reader.read().convertToFormat(QImage::Format_RGBA8888);
    }
};

bool canRenderAlongside(const QString &candidate, const Kept *kept = nullptr) {
#ifdef Q_OS_LINUX
    Q_UNUSED(kept);
    // Only the isolated reader has a process-tree watchdog. Standalone
    // comparison callers use the in-process route. Embedded fonts
    // and data: images are self-contained inside the SVG, so a child worker
    // reproduces the exact in-process render for text and image files too.
    const auto arguments = QCoreApplication::arguments();
    if (qEnvironmentVariableIsEmpty("OMAVECTOR_IMPORT_STAGE")
        || candidate.size() > 32LL*1024*1024
        || arguments.size() != 2 || arguments[1] != QLatin1String("--import-worker")) {
        if (!qEnvironmentVariableIsEmpty("OMAVECTOR_IMPORT_TIMING"))
            ImportTiming::mark(qPrintable(QStringLiteral("verification: serial eligibility (stage %1, chars %2, args %3)")
                .arg(!qEnvironmentVariableIsEmpty("OMAVECTOR_IMPORT_STAGE")).arg(candidate.size()).arg(arguments.join(' '))));
        return false;
    }
    QFile status(QStringLiteral("/proc/self/status"));
    if (!status.open(QIODevice::ReadOnly)) return false;
    for (const auto &line : status.readAll().split('\n')) if (line.startsWith("VmRSS:")) {
        bool ok = false; const qint64 kib = line.simplified().split(' ').value(1).toLongLong(&ok);
        if (!qEnvironmentVariableIsEmpty("OMAVECTOR_IMPORT_TIMING"))
            ImportTiming::mark(qPrintable(QStringLiteral("verification: parent memory %1 KiB").arg(kib)));
        return ok && kib > 0 && kib <= 1408*1024;
    }
#else
    Q_UNUSED(candidate); Q_UNUSED(kept);
#endif
    return false;
}
}

ImportVerify::Result ImportVerify::compare(const QString &candidate, const QString &reference) {
    dumpSources(candidate, {reference});
    Kept kept;
    const auto plain = compareOnce(candidate, reference, false, &kept);
    if (!nearMiss(plain) || !kept.saved) return plain;
    // If the native read is not used, the saved artwork is handed over and
    // read once more by the opening process (about as long as parsing it
    // here took, after the worker validates it): keep that much back.
    const qint64 reserve = std::max<qint64>(SecondLookReserve, kept.savedParseMs * 3 / 2 + 2000);
    // Supersampling draws four times the pixels, though much of a drawing's
    // cost does not grow with them.
    // A share smaller than 1.5 plain draws cannot finish and would only delay
    // the opening; a larger one that still runs out keeps the plain verdict.
    const bool alongside = canRenderAlongside(candidate, &kept);
    // Concurrent renders pay the slower side, not the sum. Include native
    // parsing and a second for process/PNG handoff. The trial's original
    // deadline and fallback reserve still stop either route if it runs long.
    const qint64 estimate = alongside
        ? std::max(kept.nativeParseMs + 3 * kept.nativeDrawMs / 2, 3 * kept.savedDrawMs / 2) + 1000
        : 3 * kept.drawMs / 2;
    if (ImportBudget::remaining() - reserve < estimate) { ImportTiming::mark("verification: second look does not fit"); return plain; }
    if (alongside) SceneRenderer::clearTileCache(); // doubled scale cannot reuse the plain look's mesh rasters
    ImportTiming::mark("verification: second look started");
    return secondLook(plain, reserve, [&] { return compareKept(candidate, kept); });
}

ImportVerify::Result ImportVerify::compareArtboards(const QString &candidate, const QStringList &references) {
    dumpSources(candidate, references);
    // Several pages keep no parsed copy: the second look reads both drawings
    // again (no longer than the plain look took) and draws four times the
    // pixels, so it starts only if five plain looks fit its share.
    QElapsedTimer timer; timer.start();
    const auto plain = compareArtboardsOnce(candidate, references, false);
    if (!nearMiss(plain) || ImportBudget::remaining() - SecondLookReserve < 5 * timer.elapsed()) return plain;
    return secondLook(plain, SecondLookReserve, [&] { return compareArtboardsOnce(candidate, references, true); });
}

namespace {
ImportVerify::Result compareOnce(const QString &candidate, const QString &reference, bool supersample, Kept *kept) {
    using Result = ImportVerify::Result;
    Result result;
    QString error;
    QRectF area;
    QImage a, b;
    QElapsedTimer clock; qint64 drawMs = 0;
    ShrunkImages images(32*1024); // KiB, including both original and replacement data URLs
    // For larger drawings inside the isolated import worker, render the native
    // candidate in a bounded child process while parsing and drawing the saved
    // artwork in this process, keeping peak per-process memory bounded.
    std::unique_ptr<NativeSnapshot> alongside;
    if (candidate.size() >= 256 * 1024 && canRenderAlongside(candidate)) {
        alongside = std::make_unique<NativeSnapshot>(candidate, QRectF(), supersample);
        ImportTiming::mark("verification: plain native worker started");
    }
    if (alongside) {
        auto saved = std::make_unique<Document>();
        clock.start();
        if (!saved->fromSvg(reference.toUtf8(), &error)) {
            result.detail = QStringLiteral("the drawings could not be compared (%1)").arg(error);
            return result;
        }
        const qint64 parseMs = clock.elapsed();
        ImportTiming::mark("verification: saved parsed");
        smoothImages(*saved); shrinkImages(*saved, images);
        ImportTiming::mark("verification: saved images prepared");
        const QRectF savedArea = saved->artboardsBounds();
        if (!savedArea.isValid()) {
            result.detail = QStringLiteral("its artboard differs from the saved artwork's page");
            return result;
        }
        clock.start();
        b = pixels(*saved, savedArea, LongSide / std::max(savedArea.width(), savedArea.height()), supersample);
        const qint64 savedDrawMs = clock.elapsed(); drawMs += savedDrawMs;
        if (kept) kept->savedDrawMs = savedDrawMs;
        ImportTiming::mark("verification: saved drawn");
        QRectF nativeArea;
        qint64 nativeParseMs = 0, nativeDrawMs = 0;
        a = alongside->take(&nativeArea, &nativeParseMs, &nativeDrawMs);
        if (!a.isNull() && nativeArea.isValid()) {
            if (!near(nativeArea, savedArea)) {
                result.detail = QStringLiteral("its artboard differs from the saved artwork's page");
                return result;
            }
            area = nativeArea;
            if (a.size() != b.size()) a = {};
            else {
                drawMs += nativeDrawMs;
                if (kept) {
                    kept->nativeParseMs = nativeParseMs;
                    kept->nativeDrawMs = nativeDrawMs;
                    kept->vectorNative = true;
                    kept->saved = std::move(saved);
                    kept->area = area;
                    kept->savedParseMs = parseMs;
                    kept->drawMs = drawMs;
                }
                ImportTiming::mark("verification: plain native worker finished");
            }
        }
        if (a.isNull()) {
            // Child fell back (e.g. exceeded its 512 MiB cap): finish sequentially.
            Document native;
            clock.start();
            if (!native.fromSvg(candidate.toUtf8(), &error)) {
                result.detail = QStringLiteral("the drawings could not be compared (%1)").arg(error);
                return result;
            }
            ImportBudget::checkpoint();
            if (kept) kept->nativeParseMs = clock.elapsed();
            smoothImages(native); shrinkImages(native, images);
            area = native.artboardsBounds();
            if (!area.isValid() || !near(area, savedArea)) {
                result.detail = QStringLiteral("its artboard differs from the saved artwork's page");
                return result;
            }
            clock.start();
            a = pixels(native, area, LongSide / std::max(area.width(), area.height()), supersample);
            nativeDrawMs = clock.elapsed(); drawMs += nativeDrawMs;
            if (kept) {
                kept->nativeDrawMs = nativeDrawMs;
                kept->vectorNative = smallVectorDocument(native);
                kept->saved = std::move(saved);
                kept->area = area;
                kept->savedParseMs = parseMs;
                kept->drawMs = drawMs;
            }
            ImportTiming::mark("verification: native drawn");
        }
    } else {
        // The SVG strings already retain both full-size drawings. Keep only one
        // parsed document alive at a time; comparison needs its small render, not
        // another copy of all embedded images and their print components.
        {
            Document native;
            clock.start();
            if (!native.fromSvg(candidate.toUtf8(), &error)) {
                result.detail = QStringLiteral("the drawings could not be compared (%1)").arg(error);
                return result;
            }
            ImportBudget::checkpoint();
            if (kept) kept->nativeParseMs = clock.elapsed();
            ImportTiming::mark("verification: native parsed");
            smoothImages(native); shrinkImages(native,images);
            ImportTiming::mark("verification: native images prepared");
            if (kept) kept->vectorNative = smallVectorDocument(native);
            area = native.artboardsBounds();
            if (!area.isValid()) {
                result.detail = QStringLiteral("its artboard differs from the saved artwork's page");
                return result;
            }
            clock.start();
            a = pixels(native, area, LongSide / std::max(area.width(), area.height()), supersample);
            const qint64 nativeDrawMs = clock.elapsed(); drawMs += nativeDrawMs;
            if (kept) kept->nativeDrawMs = nativeDrawMs;
            ImportTiming::mark("verification: native drawn");
        }
        ImportBudget::checkpoint();
        {
            auto saved = std::make_unique<Document>();
            clock.start();
            if (!saved->fromSvg(reference.toUtf8(), &error)) {
                result.detail = QStringLiteral("the drawings could not be compared (%1)").arg(error);
                return result;
            }
            const qint64 parseMs = clock.elapsed();
            ImportBudget::checkpoint();
            ImportTiming::mark("verification: saved parsed");
            smoothImages(*saved); shrinkImages(*saved,images);
            ImportTiming::mark("verification: saved images prepared");
            if (!near(area, saved->artboardsBounds())) {
                result.detail = QStringLiteral("its artboard differs from the saved artwork's page");
                return result;
            }
            clock.start();
            b = pixels(*saved, area, LongSide / std::max(area.width(), area.height()), supersample);
            const qint64 savedDrawMs = clock.elapsed(); drawMs += savedDrawMs;
            if (kept) kept->savedDrawMs = savedDrawMs;
            ImportTiming::mark("verification: saved drawn");
            if (kept) { kept->saved = std::move(saved); kept->area = area; kept->savedParseMs = parseMs; kept->drawMs = drawMs; }
        }
    }
    Tally sum;
    if (!tally(a, b, sum, &result.detail)) return result;
    return verdict(sum);
}

// The second look of a single page: the kept saved drawing first (then
// released), and the native read parsed again. A bounded vector-only native
// drawing can run alongside in a child; other drawings remain sequential.
ImportVerify::Result compareKept(const QString &candidate, Kept &kept) {
    ImportVerify::Result result;
    const qreal scale = LongSide / std::max(kept.area.width(), kept.area.height());
    std::unique_ptr<NativeSnapshot> alongside;
    if (canRenderAlongside(candidate, &kept)) {
        alongside = std::make_unique<NativeSnapshot>(candidate, kept.area);
        ImportTiming::mark("verification: native worker started");
    }
    const QImage b = pixels(*kept.saved, kept.area, scale, true);
    ImportTiming::mark("verification: second saved drawn");
    kept.saved.reset();
    ImportBudget::checkpoint();
    QImage a = alongside ? alongside->take() : QImage();
    if (!a.isNull() && a.size() != b.size()) a = {};
    if (a.isNull()) {
        Document native; QString error;
        if (!native.fromSvg(candidate.toUtf8(), &error)) {
            result.detail = QStringLiteral("the drawings could not be compared (%1)").arg(error);
            return result;
        }
        ImportBudget::checkpoint();
        ShrunkImages images(32*1024);
        smoothImages(native); shrinkImages(native,images);
        a = pixels(native, kept.area, scale, true);
        ImportTiming::mark("verification: second native drawn");
    }
    Tally sum;
    if (!tally(a, b, sum, &result.detail)) return result;
    return verdict(sum);
}

ImportVerify::Result compareArtboardsOnce(const QString &candidate, const QStringList &references, bool supersample) {
    ImportVerify::Result result;
    Document native; QString error;
    if (!native.fromSvg(candidate.toUtf8(), &error)) {
        result.detail = QStringLiteral("the drawings could not be compared (%1)").arg(error);
        return result;
    }
    if (native.artboards.size() != references.size()) {
        result.detail = QStringLiteral("the native artboards do not match the saved pages");
        return result;
    }
    ShrunkImages images(32*1024);
    smoothImages(native); shrinkImages(native,images);
    Tally sum;
    for (int i = 0; i < references.size(); ++i) {
        ImportBudget::checkpoint();
        Document saved;
        if (!saved.fromSvg(references[i].toUtf8(), &error)) {
            result.detail = QStringLiteral("the drawings could not be compared (%1)").arg(error);
            return result;
        }
        smoothImages(saved); shrinkImages(saved,images);
        const QRectF area = native.artboards[i].rect, page = saved.artboardsBounds();
        // Each page is framed where its artboard sits; only the size is shared.
        if (!area.isValid() || !page.isValid() || !near(QRectF(QPointF(), area.size()), QRectF(QPointF(), page.size()))) {
            result.detail = QStringLiteral("artboard %1 differs from the saved artwork's page").arg(i + 1);
            return result;
        }
        const qreal scale = LongSide / std::max(area.width(), area.height());
        const QImage a = pixels(native, area, scale, supersample);
        ImportBudget::checkpoint();
        const QImage b = pixels(saved, page, scale, supersample);
        if (!tally(a, b, sum, &result.detail)) return result;
    }
    return verdict(sum);
}
}
