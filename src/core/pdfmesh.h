// PDF 1.7 / ISO 32000-1 §8.7.4.5: triangle, Coons and tensor meshes.
// The decoder retains editable Coons/tensor geometry. Source-space colour
// interpolation is sampled before the editor's linear-light rendering.
#pragma once
#include "mesh.h"
#include <QByteArray>
#include <QString>
#include <functional>

namespace PdfMesh {
struct Parameters {
    int type = 0, coordinateBits = 0, componentBits = 0, flagBits = 0, verticesPerRow = 0;
    int components = 0; // one parameter if the shading has a Function
    std::vector<double> decode;
    QTransform toPage; // used only to assess geometric error in page points
};
struct Result {
    QList<MeshGradient> meshes;
    QList<QList<std::vector<double>>> sourceComponents;
    QString error;
    int cells = 0;
    bool resampled = false, samplingLimit = false;
};
using Color = std::function<QColor(const std::vector<double> &)>;
Result decode(const QByteArray &data, const Parameters &parameters, const Color &color);
}
