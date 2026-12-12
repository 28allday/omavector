// Shared colour service: no Document, renderer, widgets or global OCIO config.
// Floats carry linear-light document RGB, straight for
// transforms and premultiplied for painting. Alpha/data are never transformed.
#pragma once
#include <QColorSpace>
#include <QImage>
#include <QStringList>

namespace OmaColor {
inline constexpr auto ConfigId = "oma-design-v2";
constexpr auto PaintFormat = QImage::Format_RGBA32FPx4_Premultiplied;
// Use instead of convertToFormat(PaintFormat). Qt 6.12.0 sets every alpha to
// 1 when it converts a premultiplied image of 32 bits or fewer per pixel
// (ARGB32_Premultiplied, RGBA8888_Premultiplied, ...) straight to
// RGBA32FPx4_Premultiplied, so those go through RGBA64_Premultiplied (exact).
QImage toPaintFormat(QImage image);
QString version();
QString fingerprint();
QStringList workingSpaces();
QStringList views();
QString linearSpace(const QString &authoringSpace);
QColor linearColor(const QColor &color, const QString &authoringSpace);
QString validate(const QString &config, const QString &space, const QString &hash = {});
QColorSpace iccSpace(const QString &space);
// All transformations return straight RGBA32F, retaining extended RGB and
// alpha. Invalid spaces/configs throw std::runtime_error; never silently retag.
QImage convert(const QImage &image, const QString &from, const QString &to);
QImage display(const QImage &image, const QString &from, const QString &view = QStringLiteral("Standard"), bool gamutWarning = false);
QColor displayColor(const QColor &color, const QString &from);
bool outOfSrgb(const QColor &color, const QString &from);
// Embedded ICC -> supported RGB bridge via Little CMS; untagged assets use
// sRGB. Returned pixels are in the document space, not display-transformed.
QImage importImage(const QImage &image, const QString &workingSpace);
// Output conversion + ICC tagging. Display/proof views are never baked here.
QImage output(const QImage &image, const QString &from, const QString &to);
}
