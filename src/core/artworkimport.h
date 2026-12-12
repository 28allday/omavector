#pragma once
#include "importreport.h"
#include <QByteArray>
#include <QString>

namespace ArtworkImport {
// Complete local AI/PDF/EPS document as SVG with one artboard per page.
// Unsupported PostScript uses local Ghostscript when available. Private-only
// formats and incomplete interpretations fail without replacing the document.
QString toSvg(const QByteArray &data, const QString &title, QString *error = nullptr, ImportReport *report = nullptr);
// One editable page for Place Artwork; usable in the isolated reader too.
QString placementSvg(const QString &path, int page, QString *error, ImportReport *report);
int pageCount(const QString &path, QString *error);
}
