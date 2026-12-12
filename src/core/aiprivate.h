#pragma once
#include <QString>
#include <QByteArray>
#include <QMap>
#include "psimport.h"
#include "importreport.h"
class Document;
namespace PsImport { struct IllustratorLayout; }
class QPDF;
class QPDFObjectHandle;

// Local, bounded decoding of Illustrator's editing stream. An empty result
// means the caller must use the public PDF artwork, or report the failure.
namespace AiPrivate {
QMap<QByteArray,QByteArray> fontPrograms(const Document &);
QByteArray fontSection(const Document &);
PsImport::FontProvider fontProvider(const QByteArray &program, const PsImport::FontProvider &fallback = {});
// Modern EPS stores the editing program after the enclosing printable EOF.
// `tail` must come from PsImport::prepare, excluding binary preview sections.
// No private block returns empty without an error; malformed/unsupported
// editing data returns an error so the caller can report printable fallback.
QString toSvgEps(const QByteArray &tail, QString *error, const QString &title, ImportReport *report,
                 PsImport::IllustratorLayout *layout = nullptr, bool tolerant = false);
// A compressed, comment-armored editing section for a validated native program.
QByteArray epsSection(const QByteArray &program);
QString toSvg(QPDF &pdf, QPDFObjectHandle page, QString *error, const QString &title, ImportReport *report,
              const QByteArray &cmykProfile = {}, const QByteArray &rgbProfile = {},
              const QString &blendSpace = {}, const QString &blendDefinitions = {}, bool tolerant = false);
}
