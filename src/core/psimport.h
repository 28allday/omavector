// Restricted native PostScript subset used when Ghostscript is unavailable.
// Normal EPS opening validates the container here, then uses full conversion.
// Unsupported appearance operations cannot publish a successful partial page.
#pragma once
#include "importreport.h"
#include <QByteArray>
#include <QString>
#include <QRectF>
#include <functional>

namespace PsImport {
using FontProvider = std::function<QByteArray(const QByteArray &postScriptName)>;
// Validated Illustrator authoring geometry, independent of drawable operators.
struct IllustratorLayout {
    QRectF inkBounds, bounds;
    double scale = 1;
    int boardCount = 0;
    QString artboards, rootAttributes;
    bool valid() const { return boardCount > 0; }
};
IllustratorLayout illustratorLayout(const QByteArray &source, QString *error = nullptr);
bool looksLikePostScript(const QByteArray &head);
// Validate the container and resolve enclosing DSC bounds. Explicit header
// bounds also let converters handle (atend). Empty means invalid input.
QByteArray prepare(const QByteArray &bytes, QRectF *bounds = nullptr, QString *error = nullptr, QByteArray *editingTail = nullptr);
// The EPS as SVG text in points. On a PostScript error `error` names it;
// if something was drawn before the error the partial result is returned
// with `partial` set, so a caller can prefer an external converter.
QString toSvg(const QByteArray &ps, QString *error = nullptr, bool *partial = nullptr, const QString &title = {}, ImportReport *report = nullptr);
QString toSvg(const QString &path, QString *error = nullptr, bool *partial = nullptr, ImportReport *report = nullptr);
// Illustrator 3–8 files, and files written in that dialect (OmaVector's own
// EPS among them): the artwork operators are read natively, so layers,
// gradients and text stay what they were. `looksLikeIllustrator` inspects
// the header; `toSvgIllustrator` fails (empty, or partial) on anything the
// dialect does not cover, and the caller can fall back to full conversion.
bool looksLikeIllustrator(const QByteArray &head);
QString toSvgIllustrator(const QByteArray &ps, QString *error = nullptr, bool *partial = nullptr, const QString &title = {}, ImportReport *report = nullptr);
// `tolerant` approximates records the strict reader refuses (unknown
// plug-in groups keep their saved result art). Its drawing is only a
// candidate: the caller must compare it with the file's saved artwork.
QString toSvgIllustratorPrivate(const QByteArray &ps, QString *error, const QString &title, ImportReport *report,
                                const QByteArray &cmykProfile = {}, const QByteArray &rgbProfile = {},
                                const QString &blendSpace = {}, const QString &blendDefinitions = {},
                                bool tolerant = false, const FontProvider &fonts = {});
}
