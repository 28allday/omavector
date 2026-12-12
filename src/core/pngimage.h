#pragma once
#include <QByteArray>
#include <QImage>

// Lossless PNG encoding of imported pictures, tuned for opening speed.
// Qt's writer tries all five PNG filters on every row at zlib level 6; this
// one uses the Sub filter and level 3, which is much faster for files of
// nearly the same size. Grayscale 8/16-bit, RGB and RGBA 8/16-bit
// samples are preserved exactly. A 16-bit RGBA plane uses 8-bit PNG only if all
// samples are exact multiples of 257; grayscale retains its original bit depth
// for retained ink-plane compatibility. Other formats are converted first. Empty
// on failure. An optional ICC profile describes the unchanged encoded
// samples; callers retaining image colour metadata pass it explicitly.
QByteArray fastPng(const QImage &image, const QByteArray &iccProfile = {}, bool allowEightBitReduction = true);
