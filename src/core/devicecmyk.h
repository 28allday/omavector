#pragma once
#include <array>

// Untagged (/DeviceCMYK) ink values and their sRGB preview.
//
// The preview is the 16-corner multilinear conversion that Adobe's
// applications use for uncalibrated CMYK and that poppler renders /DeviceCMYK
// with, so K=100 previews as the familiar warm near-black (#231F20) rather than
// pure black and untagged EPS or PDF artwork looks like the same artwork carrying
// its usual embedded press profile. Profiles, output intents and resource
// defaults still take precedence wherever a document supplies them.
namespace DeviceCmyk {
std::array<double, 3> toRgb(double c, double m, double y, double k);
// Inks for an RGB colour. A colour the inks can reach gets the ink mix that
// reproduces it exactly (most black first), so stored previews round-trip;
// one they cannot reach follows the PDF specification's device conversion
// (C=1-R, M=1-G, Y=1-B, K their minimum), so the additive primaries become
// single inks and preview as the printable colour. Grey paint is mapped to
// pure K by the callers that composite it, as the specification requires.
std::array<double, 4> fromRgb(double r, double g, double b);
}
