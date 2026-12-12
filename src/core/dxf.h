// DXF, the CAD interchange format, both ways. Reading turns lines,
// polylines (with bulges), circles, arcs, ellipses, splines, hatches, text,
// block inserts and dimensions into editable SVG grouped by layer, in
// points. Writing emits an R2000 file in millimetres: paths as splines or
// polylines, fills as solid hatches, text as TEXT, one DXF layer per layer.
#pragma once
#include "importreport.h"
#include <QByteArray>
#include <QRectF>
#include <QString>

class Document;

namespace DxfIO {
bool looksLikeDxf(const QByteArray &head);
QString toSvg(const QByteArray &dxf, QString *error = nullptr, const QString &title = {}, ImportReport *report = nullptr);
// `area` is the document region to write (its bottom-left becomes the DXF origin).
QByteArray fromDocument(const Document &doc, const QRectF &area, QString *error = nullptr, int *skippedImages = nullptr);
}
