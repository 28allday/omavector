#pragma once
#include <QByteArray>
#include <QString>
#include <qpdf/QPDFObjectHandle.hh>

namespace PdfImageCodec {
// Decode just a monochrome image with the linked Poppler codec. The temporary
// in-memory PDF contains only the bounded image stream and its filter parameters;
// artwork, files, actions, colour conversion and image masks are not passed on.
QByteArray monochrome(QPDFObjectHandle image, int width, int height, QString *error);
} // namespace PdfImageCodec
