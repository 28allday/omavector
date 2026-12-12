// The print side of colour: Lab and CMYK numbers for the colour editor, a
// CMYK soft proof for the canvas and CMYK values for PDF output. Every
// conversion runs through Little CMS with the document's working-space
// ICC profile on one side and a CMYK press profile on the other. The press
// profile is any CMYK ICC found on the machine (or one the user chose);
// without one the classic formula stands in, which is exact but naive.
#pragma once
#include <QColor>
#include <QImage>
#include <QString>
#include <QStringList>
#include <QVariantList>

namespace PrintColor {
struct Cmyk { qreal c = 0, m = 0, y = 0, k = 0; };   // 0..1 ink coverage
struct Lab { qreal L = 0, a = 0, b = 0; };            // CIE L*a*b*, D50

// The CMYK press profile in use: the user's choice, else the first one found
// on disk, else empty (formula). Choices persist through the backend's
// preferences; setProfilePath("") returns to automatic.
QString profilePath();
void setProfilePath(const QString &path);
QString profileName();                 // the ICC description, or "Built-in formula"
QVariantList availableProfiles();      // [{path, name}] for every CMYK ICC found on disk
bool usingProfile();                   // false when the formula stands in
// How colour enters the press space (CMYK fields, CMYK PDF, the proof's
// forward leg): 0 perceptual, 1 relative colorimetric (default), 2 saturation,
// 3 absolute colorimetric — the ICC/Little CMS intent numbers. Lab maths, the
// proof's return to the screen and the gamut warning stay relative colorimetric.
int renderingIntent();
void setRenderingIntent(int intent);
QStringList renderingIntentNames();

// `space` is the document's working space (sRGB, Display P3, Adobe RGB).
Cmyk toCmyk(const QColor &color, const QString &space);
QColor fromCmyk(const Cmyk &ink, const QString &space);
// A QColor of spec Cmyk carrying the press values; QPdfWriter in CMYK mode writes it as is.
QColor cmykColor(const QColor &color, const QString &space);
Lab toLab(const QColor &color, const QString &space);
QColor fromLab(const Lab &lab, const QString &space);
// Colour difference after a trip through the press profile: beyond ~2.5 ΔE
// the press cannot reproduce the colour.
qreal cmykDelta(const QColor &color, const QString &space);
bool outOfCmyk(const QColor &color, const QString &space);

// Soft proof: a display (sRGB) image pushed through the press profile and
// back, so the canvas shows what ink can hold. gamutWarn greys pixels the
// press cannot reach. Returns ARGB32.
QImage proof(const QImage &srgb, bool gamutWarn);
// 2D-packed 33×33×33 RGBA8888 3D LUT (1089×33, slice b at x = b*33 + r, y = g)
// for GPU CMYK soft-proofing: RGB holds proofed sRGB, A holds gamut alarm (255 = out of gamut).
QImage proofLut33();
QString proofLutKey();
// An sRGB image as 8-bit CMYK ink (Format_CMYK8888) through the press profile.
QImage cmykImage(const QImage &srgb);
// The press profile's bytes for embedding (OutputIntent), empty for the formula.
QByteArray profileBytes();
}
