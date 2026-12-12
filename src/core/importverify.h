// A tolerant native Illustrator read is only a candidate. It is accepted
// when it draws what the file's own saved artwork draws (the PDF copy in
// an .ai, the printable art in an .eps), measured on rendered pixels.
#pragma once
#include <QString>
#include <QImage>
#include <QRectF>

namespace ImportVerify {
struct Result {
    bool matched = false;
    double mean = 0;     // average per-pixel difference, 0..255
    double visible = 0;  // share of pixels that differ visibly, 0..1
    QString detail;      // why it did not match, for the import report
};
// Bounded worker-side render for a second look. Uses the same sampling and
// colour conversion as the in-process comparison; no verdict is made here.
QImage snapshot(const QByteArray &svg, const QRectF &area, QString *error, bool supersample = true, QRectF *resolvedArea = nullptr, qint64 *parseMs = nullptr, qint64 *drawMs = nullptr);

// Both are complete SVG documents framed on the same artboard.
Result compare(const QString &candidate, const QString &reference);
// A native document with several artboards against the saved pages, one
// per artboard in order, each framed on its own page. Every artboard must
// be the size of its page and draw what the page draws.
Result compareArtboards(const QString &candidate, const QStringList &references);
}
