// Compatibility API for the OCIO-backed RGB proof view.
#pragma once
#include <QColor>
#include <QColorSpace>
#include <QImage>
#include <QStringList>

namespace ColorProof {
QStringList profiles();                        // sRGB, Display P3, Adobe RGB
QColorSpace spaceFor(const QString &profile);
// `src` holds document numbers in `profile`; the result shows them as
// `mode` allows: "srgb" clips to sRGB, "gray" keeps luminance only. With
// `gamutWarn`, pixels that clipped come back mid-grey.
QImage proof(const QImage &src, const QString &profile, const QString &mode, bool gamutWarn);
bool outOfSrgb(const QColor &c, const QString &profile);
}
