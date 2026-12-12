#include "pdfcalibrated.h"
#include <QJsonArray>
#include <QJsonDocument>
#include <cmath>
#include <lcms2.h>

namespace PdfBlend {
namespace {
Components adapt(const Components &v, const Components &from, const Components &to) {
    const cmsCIEXYZ in{v[0], v[1], v[2]}, white{from[0], from[1], from[2]}, target{to[0], to[1], to[2]};
    cmsCIEXYZ out{};
    if (!cmsAdaptToIlluminant(&out, &white, &target, &in))
        return v;
    return {out.X, out.Y, out.Z, 0};
}
const Components d50{.9642, 1, .8249, 0};
} // namespace
Calibrated::Calibrated(const QString &space) {
    if (!space.startsWith("cal:") || space.size() > 2048)
        return;
    const auto data = QByteArray::fromBase64Encoding(space.mid(4).toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (!data)
        return;
    const auto object = QJsonDocument::fromJson(data.decoded).object();
    const int n = object.value("n").toInt();
    if (object.value("v").toInt() != 1 || (n != 1 && n != 3))
        return;
    auto read = [&](const char *key, auto &out, int count, double lo, double hi) {
        const auto values = object.value(key).toArray();
        if (values.size() != count)
            return false;
        for (int i = 0; i < count; ++i) {
            const double v = values[i].toDouble(NAN);
            if (!std::isfinite(v) || v < lo || v > hi)
                return false;
            out[i] = v;
        }
        return true;
    };
    if (!read("white", white, 3, 0, 100) || white[0] <= 0 || white[1] != 1 || white[2] <= 0 ||
        !read("black", black, 3, 0, 100) || !read("gamma", gamma, n, 1e-6, 100) ||
        !read("matrix", matrix, 9, -10000, 10000))
        return;
    for (int i = 0; i < 3; ++i)
        if (black[i] >= white[i])
            return;
    channels = n;
}
Components Calibrated::xyz(const Components &v) const {
    Components out{};
    if (channels == 1) {
        const double g = std::pow(std::clamp(v[0], 0., 1.), gamma[0]);
        for (int i = 0; i < 3; ++i)
            out[i] = white[i] * g;
    } else
        for (int c = 0; c < 3; ++c) {
            const double g = std::pow(std::clamp(v[c], 0., 1.), gamma[c]);
            for (int i = 0; i < 3; ++i)
                out[i] += matrix[c * 3 + i] * g;
        }
    return out;
}
Components Calibrated::pcs(const Components &v, bool bpc) const {
    auto out = xyz(v);
    if (bpc)
        for (int i = 0; i < 3; ++i)
            out[i] = (out[i] - black[i]) * white[i] / (white[i] - black[i]);
    return adapt(out, white, d50);
}
Components Calibrated::fromPcs(const Components &v, bool bpc) const {
    auto x = adapt(v, d50, white);
    if (bpc)
        for (int i = 0; i < 3; ++i)
            x[i] = x[i] * (white[i] - black[i]) / white[i] + black[i];
    Components result{};
    if (channels == 1) {
        result[0] = std::pow(std::clamp(x[1], 0., 1.), 1 / gamma[0]);
        return result;
    }
    const auto &m = matrix;
    const double det =
        m[0] * (m[4] * m[8] - m[7] * m[5]) - m[3] * (m[1] * m[8] - m[7] * m[2]) + m[6] * (m[1] * m[5] - m[4] * m[2]);
    if (std::abs(det) < 1e-12)
        return {x[1], x[1], x[1], 0};
    result[0] =
        ((m[4] * m[8] - m[7] * m[5]) * x[0] + (m[6] * m[5] - m[3] * m[8]) * x[1] + (m[3] * m[7] - m[6] * m[4]) * x[2]) /
        det;
    result[1] =
        ((m[7] * m[2] - m[1] * m[8]) * x[0] + (m[0] * m[8] - m[6] * m[2]) * x[1] + (m[6] * m[1] - m[0] * m[7]) * x[2]) /
        det;
    result[2] =
        ((m[1] * m[5] - m[4] * m[2]) * x[0] + (m[3] * m[2] - m[0] * m[5]) * x[1] + (m[0] * m[4] - m[3] * m[1]) * x[2]) /
        det;
    for (int i = 0; i < 3; ++i)
        result[i] = std::pow(std::clamp(result[i], 0., 1.), 1 / gamma[i]);
    return result;
}
} // namespace PdfBlend
