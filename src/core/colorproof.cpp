#include "colorproof.h"
#include "color/colorpipeline.h"
#include "printcolor.h"
#include <stdexcept>

QStringList ColorProof::profiles() { return OmaColor::workingSpaces(); }
QColorSpace ColorProof::spaceFor(const QString &profile) { return OmaColor::iccSpace(profile); }
bool ColorProof::outOfSrgb(const QColor &color, const QString &profile) {
    try { return OmaColor::outOfSrgb(color, profile); } catch (const std::exception &) { return false; }
}
QImage ColorProof::proof(const QImage &src, const QString &profile, const QString &mode, bool gamutWarn) {
    if (src.isNull() || mode == QLatin1String("off")) return src;
    if (mode == QLatin1String("cmyk")) return PrintColor::proof(OmaColor::display(src, profile, QStringLiteral("Standard"), false).convertToFormat(QImage::Format_ARGB32), gamutWarn);
    return OmaColor::display(src, profile, mode == QLatin1String("gray") ? QStringLiteral("Grayscale") : QStringLiteral("Standard"), gamutWarn).convertToFormat(QImage::Format_ARGB32);
}
